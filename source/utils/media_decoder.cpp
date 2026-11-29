#include "utils/media_decoder.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/mem.h>
#include <libavutil/dict.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <cstring>
#include <vector>

namespace Utils::Media {
namespace {

struct Input {
	std::string_view bytes;
	std::FILE *file = nullptr;
	int64_t offset = 0;
	int64_t length = 0;
};

int readInput(void *opaque, uint8_t *buffer, int count) {
	auto &input = *static_cast<Input *>(opaque);
	if (input.file) {
		const auto read = fread(buffer, 1, count, input.file);
		return read ? static_cast<int>(read) : ferror(input.file) ? AVERROR(EIO) : AVERROR_EOF;
	}
	const auto available = (int64_t)input.bytes.size() - input.offset;
	if (available <= 0) {
		return AVERROR_EOF;
	}
	const int read = (int)std::min<int64_t>(available, count);
	memcpy(buffer, input.bytes.data() + input.offset, read);
	input.offset += read;
	return read;
}

int64_t seekInput(void *opaque, int64_t offset, int whence) {
	auto &input = *static_cast<Input *>(opaque);
	whence &= ~AVSEEK_FORCE;
	if (input.file) {
		if (whence == AVSEEK_SIZE) {
			return input.length;
		}
		if (offset < -input.length || offset > input.length ||
		    (whence != SEEK_SET && whence != SEEK_CUR && whence != SEEK_END) ||
		    fseek(input.file, (long)offset, whence) != 0) {
			return AVERROR(EINVAL);
		}
		const auto pos = ftell(input.file);
		return pos >= 0 ? pos : AVERROR(EIO);
	}
	const int64_t size = input.bytes.size();
	switch (whence) {
	case AVSEEK_SIZE: return size;
	case SEEK_CUR: if (offset < -input.offset || offset > size - input.offset) return AVERROR(EINVAL);
	               offset += input.offset; break;
	case SEEK_END: if (offset < -size || offset > 0) return AVERROR(EINVAL);
	               offset += size; break;
	case SEEK_SET: break;
	default: return AVERROR(EINVAL);
	}
	if (offset < 0 || offset > size) {
		return AVERROR(EINVAL);
	}
	return input.offset = offset;
}

struct Decoder {
	AVFormatContext *format = nullptr;
	AVIOContext *io = nullptr;
	AVCodecContext *video = nullptr;
	AVCodecContext *audio = nullptr;
	AVPacket *packet = av_packet_alloc();
	AVFrame *frame = av_frame_alloc();
	SwsContext *scaler = nullptr;
	SwrContext *resampler = nullptr;
	std::vector<uint8_t> pixels;
	std::vector<int16_t> samples;
	int inputRate = 0;
	int inputFormat = -1;
	AVChannelLayout inputLayout{};

	~Decoder() {
		av_frame_free(&frame);
		av_packet_free(&packet);
		avcodec_free_context(&audio);
		avcodec_free_context(&video);
		sws_freeContext(scaler);
		swr_free(&resampler);
		av_channel_layout_uninit(&inputLayout);
		avformat_close_input(&format);
		if (io) {
			av_freep(&io->buffer);
			avio_context_free(&io);
		}
	}
};

AVCodecContext *openStream(AVStream &stream, int maxPixels) {
	const AVCodec *codec = avcodec_find_decoder(stream.codecpar->codec_id);
	if (!codec) {
		return nullptr;
	}
	AVCodecContext *ctx = avcodec_alloc_context3(codec);
	if (!ctx) {
		return nullptr;
	}
	if (avcodec_parameters_to_context(ctx, stream.codecpar) < 0) {
		avcodec_free_context(&ctx);
		return nullptr;
	}
	ctx->max_pixels = maxPixels;
	ctx->thread_count = 1;
	if (avcodec_open2(ctx, codec, nullptr) < 0) {
		avcodec_free_context(&ctx);
	}
	return ctx;
}

} // namespace

static bool decodeInput(Input &source, int maxVideoPixels, int outputDimension,
                        const VideoSink &onVideo, const AudioSink &onAudio) {
	Decoder d;
	auto *buffer = static_cast<unsigned char *>(av_malloc(16384));
	if (!buffer) {
		return false;
	}
	d.io = avio_alloc_context(buffer, 16384, 0, &source, readInput, nullptr, seekInput);
	if (!d.io) {
		av_free(buffer);
		return false;
	}
	d.format = avformat_alloc_context();
	if (!d.format || !d.frame || !d.packet) {
		avformat_free_context(d.format);
		d.format = nullptr;
		return false;
	}
	d.format->pb = d.io;
	d.format->flags |= AVFMT_FLAG_CUSTOM_IO;
	d.format->probesize = 512 * 1024;
	d.format->max_analyze_duration = AV_TIME_BASE;
	d.format->max_streams = 16;
	if (avformat_open_input(&d.format, nullptr, nullptr, nullptr) < 0) {
		return false;
	}
	std::vector<AVDictionary *> probeOptions(d.format->nb_streams, nullptr);
	for (auto &options : probeOptions) {
		av_dict_set_int(&options, "max_pixels", maxVideoPixels, 0);
		av_dict_set(&options, "threads", "1", 0);
	}
	const int probe = avformat_find_stream_info(d.format, probeOptions.data());
	for (auto &options : probeOptions) {
		av_dict_free(&options);
	}
	if (probe < 0) {
		return false;
	}
	const int video = av_find_best_stream(d.format, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
	const int audio = av_find_best_stream(d.format, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
	if (video >= 0 && onVideo && !(d.format->streams[video]->disposition & AV_DISPOSITION_ATTACHED_PIC)) {
		d.video = openStream(*d.format->streams[video], maxVideoPixels);
		if (!d.video) {
			return false;
		}
	}
	if (audio >= 0 && onAudio) {
		d.audio = openStream(*d.format->streams[audio], maxVideoPixels);
	}
	if (!d.video && !d.audio) {
		return false;
	}

	bool produced = false;
	int64_t nextVideo = 0;
	auto processVideo = [&](AVFrame &frame) {
		if (frame.width < 1 || frame.height < 1 || (int64_t)frame.width * frame.height > maxVideoPixels) {
			return false;
		}
		const auto &stream = *d.format->streams[video];
		const int64_t start = d.format->start_time == AV_NOPTS_VALUE ? 0 : d.format->start_time / 1000;
		int64_t pts = frame.best_effort_timestamp == AV_NOPTS_VALUE ? nextVideo
		    : av_rescale_q(frame.best_effort_timestamp, stream.time_base, {1, 1000}) - start;
		// Avoid holding the frame queue indefinitely on a corrupt timestamp jump.
		pts = std::clamp(pts, std::max<int64_t>(0, nextVideo - 33), nextVideo + 10000);
		nextVideo = pts + 33;
		const int scale = std::max({frame.width, frame.height, outputDimension});
		const int w = std::max(1, frame.width * outputDimension / scale);
		const int h = std::max(1, frame.height * outputDimension / scale);
		d.scaler = sws_getCachedContext(d.scaler, frame.width, frame.height, (AVPixelFormat)frame.format,
		                              w, h, AV_PIX_FMT_RGBA, SWS_FAST_BILINEAR, nullptr, nullptr, nullptr);
		if (!d.scaler) {
			return false;
		}
		const int stride = (w * 4 + 31) & ~31;
		d.pixels.resize((size_t)stride * h + AV_INPUT_BUFFER_PADDING_SIZE);
		uint8_t *planes[] = {d.pixels.data(), nullptr, nullptr, nullptr};
		const int strides[] = {stride, 0, 0, 0};
		if (sws_scale(d.scaler, frame.data, frame.linesize, 0, frame.height, planes, strides) != h) {
			return false;
		}
		produced = true;
		return onVideo(d.pixels.data(), w, h, stride, pts);
	};
	auto processAudio = [&](AVFrame &frame) {
		if (frame.sample_rate < 1 || frame.ch_layout.nb_channels < 1 || frame.ch_layout.nb_channels > 8) {
			return false;
		}
		if (!d.resampler || d.inputRate != frame.sample_rate || d.inputFormat != frame.format ||
		    av_channel_layout_compare(&d.inputLayout, &frame.ch_layout) != 0) {
			swr_free(&d.resampler);
			av_channel_layout_uninit(&d.inputLayout);
			AVChannelLayout mono = AV_CHANNEL_LAYOUT_MONO;
			if (av_channel_layout_copy(&d.inputLayout, &frame.ch_layout) < 0 ||
			    swr_alloc_set_opts2(&d.resampler, &mono, AV_SAMPLE_FMT_S16, SAMPLE_RATE, &frame.ch_layout,
			                        (AVSampleFormat)frame.format, frame.sample_rate, 0, nullptr) < 0 ||
			    swr_init(d.resampler) < 0) {
				return false;
			}
			d.inputRate = frame.sample_rate;
			d.inputFormat = frame.format;
		}
		const int capacity = swr_get_out_samples(d.resampler, frame.nb_samples);
		if (capacity < 0 || capacity > SAMPLE_RATE) {
			return false;
		}
		d.samples.resize(capacity);
		auto *out = reinterpret_cast<uint8_t *>(d.samples.data());
		int count = swr_convert(d.resampler, &out, capacity, (const uint8_t **)frame.extended_data, frame.nb_samples);
		produced |= count > 0;
		return count >= 0 && (count == 0 || onAudio(d.samples.data(), count));
	};
	auto drain = [&](AVCodecContext *ctx, const AVPacket *packet, auto &&process) {
		if (avcodec_send_packet(ctx, packet) < 0) {
			return false;
		}
		int status;
		while ((status = avcodec_receive_frame(ctx, d.frame)) >= 0) {
			const bool keepGoing = process(*d.frame);
			av_frame_unref(d.frame);
			if (!keepGoing) {
				return false;
			}
		}
		return status == AVERROR(EAGAIN) || status == AVERROR_EOF;
	};
	while (av_read_frame(d.format, d.packet) >= 0) {
		bool ok = true;
		if (d.video && d.packet->stream_index == video) {
			ok = drain(d.video, d.packet, processVideo);
		} else if (d.audio && d.packet->stream_index == audio) {
			ok = drain(d.audio, d.packet, processAudio);
		}
		av_packet_unref(d.packet);
		if (!ok) {
			return false;
		}
	}
	if ((d.video && !drain(d.video, nullptr, processVideo)) || (d.audio && !drain(d.audio, nullptr, processAudio))) {
		return false;
	}
	if (d.resampler) {
		d.samples.resize(2048);
		uint8_t *out = reinterpret_cast<uint8_t *>(d.samples.data());
		const int count = swr_convert(d.resampler, &out, (int)d.samples.size(), nullptr, 0);
		if (count > 0 && !onAudio(d.samples.data(), count)) {
			return false;
		}
	}
	return produced;
}

bool decode(std::string_view input, int maxVideoPixels, int outputDimension,
            const VideoSink &video, const AudioSink &audio) {
	Input source{input};
	return decodeInput(source, maxVideoPixels, outputDimension, video, audio);
}

bool decode(std::FILE *input, int maxVideoPixels, int outputDimension,
            const VideoSink &video, const AudioSink &audio) {
	if (!input || fseek(input, 0, SEEK_END) != 0) {
		return false;
	}
	const auto length = ftell(input);
	if (length <= 0 || fseek(input, 0, SEEK_SET) != 0) {
		return false;
	}
	Input source{{}, input, 0, length};
	return decodeInput(source, maxVideoPixels, outputDimension, video, audio);
}

} // namespace Utils::Media
