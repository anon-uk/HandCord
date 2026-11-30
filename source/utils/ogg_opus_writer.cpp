#include "utils/ogg_opus_writer.h"
#include "utils/base64_utils.h"
#include <algorithm>
#include <cstring>

namespace Utils {
namespace OggOpus {

namespace {

void pushLe16(std::vector<uint8_t> &buf, uint16_t v) {
	buf.push_back((uint8_t)(v & 0xFF));
	buf.push_back((uint8_t)((v >> 8) & 0xFF));
}

void pushLe32(std::vector<uint8_t> &buf, uint32_t v) {
	buf.push_back((uint8_t)(v & 0xFF));
	buf.push_back((uint8_t)((v >> 8) & 0xFF));
	buf.push_back((uint8_t)((v >> 16) & 0xFF));
	buf.push_back((uint8_t)((v >> 24) & 0xFF));
}

void pushLe64(std::vector<uint8_t> &buf, uint64_t v) {
	for (int i = 0; i < 8; i++) {
		buf.push_back((uint8_t)((v >> (i * 8)) & 0xFF));
	}
}

} // namespace

Writer::Writer(uint32_t rate, uint8_t ch) : sampleRate(rate), channels(ch) {}

uint32_t Writer::oggCrc(const uint8_t *data, size_t len) {
	uint32_t crc = 0;
	for (size_t i = 0; i < len; i++) {
		crc ^= (uint32_t)data[i] << 24;
		for (int bit = 0; bit < 8; bit++) {
			if (crc & 0x80000000U) {
				crc = (crc << 1) ^ 0x04C11DB7U;
			} else {
				crc <<= 1;
			}
		}
	}
	return crc;
}

void Writer::appendPage(uint8_t headerType, uint64_t granule, const std::vector<std::vector<uint8_t>> &packets) {
	std::vector<uint8_t> segTable;
	size_t bodyBytes = 0;
	for (const auto &pkt : packets) {
		size_t rem = pkt.size();
		while (rem >= 255) {
			segTable.push_back(255);
			rem -= 255;
		}
		segTable.push_back((uint8_t)rem);
		bodyBytes += pkt.size();
	}

	size_t pageStart = out.size();
	out.reserve(pageStart + 27 + segTable.size() + bodyBytes);

	// "OggS"
	out.push_back('O');
	out.push_back('g');
	out.push_back('g');
	out.push_back('S');
	out.push_back(0); // stream_structure_version
	out.push_back(headerType);
	pushLe64(out, granule);
	pushLe32(out, serial);
	pushLe32(out, pageSeq++);
	size_t crcOffset = out.size();
	pushLe32(out, 0); // CRC placeholder
	out.push_back((uint8_t)segTable.size());
	out.insert(out.end(), segTable.begin(), segTable.end());
	for (const auto &pkt : packets) {
		out.insert(out.end(), pkt.begin(), pkt.end());
	}

	uint32_t crc = oggCrc(out.data() + pageStart, out.size() - pageStart);
	out[crcOffset + 0] = (uint8_t)(crc & 0xFF);
	out[crcOffset + 1] = (uint8_t)((crc >> 8) & 0xFF);
	out[crcOffset + 2] = (uint8_t)((crc >> 16) & 0xFF);
	out[crcOffset + 3] = (uint8_t)((crc >> 24) & 0xFF);
}

void Writer::writeHeaders() {
	if (headersWritten) {
		return;
	}
	headersWritten = true;

	// OpusHead (19 bytes)
	std::vector<uint8_t> head;
	const char magic[] = "OpusHead";
	head.insert(head.end(), magic, magic + 8);
	head.push_back(1);        // version
	head.push_back(channels); // channel count
	pushLe16(head, 312);      // pre-skip (48kHz samples)
	pushLe32(head, sampleRate);
	pushLe16(head, 0); // output gain
	head.push_back(0); // channel mapping family
	appendPage(0x02, 0, {head});

	// OpusTags
	std::vector<uint8_t> tags;
	const char tmagic[] = "OpusTags";
	tags.insert(tags.end(), tmagic, tmagic + 8);
	const char vendor[] = "HandCord";
	pushLe32(tags, sizeof(vendor) - 1);
	tags.insert(tags.end(), vendor, vendor + sizeof(vendor) - 1);
	pushLe32(tags, 0); // 0 user comments
	appendPage(0x00, 0, {tags});
}

void Writer::flushPage(bool eos) {
	if (pendingPackets.empty()) {
		if (eos) {
			writeHeaders();
			appendPage(0x04, granulePos, {});
		}
		return;
	}
	writeHeaders();
	for (uint32_t g : pendingGranules) {
		granulePos += g;
	}
	appendPage(eos ? 0x04 : 0x00, granulePos, pendingPackets);
	pendingPackets.clear();
	pendingGranules.clear();
}

void Writer::addPacket(const uint8_t *data, size_t size, uint32_t granuleIncrement48k) {
	if (!data || size == 0) {
		return;
	}
	pendingPackets.emplace_back(data, data + size);
	pendingGranules.push_back(granuleIncrement48k);
	// Flush every 25 packets (0.5s) to keep Ogg pages well below 255 segments
	if (pendingPackets.size() >= 25) {
		flushPage(false);
	}
}

std::vector<uint8_t> Writer::finish() {
	writeHeaders();
	flushPage(true);
	return std::move(out);
}

std::string Writer::buildWaveformBase64(const std::vector<uint8_t> &peaks) {
	// Discord expects up to 256 single-byte samples (0..255) base64-encoded.
	constexpr size_t TARGET = 64;
	std::vector<uint8_t> sampled(TARGET, 0);
	if (!peaks.empty()) {
		for (size_t i = 0; i < TARGET; i++) {
			size_t start = (i * peaks.size()) / TARGET;
			size_t end = std::max(start + 1, ((i + 1) * peaks.size()) / TARGET);
			uint8_t mx = 0;
			for (size_t j = start; j < end && j < peaks.size(); j++) {
				if (peaks[j] > mx) mx = peaks[j];
			}
			sampled[i] = mx;
		}
	}
	return Utils::Base64::encode(sampled.data(), sampled.size());
}

} // namespace OggOpus
} // namespace Utils
