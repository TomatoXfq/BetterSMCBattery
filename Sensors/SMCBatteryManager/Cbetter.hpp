//
//  Cbetter.hpp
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

#ifndef Cbetter_hpp
#define Cbetter_hpp

#include <stdint.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>

#include "KeyImplementations.hpp"

class Cbetter {
public:
	enum class State : uint8_t {
		Idle = 0,
		Stopped = 1,
		Error = 2
	};

	/**
	 *  Start the boot-time full-charge restore and periodic OCV re-injection.
	 *  First fire is 15s after boot, then OCV is re-injected every 10s.
	 *  owner keeps the timer retained for the lifetime of the battery manager.
	 */
	static void initialize(IOWorkLoop *workloop, OSObject *owner);

	/**
	 *  Set the Lenovo HKEY BCSS charging stop threshold.
	 *  stopPercent 1-99 sets the stop threshold; >=100 restores full charge
	 *  (the EC uses 0 for "charge to 100%").
	 *  @return true if the BCSS write succeeded and the BCSG readback matched.
	 */
	static bool setChargeThreshold(uint32_t stopPercent);

	/**
	 *  Stop charging: locks "current SOC + 1%" on the first signal and reuses it.
	 *  Success -> Stopped, failure -> Error (never silently Stopped).
	 */
	static bool tryStopCharging();

	/**
	 *  Resume full charging: clears the lock and writes BCSS(100).
	 *  Success -> Idle, failure -> Error.
	 */
	static bool tryResumeCharging();

	/**
	 *  Inject AppleSmartBattery BatteryData["UsableBottomOcv"] and
	 *  ["Dod0AtQualifiedQmax"] so powerd can activate SOC limit.
	 */
	static void injectBottomOcv();

	/**
	 *  Current battery charge level in percent (0 if unknown).
	 *  Must not hold the battery manager state lock.
	 */
	static uint32_t currentChargePercent();

private:
	/**
	 *  Maximum number of boot-restore retries before giving up (15s each).
	 */
	static constexpr int kInitMaxRetries = 10;

	/**
	 *  Locked stop point (0 = unlocked). Locked on the first stop signal,
	 *  cleared on resume. Guarded by the serialized SMC write path.
	 */
	static uint32_t lockedStop;

	/**
	 *  Charging control state. Guarded by the serialized SMC write path.
	 */
	static State chargeState;

	/**
	 *  Boot-restore retry counter.
	 */
	static int initRetries;

	/**
	 *  Whether the one-time boot full-charge restore has completed.
	 */
	static bool initDone;

	/**
	 *  Periodic timer for boot restore + OCV re-injection.
	 */
	static IOTimerEventSource *timer;
};

/**
 *  bvt0 / CHLS: powerd SOC-limit command entry points.
 *  These were extracted from KeyImplementations so that BNCR/BTLC (reporting
 *  keys) stay separate from the charging-threshold control path.
 */
class BVT0 : public BatKey {
protected:
	SMC_RESULT readAccess() override;
	SMC_RESULT update(const SMC_DATA *src) override;
};

class CHLS : public BatKey {
protected:
	SMC_RESULT readAccess() override;
	SMC_RESULT update(const SMC_DATA *src) override;
};

#endif /* Cbetter_hpp */
