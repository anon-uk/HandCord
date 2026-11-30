#ifndef PNG_WRITER_H
#define PNG_WRITER_H

#include <cstdint>
#include <string>

namespace Utils {
namespace Png {

// Encodes RGB565 pixels (width x height, native 3DS camera format) to a zlib-compressed RGB24 PNG file.
bool writeRgb565ToPng(const std::string &path, const uint16_t *rgb565, int width, int height);

} // namespace Png
} // namespace Utils

#endif // PNG_WRITER_H
