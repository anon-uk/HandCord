#include "ui/media_player.h"
#include "core/i18n.h"
#include "core/config.h"
#include "network/network_manager.h"
#include "ui/screen_manager.h"
#include "utils/media_decoder.h"
#include "utils/redraw.h"
#include "utils/sound_player.h"
#include "utils/system_utils.h"
#include <algorithm>
#include <cstring>

namespace UI {
namespace {

constexpr int CHANNEL = 2;
constexpr int AUDIO_SAMPLES = 1024;
constexpr int AUDIO_SLOTS = 8;
constexpr int VIDEO_SLOTS = 6;

class AudioQueue {
  public:
	explicit AudioQueue(bool enabled) {
		if (!enabled) {
			return;
		}
		samples = static_cast<int16_t *>(linearAlloc(AUDIO_SLOTS * AUDIO_SAMPLES * sizeof(int16_t)));
		if (!samples) {
			return;
		}
		ndspChnReset(CHANNEL);
		ndspChnSetInterp(CHANNEL, NDSP_INTERP_LINEAR);
		ndspChnSetRate(CHANNEL, Utils::Media::SAMPLE_RATE);
		ndspChnSetFormat(CHANNEL, NDSP_FORMAT_MONO_PCM16);
		float mix[12] = {1.0f, 1.0f};
		ndspChnSetMix(CHANNEL, mix);
	}
	~AudioQueue() {
		if (samples) {
			ndspChnWaveBufClear(CHANNEL);
			linearFree(samples);
		}
	}

	bool ready() const { return samples != nullptr; }

	bool busy() const {
		return std::any_of(slots, slots + AUDIO_SLOTS, [](const ndspWaveBuf &buf) {
			return buf.status == NDSP_WBUF_PLAYING || buf.status == NDSP_WBUF_QUEUED;
		});
	}

	bool push(const int16_t *data, int count, const std::atomic<bool> &stop) {
		while (count > 0 && !stop) {
			auto &slot = slots[next];
			if (slot.status == NDSP_WBUF_PLAYING || slot.status == NDSP_WBUF_QUEUED) {
				svcSleepThread(3000000);
				continue;
			}
			const int copied = std::min(count, AUDIO_SAMPLES);
			auto *dst = samples + next * AUDIO_SAMPLES;
			memcpy(dst, data, copied * sizeof(*dst));
			DSP_FlushDataCache(dst, copied * sizeof(*dst));
			slot = {};
			slot.data_pcm16 = dst;
			slot.nsamples = copied;
			ndspChnWaveBufAdd(CHANNEL, &slot);
			data += copied;
			count -= copied;
			next = (next + 1) % AUDIO_SLOTS;
		}
		return !stop;
	}

  private:
	ndspWaveBuf slots[AUDIO_SLOTS]{};
	int16_t *samples = nullptr;
	int next = 0;
};

} // namespace

size_t MediaPlayer::downloadLimit() { return 64 * 1024 * 1024; }

MediaPlayer::Download::~Download() {
	if (file) {
		fclose(file);
	}
	if (!path.empty()) {
		remove(path.c_str());
	}
}

void MediaPlayer::fetch(const std::shared_ptr<Download> &result, const std::string &url,
                        const std::string &fallback) {
	result->file = fopen(result->path.c_str(), "w+b");
	if (!result->file) {
		result->error = Status::SD_ERROR;
		result->done = true;
		return;
	}
	Network::HttpRequest request{url, "GET", "", {}, 180, {}, downloadLimit()};
	request.bodyWriter = [result](const char *bytes, size_t count) {
		return result->cancelled ? 0 : fwrite(bytes, 1, count, result->file);
	};
	const bool queued = Network::NetworkManager::getInstance().enqueue(
	    std::move(request), Network::RequestPriority::BACKGROUND,
	    [result, fallback](Network::HttpResponse &resp) {
		    std::lock_guard<std::mutex> lock(result->mutex);
		    const bool sdError = ferror(result->file) || fflush(result->file) != 0;
		    if (!result->cancelled && !resp.success && !resp.limitExceeded && !sdError && !fallback.empty()) {
			    fclose(result->file);
			    result->file = nullptr;
			    fetch(result, fallback, "");
			    return;
		    }
		    result->error = sdError ? Status::SD_ERROR : resp.limitExceeded ? Status::TOO_LARGE :
		                        resp.success && resp.received ? Status::LOADING : Status::DOWNLOAD_ERROR;
		    result->done = true;
	    });
	if (!queued) {
		result->done = true;
	}
}

MediaPlayer::MediaPlayer(const std::string &url, std::string title, const std::string &fallback)
    : title(std::move(title)), download(std::make_shared<Download>()),
      hasAudio(Utils::SoundPlayer::getInstance().isReady()) {
	static unsigned downloadId = 0;
	download->path = CONFIG_DIR_PATH "/playback-" + std::to_string(++downloadId) + ".tmp";
	fetch(download, url, fallback != url ? fallback : "");
}

MediaPlayer::~MediaPlayer() {
	stopping = true;
	if (download) {
		download->cancelled = true;
	}
	worker.join();
	if (texture) {
		C3D_TexDelete(texture);
		free(texture);
	}
}

void MediaPlayer::play(std::FILE *file) {
	AudioQueue audio(hasAudio);
	const bool new3ds = Utils::System::isNew3DS();
	const int maxPixels = new3ds ? 1984 * 1120 : 1344 * 768;
	Utils::Media::AudioSink sound;
	if (audio.ready()) {
		sound = [&](const int16_t *samples, int count) {
			status = Status::PLAYING;
			return audio.push(samples, count, stopping);
		};
	}
	const bool ok = Utils::Media::decode(
	    file, maxPixels, new3ds ? 320 : 240,
	    [&](const uint8_t *pixels, int w, int h, int stride, int64_t time) {
		    auto frame = std::make_unique<Frame>();
		    frame->time = time;
		    frame->image = Utils::Image::tileRgba(pixels, w, h, stride);
		    if (!frame->image.pixels) {
			    return false;
		    }
		    while (!stopping) {
			    {
				    std::lock_guard<std::mutex> lock(framesMutex);
				    if (frames.size() < VIDEO_SLOTS) {
					    frames.push_back(std::move(frame));
					    status = Status::PLAYING;
					    return true;
				    }
			    }
			    svcSleepThread(3000000);
		    }
		    return false;
	    }, sound);
	while (ok && !stopping) {
		{
			std::lock_guard<std::mutex> lock(framesMutex);
			if (frames.empty() && !audio.busy()) {
				break;
			}
		}
		svcSleepThread(5000000);
	}
	status = ok ? Status::FINISHED : Status::ERROR;
	Utils::requestRedraw();
}

bool MediaPlayer::update(u32 keys) {
	if (keys & KEY_B) {
		return false;
	}
	if (auto result = download) {
		std::lock_guard<std::mutex> lock(result->mutex);
		if (result->done) {
			if (result->error != Status::LOADING) {
				status = result->error;
			} else {
				worker.start([this, result] { play(result->file); }, 2, 192 * 1024, true);
				if (!worker.joinable()) {
					status = Status::ERROR;
				}
			}
			download.reset();
		}
	}
	if (status != Status::PLAYING) {
		return true;
	}
	const u64 now = osGetTime();
	if (started == 0) {
		started = now;
	}
	if (keys & KEY_A) {
		paused = !paused;
		if (paused) {
			pausedAt = now;
		} else {
			started += now - pausedAt;
		}
		if (hasAudio) {
			ndspChnSetPaused(CHANNEL, paused);
		}
	}
	if (paused) {
		return true;
	}

	std::unique_ptr<Frame> frame;
	{
		std::lock_guard<std::mutex> lock(framesMutex);
		while (!frames.empty() && frames.front()->time <= (int64_t)(now - started)) {
			frame = std::move(frames.front());
			frames.pop_front();
		}
	}
	if (frame) {
		const auto &image = frame->image;
		if (texture && (texture->width != image.p2w || texture->height != image.p2h)) {
			C3D_TexDelete(texture);
			free(texture);
			texture = nullptr;
		}
		width = image.w;
		height = image.h;
		if (texture) {
			memcpy(texture->data, image.pixels, image.vramSize);
			GSPGPU_FlushDataCache(texture->data, image.vramSize);
		} else {
			texture = Utils::Image::createTexture(image);
		}
	}
	return true;
}

const char *MediaPlayer::statusLabel(Status current) {
	switch (current) {
	case Status::LOADING: return "common.loading";
	case Status::PLAYING: return "playback.audio";
	case Status::FINISHED: return "playback.finished";
	case Status::DOWNLOAD_ERROR: return "playback.download_error";
	case Status::SD_ERROR: return "playback.sd_error";
	case Status::TOO_LARGE: return "playback.too_large";
	case Status::ERROR: return "playback.error";
	}
	return "playback.error";
}

void MediaPlayer::renderTop() const {
	if (!texture) {
		drawCenteredRichText(110, 0.5f, 0.5f, 0.5f, ScreenManager::colorText(),
		                     TR(statusLabel(status)), 400);
		return;
	}
	const float scale = std::min(400.0f / width, 240.0f / height);
	Tex3DS_SubTexture sub = {(u16)width, (u16)height, 0, 1, (float)width / texture->width,
	                         1 - (float)height / texture->height};
	C2D_DrawImageAt({texture, &sub}, (400 - width * scale) / 2, (240 - height * scale) / 2, 0.5f, nullptr,
	                scale, scale);
}

void MediaPlayer::renderBottom() const {
	drawRichText(12, 14, 0.5f, 0.5f, 0.5f, ScreenManager::colorText(),
	             getTruncatedRichText(title, 296, 0.5f, 0.5f));
	const auto current = status.load();
	if (current != Status::PLAYING && current != Status::LOADING) {
		drawText(12, 95, 0.5f, 0.43f, 0.43f, ScreenManager::colorTextMuted(), TR(statusLabel(current)));
	}
	std::string controls = "\uE001: " + TR("common.close");
	if (current == Status::PLAYING) {
		controls = "\uE000: " + TR(paused ? "playback.resume" : "playback.pause") + "    " + controls;
	}
	drawText(12, 218, 0.5f, 0.43f, 0.43f, ScreenManager::colorTextMuted(), controls);
}

} // namespace UI
