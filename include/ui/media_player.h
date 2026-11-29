#pragma once

#include "utils/image_utils.h"
#include "utils/worker_thread.h"
#include <atomic>
#include <cstdio>
#include <deque>
#include <memory>
#include <mutex>
#include <string>

namespace UI {

class MediaPlayer {
  public:
	MediaPlayer(const std::string &url, std::string title, const std::string &fallback);
	~MediaPlayer();

	bool update(u32 keys);
	void renderTop() const;
	void renderBottom() const;
	static size_t downloadLimit();

  private:
	enum class Status { LOADING, PLAYING, FINISHED, ERROR, DOWNLOAD_ERROR, SD_ERROR, TOO_LARGE };
	struct Download {
		~Download();
		std::mutex mutex;
		std::atomic<bool> cancelled{false};
		bool done = false;
		Status error = Status::DOWNLOAD_ERROR;
		std::string path;
		std::FILE *file = nullptr;
	};
	struct Frame {
		int64_t time = 0;
		Utils::Image::TiledData image;
		~Frame() { free(image.pixels); }
	};
	static void fetch(const std::shared_ptr<Download> &result, const std::string &url, const std::string &fallback);
	static const char *statusLabel(Status status);
	void play(std::FILE *file);

	std::string title;
	std::shared_ptr<Download> download;
	Utils::WorkerThread worker;
	std::atomic<Status> status{Status::LOADING};
	std::atomic<bool> stopping{false};
	bool paused = false;
	bool hasAudio = false;
	u64 started = 0;
	u64 pausedAt = 0;
	std::mutex framesMutex;
	std::deque<std::unique_ptr<Frame>> frames;
	C3D_Tex *texture = nullptr;
	int width = 0;
	int height = 0;
};

} // namespace UI
