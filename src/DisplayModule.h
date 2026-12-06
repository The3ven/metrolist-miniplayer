/**
 * @file    DisplayModule.h
 * @brief   Renders the now-playing state onto the 20x4 LCD: marquee title/artist,
 *          play/pause glyph and a sub-character progress bar.
 *
 * Rendering is row-diffed: each tick builds the four target rows and rewrites
 * only the ones whose text changed, keeping the slow HD44780 bus mostly idle.
 */
#ifndef DISPLAY_MODULE_H
#define DISPLAY_MODULE_H

#include <Arduino.h>
#include <functional>
#include <Preferences.h>
#include "CustomLCD.h"
#include "NowPlaying.h"

/**
 * @class DisplayModule
 * @brief Owns the LCD and turns a @ref NowPlaying into pixels.
 */
class DisplayModule {
public:
    /** @brief Display modes the user can cycle through (encoder long-press). */
    enum class Mode {
        NOW_PLAYING,  ///< Title / artist / album / progress bar
        DANCING       ///< Title / artist + animated VU "dancing bars"
    };

    /** @brief Construct around an already-created LCD instance. */
    explicit DisplayModule(CustomLCD& lcd);

    /** @brief Initialise the panel, backlight PWM and custom glyphs. */
    void begin();

    /** @brief Switch to the next display mode (reprograms glyphs + clears). */
    void cycleMode();

    /// Callback for menu actions that need the rest of the app (e.g. "wifi", "reboot").
    using ActionHandler = std::function<void(const char*)>;

    /** @brief Register the handler for menu action items. */
    void setActionHandler(ActionHandler h) { _onAction = h; }

    // --- On-device settings menu (driven by the encoder) ---
    /** @brief Open the settings menu (long-press). */
    void openMenu();
    /** @return true while the settings menu is on screen. */
    bool menuActive() const { return _menuActive; }
    /** @brief Move the cursor, or adjust the value when editing. @param delta +1/-1. */
    void menuNav(int delta);
    /** @brief Adjust the selected item's value in place (NEXT/PREV, no cursor move).
     *  @param delta +1/-1. Action items are ignored. */
    void menuAdjust(int delta);
    /** @brief Enter/confirm edit on the current item, or run an action item. */
    void menuSelect();
    /** @brief Leave edit mode, or close the menu (persisting settings). */
    void menuBack();

    /**
     * @brief Show the boot splash (firmware version + status line).
     * @param status Free-text status (e.g. "WiFi setup", "Connecting...").
     */
    void showSplash(const char* status);

    /**
     * @brief Print up to four arbitrary centred-left lines (for setup/errors).
     * @param l0,l1,l2,l3 Row contents; nullptr leaves a row blank.
     */
    void showMessage(const char* l0, const char* l1 = nullptr,
                     const char* l2 = nullptr, const char* l3 = nullptr);

    /**
     * @brief Redraw from the current track state. Call at a fixed cadence.
     * @param np Track snapshot; position is interpolated internally.
     *
     * Advances the marquee on its own timer and only writes rows that changed.
     */
    void tick(const NowPlaying& np);

    /**
     * @brief Set backlight brightness.
     * @param duty 0 (off) .. 255 (full).
     */
    void setBacklight(uint8_t duty);

    /** @brief Current display status as JSON (for /api/display/status). */
    String statusJson() const;

    /** @brief Apply a display action (key: backlight/bright/mode). */
    void applyAction(const String& key, const String& value);

private:
    static constexpr uint8_t ROWS_    = 4;   ///< Cache size; matches a 4-row panel
    static constexpr uint8_t MAXCOLS_ = 20;  ///< Visualizer column count (panel width)

    CustomLCD& _lcd;
    Mode       _mode         = Mode::DANCING;  ///< Current display mode (DANCING by default)
    uint32_t   _scrollAtMs   = 0;     ///< Last marquee advance timestamp
    uint16_t   _scrollOffset = 0;     ///< Current marquee offset
    bool       _splash       = true;  ///< True until first now-playing render
    bool       _backlightOn  = true;  ///< Backlight enabled flag
    String     _cache[ROWS_];         ///< Last text written per row (for diffing)
    float      _danceH[MAXCOLS_] = {};///< Per-column bar heights for DANCING mode

    /** @brief Load the CGRAM glyph set appropriate for @p m. */
    void programGlyphs(Mode m);

    /** @brief Render the DANCING visualizer (title/artist + animated bars). */
    void renderDancing(const NowPlaying& np);

    /** @brief Force every row to repaint on the next tick (after clear/mode change). */
    void invalidateCache();

    // --- Settings menu + persisted preferences ---
    Preferences   _prefs;             ///< NVS store for preferences
    ActionHandler _onAction   = nullptr;
    bool          _menuActive = false;
    bool          _editing    = false;
    int           _menuIndex  = 0;

    uint8_t _brightness  = 8;  ///< 1..10 (x10% backlight duty)
    uint8_t _sensitivity = 1;  ///< 0 Low, 1 Med, 2 High (visualizer gain)
    uint8_t _fall        = 1;  ///< 0 Slow, 1 Med, 2 Fast (bar gravity)
    uint8_t _scroll      = 1;  ///< 0 Slow, 1 Med, 2 Fast (marquee speed)
    bool    _lyricsOn    = true;  ///< Show the English lyric line on the LCD

    void   loadSettings();         ///< Read preferences from NVS (with defaults)
    void   saveSettings();         ///< Persist preferences to NVS
    void   applySettings();        ///< Apply live-adjustable settings (backlight)
    void   renderMenu();           ///< Draw the settings menu
    String menuValue(int index) const;  ///< Current value string for a menu row

    uint8_t  brightnessDuty() const;  ///< _brightness -> LEDC duty 0..255
    float    fallSpeed() const;       ///< _fall -> gravity px/frame
    uint16_t scrollMs() const;        ///< _scroll -> marquee interval ms
    float    sensGain() const;        ///< _sensitivity -> visualizer gain

    /**
     * @brief Build the visible window of a possibly-too-long string.
     * @param text   Source text.
     * @param width  Visible width (LCD columns).
     * @param offset Current scroll offset (wraps).
     * @return A @p width-long string; static text is left-padded/truncated, long
     *         text scrolls with a " - " separator.
     */
    String marquee(const String& text, uint8_t width, uint16_t offset) const;

    /**
     * @brief Compose the bottom progress row: glyph + elapsed + bar + total.
     * @param np Track snapshot.
     * @return A row string exactly @ref lcd width characters wide.
     */
    String buildProgressRow(const NowPlaying& np) const;

    /**
     * @brief Write a row only if its text differs from the cached value.
     * @param row  Zero-based row index.
     * @param text Desired row content (padded/truncated to width).
     */
    void writeRowIfChanged(uint8_t row, const String& text);

    /**
     * @brief Format milliseconds as "m:ss" (or "mm:ss").
     * @param ms Milliseconds.
     * @return Formatted time string.
     */
    static String formatTime(long ms);
};

#endif  // DISPLAY_MODULE_H
