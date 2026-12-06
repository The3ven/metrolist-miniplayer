/**
 * @file    InputModule.h
 * @brief   Reads the physical controls (analog button ladder, rotary encoder,
 *          encoder push-switch) and emits debounced, high-level control events.
 *
 * The module is transport-agnostic: it only decides "the user wants NEXT" and
 * hands that to a callback. NetworkModule turns it into a command for the app.
 */
#ifndef INPUT_MODULE_H
#define INPUT_MODULE_H

#include <Arduino.h>
#include <functional>

/**
 * @enum ControlEvent
 * @brief High-level user intents produced by the input hardware.
 */
enum class ControlEvent {
    NONE,        ///< No event
    NEXT,        ///< Skip to next track
    PREV,        ///< Skip to previous track
    PLAY_PAUSE,  ///< Toggle play/pause (encoder switch short press)
    VOL_UP,      ///< Increase volume
    VOL_DOWN,    ///< Decrease volume
    MODE_TOGGLE, ///< Cycle the LCD display mode (encoder switch / MODE hold); handled locally
    SELECT,      ///< MODE ladder button short press (open menu / select item); handled locally
    SEEK_FWD,    ///< NEXT held: seek forward by ladder::SEEK_STEP_MS
    SEEK_BACK    ///< PREV held: seek backward by ladder::SEEK_STEP_MS
};

/**
 * @brief Map a ControlEvent to the wire token sent to the app.
 * @param e Event.
 * @return Lowercase action string ("next", "prev", ...), or "" for NONE.
 */
const char* controlEventToken(ControlEvent e);

/**
 * @class InputModule
 * @brief Polls the controls and fires a callback on each debounced event.
 */
class InputModule {
public:
    /// Callback signature invoked once per discrete control event.
    using Handler = std::function<void(ControlEvent)>;

    /** @brief Configure GPIO modes and ADC resolution. */
    void begin();

    /**
     * @brief Register the event sink.
     * @param h Callback invoked from @ref poll().
     */
    void setHandler(Handler h) { _handler = h; }

    /**
     * @brief Sample all inputs and dispatch any events. Call frequently (~50 Hz+).
     *
     * Non-blocking; performs its own debouncing using millis() timestamps.
     */
    void poll();

    /**
     * @brief Last raw ADC value read from the ladder (for threshold calibration).
     * @return 0..1023 sample.
     */
    int lastLadderRaw() const { return _lastLadderRaw; }

    /** @brief Calibration window: min/max/count of raw readings since reset. */
    int      windowMin()   const { return _winMin; }
    int      windowMax()   const { return _winMax; }
    uint32_t windowCount() const { return _winCount; }
    void resetWindow() { _winMin = 1023; _winMax = 0; _winCount = 0; }

private:
    Handler  _handler = nullptr;

    // --- Analog ladder state ---
    volatile int      _lastLadderRaw = 0;
    volatile int      _winMin        = 1023;
    volatile int      _winMax        = 0;
    volatile uint32_t _winCount      = 0;
    ControlEvent _ladderStable = ControlEvent::NONE;  ///< Region currently stable
    ControlEvent _ladderFired  = ControlEvent::NONE;  ///< Region already dispatched
    uint32_t _ladderSince      = 0;                   ///< When _ladderStable began
    bool     _selectDown       = false;  ///< MODE button currently held
    uint32_t _selectAt         = 0;     ///< When the MODE press started
    ControlEvent _holdRegion   = ControlEvent::NONE;  ///< NEXT/PREV currently held
    uint32_t _holdAt           = 0;     ///< When the NEXT/PREV press started
    uint32_t _holdLastFireAt   = 0;     ///< When the last seek step fired
    bool     _holdFired        = false;  ///< Long-press seek already dispatched

    // --- Encoder state ---
    int      _lastClk = HIGH;

    // --- Switch state (short press = play/pause, long press = mode toggle) ---
    int      _lastSw      = HIGH;
    uint32_t _swChangedAt = 0;
    bool     _swDown      = false;  ///< True while the switch is held (debounced)
    uint32_t _swPressedAt = 0;      ///< millis() when the current press began

    /**
     * @brief Classify a raw ladder reading into an event.
     * @param raw 0..1023 ADC value.
     * @return The matching event, or NONE if idle/unrecognised.
     */
    ControlEvent classifyLadder(int raw) const;

    /** @brief Service the analog button ladder. */
    void pollLadder();
    /** @brief Service the quadrature rotary encoder. */
    void pollEncoder();
    /** @brief Service the encoder push-switch. */
    void pollSwitch();

    /** @brief Dispatch one event to the handler if set. */
    void fire(ControlEvent e) { if (_handler && e != ControlEvent::NONE) _handler(e); }
};

#endif  // INPUT_MODULE_H
