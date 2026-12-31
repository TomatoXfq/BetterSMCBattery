# Code Origin / 代码归属

BetterSMCBattery is a fork of [acidanthera/VirtualSMC](https://github.com/acidanthera/VirtualSMC)'s
`SMCBatteryManager` sensor plugin, published under the same BSD 3-Clause license.

This file records, per source file, whether the code is inherited unchanged from VirtualSMC,
modified from VirtualSMC, or written entirely for BetterSMCBattery. It exists so future
contributors and license reviewers can tell at a glance who wrote what.

## Scope

All BetterSMCBattery changes live under `Sensors/SMCBatteryManager/`. Everything else in the
tree is unchanged VirtualSMC code.

## Per-file origin

### Inherited unchanged from VirtualSMC (no BetterSMCBattery changes)

- `Sensors/SMCBatteryManager/ACPIBattery.cpp` / `.hpp`
- `Sensors/SMCBatteryManager/ACPIACAdapter.cpp` / `.hpp`
- `Sensors/SMCBatteryManager/BatteryManagerState.hpp`
- `Sensors/SMCBatteryManager/SMCSMBusController.cpp` / `.hpp`

### Modified from VirtualSMC (upstream copyright kept, BetterSMCBattery attribution added)

- `Sensors/SMCBatteryManager/BatteryManager.cpp` / `.hpp`
  - upstream `usrsse2` battery manager; modified:
    - `batteriesAreFull()` — treat "EC stopped charging because of a charge threshold but
      still below full capacity" as *not full*.
    - Charging-threshold control extracted to `Cbetter.*`.
- `Sensors/SMCBatteryManager/KeyImplementations.cpp` / `.hpp`
  - upstream `usrsse2` SMC key implementations; added `BNCR` / `BTLC` reporting keys.
- `Sensors/SMCBatteryManager/SMCBatteryManager.cpp` / `.hpp`
  - upstream plugin entry / key registration; added `BNCR` / `BTLC` / `bvt0` / `CHLS` keys.
- `Sensors/SMCBatteryManager/Info.plist`
  - updated `NSHumanReadableCopyright`.

### Written entirely for BetterSMCBattery (new files)

- `Sensors/SMCBatteryManager/Cbetter.cpp` / `.hpp`
  - `Cbetter`: Lenovo EC charging-threshold control. Bridges macOS SOC-limit commands
    (`bvt0` / `CHLS`) to `HKEY.BCSS` charging stop thresholds, and injects the
    `AppleSmartBattery.BatteryData` fields (`UsableBottomOcv`, `Dod0AtQualifiedQmax`) that
    `powerd` needs to activate optimized battery charging.
  - Extracted from BetterSMCBattery's own earlier `BatteryManager` / `KeyImplementations`
    code (not from upstream).

### Reference (logic informed by, not copied from)

- Linux `thinkpad_acpi` driver — documents the Lenovo `HKEY.BCSS` / `BCSG` charge-threshold
  ACPI interface used by `Cbetter::setChargeThreshold()`.

## License

All files remain BSD 3-Clause (see LICENSE.txt). Upstream copyright lines
(`Copyright © 2018 usrsse2. All rights reserved.`) are preserved; BetterSMCBattery
additions are marked `Copyright © 2026 TomatoXfq.`
