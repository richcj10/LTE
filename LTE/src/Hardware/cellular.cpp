/**
 * @file cellular.cpp
 * @brief SIM7070G LTE cellular stack — state machine, AT command layer, and job queue.
 *
 * Architecture overview:
 *  - cellTask_full() runs pinned to Core 0 and drives the CS_* state machine.
 *  - All AT I/O goes through a small line-aware layer on Serial1
 *    (RX=GPIO17, TX=GPIO16): atSend / atWaitFinal / atCmd / atWaitURC /
 *    atWaitPrompt.  A command only counts as finished when a complete final
 *    result line (OK, ERROR, +CME ERROR: ..., +CMS ERROR: ...) has arrived,
 *    and a URC only counts as received when its whole line has arrived.
 *  - Jobs (Pushover HTTPS, SMS) are queued from any task via Pushover() and
 *    SendTextMsg() and delivered in order from CS_IDLE.  A job that fails for a
 *    transient reason goes back to the head of the queue (up to JOB_MAX_TRIES,
 *    with growing back-off) and the data link is repaired before the retry.
 *  - Duty-cycle mode (GPS off): the modem is powered down between heartbeats
 *    and woken on demand when a job is queued.  Always-on mode (GPS on): the
 *    modem and PDP bearer stay up; registration and the bearer are checked
 *    every BEARER_CHECK_MS and repaired in place when they drop.
 *  - Heartbeats run on their own schedule (hbDueAt()): waking the modem for a
 *    queued job does not send an extra heartbeat, and a failed heartbeat is
 *    retried with back-off instead of waiting a whole period.
 *  - The FONA library is used only for begin(), powerOn() and
 *    setNetworkSettings(); every other command goes directly to Serial1.
 *
 * Hard-won lessons encoded here (see CLAUDE.md for details):
 *  - Modem clock is 1980 on boot — TLS fails until clockInit() runs.
 *  - AT+SHSSL=1 errors without the second argument: must be AT+SHSSL=1,"".
 *  - AT+SHDISC before AT+SHREAD causes "operation not allowed".
 *  - AT+SHPARA values are limited to 64 bytes: the POST body goes in AT+SHBOD.
 *  - AT+CREG? is GSM-only — use AT+CEREG? for LTE registration status.
 *  - CSQ rssi=99 means "not detectable"; do not attempt bearer with rssi=99.
 *  - pinMode(OUTPUT) drives a pin LOW: PWRKEY is set HIGH (released) at once,
 *    otherwise the modem sees a held power key.
 */

#include <SIM7000.h>
#include <Arduino.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include "cellular.h"
#include "Define.h"
#include "Log.h"
#include "FuelGauge.h"
#include "../FileSystem/FSInterface.h"

#define RXD2 17
#define TXD2 16

/** UART rate used with the modem.  The probe also
 *  tries CELL_BAUD_ALT and moves a modem found there back to CELL_BAUD. */
#define CELL_BAUD     921600UL
#define CELL_BAUD_ALT 115200UL

/* Set to 1 to log every AT command sent and every response received. */
#define CELL_AT_VERBOSE 0

/* ── Timing ────────────────────────────────────────────────────────────── */

#define BEARER_CHECK_MS  60000UL                 /**< Always-on: registration + bearer check period */
#define GPS_POLL_MS      10000UL                 /**< Always-on: AT+CGNSINF poll period */
#define CSQ_POLL_MS      15000UL                 /**< Always-on: AT+CSQ poll period */
#define GPS_RETRY_MS     30000UL                 /**< Retry delay after AT+CGNSPWR=1 fails */
#define HB_RETRY_MS      (5UL * 60UL * 1000UL)   /**< First retry after a failed heartbeat (doubles, capped at the period) */
#define JOB_RETRY_MS     (2UL * 60UL * 1000UL)   /**< First held retry of a failing job (doubles) */
#define JOB_RETRY_MAX_MS (15UL * 60UL * 1000UL)  /**< Longest hold between job retries */
#define FAIL_SLEEP_MS    (30UL * 60UL * 1000UL)  /**< Modem-off pause after 6 consecutive failures */
#define REG_TIMEOUT_MS   (180UL * 1000UL)        /**< Longest wait for LTE registration */
#define LINK_FAIL_LIMIT  3                       /**< In-place repairs without a delivery before a modem restart */

static Adafruit_FONA_LTE fona;

/* ── State machine ─────────────────────────────────────────────────────── */

/** @brief Cellular task state identifiers. */
enum CellState : uint8_t {
  CS_BOOT,        /**< Find the modem (probe both baud rates), power it on if needed */
  CS_INIT,        /**< fona.begin() + LTE-mode configuration */
  CS_SET_APN,     /**< Wait for SIM, set APN, read CCID, start operator search */
  CS_WAIT_REG,    /**< Poll CEREG until registered */
  CS_ENABLE_GPRS, /**< clockInit() + bearerActivate() */
  CS_CHECK_SIM,   /**< Log modem diagnostics */
  CS_CONNECTING,  /**< Verify bearer is active */
  CS_CONNECTED,   /**< Reset failure counters, enter CS_IDLE */
  CS_IDLE,        /**< Deliver jobs + heartbeat; always-on housekeeping when GPS is wanted */
  CS_POWER_DOWN,  /**< Graceful modem shutdown (duty-cycle mode) */
  CS_SLEEP_WAIT,  /**< Modem off until the next heartbeat, a queued job or a GPS request */
  CS_WATCHDOG,    /**< Watchdog-triggered recovery (falls through to CS_ERROR) */
  CS_ERROR        /**< Restart the modem with growing force; pause after 6 failures */
};

/* ── Job queue ─────────────────────────────────────────────────────────── */

#define JOB_PUSHOVER  1  /**< Pushover HTTPS notification job */
#define JOB_SMS       2  /**< SMS message job */
#define JOB_SMSDIAG   3  /**< SMS diagnostic AT queries (web SMS page) */
#define JOB_EMAIL     4  /**< SMTP email job (modem's built-in email client) */
#define JOB_EMAILDIAG 5  /**< Email diagnostic AT queries (web page) */
#define JOB_QUEUE_LEN 8  /**< Maximum pending jobs */
#define JOB_MAX_TRIES 6  /**< Delivery passes (each with internal retries) before a job is dropped */

/** @brief Cellular job descriptor. */
struct CellJob {
  uint8_t type;
  uint8_t tries;        /**< Failed delivery passes so far */
  uint16_t tag;         /**< Caller cookie passed to the done handler (0 = none) */
  char    title[48];    /**< Pushover: title string | SMS: destination number | Email: subject */
  char    message[128]; /**< Pushover: body string  | SMS: message text (≤160 chars) | Email: body */
};

static QueueHandle_t     _jobQueue = nullptr;
static CellJobDoneFn     _jobDone  = nullptr;  /**< Called on core 0 when a tagged job settles */
static SemaphoreHandle_t _mutex    = nullptr;

/* ── Shared state (volatile where read from other tasks) ───────────────── */

static volatile bool     _wakeRequested  = false;
static volatile uint32_t _jobSeq         = 0;     /**< Bumped by every enqueue; lets CS_POWER_DOWN spot late jobs */
static uint32_t          _jobHoldUntil   = 0;     /**< A requeued job is not retried before this time... */
static uint32_t          _jobHoldSeq     = 0;     /**< ...unless a new job arrives (_jobSeq moves on) */
static char              _deviceName[24] = "LTE-Device";
static volatile bool     _lteOn          = false;
static volatile bool     _lteConnected   = false;
static volatile int8_t   _rssi           = 0;
static volatile uint32_t _nextHbSecs     = 0;
static char              _statusStr[24]  = "Offline";
static char              _simCCID[21]    = "\xe2\x80\x94";  /* em-dash until read */

static char _lastPovrTitle[48]  = "\xe2\x80\x94";
static bool _lastPovrOk         = false;
static char _lastPovrStatus[40] = "No result yet";

/* Last SMS result and SMS diagnostic report (web SMS page); guarded by _mutex */
static char     _lastSmsTo[24]      = "";
static bool     _lastSmsOk          = false;
static char     _lastSmsStatus[96]  = "No result yet";
static uint32_t _lastSmsAt          = 0;
static char     _smsErr[96]         = "";      /**< Reason from the last failed smsSend() attempt */

/* Last email result; guarded by _mutex */
static char     _lastEmailSubj[48]   = "";
static bool     _lastEmailOk         = false;
static char     _lastEmailStatus[96] = "No result yet";
static uint32_t _lastEmailAt         = 0;

/* One shared diagnostics output (web Diagnostics card): the last SMS diagnostics, email
   diagnostics or email send transcript, whichever ran last.  Guarded by _mutex. */
#define DIAG_SIZE 1400
static char     _diag[DIAG_SIZE]  = "";
static char     _diagTitle[40]    = "";
static uint8_t  _diagState        = 0;       /**< 0 = empty, 1 = queued/running, 2 = done */
static uint32_t _diagAt           = 0;

/** @brief Mark the shared diagnostics output as running under @p title. */
static void diagStart(const char* title) {
  xSemaphoreTake(_mutex, portMAX_DELAY);
  strlcpy(_diagTitle, title, sizeof(_diagTitle));
  _diag[0]   = '\0';
  _diagState = 1;
  xSemaphoreGive(_mutex);
}

/** @brief Publish @p text as the shared diagnostics output under @p title. */
static void diagPublish(const char* title, const char* text) {
  xSemaphoreTake(_mutex, portMAX_DELAY);
  strlcpy(_diagTitle, title, sizeof(_diagTitle));
  strlcpy(_diag, text, sizeof(_diag));
  _diagState = 2;
  _diagAt    = millis();
  xSemaphoreGive(_mutex);
}

/* Heartbeat schedule (cell task only) */
static bool     _hbEverSent        = false;  /**< false until the first status message is settled: due at once */
static uint32_t _hbLastMs          = 0;      /**< millis() of the last settled status message */
static bool     _hbRetryPending    = false;
static uint32_t _hbRetryAt         = 0;
static uint8_t  _hbFails           = 0;
static bool     _bootNotifyPending = true;   /**< First status message is titled as the boot notice */

/* Modem power / link bookkeeping (cell task only) */
static uint32_t _baud           = CELL_BAUD;
static bool     _modemKnownOff  = false;  /**< AT+CPOWD confirmed: skip the RST pulse on next boot */
static uint8_t  _restartLevel   = 0;      /**< Set by CS_ERROR: 0 none, 1 soft (CFUN=1,1), 2 power cycle */
static bool     _modeWritten    = false;  /**< CNMP/CMNB written this boot (prevents a restart loop) */
static bool     _failSleep      = false;  /**< CS_SLEEP_WAIT is a failure pause, not a duty-cycle sleep */
static uint32_t _failSleepUntil = 0;
static uint8_t  _linkFailStreak = 0;      /**< Consecutive in-place repairs without a successful delivery */
static bool     _useShbod       = true;   /**< Send the POST body with AT+SHBOD (else AT+SHPARA) */
static uint8_t  _shbodRejects   = 0;

/* ── GPS ───────────────────────────────────────────────────────────────── */

static volatile bool  _gpsEnabled       = false;  /**< Receiver is (logically) on */
static volatile bool  _gpsEnableRequest = false;
static volatile bool  _gpsEnableValue   = false;
static bool           _gpsWanted        = false;  /**< User wants GPS: keeps the modem in always-on mode */
static bool           _gpsSuspended     = false;  /**< Receiver paused while a data job runs */
static uint32_t       _gpsRetryAt       = 0;
static volatile bool  _gpsFix           = false;
static volatile float _gpsLat           = 0.0f;
static volatile float _gpsLon           = 0.0f;
static volatile float _gpsSpeed         = 0.0f;
static volatile float _gpsHeading       = 0.0f;
static volatile float _gpsAlt           = 0.0f;

/* ── Helpers ───────────────────────────────────────────────────────────── */

/** @return @c true once millis() has reached @p t (wrap-safe). */
static inline bool timeReached(uint32_t t) { return (int32_t)(millis() - t) >= 0; }

static inline uint32_t umin32(uint32_t a, uint32_t b) { return a < b ? a : b; }

/**
 * @brief Sanitise a value string for use in AT+SHPARA (fallback path only).
 *
 * Only encodes the three characters that would break the AT command line
 * or the quoted-string delimiter: LF → %0A, CR → %0D, " → %22.
 *
 * @param s Raw parameter value.
 * @return Partially URL-encoded string safe for AT+SHPARA.
 */
static String shParamSanitize(const char* s) {
  String out;
  out.reserve(strlen(s) + 16);
  for (; *s; s++) {
    if      (*s == '\n') out += "%0A";
    else if (*s == '\r') out += "%0D";
    else if (*s == '"')  out += "%22";
    else                 out += *s;
  }
  return out;
}

/**
 * @brief Append "key=value" to an application/x-www-form-urlencoded body.
 *
 * Every byte outside the RFC 3986 unreserved set is percent-encoded, so
 * '&', '=', '+', '%', quotes, newlines and UTF-8 all arrive intact.
 */
static void formAppend(String& out, const char* key, const char* val) {
  static const char hex[] = "0123456789ABCDEF";
  if (out.length()) out += '&';
  out += key;
  out += '=';
  for (const unsigned char* p = (const unsigned char*)val; *p; p++) {
    const unsigned char c = *p;
    if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
      out += (char)c;
    } else {
      out += '%';
      out += hex[c >> 4];
      out += hex[c & 0x0F];
    }
  }
}

/**
 * @brief Update the operational status string (mutex-protected).
 * @param s New status string.
 */
static void setStatus(const char* s) {
  xSemaphoreTake(_mutex, portMAX_DELAY);
  strlcpy(_statusStr, s, sizeof(_statusStr));
  xSemaphoreGive(_mutex);
}

/**
 * @brief Map a raw AT+CSQ rssi value to dBm and update _rssi.
 *
 * Mapping per SIM7070 AT manual §4.2.65:
 *   0 → -115, 1 → -111, 2–30 → linear -110 to -54, 31 → -52, 99 → leave unchanged.
 *
 * @param n Raw AT+CSQ rssi value.
 */
static void updateRSSI(uint8_t n) {
  if      (n == 0)             _rssi = -115;
  else if (n == 1)             _rssi = -111;
  else if (n == 31)            _rssi = -52;
  else if (n >= 2 && n <= 30) _rssi = (int8_t)map(n, 2, 30, -110, -54);
  /* n==99 (not detectable): leave _rssi at its last known value */
}

/* ── Raw AT command infrastructure ────────────────────────────────────── */

#define AT_RX_SIZE 768
static char     _atRxBuf[AT_RX_SIZE];
static size_t   _atRxLen   = 0;
static uint32_t _atRxTotal = 0;  /**< Bytes received since the last reset (not capped by the buffer) */

/** @brief Empty the receive buffer. */
static void atRxReset() {
  _atRxLen   = 0;
  _atRxTotal = 0;
  _atRxBuf[0] = '\0';
}

/**
 * @brief Append pending Serial1 bytes to _atRxBuf.
 *
 * If the buffer fills, the oldest half is discarded so the newest bytes
 * (where final result codes appear) are always kept.
 */
static void atRxPump() {
  while (Serial1.available() > 0) {
    int c = Serial1.read();
    if (c < 0) break;
    if (c == 0) c = ' ';  /* keep the buffer a valid C string */
    if (_atRxLen >= AT_RX_SIZE - 1) {
      const size_t keep = AT_RX_SIZE / 2;
      memmove(_atRxBuf, _atRxBuf + (_atRxLen - keep), keep);
      _atRxLen = keep;
    }
    _atRxBuf[_atRxLen++] = (char)c;
    _atRxTotal++;
  }
  _atRxBuf[_atRxLen] = '\0';
}

/** @brief Discard pending Serial1 bytes (stale responses / URCs) and reset the buffer. */
static void atFlush() {
  while (Serial1.available() > 0) Serial1.read();
  vTaskDelay(pdMS_TO_TICKS(20));
  while (Serial1.available() > 0) Serial1.read();
  atRxReset();
}

/**
 * @brief Look for a complete final result code in @p b.
 *
 * Matches whole lines only, so text that merely contains "OK" or "ERROR"
 * (an echoed command, a message body) is never mistaken for a result.
 *
 * @return 1 for OK, -1 for ERROR / +CME ERROR / +CMS ERROR, 0 if none yet.
 */
static int atFinal(const char* b) {
  if (strncmp(b, "OK\r\n", 4) == 0 || strstr(b, "\nOK\r\n")) return 1;
  if (strncmp(b, "ERROR\r\n", 7) == 0 || strstr(b, "\nERROR\r\n")) return -1;
  const char* e = strstr(b, "+CME ERROR");
  if (!e) e = strstr(b, "+CMS ERROR");
  if (e && strstr(e, "\r\n")) return -1;
  return 0;
}

/**
 * @brief Return the receive buffer as one printable line (for logging).
 *
 * CR/LF runs become single spaces and a trailing " OK" is dropped.
 * Returns a static buffer: use once per Log() call.
 */
static const char* atResp() {
  static char out[160];
  size_t j = 0;
  for (size_t i = 0; _atRxBuf[i] && j < sizeof(out) - 1; i++) {
    const char c = _atRxBuf[i];
    if (c == '\r' || c == '\n') {
      if (j && out[j - 1] != ' ') out[j++] = ' ';
    } else if (c >= 0x20 && c < 0x7F) {
      out[j++] = c;
    }
  }
  while (j && out[j - 1] == ' ') j--;
  if (j >= 3 && strncmp(out + j - 3, " OK", 3) == 0) j -= 3;
  out[j] = '\0';
  return j ? out : "(no response)";
}

/**
 * @brief Flush stale input, then send one AT command line.
 * @param cmd AT command string (without \\r\\n).
 */
static void atSend(const char* cmd) {
  atFlush();
#if CELL_AT_VERBOSE
  Log(LOG, "AT>> %s\n", cmd);
#endif
  Serial1.print(cmd);
  Serial1.print("\r\n");
}

/**
 * @brief Wait for the final result code of the command just sent.
 * @param timeoutMs Maximum wait time in milliseconds.
 * @return 1 = OK, -1 = error, 0 = timeout.  _atRxBuf holds the response.
 */
static int atWaitFinal(uint32_t timeoutMs) {
  const uint32_t t0 = millis();
  int r;
  for (;;) {
    atRxPump();
    r = atFinal(_atRxBuf);
    if (r != 0 || millis() - t0 >= timeoutMs) break;
    vTaskDelay(pdMS_TO_TICKS(5));
  }
#if CELL_AT_VERBOSE
  Log(LOG, "AT<< %s%s\n", atResp(), r == 0 ? " [TIMEOUT]" : "");
#endif
  return r;
}

/**
 * @brief Send an AT command and wait for its final result code.
 *
 * On return _atRxBuf holds the complete response for parsing.
 *
 * @param cmd       AT command string (without \\r\\n).
 * @param timeoutMs Maximum wait time in milliseconds.
 * @return @c true on OK; @c false on ERROR or timeout.
 */
static bool atCmd(const char* cmd, uint32_t timeoutMs) {
  atSend(cmd);
  return atWaitFinal(timeoutMs) == 1;
}

/**
 * @brief Wait for a complete URC line, without sending anything.
 *
 * Does not clear the buffer, so a URC that arrived together with the
 * command's OK is still found.  Call right after atSend().
 *
 * @param urc       URC prefix to wait for.
 * @param fail      Failure string to watch for (may be @c nullptr).
 * @param timeoutMs Maximum wait time in milliseconds.
 * @return @c true if the whole @p urc line arrived before @p fail, an error
 *         result or the timeout.
 */
static bool atWaitURC(const char* urc, const char* fail, uint32_t timeoutMs) {
  const uint32_t t0 = millis();
  bool ok = false;
  for (;;) {
    atRxPump();
    const char* p = strstr(_atRxBuf, urc);
    if (p && strstr(p, "\r\n")) { ok = true; break; }
    if (fail && strstr(_atRxBuf, fail)) break;
    if (atFinal(_atRxBuf) < 0) break;
    if (millis() - t0 >= timeoutMs) break;
    vTaskDelay(pdMS_TO_TICKS(10));
  }
#if CELL_AT_VERBOSE
  Log(LOG, "AT<< [%s] %s%s\n", urc, atResp(), ok ? "" : " [FAIL]");
#endif
  return ok;
}

/**
 * @brief Wait for the '>' data-entry prompt (AT+CMGS, AT+SHBOD).
 * @return 1 = prompt, -1 = command rejected, 0 = timeout.
 */
static int atWaitPrompt(uint32_t timeoutMs) {
  const uint32_t t0 = millis();
  for (;;) {
    atRxPump();
    if (strchr(_atRxBuf, '>')) return 1;
    if (atFinal(_atRxBuf) < 0) return -1;
    if (millis() - t0 >= timeoutMs) return 0;
    vTaskDelay(pdMS_TO_TICKS(5));
  }
}

/**
 * @brief Send AT+CSQ, update _rssi, and return the raw rssi value.
 * @return Raw AT+CSQ rssi (0–31 or 99 for "not detectable").
 */
static uint8_t readCSQ() {
  if (atCmd("AT+CSQ", 2000)) {
    const char* p = strstr(_atRxBuf, "+CSQ:");
    if (p) {
      const uint8_t n = (uint8_t)atoi(p + 5);
      updateRSSI(n);
      return n;
    }
  }
  return 99;
}

/**
 * @brief Query AT+CEREG? and return the EPS registration status value.
 * @return EPS stat: 1 = home, 5 = roaming, 0/2/3/4 = not registered (0 on failure).
 */
static uint8_t getEPSReg() {
  if (!atCmd("AT+CEREG?", 2000)) return 0;
  const char* p = strstr(_atRxBuf, "+CEREG:");
  if (!p) return 0;
  p = strchr(p, ',');
  return p ? (uint8_t)atoi(p + 1) : 0;
}

/** @return @c true if AT+CEREG? reports home (1) or roaming (5) registration. */
static bool isRegistered() {
  const uint8_t eps = getEPSReg();
  return eps == 1 || eps == 5;
}

/** @brief Log signal, operator and serving-cell details. */
static void logModemDiag() {
  const uint8_t csq = readCSQ();
  Log(NOTIFY, "Cell: CSQ=%d  RSSI=%d dBm\n", csq, (int)_rssi);
  if (atCmd("AT+COPS?", 3000)) Log(NOTIFY, "Cell: %s\n", atResp());
  if (atCmd("AT+CPSI?", 3000)) Log(NOTIFY, "Cell: %s\n", atResp());
}

/** @brief Read the SIM ICCID with AT+CCID and store it for CellSIMString(). */
static void readCCID() {
  if (!atCmd("AT+CCID", 3000)) {
    Log(ERROR, "SIM CCID: read failed (%s)\n", atResp());
    return;
  }
  const char* p = _atRxBuf;
  while (*p && !isdigit((unsigned char)*p)) p++;
  char ccid[21];
  size_t n = 0;
  while (n < sizeof(ccid) - 1 && isxdigit((unsigned char)p[n])) { ccid[n] = p[n]; n++; }
  /* A 19-digit ICCID comes back padded to 20 with a filler 'f'; drop it so
     the value matches the carrier's dashboard. */
  while (n > 0 && (ccid[n - 1] == 'f' || ccid[n - 1] == 'F')) n--;
  ccid[n] = '\0';
  if (n < 18) {
    Log(ERROR, "SIM CCID: unexpected reply (%s)\n", atResp());
    return;
  }
  xSemaphoreTake(_mutex, portMAX_DELAY);
  strlcpy(_simCCID, ccid, sizeof(_simCCID));
  xSemaphoreGive(_mutex);
  Log(NOTIFY, "SIM CCID: %s\n", ccid);
}

/* ── Modem power and UART ──────────────────────────────────────────────── */

/**
 * @brief Drive RST and PWRKEY to their released (HIGH) level.
 *
 * pinMode(OUTPUT) starts the pin LOW, which the modem reads as a pressed
 * power key / asserted reset, so the HIGH write must follow immediately.
 */
static void modemPinsIdle() {
  pinMode(FONA_RST, OUTPUT);
  digitalWrite(FONA_RST, HIGH);
  pinMode(FONA_PWRKEY, OUTPUT);
  digitalWrite(FONA_PWRKEY, HIGH);
}

/** @brief Change the Serial1 baud rate (no-op if unchanged). */
static void setBaud(uint32_t b) {
  if (b == _baud) return;
  Serial1.updateBaudRate(b);
  _baud = b;
  vTaskDelay(pdMS_TO_TICKS(20));
}

/**
 * @brief Check whether the modem answers AT, trying both supported baud rates.
 *
 * Leaves Serial1 at the rate that answered.  A modem found at CELL_BAUD_ALT
 * is switched to CELL_BAUD with AT+IPR.
 *
 * @return @c true if the modem answered.
 */
static bool modemProbe() {
  const uint32_t rates[2] = { _baud, (_baud == CELL_BAUD) ? CELL_BAUD_ALT : CELL_BAUD };
  for (uint8_t r = 0; r < 2; r++) {
    setBaud(rates[r]);
    for (uint8_t i = 0; i < 3; i++) {
      if (!atCmd("AT", 300)) continue;
      if (_baud != CELL_BAUD) {
        Log(NOTIFY, "Cell: modem answered at %lu baud -- switching to %lu\n",
            (unsigned long)_baud, (unsigned long)CELL_BAUD);
        char cmd[24];
        snprintf(cmd, sizeof(cmd), "AT+IPR=%lu", (unsigned long)CELL_BAUD);
        const uint32_t old = _baud;
        if (atCmd(cmd, 1000)) {
          vTaskDelay(pdMS_TO_TICKS(100));
          setBaud(CELL_BAUD);
          if (!atCmd("AT", 500) && !atCmd("AT", 500)) setBaud(old);  /* stay where it works */
        }
      }
      return true;
    }
  }
  return false;
}

/** @brief Poll modemProbe() until the modem answers or @p timeoutMs passes. */
static bool modemWaitReady(uint32_t timeoutMs) {
  const uint32_t t0 = millis();
  for (;;) {
    if (modemProbe()) return true;
    if (millis() - t0 >= timeoutMs) return false;
    vTaskDelay(pdMS_TO_TICKS(500));
  }
}

/** @brief Pulse the hardware RST line. */
static void modemResetPulse() {
  digitalWrite(FONA_RST, LOW);
  vTaskDelay(pdMS_TO_TICKS(1000));
  digitalWrite(FONA_RST, HIGH);
}

/**
 * @brief Restart the modem: AT+CFUN=1,1, or the RST line if it does not answer.
 * @return @c true once the modem answers again.
 */
static bool modemSoftRestart() {
  atSend("AT+CFUN=1,1");
  if (atWaitFinal(10000) != 1) modemResetPulse();
  vTaskDelay(pdMS_TO_TICKS(5000));
  return modemWaitReady(20000);
}

/**
 * @brief Power the modem off: AT+CPOWD=1, PWRKEY pulse only if it is still on.
 * @return @c true if the modem is known to be off.
 */
static bool modemPowerOff() {
  atSend("AT+CPOWD=1");
  if (atWaitURC("POWER DOWN", nullptr, 10000)) {
    Log(NOTIFY, "Cell: modem powered down\n");
    vTaskDelay(pdMS_TO_TICKS(2000));
    return true;
  }
  vTaskDelay(pdMS_TO_TICKS(1000));
  if (!atCmd("AT", 500) && !atCmd("AT", 500)) {
    /* Silent: off already (URC lost) or hung.  A PWRKEY pulse would turn
       an off modem back on, so leave it; CS_BOOT probes before acting. */
    Log(NOTIFY, "Cell: no POWER DOWN but modem silent -- treating as off\n");
    return false;
  }
  Log(ERROR, "Cell: AT+CPOWD ignored -- PWRKEY off pulse\n");
  digitalWrite(FONA_PWRKEY, LOW);
  vTaskDelay(pdMS_TO_TICKS(1500));
  digitalWrite(FONA_PWRKEY, HIGH);
  vTaskDelay(pdMS_TO_TICKS(2000));
  return false;
}

/** @return @c true if the stored network mode is LTE-only Cat-M1 + NB-IoT. */
static bool lteModeOk() {
  /* Right after a restart these queries can return ERROR while the modem is
     still starting up, so retry before deciding the mode is wrong. */
  char cnmpResp[40] = "", cmnbResp[40] = "";
  bool cnmp = false, cmnb = false;
  for (uint8_t i = 0; i < 5 && !(cnmp && cmnb); i++) {
    if (i) vTaskDelay(pdMS_TO_TICKS(1000));
    if (!cnmp) {
      cnmp = atCmd("AT+CNMP?", 2000) && strstr(_atRxBuf, "+CNMP: 38");
      strlcpy(cnmpResp, atResp(), sizeof(cnmpResp));
    }
    if (!cmnb) {
      cmnb = atCmd("AT+CMNB?", 2000) && strstr(_atRxBuf, "+CMNB: 3");
      strlcpy(cmnbResp, atResp(), sizeof(cmnbResp));
    }
  }
  if (!(cnmp && cmnb)) Log(ERROR, "Cell: mode check: %s / %s\n", cnmpResp, cmnbResp);
  return cnmp && cmnb;
}

/**
 * @brief Log everything that decides whether the modem can find a network.
 * Called when registration times out, so the log shows the cause.
 */
static void logRegDiag() {
  static const char* const cmds[] = {
    "AT+CFUN?", "AT+CNMP?", "AT+CMNB?", "AT+CGNSPWR?", "AT+CPSI?", "AT+CEER",
    "AT+COPS?", "AT+CGDCONT?", "AT+CPSMS?", "AT+CBANDCFG?",
    "AT+CRSM=176,28539,0,0,12"  /* SIM forbidden-network list (EF_FPLMN) */
  };
  for (const char* c : cmds) {
    const bool ok = atCmd(c, 5000);
    Log(ERROR, "Cell diag %s -> %s%s\n", c, atResp(), ok ? "" : " [ERR]");
  }
}

/* ── Clock management ──────────────────────────────────────────────────── */

static bool     _clkValid  = false;  /**< ESP-side copy of UTC is meaningful */
static uint32_t _clkUtc    = 0;      /**< UTC seconds at _clkMillis */
static uint32_t _clkMillis = 0;

/** @brief Days since 1970-01-01 for a civil date (proleptic Gregorian). */
static int32_t daysFromCivil(int y, int m, int d) {
  y -= (m <= 2);
  const int32_t era = (y >= 0 ? y : y - 399) / 400;
  const int32_t yoe = y - era * 400;
  const int32_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const int32_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + doe - 719468;
}

/** @brief Civil date for a count of days since 1970-01-01. */
static void civilFromDays(int32_t z, int* y, int* m, int* d) {
  z += 719468;
  const int32_t era = (z >= 0 ? z : z - 146096) / 146097;
  const int32_t doe = z - era * 146097;
  const int32_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  const int32_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  const int32_t mp  = (5 * doy + 2) / 153;
  *d = doy - (153 * mp + 2) / 5 + 1;
  *m = mp < 10 ? mp + 3 : mp - 9;
  *y = yoe + era * 400 + (*m <= 2);
}

/**
 * @brief Read the modem RTC as UTC seconds.
 *
 * The SIM7070G powers up at 1980-01-06, which reads as year 80 and is
 * rejected, as is anything before 2024.  The time-zone field is in quarter
 * hours.
 *
 * @param utcOut Receives UTC seconds since 1970 on success.
 * @return @c true if the modem holds a plausible time.
 */
static bool modemClockRead(uint32_t* utcOut) {
  if (!atCmd("AT+CCLK?", 2000)) return false;
  const char* p = strstr(_atRxBuf, "+CCLK:");
  if (!p || !(p = strchr(p, '"'))) return false;
  int yy, mo, dd, hh, mi, ss, tz = 0;
  char sign = '+';
  const int n = sscanf(p + 1, "%d/%d/%d,%d:%d:%d%c%d", &yy, &mo, &dd, &hh, &mi, &ss, &sign, &tz);
  if (n < 6 || yy < 24 || yy > 79 || mo < 1 || mo > 12 || dd < 1 || dd > 31) return false;
  int64_t t = (int64_t)daysFromCivil(2000 + yy, mo, dd) * 86400LL
            + (int64_t)hh * 3600 + (int64_t)mi * 60 + ss;
  if (n == 8) {
    const int64_t off = (int64_t)tz * 15 * 60;
    t -= (sign == '-') ? -off : off;
  }
  *utcOut = (uint32_t)t;
  return true;
}

/** @brief Set the modem RTC to @p utc (UTC, zone +00). */
static bool modemClockSet(uint32_t utc) {
  int y, m, d;
  civilFromDays((int32_t)(utc / 86400UL), &y, &m, &d);
  const uint32_t s = utc % 86400UL;
  char cmd[48];
  snprintf(cmd, sizeof(cmd), "AT+CCLK=\"%02d/%02d/%02d,%02lu:%02lu:%02lu+00\"",
           y % 100, m, d, (unsigned long)(s / 3600UL),
           (unsigned long)((s / 60UL) % 60UL), (unsigned long)(s % 60UL));
  return atCmd(cmd, 3000);
}

/**
 * @brief Set the modem RTC to 00:00 UTC on the firmware build date.
 *
 * Last resort when neither network time nor an earlier reading is
 * available: close enough for TLS certificate date checks.
 */
static void clockSetFromBuildDate() {
  static const char* const months[] = {
    "Jan","Feb","Mar","Apr","May","Jun",
    "Jul","Aug","Sep","Oct","Nov","Dec"
  };
  char mon[4] = {};
  int day = 1, year = 2026;
  sscanf(__DATE__, "%3s %d %d", mon, &day, &year);
  int m = 1;
  for (int i = 0; i < 12; i++) {
    if (strncmp(mon, months[i], 3) == 0) { m = i + 1; break; }
  }
  modemClockSet((uint32_t)daysFromCivil(year, m, day) * 86400UL);
  Log(NOTIFY, "Cell: clock set from build date %s\n", __DATE__);
}

/**
 * @brief Make sure the modem RTC holds a plausible time before any HTTPS call.
 *
 * Uses network time (AT+CTZU=1 is set in CS_INIT, before attach) when it is
 * there.  Otherwise restores the last good reading, carried forward by
 * millis(), which keeps the clock right across duty-cycle power-downs.
 * The build date is the last resort.
 */
static void clockInit() {
  uint32_t utc;
  const int polls = _clkValid ? 4 : 20;  /* network time normally lands within seconds of attach */
  for (int i = 0; i < polls; i++) {
    if (modemClockRead(&utc)) {
      _clkUtc    = utc;
      _clkMillis = millis();
      _clkValid  = true;
      Log(NOTIFY, "Cell: modem clock valid\n");
      return;
    }
    vTaskDelay(pdMS_TO_TICKS(500));
  }
  if (_clkValid) {
    utc = _clkUtc + (millis() - _clkMillis) / 1000UL;
    if (modemClockSet(utc)) {
      Log(NOTIFY, "Cell: clock restored from last network time\n");
      return;
    }
  }
  Log(NOTIFY, "Cell: no network time -- using build date\n");
  clockSetFromBuildDate();
}

/* ── Bearer management ─────────────────────────────────────────────────── */

/**
 * @brief Read the state of PDP context 0.
 * @return @c <statusx> from AT+CNACT? (0 inactive, 1 active, 2 in operation),
 *         or -1 if the query failed.
 */
static int bearerStatus() {
  if (!atCmd("AT+CNACT?", 5000)) return -1;
  const char* p = strstr(_atRxBuf, "+CNACT: 0,");
  return p ? atoi(p + 10) : -1;
}

/** @return @c true if PDP context 0 is active. */
static bool bearerIsActive() { return bearerStatus() == 1; }

/** @brief Deactivate PDP context 0 (also closes any socket / HTTPS session on it). */
static void bearerDeactivate() {
  atSend("AT+CNACT=0,0");
  atWaitURC("+APP PDP: 0,DEACTIVE", nullptr, 10000);  /* returns early on ERROR (already down) */
  vTaskDelay(pdMS_TO_TICKS(1000));
}

/**
 * @brief Bring PDP context 0 up, retrying with a clean deactivate in between.
 *
 * Returns immediately if the bearer is already active.  Waits for the
 * "+APP PDP: 0,ACTIVE" URC; an immediate ERROR fails the attempt at once
 * instead of waiting out the timeout.
 *
 * @param maxRetries Maximum number of activation attempts.
 * @return @c true if the bearer is active on return.
 */
static bool bearerActivate(uint8_t maxRetries = 3) {
  for (uint8_t i = 0; i < maxRetries; i++) {
    int st = bearerStatus();
    if (st == 1) return true;
    if (st == 2) {  /* transition in progress */
      vTaskDelay(pdMS_TO_TICKS(3000));
      if (bearerIsActive()) return true;
    }
    if (i > 0) bearerDeactivate();  /* clear a half-open context before retrying */
    Log(NOTIFY, "Cell: activating bearer (attempt %d/%d)\n", i + 1, maxRetries);
    atSend("AT+CNACT=0,1");
    if (atWaitURC("+APP PDP: 0,ACTIVE", "0,DEACTIVE", 30000)) {
      Log(NOTIFY, "Cell: bearer active\n");
      return true;
    }
    Log(ERROR, "Cell: bearer activate failed (%s)\n", atResp());
    vTaskDelay(pdMS_TO_TICKS(3000));
  }
  return bearerIsActive();
}

/* ── HTTPS session (SH* command set) ──────────────────────────────────── */

static int  _shUnread = 0;        /**< Body bytes of the last +SHREQ not yet read with AT+SHREAD */
static char _shRespBody[128];     /**< Start of the last response body (for logging) */

/**
 * @brief Read the HTTPS response body of the last request.
 *
 * AT+SHDISC returns "operation not allowed" while body data is unread, so
 * this runs after every AT+SHREQ.  Reply layout: OK, then
 * "+SHREAD: <len>" followed by <len> raw bytes.  Asking for more bytes than
 * were received is an error, so @p dlen must be the +SHREQ length.
 *
 * @param dlen Body length from the +SHREQ URC.
 */
static void shDrainRead(int dlen) {
  _shRespBody[0] = '\0';
  if (dlen <= 0) { _shUnread = 0; return; }
  char cmd[32];
  snprintf(cmd, sizeof(cmd), "AT+SHREAD=0,%d", dlen);
  atSend(cmd);
  if (!atWaitURC("+SHREAD:", nullptr, 10000)) {
    Log(ERROR, "HTTPS: AT+SHREAD failed (%s)\n", atResp());
    return;  /* _shUnread stays set: shCleanup() will retry before SHDISC */
  }
  /* Wait until all <len> data bytes after the header line have arrived. */
  const char* p    = strstr(_atRxBuf, "+SHREAD:");
  const int   len  = atoi(p + 8);
  const char* data = strstr(p, "\r\n") + 2;
  const uint32_t dataStart = _atRxTotal - (uint32_t)_atRxLen + (uint32_t)(data - _atRxBuf);
  const uint32_t t0 = millis();
  while ((int32_t)(_atRxTotal - dataStart) < len && millis() - t0 < 3000) {
    vTaskDelay(pdMS_TO_TICKS(10));
    atRxPump();
  }
  p = strstr(_atRxBuf, "+SHREAD:");
  if (p && (p = strstr(p, "\r\n"))) {
    strlcpy(_shRespBody, p + 2, sizeof(_shRespBody));
    for (char* c = _shRespBody; *c; c++) if (*c == '\r' || *c == '\n') *c = ' ';
  }
  _shUnread = 0;
}

/**
 * @brief Close any lingering HTTPS session before opening a new one.
 *
 * Reads any unread body first (SHDISC refuses otherwise).  If SHDISC still
 * fails, the bearer is cycled, which tears the session down with it.
 */
static void shCleanup() {
  if (atCmd("AT+SHSTATE?", 3000) && strstr(_atRxBuf, "+SHSTATE: 0")) {
    _shUnread = 0;
    return;
  }
  if (_shUnread > 0) shDrainRead(_shUnread);
  if (atCmd("AT+SHDISC", 10000)) {
    _shUnread = 0;
    vTaskDelay(pdMS_TO_TICKS(200));
    return;
  }
  Log(ERROR, "HTTPS: AT+SHDISC failed (%s) -- cycling bearer\n", atResp());
  bearerDeactivate();
  _shUnread = 0;
}

/**
 * @brief Open a TLS 1.2 HTTPS session to api.pushover.net.
 *
 * Cleans up any stale session first, then configures TLS (no cert verify,
 * RTC time ignored), sets the target URL, and performs the TLS handshake.
 *
 * @return @c true if AT+SHCONN responded with OK.
 */
static bool shConnect() {
  shCleanup();
  atCmd("AT+CSSLCFG=\"sslversion\",1,3", 3000);
  atCmd("AT+CSSLCFG=\"ignorertctime\",1,1", 3000);  /* don't fail on a wrong modem clock */
  atCmd("AT+SHSSL=1,\"\"", 3000);                    /* empty-string arg is mandatory */
  const bool cfg = atCmd("AT+SHCONF=\"URL\",\"https://api.pushover.net\"", 3000)
                && atCmd("AT+SHCONF=\"BODYLEN\",1024", 3000)
                && atCmd("AT+SHCONF=\"HEADERLEN\",350", 3000);
  if (!cfg) {
    Log(ERROR, "HTTPS: AT+SHCONF failed (%s)\n", atResp());
    return false;
  }
  atSend("AT+SHCONN");
  if (atWaitFinal(45000) == 1) return true;
  Log(ERROR, "HTTPS: AT+SHCONN failed (%s)\n", atResp());
  return false;
}

/**
 * @brief Set the request body with AT+SHBOD=<len>,<timeout>.
 * @return 1 = accepted, -1 = command rejected (unsupported), 0 = failure.
 */
static int shSetBody(const String& body) {
  char cmd[40];
  snprintf(cmd, sizeof(cmd), "AT+SHBOD=%u,10000", (unsigned)body.length());
  atSend(cmd);
  const int pr = atWaitPrompt(5000);
  if (pr < 0) return -1;
  if (pr == 0) {
    Serial1.write((uint8_t)0x1B);  /* ESC: leave data-entry mode if the prompt was missed */
    vTaskDelay(pdMS_TO_TICKS(200));
    return 0;
  }
  atRxReset();
  Serial1.write((const uint8_t*)body.c_str(), body.length());
  return atWaitFinal(12000) == 1 ? 1 : 0;
}

/**
 * @brief AT+SHPARA fallback for one form field (values capped at 64 bytes).
 * @return @c true on OK.
 */
static bool shPara(const char* key, const char* value) {
  String v = shParamSanitize(value);
  if (v.length() > 64) {
    size_t cut = 64;
    if (v[cut - 1] == '%')      cut -= 1;  /* don't split a %XX escape */
    else if (v[cut - 2] == '%') cut -= 2;
    v.remove(cut);
    Log(NOTIFY, "POVR: %s truncated to 64 bytes (AT+SHPARA limit)\n", key);
  }
  char cmd[112];
  snprintf(cmd, sizeof(cmd), "AT+SHPARA=\"%s\",\"%s\"", key, v.c_str());
  if (atCmd(cmd, 3000)) return true;
  Log(ERROR, "POVR: AT+SHPARA %s failed (%s)\n", key, atResp());
  return false;
}

/**
 * @brief Set headers and body, then POST to /1/messages.json.
 *
 * The form body is fully URL-encoded and sent with AT+SHBOD, which has no
 * 64-byte value limit.  If the modem rejects AT+SHBOD twice it falls back to
 * AT+SHPARA for good.  Waits for the complete +SHREQ URC line before
 * parsing it, then reads the whole response body.
 *
 * @param title   Notification title.
 * @param message Notification body.
 * @return HTTP status code (200 on success); 0 on modem communication failure.
 */
static int shPost(const char* title, const char* message) {
  if (!atCmd("AT+SHCHEAD", 3000) ||
      !atCmd("AT+SHAHEAD=\"Content-Type\",\"application/x-www-form-urlencoded\"", 3000)) {
    Log(ERROR, "POVR: header setup failed (%s)\n", atResp());
    return 0;
  }
  atCmd("AT+SHCPARA", 3000);

  const String token   = GetPushoverToken();
  const String userKey = GetPushoverUserKey();

  int bodyRes = -1;
  if (_useShbod) {
    String body;
    body.reserve(640);
    formAppend(body, "token",   token.c_str());
    formAppend(body, "user",    userKey.c_str());
    formAppend(body, "title",   title);
    formAppend(body, "message", message);
    bodyRes = shSetBody(body);
    if (bodyRes == 0) {
      Log(ERROR, "POVR: AT+SHBOD failed (%s)\n", atResp());
      return 0;
    }
    if (bodyRes < 0) {
      Log(ERROR, "POVR: AT+SHBOD rejected (%s) -- using AT+SHPARA\n", atResp());
      if (++_shbodRejects >= 2) _useShbod = false;
    } else {
      _shbodRejects = 0;
    }
  }
  if (bodyRes != 1) {
    if (!shPara("token", token.c_str()) || !shPara("user", userKey.c_str()) ||
        !shPara("title", title)         || !shPara("message", message))
      return 0;
  }

  atSend("AT+SHREQ=\"/1/messages.json\",3");
  if (!atWaitURC("+SHREQ:", nullptr, 60000)) {
    Log(ERROR, "POVR: no +SHREQ result (%s)\n", atResp());
    return 0;
  }
  /* +SHREQ: "POST",<status>,<dlen> — the whole line is in the buffer */
  const char* p = strchr(strstr(_atRxBuf, "+SHREQ:"), ',');
  if (!p) return 0;
  const int status = atoi(++p);
  p = strchr(p, ',');
  const int dlen = p ? atoi(p + 1) : 0;

  _shUnread = dlen;
  shDrainRead(dlen);
  if (status != 200 && _shRespBody[0]) Log(ERROR, "POVR: server reply: %s\n", _shRespBody);
  return status;
}

/** @brief Close the HTTPS session (shCleanup() handles a refused SHDISC). */
static void shDisconnect() {
  if (_shUnread == 0 && atCmd("AT+SHDISC", 10000)) {
    vTaskDelay(pdMS_TO_TICKS(200));
    return;
  }
  shCleanup();
}

/* ── SMS via AT+CMGS ───────────────────────────────────────────────────── */

/**
 * @brief Send a single SMS using text mode (AT+CMGF=1).
 *
 * Sequence: CMGF=1 → CMGS="<number>" → wait for '>' → send text + 0x1A.
 * Maximum response time is 60 s per the AT command specification.
 *
 * @param number  Destination phone number string.
 * @param message SMS body text (≤160 chars for a single-part message).
 * @return @c true if +CMGS confirmation was received.
 */
static bool smsSend(const char* number, const char* message) {
  if (!atCmd("AT+CMGF=1", 3000)) {
    snprintf(_smsErr, sizeof(_smsErr), "CMGF=1: %s", atResp());
    return false;
  }

  /* The SIM is non-US and roams, so its SMS centre reads a number without a
     country code as local to the SIM's home country and drops it.  Send in
     international form: 10 digits -> +1XXXXXXXXXX, 1XXXXXXXXXX -> +1XXXXXXXXXX.
     Anything else (already "+...", or other lengths) is sent unchanged. */
  char dest[24];
  size_t len = strlen(number);
  bool allDigits = len > 0;
  for (size_t i = 0; i < len; i++)
    if (!isdigit((unsigned char)number[i])) { allDigits = false; break; }
  if (allDigits && len == 10)
    snprintf(dest, sizeof(dest), "+1%s", number);
  else if (allDigits && len == 11 && number[0] == '1')
    snprintf(dest, sizeof(dest), "+%s", number);
  else
    strlcpy(dest, number, sizeof(dest));

  char cmd[64];
  snprintf(cmd, sizeof(cmd), "AT+CMGS=\"%s\"", dest);
  atSend(cmd);
  const int pr = atWaitPrompt(10000);
  if (pr != 1) {
    if (pr == 0) Serial1.write((uint8_t)0x1B);  /* ESC: abort data entry */
    Log(ERROR, "SMS: no prompt (%s)\n", atResp());
    snprintf(_smsErr, sizeof(_smsErr), "no '>' prompt: %s", atResp());
    return false;
  }

  atRxReset();
  for (const char* c = message; *c; c++)
    if (*c != 0x1A && *c != 0x1B) Serial1.write((uint8_t)*c);  /* Ctrl-Z/ESC would end entry early */
  Serial1.write((uint8_t)0x1A);  /* Ctrl-Z submits the message */

  if (!atWaitURC("+CMGS:", nullptr, 60000)) {
    Log(ERROR, "SMS: submit failed (%s)\n", atResp());
    snprintf(_smsErr, sizeof(_smsErr), "submit: %s", atResp());
    return false;
  }
  {
    /* Keep "+CMGS: <mr>" (network message reference) for the web page. */
    const char* p = strstr(_atRxBuf, "+CMGS:");
    size_t n = 0;
    while (p && p[n] && p[n] != '\r' && p[n] != '\n' && n < sizeof(_smsErr) - 1) n++;
    snprintf(_smsErr, sizeof(_smsErr), "%.*s", (int)n, p ? p : "");
  }
  atWaitFinal(2000);  /* consume the trailing OK */
  return true;
}

/**
 * @brief Send an SMS with up to 2 attempts and log the outcome.
 * @return @c true if the SMS was accepted by the network.
 */
static bool doSMSSend(const char* number, const char* message) {
  Log(NOTIFY, "SMS: sending to %s\n", number);
  _smsErr[0] = '\0';
  bool ok = false;
  for (uint8_t attempt = 0; attempt < 2 && !ok; attempt++) {
    if (attempt > 0) {
      Log(NOTIFY, "SMS: retry\n");
      vTaskDelay(pdMS_TO_TICKS(3000));
    }
    ok = smsSend(number, message);
  }
  Log(ok ? NOTIFY : ERROR, "SMS: %s to %s\n", ok ? "sent" : "FAILED", number);

  xSemaphoreTake(_mutex, portMAX_DELAY);
  strlcpy(_lastSmsTo, number, sizeof(_lastSmsTo));
  _lastSmsOk = ok;
  snprintf(_lastSmsStatus, sizeof(_lastSmsStatus), "%s%s%s",
           ok ? "Accepted by network" : "FAILED", _smsErr[0] ? " - " : "", _smsErr);
  _lastSmsAt = millis();
  xSemaphoreGive(_mutex);
  return ok;
}

/**
 * @brief Query everything that matters for SMS and store a text report.
 *
 * Read-only queries, except AT+CMGF=1 (text mode, which the SMS sender sets anyway).
 * Each line is "<command>  ->  <response>" with [ERROR]/[TIMEOUT] marks.
 */
static void runSmsDiag() {
  static const char* const cmds[] = {
    "AT+CPIN?",    /* SIM ready */
    "AT+CCID",     /* SIM ICCID */
    "AT+CSQ",      /* signal */
    "AT+CPSI?",    /* serving cell / RAT */
    "AT+CEREG?",   /* LTE registration (1 home, 5 roaming) */
    "AT+CGATT?",   /* packet attach */
    "AT+COPS?",    /* operator */
    "AT+CNMP?",    /* network mode (38 = LTE only) */
    "AT+CMNB?",    /* Cat-M / NB-IoT preference */
    "AT+CEMODE?",  /* UE mode: 2 = CS/PS mode 2 (combined attach, needed for SMS); may be unsupported */
    "AT+CSCA?",    /* SMS centre address (from SIM) */
    "AT+CSMS?",    /* SMS service support: <mt>,<mo>,<bm> */
    "AT+CMGF=1",   /* text mode */
    "AT+CSCS?",    /* character set */
    "AT+CSMP?",    /* text-mode SMS parameters */
    "AT+CPMS?",    /* message storage / usage */
    "AT+CNUM",     /* own number (often blank on IoT SIMs) */
  };
  char* out = (char*)malloc(DIAG_SIZE);
  if (!out) { diagPublish("SMS diagnostics", "(out of memory)"); return; }
  size_t n = 0;
  out[0] = 0;
  for (size_t i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++) {
    atSend(cmds[i]);
    const int r = atWaitFinal(strncmp(cmds[i], "AT+COPS", 7) == 0 ? 10000 : 4000);  /* COPS? can be slow */
    const int w = snprintf(out + n, DIAG_SIZE - n, "%-12s -> %s%s\n", cmds[i], atResp(),
                           r == 1 ? "" : (r < 0 ? "  [ERROR]" : "  [TIMEOUT]"));
    if (w < 0 || (size_t)w >= DIAG_SIZE - n) { n = DIAG_SIZE - 1; break; }
    n += w;
  }
  diagPublish("SMS diagnostics", out);
  free(out);
  Log(NOTIFY, "SMS diag: done\n");
}

/* ── Email via the modem's SMTP client (AT+EMAIL* / AT+SMTP*) ──────────── */
/*
 * Sequence (AT Command Manual V1.05, chapter 21, pp. 346-373):
 *   AT+EMAILCID=0            bearer = AT+CNACT pdpidx 0 (range 0-3)
 *   AT+EMAILTO=60            server response timeout, 10-120 s (default 30)
 *   AT+EMAILSSL=<ssltype>,<index>,"<ca list>","<certname>"
 *                            ssltype 0 = none, 1 = SSL (port 465), 2 = STARTTLS (SMTP only);
 *                            index = AT+CSSLCFG ctxindex 0-5; empty names = no certificate check
 *   AT+SMTPSRV="host",port   host max 64 chars
 *   AT+SMTPAUTH=1,"user","password"          max 64 / 64
 *   AT+SMTPFROM="addr","name"                max 48 / 48
 *   AT+SMTPRCPT=0,0,"addr","name"            0 = To, index 0-4, max 48 / 48;
 *                                            AT+SMTPRCPT=0 deletes every To entry
 *   AT+SMTPSUB="subject"     max 512; ASCII unless AT+SMTPCS says otherwise (then hex)
 *   AT+SMTPBODY=<len>        -> "DOWNLOAD", then exactly <len> bytes, then OK (max 4096)
 *   AT+SMTPSEND              -> OK, then +SMTPSEND:<code>   (1 = sent)
 * Parameters are NO_SAVE.  Every command and reply goes into a transcript
 * shown on the web page; the Email diagnostics button runs the =? queries.
 */

#define EM_OK        1   /**< +SMTPSEND: 1 — accepted by the SMTP server */
#define EM_LINK      0   /**< no data bearer / modem not answering (transient) */
#define EM_DISABLED (-1) /**< email off or not configured (settled) */
#define EM_SETUP    (-2) /**< modem rejected a setup command (settled: will not self-heal) */

#define EMAIL_LOG_SIZE DIAG_SIZE

/** @brief Growing text transcript of one email run (heap buffer, EMAIL_LOG_SIZE). */
struct EmLog {
  char*  buf = nullptr;
  size_t n   = 0;
};

static void emLogText(EmLog& L, const char* text) {
  if (!L.buf || L.n >= EMAIL_LOG_SIZE - 1) return;
  L.n += strlcpy(L.buf + L.n, text, EMAIL_LOG_SIZE - L.n);
  if (L.n > EMAIL_LOG_SIZE - 1) L.n = EMAIL_LOG_SIZE - 1;
}

/** @brief Append "<shown>  -> <modem reply> [ERROR]" for the command just run. */
static void emLogReply(EmLog& L, const char* shown, int r) {
  if (!L.buf || L.n >= EMAIL_LOG_SIZE - 1) return;
  const int w = snprintf(L.buf + L.n, EMAIL_LOG_SIZE - L.n, "%s  -> %s%s\n", shown, atResp(),
                         r == 1 ? "" : (r < 0 ? "  [ERROR]" : "  [TIMEOUT]"));
  if (w > 0) L.n = ((size_t)w >= EMAIL_LOG_SIZE - L.n) ? EMAIL_LOG_SIZE - 1 : L.n + w;
}

/** Last email step that failed, "<command> -> <reply>", for the status line (cell task only). */
static char _emFailStep[80] = "";

/** @brief Remember a failed step for the status line. */
static void emNoteFail(const char* shown, int r) {
  snprintf(_emFailStep, sizeof(_emFailStep), "%s -> %s", shown,
           r == 0 ? "no answer" : atResp());
}

/**
 * @brief Run one AT command and log it to the transcript.
 * @param shown Text logged in place of @p cmd (to hide a password); nullptr = @p cmd.
 * @return 1 = OK, -1 = error, 0 = timeout.
 */
static int emCmd(EmLog& L, const char* cmd, const char* shown, uint32_t timeoutMs) {
  atSend(cmd);
  const int r = atWaitFinal(timeoutMs);
  emLogReply(L, shown ? shown : cmd, r);
  if (r != 1) emNoteFail(shown ? shown : cmd, r);
  return r;
}

/** @brief Copy the transcript to the shared diagnostics output (web page) and free it. */
static void emLogPublish(EmLog& L, const char* title) {
  diagPublish(title, L.buf ? L.buf : "(out of memory)");
  free(L.buf);
  L.buf = nullptr;
  L.n   = 0;
}

/**
 * @brief Copy @p in as plain ASCII for an AT "..." string argument or the body.
 *
 * AT strings have no escape for '"', so it becomes '\''; control characters
 * become spaces; non-ASCII bytes become '?' (the email charset is ASCII).
 * @param len Size of @p out, including the terminator (caps the length).
 */
static void emQuote(const char* in, char* out, size_t len) {
  size_t j = 0;
  for (size_t i = 0; in && in[i] && j < len - 1; i++) {
    const unsigned char c = (unsigned char)in[i];
    out[j++] = (c == '"') ? '\'' : (c < 0x20 ? ' ' : (c > 0x7E ? '?' : (char)c));
  }
  out[j] = '\0';
}

/**
 * @brief Make a From display name that needs no quoting in the mail header.
 *
 * The modem writes the name unquoted ("From: name <addr>"), so a ':' (as in a MAC-based
 * device name) makes the header invalid; Gmail then repairs it after DKIM-signing and the
 * recipient rejects the mail (550 5.7.30).  Keeps letters, digits, space, '-', '_', '.'.
 */
static void emDisplayName(const char* in, char* out, size_t len) {
  size_t j = 0;
  for (size_t i = 0; in && in[i] && j < len - 1; i++) {
    const char c = in[i];
    out[j++] = (isalnum((unsigned char)c) || c == ' ' || c == '-' || c == '_' || c == '.') ? c : '-';
  }
  out[j] = '\0';
}

/** @return Meaning of an +SMTPSEND code (manual V1.05, AT+SMTPSEND). */
static const char* smtpCodeText(int code) {
  switch (code) {
    case 1:  return "sent";
    case 61: return "network error";
    case 62: return "DNS resolve error";
    case 63: return "SMTP TCP connection error";
    case 64: return "timeout of SMTP server response";
    case 65: return "SMTP server response error";
    case 66: return "not authenticated";
    case 67: return "authentication failed - check login and app password";
    case 68: return "bad recipient";
    default: return "unknown code";
  }
}

/** @return @c true if an email result is final (sent, or retrying cannot help). */
static bool emailSettled(int code) {
  return code == EM_OK || code == EM_DISABLED || code == EM_SETUP ||
         code == 66 || code == 67 || code == 68;
}

/**
 * @brief Wait for the AT+SMTPBODY "DOWNLOAD" data prompt.
 * @return 1 = prompt, -1 = command rejected, 0 = timeout.
 */
static int emWaitBodyPrompt(uint32_t timeoutMs) {
  const uint32_t t0 = millis();
  for (;;) {
    atRxPump();
    if (strstr(_atRxBuf, "DOWNLOAD")) return 1;
    if (atFinal(_atRxBuf) < 0) return -1;
    if (millis() - t0 >= timeoutMs) return 0;
    vTaskDelay(pdMS_TO_TICKS(5));
  }
}

/**
 * @brief One SMTP send attempt through the modem.
 * @return EM_OK, EM_LINK, EM_SETUP, or the +SMTPSEND failure code.
 */
static int smtpSendOnce(EmLog& L, const char* subject, const char* body) {
  if (!bearerActivate(2)) {
    emLogText(L, "No data bearer\n");
    return EM_LINK;
  }

  /* Buffer sizes = the modem's maximum lengths + 1 (manual: server 64, login 64/64,
     From and recipient address/name 48/48). */
  char server[65], user[65], pass[65], from[49], to[49], name[24], subj[48];
  emQuote(GetEmailServer().c_str(), server, sizeof(server));
  emQuote(GetEmailUser().c_str(),   user,   sizeof(user));
  emQuote(GetEmailPass().c_str(),   pass,   sizeof(pass));
  emQuote(GetEmailFrom().c_str(),   from,   sizeof(from));
  emQuote(GetEmailTo().c_str(),     to,     sizeof(to));
  emDisplayName(_deviceName,        name,   sizeof(name));
  emQuote(subject,                  subj,   sizeof(subj));
  const unsigned port = GetEmailPort();
  const int sslType = (port == 587) ? 2 : (port == 25 ? 0 : 1);  /* 2 = STARTTLS, 1 = SSL, 0 = none */

  /* TLS context 1, as for HTTPS: TLS 1.2, don't fail on the modem clock. */
  emCmd(L, "AT+CSSLCFG=\"sslversion\",1,3", nullptr, 3000);
  emCmd(L, "AT+CSSLCFG=\"ignorertctime\",1,1", nullptr, 3000);

  char cmd[200], shown[200];
  if (emCmd(L, "AT+EMAILCID=0", nullptr, 3000) != 1) return EM_SETUP;
  if (emCmd(L, "AT+EMAILTO=60", nullptr, 3000) != 1) return EM_SETUP;
  /* Context 1; empty CA list and certificate name = no certificate check (as AT+SHSSL=1,""). */
  snprintf(cmd, sizeof(cmd), "AT+EMAILSSL=%d,1,\"\",\"\"", sslType);
  if (emCmd(L, cmd, nullptr, 3000) != 1) return EM_SETUP;

  snprintf(cmd, sizeof(cmd), "AT+SMTPSRV=\"%s\",%u", server, port);
  if (emCmd(L, cmd, nullptr, 3000) != 1) return EM_SETUP;

  snprintf(cmd,   sizeof(cmd),   "AT+SMTPAUTH=1,\"%s\",\"%s\"", user, pass);
  snprintf(shown, sizeof(shown), "AT+SMTPAUTH=1,\"%s\",\"********\"", user);
  if (emCmd(L, cmd, shown, 3000) != 1) return EM_SETUP;

  snprintf(cmd, sizeof(cmd), "AT+SMTPFROM=\"%s\",\"%s\"", from, name);
  if (emCmd(L, cmd, nullptr, 3000) != 1) return EM_SETUP;

  /* Clear old To entries. "operation not allowed" just means there were none, so it is
     logged as information, not recorded as the failing step. */
  atSend("AT+SMTPRCPT=0");
  emLogReply(L, atWaitFinal(3000) == 1 ? "AT+SMTPRCPT=0 (clear To list)"
                                       : "AT+SMTPRCPT=0 (clear To list: none to clear, OK)", 1);
  snprintf(cmd, sizeof(cmd), "AT+SMTPRCPT=0,0,\"%s\",\"%s\"", to, to);
  if (emCmd(L, cmd, nullptr, 3000) != 1) return EM_SETUP;

  snprintf(cmd, sizeof(cmd), "AT+SMTPSUB=\"%s\"", subj);
  if (emCmd(L, cmd, nullptr, 3000) != 1) return EM_SETUP;

  /* Body: the message (ASCII) and a short signature, on ONE line.  The modem counts a
     CR LF pair as one body byte (seen on hardware: 90 bytes with 4 breaks -> it finished
     at 86), so it most likely stores bare line ends; Gmail normalises those after
     DKIM-signing and the recipient rejects the mail (550 5.7.30).  With no breaks there
     is nothing to normalise.  The break-counting below stays for safety (breaks = 0). */
  char plain[128], text[256];
  size_t k = 0;
  for (size_t i = 0; body && body[i] && k < sizeof(plain) - 1; i++) {
    const unsigned char c = (unsigned char)body[i];
    if (c == '\r') continue;
    plain[k++] = (c == '\n' || c == '\t') ? ' ' : ((c >= 0x20 && c <= 0x7E) ? (char)c : '?');
  }
  plain[k] = '\0';
  char draft[200];
  snprintf(draft, sizeof(draft), "%s -- Sent by %s over LTE", plain, name);
  size_t blen = 0, breaks = 0;
  for (size_t i = 0; draft[i] && blen < sizeof(text) - 2; i++) {
    if (draft[i] == '\n') { text[blen++] = '\r'; text[blen++] = '\n'; breaks++; }
    else text[blen++] = draft[i];
  }
  text[blen] = '\0';
  snprintf(cmd, sizeof(cmd), "AT+SMTPBODY=%u", (unsigned)(blen - breaks));
  atSend(cmd);
  const int pr = emWaitBodyPrompt(5000);
  if (pr != 1) {
    if (pr == 0) Serial1.write((uint8_t)0x1B);  /* ESC: leave data entry if the prompt was missed */
    emLogReply(L, cmd, pr < 0 ? -1 : 0);
    emNoteFail(cmd, pr < 0 ? -1 : 0);
    return EM_SETUP;
  }
  /* The modem counts body bytes and answers OK at exactly <len>. Bytes lost at 921600
     leave it waiting forever (seen on hardware), so: let it settle after the prompt,
     then send in small paced chunks with the UART drained between them. */
  vTaskDelay(pdMS_TO_TICKS(100));
  atRxReset();
  for (size_t off = 0; off < blen; off += 32) {
    const size_t n = (blen - off < 32) ? blen - off : 32;
    Serial1.write((const uint8_t*)text + off, n);
    Serial1.flush();
    vTaskDelay(pdMS_TO_TICKS(10));
  }
  const int br = atWaitFinal(15000);
  if (br != 1) {
    emLogReply(L, "AT+SMTPBODY data", br);
    emNoteFail("AT+SMTPBODY data", br);
    if (br == 0) {
      /* Still in data entry: the modem got fewer than <len> bytes. Feed spaces one at a
         time and count how many it takes to finish. That count says what went wrong:
         about <len> = the body never reached it; a few = bytes dropped on the UART. */
      const size_t rxBefore = _atRxTotal;
      size_t pad = 0;
      int fr = 0;
      while (pad < blen + 16 && fr == 0) {
        Serial1.write((uint8_t)' ');
        Serial1.flush();
        pad++;
        vTaskDelay(pdMS_TO_TICKS(15));
        atRxPump();
        fr = atFinal(_atRxBuf);
      }
      if (fr == 0) fr = atWaitFinal(2000);
      char note[96];
      snprintf(note, sizeof(note),
               "  body %u bytes, modem sent back %u, needed %u more space(s) -> %s\n",
               (unsigned)blen, (unsigned)rxBefore, (unsigned)pad,
               fr == 1 ? "OK" : (fr < 0 ? "ERROR" : "still no answer"));
      emLogText(L, note);
      snprintf(_emFailStep, sizeof(_emFailStep), "SMTPBODY: sent %u, modem needed %u more (%s)",
               (unsigned)blen, (unsigned)pad, fr == 1 ? "OK" : (fr < 0 ? "ERROR" : "no answer"));
      atFlush();
    }
    return EM_SETUP;
  }
  emLogReply(L, cmd, 1);

  /* Send: OK, then +SMTPSEND:<code> once the server has answered (EMAILTO bounds each wait). */
  atSend("AT+SMTPSEND");
  const bool got = atWaitURC("+SMTPSEND:", nullptr, 120000);
  emLogReply(L, "AT+SMTPSEND", got ? 1 : (atFinal(_atRxBuf) < 0 ? -1 : 0));
  if (!got) return EM_LINK;
  const char* p = strstr(_atRxBuf, "+SMTPSEND:");
  const int code = atoi(p + 10);
  atWaitFinal(1000);  /* consume a trailing OK, if any */
  return code;
}

/**
 * @brief Send an email (2 attempts for transient failures) and record the outcome.
 * @return EM_OK, EM_DISABLED, EM_LINK, EM_SETUP, or the +SMTPSEND failure code.
 */
static int doEmailSend(const char* subject, const char* body) {
  int code;
  char status[96];
  EmLog L;
  L.buf = (char*)malloc(EMAIL_LOG_SIZE);
  if (L.buf) L.buf[0] = '\0';
  diagStart("Email send");

  if (!GetEmailEnabled()) {
    code = EM_DISABLED;
    strlcpy(status, "Disabled", sizeof(status));
    emLogText(L, "Email is disabled in the settings.\n");
  } else if (!GetEmailServer().length() || !GetEmailUser().length() ||
             !GetEmailPass().length()   || !GetEmailTo().length()) {
    code = EM_DISABLED;
    snprintf(status, sizeof(status), "Not configured - missing:%s%s%s%s",
             GetEmailServer().length() ? "" : " server",
             GetEmailUser().length()   ? "" : " login",
             GetEmailPass().length()   ? "" : " password",
             GetEmailTo().length()     ? "" : " To");
    emLogText(L, status);
    emLogText(L, "\n");
  } else {
    Log(NOTIFY, "MAIL: sending \"%s\" to %s\n", subject, GetEmailTo().c_str());
    code = EM_LINK;
    for (uint8_t attempt = 1; attempt <= 2; attempt++) {
      if (attempt > 1) {
        Log(NOTIFY, "MAIL: retry\n");
        emLogText(L, "--- retry ---\n");
        vTaskDelay(pdMS_TO_TICKS(3000));
      }
      code = smtpSendOnce(L, subject, body);
      if (emailSettled(code)) break;
    }
    if (code == EM_OK)         strlcpy(status, "Sent (+SMTPSEND: 1)", sizeof(status));
    else if (code == EM_LINK)  strlcpy(status, "FAILED - no data link or no answer from the modem", sizeof(status));
    else if (code == EM_SETUP) snprintf(status, sizeof(status), "FAILED at %s", _emFailStep);
    else snprintf(status, sizeof(status), "FAILED - +SMTPSEND: %d (%s)", code, smtpCodeText(code));
  }

  const bool ok = (code == EM_OK);
  Log(ok ? NOTIFY : ERROR, "MAIL: %s\n", status);
  xSemaphoreTake(_mutex, portMAX_DELAY);
  strlcpy(_lastEmailSubj,   subject, sizeof(_lastEmailSubj));
  strlcpy(_lastEmailStatus, status,  sizeof(_lastEmailStatus));
  _lastEmailOk = ok;
  _lastEmailAt = millis();
  xSemaphoreGive(_mutex);
  emLogPublish(L, "Email send");
  return code;
}

/**
 * @brief Ask the modem for its email settings and each email command's syntax.
 *
 * Read and test (=?) queries only; nothing is sent.
 */
static void runEmailDiag() {
  static const char* const cmds[] = {
    "AT+CNACT?",      /* data bearer (EMAILCID 0 = PDP context 0) */
    "AT+CCLK?",       /* modem clock (TLS) */
    "AT+EMAILCID?",
    "AT+EMAILTO?",
    "AT+EMAILSSL=?",  /* exact SSL syntax */
    "AT+EMAILSSL?",
    "AT+SMTPSRV=?",
    "AT+SMTPAUTH=?",
    "AT+SMTPFROM=?",
    "AT+SMTPRCPT=?",
    "AT+SMTPSUB=?",
    "AT+SMTPBODY=?",
    "AT+SMTPSEND=?",
    "AT+SMTPCS=?",
  };
  EmLog L;
  L.buf = (char*)malloc(EMAIL_LOG_SIZE);
  if (L.buf) L.buf[0] = '\0';
  emLogText(L, "Email diagnostics (syntax queries, nothing is sent)\n");
  for (size_t i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++)
    emCmd(L, cmds[i], nullptr, 4000);
  emLogPublish(L, "Email diagnostics");
  Log(NOTIFY, "MAIL diag: done\n");
}

/* ── GNSS ──────────────────────────────────────────────────────────────── */

/** @brief Power on the GNSS receiver (AT+CGNSPWR=1). */
static bool gpsStart() {
  Log(NOTIFY, "GPS: power on\n");
  const bool ok = atCmd("AT+CGNSPWR=1", 5000);
  _gpsEnabled   = ok;
  _gpsSuspended = false;
  if (!ok) Log(ERROR, "GPS: power on failed (%s)\n", atResp());
  return ok;
}

/** @brief Power off the GNSS receiver (AT+CGNSPWR=0) and clear fix flags. */
static void gpsStop() {
  Log(NOTIFY, "GPS: power off\n");
  atCmd("AT+CGNSPWR=0", 5000);
  _gpsEnabled   = false;
  _gpsSuspended = false;
  _gpsFix       = false;
}

/**
 * @brief Pause the GNSS receiver while a data job runs.
 *
 * Precaution: the SIM7070 shares its RF front end between GNSS and LTE, so
 * the receiver is kept off for the few seconds a job takes.
 *
 * @return @c true if the receiver was paused (call gpsResume() afterwards).
 */
static bool gpsSuspend() {
  if (!_gpsEnabled || _gpsSuspended) return false;
  atCmd("AT+CGNSPWR=0", 5000);
  _gpsSuspended = true;
  return true;
}

/** @brief Undo gpsSuspend(). */
static void gpsResume() {
  if (!_gpsSuspended) return;
  _gpsSuspended = false;
  if (!atCmd("AT+CGNSPWR=1", 5000)) {
    Log(ERROR, "GPS: resume failed (%s)\n", atResp());
    _gpsEnabled = false;  /* gpsApplyRequest() will retry */
    _gpsRetryAt = millis() + GPS_RETRY_MS;
  }
}

/** @brief Apply GPSenable() requests and keep the receiver in the wanted state. */
static void gpsApplyRequest() {
  if (_gpsEnableRequest) {
    _gpsEnableRequest = false;
    _gpsWanted        = _gpsEnableValue;
    _gpsRetryAt       = millis();
  }
  if (_gpsWanted && !_gpsEnabled && timeReached(_gpsRetryAt)) {
    if (!gpsStart()) _gpsRetryAt = millis() + GPS_RETRY_MS;
  } else if (!_gpsWanted && _gpsEnabled) {
    gpsStop();
  }
}

/**
 * @brief Poll AT+CGNSINF and update GPS position globals.
 *
 * +CGNSINF response fields (Table 8-1 of AT manual):
 *   1=run status, 2=fix status, 3=UTC, 4=lat, 5=lon, 6=alt(m), 7=speed(km/h), 8=course.
 * Position globals (_gpsLat etc.) are only updated when fix status == 1.
 */
static void gpsPoll() {
  if (!atCmd("AT+CGNSINF", 3000)) return;
  const char* p = strstr(_atRxBuf, "+CGNSINF:");
  if (!p) return;
  p += 9;
  while (*p == ' ') p++;
  p = strchr(p, ','); if (!p) return; p++;   /* skip field 1 (run status) */
  const int fixStatus = atoi(p);
  p = strchr(p, ','); if (!p) return; p++;   /* skip fix status field */
  p = strchr(p, ','); if (!p) return; p++;   /* skip UTC time field */
  const float lat = atof(p);
  p = strchr(p, ','); if (!p) return; p++;
  const float lon = atof(p);
  p = strchr(p, ','); if (!p) return; p++;
  const float alt = atof(p);
  p = strchr(p, ','); if (!p) return; p++;
  const float spd = atof(p);
  p = strchr(p, ','); if (!p) return; p++;
  const float hdg = atof(p);

  const bool fix = (fixStatus == 1);
  _gpsFix = fix;
  if (fix) {
    _gpsLat     = lat;
    _gpsLon     = lon;
    _gpsAlt     = alt;
    _gpsSpeed   = spd;
    _gpsHeading = hdg;
  }
  Log(LOG, "GPS: fix=%d lat=%.6f lon=%.6f alt=%.1f spd=%.1f km/h\n",
      fix, fix ? (double)lat : 0.0, fix ? (double)lon : 0.0,
      fix ? (double)alt : 0.0, fix ? (double)spd : 0.0);
}

/* ── Pushover via HTTPS ────────────────────────────────────────────────── */

#define POVR_DISABLED (-1)  /**< doHTTPPushover(): Pushover is turned off in config */

/** @return @c true if a Pushover result is final (delivered, or retrying cannot help). */
static bool povrSettled(int status) {
  return status == 200 || status == POVR_DISABLED || (status >= 400 && status < 500);
}

/**
 * @brief Send a Pushover notification over HTTPS (2 attempts).
 *
 * HTTP 4xx is not retried (auth/client errors won't self-heal).  Updates
 * _lastPovrTitle, _lastPovrOk and _lastPovrStatus on completion.
 *
 * @param title   Notification title.
 * @param message Notification body.
 * @return HTTP status (200 = delivered), POVR_DISABLED, or 0 on a modem/link failure.
 */
static int doHTTPPushover(const char* title, const char* message) {
  if (!GetPushoverEnabled()) {
    Log(NOTIFY, "POVR: disabled\n");
    xSemaphoreTake(_mutex, portMAX_DELAY);
    strlcpy(_lastPovrTitle,  title,      sizeof(_lastPovrTitle));
    _lastPovrOk = false;
    strlcpy(_lastPovrStatus, "Disabled", sizeof(_lastPovrStatus));
    xSemaphoreGive(_mutex);
    return POVR_DISABLED;
  }

  Log(NOTIFY, "POVR: sending \"%s\"\n", title);

  int status = 0;
  for (uint8_t attempt = 1; attempt <= 2; attempt++) {
    if (attempt > 1) {
      Log(NOTIFY, "POVR: retry\n");
      vTaskDelay(pdMS_TO_TICKS(2000));
    }
    if (!bearerActivate(2)) {
      Log(ERROR, "POVR: no data bearer\n");
      status = 0;
      continue;
    }
    if (!shConnect()) {
      status = 0;
      continue;
    }
    status = shPost(title, message);
    shDisconnect();
    if (povrSettled(status)) break;
    Log(ERROR, "POVR: attempt %d failed (HTTP %d)\n", attempt, status);
  }

  const bool ok = (status == 200);
  char statusStr[40];
  if (ok)               strlcpy(statusStr, "OK", sizeof(statusStr));
  else if (status == 0) strlcpy(statusStr, "FAILED (no link)", sizeof(statusStr));
  else                  snprintf(statusStr, sizeof(statusStr), "FAILED (HTTP %d)", status);

  Log(ok ? NOTIFY : ERROR, "POVR: %s \"%s\"\n", ok ? "OK" : statusStr, title);

  xSemaphoreTake(_mutex, portMAX_DELAY);
  strlcpy(_lastPovrTitle,  title,     sizeof(_lastPovrTitle));
  _lastPovrOk = ok;
  strlcpy(_lastPovrStatus, statusStr, sizeof(_lastPovrStatus));
  xSemaphoreGive(_mutex);
  return status;
}

/**
 * @brief Build and send a status Pushover notification.
 *
 * Message format: "<deviceName> Batt: XX.X% @ X.XXV RSSI: -XX dBm".
 *
 * @param isStartup @c true for the boot notification; @c false for heartbeat.
 * @return Result of doHTTPPushover().
 */
static int sendStatusNotify(bool isStartup) {
  char msg[160];
  if (_rssi != 0) {
    snprintf(msg, sizeof(msg),
      "%s Batt: %.1f%% @ %.2fV RSSI: %d dBm",
      _deviceName, GetCellSoC(), GetCellV(), (int)_rssi);
  } else {
    snprintf(msg, sizeof(msg),
      "%s Batt: %.1f%% @ %.2fV RSSI: N/A",
      _deviceName, GetCellSoC(), GetCellV());
  }
  return doHTTPPushover(isStartup ? "LTE Online - Boot" : "LTE Heartbeat", msg);
}

/* ── Heartbeat schedule ────────────────────────────────────────────────── */

/** @return Heartbeat period from config (minimum 1 minute). */
static uint32_t hbPeriodMs() {
  uint32_t mins = GetHeartbeatMins();
  if (mins < 1) mins = 1;
  return mins * 60000UL;
}

/** @return millis() at which the next heartbeat is due (follows config changes). */
static uint32_t hbDueAt() {
  if (_hbRetryPending) return _hbRetryAt;
  if (!_hbEverSent)    return millis();  /* boot notice: due now */
  return _hbLastMs + hbPeriodMs();
}

static bool hbIsDue() { return timeReached(hbDueAt()); }

/** @brief Refresh the countdown shown by CellNextHeartbeatSecs(). */
static void hbUpdateCountdown() {
  const int32_t d = (int32_t)(hbDueAt() - millis());
  _nextHbSecs = d > 0 ? (uint32_t)d / 1000UL : 0;
}

/**
 * @brief Send the boot notice or heartbeat and schedule the next one.
 *
 * On a transient failure the retry comes after HB_RETRY_MS, doubling up to
 * one full period.
 *
 * @return @c false if it failed for a transient (link) reason.
 */
static bool sendHeartbeat() {
  const bool paused = gpsSuspend();
  const int  st     = sendStatusNotify(_bootNotifyPending);
  if (paused) gpsResume();

  if (povrSettled(st)) {
    _bootNotifyPending = false;
    _hbEverSent        = true;
    _hbLastMs          = millis();
    _hbRetryPending    = false;
    _hbFails           = 0;
    if (st == 200) _linkFailStreak = 0;
    return true;
  }
  if (_hbFails < 5) _hbFails++;
  const uint32_t retry = umin32(HB_RETRY_MS << (_hbFails - 1), hbPeriodMs());
  _hbRetryAt      = millis() + retry;
  _hbRetryPending = true;
  Log(ERROR, "Cell: heartbeat failed -- retry in %lu min\n", (unsigned long)(retry / 60000UL));
  return false;
}

/* ── Job processing ────────────────────────────────────────────────────── */

/** @return @c true if the queue holds a job that may run now (not held for back-off). */
static bool jobsReady() {
  if (uxQueueMessagesWaiting(_jobQueue) == 0) return false;
  if (_jobSeq != _jobHoldSeq) return true;  /* a new job arrived since the hold was set */
  return timeReached(_jobHoldUntil);
}

/**
 * @brief Deliver queued jobs in order.
 *
 * A job that fails transiently is put back at the head of the queue and
 * processing stops so the caller can repair the link.  The first retry is
 * immediate (after the repair); later ones are held back JOB_RETRY_MS,
 * doubling up to JOB_RETRY_MAX_MS.  After JOB_MAX_TRIES the job is dropped.
 *
 * @return @c false if a job failed for a transient reason.
 */
static bool processJobs() {
  if (!jobsReady()) return true;
  const bool paused = gpsSuspend();
  bool ok = true;
  CellJob job;
  UBaseType_t n = uxQueueMessagesWaiting(_jobQueue);
  while (n-- > 0 && xQueueReceive(_jobQueue, &job, 0) == pdTRUE) {
    bool done = true, sent = false;
    if (job.type == JOB_PUSHOVER) {
      const int st = doHTTPPushover(job.title, job.message);
      done = povrSettled(st);
      sent = (st == 200);
    } else if (job.type == JOB_SMS) {
      done = sent = doSMSSend(job.title, job.message);
    } else if (job.type == JOB_SMSDIAG) {
      runSmsDiag();
    } else if (job.type == JOB_EMAIL) {
      const int code = doEmailSend(job.title, job.message);
      done = emailSettled(code);
      sent = (code == EM_OK);
    } else if (job.type == JOB_EMAILDIAG) {
      runEmailDiag();
    }
    if (done) {
      _linkFailStreak = 0;
      if (job.tag && _jobDone) _jobDone(job.tag, sent);
      continue;
    }

    job.tries++;
    if (job.tries >= JOB_MAX_TRIES) {
      Log(ERROR, "Cell: giving up on \"%s\" after %d tries\n", job.title, job.tries);
      if (job.tag && _jobDone) _jobDone(job.tag, false);
    } else {
      const uint32_t hold = (job.tries < 2) ? 0
                          : umin32(JOB_RETRY_MS << (job.tries - 2), JOB_RETRY_MAX_MS);
      _jobHoldUntil = millis() + hold;
      _jobHoldSeq   = _jobSeq;
      if (xQueueSendToFront(_jobQueue, &job, 0) == pdTRUE)
        Log(NOTIFY, "Cell: \"%s\" will be retried (try %d/%d) in %lu s\n",
            job.title, job.tries + 1, JOB_MAX_TRIES, (unsigned long)(hold / 1000UL));
      else {
        Log(ERROR, "Cell: queue full -- \"%s\" dropped\n", job.title);
        if (job.tag && _jobDone) _jobDone(job.tag, false);
      }
    }
    ok = false;
    break;
  }
  if (paused) gpsResume();
  return ok;
}

/** @return millis() at which a sleeping (duty-cycle) modem must wake. */
static uint32_t dutyWakeAt() {
  uint32_t t = hbDueAt();
  if (uxQueueMessagesWaiting(_jobQueue) > 0 && (int32_t)(_jobHoldUntil - t) < 0) t = _jobHoldUntil;
  return t;
}

/**
 * @brief Repair the data link in place without restarting the modem.
 *
 * Closes any HTTPS session, cycles PDP context 0, waits for registration,
 * re-checks the clock and brings the bearer back up.
 *
 * @return @c true if the bearer is active again.
 */
static bool linkRecover() {
  Log(NOTIFY, "Cell: repairing data link\n");
  setStatus("Recovering");
  shCleanup();
  bearerDeactivate();
  const uint32_t t0 = millis();
  uint8_t eps;
  while ((eps = getEPSReg()) != 1 && eps != 5) {
    if (millis() - t0 > 60000UL) {
      Log(ERROR, "Cell: not registered (CEREG=%d) -- in-place repair failed\n", eps);
      return false;
    }
    vTaskDelay(pdMS_TO_TICKS(2000));
  }
  readCSQ();
  clockInit();
  const bool ok = bearerActivate(3);
  setStatus(ok ? "Connected" : "No data");
  Log(ok ? NOTIFY : ERROR, "Cell: link repair %s\n", ok ? "OK" : "FAILED");
  return ok;
}

/* ── Cellular task (Core 0) ────────────────────────────────────────────── */

static volatile CellState _cellState = CS_BOOT;

/**
 * @brief Return a human-readable label for a state machine state.
 * @param s State enum value.
 * @return String literal describing the state.
 */
static const char* stateLabel(CellState s) {
  switch (s) {
    case CS_BOOT:        return "Booting modem";
    case CS_INIT:        return "Initialising";
    case CS_SET_APN:     return "Setting APN";
    case CS_WAIT_REG:    return "Searching network";
    case CS_ENABLE_GPRS: return "Enabling data";
    case CS_CHECK_SIM:   return "Reading SIM";
    case CS_CONNECTING:  return "Connecting";
    case CS_CONNECTED:   return "Connected";
    case CS_IDLE:        return "Online";
    case CS_POWER_DOWN:  return "Powering down";
    case CS_SLEEP_WAIT:  return "Sleeping";
    case CS_WATCHDOG:    return "Watchdog";
    case CS_ERROR:       return "Error";
    default:             return "Unknown";
  }
}

/**
 * @brief Main cellular task body — state machine loop.
 *
 * Runs forever on Core 0.  State transitions:
 *   BOOT → INIT → SET_APN → WAIT_REG → ENABLE_GPRS → CHECK_SIM → CONNECTING → CONNECTED → IDLE
 *   IDLE → POWER_DOWN → SLEEP_WAIT → BOOT   (duty-cycle mode, GPS off)
 *   IDLE → IDLE                             (always-on mode, GPS on)
 *   Any failure → ERROR → BOOT with soft restart, then power cycle; after
 *   6 failures the modem is switched off for FAIL_SLEEP_MS.
 *
 * @param pv Unused FreeRTOS task parameter.
 */
static void cellTask_full(void* pv) {
  CellState state         = CS_BOOT;
  uint8_t   retries       = 0;
  uint8_t   bootFailCount = 0;
  uint32_t  stateT0       = 0;
  uint32_t  seenJobSeq    = 0;
  uint32_t  nextLinkCheck = 0;
  uint32_t  nextGpsPoll   = 0;
  uint32_t  nextCsq       = 0;

  for (;;) {
    _cellState = state;
    hbUpdateCountdown();
    switch (state) {

      case CS_BOOT: {
        Log(NOTIFY, "Cell: booting modem\n");
        setStatus("Starting");
        modemPinsIdle();
        bool up = modemProbe();
        if (up && _restartLevel == 1) {
          Log(NOTIFY, "Cell: soft restart (AT+CFUN=1,1)\n");
          up = modemSoftRestart();
        } else if (up && _restartLevel >= 2) {
          Log(NOTIFY, "Cell: power cycling modem\n");
          _modemKnownOff = modemPowerOff();
          vTaskDelay(pdMS_TO_TICKS(3000));
          up = modemProbe();  /* still on if the power-off did not take */
        }
        _restartLevel = 0;
        if (!up && !_modemKnownOff) {
          /* On but hung, or off: RST is harmless if off and clears a hang. */
          Log(NOTIFY, "Cell: no response -- RST pulse\n");
          modemResetPulse();
          up = modemWaitReady(10000);
        }
        if (!up) {
          Log(NOTIFY, "Cell: PWRKEY power on\n");
          fona.powerOn(FONA_PWRKEY);
          up = modemWaitReady(15000);
        }
        _modemKnownOff = false;
        if (!up) {
          Log(ERROR, "Cell: modem not responding\n");
          state = CS_ERROR;
          break;
        }
        Log(NOTIFY, "Cell: modem responding at %lu baud\n", (unsigned long)_baud);
        _lteOn  = true;
        retries = 0;
        state   = CS_INIT;
        break;
      }

      case CS_INIT:
        if (!fona.begin(Serial1)) {  /* AT handshake + ATE0 */
          Log(ERROR, "Cell: modem init failed (attempt %d/3)\n", retries + 1);
          if (++retries >= 3) { state = CS_ERROR; break; }
          modemSoftRestart();
          break;
        }
        _lteOn = true;
        atCmd("AT+CMEE=2", 2000);
        /* Let the modem finish starting (SIM ready) before reading its settings */
        for (uint8_t i = 0; i < 15; i++) {
          if (atCmd("AT+CPIN?", 2000) && strstr(_atRxBuf, "READY")) break;
          vTaskDelay(pdMS_TO_TICKS(1000));
        }
        /* GNSS and LTE share one radio on the SIM7070: with GNSS on, LTE cannot
           search (CSQ stays 99). GPS is switched back on once online. */
        atCmd("AT+CGNSPWR=0", 5000);
        _gpsEnabled = false;
        if (!lteModeOk()) {
          if (!_modeWritten) {
            /* NVRAM settings: written once, applied by a restart */
            Log(NOTIFY, "Cell: saving LTE-only Cat-M1/NB-IoT mode -- restarting modem\n");
            if (!atCmd("AT+CNMP=38", 5000)) Log(ERROR, "Cell: AT+CNMP=38 -> %s\n", atResp());
            if (!atCmd("AT+CMNB=3", 5000))  Log(ERROR, "Cell: AT+CMNB=3 -> %s\n", atResp());
            _modeWritten = true;
            modemSoftRestart();
            break;  /* re-run CS_INIT */
          }
          Log(ERROR, "Cell: LTE mode not confirmed -- continuing\n");
        }
        atCmd("AT+CTZU=1", 2000);  /* before attach, so network time (NITZ) is applied */
        Log(NOTIFY, "Cell: LTE Cat-M1+NB-IoT configured\n");
        retries = 0;
        state   = CS_SET_APN;
        break;

      case CS_SET_APN: {
        if (!(atCmd("AT+CPIN?", 5000) && strstr(_atRxBuf, "READY"))) {
          /* SIM can take a few seconds after a restart */
          Log(ERROR, "Cell: SIM not ready (%s)\n", atResp());
          if (++retries > 10) { setStatus("SIM error"); state = CS_ERROR; break; }
          vTaskDelay(pdMS_TO_TICKS(2000));
          break;
        }
        readCCID();
        Log(NOTIFY, "Cell: setting APN hologram\n");
        fona.setNetworkSettings(F("hologram"));  /* AT+CGDCONT=1,"IP","hologram" */
        if (!atCmd("AT+CNCFG=0,1,\"hologram\"", 3000))
          Log(LOG, "Cell: AT+CNCFG not applied (%s)\n", atResp());
        /* AT+COPS=0 forces a deregister + full rescan (it dropped a working
           registration before). Only send it if the modem is NOT already in
           automatic operator mode; "+COPS: 0" means it is. */
        if (atCmd("AT+COPS?", 3000) && !strstr(_atRxBuf, "+COPS: 0")) {
          Log(NOTIFY, "Cell: %s -- switching to automatic operator selection\n", atResp());
          atCmd("AT+COPS=0", 60000);
        }
        retries = 0;
        stateT0 = millis();
        state   = CS_WAIT_REG;
        break;
      }

      case CS_WAIT_REG: {
        const uint8_t eps = getEPSReg();
        const uint8_t csq = readCSQ();
        /* Registered is enough: the SIM7070 can report CSQ=99 while registered
           on Cat-M1 (seen in the field), and waiting on it lost a good link. */
        if (eps == 1 || eps == 5) {
          Log(NOTIFY, "Cell: LTE registered (%s, CSQ=%d) after %lu s\n",
              eps == 5 ? "roaming" : "home", csq,
              (unsigned long)((millis() - stateT0) / 1000UL));
          retries = 0;
          state   = CS_ENABLE_GPRS;
          break;
        }
        if (millis() - stateT0 > REG_TIMEOUT_MS) {
          Log(ERROR, "Cell: registration timed out (CEREG=%d CSQ=%d)\n", eps, csq);
          logRegDiag();
          setStatus("No signal");
          state = CS_ERROR;
          break;
        }
        if (retries++ % 10 == 0) {
          Log(NOTIFY, "Cell: CEREG=%d  CSQ=%d  (%lu s)\n", eps, csq,
              (unsigned long)((millis() - stateT0) / 1000UL));
          if (atCmd("AT+COPS?", 3000)) Log(LOG, "Cell: %s\n", atResp());
        }
        setStatus("Searching...");
        vTaskDelay(pdMS_TO_TICKS(2000));
        break;
      }

      case CS_ENABLE_GPRS:
        Log(NOTIFY, "Cell: initialising clock and data bearer\n");
        clockInit();
        if (!bearerActivate(4)) {
          Log(ERROR, "Cell: bearer FAILED\n");
          setStatus("No data");
          state = CS_ERROR;
          break;
        }
        state = CS_CHECK_SIM;
        break;

      case CS_CHECK_SIM:
        logModemDiag();
        retries = 0;
        state   = CS_CONNECTING;
        break;

      case CS_CONNECTING:
        if (bearerIsActive()) {
          _lteConnected = true;
          setStatus("Connected");
          Log(NOTIFY, "Cell: data bearer confirmed\n");
          state = CS_CONNECTED;
        } else if (++retries > 2 || !bearerActivate(2)) {
          Log(ERROR, "Cell: bearer lost during connect\n");
          setStatus("No network");
          state = CS_ERROR;
        }
        break;

      case CS_CONNECTED:
        bootFailCount   = 0;
        _linkFailStreak = 0;
        _lteConnected   = true;
        nextLinkCheck   = millis() + BEARER_CHECK_MS;
        nextGpsPoll     = millis();
        nextCsq         = millis() + CSQ_POLL_MS;
        state = CS_IDLE;
        break;

      case CS_IDLE: {
        gpsApplyRequest();

        seenJobSeq = _jobSeq;
        bool linkOk = processJobs();
        if (linkOk && hbIsDue()) linkOk = sendHeartbeat();

        if (!linkOk) {
          if (++_linkFailStreak >= LINK_FAIL_LIMIT) {
            Log(ERROR, "Cell: %d failed deliveries -- restarting modem\n", _linkFailStreak);
            _linkFailStreak = 0;
            state = CS_ERROR;
            break;
          }
          if (!linkRecover()) { state = CS_ERROR; break; }
          break;  /* stay in CS_IDLE: retry pending work now */
        }

        if (!_gpsWanted) {  /* duty-cycle mode: work done -> modem off */
          state = CS_POWER_DOWN;
          break;
        }

        /* Always-on mode housekeeping */
        if (timeReached(nextLinkCheck)) {
          nextLinkCheck = millis() + BEARER_CHECK_MS;
          if (!isRegistered() || !bearerIsActive()) {
            Log(NOTIFY, "Cell: registration/bearer lost -- repairing\n");
            if (!linkRecover()) { state = CS_ERROR; break; }
          }
        }
        if (_gpsEnabled && !_gpsSuspended && timeReached(nextGpsPoll)) {
          gpsPoll();
          nextGpsPoll = millis() + GPS_POLL_MS;
        }
        if (timeReached(nextCsq)) {
          readCSQ();
          nextCsq = millis() + CSQ_POLL_MS;
        }

        /* Idle up to 1 s; an empty queue wakes at once when a job arrives. */
        if (uxQueueMessagesWaiting(_jobQueue) == 0) {
          CellJob peek;
          xQueuePeek(_jobQueue, &peek, pdMS_TO_TICKS(1000));
        } else {
          vTaskDelay(pdMS_TO_TICKS(1000));  /* held job: don't spin */
        }
        break;
      }

      case CS_POWER_DOWN:
        _lteConnected  = false;
        _wakeRequested = false;
        if (_jobSeq != seenJobSeq || _gpsEnableRequest) {
          /* A job or GPS request arrived after the last pass: handle it first. */
          _lteConnected = true;
          state = CS_IDLE;
          break;
        }
        Log(NOTIFY, "Cell: powering down\n");
        if (_gpsEnabled) gpsStop();
        _modemKnownOff = modemPowerOff();
        _lteOn = false;
        setStatus("Sleeping");
        state = CS_SLEEP_WAIT;
        break;

      case CS_SLEEP_WAIT: {
        uint32_t wakeAt = _failSleep ? _failSleepUntil : dutyWakeAt();
        int32_t  left   = (int32_t)(wakeAt - millis());
        Log(NOTIFY, "Cell: modem off -- next wake in %ld min\n",
            left > 0 ? (long)((left + 59999L) / 60000L) : 0L);
        for (;;) {
          hbUpdateCountdown();
          wakeAt = _failSleep ? _failSleepUntil : dutyWakeAt();
          left   = (int32_t)(wakeAt - millis());
          if (left <= 0)      { Log(NOTIFY, "Cell: scheduled wake\n"); break; }
          if (_wakeRequested) { Log(NOTIFY, "Cell: on-demand wake (job queued)\n"); break; }
          if (_gpsEnableRequest && _gpsEnableValue) { Log(NOTIFY, "Cell: wake for GPS\n"); break; }
          vTaskDelay(pdMS_TO_TICKS(left < 500 ? left : 500));
        }
        _failSleep = false;
        retries    = 0;
        state      = CS_BOOT;
        break;
      }

      case CS_WATCHDOG:  /* fall through */

      case CS_ERROR: {
        _lteConnected = false;
        _gpsEnabled   = false;  /* receiver state is lost with the restart; */
        _gpsSuspended = false;  /* _gpsWanted brings it back once online    */
        _gpsFix       = false;
        bootFailCount++;
        if (bootFailCount >= 6) {
          const uint32_t pause = umin32(FAIL_SLEEP_MS, hbPeriodMs());
          Log(ERROR, "Cell: %d consecutive failures -- modem off for %lu min\n",
              bootFailCount, (unsigned long)(pause / 60000UL));
          setStatus("Boot failed");
          _modemKnownOff  = modemProbe() ? modemPowerOff() : false;
          _lteOn          = false;
          bootFailCount   = 0;
          _wakeRequested  = false;
          _failSleep      = true;
          _failSleepUntil = millis() + pause;
          state = CS_SLEEP_WAIT;
          break;
        }
        _restartLevel = (bootFailCount >= 3) ? 2 : 1;
        const uint32_t backoff = (uint32_t)bootFailCount * 10000UL;
        Log(ERROR, "Cell: error (%d/6) -- %s in %lu s\n", bootFailCount,
            _restartLevel == 2 ? "power cycle" : "modem restart", (unsigned long)(backoff / 1000UL));
        setStatus("Error");
        vTaskDelay(pdMS_TO_TICKS(backoff));
        retries = 0;
        state   = CS_BOOT;
        break;
      }
    }
  }
}

static void cellTask(void* p) { cellTask_full(p); }

/* ── Public API ────────────────────────────────────────────────────────── */

/** @brief Create queue/mutex, release modem pins, start Serial1, and pin the cellular task to Core 0. */
void CellTaskStart() {
  _mutex    = xSemaphoreCreateMutex();
  _jobQueue = xQueueCreate(JOB_QUEUE_LEN, sizeof(CellJob));
  modemPinsIdle();
  Serial1.setRxBufferSize(4096);  /* 921600 baud fills 1 KB in ~11 ms */
  Serial1.begin(CELL_BAUD, SERIAL_8N1, RXD2, TXD2);
  _baud = CELL_BAUD;
  extern String GetUniqueName();
  strlcpy(_deviceName, GetUniqueName().c_str(), sizeof(_deviceName));
  xTaskCreatePinnedToCore(cellTask, "cell", 8192, NULL, 1, NULL, 0);
  Log(NOTIFY, "Cell task started on core 0 -- device: %s\n", _deviceName);
}

/** @brief Queue a job (non-blocking) and wake the modem if it is not online. */
static bool enqueueJob(uint8_t type, const char* a, const char* b, const char* tag,
                       uint16_t cookie = 0) {
  if (!_jobQueue) return false;
  CellJob job = {};
  job.type = type;
  job.tag  = cookie;
  strlcpy(job.title,   a ? a : "", sizeof(job.title));
  strlcpy(job.message, b ? b : "", sizeof(job.message));
  if (xQueueSend(_jobQueue, &job, 0) != pdTRUE) {
    Log(ERROR, "%s: queue full\n", tag);
    return false;
  }
  _jobSeq = _jobSeq + 1;
  if (!_lteConnected) {
    _wakeRequested = true;
    Log(NOTIFY, "%s: queued, waking modem\n", tag);
  }
  return true;
}

/** @brief Queue a Pushover job (non-blocking).  Wakes the modem if sleeping. */
bool Pushover(const char* title, const char* message) {
  return enqueueJob(JOB_PUSHOVER, title, message, "POVR");
}

/** @brief Queue an SMS job (non-blocking).  Wakes the modem if sleeping. */
bool SendTextMsg(const char* number, const char* message) {
  return enqueueJob(JOB_SMS, number, message, "SMS");
}

/** @brief Pushover() with a caller tag reported to the CellSetJobDoneHandler() callback. */
bool PushoverTagged(const char* title, const char* message, uint16_t tag) {
  return enqueueJob(JOB_PUSHOVER, title, message, "POVR", tag);
}

/** @brief SendTextMsg() with a caller tag reported to the CellSetJobDoneHandler() callback. */
bool SendTextMsgTagged(const char* number, const char* message, uint16_t tag) {
  return enqueueJob(JOB_SMS, number, message, "SMS", tag);
}

/** @brief Queue the SMS diagnostic (wakes the modem if needed).  Result via CellDiag(). */
bool CellSmsDiagRequest() {
  diagStart("SMS diagnostics");  /* before queuing, so a fast run cannot be overwritten */
  if (enqueueJob(JOB_SMSDIAG, "SMS diag", "", "SMSDIAG")) return true;
  diagPublish("SMS diagnostics", "Not run: the job queue is full.\n");
  return false;
}

/** @brief Queue an email to the configured recipient (non-blocking).  Wakes the modem if sleeping. */
bool Email(const char* subject, const char* body) {
  return enqueueJob(JOB_EMAIL, subject, body, "MAIL");
}

/** @brief Email() with a caller tag reported to the CellSetJobDoneHandler() callback. */
bool EmailTagged(const char* subject, const char* body, uint16_t tag) {
  return enqueueJob(JOB_EMAIL, subject, body, "MAIL", tag);
}

/** @brief Queue the email diagnostic (wakes the modem if needed).  Result via CellDiag(). */
bool CellEmailDiagRequest() {
  diagStart("Email diagnostics");  /* before queuing, so a fast run cannot be overwritten */
  if (enqueueJob(JOB_EMAILDIAG, "Email diag", "", "MAILDIAG")) return true;
  diagPublish("Email diagnostics", "Not run: the job queue is full.\n");
  return false;
}

/** @brief Copy the shared diagnostics output (state 0 empty, 1 running, 2 done). */
void CellDiag(char* out, size_t len, char* titleOut, size_t titleLen, uint8_t* state, uint32_t* ageMs) {
  xSemaphoreTake(_mutex, portMAX_DELAY);
  strlcpy(out, _diag, len);
  strlcpy(titleOut, _diagTitle, titleLen);
  *state = _diagState;
  *ageMs = _diagAt ? millis() - _diagAt : 0;
  xSemaphoreGive(_mutex);
}

/** @brief Clear the shared diagnostics output.  A run in progress still publishes when it ends. */
void CellDiagClear() {
  xSemaphoreTake(_mutex, portMAX_DELAY);
  if (_diagState != 1) {
    _diag[0]      = '\0';
    _diagTitle[0] = '\0';
    _diagState    = 0;
    _diagAt       = 0;
  }
  xSemaphoreGive(_mutex);
}

/** @brief Copy the last email subject, outcome and status (age 0 = none yet). */
void CellLastEmail(char* subjOut, size_t subjLen, bool* okOut, char* statusOut, size_t statusLen,
                   uint32_t* ageMs) {
  xSemaphoreTake(_mutex, portMAX_DELAY);
  strlcpy(subjOut,   _lastEmailSubj,   subjLen);
  strlcpy(statusOut, _lastEmailStatus, statusLen);
  *okOut = _lastEmailOk;
  *ageMs = _lastEmailAt ? millis() - _lastEmailAt : 0;
  xSemaphoreGive(_mutex);
}

/** @brief Copy the last SMS destination, outcome and status (age 0 = none yet). */
void CellLastSms(char* toOut, bool* okOut, char* statusOut, uint32_t* ageMs) {
  xSemaphoreTake(_mutex, portMAX_DELAY);
  strlcpy(toOut, _lastSmsTo, 24);
  *okOut = _lastSmsOk;
  strlcpy(statusOut, _lastSmsStatus, 96);
  *ageMs = _lastSmsAt ? millis() - _lastSmsAt : 0;
  xSemaphoreGive(_mutex);
}

/** @brief Register the delivery callback for tagged jobs (one handler; nullptr to clear). */
void CellSetJobDoneHandler(CellJobDoneFn fn) { _jobDone = fn; }

/** @return Free slots in the job queue. */
uint8_t CellJobsFree() {
  return _jobQueue ? (uint8_t)uxQueueSpacesAvailable(_jobQueue) : 0;
}

/** @brief Request GPS receiver enable/disable (applied in CS_IDLE; wakes a sleeping modem). */
void GPSenable(bool on) {
  _gpsEnableValue   = on;
  _gpsEnableRequest = true;
}

bool   CellIsOn()        { return _lteOn; }
bool   CellIsConnected() { return _lteConnected; }
int8_t CellSig()         { return _rssi; }
String CellStateStr()    { return String(stateLabel(_cellState)); }

String CellStatString() {
  xSemaphoreTake(_mutex, portMAX_DELAY);
  String s(_statusStr);
  xSemaphoreGive(_mutex);
  return s;
}

String CellSIMString() {
  xSemaphoreTake(_mutex, portMAX_DELAY);
  String s(_simCCID);
  xSemaphoreGive(_mutex);
  return s;
}

String   CellSigString()         { return String((int)_rssi); }
uint32_t CellNextHeartbeatSecs() { return _nextHbSecs; }
String   CellNetworkString()     { return "hologram"; }
String   CellIPString()          { return "N/A"; }

String CellGPSString() {
  if (!_gpsEnabled) return "OFF";
  return _gpsFix ? "Fix" : "No Fix";
}
String CellLATString() { return _gpsFix ? String(_gpsLat, 6) : "N/A"; }
String CellLONString() { return _gpsFix ? String(_gpsLon, 6) : "N/A"; }

bool   GPSisEnabled() { return _gpsEnabled; }
bool   GPShasFix()    { return _gpsFix; }
float  GPSlat()       { return _gpsLat; }
float  GPSlon()       { return _gpsLon; }
float  GPSspeed()     { return _gpsSpeed; }
float  GPSheading()   { return _gpsHeading; }
float  GPSaltitude()  { return _gpsAlt; }
String GPSlatString() { return _gpsFix ? String(_gpsLat, 6) : "N/A"; }
String GPSlonString() { return _gpsFix ? String(_gpsLon, 6) : "N/A"; }

/** @brief Print modem on/connected/RSSI/status to the log at LOG level. */
void CellularDisplay() {
  Log(LOG, "LTE: %s | Conn: %d | RSSI: %d dBm | %s\n",
    _lteOn ? "ON" : "OFF", (int)_lteConnected, (int)_rssi, _statusStr);
}

/** @brief Retrieve the last Pushover title and outcome (mutex-protected). */
void CellLastPushover(char* titleOut, bool* okOut, char* statusOut) {
  xSemaphoreTake(_mutex, portMAX_DELAY);
  strlcpy(titleOut,  _lastPovrTitle,  48);
  *okOut = _lastPovrOk;
  strlcpy(statusOut, _lastPovrStatus, 40);
  xSemaphoreGive(_mutex);
}
