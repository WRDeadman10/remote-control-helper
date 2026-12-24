#include "ClipboardImage.h"
#include <windows.h>
#include <objbase.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <algorithm>
#include <cstring>

namespace RemoteControl {
namespace ClipboardImage {

namespace {

using Microsoft::WRL::ComPtr;

constexpr uint32_t CompressionRgb = 0;
constexpr uint32_t CompressionBitfields = 3;
constexpr uint32_t CompressionAlphaBitfields = 6;
constexpr uint32_t BitmapInfoHeaderSize = 40;
constexpr uint32_t BitmapV5HeaderSize = 124;
constexpr uint32_t ColorSpaceSrgb = 0x73524742; // 'sRGB'
constexpr uint32_t IntentImages = 4;            // LCS_GM_IMAGES

uint32_t ReadU32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

uint16_t ReadU16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | (p[1] << 8));
}

void WriteU32(uint8_t* p, uint32_t value) {
    p[0] = static_cast<uint8_t>(value & 0xFF);
    p[1] = static_cast<uint8_t>((value >> 8) & 0xFF);
    p[2] = static_cast<uint8_t>((value >> 16) & 0xFF);
    p[3] = static_cast<uint8_t>((value >> 24) & 0xFF);
}

void WriteU16(uint8_t* p, uint16_t value) {
    p[0] = static_cast<uint8_t>(value & 0xFF);
    p[1] = static_cast<uint8_t>((value >> 8) & 0xFF);
}

// One colour channel of a bitfield pixel.
struct Channel {
    uint32_t mask = 0;
    uint32_t shift = 0;
    uint32_t maxValue = 0;
    bool valid = false;
};

// A usable channel is a single contiguous run of one bits.
Channel MakeChannel(uint32_t mask) {
    Channel channel;
    if (mask == 0) {
        return channel;
    }
    uint32_t shift = 0;
    while (((mask >> shift) & 1u) == 0) {
        ++shift;
    }
    const uint32_t run = mask >> shift;
    if ((run & (run + 1u)) != 0) {
        return channel;
    }
    channel.mask = mask;
    channel.shift = shift;
    channel.maxValue = run;
    channel.valid = true;
    return channel;
}

uint8_t ExtractChannel(uint32_t pixel, const Channel& channel) {
    const uint32_t value = (pixel & channel.mask) >> channel.shift;
    if (channel.maxValue == 255u) {
        return static_cast<uint8_t>(value);
    }
    return static_cast<uint8_t>((static_cast<uint64_t>(value) * 255u + channel.maxValue / 2u) / channel.maxValue);
}

// Balances CoInitializeEx. A thread that already runs COM in another apartment model is still usable for WIC, but must not
// be uninitialised by us.
class ComScope {
public:
    ComScope() {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        m_initialized = (hr == S_OK || hr == S_FALSE);
        m_usable = m_initialized || hr == RPC_E_CHANGED_MODE;
    }
    ~ComScope() {
        if (m_initialized) {
            CoUninitialize();
        }
    }
    ComScope(const ComScope&) = delete;
    ComScope& operator=(const ComScope&) = delete;

    bool IsUsable() const { return m_usable; }

private:
    bool m_initialized = false;
    bool m_usable = false;
};

bool CreateWicFactory(ComPtr<IWICImagingFactory>& factory) {
    return SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory1, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)));
}

} // namespace

bool IsPngSignature(const uint8_t* data, size_t size) {
    static const uint8_t signature[8] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
    return data != nullptr && size >= sizeof(signature) && std::memcmp(data, signature, sizeof(signature)) == 0;
}

size_t PngExtent(const uint8_t* data, size_t size) {
    if (!IsPngSignature(data, size)) {
        return 0;
    }
    size_t pos = 8;
    while (pos + 12 <= size) {
        const uint64_t length = (static_cast<uint64_t>(data[pos]) << 24) | (static_cast<uint64_t>(data[pos + 1]) << 16) |
                                (static_cast<uint64_t>(data[pos + 2]) << 8) | static_cast<uint64_t>(data[pos + 3]);
        const bool isEnd = data[pos + 4] == 'I' && data[pos + 5] == 'E' && data[pos + 6] == 'N' && data[pos + 7] == 'D';
        const uint64_t chunkBytes = 12 + length; // length field, type, data, CRC
        if (chunkBytes > size - pos) {
            return 0;
        }
        pos += static_cast<size_t>(chunkBytes);
        if (isEnd) {
            return pos;
        }
    }
    return 0;
}

bool IsConsistent(const BgraImage& image) {
    if (image.width == 0 || image.height == 0) {
        return false;
    }
    const uint64_t pixelCount = static_cast<uint64_t>(image.width) * static_cast<uint64_t>(image.height);
    return pixelCount <= MaxBitmapBytes / 4 && image.pixels.size() == pixelCount * 4;
}

bool IsOpaque(const BgraImage& image) {
    for (size_t i = 3; i < image.pixels.size(); i += 4) {
        if (image.pixels[i] != 255) {
            return false;
        }
    }
    return true;
}

bool DibToBgra(const uint8_t* dib, size_t size, BgraImage& out) {
    out = BgraImage();
    if (dib == nullptr || size < BitmapInfoHeaderSize) {
        return false;
    }

    const uint32_t headerSize = ReadU32(dib);
    if (headerSize < BitmapInfoHeaderSize || headerSize > size) {
        return false;
    }
    const int32_t rawWidth = static_cast<int32_t>(ReadU32(dib + 4));
    const int32_t rawHeight = static_cast<int32_t>(ReadU32(dib + 8));
    const uint16_t planes = ReadU16(dib + 12);
    const uint16_t bitCount = ReadU16(dib + 14);
    const uint32_t compression = ReadU32(dib + 16);
    const uint32_t colorsUsed = ReadU32(dib + 32);

    if (planes != 1 || rawWidth <= 0 || rawHeight == 0 || rawHeight == INT32_MIN) {
        return false;
    }
    const bool topDown = rawHeight < 0;
    const uint64_t width = static_cast<uint64_t>(rawWidth);
    const uint64_t height = static_cast<uint64_t>(topDown ? -static_cast<int64_t>(rawHeight) : static_cast<int64_t>(rawHeight));
    if (width * height > MaxBitmapBytes / 4) {
        return false; // both factors are below 2^31, so the product cannot overflow
    }
    if (bitCount != 1 && bitCount != 4 && bitCount != 8 && bitCount != 16 && bitCount != 24 && bitCount != 32) {
        return false;
    }
    const bool bitfields = compression == CompressionBitfields || compression == CompressionAlphaBitfields;
    if (compression != CompressionRgb && !bitfields) {
        return false; // RLE, JPEG and PNG compression are not clipboard bitmaps we convert
    }
    if (bitfields && bitCount != 16 && bitCount != 32) {
        return false;
    }

    // Channel layout. Masks sit at offset 40 whether they are part of a V4/V5 header or follow a 40 byte header.
    Channel red;
    Channel green;
    Channel blue;
    Channel alpha;
    size_t maskBytesAfterHeader = 0;
    if (bitfields) {
        if (size < 52) {
            return false;
        }
        const bool alphaPresent = headerSize >= 56 || compression == CompressionAlphaBitfields;
        red = MakeChannel(ReadU32(dib + 40));
        green = MakeChannel(ReadU32(dib + 44));
        blue = MakeChannel(ReadU32(dib + 48));
        if (alphaPresent) {
            if (size < 56) {
                return false;
            }
            alpha = MakeChannel(ReadU32(dib + 52));
        }
        if (headerSize == BitmapInfoHeaderSize) {
            maskBytesAfterHeader = alphaPresent ? 16 : 12;
        }
        if (!red.valid || !green.valid || !blue.valid) {
            return false;
        }
    } else if (bitCount == 16) {
        red = MakeChannel(0x7C00);
        green = MakeChannel(0x03E0);
        blue = MakeChannel(0x001F);
    } else if (bitCount == 32) {
        red = MakeChannel(0x00FF0000);
        green = MakeChannel(0x0000FF00);
        blue = MakeChannel(0x000000FF);
    }

    uint64_t paletteEntries = colorsUsed;
    if (bitCount <= 8) {
        const uint64_t maxEntries = 1ull << bitCount;
        if (paletteEntries == 0) {
            paletteEntries = maxEntries;
        }
        if (paletteEntries > maxEntries) {
            return false;
        }
    } else if (paletteEntries > 65536) {
        return false;
    }

    const uint64_t paletteOffset = static_cast<uint64_t>(headerSize) + maskBytesAfterHeader;
    const uint64_t pixelOffset = paletteOffset + paletteEntries * 4;
    const uint64_t stride = ((width * bitCount + 31) / 32) * 4;
    const uint64_t pixelBytes = stride * height;
    if (pixelOffset > size || pixelBytes > size - pixelOffset) {
        return false; // truncated
    }
    const uint8_t* palette = dib + paletteOffset;
    const uint8_t* rows = dib + pixelOffset;

    out.width = static_cast<uint32_t>(width);
    out.height = static_cast<uint32_t>(height);
    out.pixels.assign(static_cast<size_t>(width * height * 4), 0);

    const bool hasAlphaChannel = bitCount == 32 && alpha.valid;
    bool anyAlpha = false;
    const bool plain32 = bitCount == 32 && !bitfields;

    for (uint64_t y = 0; y < height; ++y) {
        const uint64_t sourceRow = topDown ? y : height - 1 - y;
        const uint8_t* source = rows + sourceRow * stride;
        uint8_t* target = out.pixels.data() + y * width * 4;

        for (uint64_t x = 0; x < width; ++x, target += 4) {
            uint8_t b = 0;
            uint8_t g = 0;
            uint8_t r = 0;
            uint8_t a = 255;

            if (plain32) {
                b = source[x * 4];
                g = source[x * 4 + 1];
                r = source[x * 4 + 2];
            } else if (bitCount == 24) {
                b = source[x * 3];
                g = source[x * 3 + 1];
                r = source[x * 3 + 2];
            } else if (bitCount == 32 || bitCount == 16) {
                const uint32_t pixel = bitCount == 32 ? ReadU32(source + x * 4) : ReadU16(source + x * 2);
                r = ExtractChannel(pixel, red);
                g = ExtractChannel(pixel, green);
                b = ExtractChannel(pixel, blue);
                if (hasAlphaChannel) {
                    a = ExtractChannel(pixel, alpha);
                    if (a != 0) {
                        anyAlpha = true;
                    }
                }
            } else {
                uint32_t index = 0;
                if (bitCount == 8) {
                    index = source[x];
                } else if (bitCount == 4) {
                    const uint8_t packed = source[x / 2];
                    index = (x % 2 == 0) ? (packed >> 4) : (packed & 0x0F);
                } else {
                    index = (source[x / 8] >> (7 - (x % 8))) & 1u;
                }
                if (index < paletteEntries) {
                    const uint8_t* entry = palette + static_cast<size_t>(index) * 4;
                    b = entry[0];
                    g = entry[1];
                    r = entry[2];
                }
            }

            target[0] = b;
            target[1] = g;
            target[2] = r;
            target[3] = a;
        }
    }

    // Many programs declare an alpha mask but never fill it; an all-zero alpha channel would make the image invisible.
    if (hasAlphaChannel && !anyAlpha) {
        for (size_t i = 3; i < out.pixels.size(); i += 4) {
            out.pixels[i] = 255;
        }
    }
    return true;
}

std::vector<uint8_t> BgraToDib(const BgraImage& image, DibFlavor flavor) {
    std::vector<uint8_t> dib;
    if (!IsConsistent(image)) {
        return dib;
    }

    const uint32_t bitCount = flavor == DibFlavor::Opaque24 ? 24 : 32;
    const uint32_t headerSize = flavor == DibFlavor::V5Alpha ? BitmapV5HeaderSize : BitmapInfoHeaderSize;
    const size_t stride = ((static_cast<size_t>(image.width) * bitCount + 31) / 32) * 4;
    const size_t pixelBytes = stride * image.height;

    dib.assign(headerSize + pixelBytes, 0);
    uint8_t* header = dib.data();
    WriteU32(header + 0, headerSize);
    WriteU32(header + 4, image.width);
    WriteU32(header + 8, image.height); // positive height: rows are stored bottom-up
    WriteU16(header + 12, 1);
    WriteU16(header + 14, static_cast<uint16_t>(bitCount));
    WriteU32(header + 16, flavor == DibFlavor::V5Alpha ? CompressionBitfields : CompressionRgb);
    WriteU32(header + 20, static_cast<uint32_t>(pixelBytes));
    if (flavor == DibFlavor::V5Alpha) {
        WriteU32(header + 40, 0x00FF0000u); // red
        WriteU32(header + 44, 0x0000FF00u); // green
        WriteU32(header + 48, 0x000000FFu); // blue
        WriteU32(header + 52, 0xFF000000u); // alpha
        WriteU32(header + 56, ColorSpaceSrgb);
        WriteU32(header + 108, IntentImages);
    }

    uint8_t* rows = dib.data() + headerSize;
    for (uint32_t y = 0; y < image.height; ++y) {
        const uint8_t* source = image.pixels.data() + static_cast<size_t>(y) * image.width * 4;
        uint8_t* target = rows + static_cast<size_t>(image.height - 1 - y) * stride;
        if (flavor == DibFlavor::Opaque24) {
            for (uint32_t x = 0; x < image.width; ++x) {
                target[x * 3] = source[x * 4];
                target[x * 3 + 1] = source[x * 4 + 1];
                target[x * 3 + 2] = source[x * 4 + 2];
            }
        } else {
            std::memcpy(target, source, static_cast<size_t>(image.width) * 4);
        }
    }
    return dib;
}

std::vector<uint8_t> EncodePng(const BgraImage& image) {
    std::vector<uint8_t> png;
    if (!IsConsistent(image)) {
        return png;
    }
    ComScope com;
    if (!com.IsUsable()) {
        return png;
    }
    ComPtr<IWICImagingFactory> factory;
    if (!CreateWicFactory(factory)) {
        return png;
    }

    ComPtr<IStream> stream;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream))) {
        return png;
    }
    ComPtr<IWICBitmapEncoder> encoder;
    if (FAILED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) ||
        FAILED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache))) {
        return png;
    }
    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> options;
    if (FAILED(encoder->CreateNewFrame(&frame, &options)) || FAILED(frame->Initialize(options.Get())) ||
        FAILED(frame->SetSize(image.width, image.height))) {
        return png;
    }

    const bool opaque = IsOpaque(image);
    const WICPixelFormatGUID wanted = opaque ? GUID_WICPixelFormat24bppBGR : GUID_WICPixelFormat32bppBGRA;
    WICPixelFormatGUID format = wanted;
    if (FAILED(frame->SetPixelFormat(&format)) || !IsEqualGUID(format, wanted)) {
        return png;
    }

    HRESULT written = E_FAIL;
    if (opaque) {
        std::vector<uint8_t> rgb(static_cast<size_t>(image.width) * image.height * 3);
        for (size_t i = 0, count = static_cast<size_t>(image.width) * image.height; i < count; ++i) {
            rgb[i * 3] = image.pixels[i * 4];
            rgb[i * 3 + 1] = image.pixels[i * 4 + 1];
            rgb[i * 3 + 2] = image.pixels[i * 4 + 2];
        }
        written = frame->WritePixels(image.height, image.width * 3, static_cast<UINT>(rgb.size()), rgb.data());
    } else {
        written = frame->WritePixels(image.height, image.width * 4, static_cast<UINT>(image.pixels.size()),
                                     const_cast<BYTE*>(image.pixels.data()));
    }
    if (FAILED(written) || FAILED(frame->Commit()) || FAILED(encoder->Commit())) {
        return png;
    }

    STATSTG stat = {};
    HGLOBAL global = nullptr;
    if (FAILED(stream->Stat(&stat, STATFLAG_NONAME)) || FAILED(GetHGlobalFromStream(stream.Get(), &global)) || global == nullptr) {
        return png;
    }
    const size_t length = static_cast<size_t>(stat.cbSize.QuadPart);
    const void* data = GlobalLock(global);
    if (data != nullptr) {
        if (length <= GlobalSize(global)) {
            png.assign(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + length);
        }
        GlobalUnlock(global);
    }
    return png;
}

bool DecodePng(const uint8_t* png, size_t size, BgraImage& out) {
    out = BgraImage();
    if (!IsPngSignature(png, size) || size > 0xFFFFFFFFu) {
        return false;
    }
    ComScope com;
    if (!com.IsUsable()) {
        return false;
    }
    ComPtr<IWICImagingFactory> factory;
    if (!CreateWicFactory(factory)) {
        return false;
    }

    ComPtr<IWICStream> stream;
    if (FAILED(factory->CreateStream(&stream)) || FAILED(stream->InitializeFromMemory(const_cast<BYTE*>(png), static_cast<DWORD>(size)))) {
        return false;
    }
    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(factory->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder))) {
        return false;
    }
    GUID container = {};
    if (FAILED(decoder->GetContainerFormat(&container)) || !IsEqualGUID(container, GUID_ContainerFormatPng)) {
        return false;
    }
    ComPtr<IWICBitmapFrameDecode> frame;
    UINT width = 0;
    UINT height = 0;
    if (FAILED(decoder->GetFrame(0, &frame)) || FAILED(frame->GetSize(&width, &height)) || width == 0 || height == 0) {
        return false;
    }
    if (static_cast<uint64_t>(width) * height > MaxBitmapBytes / 4) {
        return false; // checked before anything is allocated
    }

    ComPtr<IWICFormatConverter> converter;
    if (FAILED(factory->CreateFormatConverter(&converter)) ||
        FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                     WICBitmapPaletteTypeCustom))) {
        return false;
    }
    std::vector<uint8_t> pixels(static_cast<size_t>(width) * height * 4);
    if (FAILED(converter->CopyPixels(nullptr, width * 4, static_cast<UINT>(pixels.size()), pixels.data()))) {
        return false;
    }
    out.width = width;
    out.height = height;
    out.pixels = std::move(pixels);
    return true;
}

std::vector<uint8_t> DibToPng(const uint8_t* dib, size_t size) {
    BgraImage image;
    if (!DibToBgra(dib, size, image)) {
        return std::vector<uint8_t>();
    }
    return EncodePng(image);
}

} // namespace ClipboardImage
} // namespace RemoteControl
