#include "utils/png_writer.h"
#include <cstdio>
#include <cstring>
#include <vector>
#include <zlib.h>

namespace Utils {
namespace Png {

namespace {

void writeBe32(std::vector<uint8_t> &out, uint32_t v) {
	out.push_back((uint8_t)((v >> 24) & 0xFF));
	out.push_back((uint8_t)((v >> 16) & 0xFF));
	out.push_back((uint8_t)((v >> 8) & 0xFF));
	out.push_back((uint8_t)(v & 0xFF));
}

void writeChunk(std::vector<uint8_t> &out, const char type[4], const uint8_t *data, size_t len) {
	writeBe32(out, (uint32_t)len);
	size_t typePos = out.size();
	out.insert(out.end(), type, type + 4);
	if (len > 0 && data) {
		out.insert(out.end(), data, data + len);
	}
	uLong crc = crc32(0L, Z_NULL, 0);
	crc = crc32(crc, out.data() + typePos, (uInt)(4 + len));
	writeBe32(out, (uint32_t)crc);
}

} // namespace

bool writeRgb565ToPng(const std::string &path, const uint16_t *rgb565, int width, int height) {
	if (!rgb565 || width <= 0 || height <= 0) {
		return false;
	}

	const size_t rowBytes = 1 + (size_t)width * 3;
	std::vector<uint8_t> raw(rowBytes * (size_t)height);
	for (int y = 0; y < height; y++) {
		uint8_t *dst = raw.data() + (size_t)y * rowBytes;
		dst[0] = 0; // filter None
		const uint16_t *src = rgb565 + (size_t)y * (size_t)width;
		for (int x = 0; x < width; x++) {
			uint16_t p = src[x];
			uint8_t r = (uint8_t)(((p >> 11) & 0x1F) * 255 / 31);
			uint8_t g = (uint8_t)(((p >> 5) & 0x3F) * 255 / 63);
			uint8_t b = (uint8_t)((p & 0x1F) * 255 / 31);
			dst[1 + x * 3 + 0] = r;
			dst[1 + x * 3 + 1] = g;
			dst[1 + x * 3 + 2] = b;
		}
	}

	uLongf compSize = compressBound((uLong)raw.size());
	std::vector<uint8_t> compressed(compSize);
	if (compress2(compressed.data(), &compSize, raw.data(), (uLong)raw.size(), Z_BEST_SPEED) != Z_OK) {
		return false;
	}
	compressed.resize(compSize);

	std::vector<uint8_t> png;
	static const uint8_t SIG[8] = {137, 80, 78, 71, 13, 10, 26, 10};
	png.insert(png.end(), SIG, SIG + 8);

	std::vector<uint8_t> ihdr;
	writeBe32(ihdr, (uint32_t)width);
	writeBe32(ihdr, (uint32_t)height);
	ihdr.push_back(8); // bit depth
	ihdr.push_back(2); // color type: RGB
	ihdr.push_back(0); // compression
	ihdr.push_back(0); // filter
	ihdr.push_back(0); // interlace
	writeChunk(png, "IHDR", ihdr.data(), ihdr.size());
	writeChunk(png, "IDAT", compressed.data(), compressed.size());
	writeChunk(png, "IEND", nullptr, 0);

	FILE *f = fopen(path.c_str(), "wb");
	if (!f) {
		return false;
	}
	bool ok = fwrite(png.data(), 1, png.size(), f) == png.size();
	fclose(f);
	return ok;
}

} // namespace Png
} // namespace Utils
