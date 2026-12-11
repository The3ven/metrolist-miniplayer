/**
 * @file    DeviceConnect.h
 * @brief   Metrolist Device Connect v2 peer for the ESP32-S3 mini display.
 *
 * Speaks the same encrypted protocol as the Android app and takes both roles:
 *   - Responder: advertises `_metrolist-connect._tcp` over mDNS and accepts the
 *     app on WebSocket `/connect`. Needed for the very first pairing, because a
 *     device only learns the phone's account fingerprint during a session.
 *   - Initiator: discovers the paired phone over mDNS and dials the app's own
 *     Device Connect server, reconnecting with the saved pair secret. This is
 *     what restores the link after a reboot or an app restart without relying
 *     on the phone's discovery.
 *
 * Security: P-256 ECDH + HKDF-SHA256 + AES-256-GCM, 6-digit SAS approval, pair
 * secret persisted in NVS. Once paired the display acts as a playback
 * controller: ATTACH, receive STATE/UPDATE, send COMMAND.
 *
 * The link is touched by the web server task, the dial-out task and the UI
 * task, so every entry point takes one mutex.
 *
 * Reference implementation: mock_deviceconnect.py
 */
#ifndef DEVICE_CONNECT_H
#define DEVICE_CONNECT_H

#include <Arduino.h>
#include <ESPAsyncWebServer.h>
#include <ArduinoJson.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <memory>
#include <vector>

#include "DcJsonScanner.h"
#include "DcWsClient.h"

class DeviceConnect {
public:
    /// One song of the queue, kept so UPDATE index changes can be mapped to text.
    struct QueueItem {
        String title;
        String artist;
        String album;
    };

    /// What the display needs. A copy, safe to read from any task.
    struct View {
        bool hasPair = false;       ///< A pair secret is stored for a phone.
        bool connected = false;     ///< Encrypted, paired link is up.
        bool waitingForState = false;  ///< Connected, but the app has not sent playback yet.
        bool hasTrack = false;      ///< A playback session with a current song.
        bool playing = false;
        String sas;                 ///< Pairing code while a new pairing is pending.
        String peerName;
        String title;
        String artist;
        String album;
        String queueTitle;          ///< Queue / mix name from the app.
        String error;               ///< Last playback error reported by the app.
        long positionMs = 0;
        long durationMs = 0;
        uint32_t positionAtMs = 0;  ///< millis() when positionMs was reported.
        float volume = 1.0f;
        int repeatMode = 0;         ///< 0 off, 1 all, 2 one.
        int index = -1;             ///< Position of the current song in the queue.
        int queueLength = 0;
        String role;                ///< "app-dialed" or "esp-dialed" once connected.
    };

    DeviceConnect();
    ~DeviceConnect();

    /// @brief Load the stored pair and register the `/connect` WebSocket endpoint.
    void begin(AsyncWebServer& server);

    /// @brief Heartbeat, attach retries. Call regularly from the main loop.
    void loop();

    /// @brief Snapshot for the display and the debug endpoints.
    View view();

    // Convenience accessors (lock internally) used by NetworkModule.
    bool connected();
    bool paired();
    const String sas();
    const String peerName();
    const String songTitle();
    const String artistName();
    const String queueTitle();
    bool playing();
    float volume();
    long positionMs();
    long durationMs();
    const String syncError();

    /// @brief Diagnostic fields for /dcstate.
    void addStateJson(JsonDocument& doc);

    /// @brief Recent protocol log, for /dclog (the console is not on the UART bridge).
    String logText();

    /// @brief Delete the stored pair and drop the link. The phone must pair again.
    bool forgetPair();

    const String& deviceId() const { return _deviceId; }

    /// @brief Transport commands. No-ops (returning false) without a playback session.
    bool sendCommand(const char* action);
    bool sendVolume(float volume);
    bool sendSeek(long positionMs);
    bool sendRepeat(int repeatMode);

private:
    class Lock;
    struct Transport;
    struct ServerTransport;
    struct ClientTransport;
    struct SyncSink;
    friend struct ServerTransport;
    friend struct ClientTransport;
    friend struct SyncSink;

    // --- server role (the app dials us) ---
    void onWsEvent(AsyncWebSocket* server, AsyncWebSocketClient* client, AwsEventType type, void* arg, uint8_t* data, size_t len);
    void onServerFrame(AsyncWebSocketClient* client, AwsFrameInfo* info, const uint8_t* data, size_t len);

    // --- dial-out role (we dial the app) ---
    static void initiatorTaskThunk(void* self);
    void initiatorMain();
    bool resolvePeer(IPAddress& host, uint16_t& port);
    bool peerDeviceIdFromMdns(const String& target, String& id);

    // --- protocol (lock held) ---
    void startSession(Transport* transport, bool initiator);
    void endSession(const char* why);
    void handleMessage(const uint8_t* data, size_t len);
    void dispatch(const char* type, const char* json, size_t len);
    void onHelloCommit(JsonDocument& doc);
    void onHello(JsonDocument& doc);
    void onIdentity(JsonDocument& doc);
    void onPairProof(JsonDocument& doc);
    void onPairRequest(JsonDocument& doc);
    void onPairApprove(JsonDocument& doc);
    void onPairCommit(JsonDocument& doc);
    void onDeviceInfo(JsonDocument& doc);
    void onAuthResult(JsonDocument& doc);
    void onBye();
    void onPing(JsonDocument& doc);
    void onPlaybackChunk(const char* json, size_t len);
    void applySync(SyncSink& sync);
    void tick();

    bool sendHelloCommit();
    bool sendHello();
    bool sendIdentity();
    bool sendPairProof();
    bool sendPairApproval();
    bool sendPairCommit();
    bool sendDeviceInfo();
    bool sendProof(const char* type, const char* phase);
    bool sendSync(const String& json);
    void sendCleartext(const char* type, const String& payloadJson);
    void sendEncrypted(const char* type, const String& payloadJson);
    void sendReplyError(const String& sessionId, const char* error);
    void scheduleAttach(uint32_t delayMs);
    void requestState(const char* why);
    void peerConnected();
    void maybeConnected();

    void loadPair();
    void savePair();
    void clearPair(const char* why);
    void updateSas();
    String transcriptHex() const;
    void logf(const char* fmt, ...);

    // --- persistent identity / pair ---
    String _deviceId;
    bool _hasPair = false;
    String _pairPeerId;            ///< deviceId of the paired phone.
    String _pairFingerprint;       ///< Account fingerprint the phone presented when paired.
    bool _pairAnonymous = true;    ///< Whether the phone was anonymous when paired.
    String _pairPeerName;
    std::vector<uint8_t> _pairSecret;

    // --- synchronization ---
    SemaphoreHandle_t _mutex = nullptr;
    class Lock {
    public:
        explicit Lock(DeviceConnect& dc) : _m(dc._mutex) { xSemaphoreTakeRecursive(_m, portMAX_DELAY); }
        ~Lock() { xSemaphoreGiveRecursive(_m); }
    private:
        SemaphoreHandle_t _m;
    };

    // --- dial-out transport (only touched by the initiator task) ---
    DcWsClient _ws;
    AsyncWebSocket* _serverWs = nullptr;

    // --- active session (guarded by _mutex) ---
    std::unique_ptr<Transport> _transport;
    bool _isInitiator = false;
    String _roleLocal;   ///< "initiator" or "responder" depending on who dialed.
    String _rolePeer;    ///< The other side's role.
    String _expectedPeerId;        ///< Dial-out only connects to this device.
    uint32_t _serverClientId = 0;  ///< AsyncWebSocketClient id of the active server session.
    volatile bool _clientCloseRequested = false;  ///< Set to make the dial-out task drop its socket.
    std::vector<uint8_t> _rx;      ///< Reassembly of a fragmented inbound frame (server role).

    bool _helloCommitSent = false;
    bool _helloSent = false;
    bool _identitySent = false;
    bool _proofSent = false;
    bool _pairRequestSent = false;
    bool _ourIdentityHasPair = false;
    bool _peerProofOk = false;
    bool _ourPairApproved = false;
    bool _peerPairApproved = false;
    bool _ourCommitSent = false;
    bool _peerPairCommitted = false;
    bool _reconnectPath = false;   ///< Both sides have a pair: authenticate instead of pairing.
    bool _paired = false;          ///< Pairing completed (CONNECTED).
    uint32_t _seqOut = 0;
    long _lastInSeq = -1;
    uint32_t _lastInboundMs = 0;
    uint32_t _lastPingMs = 0;
    String _peerId;
    String _peerName;
    String _peerFingerprint;
    bool _peerAnonymous = true;
    bool _peerSupportsCodePairing = false;
    String _sas;
    int _peerPlaybackVersion = 0;
    bool _deviceInfoSent = false;

    uint32_t _privKey = 0;
    std::vector<uint8_t> _pubDer;
    std::vector<uint8_t> _nonce;
    std::vector<uint8_t> _peerNonce;
    std::vector<uint8_t> _peerPubDer;
    std::vector<uint8_t> _peerCommitment;
    std::vector<uint8_t> _commitment;
    std::vector<uint8_t> _transcript;
    std::vector<uint8_t> _outKey;
    std::vector<uint8_t> _inKey;
    std::vector<uint8_t> _sessionPairSecret;
    std::vector<uint8_t> _ct;       ///< Scratch: decrypted frame input.
    std::vector<uint8_t> _plain;    ///< Scratch: decrypted frame output.

    // --- playback (guarded by _mutex) ---
    String _sessionId;
    long _queueRevision = 0;
    long _trackRevision = 0;
    long _revision = 0;
    int _index = -1;
    std::vector<QueueItem> _queue;
    DcJsonScanner _scanner;
    std::vector<uint8_t> _chunkRaw;  ///< Scratch: one decoded 24 KiB playback chunk.
    std::unique_ptr<SyncSink> _syncSink;  ///< Incremental parser sink for playback messages.
    std::vector<uint8_t> _clientOutbox;  ///< Dial-out task sends these bytes (protected by _mutex).
    String _syncMessageId;
    long _syncTotal = 0;
    uint32_t _attachAtMs = 0;
    uint32_t _attachInterval = 3000;
    uint32_t _lastStateRequestMs = 0;
    uint32_t _lastStateAtMs = 0;

    String _title;
    String _artist;
    String _album;
    String _queueTitle;
    String _syncError;
    bool _playing = false;
    bool _hasTrack = false;
    float _volume = 1.0f;
    int _repeatMode = 0;
    long _positionMs = 0;
    long _durationMs = 0;
    uint32_t _positionAtMs = 0;

    // --- diagnostics ---
    String _log;
    uint32_t _nextInitiatorAt = 0;
    uint32_t _lastServerSessionMs = 0;
    uint32_t _lastSessionEndMs = 0;   ///< millis() when the last session ended (grace period for dialing).
    uint32_t _dialAttempts = 0;
    uint32_t _dialSuccess = 0;
    uint32_t _serverSessions = 0;
    uint32_t _attachCount = 0;
    uint32_t _stateCount = 0;
    uint32_t _updateCount = 0;
    uint32_t _chunkCount = 0;
    uint32_t _dropCount = 0;
    String _lastEvent;
    String _lastResolve;
    size_t _largestStateBytes = 0;
};

#endif  // DEVICE_CONNECT_H
