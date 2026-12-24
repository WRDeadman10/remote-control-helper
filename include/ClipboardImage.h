#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace RemoteControl {

// A decoded bitmap: top-down rows of B, G, R, A bytes (straight, not premultiplied alpha), no row padding.
struct BgraImage {
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<uint8_t> pixels;   // width * height * 4 bytes
};

// Conversions between the formats Windows puts on the clipboard (CF_DIB / CF_DIBV5 memory, the registered "PNG" format)
// and the PNG files that travel over the wire. DibToBgra, BgraToDib and the helpers are pure C++; the PNG functions use
// WIC and initialise COM on the calling thread (balanced before they return). Nothing here touches the clipboard.
namespace ClipboardImage {

// Largest bitmap (in BGRA bytes) that is converted at all. A tiny PNG can describe a gigantic bitmap, so every
// conversion checks the dimensions before it allocates.
constexpr uint64_t MaxBitmapBytes = 96ull * 1024ull * 1024ull;

enum class DibFlavor {
    Opaque24,   // BITMAPINFOHEADER, 24 bit, BI_RGB (for images without transparency)
    Bgra32,     // BITMAPINFOHEADER, 32 bit, BI_RGB, alpha in the fourth byte
    V5Alpha     // BITMAPV5HEADER, 32 bit, BI_BITFIELDS with an alpha mask
};

bool IsPngSignature(const uint8_t* data, size_t size);
// Length of the PNG that starts at data: the signature plus every chunk up to and including IEND. 0 when the signature or the
// chunk structure is wrong. Clipboard memory is often larger than the PNG inside it, so this trims the padding.
size_t PngExtent(const uint8_t* data, size_t size);
bool IsConsistent(const BgraImage& image);
bool IsOpaque(const BgraImage& image);

// DIB memory (CF_DIB / CF_DIBV5: header, optional masks and palette, pixel rows) -> BGRA. Handles bottom-up and top-down
// rows, row padding, 1/4/8 bit palettes, 16 bit (555 or BI_BITFIELDS), 24 bit and 32 bit (BI_RGB opaque, BI_BITFIELDS with
// or without alpha). A 32 bit alpha channel that is zero everywhere is treated as unused. Returns false for anything else
// (RLE, JPEG/PNG compression, truncated data, oversized bitmaps).
bool DibToBgra(const uint8_t* dib, size_t size, BgraImage& out);

// BGRA -> DIB memory with rows stored bottom-up.
std::vector<uint8_t> BgraToDib(const BgraImage& image, DibFlavor flavor);

// WIC PNG encoder / decoder. EncodePng writes 24 bit PNGs for opaque images. Empty vector / false on failure.
std::vector<uint8_t> EncodePng(const BgraImage& image);
bool DecodePng(const uint8_t* png, size_t size, BgraImage& out);

// DIB memory -> PNG file bytes (empty on failure).
std::vector<uint8_t> DibToPng(const uint8_t* dib, size_t size);

} // namespace ClipboardImage
} // namespace RemoteControl
