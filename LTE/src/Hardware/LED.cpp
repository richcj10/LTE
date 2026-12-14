/**
 * @file LED.cpp
 * @brief NeoPixel animation state machine — DEFAULT / BLINK / FLASH modes.
 *
 * A single WS2812B on DATA_PIN is driven with the core's rgbLedWrite().  LEDUpdate() advances
 * the state machine; it must be called from the main loop every iteration.
 */
#include "LED.h"
#include <Arduino.h>
#include "Define.h"

static char  Brightness       = 50;
static char  color            = 0;
static char  Mode             = LED_DEFAULT;
static char  Stat             = 0;
static long  LEDRefreshRate   = 0;
static long  LEDUpdateInterval = 500;
static long  SetLEDUpdate     = 0;
static unsigned long LEDcurrentMillis = 0;

/**
 * @brief Show a hue (0-255) at a brightness (0-255) on the single WS2812.
 * Drives the LED with the core's rgbLedWrite() (RMT, one pixel); a value of
 * 0 brightness turns it off. Hue spans red -> green -> blue -> red.
 */
static void ledShow(uint8_t hue, uint8_t val) {
  const uint8_t region = hue / 43;                    /* 6 regions of ~43 */
  const uint8_t rem    = (uint8_t)((hue - region * 43) * 6);
  const uint8_t up     = (uint16_t)val * rem / 255;
  const uint8_t down   = val - up;
  uint8_t r, g, b;
  switch (region) {
    case 0:  r = val;  g = up;   b = 0;    break;
    case 1:  r = down; g = val;  b = 0;    break;
    case 2:  r = 0;    g = val;  b = up;   break;
    case 3:  r = 0;    g = down; b = val;  break;
    case 4:  r = up;   g = 0;    b = val;  break;
    default: r = val;  g = 0;    b = down; break;
  }
  rgbLedWrite(DATA_PIN, r, g, b);
}

/** @brief Initialise the WS2812 on DATA_PIN (starts dark). */
void LEDsetup() {
    ledShow(0, 0);  /* rgbLedWrite() sets up the RMT channel on first use */
}

/**
 * @brief Immediately display the LED at the given hue with the current brightness.
 * @param Value HSV hue (0–255).
 */
void LEDColor(char Value) {
  color = Value;
  ledShow((uint8_t)color, (uint8_t)Brightness);
}

/**
 * @brief Advance the LED animation state machine.
 *
 * LED_DEFAULT: solid on.
 * LED_BLINK: toggle on/off every LEDUpdateInterval ms.
 * LED_FLASH: short 50 ms pulse then off for LEDUpdateInterval ms.
 */
void LEDUpdate() {
  LEDcurrentMillis = millis();
  if (LEDcurrentMillis - LEDRefreshRate >= LEDUpdateInterval) {
    LEDRefreshRate = LEDcurrentMillis;
    switch (Mode) {
      case LED_DEFAULT:
        LEDUpdateInterval = SetLEDUpdate;
        ledShow((uint8_t)color, (uint8_t)Brightness);
        break;
      case LED_BLINK:
        if (Stat == 1) {
          LEDUpdateInterval = SetLEDUpdate;
          ledShow(0, 0);
          Stat = 0;
        } else {
          Stat = 1;
          ledShow((uint8_t)color, (uint8_t)Brightness);
        }
        break;
      case LED_FLASH:
        if (Stat == 1) {
          ledShow(0, 0);
          Stat = 0;
          LEDUpdateInterval = SetLEDUpdate;
        } else {
          Stat = 1;
          ledShow((uint8_t)color, (uint8_t)Brightness);
          LEDUpdateInterval = 50;
        }
        break;
    }
  }
}

/**
 * @brief Set the animation mode without changing the interval.
 * @param type LED_DEFAULT, LED_BLINK, or LED_FLASH.
 */
void SetLEDStatus(char type) {
  Mode = type;
  LEDUpdate();
}

/**
 * @brief Set the animation mode and interval.
 * @param type Animation mode constant.
 * @param rate Period in milliseconds.
 */
void SetLEDStatus(char type, int rate) {
  Mode = type;
  SetLEDUpdate = rate;
  LEDUpdate();
}

/** @return Current animation mode constant. */
char GetLEDMode(void) {
  return Mode;
}

/**
 * @brief Set LED brightness.
 * @param Value Brightness level (0–255).
 */
void LEDBrightness(char Value) {
  Brightness = Value;
  ledShow((uint8_t)color, (uint8_t)Brightness);
}

/** @return Current hue value. */
char LEDGetValue() {
  return color;
}
