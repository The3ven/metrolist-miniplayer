/**
 * @file  CustomLCD.cpp
 * @brief Implementation of the 4-bit HD44780 driver. See CustomLCD.h.
 */
#include "CustomLCD.h"

// HD44780 command opcodes used below.
namespace {
constexpr uint8_t CMD_CLEAR        = 0x01;
constexpr uint8_t CMD_HOME         = 0x02;
constexpr uint8_t CMD_ENTRY_MODE   = 0x06;  ///< Increment cursor, no shift
constexpr uint8_t CMD_DISPLAY_ON   = 0x0C;  ///< Display on, cursor off, blink off
constexpr uint8_t CMD_FUNCTION_SET = 0x28;  ///< 4-bit, 2-line, 5x8 font
constexpr uint8_t CMD_SET_CGRAM    = 0x40;  ///< Base address for custom glyphs
constexpr uint8_t CMD_SET_DDRAM    = 0x80;  ///< Base address for cursor moves
constexpr uint8_t ROW_OFFSETS[4]   = {0x00, 0x40, 0x14, 0x54};  ///< 20x4 line map
}  // namespace

CustomLCD::CustomLCD(uint8_t rs, uint8_t e, uint8_t d4, uint8_t d5, uint8_t d6, uint8_t d7)
    : _rs_pin(rs), _e_pin(e), _cols(20), _rows(4), _curr_col(0), _curr_row(0) {
    _data_pins[0] = d4;
    _data_pins[1] = d5;
    _data_pins[2] = d6;
    _data_pins[3] = d7;
    memset(_raw_buffer, ' ', sizeof(_raw_buffer));
}

void CustomLCD::begin(uint8_t cols, uint8_t rows) {
    _cols = cols;
    _rows = rows;

    pinMode(_rs_pin, OUTPUT);
    pinMode(_e_pin, OUTPUT);
    for (uint8_t i = 0; i < 4; ++i) pinMode(_data_pins[i], OUTPUT);
    digitalWrite(_rs_pin, LOW);
    digitalWrite(_e_pin, LOW);

    // Datasheet power-on reset dance: the panel may boot in 8-bit mode, so the
    // 0x03 nibble is sent three times before switching to 4-bit (0x02).
    delay(50);
    write4bits(0x03); delayMicroseconds(4500);
    write4bits(0x03); delayMicroseconds(4500);
    write4bits(0x03); delayMicroseconds(150);
    write4bits(0x02);  // enter 4-bit mode

    command(CMD_FUNCTION_SET);
    command(CMD_DISPLAY_ON);
    command(CMD_ENTRY_MODE);
    clear();
}

void CustomLCD::clear() {
    command(CMD_CLEAR);
    delayMicroseconds(2000);  // clear/home need >1.5 ms
    _curr_col = _curr_row = 0;
    memset(_raw_buffer, ' ', sizeof(_raw_buffer));
}

void CustomLCD::setCursor(uint8_t col, uint8_t row) {
    if (row >= _rows) row = _rows - 1;
    _curr_col = col;
    _curr_row = row;
    command(CMD_SET_DDRAM | (col + ROW_OFFSETS[row]));
}

void CustomLCD::createChar(uint8_t location, const uint8_t charmap[]) {
    location &= 0x7;  // only 8 slots
    command(CMD_SET_CGRAM | (location << 3));
    for (uint8_t i = 0; i < 8; ++i) send(charmap[i], HIGH);
}

void CustomLCD::write(uint8_t value) {
    send(value, HIGH);
    // Keep the RAM mirror in sync so the web portal can read the screen back.
    if (_curr_row < 4 && _curr_col < 20) {
        _raw_buffer[_curr_row][_curr_col] = value;
    }
    if (_curr_col < 255) _curr_col++;
}

void CustomLCD::print(const char* str) {
    while (*str) write(static_cast<uint8_t>(*str++));
}

void CustomLCD::command(uint8_t value) {
    send(value, LOW);
}

uint8_t CustomLCD::getRawChar(uint8_t row, uint8_t col) const {
    if (row >= 4 || col >= 20) return ' ';
    return _raw_buffer[row][col];
}

void CustomLCD::send(uint8_t value, uint8_t mode) {
    digitalWrite(_rs_pin, mode);
    write4bits(value >> 4);    // high nibble first
    write4bits(value & 0x0F);  // then low nibble
}

void CustomLCD::write4bits(uint8_t value) {
    for (uint8_t i = 0; i < 4; ++i) {
        digitalWrite(_data_pins[i], (value >> i) & 0x01);
    }
    pulseEnable();
}

void CustomLCD::pulseEnable() {
    digitalWrite(_e_pin, LOW);
    delayMicroseconds(1);
    digitalWrite(_e_pin, HIGH);
    delayMicroseconds(1);   // E pulse width must be >450 ns
    digitalWrite(_e_pin, LOW);
    delayMicroseconds(100); // commands need >37 us to settle
}
