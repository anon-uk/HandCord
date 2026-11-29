#pragma once

#include "utils/image_utils.h"
#include "utils/worker_thread.h"
#include <atomic>
#include <deque>
#include <memory>
#include <mutex>
#include <string>

namespace UI {

class MediaPlayer {
  public:
	explicit MediaPlayer(const std::string &url, std::string title);
	~MediaPlayer();

	bool update(u32 keys);
	void renderTop() const;
	void renderBottom() const;
	static size_t downloadLimit();

  private:
	struct Download {
		std::mutex mutex;
		bool done = false;
		std::string body;
	};
	struct Frame {
		int64_t time = 0;
		Utils::Image::TiledData image;
		~Frame() { free(image.pixels); }
	};
	enum class Status { LOADING, PLAYING, FINISHED, ERROR };

	void play(std::string body);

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
