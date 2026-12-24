#include "WindowsClipboardBackend.h"
#include "ClipboardImage.h"
#include <windows.h>
#include <atomic>
#include <climits>
#include <cstring>
#include <iostream>

namespace RemoteControl {

namespace {

constexpr int OpenAttempts = 10;
constexpr DWORD OpenRetryDelayMs = 10;
// A DIB is the bitmap plus a small header and palette; anything bigger is refused before it is copied.
constexpr size_t MaxDibBytes = static_cast<size_t>(ClipboardImage::MaxBitmapBytes) + 1024 * 1024;

// The same warning at most every ten seconds: a stuck clipboard would otherwise repeat it on every change.
void LogThrottled(const std::string& text) {
    static std::atomic<ULONGLONG> lastLogMs{0};
    const ULONGLONG now = GetTickCount64();
    const ULONGLONG last = lastLogMs.load();
    if (last != 0 && now - last < 10000) {
        return;
    }
    lastLogMs.store(now);
    std::cerr << "[CLIPBOARD] " << text << std::endl;
}

// Opens the clipboard (bounded retry: another program may hold it for a few milliseconds) and always closes it again.
class ScopedClipboard {
public:
    explicit ScopedClipboard(HWND owner) {
        for (int attempt = 0; attempt < OpenAttempts; ++attempt) {
            if (OpenClipboard(owner)) {
                m_open = true;
                return;
            }
            if (attempt + 1 < OpenAttempts) {
                Sleep(OpenRetryDelayMs);
            }
        }
    }
    ~ScopedClipboard() {
        if (m_open) {
            CloseClipboard();
        }
    }
    ScopedClipboard(const ScopedClipboard&) = delete;
    ScopedClipboard& operator=(const ScopedClipboard&) = delete;

    bool IsOpen() const { return m_open; }

private:
    bool m_open = false;
};

// A message-only window that owns the clipboard while it is written (EmptyClipboard needs an owner for SetClipboardData to
// be reliable). It lives only for one write and is created after the thread attached to the input desktop.
class ClipboardOwnerWindow {
public:
    ClipboardOwnerWindow() {
        m_window = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
    }
    ~ClipboardOwnerWindow() {
        if (m_window != nullptr) {
            DestroyWindow(m_window);
        }
    }
    ClipboardOwnerWindow(const ClipboardOwnerWindow&) = delete;
    ClipboardOwnerWindow& operator=(const ClipboardOwnerWindow&) = delete;

    HWND Handle() const { return m_window; }

private:
    HWND m_window = nullptr;
};

enum class ReadResult { Ok, Missing, TooLarge };

// Copies a clipboard memory block out while the clipboard is open.
ReadResult ReadGlobalBytes(HANDLE handle, size_t maxBytes, std::vector<uint8_t>& out) {
    out.clear();
    if (handle == nullptr) {
        return ReadResult::Missing;
    }
    const SIZE_T size = GlobalSize(handle);
    if (size == 0) {
        return ReadResult::Missing;
    }
    if (size > maxBytes) {
        return ReadResult::TooLarge;
    }
    const void* data = GlobalLock(handle);
    if (data == nullptr) {
        return ReadResult::Missing;
    }
    out.assign(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + size);
    GlobalUnlock(handle);
    return ReadResult::Ok;
}

// CF_UNICODETEXT is NUL terminated and its memory block is often larger than the text.
ReadResult ReadUnicodeText(std::wstring& out) {
    out.clear();
    HANDLE handle = GetClipboardData(CF_UNICODETEXT);
    if (handle == nullptr) {
        return ReadResult::Missing;
    }
    const size_t capacity = GlobalSize(handle) / sizeof(wchar_t);
    const wchar_t* data = static_cast<const wchar_t*>(GlobalLock(handle));
    if (data == nullptr) {
        return ReadResult::Missing;
    }
    size_t length = 0;
    // Every UTF-16 unit takes at least one UTF-8 byte, so more units than the byte limit can never fit.
    while (length < capacity && length <= ClipboardLimits::MaxTextBytes && data[length] != L'\0') {
        ++length;
    }
    ReadResult result = ReadResult::Ok;
    if (length > ClipboardLimits::MaxTextBytes) {
        result = ReadResult::TooLarge;
    } else {
        out.assign(data, length);
    }
    GlobalUnlock(handle);
    return result;
}

// Moveable global memory holding a copy of the bytes (the clipboard takes ownership after a successful SetClipboardData).
HGLOBAL AllocateGlobalCopy(const void* data, size_t size) {
    HGLOBAL handle = GlobalAlloc(GMEM_MOVEABLE, size);
    if (handle == nullptr) {
        return nullptr;
    }
    void* target = GlobalLock(handle);
    if (target == nullptr) {
        GlobalFree(handle);
        return nullptr;
    }
    std::memcpy(target, data, size);
    GlobalUnlock(handle);
    return handle;
}

} // namespace

namespace ClipboardText {

bool Utf8ToWide(const uint8_t* bytes, size_t size, std::wstring& out) {
    out.clear();
    if (size == 0) {
        return true;
    }
    if (bytes == nullptr || size > static_cast<size_t>(INT_MAX)) {
        return false;
    }
    const char* source = reinterpret_cast<const char*>(bytes);
    const int needed = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, source, static_cast<int>(size), nullptr, 0);
    if (needed <= 0) {
        return false;
    }
    out.resize(static_cast<size_t>(needed));
    const int written = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, source, static_cast<int>(size), &out[0], needed);
    if (written != needed) {
        out.clear();
        return false;
    }
    return true;
}

std::vector<uint8_t> WideToUtf8(const wchar_t* text, size_t length) {
    std::vector<uint8_t> out;
    if (text == nullptr || length == 0 || length > static_cast<size_t>(INT_MAX)) {
        return out;
    }
    const int needed = WideCharToMultiByte(CP_UTF8, 0, text, static_cast<int>(length), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return out;
    }
    out.resize(static_cast<size_t>(needed));
    const int written = WideCharToMultiByte(CP_UTF8, 0, text, static_cast<int>(length), reinterpret_cast<char*>(out.data()),
                                            needed, nullptr, nullptr);
    if (written != needed) {
        out.clear();
    }
    return out;
}

std::wstring NormalizeLineEndingsToCrlf(const std::wstring& text) {
    std::wstring out;
    out.reserve(text.size() + text.size() / 16 + 8);
    for (size_t i = 0; i < text.size(); ++i) {
        const wchar_t c = text[i];
        if (c == L'\n' && (i == 0 || text[i - 1] != L'\r')) {
            out += L'\r';
        }
        out += c;
    }
    return out;
}

} // namespace ClipboardText

WindowsClipboardBackend::WindowsClipboardBackend(DesktopAttachHook attachHook)
    : m_attachHook(std::move(attachHook)),
      m_pngFormat(RegisterClipboardFormatW(L"PNG")) {
}

void WindowsClipboardBackend::AttachToInputDesktop() {
    if (m_attachHook) {
        m_attachHook();
    }
}

uint32_t WindowsClipboardBackend::GetSequenceNumber() {
    return static_cast<uint32_t>(GetClipboardSequenceNumber());
}

std::optional<ClipboardPayload> WindowsClipboardBackend::Read() {
    std::wstring text;
    bool hasText = false;
    std::vector<uint8_t> png;
    std::vector<uint8_t> dib;

    // Everything is copied out while the clipboard is open; the slow conversions run after it is closed again.
    {
        ScopedClipboard clipboard(nullptr);
        if (!clipboard.IsOpen()) {
            LogThrottled("Could not open the clipboard (another program is holding it).");
            return std::nullopt;
        }

        if (IsClipboardFormatAvailable(CF_UNICODETEXT)) {
            const ReadResult textResult = ReadUnicodeText(text);
            if (textResult == ReadResult::TooLarge) {
                std::cerr << "[CLIPBOARD] The clipboard text is over " << ClipboardLimits::MaxTextBytes << " bytes; not sent." << std::endl;
                return std::nullopt; // text wins: an oversized text is not replaced by an accompanying picture
            }
            if (textResult == ReadResult::Missing) {
                return std::nullopt;
            }
            hasText = !text.empty();
        }

        if (!hasText) {
            if (m_pngFormat != 0 && IsClipboardFormatAvailable(m_pngFormat)) {
                const ReadResult pngResult = ReadGlobalBytes(GetClipboardData(m_pngFormat), ClipboardLimits::MaxImageBytes, png);
                if (pngResult == ReadResult::TooLarge) {
                    std::cerr << "[CLIPBOARD] The clipboard picture is over " << ClipboardLimits::MaxImageBytes << " bytes; not sent." << std::endl;
                    return std::nullopt;
                }
                const size_t extent = ClipboardImage::PngExtent(png.data(), png.size());
                if (extent == 0) {
                    png.clear(); // not a PNG after all: fall back to the bitmap formats
                } else {
                    png.resize(extent);
                }
            }
            if (png.empty()) {
                HANDLE handle = IsClipboardFormatAvailable(CF_DIBV5) ? GetClipboardData(CF_DIBV5) : nullptr;
                if (handle == nullptr && IsClipboardFormatAvailable(CF_DIB)) {
                    handle = GetClipboardData(CF_DIB);
                }
                if (ReadGlobalBytes(handle, MaxDibBytes, dib) == ReadResult::TooLarge) {
                    std::cerr << "[CLIPBOARD] The clipboard bitmap is too large to convert; not sent." << std::endl;
                    return std::nullopt;
                }
            }
        }
    }

    ClipboardPayload payload;
    if (hasText) {
        payload.kind = ClipboardKind::Text;
        payload.bytes = ClipboardText::WideToUtf8(text.data(), text.size());
        if (payload.bytes.empty()) {
            return std::nullopt;
        }
        return payload;
    }

    if (png.empty() && !dib.empty()) {
        png = ClipboardImage::DibToPng(dib.data(), dib.size());
    }
    if (png.empty()) {
        return std::nullopt;
    }
    if (png.size() > ClipboardLimits::MaxImageBytes) {
        std::cerr << "[CLIPBOARD] The clipboard picture is " << png.size() << " bytes as PNG, over the limit; not sent." << std::endl;
        return std::nullopt;
    }
    payload.kind = ClipboardKind::Image;
    payload.bytes = std::move(png);
    return payload;
}

bool WindowsClipboardBackend::Write(const ClipboardPayload& payload) {
    if (payload.bytes.empty() || payload.bytes.size() > ClipboardKindLimit(payload.kind)) {
        return false;
    }
    return payload.kind == ClipboardKind::Image ? WriteImage(payload) : WriteText(payload);
}

bool WindowsClipboardBackend::WriteText(const ClipboardPayload& payload) {
    std::wstring wide;
    if (!ClipboardText::Utf8ToWide(payload.bytes.data(), payload.bytes.size(), wide)) {
        return false; // not valid UTF-8
    }
    wide = ClipboardText::NormalizeLineEndingsToCrlf(wide);

    // The terminating NUL is part of the block.
    std::vector<wchar_t> block(wide.begin(), wide.end());
    block.push_back(L'\0');
    HGLOBAL handle = AllocateGlobalCopy(block.data(), block.size() * sizeof(wchar_t));
    if (handle == nullptr) {
        return false;
    }

    ClipboardOwnerWindow owner;
    ScopedClipboard clipboard(owner.Handle());
    if (!clipboard.IsOpen() || !EmptyClipboard()) {
        GlobalFree(handle);
        return false;
    }
    if (SetClipboardData(CF_UNICODETEXT, handle) == nullptr) {
        GlobalFree(handle);
        return false;
    }
    return true;
}

bool WindowsClipboardBackend::WriteImage(const ClipboardPayload& payload) {
    if (m_pngFormat == 0 || ClipboardImage::PngExtent(payload.bytes.data(), payload.bytes.size()) == 0) {
        return false;
    }

    // Decode first (also proves the bytes really are a PNG of a sane size), then build the bitmap formats.
    HGLOBAL pngHandle = nullptr;
    HGLOBAL dibV5Handle = nullptr;
    HGLOBAL dibHandle = nullptr;
    {
        BgraImage image;
        if (!ClipboardImage::DecodePng(payload.bytes.data(), payload.bytes.size(), image)) {
            return false;
        }
        const bool opaque = ClipboardImage::IsOpaque(image);

        pngHandle = AllocateGlobalCopy(payload.bytes.data(), payload.bytes.size());
        if (!opaque) {
            std::vector<uint8_t> dibV5 = ClipboardImage::BgraToDib(image, ClipboardImage::DibFlavor::V5Alpha);
            if (!dibV5.empty()) {
                dibV5Handle = AllocateGlobalCopy(dibV5.data(), dibV5.size());
            }
        }
        std::vector<uint8_t> dib = ClipboardImage::BgraToDib(
            image, opaque ? ClipboardImage::DibFlavor::Opaque24 : ClipboardImage::DibFlavor::Bgra32);
        if (!dib.empty()) {
            dibHandle = AllocateGlobalCopy(dib.data(), dib.size());
        }
    }
    if (pngHandle == nullptr && dibV5Handle == nullptr && dibHandle == nullptr) {
        return false;
    }

    ClipboardOwnerWindow owner;
    ScopedClipboard clipboard(owner.Handle());
    if (!clipboard.IsOpen() || !EmptyClipboard()) {
        GlobalFree(pngHandle);
        GlobalFree(dibV5Handle);
        GlobalFree(dibHandle);
        return false;
    }

    // Highest fidelity first. A handle the clipboard did not take stays ours and must be freed.
    bool anyStored = false;
    struct Item {
        UINT format;
        HGLOBAL handle;
    };
    const Item items[] = {{m_pngFormat, pngHandle}, {CF_DIBV5, dibV5Handle}, {CF_DIB, dibHandle}};
    for (const Item& item : items) {
        if (item.handle == nullptr) {
            continue;
        }
        if (SetClipboardData(item.format, item.handle) != nullptr) {
            anyStored = true;
        } else {
            GlobalFree(item.handle);
        }
    }
    return anyStored;
}

} // namespace RemoteControl
