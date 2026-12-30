//
//  SMCBatteryManager.cpp
//  SMCBatteryManager
//
//  Copyright © 2018 usrsse2. All rights reserved.
//

#include "BatteryManager.hpp"
#include <Headers/kern_time.hpp>
#include <libkern/c++/OSNumber.h>

BatteryManager *BatteryManager::instance = nullptr;

OSDefineMetaClassAndStructors(BatteryManager, OSObject)

void BatteryInfo::validateData(int32_t id) {
	if (!state.designVoltage)
		state.designVoltage = DummyVoltage;
	if (state.powerUnitIsWatt) {
		auto mV = state.designVoltage;
		DBGLOG("binfo", "battery %d design voltage %d,%03d", id, mV / 1000, mV % 1000);
		if (designCapacity * 1000 / mV < 900) {
			SYSLOG("binfo", "battery %d reports mWh but uses mAh (%u)", id, designCapacity);
			state.powerUnitIsWatt = false;
		} else {
			designCapacity = designCapacity * 1000 / mV;
			state.lastFullChargeCapacity = state.lastFullChargeCapacity * 1000 / mV;
			state.designCapacityWarning = state.designCapacityWarning * 1000 / mV;
			state.designCapacityLow = state.designCapacityLow * 1000 / mV;
		}
	}

	if (designCapacity < state.lastFullChargeCapacity) {
		SYSLOG("binfo", "battery %d reports lower design capacity than maximum charged (%u/%u)", id,
			   designCapacity, state.lastFullChargeCapacity);
		if (state.lastFullChargeCapacity < ValueMax) {
			auto temp = designCapacity;
			designCapacity = state.lastFullChargeCapacity;
			state.lastFullChargeCapacity = temp;
		}
	}

	DBGLOG("binfo", "battery %d cycle count %u remaining capacity %u", id, cycle, state.lastFullChargeCapacity);
}

void BatteryManager::checkDevices() {
	if (timerEventSource == nullptr) {
		DBGLOG("bmgr", "WTF timerEventSource is null");
		return;
	}
	timerEventSource->cancelTimeout();

	DBGLOG("bmgr", "checkDevices");

	bool batteriesConnected = false;
	bool batteriesConnection[BatteryManagerState::MaxBatteriesSupported] {};
	bool calculatedACAdapterConnection[BatteryManagerState::MaxBatteriesSupported] {};

	for (uint32_t i = 0; i < batteriesCount; i++) {
		batteriesConnected |= batteriesConnection[i] = batteries[i].updateStaticStatus(&calculatedACAdapterConnection[i]);
		quickPollDisabled &= batteries[i].averageRateAvailable;
	}

	bool externalPowerConnected = false;
	for (uint32_t i = 0; i < adapterCount; i++)
		externalPowerConnected |= adapters[i].updateStatus();

	bool batteriesAreFull = false;
	if (batteriesConnected) {
		batteriesAreFull = true;
		for (uint32_t i = 0; i < batteriesCount; i++) {
			if (batteriesConnection[i]) {
				auto poll = atomic_load_explicit(&quickPoll, memory_order_acquire);
				batteriesAreFull = batteriesAreFull && batteries[i].updateRealTimeStatus(poll > 0);
			}
			if (!adapterCount && !externalPowerConnected)
				externalPowerConnected |= calculatedACAdapterConnection[i];
		}
	} else {
		// Safe to assume without batteries you need AC
		externalPowerConnected = true;
	}

	if (!initialCheckDevices || externalPowerConnected != prevExternalPowerConnected) {
		externalPowerNotify(externalPowerConnected);
		prevExternalPowerConnected = externalPowerConnected;
	}
	DBGLOG("bmgr", "status batteriesConnected %d externalPowerConnected %d batteriesAreFull %d", batteriesConnected, externalPowerConnected, batteriesAreFull);

	if (decrementQuickPoll()) {
		DBGLOG("bmgr", "quick poll");
		timerEventSource->setTimeoutMS(ACPIBattery::QuickPollInterval);
	} else {
		uint8_t timerDelta = (getCurrentTimeNs() - lastAccess) / (1000000 * ACPIBattery::QuickPollInterval);
		if (timerDelta < 55) {
			DBGLOG("bmgr", "sync normal poll");
			timerEventSource->setTimeoutMS(ACPIBattery::NormalPollInterval - (2 + timerDelta) * ACPIBattery::QuickPollInterval);
		} else {
			DBGLOG("bmgr", "normal poll");
			timerEventSource->setTimeoutMS(ACPIBattery::NormalPollInterval);
		}
	}
}

void BatteryManager::externalPowerNotify(bool status) {
	IOPMrootDomain *rd = IOACPIPlatformDevice::getPMRootDomain();
	rd->receivePowerNotification(kIOPMSetACAdaptorConnected | (kIOPMSetValue * status));
}

bool BatteryManager::decrementQuickPoll() {
	do {
		auto poll = atomic_load_explicit(&quickPoll, memory_order_acquire);
		if (poll <= 0)
			return false;

		if (atomic_compare_exchange_strong_explicit(&quickPoll, &poll, poll - 1, memory_order_release, memory_order_relaxed))
			return true;
	} while (1);
}

bool BatteryManager::findBatteries() {
	batteriesCount = 0;
	auto iterator = IORegistryIterator::iterateOver(gIOACPIPlane, kIORegistryIterateRecursively);
	auto pnp = OSString::withCString(ACPIBattery::PnpDeviceIdBattery);
	if (iterator) {
		while (auto entry = iterator->getNextObject()) {
			if (entry->compareName(pnp)) {
				auto device = OSDynamicCast(IOACPIPlatformDevice, entry);
				if (device) {
					DBGLOG("bmgr", "found ACPI PNP battery %s", safeString(entry->getName()));
					batteries[batteriesCount] = ACPIBattery(device, batteriesCount, stateLock, &state.btInfo[batteriesCount]);
					batteryNotifiers[batteriesCount] = device->registerInterest(gIOGeneralInterest, acpiNotification, this);
					if (!batteryNotifiers[batteriesCount]) {
						SYSLOG("bmgr", "battery find is unable to register interest for battery notifications");
						batteriesCount = 0;
						break;
					}

					batteriesCount++;
					if (batteriesCount >= BatteryManagerState::MaxBatteriesSupported)
						break;
				}
			}
		}
		iterator->release();
	} else {
		SYSLOG("bmgr", "battery find failed to iterate over acpi");
	}

	pnp->release();

	return batteriesCount > 0;
}

bool BatteryManager::findACAdapters() {
	adapterCount = 0;
	auto iterator = IORegistryIterator::iterateOver(gIOACPIPlane, kIORegistryIterateRecursively);
	auto pnp = OSString::withCString(ACPIACAdapter::PnpDeviceIdAcAdapter);
	if (iterator) {
		while (auto entry = iterator->getNextObject()) {
			if (entry->compareName(pnp)) {
				auto device = OSDynamicCast(IOACPIPlatformDevice, entry);
				if (device) {
					DBGLOG("bmgr", "found ACPI PNP adapter %s", safeString(entry->getName()));
					adapters[adapterCount] = ACPIACAdapter(device, adapterCount, stateLock, &state.acInfo[adapterCount]);
					adapterNotifiers[adapterCount] = device->registerInterest(gIOGeneralInterest, acpiNotification, this);
					if (!adapterNotifiers[adapterCount]) {
						SYSLOG("bmgr", "adapter find is unable to register interest for adapter notifications");
						adapterCount = 0;
						break;
					}

					adapterCount++;
					if (adapterCount >= BatteryManagerState::MaxAcAdaptersSupported)
						break;
				}
			}
		}
		iterator->release();
	} else {
		SYSLOG("bmgr", "adapter find failed to iterate over acpi");
	}

	pnp->release();

	return adapterCount > 0;
}

void BatteryManager::subscribe(PowerSourceInterestHandler h, void *t) {
	atomic_store_explicit(&handlerTarget, t, memory_order_release);
	atomic_store_explicit(&handler, h, memory_order_release);
}

IOReturn BatteryManager::acpiNotification(void *target, void *refCon, UInt32 messageType, IOService *provider, void *messageArgument, vm_size_t argSize) {
	if (messageType == kIOACPIMessageDeviceNotification) {
		DBGLOG("bmgr", "%s kIOACPIMessageDeviceNotification", safeString(provider->getName()));
		if (target == nullptr) {
			DBGLOG("bmgr", "target is null");
			return kIOReturnError;
		}
		
		auto self = OSDynamicCast(BatteryManager, reinterpret_cast<OSMetaClassBase*>(target));
		if (self == nullptr) {
			DBGLOG("bmgr", "target is not a BatteryManager");
			return kIOReturnError;
		}
		DBGLOG("bmgr", "%s received kIOACPIMessageDeviceNotification", safeString(provider->getName()));
		if (!BatteryManager::getShared()->quickPollDisabled)
			atomic_store_explicit(&self->quickPoll, ACPIBattery::QuickPollCount, memory_order_release);

		IOLockLock(self->mainLock);
		self->checkDevices();
		IOLockUnlock(self->mainLock);

		auto h = atomic_load_explicit(&self->handler, memory_order_acquire);
		if (h) h(atomic_load_explicit(&self->handlerTarget, memory_order_acquire));
	} else {
		DBGLOG("bmgr", "%s received %08X", safeString(provider->getName()), messageType);
	}
	return kIOReturnSuccess;
}

void BatteryManager::wake() {
	IOLockLock(mainLock);
	checkDevices();
	IOLockUnlock(mainLock);

	auto h = atomic_load_explicit(&handler, memory_order_acquire);
	if (h) h(atomic_load_explicit(&handlerTarget, memory_order_acquire));

	timerEventSource->enable();
}

void BatteryManager::sleep() {
	timerEventSource->disable();
}


bool BatteryManager::probe() {
	bool success = true;

	IOLockLock(mainLock);
	if (!workloop) {
		DBGLOG("bmgr", "probing battery manager");

		// ACPI presence is a requirement, wait for it.
		auto dict = IOService::nameMatching("AppleACPIPlatformExpert");
		if (!dict) {
			SYSLOG("bmgr", "failed to create acpi matching dictionary");
			return false;
		}
		
#if __MAC_OS_X_VERSION_MIN_REQUIRED < __MAC_10_6
		auto acpi = IOService::waitForService(dict);
		if (acpi)
			acpi->retain();
#else
		auto acpi = IOService::waitForMatchingService(dict);
		dict->release();
#endif

		if (!acpi) {
			SYSLOG("bmgr", "failed to wait for acpi");
			return false;
		}

		acpi->release();

		workloop = IOWorkLoop::workLoop();
		timerEventSource = IOTimerEventSource::timerEventSource(this, [](OSObject *object, IOTimerEventSource *sender) {
			auto bm = OSDynamicCast(BatteryManager, object);
			if (bm) {
				IOLockLock(bm->mainLock);
				bm->checkDevices();
				IOLockUnlock(bm->mainLock);
			}
		});
		if (!timerEventSource || !workloop) {
			SYSLOG("bmgr", "failed to create workloop or timer event source");
			success = false;
		}

		if (success && workloop->addEventSource(timerEventSource) != kIOReturnSuccess) {
			SYSLOG("bmgr", "failed to add timer event source");
			success = false;
		}
		
		// timerEventSource must exist before adding ACPI notification handler
		if (success && (!findBatteries() || !findACAdapters())) {
			//FIXME: we should work with battery, but without adapter,
			// but we should guarantee that we find adapter if it exists
			SYSLOG("bmgr", "failed to find batteries or adapters!");
			success = false;
		}
		
		DBGLOG("bmgr", "found %u AC adapters and %u batteries", adapterCount, batteriesCount);

		if (!success) {
			OSSafeReleaseNULL(workloop);
			OSSafeReleaseNULL(timerEventSource);
		}
	}
	IOLockUnlock(mainLock);

	return success;
}

void BatteryManager::start() {
	IOLockLock(mainLock);
	if (!initialCheckDevices) {
		checkDevices();
		initialCheckDevices = true;
	}
	IOLockUnlock(mainLock);

	// 延迟 15 秒恢复充电到满（等系统完全稳定，避免启动早期触发 SMI）。
	// 初始默认"充满 100%"：只有 powerd 发停充信号时，翻译官才动态设停充点。
	// 之后每 10 秒补一次 OCV 字段（系统驱动会覆盖 BatteryData，需要周期重注入）。
	if (workloop && !chargeThresholdTimer) {
		chargeThresholdTimer = IOTimerEventSource::timerEventSource(this, [](OSObject *object, IOTimerEventSource *sender) {
			auto bm = OSDynamicCast(BatteryManager, object);
			if (bm && sender) {
				if (!bm->chargeThresholdInitDone) {
					bm->setChargeThreshold(100);
					bm->injectBottomOcv();
					bm->chargeThresholdInitDone = true;
				} else {
					bm->injectBottomOcv();
				}
				// 首次 15s，之后每 10s 重注入
				sender->setTimeoutMS(bm->chargeThresholdInitDone ? 10000 : 15000);
			}
		});
		if (chargeThresholdTimer) {
			if (workloop->addEventSource(chargeThresholdTimer) == kIOReturnSuccess) {
				SYSLOG("bmgr", "charge threshold: scheduled in 15s, then OCV re-inject every 10s");
				chargeThresholdTimer->setTimeoutMS(15000);
			} else {
				OSSafeReleaseNULL(chargeThresholdTimer);
			}
		}
	}
}

bool BatteryManager::setChargeThreshold(uint32_t stopPercent) {
	SYSLOG("bmgr", "charge threshold: probing HKEY (LEN0268)");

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
		SYSLOG("bmgr", "charge threshold: HKEY (LEN0268) not found");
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

	// 读回验证：BCSS 写成功 + BCSG 读回成功 + 读回低 8 位 == 期望阈值，才算成功。
	bool ok = (result == kIOReturnSuccess) &&
	          (readResult == kIOReturnSuccess) &&
	          ((cur & 0xFF) == value);

	if (ok) {
		SYSLOG("bmgr", "charge threshold: BCSS(%u) ok, readback=%u", value, cur & 0xFF);
	} else {
		SYSLOG("bmgr", "charge threshold: BCSS failed (write=0x%x read=0x%x readback=%u expected=%u)", result, readResult, cur & 0xFF, value);
	}

	return ok;
}

uint32_t BatteryManager::currentChargePercent() {
	uint32_t soc = 0;
	IOSimpleLockLock(stateLock);
	if (batteriesCount > 0 && state.btInfo[0].connected) {
		auto &st = state.btInfo[0].state;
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
	IOSimpleLockUnlock(stateLock);
	return soc;
}

bool BatteryManager::tryStopCharging() {
	// 已锁定且停充成功 → 复用锁定值，不重复写 EC。
	if (translatorState == TranslatorState::Stopped)
		return true;

	// 首次停充信号时锁定「当前电量 + 1%」，之后不再跟随电量上涨。
	// SMC 写回调是串行的，lockedStop/translatorState 的读写无需额外加锁。
	if (lockedStop == 0) {
		uint32_t soc = currentChargePercent();
		uint32_t stop = (soc > 0) ? soc + 1 : 80;  // 读不到电量时用 80 兜底
		if (stop > 99) stop = 99;
		if (stop < 2) stop = 2;
		lockedStop = stop;
		SYSLOG("bmgr", "translator: stop point locked at %u (soc=%u)", stop, soc);
	}

	bool ok = setChargeThreshold(lockedStop);
	translatorState = ok ? TranslatorState::Stopped : TranslatorState::Error;
	if (!ok)
		SYSLOG("bmgr", "translator: stop failed (state=Error, stop=%u)", lockedStop);
	return ok;
}

bool BatteryManager::tryResumeCharging() {
	lockedStop = 0;
	bool ok = setChargeThreshold(100);  // 恢复充满
	translatorState = ok ? TranslatorState::Idle : TranslatorState::Error;
	if (!ok)
		SYSLOG("bmgr", "translator: resume failed (state=Error)");
	else
		SYSLOG("bmgr", "translator: resume full ok (state=Idle)");
	return ok;
}

void BatteryManager::injectBottomOcv() {
	// powerd 读的是 AppleSmartBattery 节点的 "BatteryData" 嵌套字典里的
	// "UsableBottomOcv"（开路电压 mV）和 "Dod0AtQualifiedQmax"（DOD0 支持标志）。
	// 黑苹果电量计没有这两个字段，powerd 报 "Invalid key for UsableBottomOcv" ->
	// SOC limit disabled -> 从不发 bvt0=1，翻译官收不到停充信号。
	//
	// 关键教训：BatteryData 是 AppleSmartBatteryManager 通过 setProperty 注册到
	// IORegistry 的字典，注册后已被冻结为 immutable。直接 setObject 会触发
	// "Trying to change a collection in the registry @OSCollection.cpp:70" panic。
	// 所以必须先 OSDictionary::withDictionary 复制（副本 mutable），在副本上补字段，
	// 再整体 setProperty 替换。系统驱动更新电量时也会整体覆盖，因此这里做成幂等：
	// 字段已存在就跳过，缺失才补，并由外层周期 timer 反复调用。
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
							DBGLOG("bmgr", "ocv inject: re-injected UsableBottomOcv=14800 + Dod0AtQualifiedQmax=0");
						}
					}
				} else {
					DBGLOG("bmgr", "ocv inject: BatteryData dict not found yet");
				}
				break;
			}
		}
		iterator->release();
		name->release();
	} else {
		SYSLOG("bmgr", "ocv inject: failed to create iterator or name");
	}
}

bool BatteryManager::batteriesConnected() {
	for (uint32_t i = 0; i < batteriesCount; i++)
		if (state.btInfo[i].connected)
			return true;
	return false;
}

bool BatteryManager::adaptersConnected() {
	if (adapterCount) {
		for (uint32_t i = 0; i < adapterCount; i++)
			if (state.acInfo[i].connected)
				return true;
	}
	else {
		for (uint32_t i = 0; i < batteriesCount; i++)
			if (state.btInfo[i].state.calculatedACAdapterConnected)
				return true;
	}
	return false;
}

bool BatteryManager::batteriesAreFull() {
	// I am not fully convinced we should assume that batteries are full when there are none, but so be it.
	for (uint32_t i = 0; i < batteriesCount; i++) {
		if (!state.btInfo[i].connected)
			continue;
		// 充电中或放电中 → 未满
		if ((state.btInfo[i].state.state & ACPIBattery::BSTStateMask) != ACPIBattery::BSTNotCharging)
			return false;
		// EC 因充电阈值暂停时也会报 NotCharging，但电量未达满容量，不应算"已满"。
		// 只有电量确实 >= 满容量才算满；容量数据无效时保守跳过（保留 NotCharging 判定）。
		uint32_t lastFull = state.btInfo[i].state.lastFullChargeCapacity;
		uint32_t remaining = state.btInfo[i].state.remainingCapacity;
		if (lastFull == 0 || lastFull == BatteryInfo::ValueUnknown || remaining == BatteryInfo::ValueUnknown)
			continue;
		if (remaining < lastFull)
			return false;
	}
	return true;
}

bool BatteryManager::externalPowerConnected() {
	// Firstly try real adapters
	for (uint32_t i = 0; i < adapterCount; i++)
		if (state.acInfo[i].connected)
			return true;

	// Then try calculated adapters
	bool hasBateries = false;
	for (uint32_t i = 0; i < batteriesCount; i++) {
		if (state.btInfo[i].connected) {
			// Ignore calculatedACAdapterConnected when real adapters exist!
			if (adapterCount == 0 && state.btInfo[i].state.calculatedACAdapterConnected)
				return true;
			hasBateries = true;
		}
	}

	// Safe to assume without batteries you need AC
	return hasBateries == false;
}

uint16_t BatteryManager::calculateBatteryStatus(size_t index) {
	return batteries[index].calculateBatteryStatus();
}

void BatteryManager::createShared() {
	if (instance)
		PANIC("bmgr", "attempted to allocate battery manager again");
	instance = new BatteryManager;
	if (!instance)
		PANIC("bmgr", "failed to allocate battery manager");
	instance->mainLock = IOLockAlloc();
	if (!instance->mainLock)
		PANIC("bmgr", "failed to allocate main battery manager lock");
	instance->stateLock = IOSimpleLockAlloc();
	if (!instance->stateLock)
		PANIC("bmgr", "failed to allocate state battery manager lock");

	atomic_init(&instance->quickPoll, 0);
	atomic_init(&instance->handlerTarget, nullptr);
	atomic_init(&instance->handler, nullptr);
}

