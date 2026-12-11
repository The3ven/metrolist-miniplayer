/**
 * @file  DcWsClient.cpp
 * @brief Implementation of DcWsClient (see header).
 */
#include "DcWsClient.h"

#include <esp_random.h>

namespace {

constexpr size_t kMaxFrameBytes = DcWsClient::MAX_MESSAGE_BYTES + 1024;
constexpr size_t kMaxHeaderBytes = 4096;

/// Base64 of exactly 16 bytes (the WebSocket handshake key): 24 characters.
String keyBase64(const uint8_t* data) {
    static const char* const B64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    String out;
    out.reserve(24);
    for (size_t i = 0; i < 16; i += 3) {
        uint32_t v = (uint32_t)data[i] << 16;
        const bool has1 = i + 1 < 16;
        const bool has2 = i + 2 < 16;
        if (has1) v |= (uint32_t)data[i + 1] << 8;
        if (has2) v |= data[i + 2];
        out += B64[(v >> 18) & 63];
        out += B64[(v >> 12) & 63];
        out += has1 ? B64[(v >> 6) & 63] : '=';
        out += has2 ? B64[v & 63] : '=';
    }
    return out;
}

bool expired(uint32_t deadline) { return static_cast<int32_t>(millis() - deadline) >= 0; }

}  // namespace

void DcWsClient::fail(const char* why) {
    _lastError = why;
    _open = false;
    _c.stop();
    _buf.clear();
    _msg.clear();
    _msgOpcode = 0;
}

void DcWsClient::close() {
    if (_open) writeFrame(0x8, nullptr, 0);
    _open = false;
    _c.stop();
    _buf.clear();
    _msg.clear();
    _msgOpcode = 0;
}

bool DcWsClient::writeAll(const uint8_t* data, size_t len) {
    size_t sent = 0;
    const uint32_t deadline = millis() + 3000;
    while (sent < len) {
        if (!expired(deadline)) {
            const int n = _c.write(data + sent, len - sent);
            if (n > 0) {
                sent += static_cast<size_t>(n);
                continue;
            }
        }
        fail("write failed");
        return false;
    }
    return true;
}

bool DcWsClient::writeFrame(uint8_t opcode, const uint8_t* data, size_t len) {
    std::vector<uint8_t> frame;
    frame.reserve(len + 14);
    frame.push_back(static_cast<uint8_t>(0x80 | opcode));
    if (len < 126) {
        frame.push_back(static_cast<uint8_t>(0x80 | len));
    } else if (len < 65536) {
        frame.push_back(0x80 | 126);
        frame.push_back(static_cast<uint8_t>(len >> 8));
        frame.push_back(static_cast<uint8_t>(len));
    } else {
        frame.push_back(0x80 | 127);
        for (int shift = 56; shift >= 0; shift -= 8) frame.push_back(static_cast<uint8_t>(len >> shift));
    }
    uint8_t mask[4];
    esp_fill_random(mask, sizeof(mask));
    frame.insert(frame.end(), mask, mask + 4);
    const size_t payloadAt = frame.size();
    frame.resize(payloadAt + len);
    for (size_t i = 0; i < len; i++) frame[payloadAt + i] = static_cast<uint8_t>(data[i] ^ mask[i & 3]);
    return writeAll(frame.data(), frame.size());
}

bool DcWsClient::sendText(const char* data, size_t len) {
    return _open && writeFrame(0x1, reinterpret_cast<const uint8_t*>(data), len);
}

bool DcWsClient::readHttpHeaders(uint32_t timeoutMs) {
    const uint32_t deadline = millis() + timeoutMs;
    String headers;
    while (!expired(deadline)) {
        const int avail = _c.available();
        if (avail > 0) {
            char chunk[64];
            const int n = _c.read(reinterpret_cast<uint8_t*>(chunk), sizeof(chunk));
            if (n <= 0) break;
            for (int i = 0; i < n; i++) {
                headers += chunk[i];
                if (headers.endsWith("\r\n\r\n")) {
                    const int lineEnd = headers.indexOf("\r\n");
                    const String status = headers.substring(0, lineEnd < 0 ? headers.length() : lineEnd);
                    if (status.indexOf(" 101 ") < 0 && !status.endsWith(" 101")) {
                        fail("upgrade refused");
                        return false;
                    }
                    return true;
                }
            }
            if (headers.length() > kMaxHeaderBytes) break;
            continue;
        }
        if (!_c.connected()) break;
        delay(2);
    }
    fail("no upgrade response");
    return false;
}

bool DcWsClient::open(const IPAddress& host, uint16_t port, const char* path, uint32_t timeoutMs) {
    close();
    _c.setTimeout(3000);  // read/write timeout once connected
    if (!_c.connect(host, port, static_cast<int32_t>(timeoutMs))) {
        _lastError = "connect failed";
        _c.stop();
        return false;
    }
    uint8_t key[16];
    esp_fill_random(key, sizeof(key));
    const String request = String("GET ") + path + " HTTP/1.1\r\n" +
                           "Host: " + host.toString() + ":" + String(port) + "\r\n" +
                           "Upgrade: websocket\r\n"
                           "Connection: Upgrade\r\n"
                           "Sec-WebSocket-Key: " + keyBase64(key) + "\r\n"
                           "Sec-WebSocket-Version: 13\r\n\r\n";
    if (!writeAll(reinterpret_cast<const uint8_t*>(request.c_str()), request.length())) return false;
    if (!readHttpHeaders(timeoutMs)) return false;
    _open = true;
    _buf.clear();
    _msg.clear();
    _msgOpcode = 0;
    return true;
}

bool DcWsClient::parseFrame(String& out) {
    if (_buf.size() < 2) return false;
    const uint8_t b0 = _buf[0];
    const uint8_t b1 = _buf[1];
    const bool fin = (b0 & 0x80) != 0;
    const uint8_t opcode = b0 & 0x0F;
    const bool masked = (b1 & 0x80) != 0;
    uint64_t len = b1 & 0x7F;
    size_t header = 2;
    if (len == 126) {
        if (_buf.size() < 4) return false;
        len = (static_cast<uint64_t>(_buf[2]) << 8) | _buf[3];
        header = 4;
    } else if (len == 127) {
        if (_buf.size() < 10) return false;
        len = 0;
        for (size_t i = 2; i < 10; i++) len = (len << 8) | _buf[i];
        header = 10;
    }
    if (masked) header += 4;
    if (len > kMaxFrameBytes) {
        fail("frame too large");
        return false;
    }
    if (_buf.size() < header + len) return false;  // wait for the rest of the frame

    uint8_t* payload = _buf.data() + header;
    if (masked) {
        const uint8_t* mask = _buf.data() + header - 4;
        for (uint64_t i = 0; i < len; i++) payload[i] ^= mask[i & 3];
    }
    const size_t frameBytes = header + static_cast<size_t>(len);

    switch (opcode) {
        case 0x8:  // close: echo it and drop the socket
            writeFrame(0x8, payload, static_cast<size_t>(len > 125 ? 125 : len));
            fail("peer closed");
            return false;
        case 0x9:  // ping
            writeFrame(0xA, payload, static_cast<size_t>(len > 125 ? 125 : len));
            _buf.erase(_buf.begin(), _buf.begin() + frameBytes);
            return false;
        case 0xA:  // pong
            _buf.erase(_buf.begin(), _buf.begin() + frameBytes);
            return false;
        case 0x0:
            if (!_msgOpcode) {
                fail("unexpected continuation");
                return false;
            }
            break;
        case 0x1:
        case 0x2:
            if (_msgOpcode) {
                fail("interleaved data frame");
                return false;
            }
            _msgOpcode = opcode;
            break;
        default:
            fail("unknown opcode");
            return false;
    }

    if (_msg.size() + len > MAX_MESSAGE_BYTES) {
        fail("message too large");
        return false;
    }
    _msg.insert(_msg.end(), payload, payload + len);
    _buf.erase(_buf.begin(), _buf.begin() + frameBytes);
    if (!fin) return false;

    const bool isText = _msgOpcode == 0x1;
    if (isText) out = String(reinterpret_cast<const char*>(_msg.data()), _msg.size());
    _msg.clear();
    _msgOpcode = 0;
    return isText;  // binary frames are dropped silently
}

DcWsClient::Poll DcWsClient::poll(String& out, uint32_t waitMs) {
    if (!_open) return Poll::Closed;
    const uint32_t deadline = millis() + waitMs;
    for (;;) {
        if (parseFrame(out)) return Poll::Message;
        if (!_open) return Poll::Closed;
        out = "";
        const int avail = _c.available();
        if (avail > 0) {
            uint8_t chunk[1460];
            const int n = _c.read(chunk, sizeof(chunk));
            if (n > 0) {
                _buf.insert(_buf.end(), chunk, chunk + n);
                continue;
            }
        }
        if (!_c.connected()) {
            fail("connection lost");
            return Poll::Closed;
        }
        if (expired(deadline)) return Poll::Idle;
        delay(2);
    }
}
