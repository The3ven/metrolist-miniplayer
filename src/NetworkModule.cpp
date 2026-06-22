/**
 * @file  NetworkModule.cpp
 * @brief Implementation of connectivity + the now-playing bridge. See header.
 */
#include "NetworkModule.h"

#include <WiFi.h>
#include <WiFiManager.h>
#include <ESPmDNS.h>
#include <ArduinoOTA.h>
#include <ArduinoJson.h>

#include "Config.h"
#include "WebPortal.h"  // provides INDEX_HTML (const => internal linkage, so include it)

NetworkModule::NetworkModule(NowPlaying& np)
    : _np(np),
      _server(net::HTTP_PORT),
      _wsApp(net::WS_APP_PATH),
      _wsUi(net::WS_UI_PATH) {}

bool NetworkModule::begin() {
    WiFi.mode(WIFI_STA);

    // WiFiManager: connects with saved creds, or opens a captive setup AP named
    // net::AP_NAME if none are stored / connection fails within the timeout.
    WiFiManager wm;
    wm.setConfigPortalTimeout(net::CONFIG_PORTAL_SEC);
    if (!wm.autoConnect(net::AP_NAME)) {
        Serial.println(F("[net] WiFi provisioning failed/timed out"));
        return false;
    }
    Serial.printf("[net] WiFi connected: %s\n", ipString().c_str());

    // mDNS so the app can find us at metrolist.local without a hard-coded IP.
    if (MDNS.begin(net::MDNS_HOST)) {
        MDNS.addService("http", "tcp", net::HTTP_PORT);
        MDNS.addServiceTxt("http", "tcp", "app", "metrolist-miniplayer");
        Serial.printf("[net] mDNS: http://%s.local\n", net::MDNS_HOST);
    }

    // OTA updates so the gadget never needs the cable again.
    ArduinoOTA.setHostname(net::MDNS_HOST);
    ArduinoOTA.begin();

    setupRoutes();
    _server.begin();
    Serial.println(F("[net] HTTP + WebSocket server up"));
    return true;
}

void NetworkModule::loop() {
    ArduinoOTA.handle();
    // AsyncWebSocket needs periodic cleanup of disconnected clients.
    _wsApp.cleanupClients();
    _wsUi.cleanupClients();
}

void NetworkModule::resetWiFi() {
    Serial.println(F("[net] Wi-Fi reset requested - clearing creds and rebooting"));
    WiFiManager wm;
    wm.resetSettings();
    delay(300);
    ESP.restart();
}

void NetworkModule::setupRoutes() {
    // --- App channel: receives now-playing pushes, sends back commands. ---
    _wsApp.onEvent([this](AsyncWebSocket*, AsyncWebSocketClient* client,
                          AwsEventType type, void* arg, uint8_t* data, size_t len) {
        switch (type) {
            case WS_EVT_CONNECT:
                _appClients++;
                Serial.printf("[ws/app] connect #%u (total %d)\n", client->id(), _appClients);
                break;
            case WS_EVT_DISCONNECT:
                if (_appClients > 0) _appClients--;
                Serial.printf("[ws/app] disconnect (total %d)\n", _appClients);
                break;
            case WS_EVT_DATA: {
                auto* info = static_cast<AwsFrameInfo*>(arg);
                // Our payloads are small -> single, final text frame.
                if (info->final && info->index == 0 && info->len == len &&
                    info->opcode == WS_TEXT) {
                    data[len] = 0;  // AsyncWebSocket leaves room for the NUL
                    handleAppPush(data, len);
                }
                break;
            }
            default:
                break;
        }
    });

    // --- UI channel: portal clients; receive snapshots, may send commands. ---
    _wsUi.onEvent([this](AsyncWebSocket*, AsyncWebSocketClient* client,
                         AwsEventType type, void* arg, uint8_t* data, size_t len) {
        switch (type) {
            case WS_EVT_CONNECT: {
                String snap;
                serializeSnapshot(snap);
                client->text(snap);  // hand the new tab the current state at once
                break;
            }
            case WS_EVT_DATA: {
                auto* info = static_cast<AwsFrameInfo*>(arg);
                if (info->final && info->index == 0 && info->len == len &&
                    info->opcode == WS_TEXT) {
                    data[len] = 0;
                    handleUiCommand(data, len);
                }
                break;
            }
            default:
                break;
        }
    });

    _server.addHandler(&_wsApp);
    _server.addHandler(&_wsUi);

    // NOTE: routes below use the 2-arg on(uri, handler) form (method = ANY).
    // The explicit HTTP_GET token is ambiguous on arduino-esp32 v3 because both
    // ESP-IDF's http_parser.h and ESPAsyncWebServer define it. ANY is fine here
    // since these endpoints are only ever hit with GET.

    // Portal page (HTML kept in WebPortal.h, served from flash).
    _server.on("/", [](AsyncWebServerRequest* req) {
        req->send_P(200, "text/html; charset=utf-8", INDEX_HTML);
    });

    // REST snapshot for clients that prefer polling over the UI socket.
    _server.on("/np", [this](AsyncWebServerRequest* req) {
        String snap;
        serializeSnapshot(snap);
        req->send(200, "application/json", snap);
    });

    // REST control fallback: /cmd?a=next|prev|playpause|volup|voldn
    _server.on("/cmd", [this](AsyncWebServerRequest* req) {
        if (req->hasParam("a")) {
            const String a = req->getParam("a")->value();
            String msg = String("{\"t\":\"cmd\",\"a\":\"") + a + "\"}";
            _wsApp.textAll(msg);
            req->send(200, "application/json", "{\"ok\":true}");
        } else {
            req->send(400, "application/json", "{\"ok\":false}");
        }
    });

    _server.onNotFound([](AsyncWebServerRequest* req) {
        req->send(404, "text/plain", "Not found");
    });
}

void NetworkModule::handleAppPush(uint8_t* data, size_t len) {
    JsonDocument doc;
    const DeserializationError err = deserializeJson(doc, data, len);
    if (err) {
        Serial.printf("[ws/app] bad JSON: %s\n", err.c_str());
        return;
    }

    // Visualizer frame: {"t":"viz","b":[level,...]} -> store band levels for the
    // DANCING display. Sent frequently (~20 Hz), so keep this path cheap.
    if (doc["t"] == "viz") {
        JsonArray b = doc["b"].as<JsonArray>();
        uint8_t i = 0;
        for (JsonVariant v : b) {
            if (i >= NowPlaying::NUM_BANDS) break;
            const int lvl = v.as<int>();
            _np.bands[i++] = static_cast<uint8_t>(lvl < 0 ? 0 : (lvl > 100 ? 100 : lvl));
        }
        _np.bandsAtMs = millis();
        return;  // no track info; not mirrored to the portal
    }

    // Compact keys keep each push tiny (see README). Missing keys keep old value.
    if (doc["id"].is<const char*>()) _np.id           = doc["id"].as<const char*>();
    if (doc["ti"].is<const char*>()) _np.title        = doc["ti"].as<const char*>();
    if (doc["ar"].is<const char*>()) _np.artist       = doc["ar"].as<const char*>();
    if (doc["al"].is<const char*>()) _np.album        = doc["al"].as<const char*>();
    if (doc["th"].is<const char*>()) _np.thumbnailUrl = doc["th"].as<const char*>();
    if (doc["du"].is<long>())        _np.durationMs   = doc["du"].as<long>();

    const long pos     = doc["po"].is<long>() ? doc["po"].as<long>() : _np.currentPositionMs();
    const bool playing = doc["pl"].is<bool>() ? doc["pl"].as<bool>() : _np.playing;
    _np.stampPosition(pos, playing);
    _np.valid = true;

    broadcastSnapshot();  // mirror the change to any open portal tabs
}

void NetworkModule::handleUiCommand(uint8_t* data, size_t len) {
    JsonDocument doc;
    if (deserializeJson(doc, data, len)) return;
    const char* a = doc["a"].is<const char*>() ? doc["a"].as<const char*>() : nullptr;
    if (a) {
        String msg = String("{\"t\":\"cmd\",\"a\":\"") + a + "\"}";
        _wsApp.textAll(msg);  // browser button -> forward straight to the app
    }
}

void NetworkModule::sendControl(ControlEvent e) {
    const char* token = controlEventToken(e);
    if (!token[0]) return;
    String msg = String("{\"t\":\"cmd\",\"a\":\"") + token + "\"}";
    _wsApp.textAll(msg);
}

void NetworkModule::serializeSnapshot(String& out) const {
    JsonDocument doc;
    doc["t"]  = "np";
    doc["id"] = _np.id;
    doc["ti"] = _np.title;
    doc["ar"] = _np.artist;
    doc["al"] = _np.album;
    doc["th"] = _np.thumbnailUrl;
    doc["du"] = _np.durationMs;
    doc["po"] = _np.currentPositionMs();  // interpolated, so the portal is live
    doc["pl"] = _np.playing;
    doc["viz"] = _np.bandsFresh();        // true when live audio-reactive frames arrive
    JsonArray b = doc["b"].to<JsonArray>();
    for (uint8_t i = 0; i < NowPlaying::NUM_BANDS; ++i) b.add(_np.bands[i]);
    out = "";
    serializeJson(doc, out);
}

void NetworkModule::broadcastSnapshot() {
    if (_wsUi.count() == 0) return;
    String snap;
    serializeSnapshot(snap);
    _wsUi.textAll(snap);
}

String NetworkModule::ipString() const {
    return WiFi.isConnected() ? WiFi.localIP().toString() : String("0.0.0.0");
}
