# uniCorne ZMK config

ZMK v0.3 config for uniCorne, a 42-key, 6-column Corne-style split on two
nice!nano v2. Left half is the central.

## Key press heatmap

The keyboard counts presses per physical key, keeps the counts in flash and
serves them over Bluetooth. Two host programs read them:

- [`keystats-cli/keystats.py`](keystats-cli/keystats.py): read, edit, reset,
  back up the counters. Protocol and details in
  [`keystats-cli/README.md`](keystats-cli/README.md).
- [`keystats-cli/corne-heatmap.py`](keystats-cli/corne-heatmap.py): a 3D
  heatmap popup with the battery of both halves, refreshed live while open.

![Heatmap](keystats-cli/img/heatmap.png)

Hover a key for its count, drag to turn the keyboard, double-click to turn it
back, Esc closes it.

![Heatmap, hovered key](keystats-cli/img/heatmap-hover.png)

```sh
keystats-cli/corne-heatmap.py            # live data from the keyboard
keystats-cli/corne-heatmap.py --demo     # sample data, no keyboard needed
```

It runs on the system Python, because it needs PyGObject with GTK 4. On sway
it floats itself under the bar. Colours come from the waybar theme if
`~/.config/waybar/current-theme.css` exists. While it is open it holds the key
stats service, so `keystats.py` cannot be used at the same time. The
screenshots use `--demo` data.

Firmware side: `CONFIG_ZMK_KEYSTATS=y` in `unicorne_left.conf`
(`src/key_stats.c`, `src/key_stats_ble.c`).

## LEDs

2 addressable LEDs per half, driven by [`src/led_fx.c`](src/led_fx.c) instead
of ZMK's RGB underglow. Raise layer, bottom row of the left half:

| Key | Action |
|---|---|
| MODE | solid orange → battery level → rainbow → breathing orange |
| BR- / BR+ | brightness −/+ 10 % |
| TOG | on / off |

- **Battery mode:** each half shows its own battery, red at ≤10 % to green at
  ≥90 %. The colour pulses below 15 %.
- **Rainbow:** all LEDs show the same colour.
- **In sync:**
  - The left half changes its LEDs only after the right half has received the
    change, so both switch together.
  - While lit, the split link runs without peripheral latency, so messages
    reach the right half in ~7.5 ms instead of up to ~230 ms.
  - Animations follow the left half's clock.
- **Idle:** only the left half decides, and both halves fade out together.
  Switched VCC is cut while the LEDs are dark.

Options: `CONFIG_ZMK_LED_FX_*` in the [`Kconfig`](Kconfig). The module must be
enabled on both halves.

## Building and flashing

GitHub Actions builds on every push. Download the archive to
`~/Downloads/firmware.zip`, double-tap reset on a nice!nano, then:

```sh
./upload_new_firmware.sh -l   # left
./upload_new_firmware.sh -r   # right
```

If the keymap was changed in ZMK Studio, the stored keymap overrides
`unicorne.keymap`. Use *Restore Stock Settings* to get the new LED keys.
