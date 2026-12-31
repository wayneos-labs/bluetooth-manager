# bluetooth-manager

Interactive terminal Bluetooth manager for Ubuntu. Talks to BlueZ directly over D-Bus and automates the annoying parts of scanning, pairing, trusting and connecting.

## Features

- **Smart connect** (`Enter`): pair → trust → connect in one step. Scans first if the device isn't in range, pauses scanning while connecting, retries with backoff and explains failures.
- **Stale-bond repair**: on authentication failures the device is removed, rediscovered and paired again (also manual via `R`).
- **Favorites** (`f`): auto-reconnect on startup, after link loss and when the device comes into range.
- **Audio**: on connect, switches to the high-quality A2DP profile and makes the device the default output, moving running streams. `h` toggles A2DP ↔ headset (mic), `u` sets it as output.
- **Built-in pairing agent**: PIN, passkey and confirmation prompts appear in the UI.
- **Adapter control**: power (with rfkill unblock), discoverable, pairable, rename, power-cycle reset, multiple adapters.
- **Multiple adapters**: the list shows the devices of all adapters, each row tagged with its adapter (`hci1`), and scanning runs on every powered adapter. A device seen by several adapters has one row per adapter, and actions apply to the selected row. Pick one in the adapter menu (`a`) to show and scan only that one; "Show devices of all adapters" switches back. The header then reads "All adapters (3)" with how many are powered; power, rename and the other adapter actions apply to the adapter named in the adapter menu title.
- **Wii Remote**: the virtual pad (`w`) merges Remote and Nunchuk into one gamepad "Nintendo Wii Remote (virtual pad)" for games. The motion server (`e`) serves motion to emulators over the cemuhook/DSU protocol on UDP `127.0.0.1:26760` (yuzu family, Dolphin, Cemu, …): the Remote's accelerometer and MotionPlus gyro on slot 0, its Nunchuk on slot 1. The gyro offset recalibrates whenever the Remote lies still for a second. The Nunchuk has no gyro, so its pitch and roll rates are derived from its accelerometer (no yaw; shaking reads as a brief tilt). The details show the slots and whether an emulator is reading. Both work together.
- **Switch controllers** (Joy-Con L/R, Pro Controller): reconnect by pressing a button after they went to sleep (the app sends them what a Switch sends after every connection), battery level, and their colours read from the controller: body and buttons in the details, "Joy-Con Ⓛ" / "Joy-Con Ⓡ" / "Pro Controller Ⓟ" in the list, the side letter in the body colour. Colours and reconnecting need the hidraw rule under Notes.
- **Identify** (device menu): shows what a device most likely is and why, based on its name, class, appearance, services, manufacturer data, product ID and address block (systemd hardware database), plus the model it reports while connected. The model or name, without an owner prefix such as "Anna's", is looked up on the English Wikipedia; the address is never sent. "Search the web in the browser" opens a DuckDuckGo search for it. The Wikipedia lookup needs `curl`.
- **Detailed info**: RSSI with signal history, Tx power, battery, class, vendor, profiles/services, audio state.

## Install a release

Ubuntu 24.04: download the `.deb` from [Releases](https://github.com/wayneos-labs/bluetooth-manager/releases) and install it with apt, which also installs the required packages:

```sh
sudo apt install ./bluetooth-manager_*_amd64.deb
```

Each release also has a `.tar.gz` for `/usr/local` (`sudo tar -xzf bluetooth-manager-*-ubuntu24.04-amd64.tar.gz -C /usr/local`). It installs no dependencies.

## Requirements

Ubuntu 24.04 (or similar) with BlueZ 5.x and PipeWire (pipewire-pulse) or PulseAudio.

```sh
sudo apt install build-essential cmake pkg-config libglib2.0-dev libnotcurses-core-dev \
                 bluez curl pulseaudio-utils rfkill
```

`pulseaudio-utils` provides `pactl`, used for audio switching; it works with PipeWire too.

## Build & install

```sh
cmake -B build
cmake --build build
./build/bluetooth-manager          # run from the build directory
sudo cmake --install build         # installs to /usr/local (binary + app-drawer entry)
cmake --install build --prefix ~/.local   # or just for your user, no sudo
```

The Bluetooth service must be running: `sudo systemctl enable --now bluetooth`.

## Usage

```sh
bluetooth-manager
```

Use a terminal of at least 72×20 with UTF-8 and true color for the intended look.

| Key | Action |
|---|---|
| `↑`/`↓`, `j`/`k`, `PgUp`/`PgDn`, `g`/`G` | Move selection |
| `Enter` | Smart connect (menu if already connected) |
| `Space`/`m`/`→` | Device menu |
| `c` / `d` | Connect only / disconnect |
| `p` / `t` / `b` | Pair + trust / toggle trust / toggle block |
| `x` / `R` / `n` | Remove / re-pair / rename |
| `f` | Toggle favorite (auto-reconnect) |
| `h` / `u` | Toggle audio profile / use as audio output |
| `s` | Scan on/off |
| `w` / `e` | Wii virtual pad on/off / Wii motion server on/off |
| `a` / `o` | Adapter menu / settings |
| `Tab` / `/` / `Esc` | Cycle filter / search / clear search |
| `?` / `q` | Help / quit |

In menus: `↑`/`↓` select, `Enter` or `1`–`9` choose, `q`, `←` or `Backspace` cancel.

**Mouse**: click selects a device, double-click connects, right-click opens the device menu. The wheel moves through the device list, and scrolls the details and the event log when over them. Scrollbars on the right edge of list, details and log can be clicked and dragged. Footer shortcuts, the header (adapter, scan state) and the device-list title are clickable; clickable elements highlight on hover. In menus, hovering selects and clicking chooses; clicking outside closes. Use Shift+drag to select text.

### First pairing

Put the device into pairing mode, start scanning with `s`, select it and press `Enter`. If pairing keeps failing, press `R` and also clear the pairing memory on the device itself.

## Top-bar indicator (background mode)

```sh
bluetooth-manager --tray
```

or start **Bluetooth Manager** from the app drawer (installed as `share/applications/bluetooth-manager.desktop`). It runs in the background; the top-bar icon comes from the bundled GNOME Shell extension `bluetooth-manager@wayneos-labs.github.io`:

- **Left-click**: opens the terminal UI (gnome-terminal, or `x-terminal-emulator`); if it is open but behind other windows, brings it to the front; if it is already in front, closes it.
- **Right-click menu**: open the UI, connect/disconnect paired and favorite devices, toggle Bluetooth power and scanning, quit.
- **Icon**: Bluetooth symbol, grayed out while Bluetooth is off, with three dots while the terminal UI is open.
- Automation (auto-reconnect, audio switching, auto-trust) keeps running in the background. It pauses while the terminal UI is open so nothing happens twice.
- Starting it again (e.g. from the app drawer) just opens the terminal UI.
- While the terminal UI is closed, pairing requests started by a device go to GNOME's own pairing dialog.

The extension is installed with the program. Enable it once and reload GNOME Shell (X11: Alt+F2, `r`, Enter; Wayland: log out and in):

```sh
gnome-extensions enable bluetooth-manager@wayneos-labs.github.io
```

The extension finds the terminal window by its title ("Bluetooth Manager"), which the terminal UI sets on start.

The indicator and app icons in `data/icons` are based on `bluetooth-active-symbolic` and `bluetooth-acquiring-symbolic` from the Adwaita icon theme (GNOME Project, CC-BY-SA 3.0).

## Configuration

Settings (`o`) are saved to `~/.config/bluetooth-manager/config.ini`:

| Setting | Default |
|---|---|
| Auto power-on adapter (unblock rfkill) | on |
| Start scanning on launch | on |
| Auto-trust devices after pairing | on |
| Auto-reconnect favorites | on |
| Pause scanning while pairing/connecting | on |
| Auto re-pair on stale bond / auth failure | on |
| Auto-accept confirmation for my own pairings | on |
| Switch audio output to device on connect | on |
| Force A2DP profile on connect | on |
| Hide devices without a name | off |
| Merge Wii Remote + Nunchuk into a virtual pad | on |
| Wii motion for emulators (DSU, UDP 26760) | off |
| Scan transport (auto / BR/EDR / LE) | auto |

Favorites are stored in the same file under `[devices]`.

Events shown in the log pane are also written to `~/.local/state/bluetooth-manager/events.log` (rotated to `events.log.1` above 1 MiB).

## Notes

- While running, the app registers itself as the default BlueZ pairing agent until it quits.
- Devices sharing a name (e.g. two "Wireless Controller"s) are shown with the end of their address, like `Wireless Controller ·BB:0B`.
- Gamepads, keyboards and mice only count as connected once the kernel has registered them as input devices (`/sys/bus/hid`), not just when the radio link is up. After pairing they are connected right away, because the link drops within about 2 s otherwise and controllers such as the DualShock 4 then discard the new pairing.
- Renaming (`n`) sets the Bluetooth alias, which shows up in this app and in the Bluetooth settings. Other places such as Settings → Power use the kernel's device name, which is taken from the device's own name and can't be changed from here.
- Switch Joy-Cons connect like any gamepad, but emulators with their own Joy-Con driver (yuzu family, e.g. Lichii) also need their hidraw devices, which are root-only by default. The `steam-devices` rules cover only the Pro Controller. Give the logged-in user access with `/etc/udev/rules.d/60-nintendo-joycon.rules`:

  ```
  KERNEL=="hidraw*", ATTRS{idVendor}=="057e", ATTRS{idProduct}=="2006|2007|200e", MODE="0660", TAG+="uaccess"
  KERNEL=="hidraw*", KERNELS=="*057E:2006*", MODE="0660", TAG+="uaccess"
  KERNEL=="hidraw*", KERNELS=="*057E:2007*", MODE="0660", TAG+="uaccess"
  ```

  Then run `sudo udevadm control --reload && sudo udevadm trigger --subsystem-match=hidraw` (the first line covers USB and the charging grip, the others Bluetooth). The rule is also needed for reconnecting by button: after every connection the app sends the controller the same command a Switch does, without which a sleeping Joy-Con never reconnects and has to be paired again.
- Battery levels come from BlueZ, or, for devices that report only to the kernel (e.g. PlayStation and Switch controllers), from `/sys/class/power_supply`. Switch controllers report only levels, shown as 100/75/50/25/5 %.
- RSSI is only reported while scanning, so connected devices show no signal unless a scan is running.
- A single `Esc` press is only processed together with the next key (a notcurses 3.0.7 limitation); use `q` or `←` to close menus instantly.
