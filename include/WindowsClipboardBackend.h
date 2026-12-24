#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>
#include "ClipboardSync.h"

namespace RemoteControl {

namespace ClipboardText {

// UTF-8 <-> UTF-16 with explicit lengths, so an embedded NUL does not cut the text short.
// Utf8ToWide fails for invalid UTF-8; WideToUtf8 replaces a lone surrogate with U+FFFD.
bool Utf8ToWide(const uint8_t* bytes, size_t size, std::wstring& out);
std::vector<uint8_t> WideToUtf8(const wchar_t* text, size_t length);

// Windows applications expect CRLF line breaks: every lone LF becomes CRLF, an existing CRLF is kept.
std::wstring NormalizeLineEndingsToCrlf(const std::wstring& text);

} // namespace ClipboardText

// The Windows clipboard.
//  - Read: text (CF_UNICODETEXT) wins; otherwise an image from the registered "PNG" format, else CF_DIBV5 / CF_DIB converted
//    to PNG with WIC.
//  - Write: text as CF_UNICODETEXT (lone LF becomes CRLF); an image as the registered "PNG" format plus CF_DIB (and CF_DIBV5
//    when the picture has transparency), converted from the PNG with WIC.
// The clipboard is opened with a bounded retry and always closed again. The desktop hook (for example
// ScreenCapturer::SwitchToActiveInputDesktop) is run by the service before it reads or writes, so the background service
// keeps working while the PC is locked.
class WindowsClipboardBackend : public IClipboardBackend {
public:
    using DesktopAttachHook = std::function<void()>;

    explicit WindowsClipboardBackend(DesktopAttachHook attachHook = DesktopAttachHook());

    uint32_t GetSequenceNumber() override;
    std::optional<ClipboardPayload> Read() override;
    bool Write(const ClipboardPayload& payload) override;
    void AttachToInputDesktop() override;

private:
    bool WriteText(const ClipboardPayload& payload);
    bool WriteImage(const ClipboardPayload& payload);

    DesktopAttachHook m_attachHook;
    unsigned int m_pngFormat;   // RegisterClipboardFormat("PNG"), 0 when registration failed
};

} // namespace RemoteControl
