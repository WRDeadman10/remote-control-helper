#pragma once

#include <windows.h>
#include <d3d11.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <icodecapi.h>
#include <codecapi.h>
#include <wrl/client.h>
#include <atomic>
#include <cstdint>
#include <vector>

namespace RemoteControl {

class H264Encoder {
public:
    H264Encoder();
    ~H264Encoder();

    bool Initialize(uint32_t width, uint32_t height, uint32_t fps = 30, uint32_t bitrateBps = 4000000);
    void Shutdown();

    // Encodes a BGRA32 staging texture into Annex-B H.264 NAL units.
    // Returns true if an encoded output packet was produced.
    // rotation: how far the frame must be turned to look like the desktop.
    bool EncodeFrame(ID3D11DeviceContext* context, ID3D11Texture2D* bgraStagingTex, DXGI_MODE_ROTATION rotation,
                     int64_t timestamp100Ns, std::vector<uint8_t>& outAnnexB);

    void ForceKeyFrame();

    uint32_t GetWidth() const { return m_width; }
    uint32_t GetHeight() const { return m_height; }

private:
    static void BgraToNv12(const uint8_t* bgra, int bgraStride,
                           uint32_t srcW, uint32_t srcH,
                           uint8_t* nv12, uint32_t dstW, uint32_t dstH);

    Microsoft::WRL::ComPtr<IMFTransform> m_mft;
    Microsoft::WRL::ComPtr<ICodecAPI> m_codecApi;
    std::vector<uint8_t> m_nv12Buffer;
    std::vector<uint32_t> m_rotatedFrame;

    uint32_t m_width;
    uint32_t m_height;
    uint32_t m_fps;
    uint32_t m_bitrate;
    bool m_mfStarted;
    std::atomic<bool> m_forceKeyFrameNext;
};

} // namespace RemoteControl
