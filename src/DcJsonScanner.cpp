/**
 * @file  DcJsonScanner.cpp
 * @brief Implementation of DcJsonScanner (see header).
 */
#include "DcJsonScanner.h"

#include <cstdlib>

namespace {

constexpr size_t kMaxDepth = 24;
constexpr size_t kMaxString = 768;  ///< Longest value kept; longer text is truncated.
constexpr size_t kMaxNumber = 40;

bool isSpace(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }
bool isDigit(char c) { return c >= '0' && c <= '9'; }
bool isNumberChar(char c) { return isDigit(c) || c == '-' || c == '+' || c == '.' || c == 'e' || c == 'E'; }

int hexValue(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

void appendUtf8(std::string& out, unsigned cp) {
    if (cp < 0x80) {
        out += static_cast<char>(cp);
    } else if (cp < 0x800) {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

}  // namespace

void DcJsonScanner::begin(Sink* sink) {
    _sink = sink;
    _state = St::Value;
    _done = false;
    _err = false;
    _stack.clear();
    _path.clear();
    _memberLen = 0;
    _key.clear();
    _inStr = false;
    _isKey = false;
    _escape = 0;
    _hex = 0;
    _unicode = 0;
    _surrogate = 0;
    _str.clear();
    _num.clear();
    _lit = nullptr;
    _litPos = 0;
}

void DcJsonScanner::fail() {
    _err = true;
    _done = true;
    _state = St::End;
    _inStr = false;
}

int DcJsonScanner::innermostIndex() const {
    for (size_t i = _stack.size(); i-- > 0;) {
        if (_stack[i].isArray) return _stack[i].index;
    }
    return -1;
}

void DcJsonScanner::emit(const Value& value) {
    if (_sink) _sink->onValue(value);
}

void DcJsonScanner::afterValue() {
    if (_stack.empty()) {
        _done = true;
        _state = St::End;
        return;
    }
    _state = _stack.back().isArray ? St::ArrComma : St::ObjComma;
}

void DcJsonScanner::openContainer(bool isArray) {
    if (_stack.size() >= kMaxDepth) return fail();
    const int index = innermostIndex();
    _stack.push_back(Frame{isArray, isArray ? -1 : 0, _memberLen});
    if (_sink) _sink->onContainer(_path.c_str(), index, true, isArray);
    _state = isArray ? St::ArrFirst : St::ObjKey;
}

void DcJsonScanner::closeContainer() {
    if (_stack.empty()) return fail();
    const Frame frame = _stack.back();
    _stack.pop_back();
    if (_sink) _sink->onContainer(_path.c_str(), innermostIndex(), false, frame.isArray);
    _path.resize(frame.parentLen);
    afterValue();
}

void DcJsonScanner::beginElement() {
    Frame& top = _stack.back();
    top.index++;
    _memberLen = _path.size();
    _path += "[]";
    _state = St::Value;
}

void DcJsonScanner::startString(bool want, bool isKey) {
    _inStr = true;
    _isKey = isKey;
    _strWant = want;
    _str.clear();
    _escape = 0;
    _surrogate = 0;
}

void DcJsonScanner::put(char c) {
    if (_strWant && _str.size() < kMaxString) _str += c;
}

void DcJsonScanner::decodedUnit(unsigned unit) {
    unsigned cp;
    if (unit >= 0xD800 && unit <= 0xDBFF) {
        // A high surrogate: wait for its partner before emitting anything.
        if (_surrogate && _strWant && _str.size() < kMaxString) appendUtf8(_str, 0xFFFD);
        _surrogate = unit;
        return;
    }
    if (unit >= 0xDC00 && unit <= 0xDFFF) {
        if (!_surrogate) {
            cp = 0xFFFD;
        } else {
            cp = 0x10000 + ((_surrogate - 0xD800) << 10) + (unit - 0xDC00);
            _surrogate = 0;
        }
    } else {
        if (_surrogate) {
            appendUtf8(_str, 0xFFFD);
            _surrogate = 0;
        }
        cp = unit;
    }
    if (_strWant && _str.size() < kMaxString) appendUtf8(_str, cp);
}

void DcJsonScanner::stringByte(char c) {
    if (_escape == 1) {
        _escape = 0;
        switch (c) {
            case '"': case '\\': case '/': put(c); break;
            case 'b': put('\b'); break;
            case 'f': put('\f'); break;
            case 'n': put('\n'); break;
            case 'r': put('\r'); break;
            case 't': put('\t'); break;
            case 'u': _escape = 2; _hex = 0; _unicode = 0; break;
            default: return fail();
        }
        return;
    }
    if (_escape == 2) {
        const int v = hexValue(c);
        if (v < 0) return fail();
        _unicode = (_unicode << 4) | static_cast<unsigned>(v);
        if (++_hex == 4) {
            _escape = 0;
            decodedUnit(_unicode);
        }
        return;
    }
    if (c == '\\') {
        _escape = 1;
        return;
    }
    if (c == '"') {
        finishString();
        return;
    }
    if (static_cast<unsigned char>(c) < 0x20) return fail();
    if (_surrogate) {
        if (_strWant && _str.size() < kMaxString) appendUtf8(_str, 0xFFFD);
        _surrogate = 0;
    }
    put(c);
}

void DcJsonScanner::finishString() {
    _inStr = false;
    if (_isKey) {
        _key = _str;
        if (!_stack.empty()) _stack.back().index++;
        _state = St::ObjColon;
        return;
    }
    if (_surrogate) {
        if (_strWant && _str.size() < kMaxString) appendUtf8(_str, 0xFFFD);
        _surrogate = 0;
    }
    Value v{};
    v.path = _path.c_str();
    v.index = innermostIndex();
    v.isString = true;
    v.str = _str.c_str();
    emit(v);
    _path.resize(_memberLen);
    afterValue();
}

void DcJsonScanner::finishNumber() {
    if (_num.empty() || _num == "-") return fail();
    Value v{};
    v.path = _path.c_str();
    v.index = innermostIndex();
    v.isInteger = _num.find_first_of(".eE") == std::string::npos;
    if (v.isInteger) {
        v.integer = strtoll(_num.c_str(), nullptr, 10);
        v.number = static_cast<double>(v.integer);
    } else {
        v.number = strtod(_num.c_str(), nullptr);
    }
    emit(v);
    _path.resize(_memberLen);
    afterValue();
}

void DcJsonScanner::startLiteral(char first) {
    _litValue = Value{};
    switch (first) {
        case 't': _lit = "rue"; _litValue.isBool = true; _litValue.boolean = true; break;
        case 'f': _lit = "alse"; _litValue.isBool = true; _litValue.boolean = false; break;
        default: _lit = "ull"; _litValue.isNull = true; break;
    }
    _litPos = 0;
    _state = St::Literal;
}

void DcJsonScanner::feed(const char* data, size_t len) {
    for (size_t i = 0; i < len; i++) {
        if (_done) return;
        const char c = data[i];

        if (_inStr) {
            stringByte(c);
            continue;
        }

        if (_state == St::Number) {
            if (isNumberChar(c)) {
                if (_num.size() < kMaxNumber) _num += c;
                continue;
            }
            finishNumber();
            if (_done) return;
            // c is the delimiter that follows the number: fall through to the state machine.
        } else if (_state == St::Literal) {
            if (c != _lit[_litPos]) return fail();
            if (_lit[++_litPos] == '\0') {
                _litValue.path = _path.c_str();
                _litValue.index = innermostIndex();
                emit(_litValue);
                _path.resize(_memberLen);
                afterValue();
            }
            continue;
        }

        switch (_state) {
            case St::Value: {
                if (isSpace(c)) break;
                if (c == '"') {
                    startString(_sink ? _sink->wantString(_path.c_str()) : false, false);
                } else if (c == '{') {
                    openContainer(false);
                } else if (c == '[') {
                    openContainer(true);
                } else if (c == '-' || isDigit(c)) {
                    _num.clear();
                    _num += c;
                    _state = St::Number;
                } else if (c == 't' || c == 'f' || c == 'n') {
                    startLiteral(c);
                } else {
                    return fail();
                }
                break;
            }

            case St::ObjKey:
                if (isSpace(c)) break;
                if (c == '}') {
                    // '}' is only legal here for an empty object (no trailing comma).
                    if (_stack.back().index > 0) return fail();
                    return closeContainer();
                }
                if (c != '"') return fail();
                startString(true, true);
                break;

            case St::ObjColon:
                if (isSpace(c)) break;
                if (c != ':') return fail();
                _memberLen = _path.size();
                if (!_path.empty()) _path += '/';
                _path += _key;
                _state = St::Value;
                break;

            case St::ObjComma:
                if (isSpace(c)) break;
                if (c == ',') {
                    _state = St::ObjKey;
                } else if (c == '}') {
                    closeContainer();
                } else {
                    return fail();
                }
                break;

            case St::ArrFirst:
                if (isSpace(c)) break;
                if (c == ']') return closeContainer();
                beginElement();
                i--;  // re-read this byte as the start of the element
                break;

            case St::ArrComma:
                if (isSpace(c)) break;
                if (c == ',') {
                    beginElement();
                } else if (c == ']') {
                    closeContainer();
                } else {
                    return fail();
                }
                break;

            default:
                return fail();
        }
    }
}
