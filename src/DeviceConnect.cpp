/**
 * @file    DeviceConnect.cpp
 * @brief   Device Connect v2 responder AND initiator for the ESP32-S3 mini display.
 *
 * See DeviceConnect.h and mock_deviceconnect.py for the protocol.
 */
#include "DeviceConnect.h"

#include <Arduino.h>
#include <Preferences.h>
#include <esp_mac.h>
#include <esp_random.h>
#include <psa/crypto.h>
#include <ESPmDNS.h>
#include <WiFi.h>
#include <freertos/task.h>

namespace {

const char* const V2 = "metrolist-device-connect-v2";
const char* const ROLE_LOCAL = "responder";   // role string used when we are the responder
const char* const ROLE_PEER = "initiator";     // the app is always the initiator
const char* const ROLE_INITIATOR = "initiator";
const char* const ROLE_RESPONDER = "responder";
const size_t PLAYBACK_CHUNK_BYTES = 24 * 1024;
const size_t MAX_PLAYBACK_BYTES = 8 * 1024 * 1024;
const size_t MAX_FRAME_BYTES = 128 * 1024;
const uint32_t HEARTBEAT_IDLE_MS = 20000;
const size_t kLogBytes = 8192;
const size_t kMaxQueueItems = 500;

const char* const B64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

// ---- base64 ----
String b64(const uint8_t* data, size_t len) {
    String out;
    out.reserve(4 * ((len + 2) / 3));
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = (uint32_t)data[i] << 16;
        if (i + 1 < len) v |= (uint32_t)data[i + 1] << 8;
        if (i + 2 < len) v |= data[i + 2];
        out += B64[(v >> 18) & 63];
        out += B64[(v >> 12) & 63];
        out += (i + 1 < len) ? B64[(v >> 6) & 63] : '=';
        out += (i + 2 < len) ? B64[v & 63] : '=';
    }
    return out;
}
bool unb64Span(const char* s, size_t n, std::vector<uint8_t>& out) {
    if (n == 0 || n % 4 != 0) return false;
    out.clear();
    out.reserve(3 * n / 4);
    for (size_t i = 0; i < n; i += 4) {
        const bool lastGroup = (i + 4 == n);
        int vals[4];
        for (int j = 0; j < 4; j++) {
            char c = s[i + j];
            if (c == '=') vals[j] = -2;
            else {
                const char* pos = strchr(B64, c);
                if (!pos) return false;
                vals[j] = pos - B64;
            }
        }
        if (vals[0] < 0 || vals[1] < 0) return false;
        // '=' is padding and may only appear in the final group, as "xx==" or
        // "xxx=". Anything else ("=xxx", "x=xx", "xx=x", padding mid-input) is
        // malformed. Padding is normal base64, not an error.
        if (vals[2] < 0 || vals[3] < 0) {
            if (!lastGroup) return false;
            if (vals[2] == -2 && vals[3] != -2) return false;
        }
        uint32_t v = ((uint32_t)vals[0] << 18) | ((uint32_t)vals[1] << 12);
        if (vals[2] >= 0) v |= (uint32_t)vals[2] << 6;
        if (vals[3] >= 0) v |= vals[3];
        out.push_back(v >> 16);
        if (vals[2] >= 0) out.push_back((v >> 8) & 0xff);
        if (vals[3] >= 0) out.push_back(v & 0xff);
    }
    // canonical check
    return b64(out.data(), out.size()) == String(s, n);
}
bool unb64Lenient(const char* s, size_t n, std::vector<uint8_t>& out);  // defined below
int unb64Into(const char* s, size_t n, uint8_t* out) {
    std::vector<uint8_t> tmp;
    if (!unb64Span(s, n, tmp)) {
        // Same fallback as the envelope payload: the app's base64 is not always
        // canonically padded.
        if (!unb64Lenient(s, n, tmp)) return -1;
    }
    memcpy(out, tmp.data(), tmp.size());
    return static_cast<int>(tmp.size());
}
// Lenient decode: accepts any padding, no canonical check. Used for NVS-stored secrets.
bool unb64Lenient(const char* s, size_t n, std::vector<uint8_t>& out) {
    if (n == 0) return false;
    out.clear();
    out.reserve(3 * n / 4 + 4);
    int val = 0, bits = -8;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        int d;
        if (c == '=') break;
        else if (c >= 'A' && c <= 'Z') d = c - 'A';
        else if (c >= 'a' && c <= 'z') d = c - 'a' + 26;
        else if (c >= '0' && c <= '9') d = c - '0' + 52;
        else if (c == '+') d = 62;
        else if (c == '/') d = 63;
        else return false;
        val = (val << 6) + d;
        bits += 6;
        if (bits >= 0) {
            out.push_back((val >> bits) & 0xFF);
            bits -= 8;
        }
    }
    return !out.empty();
}

// Byte-wise string comparison: the same order Kotlin's String.compareTo uses
// for the ASCII device ids (UTF-16 code units, unsigned).
int byteCompare(const String& a, const String& b) {
    const size_t n = a.length() < b.length() ? a.length() : b.length();
    for (size_t i = 0; i < n; i++) {
        const uint8_t ca = static_cast<uint8_t>(a[i]);
        const uint8_t cb = static_cast<uint8_t>(b[i]);
        if (ca != cb) return ca < cb ? -1 : 1;
    }
    if (a.length() == b.length()) return 0;
    return a.length() < b.length() ? -1 : 1;
}

// ---- crypto ----
std::vector<uint8_t> sha256(const std::vector<uint8_t>& data) {
    std::vector<uint8_t> out(32);
    size_t olen = 0;
    if (psa_hash_compute(PSA_ALG_SHA_256, data.data(), data.size(), out.data(), out.size(), &olen) != PSA_SUCCESS) {
        out.clear();
    }
    return out;
}
std::vector<uint8_t> hmac(const std::vector<uint8_t>& key, const std::vector<uint8_t>& data) {
    std::vector<uint8_t> out(32);
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_MESSAGE);
    psa_set_key_algorithm(&attr, PSA_ALG_HMAC(PSA_ALG_SHA_256));
    psa_set_key_type(&attr, PSA_KEY_TYPE_HMAC);
    psa_key_id_t keyId;
    if (psa_import_key(&attr, key.data(), key.size(), &keyId) != PSA_SUCCESS) return out;
    size_t olen = 0;
    psa_mac_compute(keyId, PSA_ALG_HMAC(PSA_ALG_SHA_256), data.data(), data.size(), out.data(), out.size(), &olen);
    psa_destroy_key(keyId);
    return out;
}
void appendU32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(v >> 24); out.push_back(v >> 16); out.push_back(v >> 8); out.push_back(v);
}
void appendLP(std::vector<uint8_t>& out, const uint8_t* data, size_t len) { appendU32(out, len); out.insert(out.end(), data, data + len); }
void appendLP(std::vector<uint8_t>& out, const std::vector<uint8_t>& part) { appendLP(out, part.data(), part.size()); }
void appendLP(std::vector<uint8_t>& out, const String& part) { appendLP(out, (const uint8_t*)part.c_str(), part.length()); }
void appendLP(std::vector<uint8_t>& out, const char* s) { appendLP(out, (const uint8_t*)s, strlen(s)); }
std::vector<uint8_t> hkdf(const std::vector<uint8_t>& ikm, const std::vector<uint8_t>& salt, const String& info) {
    std::vector<uint8_t> zeros(32, 0);
    std::vector<uint8_t> prk = hmac(salt.empty() ? zeros : salt, ikm);
    std::vector<uint8_t> infoBytes(info.begin(), info.end());
    infoBytes.push_back(1);
    return hmac(prk, infoBytes);
}
const uint8_t SPKI_P256_PREFIX[26] = {
    0x30, 0x59, 0x30, 0x13, 0x06, 0x07, 0x2A, 0x86, 0x48, 0xCE, 0x3D, 0x02, 0x01,
    0x06, 0x08, 0x2A, 0x86, 0x48, 0xCE, 0x3D, 0x03, 0x01, 0x07, 0x03, 0x42, 0x00,
};
bool generateKey(uint32_t& privKeyOut, std::vector<uint8_t>& pubDerOut) {
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attr, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
    psa_set_key_bits(&attr, 256);
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_DERIVE);
    psa_set_key_algorithm(&attr, PSA_ALG_ECDH);
    psa_key_id_t key;
    if (psa_generate_key(&attr, &key) != PSA_SUCCESS) return false;
    uint8_t raw[65];
    size_t olen = 0;
    if (psa_export_public_key(key, raw, sizeof(raw), &olen) != PSA_SUCCESS) { psa_destroy_key(key); return false; }
    privKeyOut = key;
    pubDerOut.assign(SPKI_P256_PREFIX, SPKI_P256_PREFIX + sizeof(SPKI_P256_PREFIX));
    pubDerOut.insert(pubDerOut.end(), raw, raw + olen);
    return true;
}
bool deriveShared(uint32_t privKey, const std::vector<uint8_t>& peerDer, std::vector<uint8_t>& sharedOut) {
    if (peerDer.size() != sizeof(SPKI_P256_PREFIX) + 65) return false;
    sharedOut.resize(32);
    size_t olen = 0;
    return psa_raw_key_agreement(PSA_ALG_ECDH, privKey, peerDer.data() + sizeof(SPKI_P256_PREFIX), 65,
                                 sharedOut.data(), sharedOut.size(), &olen) == PSA_SUCCESS;
}
bool aesGcmEncrypt(const std::vector<uint8_t>& key, const std::vector<uint8_t>& plaintext, const String& aad, std::vector<uint8_t>& out) {
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attr, PSA_KEY_TYPE_AES);
    psa_set_key_bits(&attr, 256);
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_ENCRYPT);
    psa_set_key_algorithm(&attr, PSA_ALG_GCM);
    psa_key_id_t keyId;
    if (psa_import_key(&attr, key.data(), key.size(), &keyId) != PSA_SUCCESS) return false;
    out.resize(12 + plaintext.size() + 16);
    esp_fill_random(out.data(), 12);
    size_t olen = 0;
    psa_status_t status = psa_aead_encrypt(keyId, PSA_ALG_GCM, out.data(), 12,
                                           (const uint8_t*)aad.c_str(), aad.length(), plaintext.data(), plaintext.size(),
                                           out.data() + 12, out.size() - 12, &olen);
    psa_destroy_key(keyId);
    return status == PSA_SUCCESS;
}
bool aesGcmDecrypt(const std::vector<uint8_t>& key, const std::vector<uint8_t>& data, const String& aad, std::vector<uint8_t>& plain) {
    if (data.size() < 12 + 16) return false;
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attr, PSA_KEY_TYPE_AES);
    psa_set_key_bits(&attr, 256);
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_DECRYPT);
    psa_set_key_algorithm(&attr, PSA_ALG_GCM);
    psa_key_id_t keyId;
    if (psa_import_key(&attr, key.data(), key.size(), &keyId) != PSA_SUCCESS) return false;
    plain.assign(data.size() - 12 - 16, 0);
    size_t olen = 0;
    psa_status_t status = psa_aead_decrypt(keyId, PSA_ALG_GCM, data.data(), 12,
                                           (const uint8_t*)aad.c_str(), aad.length(),
                                           data.data() + 12, data.size() - 12, plain.data(), plain.size(), &olen);
    psa_destroy_key(keyId);
    if (status != PSA_SUCCESS) plain.clear();
    return status == PSA_SUCCESS;
}
void appendVersion(std::vector<uint8_t>& out) {
    appendU32(out, 4); appendU32(out, 2);
}
std::vector<uint8_t> helloCommitment(const String& role, const String& deviceId, const std::vector<uint8_t>& nonce, const std::vector<uint8_t>& pub) {
    std::vector<uint8_t> t;
    appendLP(t, String(V2) + "/hello-commit");
    appendVersion(t);
    appendLP(t, role);
    appendLP(t, deviceId);
    appendLP(t, nonce);
    appendLP(t, pub);
    return sha256(t);
}
std::vector<uint8_t> computeProof(const std::vector<uint8_t>& secret, const char* phase, const char* senderRole,
                                  const String& senderId, const String& receiverId, const std::vector<uint8_t>& transcript) {
    std::vector<uint8_t> t;
    appendLP(t, String(V2));
    appendLP(t, String(phase));
    appendLP(t, String(senderRole));
    appendLP(t, senderId);
    appendLP(t, receiverId);
    appendLP(t, transcript);
    return hmac(secret, t);
}

// ---- flat JSON helpers for small envelopes ----
const char* skipWs(const char* p, const char* end) {
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
    return p;
}
bool skipValue(const char*& p, const char* end) {
    p = skipWs(p, end);
    if (p >= end) return false;
    if (*p == '"') {
        p++;
        while (p < end) {
            if (*p == '\\') { p += 2; continue; }
            if (*p == '"') { p++; return true; }
            p++;
        }
        return false;
    }
    if (*p == '{' || *p == '[') {
        char open = *p, close = open == '{' ? '}' : ']';
        int depth = 0;
        const char* start = p;
        while (p < end) {
            if (*p == '"') {
                p++;
                while (p < end) { if (*p == '\\') { p += 2; continue; } if (*p == '"') { p++; break; } p++; }
                continue;
            }
            if (*p == open) depth++;
            else if (*p == close) { if (--depth == 0) { p++; return true; } }
            p++;
        }
        return false;
    }
    // literal or number
    while (p < end && *p != ',' && *p != '}' && *p != ']' && !isSpace(*p)) p++;
    return true;
}
/// Find the raw value token for @p key in a flat JSON object. The token pointer
/// points at the first byte of the value (including the quotes for strings).
bool flatValue(const char* json, size_t len, const char* key, const char*& v, size_t& vLen) {
    const char* p = json;
    const char* end = json + len;
    p = skipWs(p, end);
    if (p >= end || *p != '{') return false;
    p++;
    for (;;) {
        p = skipWs(p, end);
        if (p >= end) return false;
        if (*p == '}') return false;
        if (*p != '"') return false;
        // parse key
        p++;
        size_t keyLen = strlen(key);
        // simple match: collect the key text
        std::vector<char> kbuf;
        while (p < end && *p != '"') {
            if (*p == '\\') { p++; if (p < end) { kbuf.push_back(*p); p++; } }
            else { kbuf.push_back(*p); p++; }
        }
        if (p >= end) return false;
        p++;  // closing quote
        bool match = (kbuf.size() == keyLen && memcmp(kbuf.data(), key, keyLen) == 0);
        p = skipWs(p, end);
        if (p >= end || *p != ':') return false;
        p++;
        const char* valueStart = skipWs(p, end);
        const char* val = valueStart;
        size_t valLen = 0;
        // measure the value token
        const char* m = val;
        if (m >= end) return false;
        if (*m == '"') {
            m++;
            while (m < end) { if (*m == '\\') { m += 2; continue; } if (*m == '"') { m++; break; } m++; }
        } else {
            const char* before = m;
            if (!skipValue(m, end)) return false;
            m = m;  // skipValue advances m
        }
        valLen = m - val;
        if (match) { v = val; vLen = valLen; return true; }
        // advance
        if (!skipValue(val, end)) return false;
        p = val;
        if (p < end && *p == ',') { p++; continue; }
        if (p < end && *p == '}') return false;  // no match
        return false;
    }
}

}  // namespace

// ---- DeviceConnect ----

// ---- SyncSink ----

struct DeviceConnect::SyncSink : DcJsonScanner::Sink {
    DeviceConnect* dc = nullptr;
    String type;
    // common / STATE
    String sessionId, error, queueStateId, repeatMode, queueTitle;
    long long queueRevision = 0, trackRevision = 0, revision = 0, currentIndex = -1;
    long long positionMs = 0, durationMs = 0;
    bool playing = false, ready = true;
    double volume = 1.0, speed = 1.0;
    long long index = -1;
    std::vector<DeviceConnect::QueueItem> items;
    DeviceConnect::QueueItem cur;
    int pending = 0;

    void reset() {
        type = ""; sessionId = ""; error = ""; queueStateId = ""; repeatMode = "OFF"; queueTitle = "";
        queueRevision = 0; trackRevision = 0; revision = 0; currentIndex = -1;
        positionMs = 0; durationMs = 0; playing = false; ready = true; volume = 1.0; speed = 1.0;
        index = -1; items.clear(); cur = DeviceConnect::QueueItem(); pending = 0;
    }

    bool wantString(const char* path) override {
        static const char* wanted[] = {
            "type", "sessionId", "error", "queueStateId", "repeatMode",
            "snapshot/sessionId", "snapshot/playback/title", "snapshot/playback/repeatMode",
            "snapshot/playback/queue/displayedItems[]/title",
            "snapshot/playback/queue/displayedItems[]/artists[]/name",
            "snapshot/playback/queue/displayedItems[]/album/name",
        };
        for (const char* w : wanted) if (strcmp(w, path) == 0) return true;
        return false;
    }

    void onContainer(const char* path, int idx, bool start, bool isArray) override {
        if (isArray) return;
        if (strcmp(path, "snapshot/playback/queue/displayedItems[]") == 0) {
            if (start) {
                if (idx >= 0 && (size_t)idx < kMaxQueueItems) {
                    if ((size_t)idx >= items.size()) items.resize(idx + 1);
                    cur = DeviceConnect::QueueItem();
                }
            } else {
                if (idx >= 0 && (size_t)idx < kMaxQueueItems && (size_t)idx < items.size()) {
                    items[idx] = cur;
                }
                cur = DeviceConnect::QueueItem();
            }
        }
    }

    void onValue(const DcJsonScanner::Value& v) override {
        const char* p = v.path;
        if (!strcmp(p, "type")) type = v.str;
        else if (!strcmp(p, "sessionId")) sessionId = v.str;
        else if (!strcmp(p, "error")) error = v.str;
        else if (!strcmp(p, "index")) index = v.integer;
        else if (!strcmp(p, "queueStateId")) queueStateId = v.str;
        else if (!strcmp(p, "repeatMode")) repeatMode = v.str;
        else if (!strcmp(p, "snapshot/sessionId")) sessionId = v.str;
        else if (!strcmp(p, "snapshot/queueRevision")) queueRevision = v.integer;
        else if (!strcmp(p, "snapshot/trackRevision")) trackRevision = v.integer;
        else if (!strcmp(p, "snapshot/revision")) revision = v.integer;
        else if (!strcmp(p, "snapshot/playback/title")) queueTitle = v.str;
        else if (!strcmp(p, "snapshot/playback/repeatMode")) repeatMode = v.str;
        else if (!strcmp(p, "snapshot/playback/queue/currentIndex")) currentIndex = v.integer;
        else if (!strcmp(p, "snapshot/playback/playing")) playing = v.boolean;
        else if (!strcmp(p, "snapshot/playback/ready")) ready = v.boolean;
        else if (!strcmp(p, "snapshot/playback/positionMs")) positionMs = v.integer;
        else if (!strcmp(p, "snapshot/playback/durationMs")) durationMs = v.integer;
        else if (!strcmp(p, "snapshot/playback/volume")) volume = v.number;
        else if (!strcmp(p, "snapshot/playback/speed")) speed = v.number;
        else if (!strcmp(p, "snapshot/playback/queue/displayedItems[]/title")) cur.title = v.str;
        else if (!strcmp(p, "snapshot/playback/queue/displayedItems[]/artists[]/name")) {
            if (!cur.artist.isEmpty()) cur.artist += ", ";
            cur.artist += v.str;
        } else if (!strcmp(p, "snapshot/playback/queue/displayedItems[]/album/name")) cur.album = v.str;
        else if (!strcmp(p, "positionMs")) positionMs = v.integer;
        else if (!strcmp(p, "durationMs")) durationMs = v.integer;
        else if (!strcmp(p, "playing")) playing = v.boolean;
        else if (!strcmp(p, "volume")) volume = v.number;
        else if (!strcmp(p, "speed")) speed = v.number;
        else if (!strcmp(p, "ready")) ready = v.boolean;
        else if (!strcmp(p, "queueRevision")) queueRevision = v.integer;
        else if (!strcmp(p, "trackRevision")) trackRevision = v.integer;
        else if (!strcmp(p, "revision")) revision = v.integer;
        // (index already handled via "index" above)
    }

    void apply(DeviceConnect* d) {
        if (!dc) return;
        dc->applySync(*this);
    }
};

// ---- Transport implementations ----

struct DeviceConnect::Transport {
    virtual ~Transport() = default;
    virtual bool send(const char* data, size_t len) = 0;
    virtual void close() = 0;
    virtual const char* name() const = 0;
};

struct DeviceConnect::ServerTransport : DeviceConnect::Transport {
    DeviceConnect* owner;
    AsyncWebSocketClient* client;
    ServerTransport(DeviceConnect* o, AsyncWebSocketClient* c) : owner(o), client(c) {}
    bool send(const char* data, size_t len) override {
        if (!client) return false;
        return client->text(reinterpret_cast<const uint8_t*>(data), len) > 0;
    }
    void close() override { if (client) client->close(); }
    const char* name() const override { return "app-dialed"; }
};

struct DeviceConnect::ClientTransport : DeviceConnect::Transport {
    DeviceConnect* owner;
    ClientTransport(DeviceConnect* o) : owner(o) {}
    bool send(const char* data, size_t len) override {
        Lock lk(*owner);
        if (!owner->_ws.isOpen()) return false;
        owner->_clientOutbox.insert(owner->_clientOutbox.end(), data, data + len);
        return true;
    }
    void close() override { owner->_clientCloseRequested = true; }
    const char* name() const override { return "esp-dialed"; }
};

// (applySync is defined above)

DeviceConnect::DeviceConnect() = default;
DeviceConnect::~DeviceConnect() {
    if (_mutex) { vSemaphoreDelete(_mutex); _mutex = nullptr; }
}

void DeviceConnect::begin(AsyncWebServer& server) {
    psa_crypto_init();
    _mutex = xSemaphoreCreateRecursiveMutex();
    _syncSink.reset(new SyncSink());
    _syncSink->dc = this;
    // NVS
    {
        Preferences prefs;
        prefs.begin("deviceconnect", false);
        String id = prefs.getString("deviceId", "");
        if (id.isEmpty()) {
            uint8_t mac[6];
            esp_read_mac(mac, ESP_MAC_WIFI_STA);
            char buf[24];
            snprintf(buf, sizeof(buf), "esp32-%02x%02x%02x", mac[3], mac[4], mac[5]);
            id = buf;
            prefs.putString("deviceId", id);
        }
        prefs.end();
        _deviceId = id;
    }
    loadPair();
    _serverWs = new AsyncWebSocket("/connect");
    _serverWs->onEvent([this](AsyncWebSocket* s, AsyncWebSocketClient* c, AwsEventType t, void* arg, uint8_t* data, size_t len) {
        onWsEvent(s, c, t, arg, data, len);
    });
    server.addHandler(_serverWs);

    // dial-out task
    xTaskCreatePinnedToCore(initiatorTaskThunk, "dcinit", 10240, this, 2, nullptr, 0);
    logf("Device Connect endpoint /connect ready (id=%s, hasPair=%d)", _deviceId.c_str(), _hasPair);
}

void DeviceConnect::logf(const char* fmt, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    Serial.println(buf);
    // ring buffer
    if (_log.length() > kLogBytes) {
        _log = _log.substring(_log.length() - kLogBytes / 2);
    }
    _log += buf;
    _log += '\n';
}

String DeviceConnect::logText() {
    Lock lk(*this);
    return _log;
}

void DeviceConnect::loadPair() {
    Preferences prefs;
    prefs.begin("deviceconnect", true);
    _pairPeerId = prefs.getString("pairPeer", "");
    String secret = prefs.getString("pairSecret", "");
    _pairFingerprint = prefs.getString("pairFp", "");
    _pairAnonymous = prefs.getBool("pairAnon", true);
    _pairPeerName = prefs.getString("pairPeerName", "");
    prefs.end();
    std::vector<uint8_t> decoded;
    bool ok = !_pairPeerId.isEmpty() && !secret.isEmpty() &&
              (unb64Span(secret.c_str(), secret.length(), decoded) ||
               unb64Lenient(secret.c_str(), secret.length(), decoded));
    logf("loadPair: secretLen=%d decoded=%d ok=%d", (int)secret.length(), (int)decoded.size(), ok);
    if (ok && decoded.size() == 32) {
        _hasPair = true;
        _pairSecret = decoded;
    } else {
        _hasPair = false;
    }
    logf("loadPair: hasPair=%d peer=%s", _hasPair, _pairPeerId.c_str());
}

void DeviceConnect::savePair() {
    Preferences prefs;
    prefs.begin("deviceconnect", false);
    prefs.putString("pairPeer", _peerId);
    prefs.putString("pairSecret", b64(_sessionPairSecret.data(), _sessionPairSecret.size()));
    prefs.putString("pairFp", _pairFingerprint);
    prefs.putBool("pairAnon", _pairAnonymous);
    prefs.putString("pairPeerName", _peerName);
    prefs.end();
    _hasPair = true;
    _pairPeerId = _peerId;
    _pairSecret = _sessionPairSecret;
    _pairFingerprint = _peerFingerprint;
    _pairAnonymous = _peerAnonymous;
    _pairPeerName = _peerName;
    logf("pair saved for %s", _peerId.c_str());
}

void DeviceConnect::clearPair(const char* why) {
    Preferences prefs;
    prefs.begin("deviceconnect", false);
    prefs.remove("pairPeer");
    prefs.remove("pairSecret");
    prefs.remove("pairFp");
    prefs.remove("pairAnon");
    prefs.remove("pairPeerName");
    prefs.end();
    _hasPair = false;
    _pairPeerId = "";
    _pairSecret.clear();
    _pairFingerprint = "";
    logf("pair cleared (%s)", why);
}

bool DeviceConnect::forgetPair() {
    Lock lk(*this);
    clearPair("user request");
    if (_transport) endSession("pair forgotten");
    return true;
}

void DeviceConnect::loop() {
    tick();
    if (_serverWs) _serverWs->cleanupClients();
}

void DeviceConnect::tick() {
    Lock lk(*this);
    if (!_transport) return;
    const uint32_t now = millis();
    // While a new pairing waits for the user to approve the SAS, the app sends
    // nothing for a long time; don't kill the session in that window.
    const uint32_t idleLimit = (!_paired && !_sas.isEmpty()) ? 120000 : HEARTBEAT_IDLE_MS;
    if (now - _lastInboundMs > idleLimit) {
        logf("heartbeat timeout");
        endSession("heartbeat timeout");
        return;
    }
    if (_paired && _deviceInfoSent && _sessionId.isEmpty() && _attachAtMs != 0 &&
        (int32_t)(now - _attachAtMs) >= 0) {
        logf("sending ATTACH");
        sendSync("{\"type\":\"ATTACH\"}");
        _attachCount++;
        _attachAtMs = now + _attachInterval;
        if (_attachInterval < 15000) _attachInterval += 2000;
    }
    // The app treats any non-pairing message before CONNECTED as a protocol
    // violation ("ping before pairing completed"), so ping only once paired.
    if (_paired && now - _lastPingMs >= 5000) {
        _lastPingMs = now;
        sendEncrypted("ping", "{\"t\":" + String(now) + "}");
    }
}

void DeviceConnect::onWsEvent(AsyncWebSocket* server, AsyncWebSocketClient* client, AwsEventType type, void* arg, uint8_t* data, size_t len) {
    switch (type) {
        case WS_EVT_CONNECT:
            logf("app connected #%u", client->id());
            {
                Lock lk(*this);
                if (_transport) {
                    // A session is already live (we dialed the app, or the app
                    // already has one open): keep it and drop this duplicate.
                    logf("rejecting incoming session #%u (session live)", client->id());
                    client->close();
                    return;
                }
                // No live session: accept the app's connection even when paired.
                // This phone prefers sessions it dials itself (phoneId sorts
                // before displayId), so rejecting app-dialed sessions while
                // paired would leave no way to reconnect.
                auto* t = new ServerTransport(this, client);
                startSession(t, false);
                _serverClientId = client->id();
            }
            break;
        case WS_EVT_DISCONNECT:
            logf("app disconnected #%u", client->id());
            {
                Lock lk(*this);
                if (client->id() == _serverClientId) endSession("app disconnected");
            }
            break;
        case WS_EVT_DATA: {
            AwsFrameInfo* info = (AwsFrameInfo*)arg;
            onServerFrame(client, info, data, len);
            break;
        }
        default:
            break;
    }
}

void DeviceConnect::onServerFrame(AsyncWebSocketClient* client, AwsFrameInfo* info, const uint8_t* data, size_t len) {
    if (!info || info->message_opcode != WS_TEXT) return;
    if (client->id() != _serverClientId) return;  // stale client
    if (_rx.size() + len > MAX_FRAME_BYTES) {
        Lock lk(*this);
        logf("inbound frame too large, dropping");
        client->close();
        return;
    }
    _rx.insert(_rx.end(), data, data + len);
    if (!info->final) return;
    // complete frame
    std::vector<uint8_t> frame;
    frame.swap(_rx);
    _rx.clear();
    Lock lk(*this);
    if (client->id() != _serverClientId || !_transport) return;
    handleMessage(frame.data(), frame.size());
}

void DeviceConnect::startSession(Transport* transport, bool initiator) {
    // caller holds lock
    if (_transport) {
        _transport->close();
        _transport.reset();
        _serverClientId = 0;
        _clientCloseRequested = false;
        // reset session state
        _helloCommitSent = _helloSent = _identitySent = _proofSent = false;
        _ourIdentityHasPair = false;
        _peerProofOk = _ourPairApproved = _peerPairApproved = _ourCommitSent = _peerPairCommitted = false;
        _reconnectPath = false;
        _paired = false;
        _deviceInfoSent = false;
        _seqOut = 0;
        _lastInSeq = -1;
        _lastInboundMs = _lastPingMs = millis();
        _outKey.clear(); _inKey.clear(); _transcript.clear(); _sessionPairSecret.clear();
        _privKey = 0; _pubDer.clear(); _nonce.clear(); _peerNonce.clear(); _peerPubDer.clear();
        _peerId = ""; _peerName = ""; _peerFingerprint = "";
        _sas = "";
        _sessionId.clear(); _queueRevision = 0; _trackRevision = 0; _index = -1; _queue.clear();
        _title = ""; _artist = ""; _album = ""; _queueTitle = ""; _syncError = "";
        _playing = false; _hasTrack = false; _volume = 1.0f; _repeatMode = 0; _positionMs = 0; _durationMs = 0; _positionAtMs = 0;
        _attachAtMs = 0; _attachInterval = 3000;
        _syncMessageId = ""; _syncTotal = 0;
        if (_scanner.error()) { /* reset is automatic on next begin() */ }
    }
    _transport.reset(transport);
    _isInitiator = initiator;
    if (!initiator) _lastServerSessionMs = millis();
    _roleLocal = initiator ? "initiator" : "responder";
    _rolePeer = initiator ? "responder" : "initiator";
    _clientCloseRequested = false;
    if (_transport) {
        logf("session started (%s)", initiator ? "initiator" : "responder");
        if (!initiator) _serverSessions++;
    }
    if (!generateKey(_privKey, _pubDer)) {
        logf("key generation failed");
        return;
    }
    _nonce.resize(16);
    esp_fill_random(_nonce.data(), _nonce.size());
    _commitment = helloCommitment(_roleLocal, _deviceId, _nonce, _pubDer);  // placeholder; role recomputed at send
    _transcript = sha256(std::vector<uint8_t>());  // placeholder
    if (initiator) {
        sendHelloCommit();
    }
}

void DeviceConnect::endSession(const char* why) {
    // caller holds lock
    _lastEvent = why ? why : "";
    logf("session end: %s", why ? why : "(none)");
    if (_transport) {
        _transport->close();
        _transport.reset();
    }
    _serverClientId = 0;
    _clientCloseRequested = false;
    _helloCommitSent = _helloSent = _identitySent = _proofSent = false;
    _ourIdentityHasPair = false;
    _peerProofOk = _ourPairApproved = _peerPairApproved = _ourCommitSent = _peerPairCommitted = false;
    _reconnectPath = false;
    _paired = false;
    _deviceInfoSent = false;
    _seqOut = 0;
    _lastInSeq = -1;
    _sessionId.clear();
    _hasTrack = false;
    _queueRevision = 0;
    _trackRevision = 0;
    _index = -1;
    _queue.clear();
    _syncMessageId = "";
    _syncTotal = 0;
    _attachAtMs = 0;
    _attachInterval = 3000;
    _lastInboundMs = 0;
    _title = ""; _artist = ""; _album = ""; _queueTitle = ""; _syncError = "";
    _playing = false; _volume = 1.0f; _repeatMode = 0; _positionMs = 0; _durationMs = 0; _positionAtMs = 0;
    _outKey.clear(); _inKey.clear(); _transcript.clear(); _sessionPairSecret.clear();
    if (_privKey) { psa_destroy_key(_privKey); _privKey = 0; }
    _pubDer.clear(); _nonce.clear(); _peerNonce.clear(); _peerPubDer.clear();
    _peerId = ""; _peerName = ""; _peerFingerprint = "";
    _sas = "";
    _lastSessionEndMs = millis();
    _nextInitiatorAt = millis() + 1500;
}

void DeviceConnect::initiatorTaskThunk(void* self) {
    static_cast<DeviceConnect*>(self)->initiatorMain();
}

void DeviceConnect::initiatorMain() {
    logf("initiator task started");
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(250));
        bool due = false;
        String pairPeer;
        String ownId;
        uint32_t lastSessionEnd = 0;
        {
            Lock lk(*this);
            const uint32_t now = millis();
            due = _hasPair && !_transport && now > 15000 &&
                  (int32_t)(now - _nextInitiatorAt) >= 0;
            if (due) {
                pairPeer = _pairPeerId;
                ownId = _deviceId;
                lastSessionEnd = _lastSessionEndMs;
            }
        }
        if (!due) continue;

        // The app keeps only one session per peer: if the phone's deviceId sorts
        // after ours it keeps the incoming (display-dialed) session, otherwise it
        // keeps the session it dialed itself and tears ours down. Dialing first
        // against that preference only creates duplicate handshakes. So dial now
        // only when the app would keep our session, or when no app connection has
        // arrived for a grace period (the app's mDNS discovery can be unreliable).
        String phoneId;
        const bool phoneKnown = peerDeviceIdFromMdns(pairPeer, phoneId);
        const uint32_t now = millis();
        const bool graceElapsed = now > 45000 && (now - lastSessionEnd) > 45000;
        const bool appPrefersOurs = phoneKnown && byteCompare(phoneId, ownId) > 0;
        if (!appPrefersOurs && !graceElapsed) {
            Lock lk(*this);
            _lastResolve = phoneKnown ? (phoneId + " < " + ownId + " (waiting for app)")
                                      : String("phone not in mDNS (waiting for app)");
            _nextInitiatorAt = millis() + 5000;
            continue;
        }
        {
            Lock lk(*this);
            logf("dial allowed: phoneId=%s ownId=%s grace=%d",
                 phoneKnown ? phoneId.c_str() : "?", ownId.c_str(), graceElapsed ? 1 : 0);
        }
        IPAddress host; uint16_t port;
        if (!resolvePeer(host, port)) {
            Lock lk(*this);
            _nextInitiatorAt = millis() + 5000;
            _dialAttempts++;
            continue;
        }
        {
            Lock lk(*this);
            _lastResolve = host.toString() + ":" + String(port);
            _dialAttempts++;
        }
        if (!_ws.open(host, port, "/connect", 4000)) {
            Lock lk(*this);
            logf("dial: connect failed (%s)", _ws.lastError().c_str());
            _nextInitiatorAt = millis() + 5000;
            continue;
        }
        auto* t = new ClientTransport(this);
        bool adopted = false;
        {
            Lock lk(*this);
            if (!_transport) {
                startSession(t, true);
                adopted = true;
            }
        }
        if (!adopted) {
            delete t;
            _ws.close();
            Lock lk(*this);
            _nextInitiatorAt = millis() + 3000;
            continue;
        }
        _dialSuccess++;
        // service loop
        String msg;
        for (;;) {
            // Drain anything the protocol asked us to send since the last poll.
            std::vector<uint8_t> outbox;
            {
                Lock lk(*this);
                outbox.swap(_clientOutbox);
            }
            if (!outbox.empty()) _ws.sendText(reinterpret_cast<const char*>(outbox.data()), outbox.size());
            DcWsClient::Poll r = _ws.poll(msg, 200);
            bool alive = false;
            {
                Lock lk(*this);
                if (_transport.get() == t) {
                    if (r == DcWsClient::Poll::Closed) {
                        endSession("dial link closed");
                    } else {
                        alive = true;
                        if (r == DcWsClient::Poll::Message && msg.length() > 0) {
                            handleMessage(reinterpret_cast<const uint8_t*>(msg.c_str()), msg.length());
                        }
                        if (_transport.get() == t) tick();
                    }
                }
                if (_clientCloseRequested) {
                    _clientCloseRequested = false;
                    alive = false;
                }
            }
            if (!alive) break;
        }
        _ws.close();
        {
            Lock lk(*this);
            if (_transport.get() == t) endSession("dial link ended");
            _nextInitiatorAt = millis() + 3000;
        }
    }
}

bool DeviceConnect::peerDeviceIdFromMdns(const String& target, String& id) {
    const int n = MDNS.queryService("metrolist-connect", "tcp");
    for (int i = 0; i < n; i++) {
        String dev = MDNS.txt(i, "deviceId");
        if (dev == target) { id = dev; return true; }
    }
    return false;
}

bool DeviceConnect::resolvePeer(IPAddress& host, uint16_t& port) {
    String target;
    {
        Lock lk(*this);
        target = _pairPeerId;
    }
    const int n = MDNS.queryService("metrolist-connect", "tcp");
    for (int i = 0; i < n; i++) {
        String id = MDNS.txt(i, "deviceId");
        if (id == target) {
            IPAddress ip = MDNS.address(i);
            uint16_t p = MDNS.port(i);
            if (ip && p > 0) { host = ip; port = p; return true; }
        }
    }
    return false;
}

// ---- protocol handlers ----

void DeviceConnect::handleMessage(const uint8_t* data, size_t len) {
    _lastInboundMs = millis();
    // peek type for the log
    const char* tp = nullptr; size_t tl = 0;
    if (flatValue((const char*)data, len, "type", tp, tl)) {
        String t(tp, tl);
        if (t.length() >= 2 && t.charAt(0) == '"') t = t.substring(1, t.length() - 1);
        logf("rx: %s (%d bytes)", t.c_str(), (int)len);
    }
    // envelope
    const char* typePtr = nullptr; size_t typeLen = 0;
    if (!flatValue((const char*)data, len, "type", typePtr, typeLen)) return;
    String type(typePtr, typeLen);
    // strip quotes if the value was a string
        if (type.length() >= 2 && type.charAt(0) == '"') type = type.substring(1, type.length() - 1);

    bool encrypted = false;
    const char* encPtr = nullptr; size_t encLen = 0;
    if (flatValue((const char*)data, len, "encrypted", encPtr, encLen)) {
        String e(encPtr, encLen);
        encrypted = (e == "true");
    }
    long seq = 0;
    const char* seqPtr = nullptr; size_t seqLen = 0;
    if (flatValue((const char*)data, len, "seq", seqPtr, seqLen)) {
        String s(seqPtr, seqLen);
        seq = s.toInt();
    }

    if (!encrypted) {
        JsonDocument env;
        if (deserializeJson(env, (const char*)data, len)) return;
        String payload = env["payload"].as<String>();
        JsonDocument doc;
        if (deserializeJson(doc, payload)) { logf("bad cleartext payload"); return; }
        if (type == "hello_commit") onHelloCommit(doc);
        else if (type == "hello") onHello(doc);
        return;
    }

    if (seq <= _lastInSeq || _inKey.empty()) {
        if (_inKey.empty()) logf("encrypted %s before HELLO", type.c_str());
        return;
    }
    const char* pl = nullptr; size_t plLen = 0;
    if (!flatValue((const char*)data, len, "payload", pl, plLen)) return;
    // pl is a quoted base64 string
    String b64str(pl, plLen);
        if (b64str.length() >= 2 && b64str.charAt(0) == '"') b64str = b64str.substring(1, b64str.length() - 1);
    std::vector<uint8_t> ct;
    if (!unb64Span(b64str.c_str(), b64str.length(), ct)) {
        if (!unb64Lenient(b64str.c_str(), b64str.length(), ct)) { logf("bad b64 for %s", type.c_str()); return; }
    }
    String aad = String(V2) + ":" + type + ":" + String(seq);
    std::vector<uint8_t> plain;
    if (!aesGcmDecrypt(_inKey, ct, aad, plain)) { logf("decrypt failed for %s", type.c_str()); return; }
    _lastInSeq = seq;
    String json((const char*)plain.data(), plain.size());

    if (type == "identity") {
        JsonDocument doc; deserializeJson(doc, json); onIdentity(doc);
    } else if (type == "pair_proof") {
        JsonDocument doc; deserializeJson(doc, json); onPairProof(doc);
    } else if (type == "pair_request") {
        JsonDocument doc; deserializeJson(doc, json); onPairRequest(doc);
    } else if (type == "pair_approve") {
        JsonDocument doc; deserializeJson(doc, json); onPairApprove(doc);
    } else if (type == "pair_commit") {
        JsonDocument doc; deserializeJson(doc, json); onPairCommit(doc);
    } else if (type == "device_info") {
        JsonDocument doc; deserializeJson(doc, json); onDeviceInfo(doc);
    } else if (type == "auth_result") {
        JsonDocument doc; deserializeJson(doc, json); onAuthResult(doc);
    } else if (type == "ping") {
        JsonDocument doc; deserializeJson(doc, json); onPing(doc);
    } else if (type == "pong") {
        // nothing
    } else if (type == "bye") {
        onBye();
    } else if (type == "playback") {
        onPlaybackChunk(json.c_str(), json.length());
    } else if (type == "file") {
        logf("file message received (not supported on the display)");
    } else {
        logf("unhandled: %s", type.c_str());
    }
}

void DeviceConnect::onHelloCommit(JsonDocument& doc) {
    logf("onHelloCommit: version=%d role=%s deviceId=%s", (int)(doc["version"] | 0), doc["role"].as<String>().c_str(), doc["deviceId"].as<String>().c_str());
    String commitment = doc["commitment"].as<String>();
    logf("  commitment len=%d", (int)commitment.length());
    std::vector<uint8_t> pc;
    bool ok = unb64Span(commitment.c_str(), commitment.length(), pc);
    std::vector<uint8_t> pc2;
    bool ok2 = unb64Lenient(commitment.c_str(), commitment.length(), pc2);
    logf("  unb64Span ok=%d decoded=%d  lenient ok=%d decoded=%d", ok, (int)pc.size(), ok2, (int)pc2.size());
    _peerCommitment = ok ? pc : (ok2 ? pc2 : pc);
    if (_peerCommitment.size() != 32) {
        // try lenient result anyway
        if (pc2.size() == 32) _peerCommitment = pc2;
    }
    int version = doc["version"] | 0;
    String role = doc["role"].as<String>();
    String deviceId = doc["deviceId"].as<String>();
    if (version != 2 || role != _rolePeer || deviceId.isEmpty() || deviceId == _deviceId) return;
    if (!_expectedPeerId.isEmpty() && deviceId != _expectedPeerId) {
        logf("unexpected peer id %s (expected %s)", deviceId.c_str(), _expectedPeerId.c_str());
        return;
    }
    _peerId = deviceId;
    if (_peerCommitment.size() != 32 && pc2.size() == 32) _peerCommitment = pc2;
    // verify hello commitment against the hello material we will receive later
    if (_peerCommitment.size() != 32) { logf("  commitment size %d, aborting", (int)_peerCommitment.size()); return; }
    if (!_helloCommitSent) sendHelloCommit();
    if (_isInitiator && !_helloSent) sendHello();
}

void DeviceConnect::onHello(JsonDocument& doc) {
    logf("onHello: isInitiator=%d role=%s deviceId=%s", _isInitiator, doc["role"].as<String>().c_str(), doc["deviceId"].as<String>().c_str());
    if ((doc["version"] | 0) != 2) return;
    String role = doc["role"].as<String>();
    if (role != _rolePeer) return;
    String peerId = doc["deviceId"].as<String>();
    if (peerId.isEmpty() || peerId != _peerId) return;
    String nonceB64 = doc["nonce"].as<String>();
    String pubB64 = doc["publicKey"].as<String>();
    std::vector<uint8_t> peerNonce, peerPub;
    bool nok = unb64Span(nonceB64.c_str(), nonceB64.length(), peerNonce);
    if (!nok) { unb64Lenient(nonceB64.c_str(), nonceB64.length(), peerNonce); nok = (peerNonce.size() == 16); }
    logf("  nonce: span=%d decoded=%d", nok, (int)peerNonce.size());
    bool pok = unb64Span(pubB64.c_str(), pubB64.length(), peerPub);
    if (!pok) { unb64Lenient(pubB64.c_str(), pubB64.length(), peerPub); pok = (peerPub.size() == 91); }
    logf("  pub: span=%d decoded=%d", pok, (int)peerPub.size());
    if (peerNonce.size() != 16) return;
    if (peerPub.size() != sizeof(SPKI_P256_PREFIX) + 65) return;
    _peerNonce = peerNonce;
    _peerPubDer = peerPub;

    // verify the peer's hello commitment
    std::vector<uint8_t> peerCommit = helloCommitment(_rolePeer, peerId, _peerNonce, _peerPubDer);
    logf("  commit match: %s (computed %d, stored %d)", (peerCommit == _peerCommitment) ? "YES" : "NO", (int)peerCommit.size(), (int)_peerCommitment.size());
    if (peerCommit != _peerCommitment) {
        logf("HELLO commitment mismatch");
        endSession("hello commitment mismatch");
        return;
    }

    if (!_helloSent) sendHello();

    // transcript: initiator = whoever dialed; responder = the other side.
    std::vector<uint8_t> initiatorCommit, responderCommit;
    std::string initiatorRole, responderRole;
    std::string initiatorId, responderId;
    std::vector<uint8_t> initiatorNonce, responderNonce;
    std::vector<uint8_t> initiatorPub, responderPub;
    if (_isInitiator) {
        initiatorRole = "initiator"; responderRole = "responder";
        initiatorId = _deviceId.c_str(); responderId = peerId.c_str();
        initiatorNonce = _nonce; responderNonce = _peerNonce;
        initiatorPub = _pubDer; responderPub = _peerPubDer;
        initiatorCommit = helloCommitment(_roleLocal, _deviceId, _nonce, _pubDer);
        responderCommit = helloCommitment(_rolePeer, peerId, _peerNonce, _peerPubDer);
    } else {
        initiatorRole = "initiator"; responderRole = "responder";
        initiatorId = peerId.c_str(); responderId = _deviceId.c_str();
        initiatorNonce = _peerNonce; responderNonce = _nonce;
        initiatorPub = _peerPubDer; responderPub = _pubDer;
        initiatorCommit = helloCommitment(_rolePeer, peerId, _peerNonce, _peerPubDer);
        responderCommit = helloCommitment(_roleLocal, _deviceId, _nonce, _pubDer);
    }
    std::vector<uint8_t> t;
    appendLP(t, String(V2));
    appendVersion(t);
    appendLP(t, initiatorCommit);
    appendLP(t, responderCommit);
    appendLP(t, initiatorRole.c_str());
    appendLP(t, initiatorId.c_str());
    appendLP(t, initiatorNonce);
    appendLP(t, initiatorPub);
    appendLP(t, responderRole.c_str());
    appendLP(t, responderId.c_str());
    appendLP(t, responderNonce);
    appendLP(t, responderPub);
    _transcript = sha256(t);

    std::vector<uint8_t> shared;
    if (!deriveShared(_privKey, _peerPubDer, shared)) { logf("ECDH failed"); endSession("ecdh failed"); return; }
    if (_isInitiator) {
        _outKey = hkdf(shared, _transcript, String(V2) + "/" + ROLE_INITIATOR);
        _inKey = hkdf(shared, _transcript, String(V2) + "/" + ROLE_RESPONDER);
    } else {
        _outKey = hkdf(shared, _transcript, String(V2) + "/" + ROLE_RESPONDER);
        _inKey = hkdf(shared, _transcript, String(V2) + "/" + ROLE_INITIATOR);
    }
    _sessionPairSecret = hkdf(shared, _transcript, String(V2) + "/pair-secret");
    logf("keys derived, transcript=%s", transcriptHex().c_str());

    if (_isInitiator && !_identitySent) sendIdentity();
}

String DeviceConnect::transcriptHex() const {
    String out;
    for (uint8_t b : _transcript) { char buf[3]; snprintf(buf, sizeof(buf), "%02x", b); out += buf; }
    return out;
}

void DeviceConnect::onIdentity(JsonDocument& doc) {
    String fingerprint = doc["fingerprint"].as<String>();
    bool anonymous = doc["anonymous"] | false;
    bool resolved = doc["resolved"] | false;
    bool hasPair = doc["hasPair"] | false;
    bool supportsCodePairing = doc["supportsCodePairing"] | false;
    if (!resolved) { logf("peer identity unresolved"); return; }
    _peerFingerprint = fingerprint;
    _peerAnonymous = anonymous;
    logf("onIdentity: peer fp=%s anon=%d hasPair=%d resolved=%d", fingerprint.c_str(), anonymous, hasPair, resolved);

    // send our identity if not already (responder echo path)
    if (!_identitySent) {
        JsonDocument out;
        out["fingerprint"] = _isInitiator ? _pairFingerprint : fingerprint;
        out["accountProof"] = "";
        out["anonymous"] = _isInitiator ? _pairAnonymous : anonymous;
        out["resolved"] = true;
        out["hasPair"] = _hasPair;
        out["supportsCodePairing"] = true;
        String payload;
        serializeJson(out, payload);
        sendEncrypted("identity", payload);
        _identitySent = true;
        _ourIdentityHasPair = _hasPair;
        if (_isInitiator) {
            _pairFingerprint = fingerprint;
            _pairAnonymous = anonymous;
        }
    }

    // code pairing transcript
    if (supportsCodePairing) {
        // initiator = app, responder = us
        const char* initRole = _rolePeer.c_str();
        const char* respRole = _roleLocal.c_str();
        // metadata for initiator (peer) and responder (us)
        auto meta = [](const String& fp, bool anon, bool res, bool hp, bool scp) {
            std::vector<uint8_t> m;
            appendLP(m, fp);
            appendU32(m, 4);
            m.push_back(anon ? 1 : 0);
            m.push_back(res ? 1 : 0);
            m.push_back(hp ? 1 : 0);
            m.push_back(scp ? 1 : 0);
            return m;
        };
        std::vector<uint8_t> metaInit = meta(fingerprint, anonymous, true, hasPair, supportsCodePairing);
        std::vector<uint8_t> metaResp = meta(_isInitiator ? _pairFingerprint : fingerprint, _isInitiator ? _pairAnonymous : anonymous, true, _hasPair, true);

        std::vector<uint8_t> t;
        appendLP(t, String(V2) + "/mutual-code-pairing");
        appendLP(t, _transcript);
        appendLP(t, metaInit);
        appendLP(t, metaResp);
        _transcript = sha256(t);
        _sessionPairSecret = hkdf(_sessionPairSecret, _transcript, String(V2) + "/pair-secret");
        updateSas();
    }

    _peerSupportsCodePairing = supportsCodePairing;
    _reconnectPath = (hasPair && _hasPair);

    if (_reconnectPath) {
        std::vector<uint8_t> proof = computeProof(_pairSecret, "reconnect", _roleLocal.c_str(), _deviceId, _peerId, _transcript);
        JsonDocument p;
        p["deviceId"] = _deviceId;
        p["proof"] = b64(proof.data(), proof.size());
        String pp;
        serializeJson(p, pp);
        sendEncrypted("pair_proof", pp);
        _proofSent = true;
        logf("reconnect proof sent");
    } else if (_isInitiator) {
        // new pairing: initiator sends pair_request
        std::vector<uint8_t> proof = computeProof(_sessionPairSecret, "pair-request", "initiator", _deviceId, _peerId, _transcript);
        JsonDocument p;
        p["deviceId"] = _deviceId;
        p["proof"] = b64(proof.data(), proof.size());
        String pp;
        serializeJson(p, pp);
        sendEncrypted("pair_request", pp);
        _pairRequestSent = true;
        logf("pair_request sent");
    } else {
        logf("waiting for peer's pair_request (new pairing)");
    }
}

void DeviceConnect::onPairRequest(JsonDocument& doc) {
    logf("onPairRequest: from %s", doc["deviceId"].as<String>().c_str());
    String deviceId = doc["deviceId"].as<String>();
    String proofStr = doc["proof"].as<String>();
    if (deviceId != _peerId) return;
    std::vector<uint8_t> proof;
    if (!unb64Span(proofStr.c_str(), proofStr.length(), proof)) {
        // The app's base64 does not always re-encode canonically; decode leniently.
        if (!unb64Lenient(proofStr.c_str(), proofStr.length(), proof)) { logf("  bad b64"); return; }
    }
    std::vector<uint8_t> expected = computeProof(_sessionPairSecret, "pair-request", _rolePeer.c_str(), _peerId, _deviceId, _transcript);
    if (proof != expected) { logf("invalid pair_request proof"); return; }
    // auto-approve
    std::vector<uint8_t> ourProof = computeProof(_sessionPairSecret, "pair-approve", _roleLocal.c_str(), _deviceId, _peerId, _transcript);
    JsonDocument p;
    p["deviceId"] = _deviceId;
    p["proof"] = b64(ourProof.data(), ourProof.size());
    String pp;
    serializeJson(p, pp);
    sendEncrypted("pair_approve", pp);
    _ourPairApproved = true;
    logf("pair_request received; auto-approved");
}

void DeviceConnect::onPairApprove(JsonDocument& doc) {
    logf("onPairApprove: from %s", doc["deviceId"].as<String>().c_str());
    String deviceId = doc["deviceId"].as<String>();
    String proofStr = doc["proof"].as<String>();
    if (deviceId != _peerId) { logf("  deviceId mismatch"); return; }
    std::vector<uint8_t> proof;
    if (!unb64Span(proofStr.c_str(), proofStr.length(), proof)) {
        if (!unb64Lenient(proofStr.c_str(), proofStr.length(), proof)) { logf("  bad b64"); return; }
    }
    logf("  proof len=%d", (int)proof.size());
    std::vector<uint8_t> expected = computeProof(_sessionPairSecret, "pair-approve", _rolePeer.c_str(), _peerId, _deviceId, _transcript);
    if (proof != expected) { logf("invalid pair_approve proof"); return; }
    _peerPairApproved = true;
    logf("  peer approved; ourPairApproved=%d ourCommitSent=%d", _ourPairApproved, _ourCommitSent);
    // save pair on first approval we receive
    if (!_ourPairApproved && !_pairRequestSent) {
        // we never sent pair_request (responder path): we already approved at pair_request time
    }
    if (!_ourPairApproved) {
        std::vector<uint8_t> ourProof = computeProof(_sessionPairSecret, "pair-approve", _roleLocal.c_str(), _deviceId, _peerId, _transcript);
        JsonDocument p;
        p["deviceId"] = _deviceId;
        p["proof"] = b64(ourProof.data(), ourProof.size());
        String pp;
        serializeJson(p, pp);
        sendEncrypted("pair_approve", pp);
        _ourPairApproved = true;
    }
    // commit
    if (!_ourCommitSent) {
        logf("  committing pair...");
        savePair();
        std::vector<uint8_t> ourProof = computeProof(_sessionPairSecret, "pair-commit", _roleLocal.c_str(), _deviceId, _peerId, _transcript);
        JsonDocument p;
        p["deviceId"] = _deviceId;
        p["proof"] = b64(ourProof.data(), ourProof.size());
        String pp;
        serializeJson(p, pp);
        sendEncrypted("pair_commit", pp);
        _ourCommitSent = true;
        logf("pair committed (our side)");
    }
    maybeConnected();
}

void DeviceConnect::onPairCommit(JsonDocument& doc) {
    logf("onPairCommit: from %s", doc["deviceId"].as<String>().c_str());
    String deviceId = doc["deviceId"].as<String>();
    String proofStr = doc["proof"].as<String>();
    if (deviceId != _peerId) return;
    std::vector<uint8_t> proof;
    if (!unb64Span(proofStr.c_str(), proofStr.length(), proof)) {
        if (!unb64Lenient(proofStr.c_str(), proofStr.length(), proof)) { logf("  bad b64"); return; }
    }
    std::vector<uint8_t> expected = computeProof(_sessionPairSecret, "pair-commit", _rolePeer.c_str(), _peerId, _deviceId, _transcript);
    if (proof != expected) { logf("invalid pair_commit proof"); return; }
    _peerPairCommitted = true;
    logf("pair_commit received");
    maybeConnected();
}

void DeviceConnect::onPairProof(JsonDocument& doc) {
    String deviceId = doc["deviceId"].as<String>();
    String proofStr = doc["proof"].as<String>();
    if (deviceId != _peerId || !_hasPair) return;
    std::vector<uint8_t> proof;
    if (!unb64Span(proofStr.c_str(), proofStr.length(), proof)) {
        if (!unb64Lenient(proofStr.c_str(), proofStr.length(), proof)) { logf("  bad b64"); return; }
    }
    std::vector<uint8_t> expected = computeProof(_pairSecret, "reconnect", _rolePeer.c_str(), _peerId, _deviceId, _transcript);
    if (proof != expected) {
        logf("invalid reconnect proof (secret mismatch?)");
        clearPair("reconnect proof mismatch");
        endSession("reconnect proof mismatch");
        return;
    }
    _peerProofOk = true;
    if (!_proofSent) {
        std::vector<uint8_t> ourProof = computeProof(_pairSecret, "reconnect", _roleLocal.c_str(), _deviceId, _peerId, _transcript);
        JsonDocument p;
        p["deviceId"] = _deviceId;
        p["proof"] = b64(ourProof.data(), ourProof.size());
        String pp;
        serializeJson(p, pp);
        sendEncrypted("pair_proof", pp);
        _proofSent = true;
    }
    logf("reconnect accepted");
    maybeConnected();
}

void DeviceConnect::maybeConnected() {
    bool ok = false;
    if (_reconnectPath) ok = _peerProofOk && _proofSent;
    else ok = _ourCommitSent && _peerPairCommitted;
    if (!ok || _paired) return;
    _paired = true;
    _sas = "";
    _pairFingerprint = _peerFingerprint.isEmpty() ? _pairFingerprint : _peerFingerprint;
    _pairAnonymous = _pairAnonymous;  // keep what the peer presented
    peerConnected();
}

void DeviceConnect::peerConnected() {
    logf("CONNECTED to %s", _peerName.c_str());
    _deviceInfoSent = false;
    sendDeviceInfo();
    _attachAtMs = millis() + 600;
    _attachInterval = 3000;
}

void DeviceConnect::onDeviceInfo(JsonDocument& doc) {
    _peerName = doc["deviceName"].as<String>();
    _peerPlaybackVersion = doc["playbackVersion"] | 0;
    _paired = true;
    if (_peerFingerprint.isEmpty()) _peerFingerprint = doc["deviceId"].as<String>(); // fallback
    _pairPeerName = _peerName;
    logf("device_info from %s (playback v%d)", _peerName.c_str(), _peerPlaybackVersion);
    if (!_deviceInfoSent) sendDeviceInfo();
    _attachAtMs = millis() + 600;
    _attachInterval = 3000;
}

void DeviceConnect::onAuthResult(JsonDocument& doc) {
    String raw;
    serializeJson(doc, raw);
    logf("auth_result raw: %s", raw.c_str());
    bool accepted = doc["accepted"] | false;
    String reason = doc["error"].as<String>();
    if (reason.isEmpty()) reason = doc["reason"].as<String>();
    if (accepted) return;
    logf("auth rejected: %s", reason.c_str());
    if (reason == "account-mismatch" || reason == "account-unresolved" || reason == "not-paired") {
        clearPair(reason.c_str());
    }
    endSession("auth rejected");
}

void DeviceConnect::onBye() {
    logf("peer said bye");
    endSession("peer said bye");
}

void DeviceConnect::onPing(JsonDocument& doc) {
    long t = doc["t"] | 0;
    sendEncrypted("pong", "{\"t\":" + String(t) + "}");
}

void DeviceConnect::sendCleartext(const char* type, const String& payloadJson) {
    if (!_transport) return;
    JsonDocument doc;
    doc["type"] = type;
    doc["payload"] = payloadJson;
    doc["version"] = 2;
    String out;
    serializeJson(doc, out);
    bool ok = _transport->send(out.c_str(), out.length());
    if (!ok) logf("sendCleartext(%s) FAILED", type);
}

void DeviceConnect::sendEncrypted(const char* type, const String& payloadJson) {
    if (!_transport || _outKey.empty()) return;
    _seqOut++;
    String aad = String(V2) + ":" + type + ":" + String(_seqOut);
    std::vector<uint8_t> plain(payloadJson.begin(), payloadJson.end());
    std::vector<uint8_t> ct;
    if (!aesGcmEncrypt(_outKey, plain, aad, ct)) return;
    JsonDocument doc;
    doc["type"] = type;
    doc["payload"] = b64(ct.data(), ct.size());
    doc["version"] = 2;
    doc["encrypted"] = true;
    doc["seq"] = _seqOut;
    String out;
    serializeJson(doc, out);
    bool ok = _transport->send(out.c_str(), out.length());
    if (!ok) logf("sendEncrypted(%s) FAILED", type);
}

bool DeviceConnect::sendHelloCommit() {
    _commitment = helloCommitment(_roleLocal, _deviceId, _nonce, _pubDer);
    JsonDocument doc;
    doc["version"] = 2;
    doc["role"] = _roleLocal;
    doc["deviceId"] = _deviceId;
    doc["commitment"] = b64(_commitment.data(), _commitment.size());
    String payload;
    serializeJson(doc, payload);
    sendCleartext("hello_commit", payload);
    _helloCommitSent = true;
    logf("-> hello_commit");
    return true;
}

bool DeviceConnect::sendHello() {
    JsonDocument doc;
    doc["version"] = 2;
    doc["role"] = _roleLocal;
    doc["deviceId"] = _deviceId;
    doc["nonce"] = b64(_nonce.data(), _nonce.size());
    doc["publicKey"] = b64(_pubDer.data(), _pubDer.size());
    String payload;
    serializeJson(doc, payload);
    sendCleartext("hello", payload);
    _helloSent = true;
    logf("-> hello");
    return true;
}

bool DeviceConnect::sendIdentity() {
    JsonDocument out;
    out["fingerprint"] = _isInitiator ? _pairFingerprint : "";  // responder echoes later; peer's fingerprint arrives in onIdentity first
    // responder must echo peer's fingerprint; but onIdentity runs first and sets _peerFingerprint AFTER. Handle: sendIdentity called from onHello (initiator) or onIdentity (responder).
    out["accountProof"] = "";
    out["anonymous"] = _isInitiator ? _pairAnonymous : _peerAnonymous;
    out["resolved"] = true;
    out["hasPair"] = _hasPair;
    out["supportsCodePairing"] = true;
    String payload;
    serializeJson(out, payload);
    logf("sendIdentity: %s", payload.c_str());
    sendEncrypted("identity", payload);
    _identitySent = true;
    _ourIdentityHasPair = _hasPair;
    logf("-> identity (hasPair=%d)", _hasPair);
    return true;
}

bool DeviceConnect::sendPairProof() {
    if (!_hasPair) return false;
    std::vector<uint8_t> proof = computeProof(_pairSecret, "reconnect", _roleLocal.c_str(), _deviceId, _peerId, _transcript);
    JsonDocument p;
    p["deviceId"] = _deviceId;
    p["proof"] = b64(proof.data(), proof.size());
    String pp;
    serializeJson(p, pp);
    sendEncrypted("pair_proof", pp);
    _proofSent = true;
    return true;
}

bool DeviceConnect::sendPairApproval() {
    std::vector<uint8_t> ourProof = computeProof(_sessionPairSecret, "pair-approve", _roleLocal.c_str(), _deviceId, _peerId, _transcript);
    JsonDocument p;
    p["deviceId"] = _deviceId;
    p["proof"] = b64(ourProof.data(), ourProof.size());
    String pp;
    serializeJson(p, pp);
    sendEncrypted("pair_approve", pp);
    _ourPairApproved = true;
    return true;
}

bool DeviceConnect::sendPairCommit() {
    std::vector<uint8_t> ourProof = computeProof(_sessionPairSecret, "pair-commit", _roleLocal.c_str(), _deviceId, _peerId, _transcript);
    JsonDocument p;
    p["deviceId"] = _deviceId;
    p["proof"] = b64(ourProof.data(), ourProof.size());
    String pp;
    serializeJson(p, pp);
    sendEncrypted("pair_commit", pp);
    _ourCommitSent = true;
    return true;
}

bool DeviceConnect::sendDeviceInfo() {
    if (!_transport) return false;
    JsonDocument out;
    out["deviceId"] = _deviceId;
    out["deviceName"] = "Metrolist Mini Display";
    out["model"] = "ESP32-S3 Mini Display";
    out["playbackVersion"] = 5;
    out["supportsPlaybackClock"] = true;
    out["supportsPlaybackPitch"] = false;
    out["deviceType"] = "unknown";
    String payload;
    serializeJson(out, payload);
    sendEncrypted("device_info", payload);
    _deviceInfoSent = true;
    logf("-> device_info");
    return true;
}

void DeviceConnect::updateSas() {
    if (_sessionPairSecret.empty()) return;
    String labelStr = String(V2) + "/sas";
    std::vector<uint8_t> label(labelStr.c_str(), labelStr.c_str() + labelStr.length());
    std::vector<uint8_t> bytes = hmac(_sessionPairSecret, label);
    uint32_t value = ((uint32_t)bytes[0] << 24) | ((uint32_t)bytes[1] << 16) | ((uint32_t)bytes[2] << 8) | bytes[3];
    char buf[8];
    snprintf(buf, sizeof(buf), "%06u", (unsigned)(value % 1000000));
    _sas = buf;
    logf("*** DEVICE CONNECT PAIRING CODE: %s ***", _sas.c_str());
}

void DeviceConnect::sendReplyError(const String& sessionId, const char* error) {
    JsonDocument doc;
    doc["type"] = "ERROR";
    doc["sessionId"] = sessionId;
    doc["error"] = error;
    String out;
    serializeJson(doc, out);
    sendSync(out);
}

bool DeviceConnect::sendSync(const String& json) {
    if (!_transport) return false;
    std::vector<uint8_t> bytes(json.begin(), json.end());
    uint8_t id[16];
    esp_fill_random(id, sizeof(id));
    String messageId = b64(id, sizeof(id));
    int count = (bytes.size() + PLAYBACK_CHUNK_BYTES - 1) / PLAYBACK_CHUNK_BYTES;
    for (int i = 0; i < count; i++) {
        size_t start = (size_t)i * PLAYBACK_CHUNK_BYTES;
        size_t end = start + PLAYBACK_CHUNK_BYTES < bytes.size() ? start + PLAYBACK_CHUNK_BYTES : bytes.size();
        JsonDocument chunk;
        chunk["messageId"] = messageId;
        chunk["index"] = i;
        chunk["count"] = count;
        chunk["totalBytes"] = (int)bytes.size();
        chunk["data"] = b64(bytes.data() + start, end - start);
        String payload;
        serializeJson(chunk, payload);
        sendEncrypted("playback", payload);
    }
    return true;
}

void DeviceConnect::onPlaybackChunk(const char* json, size_t len) {
    logf("onPlaybackChunk: %d bytes", (int)len);
    if (!_paired || !_deviceInfoSent) {
        logf("  playback ignored: paired=%d deviceInfoSent=%d", _paired, _deviceInfoSent);
        return;
    }
    // parse header
    const char* mp = nullptr; size_t mlen = 0;
    if (!flatValue(json, len, "messageId", mp, mlen)) { logf("  playback drop: no messageId"); return; }
    String messageId(mp, mlen);
        if (messageId.length() >= 2 && messageId.charAt(0) == '"') messageId = messageId.substring(1, messageId.length() - 1);
    const char* ip = nullptr; size_t ilen = 0;
    if (!flatValue(json, len, "index", ip, ilen)) { logf("  playback drop: no index"); return; }
    String is(ip, ilen);
    const char* cp = nullptr; size_t clen = 0;
    if (!flatValue(json, len, "count", cp, clen)) { logf("  playback drop: no count"); return; }
    String cs(cp, clen);
    const char* tp = nullptr; size_t tlen = 0;
    if (!flatValue(json, len, "totalBytes", tp, tlen)) { logf("  playback drop: no totalBytes"); return; }
    String ts(tp, tlen);
    const char* dp = nullptr; size_t dlen = 0;
    if (!flatValue(json, len, "data", dp, dlen)) { logf("  playback drop: no data"); return; }
    String dataStr(dp, dlen);
        if (dataStr.length() >= 2 && dataStr.charAt(0) == '"') dataStr = dataStr.substring(1, dataStr.length() - 1);

    int index = is.toInt();
    int count = cs.toInt();
    int totalBytes = ts.toInt();
    if (count <= 0 || index < 0 || index >= count || totalBytes <= 0 || totalBytes > (int)MAX_PLAYBACK_BYTES) {
        logf("  playback drop: bad header msg=%s idx=%d count=%d total=%d",
             messageId.c_str(), index, count, totalBytes);
        return;
    }
    const int expected = std::min((int)PLAYBACK_CHUNK_BYTES, totalBytes - index * (int)PLAYBACK_CHUNK_BYTES);
    if (expected <= 0) {
        logf("  playback drop: bad expected msg=%s idx=%d total=%d expected=%d",
             messageId.c_str(), index, totalBytes, expected);
        return;
    }
    // canonical base64 length check
    if ((int)dataStr.length() != (expected + 2) / 3 * 4) {
        logf("  playback drop: b64 length msg=%s idx=%d/%d total=%d expected=%d dataLen=%d",
             messageId.c_str(), index, count, totalBytes, expected, (int)dataStr.length());
        return;
    }
    if (_chunkRaw.size() < (size_t)expected) _chunkRaw.resize(expected);
    int decoded = unb64Into(dataStr.c_str(), dataStr.length(), _chunkRaw.data());
    if (decoded != expected) {
        logf("  playback drop: decode msg=%s idx=%d/%d expected=%d decoded=%d",
             messageId.c_str(), index, count, expected, decoded);
        return;
    }

    _chunkCount++;
    if (index == 0) {
        _syncMessageId = messageId;
        _syncTotal = totalBytes;
        if (_syncSink) _syncSink->reset();
        _scanner.begin(_syncSink.get());
    } else {
        if (messageId != _syncMessageId) { logf("  playback drop: messageId changed mid-message"); return; }
        if (totalBytes != _syncTotal) { logf("  playback drop: totalBytes changed mid-message"); return; }
    }
    if (_scanner.error()) { logf("  playback drop: scanner error before feed"); return; }
    _scanner.feed(reinterpret_cast<const char*>(_chunkRaw.data()), expected);

    if (index == count - 1) {
        if (_scanner.done()) {
            logf("playback assembled: type=%s total=%d chunks=%d", _syncSink->type.c_str(), totalBytes, count);
            applySync(*_syncSink);
        } else {
            logf("playback assembly incomplete: total=%d chunks=%d scannerErr=%d",
                 totalBytes, count, _scanner.error() ? 1 : 0);
            _dropCount++;
        }
        // reset scanner state for the next message
        _syncMessageId = "";
        _syncTotal = 0;
    }
}

void DeviceConnect::applySync(SyncSink& sync) {
    logf("applySync: type=%s session=%s idx=%d items=%d", sync.type.c_str(), sync.sessionId.c_str(), (int)sync.currentIndex, (int)sync.items.size());
    if (sync.type == "ERROR") {
        _syncError = sync.error;
        logf("target error: %s", sync.error.c_str());
        _lastEvent = "error:" + sync.error;
        return;
    }
    if (sync.type == "RELEASE") {
        logf("released by peer");
        _sessionId.clear();
        _hasTrack = false;
        scheduleAttach(3000);
        return;
    }
    if (sync.type == "STATE") {
        if (sync.sessionId.isEmpty()) return;
        _sessionId = sync.sessionId;
        _queueRevision = sync.queueRevision;
        _trackRevision = sync.trackRevision;
        _index = sync.currentIndex;
        _playing = sync.playing;
        _volume = (float)sync.volume;
        _repeatMode = (sync.repeatMode == "ALL") ? 1 : (sync.repeatMode == "ONE") ? 2 : 0;
        _positionMs = sync.positionMs;
        _durationMs = sync.durationMs;
        _positionAtMs = millis();
        _queue.clear();
        _queue.reserve(sync.items.size());
        for (const auto& it : sync.items) _queue.push_back({it.title, it.artist, it.album});
        _queueTitle = sync.queueTitle;
        if (_index >= 0 && _index < (int)_queue.size()) {
            _title = _queue[_index].title;
            _artist = _queue[_index].artist;
            _album = _queue[_index].album;
            _hasTrack = true;
        } else {
            _title = ""; _artist = ""; _album = "";
            _hasTrack = false;
        }
        _syncError = "";
        _attachAtMs = 0;
        _attachInterval = 3000;
        _stateCount++;
        _lastStateAtMs = millis();
        _lastEvent = "STATE";
        logf("state: %s - %s (%ld/%ld ms) idx=%d/%d", _title.c_str(), _artist.c_str(), _positionMs, _durationMs, _index, (int)_queue.size());
        return;
    }
    if (sync.type == "UPDATE") {
        if (_sessionId.isEmpty()) { requestState("update without session"); return; }
        if (!sync.sessionId.isEmpty() && sync.sessionId != _sessionId) return;
        if (sync.queueRevision != 0 && sync.queueRevision != _queueRevision) { requestState("queueRevision mismatch"); return; }
        if (sync.trackRevision != 0 && sync.trackRevision < _trackRevision) return;
        if (sync.trackRevision != 0) _trackRevision = sync.trackRevision;
        if (sync.revision != 0) _revision = sync.revision;
        if (sync.index >= 0 && sync.index != _index) {
            _index = sync.index;
            if (_index >= 0 && _index < (int)_queue.size()) {
                _title = _queue[_index].title;
                _artist = _queue[_index].artist;
                _album = _queue[_index].album;
                _hasTrack = true;
            } else {
                requestState("index out of cached queue");
                return;
            }
        }
        _playing = sync.playing;
        _volume = (float)sync.volume;
        _repeatMode = (sync.repeatMode == "ALL") ? 1 : (sync.repeatMode == "ONE") ? 2 : 0;
        _positionMs = sync.positionMs;
        if (sync.durationMs > 0) _durationMs = sync.durationMs;
        _positionAtMs = millis();
        _updateCount++;
        _lastEvent = "UPDATE";
        return;
    }
    if (sync.type == "ATTACH" || sync.type == "TRANSFER" || sync.type == "PULL") {
        // We are a controller, not a playback target: reject cleanly so the app aborts.
        sendReplyError(_sessionId, "NOT_ALLOWED");
        _lastEvent = String("rejected:") + sync.type;
        return;
    }
    logf("sync unhandled: %s", sync.type.c_str());
}

void DeviceConnect::scheduleAttach(uint32_t delayMs) {
    _attachAtMs = millis() + delayMs;
    _attachInterval = delayMs;
}

void DeviceConnect::requestState(const char* why) {
    const uint32_t now = millis();
    if (now - _lastStateRequestMs < 1000) return;
    _lastStateRequestMs = now;
    logf("requesting STATE (%s)", why ? why : "");
    sendSync("{\"type\":\"ATTACH\"}");
    _attachCount++;
}



// ---- public view / state ----

bool DeviceConnect::connected() { Lock lk(*this); return _paired && _transport != nullptr; }
bool DeviceConnect::paired() { Lock lk(*this); return _hasPair; }
const String DeviceConnect::sas() { Lock lk(*this); return _sas; }
const String DeviceConnect::peerName() { Lock lk(*this); return _peerName; }
const String DeviceConnect::songTitle() { Lock lk(*this); return _title; }
const String DeviceConnect::artistName() { Lock lk(*this); return _artist; }
const String DeviceConnect::queueTitle() { Lock lk(*this); return _queueTitle; }
bool DeviceConnect::playing() { Lock lk(*this); return _playing; }
float DeviceConnect::volume() { Lock lk(*this); return _volume; }
long DeviceConnect::positionMs() { Lock lk(*this); return _positionMs; }
long DeviceConnect::durationMs() { Lock lk(*this); return _durationMs; }
const String DeviceConnect::syncError() { Lock lk(*this); return _syncError; }

DeviceConnect::View DeviceConnect::view() {
    Lock lk(*this);
    View v;
    v.hasPair = _hasPair;
    v.connected = _paired && _transport != nullptr;
    v.waitingForState = v.connected && _sessionId.isEmpty();
    v.hasTrack = _hasTrack;
    v.playing = _playing;
    v.sas = _sas;
    v.peerName = _peerName;
    v.title = _title;
    v.artist = _artist;
    v.album = _album;
    v.queueTitle = _queueTitle;
    v.error = _syncError;
    v.positionMs = _positionMs;
    v.durationMs = _durationMs;
    v.positionAtMs = _positionAtMs;
    v.volume = _volume;
    v.repeatMode = _repeatMode;
    v.index = _index;
    v.queueLength = (int)_queue.size();
    v.role = _isInitiator ? "esp-dialed" : "app-dialed";
    return v;
}

void DeviceConnect::addStateJson(JsonDocument& doc) {
    Lock lk(*this);
    doc["deviceId"] = _deviceId;
    doc["connected"] = _paired && _transport != nullptr;
    doc["hasPair"] = _hasPair;
    doc["sas"] = _sas;
    doc["peer"] = _peerName;
    doc["title"] = _title;
    doc["artist"] = _artist;
    doc["queueTitle"] = _queueTitle;
    doc["playing"] = _playing;
    doc["positionMs"] = _positionMs;
    doc["durationMs"] = _durationMs;
    doc["sessionId"] = _sessionId;
    doc["queueRevision"] = _queueRevision;
    doc["index"] = _index;
    doc["queueLength"] = (int)_queue.size();
    doc["syncError"] = _syncError;
    doc["role"] = _isInitiator ? "esp-dialed" : "app-dialed";
    doc["attachCount"] = _attachCount;
    doc["stateCount"] = _stateCount;
    doc["updateCount"] = _updateCount;
    doc["chunkCount"] = _chunkCount;
    doc["dropCount"] = _dropCount;
    doc["dialAttempts"] = _dialAttempts;
    doc["dialSuccess"] = _dialSuccess;
    doc["serverSessions"] = _serverSessions;
    doc["freeHeap"] = (long)ESP.getFreeHeap();
    doc["largestBlock"] = (long)ESP.getMaxAllocHeap();
    doc["psram"] = (bool)psramFound();
    doc["freePsram"] = psramFound() ? (long)ESP.getFreePsram() : 0;
    doc["uptimeMs"] = (long)millis();
    doc["lastEvent"] = _lastEvent;
    doc["lastResolve"] = _lastResolve;
    doc["logBytes"] = (long)_log.length();
}

// ---- commands ----

bool DeviceConnect::sendCommand(const char* action) {
    Lock lk(*this);
    if (_sessionId.isEmpty()) return false;
    String json = String("{\"type\":\"COMMAND\",\"sessionId\":\"") + _sessionId +
                  "\",\"queueRevision\":" + String(_queueRevision) +
                  ",\"command\":{\"action\":\"" + action + "\"}}";
    return sendSync(json);
}
bool DeviceConnect::sendVolume(float volume) {
    Lock lk(*this);
    if (_sessionId.isEmpty()) return false;
    String json = String("{\"type\":\"COMMAND\",\"sessionId\":\"") + _sessionId +
                  "\",\"queueRevision\":" + String(_queueRevision) +
                  ",\"command\":{\"action\":\"VOLUME\",\"volume\":" + String(volume, 3) + "}}";
    return sendSync(json);
}
bool DeviceConnect::sendSeek(long positionMs) {
    Lock lk(*this);
    if (_sessionId.isEmpty()) return false;
    String json = String("{\"type\":\"COMMAND\",\"sessionId\":\"") + _sessionId +
                  "\",\"queueRevision\":" + String(_queueRevision) +
                  ",\"command\":{\"action\":\"SEEK\",\"positionMs\":" + String(positionMs) + "}}";
    return sendSync(json);
}
bool DeviceConnect::sendRepeat(int repeatMode) {
    Lock lk(*this);
    if (_sessionId.isEmpty()) return false;
    const char* m = (repeatMode == 1) ? "ALL" : (repeatMode == 2) ? "ONE" : "OFF";
    String json = String("{\"type\":\"COMMAND\",\"sessionId\":\"") + _sessionId +
                  "\",\"queueRevision\":" + String(_queueRevision) +
                  ",\"command\":{\"action\":\"REPEAT\",\"repeatMode\":\"" + m + "\"}}";
    return sendSync(json);
}

