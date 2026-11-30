#pragma once

#include <atomic>
#include <cstddef>
#include <mutex>
#include <string>

namespace Core {

class Updater {
  public:
	enum class State {
		IDLE,
		CHECKING,
		UP_TO_DATE,
		UPDATE_AVAILABLE,
		DOWNLOADING,
		INSTALLING,
		SUCCESS,
		ERROR
	};

	struct Snapshot {
		State state = State::IDLE;
		std::string latestTag;
		std::string latestVersion;
		std::string releaseTitle;
		std::string releaseNotes;
		std::string errorMessage;
		size_t bytesDownloaded = 0;
		size_t bytesTotal = 0;
		bool isHomebrew = false;
	};

	static Updater &getInstance();

	void setExecutablePath(const std::string &path);
	void checkForUpdates(bool silent = false);
	void startUpdate();
	void cancelUpdate();
	void relaunchOrExit();

	Snapshot getSnapshot() const;
	bool hasUpdateAvailable() const;
	bool isBusy() const;

	static bool isNewerVersion(const std::string &remoteVer, const std::string &localVer);

  private:
	Updater() = default;
	~Updater() = default;

	void downloadAndInstall3dsx(const std::string &url);
	void downloadAndInstallCia(const std::string &url);
	std::string resolve3dsxTargetPath() const;

	mutable std::mutex mutex;
	State state = State::IDLE;
	std::string executablePath;
	std::string latestTag;
	std::string latestVersion;
	std::string releaseTitle;
	std::string releaseNotes;
	std::string ciaDownloadUrl;
	std::string threedsxDownloadUrl;
	std::string errorMessage;

	std::atomic<size_t> bytesDownloaded{0};
	std::atomic<size_t> bytesTotal{0};
	std::atomic<bool> cancelRequested{false};
};

} // namespace Core
