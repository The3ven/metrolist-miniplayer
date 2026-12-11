/**
 * @file  DcWsClient.h
 * @brief Minimal blocking WebSocket client used when the ESP dials the app.
 *
 * The Metrolist app also runs a Device Connect server. Dialing it lets the mini
 * display reconnect on its own instead of waiting for the phone's unreliable
 * mDNS discovery. This client performs the HTTP upgrade and RFC 6455 framing
 * (continuation frames included), answers pings, and hands complete text
 * messages to the task that polls it.
 *
 * All calls must come from one task; nothing here is thread-safe by design.
 */
#ifndef DC_WS_CLIENT_H
#define DC_WS_CLIENT_H

#include <Arduino.h>
#include <WiFi.h>
#include <vector>

class DcWsClient {
public:
    /// Largest text message accepted (the protocol caps frames at 64 KiB).
    static constexpr size_t MAX_MESSAGE_BYTES = 80 * 1024;

    /// @brief Connect and upgrade to WebSocket. Blocks up to timeoutMs.
    bool open(const IPAddress& host, uint16_t port, const char* path, uint32_t timeoutMs);

    /// @brief Send a close frame (best effort) and drop the socket.
    void close();

    bool isOpen() const { return _open; }
    const String& lastError() const { return _lastError; }

    enum class Poll { Message, Idle, Closed };

    /// @brief Wait up to waitMs for the next complete text message.
    Poll poll(String& out, uint32_t waitMs);

    /// @brief Send one masked text frame. Returns false if the socket failed.
    bool sendText(const char* data, size_t len);

private:
    bool readHttpHeaders(uint32_t timeoutMs);
    /// @brief Try to parse one frame from _buf. Returns true when a message completed.
    bool parseFrame(String& out);
    bool writeFrame(uint8_t opcode, const uint8_t* data, size_t len);
    bool writeAll(const uint8_t* data, size_t len);
    void fail(const char* why);

    WiFiClient _c;
    bool _open = false;
    std::vector<uint8_t> _buf;  ///< Bytes received but not yet framed.
    std::vector<uint8_t> _msg;  ///< Fragments of the message being assembled.
    int _msgOpcode = 0;         ///< Opcode of the first fragment; 0 while idle.
    String _lastError;
};

#endif  // DC_WS_CLIENT_H
