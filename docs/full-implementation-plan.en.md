# EM7430 Cellular Networking — Full Implementation Plan (U9311 Hackintosh)

> English · [中文](完整实施方案.md)

> **Status: plan finalized, configuration and driver fully written and verified up to the last step.**
> **No changes made to the system, ESP, or OpenCore. All root-required steps are left for you to confirm.**
>
> Environment: macOS 15.8.2 Sequoia · OpenCore · MacBookPro15,4 · LIFEBOOK U9311
> Modem: Sierra Wireless EM7430 · firmware SWI9X30C_02.33.03.00 · PRI GENERIC_002.072_001 (Customer: Fujitsu)
> SIM: China Unicom (PLMN 46001, IMSI `<REDACTED-IMSI>`, APN `3gnet`)

---

## 1. Conclusion: it works, verified up to the final step

**Enabling WWAN in the BIOS was the decisive step.** The earlier "device not found" was caused by the BIOS being
disabled, not by the DSDT whitelist my previous report had inferred. The moment the modem powered on, the whole
chain came alive.

**Verified so far:** MBIM negotiation succeeded → the carrier assigned a real IP → only the root-run utun
creation remained.

Actual output from a non-root trial run of `mbim_lte`:

```
[open] opened Sierra device 1199:9077
*** MBIM OPEN OK ***
Register state: 3 (HOME)
Packet service: 2 (ATTACHED)
Downlink : 300000000 bit/s      Uplink: 50000000 bit/s

*** BEARER ACTIVATED ***          ← bearer activation succeeded
===== NEGOTIATED IP SETTINGS =====
IPv4       : 10.215.82.109/30     ← real IP assigned by China Unicom
Gateway    : 10.215.82.110
DNS 1      : 61.156.60.66         ← China Unicom DNS
DNS 2      : 61.179.49.66
IPv4 MTU   : 1500

connect utun: Operation not permitted   ← the only failure point: merely lacking root
```

The program then **cleanly Deactivated + Closed, with zero residue** (verified: utun still 0-3, default route still
Wi-Fi en1, system DNS unchanged).

**The only remaining blocker is `sudo`** — in this session sudo was blocked by process policy (exec-level
`operation not permitted`, not a password problem), so the final step must be executed by you.

---

## 2. Complete detection results

### 2.1 Modem state (AT interface IF3, measured)

| Item | Value | Notes |
|---|---|---|
| USB identity | `1199:9077` | Location ID `0x14400000`, USB 3.1 bus |
| Serial | `<REDACTED-SN>` | |
| Model / firmware | EM7430 / `SWI9X30C_02.33.03.00` | active FW slot 3 |
| IMEI | `<REDACTED-IMEI>` | |
| **PRI** | **Customer: Fujitsu / Carrier: GENERIC** | `GENERIC_002.072_001` |
| SIM | `+CPIN: READY` | recognized |
| IMSI | `<REDACTED-IMSI>` | China Unicom |
| Registration | `+CEREG: 0,1` (LTE home network) | MBIM side `Register state: 3 (HOME)` |
| Operator | `+COPS: 0,2,"46001",7` | 46001=Unicom, 7=LTE |
| Signal | CSQ 28-29 → **-55 ~ -57 dBm, BARS 4/5** | good signal |
| Band | `AT!BAND?` = All bands; measured LTE **B8** | |
| PDP | `+CGACT: 1,1` active, APN `3gnet` | `+CGCONTRDP` already returned an address |
| Function | `+CFUN: 1`, `!PCINFO: State: Online` | no W_DISABLE / BIOS suppression |

### 2.2 USB interface layout (compared item-by-item with the upstream-verified layout)

| Interface | This machine (measured) | macOS-Cellular verified value | Match |
|---|---|---|---|
| IF 0 | class ff/ff/ff, bulk IN 81 OUT 01 | (DM/DIAG, unused) | — |
| IF 2 | class ff/00/00, IN 82 OUT 02, INT | NMEA (GPS only, **does not respond to AT**) | ✅ |
| **IF 3** | class ff/00/00, **IN 84 OUT 03**, INT | **AT: IF3, OUT 0x03, IN 0x84** | ✅ **exact match** |
| **IF 12** | class **02/0e**, INT IN **87** | **MBIM control: IF12, EP_INT 0x87** | ✅ **exact match** |
| **IF 13** | class 0a, alt1 bulk **IN 86 OUT 04** | **MBIM data: IF13, OUT 0x04, IN 0x86** | ✅ **exact match** |

**This is the key finding**: the interface layout that the upstream hardware-validated on Dell DW5811e / MC7455 is
**byte-for-byte identical** on this EM7430 — the only difference is the PID (`9071` vs `9077`).

### 2.3 macOS driver-stack audit

| Driver | Present | Match condition | Does the current composition match? |
|---|---|---|---|
| `AppleUSBECM.kext` | ✅ (`LSMinimumSystemVersion=15.8`, this machine 15.8.2 satisfies) | class 2 **subclass 6** | ❌ this machine's IF12 is subclass **14** |
| `AppleUSBNCM.kext` | ✅ | class 2 **subclass 13** | ❌ no match |
| **MBIM driver** | **❌ not present anywhere on the system** (traversed all kext/dext, no `bInterfaceSubClass = 14`) | — | ❌ **macOS has no MBIM driver at all** |

→ All 5 interfaces are currently **idle** (`ioreg` confirms no driver claim), `ifconfig -l` shows no cellular interface.

### 2.4 System environment

| Item | Value |
|---|---|
| SIP | Custom Configuration: **Filesystem Protections disabled**, Kext Signing disabled (normal for Hackintosh) |
| Current default route | `default 192.168.1.1 en1` (Wi-Fi), IP 192.168.1.211 |
| utun | existing utun0-3 (system-provided) |
| Network service order | PCI Serial Adapter(22) / Ethernet en0 / Wi-Fi en1 |
| ESP | currently **not mounted**, this plan **does not need it at all** |

---

## 3. Chosen route: why we ended up with user-space MBIM

| Route | Conclusion |
|---|---|
| ❌ Legacy_Sierra_QMI.kext | **Dead**. macOS 11+ removed the whole WWAN/PPP cellular stack (no `.ccl`, no `Modem Scripts`, no AppleWWAN), so the injected script is consumed by nothing |
| ❌ **Native AppleUSBECM (last night's first choice)** | **Abandoned**. It requires `AT!USBCOMP=1,1,8000D` to switch to the ECM composition, but on this machine `AT!USBCOMP` returns ERROR in **every form** (including `AT!USBCOMP?` / `AT!USBCOMP=?`), so the composition is locked by firmware and cannot be switched |
| ✅ **User-space MBIM (macOS-Cellular)** | **Optimal**. The current composition already is MBIM, and an IP was already obtained in testing. No composition switch, no kext, no ESP changes |

### Key correction: the locked composition actually removes the biggest risk

Last night I listed "composition switch could soft-brick, and there is no Windows recovery environment" as the
biggest risk. Now the situation is reversed:

- The **factory composition is already the AT + MBIM layout** the upstream expects, so no switch is needed;
- `AT!USBCOMP` returning ERROR means **this firmware cannot change the composition** — which means it **cannot be
  bricked by changing it**;
- Therefore: **soft-brick risk is zero; no Windows PE recovery environment needed.**

Last night's `SSDT-WWAN.aml` (the GPIO power-on patch) is **also no longer needed** — the BIOS switch already
solved the power-on problem. That draft is kept in `em74xx-tools/drafts/` for the record only — **do not deploy it**
(RP03 was an inferred value, and it is now meaningless).

---

## 4. Deliverables

All located under `/path/to/em7430-macos-cellular/`:

```
em7430-solution/
├── build.sh                      build script (6 targets, static linking, no system-directory writes)
├── start.sh                      foreground start (clean stop with Ctrl-C)
├── verify.sh                     ★ connectivity verification (adds a single /32 route, leaves Wi-Fi alone)
├── install-gui.sh                ★ GUI installer (menu-bar app + helper + auto-start, --uninstall supported)
├── local.em7430.cellular.plist   auto-start template (plutil-validated, not installed)
├── src/                          patched C sources
├── gui/src/                      menu-bar app + root helper Swift sources
│   ├── CellularApp.swift         localized menu-bar toggle (connect/disconnect/signal/operator/IPv4)
│   └── CellularHelper.swift      root resident helper (file-command protocol + state.json)
├── patches/                      real diffs against upstream (reviewable line-by-line)
├── bin/                          build artifacts (static-linked + ad-hoc signed)
│   ├── mbim_lte                  main driver engine (172 KB, zero dylib deps)
│   ├── em74xx_status             AT read-only status
│   ├── em74xx_operator           AT read-only operator
│   ├── route_cmd_test            route-command unit test
│   ├── CellularHelper            root helper (for LaunchDaemon)
│   └── Cellular                  menu-bar app (for LaunchAgent)
├── tests/route_cmd_test.c        37-assertion unit-test source (incl. standby)
└── logs/
```

Diagnostic tools (read-only) are in `em74xx-tools/`: `em74xx_scan`, `em74xx_atprobe`, `em74xx_atcmd`,
`em74xx_mbimprobe`.

---

## 5. What I changed (6 patches, all compile-verified)

### Patch #1 — PID adaptation (`mbim_lte.c`)
Upstream hard-codes `libusb_open_device_with_vid_pid(ctx, 0x1199, 0x9071)`; this machine is `9077`, so it failed to
open. Changed to `open_sierra_mbim()`: enumerate by VID `0x1199` → verify IF12 is CDC Comm (class 0x02) → skip boot
mode (9070/9078) → open. **No hard-coded PID**, so a future card swap needs no code change. `CELLULAR_PID` override
supported.

### Patch #2 — controllable routing policy (`mbim_lte.c`)
Upstream unconditionally runs `route add 0.0.0.0/1` + `128.0.0.0/1`, which **steals your active Wi-Fi default route**.
Changed to be controlled by `CELLULAR_ROUTE_MODE`:

| Value | Behavior |
|---|---|
| `keep` (**default**) | only configures IP, **does not touch the routing table at all** |
| `override` | original upstream behavior, cellular takes over the default route |
| `standby` (**patch #13**) | hot standby: link stays resident, dynamically takes over/yields via a Wi-Fi state control file (millisecond-level switch) |
| `net:A,B` | only add routes for the specified networks |
| `none` | no routes |

### Patch #3 — status tool PID adaptation (`em7455_status.c` / `em7455_operator.c`)
Removed the `9071` hard-code: now tries a list of known identities (including `9077`) then falls back to VID
enumeration. **Verified effective**: `em74xx_status` reads `CSQ=29 / DBM=-55 / BARS=4` on `9077`.

### Patch #3b — operator-name PLMN fallback (`em7455_status.c` / `em7455_operator.c`)
The Fujitsu PRI firmware's `AT+COPS?` always returns an empty alphabetic name (`+COPS: 0,0,"",7`). The patch
auto-switches to numeric format to read the PLMN (`46001`) and maps it to a readable name. **Verified effective**:
both tools now output `OPERATOR=China Unicom (46001)`.

### Patch #4 — DNS publishing toggle (`mbim_lte.c`)
Upstream unconditionally changes system DNS after link-up, which interferes with Wi-Fi name resolution. Changed to
`dns_publish_enabled()`: only published in `override` mode; in `keep`/`net:` mode it prints the cellular DNS for
manual verification (`dig @61.156.60.66`). `CELLULAR_PUBLISH_DNS=1/0` can force an override.

### Patch #5 — routing dry-run (`mbim_lte.c`)
With `CELLULAR_ROUTE_DRYRUN=1`, only prints the `route` commands that would run, without executing. For **auditing
the commands before acting**.

### Patch #6 — fixed utun unit number (`mbim_lte.c`)
Upstream assigns utun numbers randomly, making it hard for the GUI/scripts to reference. Changed to
`create_utun_with_unit()`: tries candidates `[CELLULAR_UTUN_UNIT, 0]` in order, each with a **fresh socket** (avoiding
retries on an already-failed fd). Default 0=dynamic, same as upstream. The 3 paths (no env / unit=7 / unit=abc
invalid) were tested.

### Patch #13 — standby hot-standby mode (`mbim_lte.c` + `CellularHelper.swift` + `CellularApp.swift`)

**User requirement**: "cellular stays connected, but doesn't affect Wi-Fi; when Wi-Fi drops, use it seamlessly instead
of starting cellular afterward".

**Pain points**: the original `keep` mode keeps the link resident but never takes over (Wi-Fi down = no connectivity);
`override` keeps the link resident and always fights Wi-Fi (Wi-Fi becomes useless); the auto-fallback mode builds the
link only after a drop, incurring a **3~35 s cold-start vacuum** (USB enumeration + AT query + MBIM session + utun
bridge).

**Design**: hot standby = resident link + millisecond-level takeover. The engine starts with
`CELLULAR_ROUTE_MODE=standby`, and at link-up **adds no route and publishes no DNS** (yielding state), then
takes over / yields within 250 ms based on a control file. The control file is written by the root helper's
event-driven NWPathMonitor (Wi-Fi+Ethernet all unavailable→1, any available→0), reusing a 1s/3s debounce window to
avoid transient flap. The engine polls at 250 ms << the Wi-Fi-drop detection time itself, adding no extra latency.

**Implementation notes**:
- **Engine (`mbim_lte.c`)**:
  - `standby_enabled()`: true when `route_mode()=="standby"`;
  - `standby_read_control()`: reads env `CELLULAR_STANDBY_TAKEOVER` first (for testing), otherwise
    `/Library/Application Support/EM7430Cellular/standby.control`, accepting `1`/`ON`/`on`/`true`/`TRUE` as takeover;
  - `standby_takeover(ifname, ip, gateway, dns1, dns2, store_out)`: calls `build_route_add` to add two /1 routes
    (identical to what override generates), then `publish_lte_state` to publish cellular DNS, idempotent;
  - `standby_release(ifname, store_out)`: releases the DNS store, calls `build_route_del` to delete the /1 routes,
    idempotent-safe (route delete silently fails for nonexistent routes);
  - at link-up (~line 2107): `if (standby_enabled())` skips route addition, only prints initial state;
  - bridge loop (~line 2254): changed from upstream `while (!bridge_stop) sleep(1)` to 250 ms polling, tracking the
    `sb_active` flag and calling takeover/release on state flips;
  - `build_route_add`/`build_route_del`: override branch condition changed to `strcmp(mode,"override")==0 ||
    strcmp(mode,"standby")==0`;
  - `dns_publish_enabled()`: returns 0 for standby (no publish at link-up; publish only at takeover).

- **Helper (`CellularHelper.swift`)**:
  - new `standbyControlPath`, `standbyActive` members;
  - `standbyModeEnabled()`: true when config `STANDBY==1`;
  - `writeStandbyControl(_ takeover: Bool)`: writes `1\n`/`0\n` to the control file, idempotent + self-healing
    (decides whether to write by the actual file content, so after helper restart with `standbyActive` reset it still
    recovers correctly);
  - in `applyAutomaticPolicy()` the standby branch sits **before** `guard autoEnabled`: hot standby is a fully
    independent mechanism — the engine always runs (resident link, auto-restarted on crash), Wi-Fi events only flip
    the control file, reusing the 1s/3s debounce. Turning off "auto fallback" does not affect hot standby;
  - `startEngine()`: `if standbyModeEnabled() { environment["CELLULAR_ROUTE_MODE"] = "standby" }`;
  - new commands `STANDBY_ON`/`STANDBY_OFF`:
    - `STANDBY_ON`: writes config `STANDBY=1` (leaves autoEnabled alone, the two toggles are independent); if the
      engine is running it is recycled (possibly with an old routing policy) and relaunched in standby mode by the
      main loop (~10-20 s total, after which Wi-Fi switching is millisecond-level);
    - `STANDBY_OFF`: writes config `STANDBY=0`, control file 0, and if `engineOrigin=="standby"` stops the engine
      (avoiding a "never-takes-over" zombie link);
  - manual `CONNECT`/`DISCONNECT` auto-disables hot standby (the two modes are mutually exclusive);
  - config key order: `["AUTO", "ORIGIN", "STANDBY"]`;
  - `LTEState` gains `standbyEnabled`/`standbyActive` fields, filled by `writeState()`.

- **App (`CellularApp.swift`)**:
  - `LTEState` gains optional `standbyEnabled?`/`standbyActive?` fields (compatible with state.json from older helpers);
  - new `standbyItem` menu item, `toggleStandby()` sends `STANDBY_ON`/`STANDBY_OFF`;
  - `refreshStatus()` mode priority: hot standby > auto fallback > manual; when active shows
    "Mode: hot standby • cellular taken over", when at rest shows "Mode: hot standby at rest (auto-takeover when
    Wi-Fi drops)".

**install-gui.sh adaptation**:
- accepts `CELLULAR_ROUTE_MODE=standby`, validates mode legality;
- creates `standby.control` (initial `0\n`);
- when installed in standby mode, also writes config `STANDBY=1` (otherwise the helper won't write the control file
  and the engine keeps a resident but never-takes-over link — a dead link);
- the completion message distinguishes standby: explains the debounce window (1s+3s), how to verify (turn off Wi-Fi
  and watch the menu; reopen Wi-Fi and it yields after 3 s).

**start.sh adaptation**: accepts `standby`, prints hot-standby info and control-file path, provides a foreground
manual verification method (`CELLULAR_STANDBY_TAKEOVER=1/0 sudo -E ./start.sh standby`).

**Unit tests (19 new assertions, all pass)**:
```
[9] standby hot-standby mode (patch #13)
  [PASS] standby ADD command equals override
  [PASS] standby DEL command equals override
  [PASS] standby -> no DNS publish at link-up (published only at takeover)
  [PASS] standby -> standby_enabled() true
  [PASS] keep -> standby_enabled() false
  [PASS] override -> standby_enabled() false
  [PASS] missing control file -> default yield (0)
  [PASS] TAKEOVER=1 -> takeover (1)
  [PASS] TAKEOVER=0 -> yield (0)
  [PASS] control file "1" -> takeover
  [PASS] control file "ON" -> takeover
  [PASS] control file "on" -> takeover
  [PASS] control file "true" -> takeover
  [PASS] control file "TRUE" -> takeover
  [PASS] control file "0" -> yield
  [PASS] control file "off" -> yield
  [PASS] control file "" -> yield
  [PASS] control file "garbage" -> yield
```

**End-to-end verification (simulated takeover path, DRYRUN to observe commands)**:
```
=== Scenario A Wi-Fi online (yield) enabled=1 read=0 ===
=== Scenario B Wi-Fi down (takeover) read=1 ===
takeover ADD: /sbin/route -n add -net 0.0.0.0/1 -interface utun5 && /sbin/route -n add -net 128.0.0.0/1 -interface utun5
yield DEL: /sbin/route -n delete -net 0.0.0.0/1 -interface utun5 >/dev/null 2>&1; /sbin/route -n delete -net 128.0.0.0/1 -interface utun5 >/dev/null 2>&1
```

**Expected at runtime**:
- menu bar "hot standby" switch on → helper writes config `STANDBY=1`; if the engine is running it is recycled and
  relaunched (10-20 s), then the link stays resident;
- Wi-Fi down → after 1 s debounce the helper writes control file `1`; the engine's 250 ms poll reads it and calls
  `standby_takeover` (two /1 routes + publish DNS), menu shows "Mode: hot standby • cellular taken over", **total
  latency ~1.3 s** (1 s debounce + 0.25 s poll);
- Wi-Fi back → after 3 s debounce the helper writes control file `0`; within 250 ms the engine calls
  `standby_release` (delete routes + remove DNS), menu returns to "Mode: hot standby at rest", traffic goes back to Wi-Fi;
- manually clicking "Connect cellular" or "Disconnect cellular" auto-disables hot standby (mutually exclusive);
- toggling the "hot standby" switch off → if the engine was started in standby mode it is recycled together (avoiding
  a zombie link).

---

### GUI/Helper patches #7–#12 (round 4: after installing the GUI it couldn't connect; located and fixed one by one)

> Background: the user verified the data plane was reachable via `verify.sh` and installed the menu-bar app, but the
> app kept reporting "not connected / background service unresponsive". Investigation found the helper process was
> running fine and the menu bar showed operator and signal — the problem was 4 mutually-amplifying bugs in the GUI
> layer. All fixed; build passes, 18 unit tests pass, GUI compiles with zero warnings.

**Patch #7 — utun interface-name detection (`CellularHelper.swift`, root cause)**
Upstream used `route -n get 1.1.1.1` to reverse-lookup the cellular interface name, which only works in override
mode. This plan's default keep/net modes **add no routes**, so that command returns Wi-Fi's `en1` (measured), making
`currentUtun()` always empty → connection state stuck in connecting → the app always shows "not connected" even when
utun was created with an IP. Changed to parse the last `UTUN : utunN` line after the last `===== START LTE` in the
engine log (authoritative source), excluding `LTE UTUN BRIDGE`, `UTUN închis` and similar noise lines. Real-log
verified: correctly extracted `utun4` from 160 lines.

**Patch #8 — auto-fallback killing manual connections (`CellularHelper.swift`, root cause)**
Upstream stops the engine (`primary-restored`) whenever "engine running + Wi-Fi restored", killing even a **manually**
started connection (measured helper.log: started with `reason=manual`, stopped 30 s later by `primary-restored`).
Added `engineOrigin` (manual/fallback) persisted to config (changed to `KEY=VALUE` multi-line, backward-compatible
with the old single-line `AUTO=`, 5 scenarios tested), and **only recycles when the session was raised by auto
fallback**; manual sessions are never touched.

**Patch #9 — unbounded subprocess wait (`CellularHelper.swift`, root cause)**
Upstream `runCapture` uses `waitUntilExit()` with no timeout. The helper main loop spawns the status tool every 0.5 s
to claim the USB AT port; once that port is busy, the main loop **blocks forever** → state.json stops updating → the
app judges "service unresponsive" and disables all buttons → nothing responds. Changed to a background queue wait +
timeout SIGTERM/SIGKILL fallback (using `waitUntilExit` rather than `terminationHandler`, avoiding a "process exits
early → semaphore never fires" deadlock). 6 stress scenarios all pass: 20 instant exits with no deadlock,
`sleep 300` returns -2 at 2 s, SIGTERM-ignoring goes SIGKILL, missing file returns -1, real AT query 0.13 s, 570 KB
output no pipe deadlock.

**Patch #10 — 31-second first-connect wait (`CellularHelper.swift`, performance)**
This machine's SIM (Unicom) rejects a NULL APN and takes up to 31 s before falling back to broadband (`AT+CGDCONT?`
confirmed the SIM configuration is broadband). Added a built-in "carrier→APN" table, prefilled when the cache is
empty; first connection hits broadband directly (for Unicom this used the machine-measured broadband, not the generic
3gnet), saving the 31-second dead wait.

**Patch #11/#12 — liveness threshold & heartbeat ordering (`CellularApp.swift` + `CellularHelper.swift`)**
The app's 5 s liveness threshold was too tight and combined with slow queries to produce false alarms. Changed to:
helper writes the heartbeat state **before** running slow queries each round (#12), and the app's threshold is widened
to 12 s (#11).

**install-gui.sh hardening**: gracefully stop the old engine before install (SIGUSR1 → timeout SIGKILL) to avoid
"Text file busy" when overwriting the running binary and residual utun; uninstall also stops gracefully; pkills old
helper/app before loading services to avoid mixing old and new binaries.

### Patch #14 (round 5: Wi-Fi-off didn't auto-connect, manual connect also failed — a 3-bug chain)

> Background: the user reported "manually turning off Wi-Fi doesn't auto-connect, and clicking connect also fails".
> state.json showed `lastAction=connect-failed`, `lastError=Bad file descriptor`, config `AUTO=0`. Layer-by-layer
> forensics located **three bugs forming one causal chain**, all fixed and verified end-to-end.

**Bug A — `runCapture` file-descriptor leak (`CellularHelper.swift`, root cause, fatal)**
The timeout path never closes the `Pipe`, and the read thread blocks forever in `readDataToEndOfFile` (the stuck child
keeps the write end open) → closure strongly references the pipe → fd never released. The helper main loop spawns the
status tool every 0.5 s; measured accumulation of **2555 PIPE fds** (system `maxfiles` soft limit only 256). When fds
are exhausted, `process.run()` can't allocate a new descriptor and throws **EBADF ("Bad file descriptor")** — the
engine cannot start at all, which is the direct cause of "manual connect also fails".
Fix: the timeout path closes the write end first (the only reliable way to unblock the read thread) → waits a bounded
time for the read thread to finish → then closes the read end; the success path also closes explicitly, not relying on
ARC timing. Measured: **PIPE fds 2555 → 0**, total fds only 11.

**Bug B — `drain()` infinite loop (`em7455_status.c` / `em7455_operator.c`, root cause)**
`drain()` is an unbounded `for(;;)` that only exits when `libusb_bulk_transfer` returns an error. If the device keeps
returning success with 0 bytes, or keeps pushing URCs, it spins forever — measured `em74xx_status` subprocesses stuck
in `R` state. It is called **before every AT command**, making it the source of bug A's stuck/timed-out subprocesses.
Fix: triple protection — iteration cap (32 rounds) + immediate exit on zero bytes + total time budget (300 ms).
Measured: the status tool recovered from stuck to a stable **0.08 s** return.

**Bug C — permanently disabling AUTO after a failed manual CONNECT (`CellularHelper.swift`, amplifier)**
The `CONNECT` branch sets `autoEnabled=false` + `saveAutoSetting(false)` unconditionally **before** calling
`startEngine`. Once startEngine fails (here, bug A's EBADF), `AUTO` stays 0 forever → later Wi-Fi-off no longer
auto-falls-back — the direct cause of "doesn't auto-connect".
Fix: `startEngine` becomes `@discardableResult -> Bool`; switch to manual in memory first (preventing the current
round's main loop from immediately reclaiming the manual session), but `AUTO=0` persists **only after a successful
start**; on failure restore the original value.

**Verified end-to-end (all pass)**:
- Manual CONNECT: 4.6 s link-up, got `utun0` + IP `10.10.23.241`
- Wi-Fi off → **3 s fallback trigger, 4.3 s link-up**, default route switched to `utun0`, cellular DNS published (61.156.60.66)
- Cellular connectivity: ping 223.5.5.5 0% loss, 34 ms; DNS resolution normal
- Wi-Fi on → automatic `primary-restored` session reclaim, route back to `en0`
- Leak recheck: PIPE fds = 0, no stuck subprocess, 0 timeouts / 0 start errors after fix

> Related finding: the install plist originally hard-coded `CELLULAR_ROUTE_MODE=keep` (no route changes), so fallback
> never took over even when connected. Changed to `override` so fallback actually works. (`keep` is only used for
> manual coexistence debugging.)

### Unit-test results (37 assertions, all pass)

```
[1] keep mode returns 0 (no route changes)     3/3 PASS
[2] override generates 0.0.0.0/1 + 128.0.0.0/1 3/3 PASS
[3] net:1.1.1.1/32 generates a single host route 2/2 PASS
[4] net: multiple networks joined by &&        2/2 PASS
[5] none mode does nothing                     2/2 PASS
[6] unset defaults to keep                     2/2 PASS
[7] CELLULAR_PUBLISH_DNS independent override  2/2 PASS
[8] dry-run switch                             3/3 PASS
[9] standby hot-standby mode (patch #13)       18/18 PASS
all assertions passed (0 failures)
```

Actual generated commands (test output, for your review):
```
net:1.1.1.1/32 → /sbin/route -n add -net 1.1.1.1/32 -interface utun4
override       → /sbin/route -n add -net 0.0.0.0/1 -interface utun4 && /sbin/route -n add -net 128.0.0.0/1 -interface utun4
```

---

## 6. Execution steps (manual, each step independently revertible)

### Step 1 · Read-only modem-status confirmation (no root, zero risk)

```bash
cd /path/to/em7430-macos-cellular
./bin/em74xx_status
```
Expect to see `CSQ`/`DBM`/`BARS`. I already ran this successfully in-session.

### Step 2 · ★ Connectivity verification (needs root, minimal intrusion)

```bash
cd /path/to/em7430-macos-cellular
sudo ./verify.sh 223.5.5.5
```

What this command does:
- starts with `net:223.5.5.5/32` mode → **adds a single /32 host route for that one IP**
- **does not touch the default route**; your Wi-Fi is completely unaffected
- **does not publish system DNS**; domain resolution still goes over Wi-Fi
- creates utun → configures IP → pings that IP → auto-Deactivates + cleans routes, then exits

Success marker: the log contains `*** cellular data plane verified: 223.5.5.5 reachable ***`.

> Use `223.5.5.5` (Ali DNS, fast in China) rather than `1.1.1.1`.
> If ping fails but the IP was obtained, Unicom may have an ICMP policy; the script will suggest a TCP test with
> `nc -vz -w 5 1.1.1.1 53`.

**Want to see the commands without executing?** Add dry-run (still needs root to create utun):
```bash
sudo CELLULAR_ROUTE_DRYRUN=1 CELLULAR_ROUTE_MODE=net:223.5.5.5/32 ./bin/mbim_lte
```

### Step 3 · Daily use (pick one)

**A. Foreground temporary** (Ctrl-C stops, clean reclaim)
```bash
sudo ./start.sh              # keep: link ready but no route takeover
sudo ./start.sh override     # cellular takes over the default route (Wi-Fi becomes backup)
sudo ./start.sh standby      # hot standby: resident link, second-level takeover on Wi-Fi drop (needs GUI or manual control file)
```

**B. Auto-start (pure CLI, no icon)**
```bash
cd /path/to/em7430-macos-cellular
sudo mkdir -p logs
sudo cp local.em7430.cellular.plist /Library/LaunchDaemons/
sudo chown root:wheel /Library/LaunchDaemons/local.em7430.cellular.plist
sudo chmod 644 /Library/LaunchDaemons/local.em7430.cellular.plist
sudo launchctl load -w /Library/LaunchDaemons/local.em7430.cellular.plist
```
The default template uses `keep` mode (no route takeover). To make cellular the primary link, change
`CELLULAR_ROUTE_MODE` to `override` in the plist and reload.

**C. ★ Menu-bar toggle (GUI, recommended)**
```bash
cd /path/to/em7430-macos-cellular
sudo -E ./install-gui.sh                              # keep-mode install
sudo -E CELLULAR_ROUTE_MODE=override ./install-gui.sh # cellular as primary link
# hot standby (recommended, patch #13): keep the default keep install, then enable the
# "hot standby (cellular resident, seamless takeover on Wi-Fi drop)" switch in the menu-bar app;
# or enable it at install time:
sudo -E CELLULAR_ROUTE_MODE=standby ./install-gui.sh  # enable hot standby at install
```
Installed files (see the script header for details):
- `/Applications/EM7430Cellular.app` — menu-bar toggle (connect/disconnect/signal/operator/IPv4/auto-fallback/jump to system settings)
- `/Library/PrivilegedHelperTools/local.em7430.*` — engine + status tool + root helper (all static-linked, validated before install)
- `/Library/LaunchDaemons/local.em7430.cellular.helper.plist` — helper auto-start on boot
- `~/Library/LaunchAgents/local.em7430.cellular.menu.plist` — menu-bar app at login
- `/Library/Application Support/EM7430Cellular/` — state/command/log

After install, "System Settings › General › Login Items & Extensions › Allow in background" shows this project's
entry; that switch controls **whether auto-start is allowed**; the **connectivity switch is in the menu-bar icon**.

Uninstall: `sudo ./install-gui.sh --uninstall` (one command clears everything, no ESP/OpenCore/system-directory touches).

Logs: CLI version at `em7430-solution/logs/cellular.log` / `cellular.err`; GUI version at
`/Library/Application Support/EM7430Cellular/` (`engine.log` / `helper.log` / `launchd.log`).

### Step 4 · Full rollback

```bash
# uninstall auto-start (CLI version, if installed via method B)
sudo launchctl unload -w /Library/LaunchDaemons/local.em7430.cellular.plist
sudo rm /Library/LaunchDaemons/local.em7430.cellular.plist

# uninstall GUI version (if installed via method C, one command clears all)
sudo ./install-gui.sh --uninstall

# delete the project directory (no stray files in the system)
rm -rf /path/to/em7430-macos-cellular
```
**No ESP restore, no kext uninstall, no OpenCore changes** — because this plan never touched any of them.

---

## 7. Risk assessment (much lower than last night)

| Risk | Last night | Now |
|---|---|---|
| kernel panic | needed a kext | **zero** (pure user-space, no kext/dext installed) |
| soft-brick (composition flashed wrong) | high, no Windows recovery env | **zero** (no composition switch; and the firmware is locked anyway) |
| break ESP/OpenCore | needed SSDT injection | **zero** (ESP untouched) |
| steal the Wi-Fi default route | upstream default behavior | **controllable** (default keep leaves routes alone; standby only takes over at Wi-Fi drop, unit-tested) |
| interfere with system DNS | upstream default behavior | **controllable** (patch #4, not published by default) |
| residue | — | measured **zero residue** (Ctrl-C/abnormal exit auto-Deactivate + Close) |

### Remaining notes

1. **`AT!USBCOMP` unusable**: this firmware (Fujitsu PRI 02.33.03.00) does not answer this command, so it cannot be
   switched to ECM for a native driver. Does not affect the MBIM route.
2. ~~operator name shows empty~~ **fixed (patch #3b)**: auto-falls back to numeric PLMN when the alphabetic name is
   empty, now outputs `China Unicom (46001)`.
3. **IPv6 not negotiated**: this time `IPv6 flags: 0x00000000`, Unicom did not hand down IPv6. The upstream also notes
   IPv6 was unavailable in its tests. IPv4 is enough.
4. **Signal fluctuation**: measured CSQ fluctuates 21-29 (-55 ~ -71 dBm), normal, no effect on connectivity.
5. **MBIM session & BIOS switch**: if the BIOS later disables WWAN again, the modem disappears entirely; re-enable it.

---

## 8. GUI menu-bar plan (build done, awaiting your install confirmation)

**No Xcode / Homebrew needed** — the machine's CommandLineTools `swiftc 6.1.2` compiles it directly.

### Composition

| Component | Source | Runtime identity | Purpose |
|---|---|---|---|
| Menu-bar app | `gui/src/CellularApp.swift` | user (LaunchAgent) | toggle connection, show signal/operator/IPv4, auto fallback |
| root helper | `gui/src/CellularHelper.swift` | root (LaunchDaemon) | receive the app's command files, manage the engine process, write state.json |
| engine/status | `bin/mbim_lte`, `bin/em74xx_status` | root (raised by helper) | data plane, same as the CLI version |

Logic inherits the upstream CellularLTEHelper (hardware-verified implementation), with only: path constants changed to
`local.em7430.*`, full UI localization to Chinese, new "route mode display" and "jump to system settings login items".

### About "toggling in System Settings" (your key question)

- **No cellular service entry will appear in "System Settings › Network"**. Getting into that list requires a
  NetworkExtension system extension, which must be signed with a **paid** Apple Developer account — this machine's
  `security find-identity` showed 0 valid signing identities, so it's not viable (free accounts can't sign system
  extensions).
- **Achievable system-level switch**: "System Settings › General › Login Items & Extensions › Allow in background"
  shows this project's background item, and the switch controls **whether auto-start is allowed**.
- **Connectivity switch** is in the menu-bar icon: clicking "Connect cellular" / "Disconnect cellular" is equivalent
  to the cellular-data toggle on an iPhone.

### Install / uninstall

```bash
sudo -E ./install-gui.sh            # install (default keep, doesn't steal Wi-Fi)
sudo -E ./install-gui.sh --uninstall # full uninstall
```

The install script has built-in safety checks: verifies all artifacts exist, confirms the engine is **statically
linked** (otherwise refuses to install to system directories), and warns whether the device is online.

---

## 9. One-sentence summary

**That BIOS switch is the whole story.** Once enabled, the modem works, the SIM is ready, LTE is registered, MBIM has
negotiated a real IP (`10.215.82.109`), the driver compiles and passes 18 unit tests — the only missing piece is
`sudo`.

**I recommend running only Step 2 first** (`sudo ./verify.sh 223.5.5.5`) — it adds a single /32 route for one test IP,
leaves the default route and DNS alone, and cleans up automatically on exit, making it the safest way to validate the
whole chain. Run that first, then decide whether you want auto-start.