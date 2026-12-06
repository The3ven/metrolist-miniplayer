/**
 * @file  InputModule.cpp
 * @brief Implementation of the physical-control reader. See InputModule.h.
 */
#include "InputModule.h"
#include "Config.h"

namespace {
constexpr uint32_t LONG_PRESS_MS = 600;  ///< Hold the encoder switch this long for MODE_TOGGLE
}  // namespace

const char* controlEventToken(ControlEvent e) {
    switch (e) {
        case ControlEvent::NEXT:       return "next";
        case ControlEvent::PREV:       return "prev";
        case ControlEvent::PLAY_PAUSE: return "playpause";
        case ControlEvent::VOL_UP:     return "volup";
        case ControlEvent::VOL_DOWN:   return "voldn";
        default:                       return "";
    }
}

void InputModule::begin() {
    analogReadResolution(ladder::ADC_BITS);
    pinMode(pins::ENCODER_CLK, INPUT_PULLUP);
    pinMode(pins::ENCODER_DT, INPUT_PULLUP);
    pinMode(pins::ENCODER_SW, INPUT_PULLUP);
    _lastClk = digitalRead(pins::ENCODER_CLK);
    _lastSw  = digitalRead(pins::ENCODER_SW);
}

void InputModule::poll() {
    pollLadder();
    pollEncoder();
    pollSwitch();
}

ControlEvent InputModule::classifyLadder(int raw) const {
    if (raw >= ladder::IDLE_ABOVE)                             return ControlEvent::NONE;
    if (raw >= ladder::PREV_MIN  && raw <= ladder::PREV_MAX)   return ControlEvent::PREV;
    if (raw >= ladder::VOLUP_MIN && raw <= ladder::VOLUP_MAX)  return ControlEvent::VOL_UP;
    if (raw >= ladder::VOLDN_MIN && raw <= ladder::VOLDN_MAX)  return ControlEvent::VOL_DOWN;
    if (raw >= ladder::NEXT_MIN   && raw <= ladder::NEXT_MAX)   return ControlEvent::NEXT;
    if (raw >= ladder::SELECT_MIN && raw <= ladder::SELECT_MAX) return ControlEvent::SELECT;
    return ControlEvent::NONE;  // in a gap between bands -> treat as nothing
}

void InputModule::pollLadder() {
    _lastLadderRaw = analogRead(pins::BUTTON_LADDER);
    const int r = _lastLadderRaw;
    if (r >= 0 && r < 1024) {
        if ((uint32_t)r < (uint32_t)_winMin) _winMin = r;
        if (r > _winMax) _winMax = r;
        _winCount++;
    }
    const ControlEvent region = classifyLadder(_lastLadderRaw);
    const uint32_t now = millis();

    // If we were holding NEXT/PREV and the level moved off that band, finish the
    // press now: a short press is a track skip, a hold already sent a seek.
    if (_holdRegion != ControlEvent::NONE && region != _holdRegion) {
        if ((_holdRegion == ControlEvent::NEXT || _holdRegion == ControlEvent::PREV) &&
            !_holdFired) {
            fire(_holdRegion == ControlEvent::NEXT ? ControlEvent::NEXT
                                                   : ControlEvent::PREV);
        }
        _holdRegion = ControlEvent::NONE;
        _holdFired  = false;
    }

    // The MODE/SELECT button is dispatched on RELEASE so a tap and a hold can be
    // told apart: tap = SELECT (open menu / choose item), hold = MODE_TOGGLE
    // (close/back out). While it is held, do not run the generic dispatcher.
    if (region == ControlEvent::SELECT) {
        if (_ladderStable != ControlEvent::SELECT) {
            _ladderStable = ControlEvent::SELECT;
            _ladderSince  = now;
            _selectDown   = true;
            _selectAt     = now;
        }
        return;
    }
    if (_selectDown) {  // released (or moved off the MODE band)
        _selectDown = false;
        const uint32_t held = now - _selectAt;
        fire(held >= LONG_PRESS_MS ? ControlEvent::MODE_TOGGLE : ControlEvent::SELECT);
    }

    // NEXT/PREV: short press = track skip (on release), long press = seek.
    // A quick tap (< LONG_PRESS_MS) skips a track when released; holding past the
    // delay starts seeking and then repeats the step every SEEK_REPEAT_MS until
    // the button is released, so a long hold scrubs continuously.
    if (region == ControlEvent::NEXT || region == ControlEvent::PREV) {
        if (_holdRegion != region) {
            _holdRegion     = region;
            _holdAt         = now;
            _holdLastFireAt = 0;
            _holdFired      = false;
            _ladderStable   = region;   // keep the generic dispatcher out of this press
            _ladderSince    = now;
            _ladderFired    = region;
        }
        const ControlEvent seekEvent = (region == ControlEvent::NEXT)
                                           ? ControlEvent::SEEK_FWD
                                           : ControlEvent::SEEK_BACK;
        if (!_holdFired) {
            // Delay: only become a seek once the button is held long enough.
            if (now - _holdAt >= LONG_PRESS_MS) {
                _holdFired      = true;
                _holdLastFireAt = now;
                fire(seekEvent);
            }
        } else if (now - _holdLastFireAt >= ladder::SEEK_REPEAT_MS) {
            // Still held: keep stepping until release.
            _holdLastFireAt = now;
            fire(seekEvent);
        }
        return;
    }

    // VOL UP/DOWN: step once immediately, then keep repeating while held so a
    // long press ramps the volume until release.
    if (region == ControlEvent::VOL_UP || region == ControlEvent::VOL_DOWN) {
        if (_holdRegion != region) {
            _holdRegion     = region;
            _holdAt         = now;
            _holdLastFireAt = now;
            _holdFired      = false;
            _ladderStable   = region;
            _ladderSince    = now;
            _ladderFired    = region;
            fire(region);   // first step right away
        } else if (now - _holdLastFireAt >= ladder::VOL_REPEAT_MS) {
            _holdLastFireAt = now;
            fire(region);   // continue while held
        }
        return;
    }

    // Reset the debounce window whenever the classified region changes.
    if (region != _ladderStable) {
        _ladderStable = region;
        _ladderSince  = now;
    }

    // Fire once when a (non-idle) region has been stable long enough and has not
    // already been dispatched. Releasing to NONE re-arms the next press.
    if (now - _ladderSince >= ladder::DEBOUNCE_MS) {
        if (region == ControlEvent::NONE) {
            _ladderFired = ControlEvent::NONE;  // re-arm
        } else if (region != _ladderFired) {
            _ladderFired = region;
            fire(region);
        }
    }
}

void InputModule::pollEncoder() {
    // Standard quadrature decode: on a falling edge of CLK, DT level selects the
    // rotation direction. One event per detent.
    const int clk = digitalRead(pins::ENCODER_CLK);
    if (clk != _lastClk && clk == LOW) {
        const int dt = digitalRead(pins::ENCODER_DT);
        fire(dt != clk ? ControlEvent::VOL_UP : ControlEvent::VOL_DOWN);
    }
    _lastClk = clk;
}

void InputModule::pollSwitch() {
    const int sw = digitalRead(pins::ENCODER_SW);  // active-low (INPUT_PULLUP)
    const uint32_t now = millis();
    if (sw != _lastSw) {            // edge -> restart the debounce window
        _lastSw = sw;
        _swChangedAt = now;
        return;
    }
    if (now - _swChangedAt < 30) return;  // wait for the level to settle

    // Debounced level: classify the press by how long it was held. A long hold
    // cycles the display mode locally; a short tap toggles play/pause.
    if (sw == LOW && !_swDown) {
        _swDown = true;
        _swPressedAt = now;
    } else if (sw == HIGH && _swDown) {
        _swDown = false;
        const uint32_t held = now - _swPressedAt;
        fire(held >= LONG_PRESS_MS ? ControlEvent::MODE_TOGGLE : ControlEvent::PLAY_PAUSE);
    }
}
