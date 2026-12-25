#include "ScreenCapturer.h"
#include <dxgi.h>
#include <iostream>

namespace RemoteControl {

ScreenCapturer::ScreenCapturer()
    : m_width(0),
      m_height(0),
      m_outputIndex(0) {
}

ScreenCapturer::~ScreenCapturer() {
    Shutdown();
}

static std::wstring GetDesktopName(HDESK desktop) {
    wchar_t name[256] = {0};
    DWORD needed = 0;
    return GetUserObjectInformationW(desktop, UOI_NAME, name, sizeof(name), &needed) ? std::wstring(name) : std::wstring();
}

// Runs for every input event. A desktop handle cannot be closed while a thread uses it, so the thread keeps the one it
// opened until it moves to another desktop; opening one per call leaked hundreds of thousands per hour.
bool ScreenCapturer::SwitchToActiveInputDesktop() {
    thread_local HDESK ownDesktop = nullptr;

    HDESK inputDesktop = OpenInputDesktop(0, FALSE, GENERIC_ALL);
    if (!inputDesktop) {
        return false;
    }
    const std::wstring inputName = GetDesktopName(inputDesktop);
    if (!inputName.empty() && inputName == GetDesktopName(GetThreadDesktop(GetCurrentThreadId()))) {
        CloseDesktop(inputDesktop);
        return true;
    }
    if (!SetThreadDesktop(inputDesktop)) {
        CloseDesktop(inputDesktop);
        return false;
    }
    if (ownDesktop) {
        CloseDesktop(ownDesktop);
    }
    ownDesktop = inputDesktop;
    return true;
}

bool ScreenCapturer::Initialize(uint32_t outputIndex) {
    Shutdown();
    m_outputIndex = outputIndex;
    SwitchToActiveInputDesktop();

    // The monitor (for example the Meta/MttVDD virtual display on the console session) may be attached to a
    // different DXGI adapter than the default one, so enumerate every adapter and pick the Nth attached output.
    Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(hr)) {
        ReportInitFailure(hr, "CreateDXGIFactory1 failed");
        return false;
    }

    Microsoft::WRL::ComPtr<IDXGIAdapter1> chosenAdapter;
    Microsoft::WRL::ComPtr<IDXGIOutput> chosenOutput;
    Microsoft::WRL::ComPtr<IDXGIAdapter1> firstAdapter;
    Microsoft::WRL::ComPtr<IDXGIOutput> firstOutput;
    uint32_t seenOutputs = 0;

    Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
    for (UINT adapterIndex = 0; factory->EnumAdapters1(adapterIndex, &adapter) != DXGI_ERROR_NOT_FOUND; ++adapterIndex) {
        Microsoft::WRL::ComPtr<IDXGIOutput> output;
        for (UINT index = 0; adapter->EnumOutputs(index, &output) != DXGI_ERROR_NOT_FOUND; ++index) {
            DXGI_OUTPUT_DESC outputDesc = {};
            if (SUCCEEDED(output->GetDesc(&outputDesc)) && outputDesc.AttachedToDesktop) {
                if (!firstOutput) {
                    firstAdapter = adapter;
                    firstOutput = output;
                }
                // 0 means the primary monitor, the one at the origin of the desktop; adapters list it at any position.
                const RECT& area = outputDesc.DesktopCoordinates;
                const bool isPrimary = area.left == 0 && area.top == 0;
                if ((outputIndex == 0 ? isPrimary : seenOutputs == outputIndex) && !chosenOutput) {
                    chosenAdapter = adapter;
                    chosenOutput = output;
                }
                ++seenOutputs;
            }
            output.Reset();
        }
        adapter.Reset();
    }

    if (!chosenOutput) {
        // Requested output index is gone: fall back to the first attached output.
        chosenAdapter = firstAdapter;
        chosenOutput = firstOutput;
        m_outputIndex = 0;
    }

    if (!chosenOutput) {
        ReportInitFailure(DXGI_ERROR_NOT_FOUND, "No display output is attached to the desktop of this session");
        return false;
    }

    DXGI_OUTPUT_DESC chosenDesc = {};
    if (SUCCEEDED(chosenOutput->GetDesc(&chosenDesc))) {
        m_desktopBounds = chosenDesc.DesktopCoordinates;
    }

    D3D_FEATURE_LEVEL featureLevels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0
    };
    D3D_FEATURE_LEVEL chosenLevel = D3D_FEATURE_LEVEL_11_0;

    hr = D3D11CreateDevice(
        chosenAdapter.Get(),
        D3D_DRIVER_TYPE_UNKNOWN,
        nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        featureLevels,
        ARRAYSIZE(featureLevels),
        D3D11_SDK_VERSION,
        &m_device,
        &chosenLevel,
        &m_context);

    if (FAILED(hr) || !m_device) {
        ReportInitFailure(hr, "D3D11CreateDevice failed");
        return false;
    }

    return InitDuplication(chosenOutput.Get());
}

void ScreenCapturer::ReportInitFailure(HRESULT hr, const char* stage) {
    m_lastInitFailure = hr;
    // Log each distinct failure cause once; the caller retries every few hundred milliseconds.
    if (hr != m_lastLoggedFailure) {
        m_lastLoggedFailure = hr;
        std::cerr << "[DXGI] " << stage << ": 0x" << std::hex << static_cast<unsigned long>(hr) << std::dec << std::endl;
    }
}

bool ScreenCapturer::InitDuplication(IDXGIOutput* output) {
    m_duplication.Reset();
    m_frameCopy.Reset();

    Microsoft::WRL::ComPtr<IDXGIOutput1> output1;
    if (FAILED(output->QueryInterface(IID_PPV_ARGS(&output1)))) {
        ReportInitFailure(E_NOINTERFACE, "IDXGIOutput1 unavailable");
        return false;
    }

    HRESULT hr = output1->DuplicateOutput(m_device.Get(), &m_duplication);
    if (FAILED(hr) || !m_duplication) {
        ReportInitFailure(hr, "DuplicateOutput failed");
        return false;
    }

    DXGI_OUTDUPL_DESC duplDesc = {};
    m_duplication->GetDesc(&duplDesc);
    const LONG desktopWidth = m_desktopBounds.right - m_desktopBounds.left;
    const LONG desktopHeight = m_desktopBounds.bottom - m_desktopBounds.top;
    m_rotation = duplDesc.Rotation;
    const bool isSideways = m_rotation == DXGI_MODE_ROTATION_ROTATE90 || m_rotation == DXGI_MODE_ROTATION_ROTATE270;
    m_width = desktopWidth > 0 ? static_cast<uint32_t>(desktopWidth) : duplDesc.ModeDesc.Width;
    m_height = desktopHeight > 0 ? static_cast<uint32_t>(desktopHeight) : duplDesc.ModeDesc.Height;

    D3D11_TEXTURE2D_DESC texDesc = {};
    texDesc.Width = isSideways ? m_height : m_width;
    texDesc.Height = isSideways ? m_width : m_height;
    texDesc.MipLevels = 1;
    texDesc.ArraySize = 1;
    texDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    texDesc.SampleDesc.Count = 1;
    texDesc.Usage = D3D11_USAGE_STAGING;
    texDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    hr = m_device->CreateTexture2D(&texDesc, nullptr, &m_frameCopy);
    if (FAILED(hr)) {
        m_duplication.Reset();
        ReportInitFailure(hr, "CreateTexture2D(staging) failed");
        return false;
    }

    m_lastInitFailure = S_OK;
    m_lastLoggedFailure = S_OK;
    std::cout << "[DXGI] Initialized Desktop Duplication " << m_width << "x" << m_height << std::endl;
    return true;
}

void ScreenCapturer::Shutdown() {
    m_frameCopy.Reset();
    m_duplication.Reset();
    m_context.Reset();
    m_device.Reset();
    m_width = 0;
    m_height = 0;
}

bool ScreenCapturer::CaptureFrame(uint32_t timeoutMs, Microsoft::WRL::ComPtr<ID3D11Texture2D>& outTexture, bool& outReinitRequired) {
    outReinitRequired = false;
    if (!m_duplication || !m_frameCopy) {
        outReinitRequired = true;
        return false;
    }

    DXGI_OUTDUPL_FRAME_INFO frameInfo = {};
    Microsoft::WRL::ComPtr<IDXGIResource> desktopResource;
    HRESULT hr = m_duplication->AcquireNextFrame(timeoutMs, &frameInfo, &desktopResource);

    if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
        // Screen hasn't changed; caller can reuse m_frameCopy if needed
        return false;
    }

    if (hr == DXGI_ERROR_ACCESS_LOST || hr == DXGI_ERROR_INVALID_CALL) {
        outReinitRequired = true;
        return false;
    }

    if (FAILED(hr)) {
        outReinitRequired = true;
        return false;
    }

    Microsoft::WRL::ComPtr<ID3D11Texture2D> gpuTex;
    hr = desktopResource.As(&gpuTex);
    if (SUCCEEDED(hr) && gpuTex) {
        D3D11_TEXTURE2D_DESC frameDesc = {};
        D3D11_TEXTURE2D_DESC copyDesc = {};
        gpuTex->GetDesc(&frameDesc);
        m_frameCopy->GetDesc(&copyDesc);
        if (frameDesc.Width != copyDesc.Width || frameDesc.Height != copyDesc.Height) {
            // CopyResource silently copies nothing between different sizes: a black picture. Use the size that is delivered.
            copyDesc.Width = frameDesc.Width;
            copyDesc.Height = frameDesc.Height;
            m_frameCopy.Reset();
            if (FAILED(m_device->CreateTexture2D(&copyDesc, nullptr, &m_frameCopy))) {
                m_duplication->ReleaseFrame();
                outReinitRequired = true;
                return false;
            }
        }
        m_context->CopyResource(m_frameCopy.Get(), gpuTex.Get());
        outTexture = m_frameCopy;
    }

    m_duplication->ReleaseFrame();
    return SUCCEEDED(hr) && outTexture != nullptr;
}

} // namespace RemoteControl
