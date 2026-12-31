# BetterSMCBattery

> 中文文档：[README_zh-CN.md](README_zh-CN.md)

**Make macOS Optimized Battery Charging actually work on Intel Hackintosh.**

BetterSMCBattery is a fork of [VirtualSMC](https://github.com/acidanthera/VirtualSMC)'s
`SMCBatteryManager` sensor plugin. Its `Cbetter` module bridges the charge-stop
and charge-resume signals that macOS `powerd` writes to SMC, and forwards them to the
ACPI battery-charge threshold interface of the Embedded Controller (EC), so the battery
physically stops charging instead of merely showing a "Charging Paused" label in the UI.

On real Apple silicon Macs, Optimized Battery Charging (OBC) keeps the SMC "SOC limit"
inside the battery gauge firmware. On Intel hardware there is no such firmware hook — macOS
will happily show "Charging Paused" while the charger keeps pumping current.
BetterSMCBattery closes that gap for hardware whose EC exposes a charge threshold.

> Status: **1.0.1 — Lenovo ThinkPad only (verified on ThinkPad T14 Gen 3).**

---

## How it works

```
powerd  ──writes SMC key──▶  bvt0 / CHLS
                                  │
                                  ▼
                     BetterSMCBattery (this kext)
                       tryStopCharging() / tryResumeCharging()
                                  │
                                  ▼
                       ACPI HKEY.BCSS (Lenovo EC)
                                  │
                                  ▼
                         EC physically stops charging
```

Details:

- macOS `powerd` signals "stop charging" by writing the SMC keys `bvt0` (fallback path) or
  `CHLS` (SOC-limit path, used when `UsableBottomOcv` is available). These keys carry
  only an on/off switch — the percentage is computed by the fuel gauge on real Macs and
  never comes back to SMC.
- `BetterSMCBattery` registers both keys and, on a stop signal, calls the Lenovo EC
  ACPI method `BCSS` (`LEN0268`) with a charge-stop threshold.
- To make `powerd` take the `CHLS` path at all, the kext injects `UsableBottomOcv =
  14800` (and `Dod0AtQualifiedQmax = 0`) into `AppleSmartBattery`'s `BatteryData`
  dictionary, refreshing it periodically since the system driver overwrites `BatteryData`
  on every battery update.
- A resume signal ("Charge to Full Now" / SOC limit disabled) sets the threshold back to
  100% (EC value `0` = no limit) and clears the lock.

## Implemented (1.0.1)

- **Lenovo ThinkPad Platform** — ACPI `HKEY` device `LEN0268`, methods `BCSS` / `BCSG`,
  via I/O `0xB2` SMI. Parameter format: `value | (battery << 8)` for writes, battery
  index for reads. Setting 100% is written as `0` (EC treats 0 as "no limit").
- **Translator state machine** — `Idle` / `Stopped` / `Error`. The kext never silently
  turns a failed EC operation into `Stopped`; a failure puts the state in `Error` and the
  SMC write returns `SmcError` to `powerd`.
- **Verified writes** — for concrete thresholds (1–99), `BCSS` is written and then read
  back via `BCSG`, and only a matching value counts as success. Restoring "charge to full"
  (EC value `0` = no limit) only requires the write to succeed — the EC does not reliably
  echo back `0` right away, matching upstream `thinkpad_acpi` behaviour.
- **Dynamic stop point, locked once** — the first stop signal locks
  `current charge + 1%`; later repeated `powerd` signals reuse the locked value instead
  of creeping upward with the state of charge. A resume signal clears the lock so the
  next stop re-locks on the then-current charge.
- **Boot behavior** — 15 seconds after boot the kext restores "charge to 100%" (so a
  reboot never leaves the battery stuck at an old threshold), then follows `powerd`.
- **`batteriesAreFull()` fix** — a battery paused by a charge threshold is NOT reported
  as "fully charged" (`NotChargingReason=4`). Only `remainingCapacity >= lastFullChargeCapacity`
  counts as full; otherwise the system would believe the battery is full and refuse to
  charge even after a resume signal.
- **OCV injection** — adds `UsableBottomOcv=14800` and `Dod0AtQualifiedQmax=0` to
  `AppleSmartBattery` → `BatteryData` by copy-and-replace (`OSDictionary::withDictionary`),
  re-applied periodically (only when missing).

## Planned

- Core / Platform split (`Core` + `Platform/Lenovo`) as new vendors are added.
- More vendor platforms (EC interfaces of other laptops).
- Configuration surface (per-machine overrides, disable switch).

## Requirements

- macOS on Intel (verified on macOS Darwin 25.6.0 / macOS 26.x, SMBIOS `MacBookPro16,2`).
- [Lilu](https://github.com/acidanthera/Lilu) and [VirtualSMC](https://github.com/acidanthera/VirtualSMC).
- A Lenovo ThinkPad with the `LEN0268` HKEY EC interface (verified on ThinkPad T14 Gen 3).
- The stock `SMCBatteryManager.kext` must NOT be loaded at the same time
  (remove/disable its entry in `config.plist` when enabling this kext).

## Installation

1. Download `BetterSMCBattery-<version>.zip` from Releases and extract
   `BetterSMCBattery.kext`.
2. Copy `BetterSMCBattery.kext` to `EFI/OC/Kexts/`.
3. In `EFI/OC/config.plist` → `Kernel` → `Add`, add:

   | Key | Value |
   | --- | --- |
   | `BundlePath` | `BetterSMCBattery.kext` |
   | `ExecutablePath` | `Contents/MacOS/BetterSMCBattery` |
   | `PlistPath` | `Contents/Info.plist` |
   | `Enabled` | `true` |

4. Remove or disable the `SMCBatteryManager.kext` entry (same `Kernel → Add` section).
5. Reboot.

### Verifying

```sh
# kext loaded
kextstat | grep BetterSMCBattery

# EC charge threshold (ChargeThresholdCurrentStop: 0 = no limit / charging to full)
ioreg -l -n HKEY | grep ChargeThreshold

# powerd SOC limit path working
log show --last 10m --predicate 'process == "powerd"' | grep -iE "UsableBottom|SOC limit"

# physical charging state (Amperage = 0 and IsCharging = No when stopped)
ioreg -r -n AppleSmartBattery | grep -iE "Amperage|IsCharging"
```

## Building

```sh
git clone https://github.com/TomatoXfq/BetterSMCBattery.git
cd BetterSMCBattery

# dependencies ignored by git (same as upstream VirtualSMC)
#   Lilu.kext, MacKernelSDK — fetch them as described in VirtualSMC's docs
xcodebuild -target SMCBatteryManager -configuration Release build
# → build/Release/BetterSMCBattery.kext
```

## Credits

- [acidanthera / VirtualSMC](https://github.com/acidanthera/VirtualSMC) — the
  SMCBatteryManager plugin this project is forked from, and the SMC infrastructure
  (`SMCBatteryManager`, `ACPIBattery`, `SMCSMBusController`).
- [Lilu](https://github.com/acidanthera/Lilu) — kernel patching framework.
- ThinkPad EC charge threshold interface (`HKEY.BCSS` / `BCSG`) as documented in the
  Linux `thinkpad_acpi` driver.

For a per-file breakdown of inherited vs. modified vs. new code, see
[CODE_ORIGIN.md](CODE_ORIGIN.md).

## License

BSD 3-Clause — same as upstream VirtualSMC. See [LICENSE.txt](LICENSE.txt).
