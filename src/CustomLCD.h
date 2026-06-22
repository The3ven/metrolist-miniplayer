/**
 * @file    CustomLCD.h
 * @brief   Minimal HD44780 character-LCD driver in 4-bit parallel mode.
 *
 * Ported from the SpotifyDesk project. Intentionally dependency-free (no
 * LiquidCrystal) so timing and the mirrored character buffer stay under our
 * control. R/W is assumed tied to GND (write-only), which is the standard
 * wiring for these panels.
 */
#ifndef CUSTOM_LCD_H
#define CUSTOM_LCD_H

#include <Arduino.h>

/**
 * @class CustomLCD
 * @brief Drives a 4-bit HD44780 panel and keeps a RAM mirror of the screen.
 *
 * The mirror (@ref getRawChar) lets other code read back what is currently on
 * the glass — handy for the web portal, which renders the same text the LCD
 * shows.
 */
class CustomLCD {
public:
    /**
     * @brief Construct with the six control/data GPIOs.
     * @param rs Register-Select pin.
     * @param e  Enable strobe pin.
     * @param d4 Data bit 4 pin.
     * @param d5 Data bit 5 pin.
     * @param d6 Data bit 6 pin.
     * @param d7 Data bit 7 pin.
     */
    CustomLCD(uint8_t rs, uint8_t e, uint8_t d4, uint8_t d5, uint8_t d6, uint8_t d7);

    /**
     * @brief Power-on initialisation sequence and clear.
     * @param cols Panel width in characters (e.g. 20).
     * @param rows Panel height in rows (e.g. 4).
     */
    void begin(uint8_t cols, uint8_t rows);

    /** @brief Clear the display and home the cursor (also clears the mirror). */
    void clear();

    /**
     * @brief Move the cursor.
     * @param col Zero-based column.
     * @param row Zero-based row.
     */
    void setCursor(uint8_t col, uint8_t row);

    /**
     * @brief Program one of the 8 user-defined 5x8 glyphs (CGRAM).
     * @param location Glyph slot 0..7.
     * @param charmap   Eight bytes, one per glyph row (low 5 bits used).
     */
    void createChar(uint8_t location, const uint8_t charmap[]);

    /**
     * @brief Write a single byte (character code) at the cursor.
     * @param value Character code, including custom-glyph slots 0..7.
     */
    void write(uint8_t value);

    /**
     * @brief Write a NUL-terminated C string at the cursor.
     * @param str String to print.
     */
    void print(const char* str);

    /**
     * @brief Send a raw HD44780 command byte.
     * @param value Command opcode.
     */
    void command(uint8_t value);

    /**
     * @brief Read back a character from the RAM mirror.
     * @param row Zero-based row (clamped to 4).
     * @param col Zero-based column (clamped to 20).
     * @return The byte last written to that cell, or ' ' if out of range.
     */
    uint8_t getRawChar(uint8_t row, uint8_t col) const;

private:
    uint8_t _rs_pin, _e_pin;     ///< Control pins
    uint8_t _data_pins[4];       ///< D4..D7
    uint8_t _cols, _rows;        ///< Panel geometry
    uint8_t _curr_col, _curr_row;///< Cursor position tracked for the mirror
    uint8_t _raw_buffer[4][20];  ///< RAM mirror of on-screen characters

    /** @brief Clock the high nibble of @p value onto the data bus. */
    void write4bits(uint8_t value);
    /** @brief Pulse E high->low to latch the current nibble. */
    void pulseEnable();
    /**
     * @brief Send a full byte as two nibbles.
     * @param value Byte to send.
     * @param mode  LOW = command, HIGH = data.
     */
    void send(uint8_t value, uint8_t mode);
};

#endif  // CUSTOM_LCD_H
