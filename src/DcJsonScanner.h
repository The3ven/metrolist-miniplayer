/**
 * @file  DcJsonScanner.h
 * @brief Incremental, path-aware JSON scanner for large Device Connect frames.
 *
 * A playback STATE snapshot carries the whole queue (two full song lists) and
 * can run to hundreds of kilobytes. Building a DOM for it would not fit next to
 * Wi-Fi and the web server, so this scanner walks the text as it arrives, in
 * arbitrary pieces, and hands only the scalar values a caller asked for to a
 * sink, along with their path ("snapshot/playback/queue/displayedItems[]/title").
 * Nothing is retained apart from the strings the caller chooses to receive.
 *
 * The scanner is plain C++ (no Arduino types) so it can be exercised on a host.
 */
#ifndef DC_JSON_SCANNER_H
#define DC_JSON_SCANNER_H

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

class DcJsonScanner {
public:
    /// A completed scalar, passed to Sink::onValue(). Only valid during the call.
    struct Value {
        const char* path;   ///< Slash-separated object keys; "[]" marks array elements.
        int index;          ///< Innermost enclosing array element, -1 when none.
        const char* str;    ///< Decoded text when isString.
        double number;      ///< Numeric value.
        long long integer;  ///< Value when isInteger.
        bool isString;
        bool isInteger;
        bool isBool;
        bool boolean;
        bool isNull;
    };

    /// Receives the values the scanner extracts.
    class Sink {
    public:
        virtual ~Sink() = default;

        /// @return true to have string values at @p path decoded and reported.
        virtual bool wantString(const char* /*path*/) { return true; }

        /// Called for every completed scalar. Object keys are not reported.
        virtual void onValue(const Value& value) = 0;

        /// Called when an object or array opens or closes.
        virtual void onContainer(const char* /*path*/, int /*index*/, bool /*start*/, bool /*isArray*/) {}
    };

    /// Reset for a new document.
    void begin(Sink* sink);

    /// Consume more input. Partial tokens are kept internally, so any split is allowed.
    void feed(const char* data, size_t len);

    /// @return true once the top-level value has closed.
    bool done() const { return _done; }

    /// @return true after the first syntax error (further input is ignored).
    bool error() const { return _err; }

    /// @return Number of containers currently open.
    size_t depth() const { return _stack.size(); }

private:
    enum class St { Value, ObjKey, ObjColon, ObjComma, ArrFirst, ArrComma, Number, Literal, End };

    struct Frame {
        bool isArray;
        int index;      ///< Current element for arrays (-1 before the first); member count for objects.
        size_t parentLen;  ///< _path length to restore when this container closes.
    };

    void fail();
    int innermostIndex() const;
    void afterValue();
    void openContainer(bool isArray);
    void closeContainer();
    void beginElement();
    void startString(bool want, bool isKey);
    void stringByte(char c);
    void finishString();
    void decodedUnit(unsigned unit);
    void put(char c);
    void finishNumber();
    void startLiteral(char first);
    void emit(const Value& value);

    Sink* _sink = nullptr;
    St _state = St::Value;
    bool _done = false;
    bool _err = false;

    std::vector<Frame> _stack;
    std::string _path;        ///< Path of the innermost open container plus the pending member.
    size_t _memberLen = 0;    ///< _path length before the pending member suffix was appended.
    std::string _key;

    bool _inStr = false;
    bool _isKey = false;
    bool _strWant = false;
    int _escape = 0;          ///< 0 none, 1 after backslash, 2 inside a \u escape.
    unsigned _hex = 0;        ///< Hex digits seen for the current \u escape.
    unsigned _unicode = 0;    ///< Code unit being assembled.
    unsigned _surrogate = 0;  ///< Pending high surrogate, if any.
    std::string _str;

    std::string _num;
    const char* _lit = nullptr;  ///< Remaining characters of the literal being read.
    size_t _litPos = 0;
    Value _litValue{};
};

#endif  // DC_JSON_SCANNER_H
