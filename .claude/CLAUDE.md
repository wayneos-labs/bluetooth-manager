# bluetooth-manager

TUI Bluetooth manager for Ubuntu. Goal: painless scan / pair / trust / connect, plus smart automation (auto-trust on pair, auto-reconnect, auto audio sink + A2DP↔HFP profile switching). Modern UI, rich device info, interactive menus.

## Stack
- C17, CMake (CLion project)
- BlueZ via D-Bus (`org.bluez`, GIO `GDBus`) — no `bluetoothctl` output parsing
- Pairing agent: own `org.bluez.Agent1` implementation
- Audio: PipeWire (`wpctl` / pactl-compatible)
- UI: notcurses (`libnotcurses-dev`)
- Event loop: GLib main loop

## Target system
Ubuntu 24.04, BlueZ 5.72, PipeWire 1.0.5

## Build
cmake -B build && cmake --build build
./build/bluetooth-manager            # TUI;  --tray for background indicator
cmake --install build --prefix ~/.local   # user install incl. .desktop

## Layout (src/)
- `bluez.c` D-Bus model (ObjectManager, cached props, async calls)
- `agent.c` Agent1 · `smart.c` automation (pair→trust→connect, retries, re-pair, auto-reconnect, audio)
- `tray.c` `--tray` background mode (indicator, pauses automation while TUI owns `…UI` bus name) · D-Bus iface `io.github.bluetooth_manager.Tray` used by `gnome-shell-extension/` (icon, left/right click) · `hci.c` link RSSI
- `identify.c` device menu "Identify": local evidence (hwdb, services, manufacturer data) + GATT Device Information + Wikipedia via curl
- Devices are identified by D-Bus path, not address: several adapters can list the same address
- `audio.c` pactl (LC_ALL=C) · `ui.c` notcurses rendering + modals · `main.c` keys, menus, agent prompts
- `gamepad.c` merges Wii Remote + Nunchuk into one uinput pad "Nintendo Wii Remote (virtual pad)" (grabs the originals; no motion: uinput has no uniq for SDL sensor pairing; forwards the grabbed Nunchuk's events to `dsu.c`)
- `dsu.c` cemuhook/DSU motion server for emulators on UDP 127.0.0.1:26760 (`wii_dsu`, key `e`): Remote accel + MotionPlus gyro (auto bias calibration) on one slot, Nunchuk on its own slot with pitch/roll derived from its accelerometer. Reads the kernel's hid-wiimote devices without grabbing; opening MotionPlus halves the Nunchuk rate
- `switchctl.c` Switch controllers (Joy-Con, Pro): body/button colours read once from SPI flash over hidraw; sends subcommand `08 00` after every connection like a Switch, else they never reconnect by button (both need the README udev rule)
- Config: `~/.config/bluetooth-manager/config.ini`
- Event log: `~/.local/state/bluetooth-manager/events.log` (check here when debugging user sessions)

## Notes
- notcurses 3.0.7: lone Esc is never delivered; it arrives as Alt+next key (split in `main.c`).
- New deps need approval.
- Real hardware needed for BT tests; keep D-Bus logic separable from UI.
