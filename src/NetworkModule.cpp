/**
 * @file  NetworkModule.cpp
 * @brief Implementation of connectivity + the now-playing bridge. See header.
 */
#include "NetworkModule.h"
#include <Preferences.h>

#include <WiFi.h>
#include <WiFiManager.h>
#include <ESPmDNS.h>
#include <ArduinoOTA.h>
#include <ArduinoJson.h>
#include <Update.h>
#include <esp_wifi.h>

#include "Config.h"
#include "WebPortal.h"  // provides INDEX_HTML (const => internal linkage, so include it)

namespace {
String urlDecode(const String& in) {
    String out;
    out.reserve(in.length());
    for (size_t i = 0; i < in.length(); ++i) {
        const char c = in[i];
        if (c == '+') { out += ' '; }
        else if (c == '%' && i + 2 < in.length()) {
            char h[3] = {in[i + 1], in[i + 2], 0};
            out += static_cast<char>(strtol(h, nullptr, 16));
            i += 2;
        } else {
            out += c;
        }
    }
    return out;
}

String bodyParam(const String& body, const char* key) {
    const String needle = String(key) + "=";
    int start = 0;
    while (start <= (int)body.length()) {
        int amp = body.indexOf('&', start);
        const String part = body.substring(start, amp < 0 ? body.length() : amp);
        if (part.startsWith(needle)) return urlDecode(part.substring(needle.length()));
        if (amp < 0) break;
        start = amp + 1;
    }
    return String();
}
}  // namespace

NetworkModule::NetworkModule(NowPlaying& np)
    : _np(np),
      _server(net::HTTP_PORT),
      _wsApp(net::WS_APP_PATH),
      _wsUi(net::WS_UI_PATH) {}

bool NetworkModule::begin() {
    WiFi.mode(WIFI_STA);
    WiFi.setSleep(false);  // avoid DTIM/modem-sleep latency spikes on portal/WS

    // WiFiManager: connects with saved creds, or opens a captive setup AP named
    // net::AP_NAME if none are stored / connection fails within the timeout.
    WiFiManager wm;
    wm.setConfigPortalTimeout(net::CONFIG_PORTAL_SEC);
    if (!wm.autoConnect(net::AP_NAME)) {
        Serial.println(F("[net] WiFi provisioning failed/timed out"));
        return false;
    }
    WiFi.setSleep(false);
    Serial.printf("[net] WiFi connected: %s\n", ipString().c_str());

    // Loads the persisted identity/pair secret and registers /connect.
    _deviceConnect.begin(_server);

    // mDNS so the app can find us at metrolist.local without a hard-coded IP.
    if (MDNS.begin(net::MDNS_HOST)) {
        MDNS.addService("http", "tcp", net::HTTP_PORT);
        MDNS.addServiceTxt("http", "tcp", "app", "metrolist-miniplayer");
        // Device Connect advertisement: the Metrolist app discovers and pairs with us.
        MDNS.addService("metrolist-connect", "tcp", net::HTTP_PORT);
        MDNS.addServiceTxt("metrolist-connect", "tcp", "deviceId", _deviceConnect.deviceId());
        MDNS.addServiceTxt("metrolist-connect", "tcp", "deviceName", "Metrolist Mini Display");
        MDNS.addServiceTxt("metrolist-connect", "tcp", "deviceType", "unknown");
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
    _deviceConnect.loop();

    // Mirror the encrypted Device Connect session into the shared display model.
    const bool dcConnected = _deviceConnect.connected();
    const String dcSas = _deviceConnect.sas();
    const String dcTitle = _deviceConnect.songTitle();

    if (!dcSas.isEmpty() && !dcConnected) {
        // Pairing in progress: show the code the user must compare.
        static String shownSas;
        if (shownSas != dcSas) {
            shownSas = dcSas;
            _np.title = String("Pair code: ") + dcSas;
            _np.artist = "Approve in Metrolist";
            _np.album = "";
            _np.durationMs = 0;
            _np.valid = true;
            _np.stampPosition(0, false);
        }
    } else if (dcConnected && !dcTitle.isEmpty()) {
        static String lastTitle;
        static long lastPos = -1;
        static bool lastPlaying = false;
        if (lastTitle != dcTitle) {
            lastTitle = dcTitle;
            _np.title = dcTitle;
            _np.artist = _deviceConnect.artistName();
            _np.album = _deviceConnect.queueTitle();
            _np.valid = true;
            _np.durationMs = _deviceConnect.durationMs();
        }
        _np.durationMs = _deviceConnect.durationMs();
        if (_deviceConnect.positionMs() != lastPos || _deviceConnect.playing() != lastPlaying) {
            lastPos = _deviceConnect.positionMs();
            lastPlaying = _deviceConnect.playing();
            _np.stampPosition(lastPos, lastPlaying);
        }
    } else if (dcConnected) {
        // Connected but no song yet.
        static bool showedConnected = false;
        if (!showedConnected) {
            showedConnected = true;
            _np.title = String("Connected to ") + _deviceConnect.peerName();
            _np.artist = "Play a song in Metrolist";
            _np.album = "";
            _np.durationMs = 0;
            _np.valid = true;
            _np.stampPosition(0, false);
        }
    } else if (!_np.valid || _np.title.isEmpty()) {
        // Not connected and no legacy track: show a hint.
        static uint32_t lastHint = 0;
        if (millis() - lastHint > 2000) {
            lastHint = millis();
            _np.title = "Metrolist Mini Display";
            _np.artist = "Pair in Metrolist app";
            _np.album = _deviceConnect.deviceId();
            _np.durationMs = 0;
            _np.valid = true;
            _np.stampPosition(0, false);
        }
    }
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
        req->send(200, "text/html; charset=utf-8", INDEX_HTML);
    });

    // REST snapshot for clients that prefer polling over the UI socket.
    _server.on("/np", [this](AsyncWebServerRequest* req) {
        String snap;
        serializeSnapshot(snap);
        req->send(200, "application/json", snap);
    });

    // Debug view of the Device Connect session state.
    _server.on("/dcstate", [this](AsyncWebServerRequest* req) {
        JsonDocument doc;
        _deviceConnect.addStateJson(doc);
        {
            Preferences prefs;
            prefs.begin("deviceconnect", true);
            doc["nvsPeer"] = prefs.getString("pairPeer", "");
            String secret = prefs.getString("pairSecret", "");
            doc["nvsSecretLen"] = secret.length();
            doc["nvsSecretHead"] = secret.substring(0, 8);
            prefs.end();
        }
        String out;
        serializeJson(doc, out);
        req->send(200, "application/json", out);
    });
    _server.on("/dclog", [this](AsyncWebServerRequest* req) {
        req->send(200, "text/plain", _deviceConnect.logText());
    });
    _server.on("/dcreset", [this](AsyncWebServerRequest* req) {
        _deviceConnect.forgetPair();
        req->send(200, "application/json", "{\"ok\":true}");
    });

    // REST control fallback: /cmd?a=next|prev|playpause|volup|voldn
    _server.on("/cmd", [this](AsyncWebServerRequest* req) {
        if (req->hasParam("a")) {
            const String a = req->getParam("a")->value();
            String msg = String("{\"t\":\"cmd\",\"a\":\"") + a + "\"";
            if (req->hasParam("po")) msg += String(",\"po\":") + req->getParam("po")->value();
            if (req->hasParam("m"))  msg += String(",\"m\":")  + req->getParam("m")->value();
            msg += "}";
            _wsApp.textAll(msg);
            req->send(200, "application/json", "{\"ok\":true}");
        } else {
            req->send(400, "application/json", "{\"ok\":false}");
        }
    });

    // Raw control-input readings, for button-ladder calibration and diagnostics.
    // /api/input?reset=1 clears the histogram before responding.
    _server.on("/api/input", [this](AsyncWebServerRequest* req) {
        if (!_inputStatus) {
            req->send(503, "application/json", "{}");
            return;
        }
        const bool reset = req->hasParam("reset");
        req->send(200, "application/json", _inputStatus(reset));
    });

    // --- Wi-Fi status/settings API (matches device portal) ---
    _server.on("/api/wifi/status", [this](AsyncWebServerRequest* req) {
        JsonDocument doc;
        doc["connected"] = WiFi.isConnected();
        doc["ssid"] = WiFi.isConnected() ? WiFi.SSID() : String();
        doc["ip"] = ipString();
        doc["rssi"] = WiFi.isConnected() ? WiFi.RSSI() : 0;
        doc["host"] = net::MDNS_HOST;
        doc["fw"] = MINIPLAYER_VERSION;
        String out; serializeJson(doc, out);
        req->send(200, "application/json", out);
    });

    _server.on("/api/wifi/scan", [](AsyncWebServerRequest* req) {
        const int st = WiFi.scanComplete();
        JsonDocument doc;
        if (st == WIFI_SCAN_RUNNING) {
            doc["status"] = "scanning";
            doc["nets"] = JsonArray();
        } else if (st == WIFI_SCAN_FAILED) {
            WiFi.scanNetworks(true, true);  // async, include hidden
            doc["status"] = "scanning";
            doc["nets"] = JsonArray();
        } else {
            doc["status"] = "done";
            JsonArray nets = doc["nets"].to<JsonArray>();
            const int n = st;
            // unique by SSID, strongest first (scan results are usually sorted)
            for (int i = 0; i < n && nets.size() < 20; ++i) {
                const String ssid = WiFi.SSID(i);
                if (!ssid.length()) continue;
                bool seen = false;
                for (JsonVariant v : nets) if (v["ssid"].as<String>() == ssid) { seen = true; break; }
                if (seen) continue;
                JsonObject o = nets.add<JsonObject>();
                o["ssid"] = ssid;
                o["rssi"] = WiFi.RSSI(i);
                o["lock"] = WiFi.encryptionType(i) != WIFI_AUTH_OPEN;
            }
            WiFi.scanDelete();
        }
        String out; serializeJson(doc, out);
        req->send(200, "application/json", out);
    });

    _server.on("/api/wifi/save", [this](AsyncWebServerRequest* req) {
        const String ssid = req->hasParam("ssid", true) ? req->getParam("ssid", true)->value() : String();
        const String pass = req->hasParam("pass", true) ? req->getParam("pass", true)->value() : String();
        if (!ssid.length()) {
            req->send(400, "application/json", "{\"ok\":false,\"err\":\"ssid required\"}");
            return;
        }
        // Save credentials for next boot.
        WiFi.persistent(true);
        WiFi.mode(WIFI_STA);
        WiFi.begin(ssid.c_str(), pass.c_str());
        req->send(200, "application/json", "{\"ok\":true}");
        delay(300);
        ESP.restart();
    });

    _server.on("/api/wifi/forget", [](AsyncWebServerRequest* req) {
        req->send(200, "application/json", "{\"ok\":true}");
        delay(200);
        WiFiManager wm;
        wm.resetSettings();
        delay(200);
        ESP.restart();
    });

    // --- Display API ---
    _server.on("/api/display/status", [this](AsyncWebServerRequest* req) {
        String out = _displayStatus ? _displayStatus() : String("{\"backlight\":true,\"bright\":80,\"dancing\":true}");
        req->send(200, "application/json", out);
    });

    _server.on("/api/display", [this](AsyncWebServerRequest* req) {
        const String key = req->hasParam("key", true) ? req->getParam("key", true)->value()
                          : (req->hasParam("key") ? req->getParam("key")->value() : String());
        const String val = req->hasParam("val", true) ? req->getParam("val", true)->value()
                          : (req->hasParam("val") ? req->getParam("val")->value() : String());
        if (key.length() && _displayAction) _displayAction(key, val);
        String out = _displayStatus ? _displayStatus() : String("{\"ok\":true}");
        req->send(200, "application/json", out);
    });

    // --- OTA firmware update (multipart upload) ---
    _server.on("/api/update", WebRequestMethod::HTTP_POST,
        [this](AsyncWebServerRequest* req) {
            const bool ok = !_otaUpdating && !Update.hasError();
            req->send(ok ? 200 : 500, "application/json", ok ? "{\"ok\":true}" : "{\"ok\":false}");
            if (ok) {
                delay(300);
                ESP.restart();
            } else {
                Update.abort();
            }
        },
        [this](AsyncWebServerRequest* req, String filename, size_t index, uint8_t* data, size_t len, bool final) {
            (void)req;
            if (index == 0) {
                _otaUpdating = true;
                _otaWritten = 0;
                Serial.printf("[ota] start: %s\n", filename.c_str());
                if (!Update.begin(UPDATE_SIZE_UNKNOWN)) {
                    Update.printError(Serial);
                }
            }
            if (!Update.hasError() && len) {
                if (Update.write(data, len) != len) Update.printError(Serial);
                else _otaWritten += len;
            }
            if (final) {
                if (Update.end(true)) Serial.printf("[ota] ok, %u bytes\n", (unsigned)_otaWritten);
                else { Update.printError(Serial); _otaUpdating = false; }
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

    // Lyric line: {"t":"ly","l":"..."} -> shown on one of the text rows. Sent only
    // when the current line changes, so this is cheap and not worth mirroring to
    // the portal as a broadcast (it is still visible in /np for debugging).
    if (doc["t"] == "ly") {
        _np.lyricLine = doc["l"].is<const char*>() ? String(doc["l"].as<const char*>()) : String();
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
    if (doc["fa"].is<bool>())        _np.favorite     = doc["fa"].as<bool>();
    if (doc["vo"].is<int>())         _np.volume       = constrain(doc["vo"].as<int>(), 0, 100);
    if (doc["sh"].is<bool>())        _np.shuffle      = doc["sh"].as<bool>();
    if (doc["rp"].is<int>())         _np.repeatMode   = constrain(doc["rp"].as<int>(), 0, 2);
    if (doc["nx"].is<const char*>()) _np.nextTitle    = doc["nx"].as<const char*>();
    if (doc["sl"].is<long>()) {
        _np.sleepRemainingS = doc["sl"].as<long>();
        _np.sleepAtMs = millis();
    }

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
    if (!a) return;
    // Forward command as-is (supports args like seek position or sleep minutes).
    String msg;
    serializeJson(doc, msg);
    _wsApp.textAll(msg);  // browser button -> forward straight to the app
}

void NetworkModule::sendControl(ControlEvent e) {
    // Prefer the encrypted Device Connect link when it is up.
    if (_deviceConnect.connected()) {
        switch (e) {
            case ControlEvent::NEXT: _deviceConnect.sendCommand("NEXT"); break;
            case ControlEvent::PREV: _deviceConnect.sendCommand("PREVIOUS"); break;
            case ControlEvent::PLAY_PAUSE: _deviceConnect.sendCommand(_np.playing ? "PAUSE" : "PLAY"); break;
            case ControlEvent::VOL_UP: _deviceConnect.sendVolume(min(1.0f, _deviceConnect.volume() + 0.1f)); break;
            case ControlEvent::VOL_DOWN: _deviceConnect.sendVolume(max(0.0f, _deviceConnect.volume() - 0.1f)); break;
            case ControlEvent::SEEK_FWD: _deviceConnect.sendSeek(_np.currentPositionMs() + ladder::SEEK_STEP_MS); break;
            case ControlEvent::SEEK_BACK: {
                const long target = _np.currentPositionMs() - static_cast<long>(ladder::SEEK_STEP_MS);
                _deviceConnect.sendSeek(target > 0 ? target : 0);
                break;
            }
            default: break;
        }
    }
    // Seek is relative: turn the hold into an absolute position the app accepts.
    // Repeated steps while the button is held compound off the previous target so
    // the song keeps scrubbing even before the app's position snapshot arrives.
    if (e == ControlEvent::SEEK_FWD || e == ControlEvent::SEEK_BACK) {
        const uint32_t now = millis();
        long base;
        if (_seekTargetMs >= 0 && (now - _seekTargetAtMs) < 2000) {
            base = _seekTargetMs;
            if (_np.playing) base += static_cast<long>(now - _seekTargetAtMs);
        } else {
            base = _np.currentPositionMs();
        }
        const long step = static_cast<long>(ladder::SEEK_STEP_MS);
        long pos = base + (e == ControlEvent::SEEK_FWD ? step : -step);
        if (pos < 0) pos = 0;
        if (_np.durationMs > 0 && pos > _np.durationMs) pos = _np.durationMs;
        _seekTargetMs   = pos;
        _seekTargetAtMs = now;
        String msg = String("{\"t\":\"cmd\",\"a\":\"seek\",\"po\":") + pos + "}";
        _wsApp.textAll(msg);
        return;
    }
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
    doc["fa"] = _np.favorite;
    doc["vo"] = _np.volume;
    doc["sh"] = _np.shuffle;
    doc["rp"] = _np.repeatMode;
    doc["nx"] = _np.nextTitle;
    doc["sl"] = _np.currentSleepRemainingS();
    doc["ly"] = _np.lyricLine;            // current lyric line (may be empty)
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
