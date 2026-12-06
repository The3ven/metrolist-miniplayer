/**
 * @file    main.cpp
 * @brief   Entry point. Wires the LCD, inputs, Wi-Fi/WebSocket bridge together
 *          and splits work across the S3's two cores.
 *
 * Core layout:
 *   - Core 0: networking. ESPAsyncWebServer / AsyncTCP run their own event task
 *             here, so now-playing pushes and command sends never block the UI.
 *   - Core 1: the @ref uiTask drives the LCD and polls the controls, plus the
 *             Arduino loop() pumps OTA and WebSocket housekeeping.
 */
#include <Arduino.h>

#include "Config.h"
#include "CustomLCD.h"
#include "DisplayModule.h"
#include "InputModule.h"
#include "NowPlaying.h"
#include "NetworkModule.h"
#include <ArduinoJson.h>

// --- Global singletons (lifetime = whole program) -------------------------
/// 4-bit HD44780 panel on the configured pins.
static CustomLCD     g_lcd(pins::LCD_RS, pins::LCD_E,
                           pins::LCD_D4, pins::LCD_D5, pins::LCD_D6, pins::LCD_D7);
/// Renders track state onto @ref g_lcd.
static DisplayModule g_display(g_lcd);
/// Reads the physical controls.
static InputModule   g_input;
/// Shared, interpolated now-playing state (written by the network, read by the UI).
static NowPlaying    g_nowPlaying;
/// Wi-Fi, mDNS, WebSocket bridge and web portal.
static NetworkModule g_network(g_nowPlaying);

/**
 * @brief Core-1 task: poll inputs continuously and refresh the LCD on a timer.
 * @param param Unused FreeRTOS task argument.
 *
 * Input is sampled every ~5 ms (needed for crisp encoder decoding) while the
 * display is rebuilt at @ref ui::REFRESH_MS; the renderer itself only writes
 * rows that actually changed.
 */
static void uiTask(void* param) {
    (void)param;
    uint32_t lastDraw = 0;
    for (;;) {
        g_input.poll();
        const uint32_t now = millis();
        if (now - lastDraw >= ui::REFRESH_MS) {
            lastDraw = now;
            g_display.tick(g_nowPlaying);
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }
}

/** @brief Arduino setup: bring up peripherals, network and the UI task. */
void setup() {
    Serial.begin(115200);
    delay(200);
    Serial.println(F("\n[boot] Metrolist Mini-Player " MINIPLAYER_VERSION));

    g_display.begin();
    g_display.showSplash("  Starting...");

    g_input.begin();
    // Input routing:
    //  - In the settings menu: rotate = move/adjust, click = edit/confirm,
    //    long-press = back/exit. (Consumed locally, not sent to the app.)
    //  - Otherwise: long-press opens the menu; everything else is a transport
    //    command pushed to the app over the socket.
    g_input.setHandler([](ControlEvent e) {
        if (g_display.menuActive()) {
            switch (e) {
                case ControlEvent::VOL_UP:      g_display.menuNav(-1); break;
                case ControlEvent::VOL_DOWN:    g_display.menuNav(+1); break;
                case ControlEvent::NEXT:        g_display.menuAdjust(+1); break;
                case ControlEvent::PREV:        g_display.menuAdjust(-1); break;
                case ControlEvent::SELECT:      // MODE tap = choose / toggle item
                case ControlEvent::PLAY_PAUSE:  g_display.menuSelect(); break;
                case ControlEvent::MODE_TOGGLE: // MODE hold / knob long-press = back
                                                g_display.menuBack(); break;
                default: break;
            }
            return;
        }
        // MODE tap/hold opens the settings menu; everything else goes to the app.
        if (e == ControlEvent::SELECT || e == ControlEvent::MODE_TOGGLE) {
            g_display.openMenu();
            return;
        }
        g_network.sendControl(e);
    });
    // Menu action items that need the rest of the app.
    g_display.setActionHandler([](const char* a) {
        if (strcmp(a, "wifi") == 0) {
            g_network.resetWiFi();   // clears Wi-Fi creds + reboots into the setup AP
        } else if (strcmp(a, "reboot") == 0) {
            ESP.restart();
        }
    });

    // Portal/API display hooks.
    g_network.setDisplayStatusProvider([]() -> String { return g_display.statusJson(); });
    g_network.setDisplayActionHandler([](const String& key, const String& value) {
        g_display.applyAction(key, value);
    });
    // Raw ladder sample + min/max window (for /api/input calibration). ?reset=1 clears.
    g_network.setInputStatusProvider([](bool reset) -> String {
        if (reset) g_input.resetWindow();
        JsonDocument doc;
        doc["raw"] = g_input.lastLadderRaw();
        doc["min"] = g_input.windowMin();
        doc["max"] = g_input.windowMax();
        doc["n"]   = g_input.windowCount();
        doc["sw"]  = digitalRead(pins::ENCODER_SW);
        doc["clk"] = digitalRead(pins::ENCODER_CLK);
        doc["dt"]  = digitalRead(pins::ENCODER_DT);
        String out;
        serializeJson(doc, out);
        return out;
    });

    g_display.showMessage("  Metrolist Player", "", "  Connecting WiFi", "  (AP: Metrolist-Display)");
    if (g_network.begin()) {
        g_display.showMessage("  Metrolist Player", "  Connected:", String(String("  ") + g_network.ipString()).c_str(),
                              "  " MINIPLAYER_VERSION);
    } else {
        g_display.showMessage("  WiFi setup needed", "  Join AP:", "  Metrolist-Display", "  then open 192.168.4.1");
    }
    delay(1200);  // let the user read the address

    // UI on core 1; networking already runs on core 0 via AsyncTCP.
    xTaskCreatePinnedToCore(uiTask, "ui", 4096, nullptr, 1, nullptr, 1);
}

/** @brief Arduino loop: OTA + WebSocket client housekeeping (runs on core 1). */
void loop()
{
    g_network.loop();
    delay(10);
}
