# EM7430 macOS Cellular

[中文](README.md) · English

A **user-space cellular driver stack** for the Sierra Wireless **EM7430** 4G LTE WWAN card on macOS (Hackintosh).

Built for the EM7430 inside a Fujitsu LIFEBOOK U9311 Hackintosh (macOS Sequoia + OpenCore), derived from
[StefanAlMare/macOS-Cellular-EM7455-MC7455](https://github.com/StefanAlMare/macOS-Cellular-EM7455-MC7455) (MIT).
It implements an MBIM/NCM data link, AT telemetry, a menu-bar toggle app, and **full SMS send/receive**.

> [!IMPORTANT]
> This is an **unofficial, pure user-space** implementation — not an Apple WWAN driver, and no
> CoreTelephony integration (that would require a NetworkExtension system extension with a paid
> Apple Developer signature). It restores usable cellular connectivity in the scenario where the
> modem is visible over USB but macOS cannot establish a cellular data link on its own.

---

## Features

| Module | Description |
|---|---|
| MBIM/NCM data engine | `src/mbim_lte.c`: talks directly to the modem via libusb, creates a utun interface after link-up, and installs routes and DNS |
| Signal / operator / PDP telemetry | `src/em7455_status.c` / `src/em7455_operator.c`: read-only queries over AT interface IF3 |
| Menu-bar app | A "signal bars" icon in the top-right; one-click connect/disconnect, shows operator, signal, APN, IP |
| Background resident helper | Root daemon, auto-starts on boot, monitors Wi-Fi/Ethernet and falls back to cellular |
| **SMS send/receive** | `src/em74xx_sms.c`: PDU/UCS-2 codec, read / reply / send / delete / export, local SMS store + system notifications |

### SMS capabilities (new in this project)

- **Read**: reads all messages from the SIM card, with correct UCS-2 decoding of Chinese;
- **Reply / send**: PDU mode (SMS-SUBMIT, DCS=UCS-2), supports Chinese text and destination numbers;
- **Local SMS store**: messages are persisted to a local JSON after being read, then the SIM slots are
  cleared (to sidestep the 50-message capacity limit); the inbox and export both read from the local store;
- **Background resident notifications**: polls every 8 seconds and raises a macOS system notification
  when a new message arrives;
- **Export**: one-click export to a `.txt` file from the SMS window.

---

## Hardware requirements

- A Fujitsu LIFEBOOK U9311 (or another laptop with a built-in Sierra Wireless EM7430);
- The card enumerates as USB `1199:9077` (DOCOMO PRI firmware `SWI9X30C_02.33.03.00`);
  the code adapts across multiple PIDs — other EM74xx PIDs (`9071`/`9079`/`901c`/`901d`/`9041`/`9042`)
  are also recognized;
- **WWAN must be enabled in the BIOS** (this decides whether the device is enumerated at all);
- An activated SIM card (tested with China Unicom / APN `3gnet`).

> This driver targets the EM74xx family. For native EM7455 / MC7455 support, use the upstream repository directly.

---

## Dependencies & build

### Dependencies

- macOS (developed and verified on Sequoia 15.x)
- Xcode Command Line Tools (`clang` / `swiftc`)
- a **static** `libusb-1.0` library

### Build steps

```bash
# 1. Prepare the static libusb (one-time)
mkdir -p /tmp/builddeps && cd /tmp/builddeps
curl -sSL -o l.tar.bz2 https://github.com/libusb/libusb/releases/download/v1.0.27/libusb-1.0.27.tar.bz2
tar xjf l.tar.bz2 && cd libusb-1.0.27
make clean 2>/dev/null || true
./configure --prefix=/tmp/builddeps/libusb-static \
    --disable-shared --enable-static CFLAGS="-arch x86_64 -O2"
make -j4 && make install

# 2. Build all targets (including the GUI) from the project root
./build.sh
# Build only the C engine/tools, skip the GUI:
./build.sh --no-gui
```

All artifacts land in `bin/` (engine, AT tools, SMS tool, menu-bar app). The binaries are **statically linked
against libusb** and can be placed directly into system directories.

### Install to the system

```bash
sudo -E ./install-gui.sh              # default routing mode keep (does not take over Wi-Fi)
sudo -E CELLULAR_ROUTE_MODE=override ./install-gui.sh   # cellular takes over the default route
sudo -E CELLULAR_ROUTE_MODE=standby  ./install-gui.sh   # standby: auto-takeover when Wi-Fi drops
```

Installed files:

| Path | Purpose |
|---|---|
| `/Applications/EM7430Cellular.app` | Menu-bar toggle app (user) |
| `/Library/PrivilegedHelperTools/local.em7430.mbim_lte` | Data engine (root) |
| `/Library/PrivilegedHelperTools/local.em7430.CellularHelper` | Resident helper (root, auto-start on boot) |
| `/Library/PrivilegedHelperTools/local.em7430.em74xx_*` | Status / operator / SMS AT tools |
| `/Library/Application Support/EM7430Cellular/` | State / command / log / SMS local-store directory |

Uninstall: `sudo -E ./install-gui.sh --uninstall` (does not touch ESP / OpenCore / system directories).

---

## Usage

1. Click the "signal bars" icon in the menu bar → **Connect cellular**;
2. Watch for the carrier-assigned IPv4 (`10.x.x.x`) to appear in the menu;
3. Verify connectivity: `ping -c 3 223.5.5.5` (under `keep` mode use `sudo ./verify.sh 223.5.5.5` to force cellular);
4. **SMS**: menu-bar icon → "SMS (Inbox)" opens a window to read / reply / send / delete / export;
   a system notification pops up when a new message arrives.

### Routing modes

| Mode | Behavior |
|---|---|
| `keep` (default) | Only configures IP; does not change the default route or publish system DNS; leaves Wi-Fi alone |
| `override` | Cellular takes over the default route and DNS |
| `standby` | Link stays resident; auto-takeover ~1–4 s after Wi-Fi drops |
| `net:CIDR` | Only route the specified network over cellular |

---

## Directory structure

```
├── build.sh              # build script (C engine + Swift GUI)
├── install-gui.sh        # install / uninstall to system directories
├── start.sh / verify.sh  # manual link-up / connectivity verification
├── diag.sh               # diagnostics script
├── src/
│   ├── mbim_lte.c        # MBIM/NCM data engine
│   ├── em7455_status.c   # signal / operator / PDP status
│   ├── em7455_operator.c # operator query
│   ├── em74xx_sms.c      # SMS read/send/delete
│   └── atport_lock.h     # cross-process flock serialization of the AT port
├── gui/src/
│   ├── CellularApp.swift # menu-bar app (with SMS window)
│   └── CellularHelper.swift # root resident helper
├── tests/                # unit tests (route-command assembly, etc.; no root needed)
├── patches/              # diffs against the upstream source
└── docs/                 # full implementation plan & driver feasibility analysis
```

---

## Known limitations & disclaimer

- **Not an Apple WWAN driver**: it will not appear in "System Settings › Network" (that requires a
  NetworkExtension system extension with a paid Apple signature).
- **Requires root**: creating utun / configuring the interface needs root privileges.
- **SMS notifications**: the app is ad-hoc signed (an LSUIElement menu-bar app); if native notification
  authorization is not persisted it falls back to an `osascript` notification channel.
- **Use at your own risk**: confirm that usage complies with local regulations and carrier terms; this
  project assumes no liability for any direct or indirect damage caused by using this software.

---

## License

[MIT License](LICENSE) · Copyright (c) 2026 Tengyu Lu (ppphp2218)

This project is derived from [macOS Cellular — EM7455 / MC7455](https://github.com/StefanAlMare/macOS-Cellular-EM7455-MC7455) (MIT).
See [CREDITS.md](CREDITS.md) for acknowledgements.