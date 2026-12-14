/**
 * @file FuelGauge.cpp
 * @brief MAX17048 LiPo fuel-gauge driver — voltage, SoC, rate, and power-mode detection.
 *
 * Power mode comes from the supply-sense divider on VSENSE_PIN (GPIO 34): a
 * thresholded, hysteresis-and-debounce reading of the pin voltage.  The fuel
 * gauge is only used for battery voltage / SoC / rate reporting.
 */
#include "FuelGauge.h"
#include <Wire.h>
#include <SparkFun_MAX1704x_Fuel_Gauge_Arduino_Library.h>
#include "Log.h"
#include "../Define.h"

static SFE_MAX1704X lipo(MAX1704X_MAX17048);

static float voltage        = 0;
static float soc            = 0;
static bool  alert          = false;
static char  FGerror        = 0;
static float CellChangeRate = 0;
static char  BattMode       = 0;
static char  ACPwrMode      = ACON;
static uint16_t senseMv     = 0;     /**< Supply-sense pin voltage (mV, 8-sample average) */
static bool     senseInit   = false; /**< First reading sets the mode without debounce */

/**
 * @brief Read the supply-sense pin and update ACPwrMode (call at 1 Hz).
 *
 * Above VSENSE_ON_MV counts as AC, below VSENSE_OFF_MV as battery; readings in
 * between keep the current state.  A change needs VSENSE_DEBOUNCE consecutive
 * agreeing readings (~2 s).  The first reading after boot is taken as-is.
 */
static void senseLoop() {
    uint32_t sum = 0;
    for (uint8_t i = 0; i < 8; i++) sum += analogReadMilliVolts(VSENSE_PIN);
    senseMv = (uint16_t)(sum / 8);

    char want = ACPwrMode;
    if      (senseMv >= VSENSE_ON_MV)  want = ACON;
    else if (senseMv <= VSENSE_OFF_MV) want = BUBON;

    if (!senseInit) {
        senseInit = true;
        ACPwrMode = (senseMv >= (VSENSE_ON_MV + VSENSE_OFF_MV) / 2) ? ACON : BUBON;
        Log(LOG, "VIN sense: %u mV at pin (VIN %.2f V) -> %s\n", senseMv,
            senseMv * VSENSE_RATIO / 1000.0f, ACPwrMode == ACON ? "AC" : "BUB");
        return;
    }
    if (want != ACPwrMode) {
        if (++BattMode >= VSENSE_DEBOUNCE) {
            ACPwrMode = want;
            BattMode  = 0;
            Log(NOTIFY, "VIN sense: %u mV -> %s\n", senseMv, want == ACON ? "AC" : "BUB");
        }
    } else {
        BattMode = 0;
    }
}

/**
 * @brief Initialise the MAX17048, run a quick-start, and set the alert threshold.
 * @param Debug Non-zero enables SparkFun library debug output on Serial.
 */
void FGsetup(char Debug) {
    /* VSENSE_PIN needs no pinMode: analogReadMilliVolts() attaches it to ADC1
       (default 11/12 dB attenuation ≈ 0–3.1 V, eFuse-calibrated). */
    if (Debug) lipo.enableDebugging();
    if (lipo.begin() == false) {
        Serial.println(F("MAX17044 not detected. Please check wiring. Freezing."));
        FGerror = 1;
    }
    lipo.quickStart();
    lipo.setThreshold(10);
}

/**
 * @brief Poll voltage, SoC, alert flag, and charge rate; update power-mode state machine.
 */
void FGloop() {
    if (FGerror == 0) {
        voltage        = lipo.getVoltage();
        soc            = lipo.getSOC();
        alert          = lipo.getAlert();
        CellChangeRate = lipo.getChangeRate();
    } else {
        voltage = 0; soc = 0; alert = 0; CellChangeRate = 0;
    }
    senseLoop();   /* power mode does not depend on the fuel gauge */
}

/** @return VIN (external supply input) in volts: pin voltage × VSENSE_RATIO. */
float GetSupplyV() { return senseMv * VSENSE_RATIO / 1000.0f; }

/** @return Raw supply-sense pin voltage in millivolts. */
uint16_t GetSenseMv() { return senseMv; }

/** @brief Print voltage, SoC, and rate to the log at DEBUG level. */
void FGDisplay() {
    if (FGerror == 0) {
        Log(DEBUG, " Cell V = %.1f\n\r",          voltage);
        Log(DEBUG, " Cell SOC = %.1f\n\r",         soc);
        Log(DEBUG, " Cell Change Rate = %.1f\n\r", CellChangeRate);
        Log(DEBUG, " VIN sense = %u mV (VIN %.2f V)\n\r", senseMv, GetSupplyV());
    } else {
        Log(ERROR, "NoFG");
    }
}

/** @return Battery terminal voltage in volts. */
float GetCellV()    { return voltage; }

/** @return Battery state-of-charge in percent. */
float GetCellSoC()  { return soc; }

/** @return Instantaneous charge/discharge rate in %/hr. */
float GetCellRate() { return CellChangeRate; }

/** @return Charge rate formatted to one decimal place. */
String GetCellRateString() { return String(CellChangeRate, 1); }

/** @return Battery voltage formatted to two decimal places. */
String GetCellVString() { return String(voltage, 2); }

/**
 * @brief Battery SoC formatted to two decimal places.
 * @param Round When @c true, clamp to @c "100.00" at full charge.
 */
String GetCellSoCString(bool Round) {
    if (Round && soc >= 100.0f) return String(100.0, 2);
    return String(soc, 2);
}

/** @return Power-mode label: @c "AC", @c "BUB", or @c "NA". */
String GetPowerModeString() {
    if (ACPwrMode == ACON)  return "AC";
    if (ACPwrMode == BUBON) return "BUB";
    return "NA";
}

/** @return Current power-source code: ACON or BUBON. */
char GetPowerMode()   { return ACPwrMode; }

/** @return @c true when the low-battery alert has triggered. */
bool GetCellAlert()   { return alert; }

/** @return Non-zero when the fuel gauge failed to initialise. */
char GetFGerror()     { return FGerror; }
