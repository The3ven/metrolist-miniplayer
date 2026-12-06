# Perfboard / Stripboard Layout (Metrolist Mini-Player)

Build on a 80×60 mm perfboard or stripboard. Use the pin map in `Config.h`.

## Component Placement (top view, not to scale)

```
+--------------------------------------------------------------+
|  [USB-C J1]   [ESP32-S3 DevKitC]          [LCD 20x4 J2]     |
|  5V in        GPIO1..10,11..15            16-pin header      |
|                                                               |
|  [C1 100uF]  [C2 100nF]  [R_BL 220R]     [CONTRAST POT]     |
|                                                               |
|  [Button Ladder]  [Encoder SW1]   [UART J3]                   |
+--------------------------------------------------------------+
```

## Wiring (perfboard)

### Power rails
- Top rail: 5 V (from USB-C or DevKit 5V pin) → LCD VDD (pin 2), LCD backlight anode (via R_BL), ESP32 5V/VIN.
- Middle rail: 3.3 V (from ESP32 3V3) → encoder VCC, button ladder top.
- Bottom rail: GND → LCD VSS (pin 1), R/W (pin 5), K (pin 16), ladder bottom, encoder GND.

### LCD (16-pin header, 4-bit mode)
- Pin 4 (RS)  → ESP32 GPIO 1
- Pin 6 (E)   → ESP32 GPIO 2
- Pin 11 (D4) → ESP32 GPIO 7
- Pin 12 (D5) → ESP32 GPIO 8
- Pin 13 (D6) → ESP32 GPIO 9
- Pin 14 (D7) → ESP32 GPIO 10
- Pin 15 (A)  → 220 Ω → ESP32 GPIO 11
- Pin 16 (K)  → GND
- Pin 3 (V0)  → wiper of 10 kΩ pot (ends to 5 V and GND)

### Button ladder (GPIO 12)
Wire a chain of resistors from 3.3 V to GND with switches tapping nodes.
Target ADC levels (idle ≈ 1023):

```
3.3V --[R1]--+--[R2]--+--[R3]--+--[R4]--+--[R5]--+-- GND
             |        |        |        |        |
            SW_PREV SW_VOL+  SW_VOL-  SW_NEXT  SW_MODE
             |        |        |        |        |
            GPIO12 (ADC)  <-- all switches connect here
```

Use resistor values that produce the measured levels (~490, ~655, ~740, ~800, ~830).
Start with 1 kΩ / 2.2 kΩ / 3.3 kΩ / 4.7 kΩ / 6.8 kΩ and tune with
`g_input.lastLadderRaw()`.

### Rotary encoder (EC11)
- CLK (A) → GPIO 13
- DT (B)  → GPIO 14
- SW      → GPIO 15 (active low, use internal pull-up or 10 kΩ to 3.3 V)
- VCC     → 3.3 V
- GND     → GND

### UART debug (optional)
- GND, TX0 (GPIO 43), RX0 (GPIO 44), 3.3 V → 4-pin header

## Assembly Order

1. Solder power rails and verify 5 V / 3.3 V with multimeter.
2. Solder ESP32-S3 DevKit and LCD header; power on, verify LCD shows blocks.
3. Solder button ladder; test ADC bands via serial monitor.
4. Solder encoder; test rotation and push.
5. Flash firmware: `pio run -t upload`.
6. Join `Metrolist-Display` AP on first boot, configure Wi-Fi.
7. Verify `http://metrolist.local` and WebSocket to app.

## Notes

- No PCB CAD tool is available in this environment, so this is a hand-wired
  build. For a fabricated PCB, import the netlist from `PCB_BUILD_GUIDE.md` §5
  into KiCad/EasyEDA and run DRC before ordering.
- Keep analog ladder traces short and away from LCD data lines.
- Add 100 nF decoupling caps within 5 mm of ESP32 3V3 and LCD VDD.
