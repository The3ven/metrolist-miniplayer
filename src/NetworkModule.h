/**
 * @file    NetworkModule.h
 * @brief   Wi-Fi provisioning, mDNS discovery, the WebSocket server that
 *          receives now-playing pushes from the app, the web portal, and the
 *          path that sends transport commands back to the app.
 *
 * Data flow (see README for the wire format):
 *   app  --(WS /app, JSON on change)-->  ESP  --(updates NowPlaying)
 *   ESP  --(WS /app, command JSON)----->  app  (next/prev/play-pause/volume)
 *   ESP  --(WS /ui broadcast + GET /)-->  browser  (portal renders album art)
 */
#ifndef NETWORK_MODULE_H
#define NETWORK_MODULE_H

#include <Arduino.h>
#include <ESPAsyncWebServer.h>
#include <functional>
#include "DeviceConnect.h"
#include "NowPlaying.h"
#include "InputModule.h"

/**
 * @class NetworkModule
 * @brief Owns all connectivity and bridges the app, the LCD state and the portal.
 */
class NetworkModule {
public:
    using StatusProvider = std::function<String()>;
    using ActionHandler  = std::function<void(const String& key, const String& value)>;

    /**
     * @brief Construct around the shared track state.
     * @param np Reference updated in place whenever the app pushes a snapshot.
     */
    explicit NetworkModule(NowPlaying& np);

    /**
     * @brief Bring up Wi-Fi (WiFiManager portal if unprovisioned), mDNS, OTA and
     *        the HTTP/WebSocket server.
     * @return true once Wi-Fi is connected, false if provisioning timed out.
     */
    bool begin();

    /** @brief Pump OTA and reap dead WebSocket clients. Call from the main loop. */
    void loop();

    /** @brief Clear stored Wi-Fi credentials and reboot into the setup AP. */
    void resetWiFi();

    /**
     * @brief Send a transport command to the connected app.
     * @param e Control intent from the input hardware / portal.
     */
    void sendControl(ControlEvent e);

    /** @return true while at least one app client holds the /app socket. */
    bool appConnected() const { return _appClients > 0; }

    /** @brief Device Connect peer (pairing, playback mirror, transport commands). */
    DeviceConnect& deviceConnect() { return _deviceConnect; }

    /** @return The device IP as a string, or "0.0.0.0" if down. */
    String ipString() const;

    /** @brief Register provider for /api/display/status JSON. */
    void setDisplayStatusProvider(StatusProvider fn) { _displayStatus = fn; }

    /** @brief Register handler for /api/display key/value actions. */
    void setDisplayActionHandler(ActionHandler fn) { _displayAction = fn; }

    /** @brief Register provider for /api/input JSON (raw control readings). Arg: reset histogram. */
    void setInputStatusProvider(std::function<String(bool reset)> fn) { _inputStatus = fn; }

private:
    NowPlaying&     _np;
    AsyncWebServer  _server;   ///< HTTP server (portal + REST fallback)
    AsyncWebSocket  _wsApp;    ///< Persistent app <-> ESP channel
    AsyncWebSocket  _wsUi;     ///< Browser portal channel
    DeviceConnect   _deviceConnect;  ///< Device Connect peer (encrypted protocol)
    volatile int    _appClients = 0;  ///< Live /app client count
    StatusProvider  _displayStatus = nullptr;
    ActionHandler   _displayAction = nullptr;
    std::function<String(bool)> _inputStatus = nullptr;
    bool            _otaUpdating = false;
    size_t          _otaWritten = 0;
    long            _seekTargetMs   = -1;  ///< Position of the last seek step (while held)
    uint32_t        _seekTargetAtMs = 0;   ///< millis() of the last seek step

    /** @brief Wire up all HTTP routes and WebSocket event handlers. */
    void setupRoutes();

    /**
     * @brief Parse a now-playing JSON push from the app and update @ref _np.
     * @param data Pointer to the (NUL-terminated) JSON text.
     * @param len  Byte length.
     */
    void handleAppPush(uint8_t* data, size_t len);

    /**
     * @brief Parse a control message from the portal and forward it to the app.
     * @param data Pointer to JSON text.
     * @param len  Byte length.
     */
    void handleUiCommand(uint8_t* data, size_t len);

    /**
     * @brief Serialise the current track state to compact JSON.
     * @param out Destination string (cleared and filled).
     */
    void serializeSnapshot(String& out) const;

    /** @brief Push the current snapshot to every connected portal client. */
    void broadcastSnapshot();
};

#endif  // NETWORK_MODULE_H
