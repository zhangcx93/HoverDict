#pragma once

#include <cstdint>
#include <vector>

namespace hoverdict {
namespace platform {

// Encodes a tightly packed top-down 32-bpp BGRA buffer to JPEG bytes in memory
// (WIC on Windows, CoreGraphics/ImageIO on macOS).
bool encodeBgraToJpeg(const uint8_t* bgra,
                      int width,
                      int height,
                      int jpegQuality,
                      std::vector<uint8_t>& outJpeg);

} // namespace platform
} // namespace hoverdict
