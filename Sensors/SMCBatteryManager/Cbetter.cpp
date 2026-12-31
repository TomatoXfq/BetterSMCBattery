//
//  Cbetter.cpp
//  SMCBatteryManager
//
//  Copyright © 2026 TomatoXfq. All rights reserved.
//
//  BetterSMCBattery: Lenovo EC charging-threshold control.
//
//  Bridges macOS SOC-limit commands (bvt0 / CHLS) to Lenovo HKEY BCSS
//  charging stop thresholds, and injects the AppleSmartBattery properties
//  powerd needs to enable optimized battery charging on Intel Hackintosh.
//

#include "Cbetter.hpp"
#include <libkern/c++/OSNumber.h>

uint32_t Cbetter::lockedStop {0};
Cbetter::State Cbetter::chargeState {State::Idle};
int Cbetter::initRetries {0};
bool Cbetter::initDone {false};
IOTimerEventSource *Cbetter::timer {nullptr};

// 诊断计数器（写到 ioreg，重启后可读，避免依赖内核日志）
static uint32_t g_ocvCalls {0};
static uint32_t g_ocvHits {0};
static uint32_t g_ocvMissing {0};

void Cbetter::initialize(IOWorkLoop *workloop, OSObject *owner) {
	if (!workloop || timer)
		return;

	// 延迟 15 秒恢复充电到满（等系统完全稳定，避免启动早期触发 SMI）。
	// 初始默认「充满 100%」：只有 powerd 发停充信号时才动态设停充点。
	// 之后每 10 秒补一次 OCV 字段（系统驱动会覆盖 BatteryData，需要周期重注入）。
	timer = IOTimerEventSource::timerEventSource(owner, [](OSObject *, IOTimerEventSource *sender) {
		if (!sender)
			return;

		if (!initDone) {
			// 恢复充满；只有 EC 操作成功才算初始化完成。
			// 失败则在重试上限内每 15s 重试，避免把失败误标为完成而永久失去恢复能力。
			bool ok = setChargeThreshold(100);
			injectBottomOcv();
			initRetries++;
			if (ok || initRetries >= kInitMaxRetries) {
				initDone = true;
				if (ok)
					SYSLOG("cbetter", "charge threshold: boot restore full ok");
				else
					SYSLOG("cbetter", "charge threshold: boot restore failed, gave up after %d attempts", initRetries);
			}
		} else {
			injectBottomOcv();
		}
		// 初始化完成前每 15s 重试，完成后每 10s 重注入
		sender->setTimeoutMS(initDone ? 10000 : 15000);
	});

	if (timer) {
		if (workloop->addEventSource(timer) == kIOReturnSuccess) {
			SYSLOG("cbetter", "charge threshold: scheduled in 15s, then OCV re-inject every 10s");
			timer->setTimeoutMS(15000);
		} else {
			OSSafeReleaseNULL(timer);
		}
	}
}

bool Cbetter::setChargeThreshold(uint32_t stopPercent) {
	SYSLOG("cbetter", "charge threshold: probing HKEY (LEN0268)");

	auto iterator = IORegistryIterator::iterateOver(gIOACPIPlane, kIORegistryIterateRecursively);
	auto pnp = OSString::withCString("LEN0268");
	IOACPIPlatformDevice *hkey = nullptr;
	if (iterator) {
		while (auto entry = iterator->getNextObject()) {
			if (entry->compareName(pnp)) {
				hkey = OSDynamicCast(IOACPIPlatformDevice, entry);
				break;
			}
		}
		iterator->release();
	}
	pnp->release();

	if (!hkey) {
		SYSLOG("cbetter", "charge threshold: HKEY (LEN0268) not found");
		return false;
	}

	// BCSS: 设置充电停止阈值
	// param = value | (battery << 8)，主电池 battery=1
	// EC 认为 0 = 默认充到 100%，所以 >=100 时传 0 恢复充满
	uint32_t value = (stopPercent >= 100) ? 0 : stopPercent;
	UInt32 param = value | (1 << 8);
	OSNumber *paramNum = OSNumber::withNumber(param, 32);
	OSObject *params[1];
	params[0] = paramNum;

	UInt32 ret = 0;
	IOReturn result = hkey->evaluateInteger("BCSS", &ret, params, 1);
	paramNum->release();

	// 结果写到 ioreg property（用户态 ioreg 可读，不依赖日志）
	if (auto n = OSNumber::withNumber(static_cast<uint64_t>(result), 32)) {
		hkey->setProperty("ChargeThresholdResult", n);
		n->release();
	}
	if (auto n = OSNumber::withNumber(ret, 32)) {
		hkey->setProperty("ChargeThresholdBcssReturn", n);
		n->release();
	}

	// 读回 BCSG 确认当前停止阈值（参数 = battery 编号 1）
	OSNumber *batteryNum = OSNumber::withNumber(1, 32);
	OSObject *readParams[1];
	readParams[0] = batteryNum;
	UInt32 cur = 0;
	IOReturn readResult = hkey->evaluateInteger("BCSG", &cur, readParams, 1);
	batteryNum->release();
	if (auto n = OSNumber::withNumber(static_cast<uint64_t>(readResult), 32)) {
		hkey->setProperty("ChargeThresholdReadResult", n);
		n->release();
	}
	if (auto n = OSNumber::withNumber(cur, 32)) {
		hkey->setProperty("ChargeThresholdCurrent", n);
		n->release();
	}
	if (auto n = OSNumber::withNumber(cur & 0xFF, 32)) {
		hkey->setProperty("ChargeThresholdCurrentStop", n);
		n->release();
	}

	// 读回验证：
	//  - 恢复充满（value == 0，EC 把 0 理解为「Default，充到 100%」）只要求写入成功，
	//    因为 EC 对 Default 的读回值不稳定，可能仍回显上一次的具体阈值（如 76）。
	//  - 具体阈值（1..99）才做读回比对，确保 EC 确实生效。
	bool ok;
	if (value == 0) {
		ok = (result == kIOReturnSuccess);
	} else {
		ok = (result == kIOReturnSuccess) &&
		     (readResult == kIOReturnSuccess) &&
		     ((cur & 0xFF) == value);
	}

	if (ok) {
		SYSLOG("cbetter", "charge threshold: BCSS(%u) ok, readback=%u", value, cur & 0xFF);
	} else {
		SYSLOG("cbetter", "charge threshold: BCSS failed (write=0x%x read=0x%x readback=%u expected=%u)", result, readResult, cur & 0xFF, value);
	}

	return ok;
}

uint32_t Cbetter::currentChargePercent() {
	auto bm = BatteryManager::getShared();
	uint32_t soc = 0;
	IOSimpleLockLock(bm->stateLock);
	if (bm->batteriesCount > 0 && bm->state.btInfo[0].connected) {
		auto &st = bm->state.btInfo[0].state;
		if (st.chargeLevel > 0 && st.chargeLevel <= 100) {
			soc = st.chargeLevel;
		} else if (st.lastFullChargeCapacity > 0 &&
		           st.lastFullChargeCapacity != BatteryInfo::ValueUnknown &&
		           st.lastFullChargeCapacity <= BatteryInfo::ValueMax &&
		           st.remainingCapacity != BatteryInfo::ValueUnknown &&
		           st.remainingCapacity <= BatteryInfo::ValueMax) {
			soc = st.remainingCapacity * 100 / st.lastFullChargeCapacity;
		}
	}
	IOSimpleLockUnlock(bm->stateLock);
	return soc;
}

bool Cbetter::tryStopCharging() {
	// 已锁定且停充成功 → 复用锁定值，不重复写 EC。
	if (chargeState == State::Stopped)
		return true;

	// 首次停充信号时锁定「当前电量 + 1%」，之后不再跟随电量上涨。
	// SMC 写回调是串行的，lockedStop/chargeState 的读写无需额外加锁。
	if (lockedStop == 0) {
		uint32_t soc = currentChargePercent();
		uint32_t stop = (soc > 0) ? soc + 1 : 80;  // 读不到电量时用 80 兜底
		if (stop > 99) stop = 99;
		if (stop < 2) stop = 2;
		lockedStop = stop;
		SYSLOG("cbetter", "stop point locked at %u (soc=%u)", stop, soc);
	}

	bool ok = setChargeThreshold(lockedStop);
	chargeState = ok ? State::Stopped : State::Error;
	if (!ok)
		SYSLOG("cbetter", "stop failed (state=Error, stop=%u)", lockedStop);
	return ok;
}

bool Cbetter::tryResumeCharging() {
	// 硬件恢复成功之前，不要提前清除软件保存的 lockedStop：
	// 失败时 EC 可能仍保留旧阈值，保留 lockedStop 才能让下次停充重试复用同一阈值，
	// 保持软件状态与硬件状态一致。
	bool ok = setChargeThreshold(100);  // 恢复充满
	if (ok) {
		lockedStop = 0;
		chargeState = State::Idle;
		SYSLOG("cbetter", "resume full ok (state=Idle)");
	} else {
		chargeState = State::Error;
		SYSLOG("cbetter", "resume failed (state=Error, keep lockedStop=%u)", lockedStop);
	}
	return ok;
}

void Cbetter::injectBottomOcv() {
	// powerd 读的是 AppleSmartBattery 节点的 "BatteryData" 嵌套字典里的
	// "UsableBottomOcv"（开路电压 mV）和 "Dod0AtQualifiedQmax"（DOD0 支持标志）。
	// 黑苹果电量计没有这两个字段，powerd 报 "Invalid key for UsableBottomOcv" ->
	// SOC limit disabled -> 从不发 bvt0=1，停充逻辑收不到信号。
	//
	// 关键教训：BatteryData 是 AppleSmartBatteryManager 通过 setProperty 注册到
	// IORegistry 的字典，注册后已被冻结为 immutable。直接 setObject 会触发
	// "Trying to change a collection in the registry @OSCollection.cpp:70" panic。
	// 所以必须先 OSDictionary::withDictionary 复制（副本 mutable），在副本上补字段，
	// 再整体 setProperty 替换。系统驱动更新电量时也会整体覆盖，因此这里做成幂等：
	// 字段已存在就跳过，缺失才补，并由外层周期 timer 反复调用。
	g_ocvCalls++;

	auto iterator = IORegistryIterator::iterateOver(gIOServicePlane, kIORegistryIterateRecursively);
	auto name = OSString::withCString("AppleSmartBattery");
	if (iterator && name) {
		while (auto entry = iterator->getNextObject()) {
			if (entry->compareName(name)) {
				auto batteryData = OSDynamicCast(OSDictionary, entry->getProperty("BatteryData"));
				if (batteryData) {
					bool missingOcv = batteryData->getObject("UsableBottomOcv") == nullptr;
					bool missingDod0 = batteryData->getObject("Dod0AtQualifiedQmax") == nullptr;
					if (missingOcv || missingDod0) {
						auto copy = OSDictionary::withDictionary(batteryData);
						if (copy) {
							if (auto n = OSNumber::withNumber(14800ULL, 32)) {
								copy->setObject("UsableBottomOcv", n);
								n->release();
							}
							if (auto n = OSNumber::withNumber(0ULL, 32)) {
								copy->setObject("Dod0AtQualifiedQmax", n);
								n->release();
							}
							entry->setProperty("BatteryData", copy);
							copy->release();
							g_ocvHits++;
							DBGLOG("cbetter", "ocv inject: re-injected UsableBottomOcv=14800 + Dod0AtQualifiedQmax=0");
						}
					}
				} else {
					g_ocvMissing++;
					DBGLOG("cbetter", "ocv inject: BatteryData dict not found yet");
				}

				// 诊断属性：重启后 ioreg -rn AppleSmartBattery | grep OcvInject 可见
				if (auto n = OSNumber::withNumber(g_ocvCalls, 32)) {
					entry->setProperty("OcvInjectCalls", n);
					n->release();
				}
				if (auto n = OSNumber::withNumber(g_ocvHits, 32)) {
					entry->setProperty("OcvInjectHits", n);
					n->release();
				}
				if (auto n = OSNumber::withNumber(g_ocvMissing, 32)) {
					entry->setProperty("OcvInjectMissing", n);
					n->release();
				}

				break;
			}
		}
		iterator->release();
		name->release();
	} else {
		SYSLOG("cbetter", "ocv inject: failed to create iterator or name");
	}
}

SMC_RESULT BVT0::readAccess() {
	// bvt0 回显：返回当前 SOC limit 开关状态（由 update 写入的值）。
	// 1 = powerd 请求停充，0 = 恢复充电。
	return SmcSuccess;
}

SMC_RESULT BVT0::update(const SMC_DATA *src) {
	// powerd 通过写 bvt0（notifyDOD0StateToSMC:）下达 SOC limit 停充/恢复命令。
	// 该 key 在 Intel 黑苹果的 EC 上本不存在（写失败 0xe00002f0 → "SOC limit disabled"）。
	// 这里拦截写入，转成 Lenovo EC 的 BCSS 充电停止阈值。
	// 停充点只锁定一次：首次停充信号按「当前电量 +1%」锁定，之后不再跟随电量上涨。
	// 失败上抛：EC 写失败或读回不符时返回 SmcError，让 powerd 感知失败。
	uint8_t value = src[0];
	bool ok;
	if (value) {
		ok = Cbetter::tryStopCharging();
		SYSLOG("cbetter", "bvt0: stop %s", ok ? "ok" : "FAILED");
	} else {
		ok = Cbetter::tryResumeCharging();
		SYSLOG("cbetter", "bvt0: resume %s", ok ? "ok" : "FAILED");
	}
	if (!ok)
		return SmcError;
	return BatKey::update(src);
}

SMC_RESULT CHLS::readAccess() {
	// CHLS 回显：data[0]=socLimit、data[1]=drain/noChargeToFull（由 update 写入）。
	return SmcSuccess;
}

SMC_RESULT CHLS::update(const SMC_DATA *src) {
	// powerd 通过写 CHLS 下达 SOC limit 停充/恢复命令。
	// 结构（2 字节）：byte0 = socLimit（主开关），byte1 = (noChargeToFull<<1)|(drain&1)。
	// Intel 黑苹果 VirtualSMC 没注册该 key → 写失败 0xe00002f0 → "Failed to activate
	// SOC limit"。这里拦截写入，按 socLimit 转成 Lenovo EC 的 BCSS 充电停止阈值。
	// 停充点只锁定一次：首次停充信号按「当前电量 +1%」锁定，之后不再跟随电量上涨。
	// 失败上抛：EC 写失败或读回不符时返回 SmcError，让 powerd 感知失败。
	uint8_t socLimit = src[0];
	bool ok;
	if (socLimit) {
		ok = Cbetter::tryStopCharging();
		SYSLOG("cbetter", "chls: stop %s (byte1=%u)", ok ? "ok" : "FAILED", src[1]);
	} else {
		ok = Cbetter::tryResumeCharging();
		SYSLOG("cbetter", "chls: resume %s (byte1=%u)", ok ? "ok" : "FAILED", src[1]);
	}
	if (!ok)
		return SmcError;
	return BatKey::update(src);
}
