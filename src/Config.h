/**
 * @file    Config.h
 * @brief   Compile-time configuration: GPIO pin map, LCD geometry, network and
 *          input tuning constants for the Metrolist Mini-Player.
 *
 * The pin map is carried over verbatim from the original "SpotifyDesk" build
 * (ESP32-S3, 20x4 HD44780 in 4-bit parallel mode). Adjust here if you rewire.
 */
#ifndef CONFIG_H
#define CONFIG_H

#include <Arduino.h>

// ---------------------------------------------------------------------------
//  LCD - HD44780 20x4, 4-bit parallel ("4 data wires": D4..D7 + RS + E)
//  R/W is hard-wired to GND (write-only); backlight is PWM-dimmable.
// ---------------------------------------------------------------------------
namespace pins {
constexpr uint8_t LCD_RS        = 1;   ///< Register Select
constexpr uint8_t LCD_E         = 2;   ///< Enable (clock) strobe
constexpr uint8_t LCD_D4        = 7;   ///< Data bus bit 4
constexpr uint8_t LCD_D5        = 8;   ///< Data bus bit 5
constexpr uint8_t LCD_D6        = 9;   ///< Data bus bit 6
constexpr uint8_t LCD_D7        = 10;  ///< Data bus bit 7
constexpr uint8_t BACKLIGHT     = 11;  ///< LCD backlight anode, PWM via LEDC

// ---------------------------------------------------------------------------
//  Inputs
// ---------------------------------------------------------------------------
constexpr uint8_t BUTTON_LADDER = 12;  ///< Analog resistor-ladder button bus (ADC)
constexpr uint8_t ENCODER_CLK   = 13;  ///< Rotary encoder A phase
constexpr uint8_t ENCODER_DT    = 14;  ///< Rotary encoder B phase
constexpr uint8_t ENCODER_SW    = 15;  ///< Rotary encoder push switch (active low)
}  // namespace pins

// ---------------------------------------------------------------------------
//  LCD geometry
// ---------------------------------------------------------------------------
namespace lcd {
constexpr uint8_t COLS = 20;  ///< Characters per row
constexpr uint8_t ROWS = 4;   ///< Number of rows
}  // namespace lcd

// ---------------------------------------------------------------------------
//  Backlight PWM (arduino-esp32 v2 LEDC API)
// ---------------------------------------------------------------------------
namespace backlight {
constexpr uint8_t  LEDC_CHANNEL = 0;     ///< LEDC channel reserved for backlight
constexpr uint32_t LEDC_FREQ_HZ = 5000;  ///< PWM frequency
constexpr uint8_t  LEDC_BITS    = 8;     ///< PWM resolution (duty 0..255)
constexpr uint8_t  DEFAULT_DUTY = 200;   ///< Power-on brightness
}  // namespace backlight

// ---------------------------------------------------------------------------
//  Analog button-ladder thresholds (10-bit ADC, 0..1023). Values inherited
//  from SpotifyDesk; retune with the calibration print in InputModule.
// ---------------------------------------------------------------------------
namespace ladder {
constexpr uint8_t ADC_BITS = 10;  ///< analogReadResolution() setting

constexpr int PREV_MIN  = 200, PREV_MAX  = 400;   ///< "Previous track"
constexpr int NEXT_MIN  = 450, NEXT_MAX  = 650;   ///< "Next track"
constexpr int VOLUP_MIN = 700, VOLUP_MAX = 850;   ///< "Volume up"
constexpr int VOLDN_MIN = 900, VOLDN_MAX = 1024;  ///< "Volume down"

constexpr int      IDLE_BELOW   = 150;  ///< Below this = no button pressed
constexpr uint32_t DEBOUNCE_MS  = 40;   ///< Stable window before a press registers
}  // namespace ladder

// ---------------------------------------------------------------------------
//  Network
// ---------------------------------------------------------------------------
namespace net {
constexpr char     AP_NAME[]            = "Metrolist-Display";  ///< WiFiManager setup AP SSID
constexpr char     MDNS_HOST[]          = "metrolist";          ///< Resolves as metrolist.local
constexpr uint16_t HTTP_PORT            = 80;                   ///< Portal + WebSocket port
constexpr char     WS_APP_PATH[]        = "/app";              ///< App  <-> ESP socket
constexpr char     WS_UI_PATH[]         = "/ui";               ///< Browser portal socket
constexpr uint32_t CONFIG_PORTAL_SEC    = 180;                  ///< WiFiManager timeout
}  // namespace net

// ---------------------------------------------------------------------------
//  UI task timing
// ---------------------------------------------------------------------------
namespace ui {
constexpr uint32_t REFRESH_MS    = 50;   ///< Display task tick (20 Hz)
constexpr uint32_t SCROLL_MS     = 350;  ///< Marquee step interval for long text
constexpr uint32_t STALE_MS      = 0;    ///< 0 = never blank on silence
}  // namespace ui

/// Firmware version string surfaced on the LCD splash and web portal.
#define MINIPLAYER_VERSION "1.0.0"

#endif  // CONFIG_H
