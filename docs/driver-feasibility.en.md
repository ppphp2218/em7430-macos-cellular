# Fujitsu LIFEBOOK U9311 · EM7430 4G LTE Modem — macOS Driver Feasibility Analysis

> English · [中文](驱动可行性方案.md)

> Environment: macOS 15.8.2 Sequoia (x86_64) · OpenCore · SMBIOS MacBookPro15,4 · Sierra Wireless EM7430 (MDM9230)
> Status: **plan finalized, no changes made to the system/ESP**. Below is the complete "can it be driven + how"
> conclusion.

---

## 1. One-sentence conclusion

**It cannot be driven directly right now, but it is salvageable.** The obstacle is not the "wrong driver version" you
might think — it is that **the modem is not powered on at all**: it never appears on the USB / PCIe bus, so no driver
can even match it. The root cause lies in a whitelist guard in the firmware DSDT; power-on must be bypassed first, then
the driver can be discussed.

---

## 2. Root cause: DSDT whitelist rejects Sierra, the WWAN slot is never powered

After decompiling this machine's DSDT (78676 lines), the WWAN power chain was located:

| Stage | Firmware logic | Effect on EM7430 |
|------|----------------|------------------|
| `WWST()` guard | only recognizes Intel XMM7360/7560 (`0x73608086`/`0x75608086`) | ❌ Sierra VID `0x1199` doesn't match |
| `FJWW()` guard | only recognizes Qualcomm `0x17CB:0x0306` | ❌ no match |
| `MRST` power resource | only created when the above guards return true | ❌ never created |
| GPIO power-on sequence | `SGOV(0x090E000A/B)` pulls high to power the modem | ❌ never executed |

**Result**: the WWAN M.2 slot is never powered → the PCI table at EFI stage has no link for this Root Port
(`SysReport/PCI/PCIInfo.txt` only has RP01/RP06/RP09, missing RP02/RP03) → double-verified on the macOS side via USB
and PCIe, the modem remained absent across 6 hours.

> ⚠️ This means your original impression that "the device was recognized in System Settings" needs correction: the
> screenshot, re-verified via OCR, was actually the **Network settings panel** (Wi-Fi / PCI Serial Adapter(22) /
> Ethernet), and the `pci-serial22` in it is the **Intel Tiger Lake AMT Serial-over-LAN** (Device 0xA0E3), not a modem.
> **There is no EM7430 in the current system.**

GPIO address decoding basis (DSDT GPCH[14]): group 14 base `0x6A0000` + padcfg `0x780` → pin10=`SBRG+0x6A0820`,
pin11=`SBRG+0x6A0830`.

---

## 3. Evaluation of three technical routes

### ❌ Route A: Legacy_Sierra_QMI.kext (old community approach) — dead

- Principle: a codeless kext that injects `ConnectionScript="WWAN.ccl"` via `AppleUSBHostMergeProperties`, routing
  through macOS's WWAN/PPP-modem cellular stack.
- **Fatal problem**: starting with macOS 11 (Big Sur), Apple **removed the whole WWAN cellular stack** — no `.ccl`,
  no `Modem Scripts` directory, no AppleWWAN kext, `SPWWANDataType` gone.
- That kext was adapted for 10.15.6 Catalina at the earliest; on 15.8.2 the injected script is **consumed by nothing**.
  **Unusable.**

### ✅ Route B: native AppleUSBECM (recommended first choice)

- Principle: switch the modem's USB composition to **ECM** (`AT!USBCOMP=1,1,8000D`) so it enumerates as a standard
  CDC-ECM NIC.
- macOS's built-in `AppleUSBECM` matches **by USB class wildcard** (`bInterfaceClass=2 / sub=6 / proto="*"`), and does
  **not lock VID/PID** → **zero kext, zero injection**.
- Version threshold: `AppleUSBECM`'s `LSMinimumSystemVersion=15.8`, and this machine's **15.8.2 just satisfies it**.
- After enumeration an Ethernet/cellular interface appears directly in System Settings; configure the APN and dial.
- **Advantages**: cleanest, most stable, lowest panic risk (no kext-chain changes).

### 🔶 Route C: macOS-Cellular user-space approach (alternative)

- Principle: `libusb + MBIM/NCM + utun + SystemConfiguration`, a pure user-space cellular dialer, hardware-validated
  by the community on macOS Tahoe.
- Requires switching the composition to **MBIM** (`0x100D`, PID→`0x9071`).
- The source has **5 hard-coded `0x1199:0x9071`**; EM7430 needs confirmation or source adaptation.
- Three C components (`mbim_lte`/`em7455_status`/`em7455_operator`) were **compiled and verified locally** with clang 17.
- **Advantages**: doesn't depend on the system WWAN stack; **disadvantages**: more complex than Route B, needs a
  resident process.

---

## 4. Implementation path (staged, with a front-loaded blocker)

### Stage 0 — solve "power-on" first (the common prerequisite for all routes)

If the modem is not powered, everything after is moot. Plan: **deploy SSDT-WWAN.aml**, replicating the `MRST._RST`
GPIO timing from the DSDT directly, bypassing the `WWST()` whitelist, and unconditionally powering the WWAN slot at the
`_INI` stage.

The draft **compiles cleanly** (0 errors, 221-byte AML), located in `em74xx-tools/drafts/`. Core logic:

```asl
Scope (\_SB.PC00.RP03) {          // only adds _INI, does not delete/modify any existing ACPI
    Method (_INI, 0, NotSerialized) {
        If (_OSI ("Darwin")) {    // only effective on macOS, doesn't affect Windows/Linux
            \_SB.SGOV (0x090E000A, One);  Sleep (0x14)   // 20ms
            \_SB.SGOV (0x090E000B, One);  Sleep (0xC8)   // 200ms
            Notify (PXSX, One)
            \_SB.SGOV (0x090E000B, Zero)
            \_SB.SGOV (0x090E000A, Zero)
            Sleep (0xC8); Notify (PXSX, One)
        }
    }
}
```

> ⚠️ **To be confirmed (must verify before deployment)**: the draft locks **RP03** (`_ADR=0x001C0002`, PCI 0x1C func 2)
> as the WWAN slot, based on inference from the missing entries in the EFI PCI table. In the DSDT, RP02–RP06 each hang
> the same `WWST/MRST` template on their PXSX — **which physical M.2 slot the EM7430 is plugged into, and which RP it
> corresponds to, must be confirmed by other means before power-on** (e.g. look at Device Manager under Windows, or
> probe each RP). Choose the wrong RP → the patch has no effect (but won't panic, because it only adds `_INI` and has
> an `_OSI("Darwin")` guard).

### Stage 1 — confirm enumeration after power-on

- Reboot into macOS, use `em74xx-tools/em74xx_scan` (self-built read-only tool) to scan USB.
- See VID `0x1199` → power-on succeeded, hardware is fine, proceed to Stage 2.
- Still not visible → the modem may be physically unplugged/damaged/RP chosen wrong; go back to Stage 0.

### Stage 2 — switch composition + driver

- **Route B (first choice)**: use `em74xx_at` to send `AT!USBCOMP=1,1,8000D` to switch ECM → reboot →
  `AppleUSBECM` auto-matches → configure APN and dial.
- **Route C (alternative)**: switch MBIM (`0x100D`) → run macOS-Cellular.

### Stage 3 — connectivity verification + persistence

- Configure the carrier APN, verify external connectivity.
- Back up all changed files, write the delivery report.

---

## 5. Risks & prerequisites (read first)

| Item | Notes | Mitigation |
|----|------|------|
| **panic risk** | Stage 0's SSDT only adds `_INI` + `_OSI("Darwin")` guard, doesn't delete/modify existing ACPI | low; but choosing the wrong RP means no effect |
| **soft-brick risk** | Stage 2 `AT!USBCOMP` switch, if flashed to the wrong composition, may make the modem "disappear" and need AT-port recovery | **this machine has no Windows partition, no recovery environment** — prepare a Windows PE / Live USB first |
| **RP mapping uncertain** | RP03 is inferred, not verified | confirm the physical slot before deploying |
| **hardware compatibility** | U9311's **official WWAN options are EM7421/EM9191, not EM7430**; a self-installed modem's platform wiring compatibility is uncertain | verify enumeration after power-on |
| **SIM / carrier** | needs a valid SIM + matching carrier APN; EM7430 bands must match the local network | confirm at the connectivity stage |
| **root privilege** | in-session sudo is blocked by process policy (exec-level `operation not permitted`) | all root/ESP steps **executed manually by you** |

---

## 6. Preparation already done (system untouched)

- ✅ Decompiled all ACPI (DSDT + 9 SSDTs), persisted in `resources/acpi-disasm/`
- ✅ Located and decoded the `WWST()`/`FJWW()` whitelist + GPIO power-on timing
- ✅ Wrote and compiled the `SSDT-WWAN.dsl` draft (`drafts/SSDT-WWAN.aml`)
- ✅ Self-built `em74xx_scan` (read-only enumeration) + `em74xx_at` (AT tool, no hard-coded PID, read-only by
  default, writes gated by manual confirmation), source compiled with self-contained libusb
- ✅ macOS-Cellular three components compiled and verified locally
- ✅ `AppleUSBECM` version-threshold check (15.8 ≤ 15.8.2)
- ✅ screenshot OCR re-verification (confirmed as the network panel, no EM7430)
- ✅ downloaded community materials: `resources/Legacy_Sierra_QMI-catalina`, `resources/macOS-Cellular`

---

## 7. Decision points for you

1. **Prepare a Windows PE / Live USB first?** (strongly recommended — the only recovery path if the composition
   switch fails)
2. **Confirm which RP corresponds to the EM7430's physical slot** (can you check Device Manager under Windows, or
   provide teardown/wiring info)?
3. **Choose Route B (native ECM, recommended) or C (macOS-Cellular)?**
4. Stage 0's SSDT deployment touches the ESP; **per our convention you execute it manually** — I can provide the
   step-by-step commands + config.plist changes.

> You said earlier "just produce the feasibility analysis for now; I'll decide tomorrow" — the analysis stops here,
> **with no changes made to the ESP or system**. Once the above decision points are confirmed, I'll give the
> executable steps for Stage 0.