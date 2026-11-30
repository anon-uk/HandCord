#ifndef OGG_OPUS_WRITER_H
#define OGG_OPUS_WRITER_H

#include <cstdint>
#include <string>
#include <vector>

namespace Utils {
namespace OggOpus {

// Wraps Opus packets (encoded at 16 kHz mono, 20 ms = 320 samples/packet, scaled to 48 kHz Ogg granule)
// into a valid RFC 7845 Ogg/Opus byte stream suitable for Discord Voice Messages.
class Writer {
  public:
	explicit Writer(uint32_t sampleRate = 16000, uint8_t channels = 1);

	void addPacket(const uint8_t *data, size_t size, uint32_t granuleIncrement48k = 960);
	std::vector<uint8_t> finish();

	// Computes Discord's base64-encoded 256-sample waveform from peak amplitudes (0..32767).
	static std::string buildWaveformBase64(const std::vector<uint8_t> &peaks);

  private:
	uint32_t sampleRate;
	uint8_t channels;
	uint32_t serial = 0x4843564D; // "HCVM"
	uint32_t pageSeq = 0;
	uint64_t granulePos = 0;
	std::vector<uint8_t> out;
	std::vector<std::vector<uint8_t>> pendingPackets;
	std::vector<uint32_t> pendingGranules;
	bool headersWritten = false;

	void writeHeaders();
	void flushPage(bool eos);
	void appendPage(uint8_t headerType, uint64_t granule, const std::vector<std::vector<uint8_t>> &packets);
	static uint32_t oggCrc(const uint8_t *data, size_t len);
};

} // namespace OggOpus
} // namespace Utils

#endif // OGG_OPUS_WRITER_H
