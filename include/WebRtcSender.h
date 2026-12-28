#pragma once

#include <rtc/rtc.hpp>
#include <string>
#include <vector>
#include <map>
#include <mutex>
#include <atomic>
#include <thread>
#include <memory>
#include <functional>
#include "ClipboardSync.h"
#include "HostStreamConfig.h"
#include "ScreenCapturer.h"
#include "H264Encoder.h"
#include "InputInjector.h"
#include "SafetyManager.h"

namespace RemoteControl {

class WebRtcSender {
public:
    WebRtcSender(InputInjector& injector, SafetyManager& safetyManager);
    ~WebRtcSender();

    // Starts streaming. Returns false when another helper instance (for example the console-session
    // service worker) already owns the native screen stream, or when the config is unusable.
    bool Start(const NativeStreamConfig& config);
    void Stop();
    bool IsRunning() const;

    // Clipboard sync over the viewers' control DataChannel (docs/architecture.md section 26, path B). Call before Start().
    void SetClipboardService(ClipboardService* clipboardService);

    // The interactive helper leaves streaming to the SYSTEM worker while the service runs: only that one can still show the
    // lock screen and UAC prompts.
    void SetDelegateToService(bool isDelegating);
    // Asked before a saved stream is started, with the server's origin. Returns false while the answer is "no" or not known.
    void SetServerApproval(std::function<bool(const std::string&)> approval) { m_serverApproval = std::move(approval); }
    bool IsDelegating() const { return m_delegateToService.load(); }

    // True when this instance is not streaming but another helper instance holds the stream ownership lock.
    bool IsOwnedByOtherInstance() const;

    // Applies %ProgramData%\LanCamera\host-stream.json: starts when autoStart is set and nothing streams,
    // restarts when the persisted config changed, stops when autoStart was cleared. Called about once a second.
    void SyncWithPersistedConfig();

    static bool ConfigsEquivalent(const NativeStreamConfig& a, const NativeStreamConfig& b);
    static bool ParsePersistedConfig(const std::string& content, NativeStreamConfig& outConfig);
    static std::string EscapeJson(const std::string& s);

    NativeStreamConfig GetConfig() const;
    std::string GetStatusJson() const;
    bool HasPeers() const;

    // Load/save persisted config in %ProgramData%\LanCamera\host-stream.json
    static bool LoadPersistedConfig(NativeStreamConfig& outConfig);
    static bool SavePersistedConfig(const NativeStreamConfig& config);

private:
    struct PeerSession {
        std::string peerId;
        std::shared_ptr<rtc::PeerConnection> pc;
        std::shared_ptr<rtc::Track> videoTrack;
        std::shared_ptr<rtc::RtpPacketizationConfig> rtpConfig;
        std::shared_ptr<rtc::H264RtpPacketizer> packetizer;
        std::shared_ptr<rtc::DataChannel> controlDc;
        std::atomic<bool> trackOpen{false};
        std::atomic<uint64_t> clipboardId{0};   // subscriber / owner id in the ClipboardService (0 = none)
    };

    void StopInternal();
    bool AcquireOwnership();
    void ReleaseOwnership();
    static std::wstring GetOwnershipLockPath();

    std::shared_ptr<rtc::WebSocket> GetWebSocket() const;
    void CloseWebSocket();
    void SetLastError(const std::string& message);
    std::string GetLastErrorText() const;

    void ConnectWebSocket();
    bool IsCurrentWebSocket(const std::weak_ptr<rtc::WebSocket>& socket) const;
    void JoinRoom();
    void HandleJoinAnswer(const std::string& body);
    std::string GetSenderToken() const;
    void SetSenderToken(const std::string& token);
    // The viewer that may use mouse and keyboard changed: nothing it held down may stay pressed.
    void ReleaseControllerInput();
    void SchedulePeerRepair(const std::string& viewerId);
    void RepairFailedPeers();
    void HandleSocketIoMessage(const std::string& raw);
    void HandleSocketIoEvent(const std::string& eventName, const std::string& jsonPayload);
    void SendSocketIoEvent(const std::string& eventName, const std::string& jsonPayload, int ackId = -1);

    void CreatePeerForViewer(const std::string& viewerId);
    void RemovePeer(const std::string& viewerId);
    void CloseAllPeers();

    void CaptureAndStreamLoop();
    void DispatchControlMessage(const std::string& jsonMsg);

    // Entry point for every text message on a viewer's control DataChannel: clipboard messages go to the clipboard service
    // (only from the viewer that holds the control lease), everything else keeps going to DispatchControlMessage.
    void HandleControlChannelMessage(const std::shared_ptr<PeerSession>& session, const std::string& jsonMsg);
    // Disables the clipboard subscription of every session that is not the active controller.
    void ApplyClipboardLease();
    void ResetClipboardLease();
    void ReleaseClipboardSession(const std::shared_ptr<PeerSession>& session);

    static std::string ExtractJsonString(const std::string& json, const std::string& key);
    static float ExtractJsonFloat(const std::string& json, const std::string& key, float def = 0.0f);
    static int ExtractJsonInt(const std::string& json, const std::string& key, int def = 0);
    static bool ExtractJsonBool(const std::string& json, const std::string& key, bool def = false);
    static std::vector<std::string> ExtractJsonStringArray(const std::string& json, const std::string& key);

    InputInjector& m_injector;
    SafetyManager& m_safetyManager;

    NativeStreamConfig m_config;
    mutable std::mutex m_configMutex;

    std::shared_ptr<rtc::WebSocket> m_ws;
    mutable std::mutex m_wsMutex;
    std::mutex m_lifecycleMutex;
    HANDLE m_ownershipHandle;
    std::atomic<bool> m_wsConnected;
    std::atomic<bool> m_roomJoined;
    std::atomic<bool> m_joinRejected;
    std::atomic<bool> m_evicted;            // the sender page took the room back: stop for good, do not rejoin
    std::atomic<int> m_joinRefusals;
    std::atomic<bool> m_refusedForGood{false};
    std::function<bool(const std::string&)> m_serverApproval;
    std::atomic<bool> m_running;
    std::atomic<bool> m_capturerReady;
    std::atomic<bool> m_encoderReady;
    std::atomic<uint64_t> m_framesSent;
    std::atomic<int> m_nextAckId;

    struct PeerRepair {
        int attempts = 0;
        ULONGLONG dueMs = 0; // 0: nothing scheduled
    };
    std::atomic<bool> m_delegateToService{false};
    std::map<std::string, PeerRepair> m_peerRepairs;
    std::mutex m_repairMutex;
    std::map<std::string, std::shared_ptr<PeerSession>> m_peers;
    std::mutex m_peersMutex;

    ClipboardService* m_clipboard = nullptr;
    ClipboardLeaseTracker m_leaseTracker;

    ScreenCapturer m_capturer;
    H264Encoder m_encoder;
    std::thread m_captureThread;
    std::string m_lastError;
    mutable std::mutex m_errorMutex;
    std::string m_senderToken;
    mutable std::mutex m_tokenMutex;
};

} // namespace RemoteControl
