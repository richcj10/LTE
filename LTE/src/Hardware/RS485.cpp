/**
 * @file RS485.cpp
 * @brief Modbus RTU slave — input register updates, master-write handling, and event ring-buffer.
 *
 * Slave address and RE/DE pin are injected at compile time via build flags:
 *   -DMBBP_SLAVE_ADDR=20  -DMBBP_DIR_PIN=4
 * -DMBBP_DISABLE_EEPROM keeps the library off EEPROM, so the address is always
 * MBBP_SLAVE_ADDR (a master-written address lasts until reset).
 */
#include "RS485.h"
#include "Log.h"
#include "FuelGauge.h"
#include "cellular.h"
#include "../Define.h"
#include "../Comunication/Wifi.h"
#include "../Comunication/MQTT.h"
#include "ModBusBL.h"
#include "../FileSystem/FSInterface.h"
#include <WiFi.h>

#if MODBUSBL_MAX_HOLDING < (RS485_HOLD_COUNT + 1) || MODBUSBL_MAX_INPUT < (RS485_INP_ALERT_STAT_0 + RS485_ALERT_SOURCES)
#error "RS485 alert map needs -DMODBUSBL_MAX_HOLDING=84 -DMODBUSBL_MAX_INPUT=32 in platformio.ini build_flags"
#endif

static ModBusBL modbus;

/** @defgroup rs485_alerts Alert mailbox state
 *  Written by RS485loop() (core 1) and by the cellular delivery callback (core 0),
 *  so every access goes through _alertMux.
 *  @{
 */
struct AlertSlot {
  uint16_t lastSeq;   /**< Last accepted sequence (dedupe of master retries) */
  uint8_t  state;     /**< RS485_ALERT_* */
  uint8_t  pending;   /**< Destinations still in flight */
  bool     failed;    /**< Any destination failed */
};
static AlertSlot   _alerts[RS485_ALERT_SOURCES];
static portMUX_TYPE _alertMux = portMUX_INITIALIZER_UNLOCKED;
/** @} */

/** @defgroup rs485_internal Internal event ring-buffer
 *  24-entry circular buffer of human-readable event strings for the web portal.
 *  @{
 */
#define RS485_EVT_MAX 24
static String       _events[RS485_EVT_MAX];
static uint8_t      _evHead   = 0;
static uint8_t      _evCount  = 0;
static unsigned int _msgCount = 0;
/** @} */

/**
 * @brief Push a string into the event ring-buffer and increment the message counter.
 * @param s Event description string.
 */
static void pushEvent(const String& s) {
    _events[_evHead] = s;
    _evHead = (_evHead + 1) % RS485_EVT_MAX;
    if (_evCount < RS485_EVT_MAX) _evCount++;
    _msgCount++;
}

/**
 * @brief Cellular delivery callback (runs on core 0).
 * @param tag  (source << 8) | (seq & 0xFF)
 * @param sent Destination delivered.
 */
static void onAlertDone(uint16_t tag, bool sent) {
  const uint8_t src = tag >> 8;
  if (src < 1 || src > RS485_ALERT_SOURCES) return;
  AlertSlot& a = _alerts[src - 1];
  portENTER_CRITICAL(&_alertMux);
  if ((a.lastSeq & 0xFF) == (tag & 0xFF) && a.pending > 0) {   /* ignore results of superseded alerts */
    if (!sent) a.failed = true;
    if (--a.pending == 0) a.state = a.failed ? RS485_ALERT_FAILED : RS485_ALERT_SENT;
  }
  portEXIT_CRITICAL(&_alertMux);
}

/**
 * @brief Unpack @p nregs holding registers (high byte first) into a C string.
 * Stops at the first 0 byte; control characters become spaces; trailing spaces trimmed.
 */
static void unpackText(uint8_t first, uint8_t nregs, char* out, size_t outLen) {
  size_t n = 0;
  for (uint8_t i = 0; i < nregs && n + 1 < outLen; i++) {
    const uint16_t reg = modbus.getHolding(first + i);
    const char c[2] = { (char)(reg >> 8), (char)(reg & 0xFF) };
    for (uint8_t k = 0; k < 2 && n + 1 < outLen; k++) {
      if (c[k] == 0) { i = nregs; break; }
      out[n++] = ((uint8_t)c[k] < 0x20) ? ' ' : c[k];
    }
  }
  while (n > 0 && out[n - 1] == ' ') n--;
  out[n] = 0;
}

/** @brief Set a source's status (core 1 side). */
static void alertSetState(uint8_t src, uint16_t seq, uint8_t state, uint8_t pending) {
  AlertSlot& a = _alerts[src - 1];
  portENTER_CRITICAL(&_alertMux);
  a.lastSeq = seq;
  a.state   = state;
  a.pending = pending;
  a.failed  = false;
  portEXIT_CRITICAL(&_alertMux);
}

/**
 * @brief Accept an alert from the mailbox registers, if the master wrote one.
 *
 * The mailbox is consumed (sequence and text registers cleared) whether the
 * alert was queued, rejected or a duplicate.
 */
static void serviceAlertMailbox() {
  const uint16_t seq = modbus.getHolding(RS485_HOLD_ALERT_SEQ);
  if (seq == 0) return;

  const uint16_t src  = modbus.getHolding(RS485_HOLD_ALERT_SRC);
  uint16_t       dest = modbus.getHolding(RS485_HOLD_ALERT_DEST) & 0x07;
  if (dest == 0) dest = 0x01;

  char title[2 * RS485_HOLD_ALERT_TITLE_LEN + 1];
  char msg[2 * RS485_HOLD_ALERT_MSG_LEN + 1];
  unpackText(RS485_HOLD_ALERT_TITLE, RS485_HOLD_ALERT_TITLE_LEN, title, sizeof(title));
  unpackText(RS485_HOLD_ALERT_MSG,   RS485_HOLD_ALERT_MSG_LEN,   msg,   sizeof(msg));

  /* Consume the mailbox so a partial later write cannot reuse stale text. */
  for (uint8_t i = RS485_HOLD_ALERT_SEQ; i < RS485_HOLD_COUNT; i++) modbus.setHolding(i, 0);

  if (src < 1 || src > RS485_ALERT_SOURCES) {
    Log(ERROR, "RS485 alert: bad source %u (seq %u) ignored\n", src, seq);
    pushEvent(String("Alert rejected: bad source ") + src);
    return;
  }
  /* Master retry of an alert already taken (a rejected one may be retried with the same seq). */
  if (_alerts[src - 1].lastSeq == seq && _alerts[src - 1].state != RS485_ALERT_REJECTED) return;

  if (!title[0]) snprintf(title, sizeof(title), "RS485 device %u", src);

  const String smsNum   = GetSMSNumber();
  const uint8_t needed  = ((dest & 1) ? 1 : 0) + ((dest & 2) ? 1 : 0) + ((dest & 4) ? 1 : 0);
  const char* why = nullptr;
  if (!msg[0])                         why = "empty message";
  else if ((dest & 2) && !smsNum.length()) why = "no SMS number set";
  else if ((dest & 4) && (!GetEmailEnabled() || !GetEmailTo().length())) why = "email not enabled / no To address";
  else if (CellJobsFree() < needed)    why = "queue full";
  if (why) {
    alertSetState(src, seq, RS485_ALERT_REJECTED, 0);
    Log(ERROR, "RS485 alert src %u seq %u rejected: %s\n", src, seq, why);
    pushEvent(String("Alert ") + src + "/" + seq + " rejected: " + why);
    return;
  }

  const uint16_t tag = (uint16_t)(src << 8) | (seq & 0xFF);
  alertSetState(src, seq, RS485_ALERT_QUEUED, needed);
  uint8_t queued = 0;
  if (dest & 1) queued += PushoverTagged(title, msg, tag) ? 1 : 0;
  if (dest & 2) {
    char sms[128];
    snprintf(sms, sizeof(sms), "%s: %s", title, msg);
    queued += SendTextMsgTagged(smsNum.c_str(), sms, tag) ? 1 : 0;
  }
  if (dest & 4) queued += EmailTagged(title, msg, tag) ? 1 : 0;
  /* A job that failed to enqueue (lost a race for the last slot) never calls back. */
  for (uint8_t i = queued; i < needed; i++) onAlertDone(tag, false);

  Log(NOTIFY, "RS485 alert src %u seq %u -> %s%s%s: %s / %s\n", src, seq,
      (dest & 1) ? "Pushover " : "", (dest & 2) ? "SMS " : "", (dest & 4) ? "Email" : "", title, msg);
  pushEvent(String("Alert ") + src + "/" + seq + ": " + title + " - " + msg);
}

/**
 * @brief Initialise the Modbus slave on UART0 at 38400 baud.
 *
 * Also disables UART0 serial debug output to prevent bus corruption.
 */
void RS485setup() {
    SetSerialLog(false);
    modbus.begin(38400, Serial);
    CellSetJobDoneHandler(onAlertDone);
    Log(LOG, "RS485 slave started, ID=%d\n", modbus.slaveId());
}

/**
 * @brief Service one Modbus frame and synchronise all registers with device state.
 *
 * Input registers and discrete inputs are written from live sensor data before
 * calling modbus.update().  After update(), any coil or holding-register writes
 * from the master are detected and acted upon: GPS enable/disable, serial debug
 * toggle, and the Pushover trigger coil.
 */
void RS485loop() {
    /* ── Input registers ─────────────────────────────────────────── */
    modbus.setInput(RS485_INP_VERSION,     RS485_DEVICE_VERSION);
    modbus.setInput(RS485_INP_DEVICE_ID,   RS485_DEVICE_ID);
    modbus.setInput(RS485_INP_BATT_SOC,    (uint16_t)(GetCellSoC()   * 100.0f));
    modbus.setInput(RS485_INP_BATT_V,      (uint16_t)(GetCellV()     * 100.0f));
    modbus.setInput(RS485_INP_BATT_RATE,   (uint16_t)((int16_t)(GetCellRate() * 10.0f)));
    modbus.setInput(RS485_INP_BATT_MODE,   (uint16_t)GetPowerMode());
    modbus.setInput(RS485_INP_CELL_RSSI,   (uint16_t)abs(CellSig()));
    modbus.setInput(RS485_INP_CELL_STATUS, (uint16_t)0);
    modbus.setInput(RS485_INP_WIFI_RSSI,   (uint16_t)abs(WiFi.RSSI()));

    /* Encode LTE status as 0–5 */
    String cs = CellStatString();
    uint16_t cellStat = 0;
    if      (cs.indexOf("home")    >= 0) cellStat = 1;
    else if (cs.indexOf("Search")  >= 0) cellStat = 2;
    else if (cs.indexOf("Denied")  >= 0) cellStat = 3;
    else if (cs.indexOf("Unknown") >= 0) cellStat = 4;
    else if (cs.indexOf("oam")     >= 0) cellStat = 5;
    modbus.setInput(RS485_INP_CELL_STATUS, cellStat);

    /* GPS position — split lat/lon into integer and decimal parts */
    bool fix = GPShasFix();
    modbus.setInput(RS485_INP_GPS_FIX, (uint16_t)fix);
    if (fix) {
        float lat = GPSlat(), lon = GPSlon();
        modbus.setInput(RS485_INP_GPS_LAT_DEG, (uint16_t)(int)lat);
        modbus.setInput(RS485_INP_GPS_LAT_DEC, (uint16_t)((lat - (int)lat) * 10000.0f));
        modbus.setInput(RS485_INP_GPS_LON_DEG, (uint16_t)(int)lon);
        modbus.setInput(RS485_INP_GPS_LON_DEC, (uint16_t)((lon - (int)lon) * 10000.0f));
        modbus.setInput(RS485_INP_GPS_SPEED,   (uint16_t)(GPSspeed() * 10.0f));
    }

    /* Alert queue space and per-source delivery status */
    modbus.setInput(RS485_INP_ALERT_FREE, CellJobsFree());
    for (uint8_t i = 0; i < RS485_ALERT_SOURCES; i++) {
        portENTER_CRITICAL(&_alertMux);
        const uint16_t v = (uint16_t)((_alerts[i].lastSeq & 0xFF) << 8) | _alerts[i].state;
        portEXIT_CRITICAL(&_alertMux);
        modbus.setInput(RS485_INP_ALERT_STAT_0 + i, v);
    }

    /* ── Discrete inputs ─────────────────────────────────────────── */
    modbus.setDI(RS485_DI_WIFI_OK,  GetWiFiStatus() == 1);
    modbus.setDI(RS485_DI_MQTT_OK,  GetMQTTStatus() == 1);
    modbus.setDI(RS485_DI_CELL_OK,  cellStat == 1 || cellStat == 5);
    modbus.setDI(RS485_DI_GPS_FIX,  GPShasFix());
    modbus.setDI(RS485_DI_LOW_BATT, GetCellAlert());

    /* Snapshot writable state before processing so we can detect changes */
    bool     prevCellEn  = modbus.getCoil(RS485_COIL_CELL_ENABLE);
    bool     prevGpsEn   = modbus.getCoil(RS485_COIL_GPS_ENABLE);
    bool     prevSendMsg = modbus.getCoil(RS485_COIL_SEND_MSG);
    uint16_t prevFlags   = modbus.getHolding(RS485_HOLD_FLAGS);

    modbus.update();

    /* ── Detect and log master writes ────────────────────────────── */
    bool     newCellEn  = modbus.getCoil(RS485_COIL_CELL_ENABLE);
    bool     newGpsEn   = modbus.getCoil(RS485_COIL_GPS_ENABLE);
    bool     newSendMsg = modbus.getCoil(RS485_COIL_SEND_MSG);
    uint16_t newFlags   = modbus.getHolding(RS485_HOLD_FLAGS);

    if (newCellEn != prevCellEn)
        pushEvent(String("Cell enable: ") + (newCellEn ? "ON" : "OFF"));
    if (newGpsEn != prevGpsEn)
        pushEvent(String("GPS enable: ") + (newGpsEn ? "ON" : "OFF"));
    if (newFlags != prevFlags)
        pushEvent(String("Flags written: 0x") + String(newFlags, HEX) +
                  (newFlags & 0x01 ? " (serial debug ON)" : " (serial debug OFF)"));

    /* ── Pushover trigger: rising edge on COIL_SEND_MSG ────────────
       Unpack 20 holding registers (high byte = even char, low = odd char)
       into a 40-char message string, then queue it as a Pushover notification. */
    if (newSendMsg && !prevSendMsg) {
        char msgBuf[41] = {0};
        for (uint8_t i = 0; i < RS485_HOLD_MSG_LEN; i++) {
            uint16_t reg = modbus.getHolding(RS485_HOLD_MSG_0 + i);
            msgBuf[i * 2]     = (char)(reg >> 8);
            msgBuf[i * 2 + 1] = (char)(reg & 0xFF);
        }
        msgBuf[40] = '\0';
        Log(NOTIFY, "RS485 msg → Pushover: %s\n", msgBuf);
        pushEvent(String("Msg: ") + msgBuf);
        Pushover("RS485 Message", msgBuf);
        modbus.setCoil(RS485_COIL_SEND_MSG, false);
    }

    /* ── Alert mailbox (FC16 from any master) ────────────────────── */
    serviceAlertMailbox();

    /* Apply serial-debug flag from bit 0 of holding register 0 */
    SetSerialLog(newFlags & 0x01);
}

/** @return Total Pushover messages triggered via COIL_SEND_MSG since boot. */
unsigned int RS485getMsgCount() { return _msgCount; }

/**
 * @brief Return the event ring-buffer as an oldest-first newline-delimited string.
 * @return Up to 24 event strings separated by newline characters.
 */
String RS485getEvents() {
    String out;
    uint8_t start = (_evCount < RS485_EVT_MAX) ? 0 : _evHead;
    for (uint8_t i = 0; i < _evCount; i++) {
        out += _events[(start + i) % RS485_EVT_MAX];
        out += '\n';
    }
    return out;
}

/** @return Configured Modbus slave address. */
uint8_t RS485slaveId()    { return modbus.slaveId(); }

/** @return @c true when COIL_CELL_ENABLE is set by the master. */
bool    RS485cellEnabled() { return modbus.getCoil(RS485_COIL_CELL_ENABLE); }

/** @return @c true when COIL_GPS_ENABLE is set by the master. */
bool    RS485gpsEnabled()  { return modbus.getCoil(RS485_COIL_GPS_ENABLE); }
