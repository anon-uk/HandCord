#pragma once

#include <cstdint>
#include <cstdio>
#include <functional>
#include <string_view>

namespace Utils::Media {

constexpr int SAMPLE_RATE = 32000;

// Video pixels are packed RGBA. Audio is mono PCM16. Callbacks consume the supplied data before returning.
using VideoSink = std::function<bool(const uint8_t *, int width, int height, int stride, int64_t milliseconds)>;
using AudioSink = std::function<bool(const int16_t *, int samples)>;

bool decode(std::string_view input, int maxVideoPixels, int outputDimension,
            const VideoSink &video, const AudioSink &audio);

bool decode(std::FILE *input, int maxVideoPixels, int outputDimension,
            const VideoSink &video, const AudioSink &audio);

} // namespace Utils::Media
