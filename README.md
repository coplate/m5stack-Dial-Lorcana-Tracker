# Lorcana Lore Tracker for M5Stack Dial v1.1

Round-screen lore counter for Disney Lorcana. The screen is split: **opponent on top, you on the bottom**. The half you're adjusting is lit up.


Coded with the free version of claude, with my prompts in the claude-chat-history.md file.

## Controls

| Input | Action |
|---|---|
| Spin knob | Change the selected player's lore (0-99) |
| Click knob | Switch between you and your opponent |
| Hold knob (~0.5 s) | Undo the last lore change |
| Tap top / bottom half | Select that player |
| Tap centre pill (battery + ≡) | Open menu |

**Menu:** History, Undo, Restart (with confirmation), Settings, Power off.
**Settings** (tap a row to cycle it, saved to flash): brightness, dim timeout, spin-grouping pause, sound on/off, screen rotation (0 / 90 / 180 / 270, default 0), and the Encoder test.

Spinning is grouped: spin up three clicks, pause briefly, and it is logged as one `+3` entry. The pause length is adjustable. Net-zero spins (up then back down) log nothing.

Beeps: different pitch for "me" vs "opponent" when switching, a lower beep for undo, a tick on menu taps.

## What is (and isn't) recorded

Only **who gained or lost lore, how much, in what order, and their total afterwards**. No timestamps, no turn counter, no timers, no notes. History holds the most recent 300 entries and is **not** saved across power-off (settings are).

## Build and flash

1. Install [PlatformIO](https://platformio.org/) (VS Code extension or CLI).
2. Open this folder, then `pio run -t upload`.
3. If upload fails, hold the **G0** button on the Stamp-S3A, power the Dial, release G0, and retry.

## Things to tune on first run

- **Encoder sensitivity:** open **Menu > Settings > Encoder test**. It shows the cumulative raw count, the last 6 raw steps (what each detent actually sends), and "Points", which is what the game would have scored. Spin one detent at a time: if each click sends `+4`, counts-per-click should be 4; if it sends `+2`, use 2; if it sends a mix like `+1 +1 +2`, pick the total per detent. Use the **-** / **+** buttons to change the value and keep spinning until one click equals one point. Tap the big number to reset the counters. Click the knob to save and exit. The value persists across power-off. (`ENCODER_COUNTS_PER_CLICK` in `main.cpp` is only the default.) Uncomment `-DENCODER_DEBUG` in `platformio.ini` to also print raw counts over serial. Flip `ENCODER_REVERSE` if clockwise goes down.
- **Score text position:** adjust `SCORE_NUDGE` if the big numbers look off-centre in their half.
- **Battery thresholds:** `BAT_GREEN_MIN` (3.80 V) and `BAT_YELLOW_MIN` (3.55 V). LiPo voltage sags under load, so treat the colours as a rough guide.

## Battery indicator with a MAX17048 gauge (default)

The firmware reads cell voltage from a MAX17048 on **Port A** (red connector): `SDA = G13`, `SCL = G15`, address `0x36`. Wiring:

- Gauge `SDA` / `SCL` / `GND` to Port A's SDA / SCL / GND.
- The gauge's battery input goes **directly across the LiPo** (battery + and -, in parallel with the Dial's battery connector). It measures the cell itself, so don't power the cell *through* the gauge.
- Gauge power: the chip runs from the cell, but many breakouts have a separate `VIN`. I couldn't confirm the Port A 5 V pin is live on battery alone, so check on the bench with USB unplugged.

If the gauge isn't found, the pill shows a grey dot and `--.--V`. The gauge also reports state-of-charge (register `0x04`) if you ever want a percentage; the firmware currently shows voltage only, as you asked.

The sections below describe the ADC alternative (set `-DBAT_GAUGE_MAX17048=0` to use it).

## Battery indicator via ADC (alternative)

The Dial v1.1 has a LiPo connector and charger, and it needs GPIO46 held HIGH to stay on when running from battery (the firmware does this). I could not find a documented battery-voltage sense pin in M5Stack's docs, so `BAT_ADC_PIN` defaults to `-1` and the pill shows `--.--V` with a grey dot.

Two ways to get a real reading:

1. **Check the schematic** ([Sch_M5Dial.pdf](https://m5stack-doc.oss-cn-shenzhen.aliyuncs.com/499/Sch_M5Dial.pdf)) for a battery net going through a divider to a GPIO. If there is one, set `-DBAT_ADC_PIN=<gpio>` and `-DBAT_DIVIDER=<ratio>` in `platformio.ini`.
2. **Add your own divider:** two equal resistors (e.g. 100 kΩ + 100 kΩ) from battery + to GND, midpoint to Port B's `IN` pin (GPIO1). Then use `-DBAT_ADC_PIN=1 -DBAT_DIVIDER=2.0`. Calibrate against a multimeter if the number is slightly off.

## Power notes

- **Power off** (menu) drops GPIO46 to cut battery power; press the **WAKE** button to turn back on. On USB power the board can't cut its own power, so it tells you to unplug.
- The screen dims (not sleeps) after the timeout. The press or tap that wakes a dimmed screen is ignored so you don't change lore by accident; spinning the knob wakes it and counts.
