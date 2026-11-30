#include "core/updater.h"
#include "core/config.h"
#include "core/i18n.h"
#include "core/log.h"
#include "network/http_client.h"
#include "network/network_manager.h"
#include "ui/screen_manager.h"
#include "utils/json_utils.h"
#include "utils/redraw.h"
#include <3ds.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <rapidjson/document.h>
#include <sys/stat.h>
#include <vector>

namespace Core {

namespace {

constexpr const char *GITHUB_LATEST_RELEASE_API = "https://api.github.com/repos/anon-uk/HandCord/releases/latest";
constexpr size_t MIN_VALID_BINARY_BYTES = 100 * 1024;
constexpr size_t CIA_WRITE_BUFFER_SIZE = 64 * 1024;

std::string stripLeadingV(const std::string &tag) {
	if (!tag.empty() && (tag[0] == 'v' || tag[0] == 'V')) {
		return tag.substr(1);
	}
	return tag;
}

void parseSemver(const std::string &ver, int &maj, int &min, int &pat) {
	maj = min = pat = 0;
	std::string clean = stripLeadingV(ver);
	const char *p = clean.c_str();
	char *end = nullptr;
	maj = (int)std::strtol(p, &end, 10);
	if (end && *end == '.') {
		p = end + 1;
		min = (int)std::strtol(p, &end, 10);
		if (end && *end == '.') {
			p = end + 1;
			pat = (int)std::strtol(p, &end, 10);
		}
	}
}

bool endsWithIgnoreCase(const std::string &str, const char *suffix) {
	size_t slen = strlen(suffix);
	if (str.size() < slen) {
		return false;
	}
	return strncasecmp(str.c_str() + (str.size() - slen), suffix, slen) == 0;
}

} // namespace

Updater &Updater::getInstance() {
	static Updater instance;
	return instance;
}

void Updater::setExecutablePath(const std::string &path) {
	std::lock_guard<std::mutex> lock(mutex);
	executablePath = path;
}

bool Updater::isNewerVersion(const std::string &remoteVer, const std::string &localVer) {
	int rMaj = 0, rMin = 0, rPat = 0;
	int lMaj = 0, lMin = 0, lPat = 0;
	parseSemver(remoteVer, rMaj, rMin, rPat);
	parseSemver(localVer, lMaj, lMin, lPat);
	if (rMaj != lMaj) return rMaj > lMaj;
	if (rMin != lMin) return rMin > lMin;
	return rPat > lPat;
}

Updater::Snapshot Updater::getSnapshot() const {
	std::lock_guard<std::mutex> lock(mutex);
	Snapshot s;
	s.state = state;
	s.latestTag = latestTag;
	s.latestVersion = latestVersion;
	s.releaseTitle = releaseTitle;
	s.releaseNotes = releaseNotes;
	s.errorMessage = errorMessage;
	s.bytesDownloaded = bytesDownloaded.load();
	s.bytesTotal = bytesTotal.load();
	s.isHomebrew = envIsHomebrew();
	return s;
}

bool Updater::hasUpdateAvailable() const {
	std::lock_guard<std::mutex> lock(mutex);
	return state == State::UPDATE_AVAILABLE;
}

bool Updater::isBusy() const {
	std::lock_guard<std::mutex> lock(mutex);
	return state == State::CHECKING || state == State::DOWNLOADING || state == State::INSTALLING;
}

void Updater::checkForUpdates(bool silent) {
	{
		std::lock_guard<std::mutex> lock(mutex);
		if (state == State::CHECKING || state == State::DOWNLOADING || state == State::INSTALLING) {
			return;
		}
		state = State::CHECKING;
		errorMessage.clear();
		bytesDownloaded.store(0);
		bytesTotal.store(0);
	}
	Utils::requestRedraw();

	Network::HttpRequest req;
	req.url = GITHUB_LATEST_RELEASE_API;
	req.method = "GET";
	req.headers = {{"Accept", "application/vnd.github+json"}, {"User-Agent", APP_USER_AGENT}};
	req.timeoutSeconds = 20;

	bool queued = Network::NetworkManager::getInstance().enqueue(
	    std::move(req), Network::RequestPriority::INTERACTIVE, [this, silent](const Network::HttpResponse &resp) {
		    if (!resp.success || resp.statusCode < 200 || resp.statusCode >= 300) {
			    Logger::log("[Updater] Release check failed: HTTP %ld (%s)", resp.statusCode, resp.error.c_str());
			    {
				    std::lock_guard<std::mutex> lock(mutex);
				    if (silent) {
					    state = State::IDLE;
				    } else {
					    state = State::ERROR;
					    errorMessage = TR("updater.check_failed");
				    }
			    }
			    Utils::requestRedraw();
			    return;
		    }

		    rapidjson::Document doc;
		    doc.Parse(resp.body.c_str());
		    if (doc.HasParseError() || !doc.IsObject()) {
			    {
				    std::lock_guard<std::mutex> lock(mutex);
				    state = silent ? State::IDLE : State::ERROR;
				    errorMessage = TR("updater.parse_failed");
			    }
			    Utils::requestRedraw();
			    return;
		    }

		    std::string tag = Utils::Json::getString(doc, "tag_name");
		    std::string title = Utils::Json::getString(doc, "name");
		    std::string body = Utils::Json::getString(doc, "body");
		    std::string version = stripLeadingV(tag);

		    // Prefer attached release assets if present; otherwise use raw.githubusercontent.com/<tag>/downloads/
		    std::string ciaUrl;
		    std::string dsxUrl;
		    if (doc.HasMember("assets") && doc["assets"].IsArray()) {
			    for (const auto &asset : doc["assets"].GetArray()) {
				    if (!asset.IsObject()) continue;
				    std::string name = Utils::Json::getString(asset, "name");
				    std::string dl = Utils::Json::getString(asset, "browser_download_url");
				    if (dl.empty()) continue;
				    if (endsWithIgnoreCase(name, ".cia")) {
					    ciaUrl = dl;
				    } else if (endsWithIgnoreCase(name, ".3dsx")) {
					    dsxUrl = dl;
				    }
			    }
		    }
		    if (ciaUrl.empty() && !tag.empty()) {
			    ciaUrl = "https://raw.githubusercontent.com/anon-uk/HandCord/" + tag + "/downloads/HandCord.cia";
		    }
		    if (dsxUrl.empty() && !tag.empty()) {
			    dsxUrl = "https://raw.githubusercontent.com/anon-uk/HandCord/" + tag + "/downloads/HandCord.3dsx";
		    }

		    bool newer = !version.empty() && isNewerVersion(version, APP_VERSION);
		    Logger::log("[Updater] Local=%s Remote=%s newer=%d", APP_VERSION, version.c_str(), newer ? 1 : 0);

		    {
			    std::lock_guard<std::mutex> lock(mutex);
			    latestTag = tag;
			    latestVersion = version;
			    releaseTitle = title.empty() ? ("HandCord " + tag) : title;
			    releaseNotes = body;
			    ciaDownloadUrl = ciaUrl;
			    threedsxDownloadUrl = dsxUrl;
			    state = newer ? State::UPDATE_AVAILABLE : State::UP_TO_DATE;
		    }

		    if (newer && silent) {
			    UI::ScreenManager::getInstance().showToast(
			        Core::I18n::format(TR("updater.available_toast"), tag));
		    }
		    Utils::requestRedraw();
	    });

	if (!queued) {
		std::lock_guard<std::mutex> lock(mutex);
		state = silent ? State::IDLE : State::ERROR;
		errorMessage = TR("updater.check_failed");
		Utils::requestRedraw();
	}
}

void Updater::cancelUpdate() {
	cancelRequested.store(true);
}

std::string Updater::resolve3dsxTargetPath() const {
	if (!executablePath.empty() && endsWithIgnoreCase(executablePath, ".3dsx")) {
		if (executablePath.rfind("sdmc:/", 0) == 0) {
			return executablePath;
		}
		if (executablePath[0] == '/') {
			return "sdmc:" + executablePath;
		}
	}
	struct stat st = {0};
	if (stat("sdmc:/3ds/HandCord/HandCord.3dsx", &st) == 0) {
		return "sdmc:/3ds/HandCord/HandCord.3dsx";
	}
	return "sdmc:/3ds/HandCord.3dsx";
}

void Updater::startUpdate() {
	std::string url;
	bool homebrew = envIsHomebrew();
	{
		std::lock_guard<std::mutex> lock(mutex);
		if (state != State::UPDATE_AVAILABLE && state != State::ERROR) {
			return;
		}
		url = homebrew ? threedsxDownloadUrl : ciaDownloadUrl;
		if (url.empty()) {
			state = State::ERROR;
			errorMessage = TR("updater.no_url");
			Utils::requestRedraw();
			return;
		}
		state = State::DOWNLOADING;
		errorMessage.clear();
		bytesDownloaded.store(0);
		bytesTotal.store(0);
		cancelRequested.store(false);
	}
	Utils::requestRedraw();

	if (homebrew) {
		downloadAndInstall3dsx(url);
	} else {
		downloadAndInstallCia(url);
	}
}

void Updater::downloadAndInstall3dsx(const std::string &url) {
	std::string targetPath = resolve3dsxTargetPath();
	std::string tmpPath = targetPath + ".tmp";

	struct stat st = {0};
	if (stat("sdmc:/3ds", &st) == -1) {
		mkdir("sdmc:/3ds", 0700);
	}

	FILE *rawFile = fopen(tmpPath.c_str(), "wb");
	if (!rawFile) {
		std::lock_guard<std::mutex> lock(mutex);
		state = State::ERROR;
		errorMessage = TR("updater.sd_error");
		Utils::requestRedraw();
		return;
	}
	auto filePtr = std::shared_ptr<FILE>(rawFile, [](FILE *f) {
		if (f) fclose(f);
	});
	auto writeFailed = std::make_shared<bool>(false);
	auto magicBuf = std::make_shared<std::string>();

	Network::HttpRequest req;
	req.url = url;
	req.method = "GET";
	req.headers = {{"User-Agent", APP_USER_AGENT}};
	req.timeoutSeconds = 300;
	req.bodyWriter = [this, filePtr, writeFailed, magicBuf](const char *data, size_t len) -> size_t {
		if (cancelRequested.load() || *writeFailed) {
			return 0;
		}
		if (magicBuf->size() < 4) {
			size_t need = 4 - magicBuf->size();
			magicBuf->append(data, std::min(need, len));
		}
		size_t written = fwrite(data, 1, len, filePtr.get());
		if (written != len) {
			*writeFailed = true;
			return 0;
		}
		return written;
	};
	req.progressCallback = [this](size_t received, size_t total) {
		bytesDownloaded.store(received);
		if (total > 0) {
			bytesTotal.store(total);
		}
		Utils::requestRedraw();
	};

	bool queued = Network::NetworkManager::getInstance().enqueue(
	    std::move(req), Network::RequestPriority::BACKGROUND,
	    [this, filePtr, writeFailed, magicBuf, targetPath, tmpPath](const Network::HttpResponse &resp) mutable {
		    filePtr.reset();

		    if (cancelRequested.load()) {
			    remove(tmpPath.c_str());
			    std::lock_guard<std::mutex> lock(mutex);
			    state = State::UPDATE_AVAILABLE;
			    Utils::requestRedraw();
			    return;
		    }

		    bool valid = resp.success && resp.statusCode >= 200 && resp.statusCode < 300 && !(*writeFailed) &&
		                 resp.received >= MIN_VALID_BINARY_BYTES && magicBuf->size() == 4 &&
		                 memcmp(magicBuf->data(), "3DSX", 4) == 0;
		    if (!valid) {
			    Logger::log("[Updater] 3DSX download failed/invalid: HTTP %ld bytes=%zu", resp.statusCode,
			                resp.received);
			    remove(tmpPath.c_str());
			    std::lock_guard<std::mutex> lock(mutex);
			    state = State::ERROR;
			    errorMessage = TR("updater.download_failed");
			    Utils::requestRedraw();
			    return;
		    }

		    {
			    std::lock_guard<std::mutex> lock(mutex);
			    state = State::INSTALLING;
		    }
		    Utils::requestRedraw();

		    std::string bakPath = targetPath + ".bak";
		    remove(bakPath.c_str());
		    bool hadExisting = (rename(targetPath.c_str(), bakPath.c_str()) == 0);
		    if (rename(tmpPath.c_str(), targetPath.c_str()) == 0) {
			    if (hadExisting) {
				    remove(bakPath.c_str());
			    }
			    Logger::log("[Updater] 3DSX updated successfully at %s", targetPath.c_str());
			    std::lock_guard<std::mutex> lock(mutex);
			    state = State::SUCCESS;
		    } else {
			    if (hadExisting) {
				    rename(bakPath.c_str(), targetPath.c_str());
			    }
			    remove(tmpPath.c_str());
			    std::lock_guard<std::mutex> lock(mutex);
			    state = State::ERROR;
			    errorMessage = TR("updater.install_failed");
		    }
		    Utils::requestRedraw();
	    });

	if (!queued) {
		filePtr.reset();
		remove(tmpPath.c_str());
		std::lock_guard<std::mutex> lock(mutex);
		state = State::ERROR;
		errorMessage = TR("updater.download_failed");
		Utils::requestRedraw();
	}
}

void Updater::downloadAndInstallCia(const std::string &url) {
	struct CiaStream {
		bool amInitialized = false;
		bool active = false;
		bool failed = false;
		Handle handle = 0;
		u64 offset = 0;
		std::vector<uint8_t> buf;

		bool start() {
			if (R_FAILED(amInit())) {
				Logger::log("[Updater] amInit failed");
				return false;
			}
			amInitialized = true;
			Result rc = AM_StartCiaInstall(MEDIATYPE_SD, &handle);
			if (R_FAILED(rc)) {
				Logger::log("[Updater] AM_StartCiaInstall failed: 0x%08lX", (unsigned long)rc);
				amExit();
				amInitialized = false;
				return false;
			}
			buf.reserve(CIA_WRITE_BUFFER_SIZE);
			active = true;
			return true;
		}

		bool flush() {
			if (!active || buf.empty()) {
				return true;
			}
			u32 written = 0;
			Result rc = FSFILE_Write(handle, &written, offset, buf.data(), (u32)buf.size(), FS_WRITE_FLUSH);
			if (R_FAILED(rc) || written != buf.size()) {
				Logger::log("[Updater] FSFILE_Write failed: 0x%08lX (%lu/%zu)", (unsigned long)rc,
				            (unsigned long)written, buf.size());
				failed = true;
				return false;
			}
			offset += written;
			buf.clear();
			return true;
		}

		bool append(const char *data, size_t len) {
			if (!active || failed) {
				return false;
			}
			const uint8_t *p = reinterpret_cast<const uint8_t *>(data);
			size_t rem = len;
			while (rem > 0) {
				size_t space = CIA_WRITE_BUFFER_SIZE - buf.size();
				size_t take = std::min(space, rem);
				buf.insert(buf.end(), p, p + take);
				p += take;
				rem -= take;
				if (buf.size() >= CIA_WRITE_BUFFER_SIZE) {
					if (!flush()) {
						return false;
					}
				}
			}
			return true;
		}

		bool finish() {
			if (!active) {
				return false;
			}
			bool ok = !failed && flush();
			if (ok) {
				Result rc = AM_FinishCiaInstall(handle);
				if (R_FAILED(rc)) {
					Logger::log("[Updater] AM_FinishCiaInstall failed: 0x%08lX", (unsigned long)rc);
					ok = false;
				}
			} else {
				AM_CancelCIAInstall(handle);
			}
			active = false;
			if (amInitialized) {
				amExit();
				amInitialized = false;
			}
			return ok;
		}

		void cancel() {
			if (active) {
				AM_CancelCIAInstall(handle);
				active = false;
			}
			if (amInitialized) {
				amExit();
				amInitialized = false;
			}
		}

		~CiaStream() { cancel(); }
	};

	auto stream = std::make_shared<CiaStream>();
	if (!stream->start()) {
		std::lock_guard<std::mutex> lock(mutex);
		state = State::ERROR;
		errorMessage = TR("updater.am_error");
		Utils::requestRedraw();
		return;
	}

	Network::HttpRequest req;
	req.url = url;
	req.method = "GET";
	req.headers = {{"User-Agent", APP_USER_AGENT}};
	req.timeoutSeconds = 300;
	req.bodyWriter = [this, stream](const char *data, size_t len) -> size_t {
		if (cancelRequested.load() || stream->failed) {
			return 0;
		}
		if (!stream->append(data, len)) {
			return 0;
		}
		return len;
	};
	req.progressCallback = [this](size_t received, size_t total) {
		bytesDownloaded.store(received);
		if (total > 0) {
			bytesTotal.store(total);
		}
		Utils::requestRedraw();
	};

	bool queued = Network::NetworkManager::getInstance().enqueue(
	    std::move(req), Network::RequestPriority::BACKGROUND,
	    [this, stream](const Network::HttpResponse &resp) {
		    if (cancelRequested.load()) {
			    stream->cancel();
			    std::lock_guard<std::mutex> lock(mutex);
			    state = State::UPDATE_AVAILABLE;
			    Utils::requestRedraw();
			    return;
		    }

		    bool downloadOk = resp.success && resp.statusCode >= 200 && resp.statusCode < 300 && !stream->failed &&
		                      resp.received >= MIN_VALID_BINARY_BYTES;
		    if (!downloadOk) {
			    Logger::log("[Updater] CIA download failed: HTTP %ld bytes=%zu", resp.statusCode, resp.received);
			    stream->cancel();
			    std::lock_guard<std::mutex> lock(mutex);
			    state = State::ERROR;
			    errorMessage = TR("updater.download_failed");
			    Utils::requestRedraw();
			    return;
		    }

		    {
			    std::lock_guard<std::mutex> lock(mutex);
			    state = State::INSTALLING;
		    }
		    Utils::requestRedraw();

		    if (stream->finish()) {
			    Logger::log("[Updater] CIA installed successfully (%zu bytes)", resp.received);
			    std::lock_guard<std::mutex> lock(mutex);
			    state = State::SUCCESS;
		    } else {
			    std::lock_guard<std::mutex> lock(mutex);
			    state = State::ERROR;
			    errorMessage = TR("updater.install_failed");
		    }
		    Utils::requestRedraw();
	    });

	if (!queued) {
		stream->cancel();
		std::lock_guard<std::mutex> lock(mutex);
		state = State::ERROR;
		errorMessage = TR("updater.download_failed");
		Utils::requestRedraw();
	}
}

void Updater::relaunchOrExit() {
	if (!envIsHomebrew()) {
		u64 titleId = 0x00040000048C0D00ULL;
		APT_GetProgramID(&titleId);
		if (R_SUCCEEDED(APT_PrepareToDoApplicationJump(0, titleId, MEDIATYPE_SD))) {
			APT_DoApplicationJump(nullptr, 0, nullptr);
		}
	}
	UI::ScreenManager::getInstance().requestAppExit();
}

} // namespace Core
