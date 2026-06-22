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
    if (raw < ladder::IDLE_BELOW)                              return ControlEvent::NONE;
    if (raw >= ladder::PREV_MIN  && raw <= ladder::PREV_MAX)   return ControlEvent::PREV;
    if (raw >= ladder::NEXT_MIN  && raw <= ladder::NEXT_MAX)   return ControlEvent::NEXT;
    if (raw >= ladder::VOLUP_MIN && raw <= ladder::VOLUP_MAX)  return ControlEvent::VOL_UP;
    if (raw >= ladder::VOLDN_MIN && raw <= ladder::VOLDN_MAX)  return ControlEvent::VOL_DOWN;
    return ControlEvent::NONE;  // in a gap between bands -> treat as nothing
}

void InputModule::pollLadder() {
    _lastLadderRaw = analogRead(pins::BUTTON_LADDER);
    const ControlEvent region = classifyLadder(_lastLadderRaw);
    const uint32_t now = millis();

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
