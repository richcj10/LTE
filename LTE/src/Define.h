/**
 * @file Define.h
 * @brief Board-level hardware pin assignments and loop-timing constants.
 */
#ifndef Define_H
#define Define_H

/** @defgroup timing Loop-interval constants (milliseconds)
 *  @{
 */
#define UPDATE_LOOP       1000   /**< General-purpose update interval */
#define MQTT_UPDATE_LOOP  10000  /**< MQTT publish + WiFi watchdog interval */
#define DEBUG_LOOP        10000  /**< Periodic debug-print interval */
#define LTE_LOOP          30000  /**< LTE status-check interval */
#define LTE_Test_LOOP     5000   /**< LTE test-mode interval */
#define RS485_UPDATE_LOOP 1000   /**< RS-485 Modbus slave poll interval */
/** @} */

/** @defgroup gpio GPIO pin assignments
 *  @{
 */
#define NUM_LEDS  1   /**< Number of NeoPixel LEDs on the DATA_PIN strip */
#define DATA_PIN  21  /**< NeoPixel data pin (GPIO 21) */
#define DEBUG_LED 2   /**< On-board debug LED (GPIO 2) */

#define SIMCOM_7000       /**< Selects the SIM7000 variant in the Adafruit FONA library */
#define FONA_PWRKEY 19    /**< SIM7070G PWRKEY pin (GPIO 19) */
#define FONA_RST    18    /**< SIM7070G RST pin (GPIO 18) */

/** @brief RS-485 RE/DE direction-control pin.
 *  TX/RX are on UART0 default pins (GPIO 1/GPIO 3). */
#define RS485_DIR_PIN 4

/** @brief VIN sense: resistor divider from VIN (external supply input) to GPIO 34 (ADC1, input only).
 *  VIN is ~9–12 V.  The AC/battery decision uses the pin voltage, so it works for any divider
 *  that puts 9 V above VSENSE_ON_MV and 12 V below ~3100 mV at the pin (ratio ~4:1 to ~15:1). */
#define VSENSE_PIN      34
#define VSENSE_ON_MV    600    /**< Pin mV above this → VIN present (9 V with a divider of up to ~15:1) */
#define VSENSE_OFF_MV   300    /**< Pin mV below this → VIN lost (hysteresis gap) */
#define VSENSE_DEBOUNCE 2      /**< Consecutive 1 s readings needed to change state */
/** @brief VIN volts = pin volts × VSENSE_RATIO = (R1 + R2) / R2 = (6k + 1k) / 1k.
 *  9–12 V VIN → 1.29–1.71 V at the pin; AC threshold ≈ 4.2 V VIN, battery threshold ≈ 2.1 V VIN.
 *  Only affects the reported VIN, not detection. */
#define VSENSE_RATIO    7.0f

/** @brief Legacy WiFi connect-timeout in seconds (not used in current boot sequence). */
#define WIFI_TIMEOUT 15
/** @} */

#endif /* Define_H */
