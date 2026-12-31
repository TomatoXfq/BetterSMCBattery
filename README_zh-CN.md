# BetterSMCBattery

**让 macOS 的「优化电池充电」在 Intel 黑苹果上真正生效。**

BetterSMCBattery 是 [VirtualSMC](https://github.com/acidanthera/VirtualSMC) 的
`SMCBatteryManager` 传感器插件的分支（fork）。它的 `Cbetter` 模块负责桥接 macOS
`powerd` 写入 SMC 的「停止充电 / 恢复充电」信号，并转发给嵌入式控制器（EC）的
ACPI 电池充电阈值接口，从而让电池**物理上停止充电**，而不是只在界面上显示一个
「已暂停充电」的标签。

在真正的 Apple Silicon Mac 上，「优化电池充电」（OBC）把 SMC 的「SOC 上限」
保存在电池电量计固件里。而 Intel 硬件没有这样的固件钩子——macOS 会一边显示
「已暂停充电」，一边让充电器继续给电池充电。BetterSMCBattery 为那些 EC 暴露了
充电阈值的硬件补上了这一环。

> 状态：**1.0.1 — 仅支持联想 ThinkPad（已在 ThinkPad T14 Gen 3 上验证）。**

---

## 工作原理

```
powerd  ──写 SMC key──▶  bvt0 / CHLS
                              │
                              ▼
                 BetterSMCBattery（本 kext）
                   tryStopCharging() / tryResumeCharging()
                              │
                              ▼
                   ACPI HKEY.BCSS（联想 EC）
                              │
                              ▼
                       EC 物理上停止充电
```

细节：

- macOS `powerd` 通过写 SMC key `bvt0`（回退路径）或 `CHLS`（SOC 上限路径，当
  `UsableBottomOcv` 可用时使用）来发出「停止充电」信号。这些 key 只携带开/关
  开关——真正的百分比由 Mac 的电量计计算，永远不会回传到 SMC。
- `BetterSMCBattery` 注册这两个 key，并在收到停止信号时，调用联想 EC 的 ACPI
  方法 `BCSS`（`LEN0268`）设置充电停止阈值。
- 为了让 `powerd` 走 `CHLS` 路径，kext 会向 `AppleSmartBattery` 的 `BatteryData`
  字典注入 `UsableBottomOcv = 14800`（以及 `Dod0AtQualifiedQmax = 0`），并周期性
  刷新，因为系统驱动会在每次电池更新时覆盖 `BatteryData`。
- 恢复信号（「立即充满」/ 关闭 SOC 上限）会把阈值设回 100%（EC 值 `0` = 无限制），
  并清除锁定。

## 已实现（1.0.1）

- **联想 ThinkPad 平台** — ACPI `HKEY` 设备 `LEN0268`，方法 `BCSS` / `BCSG`，
  通过 I/O `0xB2` SMI。写参数格式：`value | (battery << 8)`，读参数为电池编号。
  设置 100% 时会写成 `0`（EC 把 0 当作「无限制」）。
- **翻译状态机** — `Idle` / `Stopped` / `Error`。kext 绝不会把失败的 EC 操作悄悄
  当作 `Stopped`；失败时状态进入 `Error`，并向 `powerd` 返回 `SmcError`。
- **写后校验** — 对具体阈值（1–99），写入 `BCSS` 后通过 `BCSG` 读回，只有值一致才
  算成功。恢复「充满」（EC 值 `0` = 无限制）只要求写入成功——EC 不会立刻可靠地
  回显 `0`，这与上游 `thinkpad_acpi` 的行为一致。
- **动态停止点，只锁定一次** — 第一次停止信号会锁定「当前电量 + 1%」；之后
  `powerd` 重复的信号复用已锁定的值，不会随电量上涨而漂移。恢复信号会清除锁定，
  使下一次停止时按当时电量重新锁定。
- **启动行为** — 开机 15 秒后 kext 恢复「充到 100%」（这样重启后电池不会被卡在
  旧的阈值上），随后跟随 `powerd`。
- **`batteriesAreFull()` 修复** — 被充电阈值暂停的电池不会被报告为「已充满」
  （`NotChargingReason=4`）。只有 `remainingCapacity >= lastFullChargeCapacity`
  才算充满；否则系统会误以为电池已满，即使在恢复信号后也拒绝充电。
- **OCV 注入** — 通过复制再替换（`OSDictionary::withDictionary`）向
  `AppleSmartBattery` → `BatteryData` 添加 `UsableBottomOcv=14800` 和
  `Dod0AtQualifiedQmax=0`，并周期性重新注入（仅在缺失时）。

## 计划中

- Core / Platform 拆分（`Core` + `Platform/Lenovo`），便于新增其他厂商。
- 更多厂商平台（其他笔记本的 EC 接口）。
- 配置界面（每台机器的覆盖项、禁用开关）。

## 要求

- Intel 上的 macOS（已在 macOS Darwin 25.6.0 / macOS 26.x、SMBIOS `MacBookPro16,2`
  上验证）。
- [Lilu](https://github.com/acidanthera/Lilu) 和
  [VirtualSMC](https://github.com/acidanthera/VirtualSMC)。
- 一台带 `LEN0268` HKEY EC 接口的联想 ThinkPad（已在 ThinkPad T14 Gen 3 上验证）。
- 不能同时加载原版 `SMCBatteryManager.kext`（启用本 kext 时，请在 `config.plist`
  中移除/禁用它的条目）。

## 安装

1. 从 Releases 下载 `BetterSMCBattery-<version>.zip` 并解压出
   `BetterSMCBattery.kext`。
2. 把 `BetterSMCBattery.kext` 复制到 `EFI/OC/Kexts/`。
3. 在 `EFI/OC/config.plist` → `Kernel` → `Add` 中添加：

   | Key | Value |
   | --- | --- |
   | `BundlePath` | `BetterSMCBattery.kext` |
   | `ExecutablePath` | `Contents/MacOS/BetterSMCBattery` |
   | `PlistPath` | `Contents/Info.plist` |
   | `Enabled` | `true` |

4. 移除或禁用 `SMCBatteryManager.kext` 条目（同样在 `Kernel → Add` 里）。
5. 重启。

### 验证

```sh
# kext 已加载
kextstat | grep BetterSMCBattery

# EC 充电阈值（ChargeThresholdCurrentStop：0 = 无限制 / 充到满）
ioreg -l -n HKEY | grep ChargeThreshold

# powerd 的 SOC 上限路径正常工作
log show --last 10m --predicate 'process == "powerd"' | grep -iE "UsableBottom|SOC limit"

# 物理充电状态（停止时 Amperage = 0、IsCharging = No）
ioreg -r -n AppleSmartBattery | grep -iE "Amperage|IsCharging"
```

## 构建

```sh
git clone https://github.com/TomatoXfq/BetterSMCBattery.git
cd BetterSMCBattery

# git 忽略的依赖（与上游 VirtualSMC 相同）
#   Lilu.kext、MacKernelSDK — 请按 VirtualSMC 文档获取
xcodebuild -target SMCBatteryManager -configuration Release build
# → build/Release/BetterSMCBattery.kext
```

## 致谢

- [acidanthera / VirtualSMC](https://github.com/acidanthera/VirtualSMC) — 本项目所
  分支的 SMCBatteryManager 插件，以及 SMC 基础设施（`SMCBatteryManager`、
  `ACPIBattery`、`SMCSMBusController`）。
- [Lilu](https://github.com/acidanthera/Lilu) — 内核补丁框架。
- ThinkPad EC 充电阈值接口（`HKEY.BCSS` / `BCSG`），参考 Linux `thinkpad_acpi`
  驱动的文档。

每个文件的继承 / 修改 / 新写的逐文件说明，见 [CODE_ORIGIN.md](CODE_ORIGIN.md)。

## 许可证

BSD 3-Clause — 与上游 VirtualSMC 相同。见 [LICENSE.txt](LICENSE.txt)。
