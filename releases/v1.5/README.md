# SnapBack

**SnapBack** is a Nintendo Switch sysmodule that automatically reconnects your Bluetooth headphones (AirPods, Beats, and other BT audio devices) when you turn on your Switch. No more manually pairing every time.

---

## Features

- Reconnects your paired Bluetooth audio device on boot and every time you wake the console
- **Wake mode (default):** a few tries right after you turn the screen on, then it stops. No polling, no Bluetooth traffic in between
- Ignores background wakes (downloads, notifications) while the console sleeps: the screen stays off, so nothing happens
- Never blocks sleep, wake or shutdown: it does not register as a power module, so the console never waits for it
- Light on system services: reads your paired devices from the system settings and only opens the scarce Bluetooth manager (btm) for a moment, so it plays nicely with MissionControl and other sysmodules
- Optional polling mode if you want it to keep retrying while the screen is on
- Companion config app to select your device, switch mode and see live status

---

## Requirements

- Nintendo Switch running [Atmosphere](https://github.com/Atmosphere-NX/Atmosphere) CFW
- Bluetooth audio device paired to your Switch (AirPods, Beats, etc.)

---

## Installation

1. Download the latest release
2. Copy the contents to the root of your SD card — the folder structure is ready to drag and drop
3. Reboot your Switch

The sysmodule starts automatically on boot via `boot2.flag`.

---

## Configuration

Open the **SnapBack** app from the Homebrew Menu to configure:

- **Device** — select which paired Bluetooth device to reconnect
- **Mode** — wake (default) or polling
- **Polling interval** — seconds between tries, polling mode only

Settings are saved to `sdmc:/switch/snapback/config.ini` and applied within 15 seconds, without rebooting.

**Docked mode:** wake detection uses the handheld screen, so in docked mode SnapBack does not reconnect on wake.

---

## Config file

You can also edit `config.ini` manually:

```ini
# Bluetooth address of the device to reconnect (omit to try all paired audio devices)
address = AA:BB:CC:DD:EE:FF

# Device name (for reference only)
name = My AirPods

# wake (default): reconnect on boot and each wake, then stop
# polling: also retry every polling_interval seconds while the screen is on
mode = wake

# Seconds between tries, polling mode only
polling_interval = 12

# Delay on boot before the first attempt (seconds)
boot_delay = 18

# Tries after boot / each wake (0 = default, 3)
max_retries = 0
```

---

## Log

The sysmodule writes a log to `sdmc:/switch/snapback/log.txt`: every wake it detected, each connection try and its result. It can be read while the console is running (e.g. over FTP).

`sdmc:/switch/snapback/clock.txt` is written after the first sleep. SnapBack checks once whether the console's internal clock keeps counting while asleep: if it does (`tick`), it stops using the system time service for good; if not (`wall`), it keeps it. Delete the file to measure again.

---

## Uninstall / recovery

Delete `atmosphere/contents/420000000000000C/flags/boot2.flag` (or the whole `420000000000000C` folder) from the SD card and reboot.

---

## Credits

- **[masagrator](https://github.com/masagrator)**: review that led to v1.5, which reads the paired list from the system settings instead of btm, opens btm only briefly, and drops the time service when it isn't needed. See also their [BT_Audio-ovl](https://github.com/masagrator/BT_Audio-ovl).

---

## Contributing

Contributions are welcome via pull request. By submitting a PR you agree to license your contribution under the same terms as this project.

Please do not create competing forks intended for redistribution.

---

## License

[PolyForm Noncommercial License 1.0.0](LICENSE) — free for personal use, no commercial use permitted.