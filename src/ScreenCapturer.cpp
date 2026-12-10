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

bool ScreenCapturer::SwitchToActiveInputDesktop() {
    HDESK hInputDesk = OpenInputDesktop(0, FALSE, GENERIC_ALL);
    if (!hInputDesk) {
        return false;
    }
    BOOL ok = SetThreadDesktop(hInputDesk);
    CloseHandle(hInputDesk);
    return ok != FALSE;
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
                if (seenOutputs == outputIndex && !chosenOutput) {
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
    m_width = duplDesc.ModeDesc.Width;
    m_height = duplDesc.ModeDesc.Height;

    D3D11_TEXTURE2D_DESC texDesc = {};
    texDesc.Width = m_width;
    texDesc.Height = m_height;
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
        m_context->CopyResource(m_frameCopy.Get(), gpuTex.Get());
        outTexture = m_frameCopy;
    }

    m_duplication->ReleaseFrame();
    return SUCCEEDED(hr) && outTexture != nullptr;
}

} // namespace RemoteControl
