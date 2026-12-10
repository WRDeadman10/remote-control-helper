#pragma once

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <cstdint>
#include <string>

namespace RemoteControl {

class ScreenCapturer {
public:
    ScreenCapturer();
    ~ScreenCapturer();

    bool Initialize(uint32_t outputIndex = 0);
    void Shutdown();

    // Captures next frame into an internal BGRA staging/GPU texture.
    // Returns true if a new frame was acquired, false on timeout (no screen change) or error.
    // Sets outReinitRequired=true if DXGI_ERROR_ACCESS_LOST occurred.
    bool CaptureFrame(uint32_t timeoutMs, Microsoft::WRL::ComPtr<ID3D11Texture2D>& outTexture, bool& outReinitRequired);

    ID3D11Device* GetDevice() const { return m_device.Get(); }
    ID3D11DeviceContext* GetContext() const { return m_context.Get(); }
    uint32_t GetWidth() const { return m_width; }
    uint32_t GetHeight() const { return m_height; }

    static bool SwitchToActiveInputDesktop();

    // Last HRESULT that made Initialize() fail (S_OK if none); used to log each failure cause only once.
    HRESULT GetLastInitFailure() const { return m_lastInitFailure; }

private:
    bool InitDuplication(IDXGIOutput* output);
    void ReportInitFailure(HRESULT hr, const char* stage);

    Microsoft::WRL::ComPtr<ID3D11Device> m_device;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> m_context;
    Microsoft::WRL::ComPtr<IDXGIOutputDuplication> m_duplication;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_frameCopy;

    uint32_t m_width;
    uint32_t m_height;
    uint32_t m_outputIndex;
    HRESULT m_lastInitFailure = S_OK;
    HRESULT m_lastLoggedFailure = S_OK;
};

} // namespace RemoteControl
