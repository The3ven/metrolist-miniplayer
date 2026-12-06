/**
 * @file  DisplayModule.cpp
 * @brief Implementation of the LCD renderer. See DisplayModule.h.
 */
#include "DisplayModule.h"
#include "Config.h"
#include <math.h>
#include <ArduinoJson.h>

// ---------------------------------------------------------------------------
//  Custom 5x8 glyphs. Slots 0..1 are icons; slots 3..7 are progress-bar fills
//  of increasing pixel-column width (1..5) for sub-character bar resolution.
// ---------------------------------------------------------------------------
namespace {
// IMPORTANT: never use CGRAM slot 0 here. Writing char code 0 embeds a NUL in
// the row String, and the ESP Arduino String compare uses strcmp() (stops at
// NUL) — which would make the row-diff think the row never changes and freeze
// the progress bar. Slots 1..7 (all non-zero) avoid that.
constexpr uint8_t GLYPH_PLAY  = 1;  ///< CGRAM slot for the play triangle
constexpr uint8_t GLYPH_PAUSE = 2;  ///< CGRAM slot for the pause bars
constexpr uint8_t BAR_BASE    = 3;  ///< Slots 3..7 hold bar fills of width 1..5

const uint8_t kPlay[8]  = {0b01000,0b01100,0b01110,0b01111,0b01110,0b01100,0b01000,0b00000};
const uint8_t kPause[8] = {0b11011,0b11011,0b11011,0b11011,0b11011,0b11011,0b11011,0b00000};

/// Build a full-height bar glyph whose left @p cols pixel columns are lit.
void fillBarGlyph(uint8_t cols, uint8_t out[8]) {
    uint8_t rowBits = 0;
    for (uint8_t c = 0; c < cols; ++c) rowBits |= (0b10000 >> c);
    for (uint8_t r = 0; r < 8; ++r) out[r] = rowBits;
}

/// Build a vertical VU glyph whose bottom @p rows pixel rows are lit (1..7).
void fillHeightGlyph(uint8_t rows, uint8_t out[8]) {
    for (uint8_t r = 0; r < 8; ++r) out[r] = (r >= 8 - rows) ? 0b11111 : 0;
}

/// Map a fill height (0..8 px) to a character: space, CGRAM glyph 1..7, or solid block.
char heightChar(int fill) {
    if (fill <= 0) return ' ';
    if (fill >= 8) return static_cast<char>(0xFF);  // solid block (HD44780 ROM)
    return static_cast<char>(fill);                 // CGRAM slot 1..7
}
}  // namespace

DisplayModule::DisplayModule(CustomLCD& lcd) : _lcd(lcd) {}

void DisplayModule::begin() {
    // Backlight PWM. The LEDC API changed between arduino-esp32 v2 and v3, so
    // pick the right calls at compile time (this firmware builds on both).
#if ESP_ARDUINO_VERSION_MAJOR >= 3
    ledcAttach(pins::BACKLIGHT, backlight::LEDC_FREQ_HZ, backlight::LEDC_BITS);  // v3
#else
    ledcSetup(backlight::LEDC_CHANNEL, backlight::LEDC_FREQ_HZ, backlight::LEDC_BITS);  // v2
    ledcAttachPin(pins::BACKLIGHT, backlight::LEDC_CHANNEL);
#endif
    loadSettings();                  // restores mode/brightness/etc. from NVS
    setBacklight(brightnessDuty());

    _lcd.begin(lcd::COLS, lcd::ROWS);

    randomSeed(micros());     // for the DANCING visualizer fallback animation
    programGlyphs(_mode);     // mode restored from settings (DANCING by default)
    for (auto& c : _cache) c = "";
}

void DisplayModule::programGlyphs(Mode m) {
    if (m == Mode::DANCING) {
        // Slots 1..7 = vertical VU bars (bottom 1..7 px lit); height 8 uses 0xFF.
        for (uint8_t n = 1; n <= 7; ++n) {
            uint8_t g[8];
            fillHeightGlyph(n, g);
            _lcd.createChar(n, g);
        }
    } else {
        _lcd.createChar(GLYPH_PLAY, kPlay);    // slot 1
        _lcd.createChar(GLYPH_PAUSE, kPause);  // slot 2
        for (uint8_t w = 1; w <= 5; ++w) {     // slots 3..7 = progress-bar fills
            uint8_t g[8];
            fillBarGlyph(w, g);
            _lcd.createChar(BAR_BASE + (w - 1), g);
        }
    }
}

void DisplayModule::cycleMode() {
    _mode = (_mode == Mode::NOW_PLAYING) ? Mode::DANCING : Mode::NOW_PLAYING;
    programGlyphs(_mode);
    _lcd.clear();
    invalidateCache();
    for (auto& v : _danceH) v = 0.0f;
}

void DisplayModule::invalidateCache() {
    // 1-char sentinel: a full row is 20 chars, so the length check forces a repaint.
    for (auto& c : _cache) c = String('\x1f');
}

void DisplayModule::setBacklight(uint8_t duty) {
#if ESP_ARDUINO_VERSION_MAJOR >= 3
    ledcWrite(pins::BACKLIGHT, duty);          // v3 addresses LEDC by pin
#else
    ledcWrite(backlight::LEDC_CHANNEL, duty);  // v2 addresses LEDC by channel
#endif
}

String DisplayModule::statusJson() const {
    JsonDocument doc;
    doc["backlight"] = _backlightOn;
    doc["bright"] = _brightness * 10;   // 10..100
    doc["dancing"] = (_mode == Mode::DANCING);
    String out;
    serializeJson(doc, out);
    return out;
}

void DisplayModule::applyAction(const String& key, const String& value) {
    if (key == "backlight") {
        const bool on = (value == "1" || value == "true" || value == "on");
        _backlightOn = on;
        setBacklight(on ? brightnessDuty() : 0);
    } else if (key == "bright") {
        int pct = value.toInt();
        if (pct < 10) pct = 10;
        if (pct > 100) pct = 100;
        _brightness = static_cast<uint8_t>((pct + 5) / 10); // 10..100 -> 1..10
        if (_backlightOn) setBacklight(brightnessDuty());
        saveSettings();
    } else if (key == "mode") {
        const bool wantDancing = (value == "dancing" || value == "1" || value == "true");
        Mode want = wantDancing ? Mode::DANCING : Mode::NOW_PLAYING;
        if (want != _mode) {
            _mode = want;
            programGlyphs(_mode);
            _lcd.clear();
            invalidateCache();
            for (auto& v : _danceH) v = 0.0f;
            saveSettings();
        }
    }
}

void DisplayModule::showSplash(const char* status) {
    _splash = true;
    showMessage("  Metrolist Player", ("  v" MINIPLAYER_VERSION), "", status);
}

void DisplayModule::showMessage(const char* l0, const char* l1,
                                const char* l2, const char* l3) {
    const char* lines[4] = {l0, l1, l2, l3};
    for (uint8_t r = 0; r < lcd::ROWS; ++r) {
        String s = lines[r] ? String(lines[r]) : String();
        writeRowIfChanged(r, s);
    }
}

void DisplayModule::tick(const NowPlaying& np) {
    if (_menuActive) {  // settings overlay takes over the screen
        renderMenu();
        return;
    }
    if (!np.valid) {
        showSplash("  Waiting for app...");
        return;
    }
    if (_splash) {  // first real frame: wipe splash cache so all rows redraw
        invalidateCache();
        _splash = false;
    }

    // Advance the marquee on its own slow timer (independent of refresh rate).
    const uint32_t now = millis();
    if (now - _scrollAtMs >= scrollMs()) {
        _scrollAtMs = now;
        _scrollOffset++;
    }

    if (_mode == Mode::DANCING) {
        renderDancing(np);
        return;
    }

    writeRowIfChanged(0, marquee(np.title.length() ? np.title : String("(no title)"),
                                 lcd::COLS, _scrollOffset));
    writeRowIfChanged(1, marquee(np.artist, lcd::COLS, _scrollOffset));
    // Row 2 shows the current lyric line when the app provides one; otherwise it
    // falls back to the album name (the classic 4-line layout).
    writeRowIfChanged(2, marquee((_lyricsOn && np.lyricLine.length()) ? np.lyricLine : np.album,
                                 lcd::COLS, _scrollOffset));
    writeRowIfChanged(3, buildProgressRow(np));
}

void DisplayModule::renderDancing(const NowPlaying& np) {
    constexpr int MAX_H = 16;       // 2 rows x 8 px
    const float   FALL  = fallSpeed();  // gravity per frame (peak-hold fall), from settings
    const uint32_t  now     = millis();
    const bool      playing = np.playing;
    const bool      useReal = np.bandsFresh();  // real FFT from the app, if recent

    // For the simulated fallback only: a slow swell that "breathes" with energy.
    const float energy = playing ? (0.55f + 0.45f * sinf(now * 0.0021f)) : 0.0f;

    // Top two rows keep the song identity (scrolling). When a lyric line is
    // available it takes the second row (title stays on the first) so the words
    // are visible even in the 2-text-row dancing layout.
    writeRowIfChanged(0, marquee(np.title.length() ? np.title : String("(no title)"),
                                 lcd::COLS, _scrollOffset));
    writeRowIfChanged(1, marquee((_lyricsOn && np.lyricLine.length()) ? np.lyricLine : np.artist,
                                 lcd::COLS, _scrollOffset));

    String top, bot;
    top.reserve(lcd::COLS);
    bot.reserve(lcd::COLS);
    for (uint8_t c = 0; c < lcd::COLS; ++c) {
        if (useReal) {
            // Real audio: snap up to the band level (scaled by sensitivity), fall
            // with gravity (VU peak hold).
            float target = (np.bands[c] / 100.0f) * MAX_H * sensGain();
            if (target > MAX_H) target = MAX_H;
            if (target > _danceH[c]) _danceH[c] = target; else _danceH[c] -= FALL;
        } else if (playing) {
            // Simulated: random upward kicks scaled by the breathing energy.
            if (random(0, 1000) < 230) {
                const float kick = MAX_H * energy * (0.4f + 0.006f * random(0, 100));
                if (kick > _danceH[c]) _danceH[c] = kick;
            }
            const float wave = (MAX_H * 0.18f) * (0.5f + 0.5f * sinf(now * 0.005f + c * 0.6f));
            if (wave > _danceH[c]) _danceH[c] = wave;
            _danceH[c] -= FALL;
        } else {
            _danceH[c] -= FALL;  // paused: let everything fall to the floor
        }
        if (_danceH[c] < 0.0f) _danceH[c] = 0.0f;

        int hh = static_cast<int>(_danceH[c] + 0.5f);
        if (hh > MAX_H) hh = MAX_H;
        bot += heightChar(hh > 8 ? 8 : hh);    // bottom row fills first
        top += heightChar(hh > 8 ? hh - 8 : 0);
    }
    writeRowIfChanged(2, top);
    writeRowIfChanged(3, bot);
}

String DisplayModule::marquee(const String& text, uint8_t width, uint16_t offset) const {
    if (text.length() <= width) {
        String s = text;
        while (s.length() < width) s += ' ';  // pad to clear stale glyphs
        return s;
    }
    // Scrolling: append a separator and wrap around.
    const String loop = text + "   -   ";
    const uint16_t start = offset % loop.length();
    String window;
    window.reserve(width);
    for (uint8_t i = 0; i < width; ++i) {
        window += loop[(start + i) % loop.length()];
    }
    return window;
}

String DisplayModule::buildProgressRow(const NowPlaying& np) const {
    const String elapsed = formatTime(np.currentPositionMs());
    const String total   = np.durationMs > 0 ? formatTime(np.durationMs) : String("--:--");

    // Layout: <glyph><sp><elapsed><sp>[ bar ]<sp><total>
    // Bar width is whatever space is left after the fixed fields.
    const int fixed   = 1 /*glyph*/ + 1 + elapsed.length() + 1 + 1 + total.length();
    int barCells = static_cast<int>(lcd::COLS) - fixed;
    if (barCells < 1) barCells = 1;

    // Sub-character fill: each cell is 5 pixel columns wide.
    const int totalPx  = barCells * 5;
    int filledPx = static_cast<int>(np.progress() * totalPx + 0.5f);
    if (filledPx > totalPx) filledPx = totalPx;

    String row;
    row.reserve(lcd::COLS);
    row += static_cast<char>(np.playing ? GLYPH_PLAY : GLYPH_PAUSE);
    row += ' ';
    row += elapsed;
    row += ' ';
    for (int c = 0; c < barCells; ++c) {
        const int cellPx = filledPx - c * 5;
        if (cellPx >= 5)      row += static_cast<char>(BAR_BASE + 4);  // full (width 5)
        else if (cellPx <= 0) row += ' ';                              // empty
        else                  row += static_cast<char>(BAR_BASE + (cellPx - 1));
    }
    row += ' ';
    row += total;
    while (row.length() < lcd::COLS) row += ' ';
    return row;
}

void DisplayModule::writeRowIfChanged(uint8_t row, const String& text) {
    if (row >= ROWS_) return;
    String s = text;
    if (s.length() > lcd::COLS) s = s.substring(0, lcd::COLS);
    while (s.length() < lcd::COLS) s += ' ';
    // Byte-exact compare (NOT String ==, which uses strcmp and stops at any
    // embedded NUL / glyph code 0 — that would wrongly report "unchanged").
    const String& prev = _cache[row];
    if (prev.length() == s.length()) {
        bool same = true;
        for (uint8_t i = 0; i < lcd::COLS; ++i) {
            if (s[i] != prev[i]) { same = false; break; }
        }
        if (same) return;  // nothing to do -> keep the bus quiet
    }
    _cache[row] = s;
    _lcd.setCursor(0, row);
    for (uint8_t i = 0; i < lcd::COLS; ++i) _lcd.write(static_cast<uint8_t>(s[i]));
}

String DisplayModule::formatTime(long ms) {
    if (ms < 0) ms = 0;
    const long totalSec = ms / 1000;
    const long m = totalSec / 60;
    const long s = totalSec % 60;
    char buf[8];
    snprintf(buf, sizeof(buf), "%ld:%02ld", m, s);
    return String(buf);
}

// ===========================================================================
//  On-device settings menu + persisted preferences
// ===========================================================================
namespace {
constexpr int MENU_COUNT  = 9;
constexpr int ITEM_WIFI   = 6;
constexpr int ITEM_REBOOT = 7;
constexpr int ITEM_EXIT   = 8;
const char* const MENU_NAMES[MENU_COUNT] = {
    "Mode", "Bright", "Sens", "Bar Fall", "Scroll", "Lyrics",
    "WiFi Reset", "Reboot", "Exit"};
const char* const LMH[3] = {"Low", "Med", "High"};
const char* const SMF[3] = {"Slow", "Med", "Fast"};
}  // namespace

void DisplayModule::loadSettings() {
    _prefs.begin("miniplayer", /*readOnly=*/true);
    const uint8_t modeI = _prefs.getUChar("mode", 1);  // default Dancing
    _brightness  = constrain(static_cast<int>(_prefs.getUChar("bright", 8)), 1, 10);
    _sensitivity = constrain(static_cast<int>(_prefs.getUChar("sens", 1)), 0, 2);
    _fall        = constrain(static_cast<int>(_prefs.getUChar("fall", 1)), 0, 2);
    _scroll      = constrain(static_cast<int>(_prefs.getUChar("scroll", 1)), 0, 2);
    _lyricsOn    = _prefs.getBool("lyr", true);
    _prefs.end();
    _mode = (modeI == 0) ? Mode::NOW_PLAYING : Mode::DANCING;
}

void DisplayModule::saveSettings() {
    _prefs.begin("miniplayer", /*readOnly=*/false);
    _prefs.putUChar("mode", _mode == Mode::DANCING ? 1 : 0);
    _prefs.putUChar("bright", _brightness);
    _prefs.putUChar("sens", _sensitivity);
    _prefs.putUChar("fall", _fall);
    _prefs.putUChar("scroll", _scroll);
    _prefs.putBool("lyr", _lyricsOn);
    _prefs.end();
}

void DisplayModule::applySettings() {
    setBacklight(brightnessDuty());
}

uint8_t DisplayModule::brightnessDuty() const {
    const int d = _brightness * 25;  // 1..10 -> 25..250
    return d > 255 ? 255 : static_cast<uint8_t>(d);
}

float DisplayModule::fallSpeed() const {
    static const float f[3] = {0.8f, 1.4f, 2.4f};
    return f[_fall > 2 ? 1 : _fall];
}

uint16_t DisplayModule::scrollMs() const {
    static const uint16_t s[3] = {550, 350, 200};
    return s[_scroll > 2 ? 1 : _scroll];
}

float DisplayModule::sensGain() const {
    static const float g[3] = {0.7f, 1.0f, 1.5f};
    return g[_sensitivity > 2 ? 1 : _sensitivity];
}

void DisplayModule::openMenu() {
    _menuActive = true;
    _editing = false;
    _menuIndex = 0;
    _lcd.clear();
    invalidateCache();
}

void DisplayModule::menuNav(int delta) {
    if (!_menuActive) return;
    if (_editing) {
        switch (_menuIndex) {
            case 0: _mode = (_mode == Mode::DANCING) ? Mode::NOW_PLAYING : Mode::DANCING; break;
            case 1: _brightness  = constrain(_brightness + delta, 1, 10); applySettings(); break;
            case 2: _sensitivity = constrain(static_cast<int>(_sensitivity) + delta, 0, 2); break;
            case 3: _fall        = constrain(static_cast<int>(_fall) + delta, 0, 2); break;
            case 4: _scroll      = constrain(static_cast<int>(_scroll) + delta, 0, 2); break;
            case 5: _lyricsOn    = !_lyricsOn; break;
            default: break;
        }
    } else {
        _menuIndex = constrain(_menuIndex + delta, 0, MENU_COUNT - 1);
    }
}

void DisplayModule::menuAdjust(int delta) {
    if (!_menuActive) return;
    switch (_menuIndex) {
        case 0: _mode = (_mode == Mode::DANCING) ? Mode::NOW_PLAYING : Mode::DANCING; applySettings(); break;
        case 1: _brightness  = constrain(_brightness + delta, 1, 10); applySettings(); break;
        case 2: _sensitivity = constrain(static_cast<int>(_sensitivity) + delta, 0, 2); break;
        case 3: _fall        = constrain(static_cast<int>(_fall) + delta, 0, 2); break;
        case 4: _scroll      = constrain(static_cast<int>(_scroll) + delta, 0, 2); break;
        case 5: _lyricsOn    = !_lyricsOn; break;
        default: return;  // action item (WiFi reset / reboot / exit) has no value
    }
    saveSettings();
    invalidateCache();
}

void DisplayModule::menuSelect() {
    if (!_menuActive) return;
    switch (_menuIndex) {
        case ITEM_WIFI:   if (_onAction) _onAction("wifi");   return;
        case ITEM_REBOOT: if (_onAction) _onAction("reboot"); return;
        case ITEM_EXIT:   menuBack(); return;  // not editing here -> closes the menu
        default: break;
    }
    // Value item: click toggles edit mode; leaving edit persists.
    _editing = !_editing;
    if (!_editing) saveSettings();
}

void DisplayModule::menuBack() {
    if (!_menuActive) return;
    if (_editing) {       // back from editing keeps the value
        _editing = false;
        saveSettings();
        return;
    }
    // Close the menu: persist, apply, and repaint the active display mode.
    saveSettings();
    _menuActive = false;
    applySettings();
    programGlyphs(_mode);
    _lcd.clear();
    invalidateCache();
}

String DisplayModule::menuValue(int index) const {
    switch (index) {
        case 0: return _mode == Mode::DANCING ? String("Dancing") : String("NowPlay");
        case 1: return String(_brightness * 10) + "%";
        case 2: return String(LMH[_sensitivity]);
        case 3: return String(SMF[_fall]);
        case 4: return String(SMF[_scroll]);
        case 5: return _lyricsOn ? String("On") : String("Off");
        default: return String();  // action items
    }
}

void DisplayModule::renderMenu() {
    writeRowIfChanged(0, "==== SETTINGS ====");
    int start = constrain(_menuIndex - 1, 0, (MENU_COUNT - 3) > 0 ? MENU_COUNT - 3 : 0);
    for (int r = 0; r < 3; ++r) {
        const int idx = start + r;
        String line;
        if (idx < MENU_COUNT) {
            const bool sel = (idx == _menuIndex);
            line += sel ? (_editing ? '*' : '>') : ' ';
            line += MENU_NAMES[idx];
            const String v = menuValue(idx);
            if (v.length()) {
                line += ": ";
                if (sel && _editing) { line += '<'; line += v; line += '>'; }
                else                 { line += v; }
            }
        }
        writeRowIfChanged(1 + r, line);
    }
}
