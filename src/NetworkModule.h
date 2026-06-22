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
#include "NowPlaying.h"
#include "InputModule.h"

/**
 * @class NetworkModule
 * @brief Owns all connectivity and bridges the app, the LCD state and the portal.
 */
class NetworkModule {
public:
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

    /** @return The device IP as a string, or "0.0.0.0" if down. */
    String ipString() const;

private:
    NowPlaying&     _np;
    AsyncWebServer  _server;   ///< HTTP server (portal + REST fallback)
    AsyncWebSocket  _wsApp;    ///< Persistent app <-> ESP channel
    AsyncWebSocket  _wsUi;     ///< Browser portal channel
    volatile int    _appClients = 0;  ///< Live /app client count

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
