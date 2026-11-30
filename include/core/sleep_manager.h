#pragma once

#include <3ds.h>
#include <atomic>
#include <cstdint>
#include <mutex>

namespace Core {

class SleepManager {
  public:
	static SleepManager &getInstance();

	void init();
	void shutdown();
	void update();
	void applySettings();

	// Triggers the 3DS hinge notification LED in the user's configured color.
	// Repeats smoothly when in lid-closed standby, or plays a single pulse when open.
	void triggerNotificationLed(bool previewOnce = false);
	void clearNotificationLed();

	bool isInStandby() const { return inStandby.load(); }

  private:
	SleepManager() = default;
	~SleepManager() = default;

	static void aptHookCallback(APT_HookType hook, void *param);
	void enterStandby();
	void exitStandby(bool clearLed);
	void relinquishToSystemSleep();

	bool ptmuReady = false;
	bool lcdReady = false;
	bool mcuReady = false;
	bool hookRegistered = false;
	aptHookCookie hookCookie;

	std::atomic<bool> inStandby{false};
	std::atomic<bool> relinquished{false};
	std::atomic<bool> ledActive{false};
	uint64_t standbyStartMs = 0;
	uint64_t lastBatteryCheckMs = 0;

	std::mutex mcuMutex;
};

} // namespace Core
