#include "core/sleep_manager.h"
#include "core/config.h"
#include "core/log.h"
#include "utils/redraw.h"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace Core {

namespace {

struct RgbColor {
	u8 r, g, b;
};

RgbColor ledColorForIndex(int index) {
	switch (index) {
	case 1: return {88, 101, 242};  // Discord Blurple
	case 2: return {255, 160, 0};   // Amber / Orange
	case 3: return {255, 48, 144};  // Pink
	case 4: return {0, 220, 255};   // Cyan
	case 0:
	default: return {0, 255, 0};    // StreetPass Green
	}
}

void buildPulsePattern(InfoLedPattern &pat, u8 r, u8 g, u8 b, bool repeat) {
	memset(&pat, 0, sizeof(pat));
	pat.delay = 0x04;                         // 0.25s per step
	pat.smoothing = 0x60;                     // Smooth StreetPass-like fade
	pat.loopDelay = repeat ? 0x20 : 0xFF;     // Repeat every 2s when closed; play once when open
	pat.blinkSpeed = 0x00;

	// 32-step smooth pulse curve (fade up, hold briefly, fade down, pause)
	static constexpr float ENVELOPE[32] = {
	    0.00f, 0.10f, 0.25f, 0.45f, 0.68f, 0.88f, 1.00f, 1.00f,
	    1.00f, 1.00f, 0.88f, 0.68f, 0.45f, 0.25f, 0.10f, 0.00f,
	    0.00f, 0.00f, 0.00f, 0.00f, 0.00f, 0.00f, 0.00f, 0.00f,
	    0.00f, 0.00f, 0.00f, 0.00f, 0.00f, 0.00f, 0.00f, 0.00f,
	};
	for (int i = 0; i < 32; ++i) {
		pat.redPattern[i] = (u8)std::round(r * ENVELOPE[i]);
		pat.greenPattern[i] = (u8)std::round(g * ENVELOPE[i]);
		pat.bluePattern[i] = (u8)std::round(b * ENVELOPE[i]);
	}
}

} // namespace

SleepManager &SleepManager::getInstance() {
	static SleepManager instance;
	return instance;
}

void SleepManager::init() {
	ptmuReady = R_SUCCEEDED(ptmuInit());
	lcdReady = R_SUCCEEDED(gspLcdInit());
	mcuReady = R_SUCCEEDED(mcuHwcInit());

	Logger::log("[SleepManager] init ptmu=%d lcd=%d mcu=%d", ptmuReady ? 1 : 0, lcdReady ? 1 : 0, mcuReady ? 1 : 0);

	aptHook(&hookCookie, aptHookCallback, this);
	hookRegistered = true;

	applySettings();
}

void SleepManager::shutdown() {
	if (inStandby.load() || relinquished.load()) {
		exitStandby(true);
	} else {
		clearNotificationLed();
	}
	aptSetSleepAllowed(true);
	osSetSpeedupEnable(true);

	if (hookRegistered) {
		aptUnhook(&hookCookie);
		hookRegistered = false;
	}
	if (mcuReady) {
		mcuHwcExit();
		mcuReady = false;
	}
	if (lcdReady) {
		gspLcdExit();
		lcdReady = false;
	}
	if (ptmuReady) {
		ptmuExit();
		ptmuReady = false;
	}
}

void SleepManager::aptHookCallback(APT_HookType hook, void *param) {
	auto *self = static_cast<SleepManager *>(param);
	if (!self) {
		return;
	}
	if (hook == APTHOOK_ONWAKEUP || hook == APTHOOK_ONRESTORE) {
		self->exitStandby(true);
		self->applySettings();
	} else if (hook == APTHOOK_ONEXIT) {
		self->exitStandby(true);
		aptSetSleepAllowed(true);
	}
}

void SleepManager::applySettings() {
	bool standbyEnabled = Config::getInstance().isLidStandbyEnabled() && ptmuReady && lcdReady;
	if (!relinquished.load()) {
		aptSetSleepAllowed(!standbyEnabled);
	}
	if (!standbyEnabled && inStandby.load()) {
		exitStandby(false);
	}
}

void SleepManager::enterStandby() {
	inStandby.store(true);
	relinquished.store(false);
	standbyStartMs = osGetTime();
	lastBatteryCheckMs = standbyStartMs;

	if (lcdReady) {
		GSPLCD_PowerOffAllBacklights();
	}
	osSetSpeedupEnable(false);
	if (mcuReady) {
		std::lock_guard<std::mutex> lock(mcuMutex);
		MCUHWC_SetPowerLedState(LED_SLEEP_MODE);
	}
	Logger::log("[SleepManager] Entered lid-closed standby (timeout=%d min)",
	            Config::getInstance().getLidStandbyMinutes());
}

void SleepManager::exitStandby(bool clearLed) {
	bool wasStandby = inStandby.exchange(false);
	bool wasRelinquished = relinquished.exchange(false);

	if (lcdReady && (wasStandby || wasRelinquished)) {
		GSPLCD_PowerOnAllBacklights();
	}
	osSetSpeedupEnable(true);
	if (mcuReady && (wasStandby || wasRelinquished)) {
		std::lock_guard<std::mutex> lock(mcuMutex);
		MCUHWC_SetPowerLedState(LED_NORMAL);
	}
	if (clearLed && ledActive.load()) {
		clearNotificationLed();
	}
	if (wasStandby || wasRelinquished) {
		Logger::log("[SleepManager] Exited lid-closed standby");
		Utils::requestRedraw();
	}
}

void SleepManager::relinquishToSystemSleep() {
	Logger::log("[SleepManager] Standby timeout/low battery reached — relinquishing control to 3DS OS sleep");
	inStandby.store(false);
	relinquished.store(true);

	if (mcuReady) {
		std::lock_guard<std::mutex> lock(mcuMutex);
		MCUHWC_SetPowerLedState(LED_NORMAL);
	}
	// Relinquish sleep lock so the 3DS enters genuine low-power hardware sleep immediately.
	aptSetSleepAllowed(true);
	APT_SleepIfShellClosed();
}

void SleepManager::update() {
	if (!ptmuReady) {
		return;
	}

	u8 shellOpen = 1;
	if (R_FAILED(PTMU_GetShellState(&shellOpen))) {
		return;
	}

	auto &cfg = Config::getInstance();
	bool standbyEnabled = cfg.isLidStandbyEnabled() && lcdReady;

	if (shellOpen == 0) {
		// Lid is closed.
		if (standbyEnabled && !inStandby.load() && !relinquished.load()) {
			enterStandby();
			return;
		}
		if (inStandby.load()) {
			uint64_t now = osGetTime();
			int timeoutMins = cfg.getLidStandbyMinutes();
			if (timeoutMins > 0) {
				uint64_t limitMs = (uint64_t)timeoutMins * 60000ULL;
				if (now >= standbyStartMs && (now - standbyStartMs) >= limitMs) {
					relinquishToSystemSleep();
					return;
				}
			}
			// Safety cutoff: if battery is critically low and not charging, hand back to OS sleep.
			if (now - lastBatteryCheckMs >= 15000ULL) {
				lastBatteryCheckMs = now;
				u8 battLevel = 5;
				u8 charging = 0;
				if (R_SUCCEEDED(PTMU_GetBatteryLevel(&battLevel)) &&
				    R_SUCCEEDED(PTMU_GetBatteryChargeState(&charging))) {
					if (battLevel <= 1 && charging == 0) {
						relinquishToSystemSleep();
						return;
					}
				}
			}
		}
	} else {
		// Lid is open.
		if (inStandby.load() || relinquished.load()) {
			exitStandby(true);
			applySettings();
		} else if (ledActive.load() && hidKeysDown() != 0) {
			clearNotificationLed();
		}
	}
}

void SleepManager::triggerNotificationLed(bool previewOnce) {
	if (!mcuReady) {
		return;
	}
	auto &cfg = Config::getInstance();
	if (!previewOnce && !cfg.isNotificationLedEnabled()) {
		return;
	}
	RgbColor col = ledColorForIndex(cfg.getNotificationLedColor());
	bool repeat = !previewOnce && inStandby.load();

	InfoLedPattern pat;
	buildPulsePattern(pat, col.r, col.g, col.b, repeat);

	std::lock_guard<std::mutex> lock(mcuMutex);
	if (R_SUCCEEDED(MCUHWC_SetInfoLedPattern(&pat))) {
		ledActive.store(true);
	}
}

void SleepManager::clearNotificationLed() {
	if (!mcuReady) {
		return;
	}
	InfoLedPattern off;
	memset(&off, 0, sizeof(off));
	off.loopDelay = 0xFF;

	std::lock_guard<std::mutex> lock(mcuMutex);
	MCUHWC_SetInfoLedPattern(&off);
	ledActive.store(false);
}

} // namespace Core
