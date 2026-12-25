#include "H264Encoder.h"
#include <mferror.h>
#include <iostream>
#include <algorithm>
#include <cstring>

namespace RemoteControl {

H264Encoder::H264Encoder()
    : m_width(0),
      m_height(0),
      m_fps(30),
      m_bitrate(4000000),
      m_mfStarted(false),
      m_forceKeyFrameNext(true) {
}

H264Encoder::~H264Encoder() {
    Shutdown();
}

bool H264Encoder::Initialize(uint32_t width, uint32_t height, uint32_t fps, uint32_t bitrateBps) {
    Shutdown();

    // H.264 requires even width and height
    m_width = width & ~1u;
    m_height = height & ~1u;
    if (m_width == 0 || m_height == 0) {
        return false;
    }
    m_fps = fps > 0 ? fps : 30;
    m_bitrate = bitrateBps > 0 ? bitrateBps : 4000000;

    HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
    if (FAILED(hr)) {
        std::cerr << "[H264] MFStartup failed: 0x" << std::hex << hr << std::dec << std::endl;
        return false;
    }
    m_mfStarted = true;

    MFT_REGISTER_TYPE_INFO outputTypeInfo = { MFMediaType_Video, MFVideoFormat_H264 };
    IMFActivate** activates = nullptr;
    UINT32 activateCount = 0;

    hr = MFTEnumEx(
        MFT_CATEGORY_VIDEO_ENCODER,
        MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER,
        nullptr,
        &outputTypeInfo,
        &activates,
        &activateCount);

    if (FAILED(hr) || activateCount == 0) {
        std::cerr << "[H264] No synchronous H.264 MFT encoder found." << std::endl;
        Shutdown();
        return false;
    }

    hr = activates[0]->ActivateObject(IID_PPV_ARGS(&m_mft));
    for (UINT32 i = 0; i < activateCount; ++i) {
        activates[i]->Release();
    }
    CoTaskMemFree(activates);

    if (FAILED(hr) || !m_mft) {
        std::cerr << "[H264] Failed to activate H.264 MFT." << std::endl;
        Shutdown();
        return false;
    }

    m_mft.As(&m_codecApi);
    if (m_codecApi) {
        VARIANT var;
        VariantInit(&var);

        var.vt = VT_BOOL;
        var.boolVal = VARIANT_TRUE;
        m_codecApi->SetValue(&CODECAPI_AVLowLatencyMode, &var);

        var.vt = VT_UI4;
        var.ulVal = eAVEncCommonRateControlMode_CBR;
        m_codecApi->SetValue(&CODECAPI_AVEncCommonRateControlMode, &var);

        var.ulVal = m_bitrate;
        m_codecApi->SetValue(&CODECAPI_AVEncCommonMeanBitRate, &var);

        var.ulVal = m_fps * 2; // Keyframe every 2 seconds
        m_codecApi->SetValue(&CODECAPI_AVEncMPVGOPSize, &var);
    }

    // Set Output Type (H.264 Annex B, Baseline/Constrained Baseline for universal WebRTC browser decode)
    Microsoft::WRL::ComPtr<IMFMediaType> outType;
    MFCreateMediaType(&outType);
    outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    outType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    outType->SetUINT32(MF_MT_AVG_BITRATE, m_bitrate);
    MFSetAttributeSize(outType.Get(), MF_MT_FRAME_SIZE, m_width, m_height);
    MFSetAttributeRatio(outType.Get(), MF_MT_FRAME_RATE, m_fps, 1);
    outType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    outType->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_Base);

    hr = m_mft->SetOutputType(0, outType.Get(), 0);
    if (FAILED(hr)) {
        std::cerr << "[H264] SetOutputType failed: 0x" << std::hex << hr << std::dec << std::endl;
        Shutdown();
        return false;
    }

    // Set Input Type (NV12)
    Microsoft::WRL::ComPtr<IMFMediaType> inType;
    MFCreateMediaType(&inType);
    inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    inType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    MFSetAttributeSize(inType.Get(), MF_MT_FRAME_SIZE, m_width, m_height);
    MFSetAttributeRatio(inType.Get(), MF_MT_FRAME_RATE, m_fps, 1);
    inType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);

    hr = m_mft->SetInputType(0, inType.Get(), 0);
    if (FAILED(hr)) {
        std::cerr << "[H264] SetInputType(NV12) failed: 0x" << std::hex << hr << std::dec << std::endl;
        Shutdown();
        return false;
    }

    m_mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    m_mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);

    m_nv12Buffer.resize(static_cast<size_t>(m_width) * m_height * 3 / 2);
    m_forceKeyFrameNext = true;

    std::cout << "[H264] Initialized MF H.264 encoder " << m_width << "x" << m_height
              << " @ " << m_fps << "fps, " << (m_bitrate / 1000) << " kbps" << std::endl;
    return true;
}

void H264Encoder::Shutdown() {
    if (m_mft) {
        m_mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        m_mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
    }
    m_codecApi.Reset();
    m_mft.Reset();
    m_nv12Buffer.clear();

    if (m_mfStarted) {
        MFShutdown();
        m_mfStarted = false;
    }
}

void H264Encoder::ForceKeyFrame() {
    m_forceKeyFrameNext = true;
}

void H264Encoder::BgraToNv12(const uint8_t* bgra, int bgraStride,
                             uint32_t srcW, uint32_t srcH,
                             uint8_t* nv12, uint32_t dstW, uint32_t dstH) {
    const uint32_t w = std::min(srcW, dstW);
    const uint32_t h = std::min(srcH, dstH);
    uint8_t* yPlane = nv12;
    uint8_t* uvPlane = nv12 + static_cast<size_t>(dstW) * dstH;

    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t* row = bgra + static_cast<size_t>(y) * bgraStride;
        uint8_t* yOut = yPlane + static_cast<size_t>(y) * dstW;
        for (uint32_t x = 0; x < w; ++x) {
            int b = row[x * 4 + 0];
            int g = row[x * 4 + 1];
            int r = row[x * 4 + 2];
            int yVal = ((66 * r + 129 * g + 25 * b + 128) >> 8) + 16;
            yOut[x] = static_cast<uint8_t>(std::clamp(yVal, 0, 255));
        }
    }

    for (uint32_t y = 0; y < h; y += 2) {
        const uint8_t* row0 = bgra + static_cast<size_t>(y) * bgraStride;
        const uint8_t* row1 = bgra + static_cast<size_t>(y + 1) * bgraStride;
        uint8_t* uvOut = uvPlane + static_cast<size_t>(y / 2) * dstW;
        for (uint32_t x = 0; x < w; x += 2) {
            int b = (row0[x * 4 + 0] + row0[(x + 1) * 4 + 0] + row1[x * 4 + 0] + row1[(x + 1) * 4 + 0]) >> 2;
            int g = (row0[x * 4 + 1] + row0[(x + 1) * 4 + 1] + row1[x * 4 + 1] + row1[(x + 1) * 4 + 1]) >> 2;
            int r = (row0[x * 4 + 2] + row0[(x + 1) * 4 + 2] + row1[x * 4 + 2] + row1[(x + 1) * 4 + 2]) >> 2;
            int uVal = ((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128;
            int vVal = ((112 * r - 94 * g - 18 * b + 128) >> 8) + 128;
            uvOut[x + 0] = static_cast<uint8_t>(std::clamp(uVal, 0, 255));
            uvOut[x + 1] = static_cast<uint8_t>(std::clamp(vVal, 0, 255));
        }
    }
}

// Turns a frame of a rotated monitor clockwise by the given angle.
static void RotateBgra(const uint8_t* src, uint32_t srcStride, uint32_t srcW, uint32_t srcH, DXGI_MODE_ROTATION rotation,
                       std::vector<uint32_t>& dst, uint32_t& dstW, uint32_t& dstH) {
    const bool isSideways = rotation == DXGI_MODE_ROTATION_ROTATE90 || rotation == DXGI_MODE_ROTATION_ROTATE270;
    dstW = isSideways ? srcH : srcW;
    dstH = isSideways ? srcW : srcH;
    dst.resize(static_cast<size_t>(dstW) * dstH);
    for (uint32_t y = 0; y < srcH; ++y) {
        const uint32_t* row = reinterpret_cast<const uint32_t*>(src + static_cast<size_t>(y) * srcStride);
        for (uint32_t x = 0; x < srcW; ++x) {
            uint32_t outX = srcW - 1 - x; // 180 degrees
            uint32_t outY = srcH - 1 - y;
            if (rotation == DXGI_MODE_ROTATION_ROTATE90) {
                outX = srcH - 1 - y;
                outY = x;
            } else if (rotation == DXGI_MODE_ROTATION_ROTATE270) {
                outX = y;
                outY = srcW - 1 - x;
            }
            dst[static_cast<size_t>(outY) * dstW + outX] = row[x];
        }
    }
}

bool H264Encoder::EncodeFrame(ID3D11DeviceContext* context, ID3D11Texture2D* bgraStagingTex, DXGI_MODE_ROTATION rotation,
                              int64_t timestamp100Ns, std::vector<uint8_t>& outAnnexB) {
    outAnnexB.clear();
    if (!m_mft || !context || !bgraStagingTex) {
        return false;
    }

    D3D11_TEXTURE2D_DESC desc = {};
    bgraStagingTex->GetDesc(&desc);

    D3D11_MAPPED_SUBRESOURCE mapped = {};
    HRESULT hr = context->Map(bgraStagingTex, 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr)) {
        return false;
    }

    if (rotation == DXGI_MODE_ROTATION_UNSPECIFIED || rotation == DXGI_MODE_ROTATION_IDENTITY) {
        BgraToNv12(static_cast<const uint8_t*>(mapped.pData), static_cast<int>(mapped.RowPitch),
                   desc.Width, desc.Height, m_nv12Buffer.data(), m_width, m_height);
    } else {
        uint32_t rotatedW = 0;
        uint32_t rotatedH = 0;
        RotateBgra(static_cast<const uint8_t*>(mapped.pData), mapped.RowPitch, desc.Width, desc.Height, rotation,
                   m_rotatedFrame, rotatedW, rotatedH);
        BgraToNv12(reinterpret_cast<const uint8_t*>(m_rotatedFrame.data()), static_cast<int>(rotatedW * 4),
                   rotatedW, rotatedH, m_nv12Buffer.data(), m_width, m_height);
    }
    context->Unmap(bgraStagingTex, 0);

    if (m_forceKeyFrameNext && m_codecApi) {
        VARIANT var;
        VariantInit(&var);
        var.vt = VT_UI4;
        var.ulVal = 1;
        m_codecApi->SetValue(&CODECAPI_AVEncVideoForceKeyFrame, &var);
        m_forceKeyFrameNext = false;
    }

    Microsoft::WRL::ComPtr<IMFMediaBuffer> inBuf;
    DWORD bufSize = static_cast<DWORD>(m_nv12Buffer.size());
    hr = MFCreateMemoryBuffer(bufSize, &inBuf);
    if (FAILED(hr)) {
        return false;
    }

    BYTE* dst = nullptr;
    if (SUCCEEDED(inBuf->Lock(&dst, nullptr, nullptr))) {
        std::memcpy(dst, m_nv12Buffer.data(), bufSize);
        inBuf->Unlock();
        inBuf->SetCurrentLength(bufSize);
    }

    Microsoft::WRL::ComPtr<IMFSample> inSample;
    MFCreateSample(&inSample);
    inSample->AddBuffer(inBuf.Get());
    inSample->SetSampleTime(timestamp100Ns);
    inSample->SetSampleDuration(10000000LL / m_fps);

    hr = m_mft->ProcessInput(0, inSample.Get(), 0);
    if (FAILED(hr)) {
        return false;
    }

    MFT_OUTPUT_STREAM_INFO streamInfo = {};
    m_mft->GetOutputStreamInfo(0, &streamInfo);

    Microsoft::WRL::ComPtr<IMFSample> outSample;
    if (!(streamInfo.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES)) {
        MFCreateSample(&outSample);
        Microsoft::WRL::ComPtr<IMFMediaBuffer> outBuf;
        MFCreateMemoryBuffer(streamInfo.cbSize > 0 ? streamInfo.cbSize : 1024 * 1024, &outBuf);
        outSample->AddBuffer(outBuf.Get());
    }

    MFT_OUTPUT_DATA_BUFFER outputData = {};
    outputData.dwStreamID = 0;
    outputData.pSample = outSample.Get();
    DWORD status = 0;

    hr = m_mft->ProcessOutput(0, 1, &outputData, &status);
    if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
        return false;
    }
    if (FAILED(hr)) {
        return false;
    }

    IMFSample* produced = outputData.pSample;
    if (!produced) {
        return false;
    }

    Microsoft::WRL::ComPtr<IMFMediaBuffer> contiguous;
    if (SUCCEEDED(produced->ConvertToContiguousBuffer(&contiguous))) {
        BYTE* data = nullptr;
        DWORD len = 0;
        if (SUCCEEDED(contiguous->Lock(&data, nullptr, &len)) && len > 0) {
            outAnnexB.assign(data, data + len);
            contiguous->Unlock();
        }
    }

    if ((streamInfo.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) && outputData.pSample) {
        outputData.pSample->Release();
    }
    if (outputData.pEvents) {
        outputData.pEvents->Release();
    }

    return !outAnnexB.empty();
}

} // namespace RemoteControl
