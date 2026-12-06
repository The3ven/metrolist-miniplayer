# Metrolist Mini-Player — PCB Build Guide

This document describes how to fabricate and assemble a PCB for the Metrolist
Mini-Player (ESP32-S3 + 20×4 HD44780 LCD + button ladder + rotary encoder).
No PCB tool is installed in this environment, so fabrication-ready Gerbers are not
included; use this guide with KiCad/LibrePCB to lay out the board, or build on
perfboard/stripboard using the wiring below.

## 1. Bill of Materials (BOM)

| Ref | Part | Value / Spec | Qty | Notes |
|---|---|---|---|---|
| U1 | ESP32-S3 DevKitC-1 (or module) | ESP32-S3-WROOM-1 | 1 | 3.3 V logic, USB-C |
| U2 | HD44780 LCD | 20×4, 5 V, LED backlight | 1 | Standard 16-pin header |
| J1 | USB-C | 5 V power input | 1 | Or reuse DevKit USB |
| R1–R? | Button-ladder resistors | see §3 | 5 | 1% metal film |
| R_BL | Backlight current limit | 220 Ω | 1 | LED backlight anode |
| R_PU | Encoder switch pull-up | 10 kΩ | 1 | (or use internal) |
| C1 | Bulk cap | 100 µF / 10 V | 1 | 5 V rail |
| C2 | Decoupling | 100 nF | 2 | Near ESP32 + LCD VDD |
| SW1 | Rotary encoder | EC11, with push switch | 1 | 20 detents |
| J2 | LCD header | 16-pin 2.54 mm | 1 | |
| J3 | Programming/UART | 4-pin (GND, TX, RX, 3V3) | 1 | optional |
| Enclosure | | | 1 | 3D-printed / off-shelf |

## 2. Pin Map (from Config.h)

### LCD (HD44780, 4-bit parallel)

| LCD pin | Signal | ESP32-S3 GPIO |
|---|---|---|
| 1 VSS | GND | GND |
| 2 VDD | 5 V | 5 V |
| 3 V0 (contrast) | wiper | 10 kΩ pot between 5 V and GND |
| 4 RS | Register Select | GPIO 1 |
| 5 R/W | Write | GND (write-only) |
| 6 E | Enable | GPIO 2 |
| 7–10 D0–D3 | — | NC (4-bit mode) |
| 11 D4 | Data | GPIO 7 |
| 12 D5 | Data | GPIO 8 |
| 13 D6 | Data | GPIO 9 |
| 14 D7 | Data | GPIO 10 |
| 15 A (backlight +) | PWM | GPIO 11 via 220 Ω |
| 16 K (backlight –) | GND | GND |

### Inputs

| Signal | ESP32-S3 GPIO | Notes |
|---|---|---|
| Analog button ladder | GPIO 12 (ADC) | idle-high, bands in Config.h |
| Rotary encoder CLK (A) | GPIO 13 | |
| Rotary encoder DT (B) | GPIO 14 | |
| Rotary encoder SW | GPIO 15 | active low, internal pull-up |

## 3. Button Ladder (analog, idle-high)

Resistor ladder on GPIO 12. With no button pressed ADC ≈ 1023; each button pulls
the bus down to a distinct level.

| Button | ADC band | Approx level |
|---|---|---|
| PREV | 300–573 | ~490 |
| VOL+ | 574–697 | ~655 |
| VOL– | 698–770 | ~740 |
| NEXT | 771–815 | ~800 |
| MODE/SELECT | 816–880 | ~830 |
| (idle) | ≥ 900 | ~1023 |

Wire a string of resistors from 3.3 V to GPIO 12 with switches tapping intermediate
nodes (standard R-2R-ish ladder). Tune with `g_input.lastLadderRaw()`.

## 4. Power

- 5 V in (USB-C or barrel) → LCD VDD (pin 2) and backlight anode (via 220 Ω).
- 3.3 V from ESP32 regulator → encoder, ladder top rail, logic.
- Common GND across all.

## 5. Schematic Netlist (text)

```
U1 (ESP32-S3) pin mapping:
  GPIO1  -> LCD RS
  GPIO2  -> LCD E
  GPIO7  -> LCD D4
  GPIO8  -> LCD D5
  GPIO9  -> LCD D6
  GPIO10 -> LCD D7
  GPIO11 -> LCD A (via R_BL 220R)
  GPIO12 -> Button ladder (ADC)
  GPIO13 -> Encoder CLK
  GPIO14 -> Encoder DT
  GPIO15 -> Encoder SW (pull-up 10k to 3V3)
  GND    -> LCD VSS, R/W, K, ladder bottom
  3V3    -> Encoder VCC, ladder top
  5V     -> LCD VDD
  USB    -> 5 V input
```

## 6. Layout / Fabrication Notes

- Keep the LCD connector on one edge for mechanical mounting.
- Place decoupling caps (100 nF) within 5 mm of U1 3V3 and LCD VDD.
- Route the analog ladder trace away from the LCD data bus to avoid ADC noise.
- Add a 4-pin UART header (GND, TX0, RX0, 3V3) for debugging/flashing.
- Mounting holes: 4 × M3 at corners, 3.2 mm drill.
- Board size suggestion: 80 × 60 mm (fits behind a 20×4 LCD).

## 7. Assembly Checklist

1. Solder ESP32-S3 module and USB-C first; verify 3.3 V and 5 V rails.
2. Solder LCD header and contrast pot; verify LCD shows blocks on power.
3. Solder button ladder and encoder; test ADC bands via serial.
4. Flash firmware: `pio run -t upload`.
5. Join `Metrolist-Display` AP on first boot, configure Wi-Fi.
6. Verify `http://metrolist.local` portal and WebSocket to app.

## 8. What I Cannot Generate Here

- Gerber/Excellon/STEP files require a PCB CAD tool (KiCad, LibrePCB). None is
  installed in this environment. Install KiCad and recreate the netlist above, or
  use the wiring to build on perfboard/stripboard.

If you install KiCad (flatpak: `org.kicad.KiCad`), I can help generate a
minimal `.kicad_pro` / `.kicad_sch` / `.kicad_pcb` project text by hand.
