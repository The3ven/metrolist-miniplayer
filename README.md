# Metrolist Mini-Player (ESP32-S3 firmware)

A desk gadget that mirrors the song currently playing in the **Metrolist** Android
app on a **20×4 HD44780 character LCD**, serves a small **web portal** (the browser
fetches album art straight from the net), and sends **transport commands**
(next / prev / play-pause / volume) back to the app.

Framework: **Arduino** (arduino-esp32 **2.0.17**) via PlatformIO. Every source file
is Doxygen-documented.

---

## Why this design is efficient

The app pushes a now-playing snapshot **only when something changes** (track
switch, play/pause, seek) — never on a timer. Between pushes the ESP **interpolates
the playback position** from the last reported position + elapsed time, so the
progress bar ticks smoothly with **zero network traffic and zero phone CPU**. The
same idea runs in the browser portal.

Album art is never touched by the ESP: it only forwards the **thumbnail URL**, and
the browser's `<img>` loads it from the CDN.

```
 app  ──ws /app──▶ ESP   push now-playing JSON on change
 ESP  ──ws /app──▶ app   transport command JSON (from knobs/buttons)
 ESP  ──ws /ui ──▶ browser   snapshot broadcast  +  GET /  serves the portal
 browser ──Internet──▶ CDN   album-art <img>
```

---

## Wiring (ESP32-S3 · HD44780 20×4 · 4-bit parallel)

| LCD pin | Function | GPIO |
|---|---|---|
| RS | Register Select | 1 |
| E  | Enable | 2 |
| D4–D7 | Data bus (the "4 parallel wires") | 7, 8, 9, 10 |
| A (backlight) | PWM (LEDC ch0) | 11 |
| R/W, K, VSS | GND | — |
| VDD | 5V | — |

| Control | GPIO | Notes |
|---|---|---|
| Analog button ladder | 12 | 10-bit ADC; bands: PREV 200–400, NEXT 450–650, VOL+ 700–850, VOL− 900–1024 |
| Rotary encoder CLK / DT | 13 / 14 | volume |
| Encoder switch | 15 | play/pause |

> Pins live in [`src/Config.h`](src/Config.h) — edit there if you rewire. ADC band
> values are inherited from SpotifyDesk; print `g_input.lastLadderRaw()` to retune.

---

## Build / flash / monitor

```bash
pio run                 # compile
pio run -t upload       # flash over USB
pio device monitor      # 115200 baud (USB-CDC)
pio run -t upload --upload-port metrolist.local   # OTA after first flash
```

First boot has no Wi-Fi creds → it opens a setup AP **`Metrolist-Display`**; join it
and browse to `192.168.4.1` to pick your network. Afterwards the device is reachable
at **`http://metrolist.local`** (mDNS) and the portal is at `/`.

---

## WebSocket protocol (implement this on the app side)

Compact JSON keys keep each frame tiny. All messages are WebSocket **text** frames.

### App → ESP, endpoint `ws://metrolist.local/app`  (now-playing, on change only)

```json
{ "id":"dQw4...", "ti":"Song title", "ar":"Artist", "al":"Album",
  "du":214000, "po":48000, "pl":true, "th":"https://lh3.googleusercontent.com/..." }
```

| key | type | meaning |
|---|---|---|
| `id` | string | stable track id (videoId) |
| `ti` `ar` `al` | string | title / artist / album |
| `du` | int (ms) | total duration |
| `po` | int (ms) | position **at the moment you send** (ESP interpolates onward) |
| `pl` | bool | true = playing |
| `th` | string | album-art URL (rendered by the browser, not the ESP) |

Send one message **on each change**: track change, play/pause, and seek. You do
**not** need to send on a timer — the bar advances on its own. Omitted keys keep
their previous value.

### ESP → App, same `/app` socket  (transport commands)

```json
{ "t":"cmd", "a":"next" }
```
`a` ∈ `next` · `prev` · `playpause` · `volup` · `voldn`. Act on these in the player.

### Browser portal `ws://metrolist.local/ui`
Receives the same now-playing snapshot (with live interpolated `po`); sends
`{ "a":"next" }` which the ESP forwards to the app.

### REST fallbacks
- `GET /np` → current snapshot JSON
- `GET /cmd?a=next` → forwards a command to the app

---

## Suggested app-side implementation (Metrolist, Kotlin)

Metrolist already bundles OkHttp + an mDNS-free WebSocket client pattern (see the
Listen Together code). The smallest addition:

1. Resolve `metrolist.local` (Android `NsdManager`) or use a configured IP.
2. Open an OkHttp `WebSocket` to `ws://<esp>/app`.
3. From the player's media listeners, send the JSON above on track change /
   play-pause / seek.
4. On incoming `{"t":"cmd","a":...}`, call the matching player action
   (`seekToNext`, `seekToPrevious`, `togglePlayPause`, volume).

---

## File map

| File | Role |
|---|---|
| [`Config.h`](src/Config.h) | Pin map, geometry, ADC bands, network + UI tuning |
| [`NowPlaying.h`](src/NowPlaying.h) | Track model + local position interpolation |
| [`CustomLCD.{h,cpp}`](src/CustomLCD.cpp) | 4-bit HD44780 driver (RAM-mirrored) |
| [`DisplayModule.{h,cpp}`](src/DisplayModule.cpp) | Marquee, glyphs, progress bar, row-diff redraw |
| [`InputModule.{h,cpp}`](src/InputModule.cpp) | Debounced ladder + encoder + switch → events |
| [`NetworkModule.{h,cpp}`](src/NetworkModule.cpp) | Wi-Fi, mDNS, WebSocket bridge, OTA |
| [`WebPortal.h`](src/WebPortal.h) | Self-contained portal page (PROGMEM) |
| [`main.cpp`](src/main.cpp) | Wiring + dual-core split |
