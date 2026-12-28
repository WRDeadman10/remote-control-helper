#include "WebRtcSender.h"
#include "KeycodeMapper.h"
#include "DataPaths.h"
#include "JsonLite.h"
#include "HttpGuard.h"
#include <windows.h>
#include <shlobj.h>
#include <iostream>
#include <fstream>
#include <sstream>
#include <chrono>
#include <algorithm>

namespace RemoteControl {

// Routes libdatachannel diagnostics (ICE/DTLS/SRTP failures) to stderr. Warnings by default;
// LANCAM_RTC_LOG=debug|info|verbose raises the level for troubleshooting.
static void EnsureRtcLogger() {
    static std::once_flag initFlag;
    std::call_once(initFlag, []() {
        rtc::LogLevel level = rtc::LogLevel::Warning;
        char levelText[16] = {0};
        if (GetEnvironmentVariableA("LANCAM_RTC_LOG", levelText, sizeof(levelText)) > 0) {
            std::string value(levelText);
            if (value == "debug") level = rtc::LogLevel::Debug;
            else if (value == "info") level = rtc::LogLevel::Info;
            else if (value == "verbose") level = rtc::LogLevel::Verbose;
        }
        rtc::InitLogger(level, [](rtc::LogLevel, std::string message) {
            std::cerr << "[RTC] " << message << std::endl;
        });
    });
}

static std::wstring GetHostConfigPath() {
    return GetDataDirectory() + L"\\host-stream.json";
}

// Reads a JSON boolean. False when the key is missing or not a boolean (ExtractBool falls back to the default, so a key
// that gives different answers for two defaults is not there).
static bool TryReadJsonBool(const std::string& json, const char* key, bool& value) {
    const bool whenDefaultFalse = JsonLite::ExtractBool(json, key, false);
    const bool whenDefaultTrue = JsonLite::ExtractBool(json, key, true);
    if (whenDefaultFalse != whenDefaultTrue) {
        return false;
    }
    value = whenDefaultFalse;
    return true;
}

// Sends one clipboard message on a viewer's control channel. A large picture is hundreds of messages, so this waits while the
// channel's send buffer is full instead of queueing megabytes on a slow link; it gives up after a few seconds or when the
// channel closes.
static bool SendOnControlChannel(const std::shared_ptr<rtc::DataChannel>& channel, const std::string& message) {
    constexpr size_t MaxBufferedBytes = 1024 * 1024;
    constexpr int MaxWaitMs = 5000;
    int waitedMs = 0;
    while (channel->isOpen() && channel->bufferedAmount() > MaxBufferedBytes) {
        if (waitedMs >= MaxWaitMs) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        waitedMs += 5;
    }
    if (!channel->isOpen()) {
        return false;
    }
    try {
        channel->send(std::string(message));
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

WebRtcSender::WebRtcSender(InputInjector& injector, SafetyManager& safetyManager)
    : m_injector(injector),
      m_safetyManager(safetyManager),
      m_ownershipHandle(INVALID_HANDLE_VALUE),
      m_wsConnected(false),
      m_roomJoined(false),
      m_joinRejected(false),
      m_evicted(false),
      m_joinRefusals(0),
      m_running(false),
      m_capturerReady(false),
      m_encoderReady(false),
      m_framesSent(0),
      m_nextAckId(1) {
}

WebRtcSender::~WebRtcSender() {
    Stop();
}

void WebRtcSender::SetClipboardService(ClipboardService* clipboardService) {
    m_clipboard = clipboardService;
}

bool WebRtcSender::ParsePersistedConfig(const std::string& content, NativeStreamConfig& outConfig) {
    return ParseHostStreamConfig(content, outConfig);
}

bool WebRtcSender::LoadPersistedConfig(NativeStreamConfig& outConfig) {
    std::ifstream ifs(GetHostConfigPath());
    if (!ifs.is_open()) {
        return false;
    }
    std::stringstream ss;
    ss << ifs.rdbuf();
    return ParsePersistedConfig(ss.str(), outConfig);
}

bool WebRtcSender::ConfigsEquivalent(const NativeStreamConfig& a, const NativeStreamConfig& b) {
    return HostStreamConfigsEquivalent(a, b);
}

bool WebRtcSender::SavePersistedConfig(const NativeStreamConfig& config) {
    // Write a temp file and rename it over the real one: the other helper instance reads this file once a second, and a
    // half-written file used to be read as "autoStart missing" which stops the stream.
    const std::wstring finalPath = GetHostConfigPath();
    const std::wstring tempPath = finalPath + L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp";
    std::ostringstream ofs;
    ofs << "{\n"
        << "  \"serverUrl\": \"" << EscapeJson(config.serverUrl) << "\",\n"
        << "  \"roomId\": \"" << EscapeJson(config.roomId) << "\",\n"
        << "  \"pin\": \"" << EscapeJson(config.pin) << "\",\n"
        << "  \"iceUrls\": [";
    for (size_t i = 0; i < config.iceUrls.size(); ++i) {
        if (i > 0) ofs << ", ";
        ofs << "\"" << EscapeJson(config.iceUrls[i]) << "\"";
    }
    ofs << "],\n"
        << "  \"fps\": " << config.fps << ",\n"
        << "  \"bitrateBps\": " << config.bitrateBps << ",\n"
        << "  \"outputIndex\": " << config.outputIndex << ",\n"
        << "  \"senderToken\": \"" << EscapeJson(config.senderToken) << "\",\n"
        << "  \"controlPin\": \"" << EscapeJson(config.controlPin) << "\",\n"
        << "  \"keepScreen\": " << (config.keepScreen ? "true" : "false") << ",\n"
        << "  \"autoStart\": " << (config.autoStart ? "true" : "false") << "\n"
        << "}\n";
    if (!WriteFileFresh(tempPath, ofs.str())) {
        DeleteFileW(tempPath.c_str());
        return false;
    }
    if (!MoveFileExW(tempPath.c_str(), finalPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tempPath.c_str());
        return false;
    }
    return true;
}

std::wstring WebRtcSender::GetOwnershipLockPath() {
    return GetDataDirectory() + L"\\native-stream.lock";
}

// Only one helper instance (interactive helper or console-session service worker) may run the native sender,
// otherwise the second one is refused by the room ("Room already has an active sender"). The lock is an exclusive
// delete-on-close file: the kernel releases it when the owner process dies, including TerminateProcess by the service.
bool WebRtcSender::AcquireOwnership() {
    if (m_ownershipHandle != INVALID_HANDLE_VALUE) {
        return true;
    }
    HANDLE handle = CreateFileW(
        GetOwnershipLockPath().c_str(),
        GENERIC_WRITE,
        0,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_HIDDEN | FILE_FLAG_DELETE_ON_CLOSE,
        nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return false;
    }
    m_ownershipHandle = handle;
    return true;
}

void WebRtcSender::ReleaseOwnership() {
    if (m_ownershipHandle != INVALID_HANDLE_VALUE) {
        CloseHandle(m_ownershipHandle);
        m_ownershipHandle = INVALID_HANDLE_VALUE;
    }
}

bool WebRtcSender::IsOwnedByOtherInstance() const {
    if (m_running.load()) {
        return false;
    }
    // Only a file that is open counts: after a power cut it stays on the disk although nobody holds it.
    HANDLE handle = CreateFileW(GetOwnershipLockPath().c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (handle != INVALID_HANDLE_VALUE) {
        CloseHandle(handle);
        return false;
    }
    return GetLastError() == ERROR_SHARING_VIOLATION;
}

void WebRtcSender::SetLastError(const std::string& message) {
    std::lock_guard<std::mutex> lock(m_errorMutex);
    m_lastError = message;
}

std::string WebRtcSender::GetLastErrorText() const {
    std::lock_guard<std::mutex> lock(m_errorMutex);
    return m_lastError;
}

std::shared_ptr<rtc::WebSocket> WebRtcSender::GetWebSocket() const {
    std::lock_guard<std::mutex> lock(m_wsMutex);
    return m_ws;
}

void WebRtcSender::CloseWebSocket() {
    std::shared_ptr<rtc::WebSocket> ws;
    {
        std::lock_guard<std::mutex> lock(m_wsMutex);
        ws.swap(m_ws);
    }
    if (ws) {
        try {
            ws->close();
        } catch (...) {}
    }
    m_wsConnected.store(false);
    m_roomJoined.store(false);
    // Without the signaling connection nobody can tell who holds the control lease.
    ResetClipboardLease();
}

bool WebRtcSender::Start(const NativeStreamConfig& config) {
    EnsureRtcLogger();
    std::lock_guard<std::mutex> lifecycleLock(m_lifecycleMutex);
    StopInternal();

    if (m_delegateToService.load()) {
        return false; // the service worker picks the saved configuration up within a second
    }
    if (!AcquireOwnership()) {
        SetLastError("Another LAN Camera helper instance already owns the native screen stream.");
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(m_configMutex);
        m_config = config;
    }
    SetLastError("");
    m_framesSent.store(0);
    m_capturerReady.store(false);
    m_encoderReady.store(false);
    m_joinRejected.store(false);
    m_joinRefusals.store(0);
    m_refusedForGood.store(false);
    m_evicted.store(false);
    SetSenderToken(config.senderToken);
    m_running.store(true);
    m_wsConnected.store(false);
    m_roomJoined.store(false);

    ConnectWebSocket();
    m_captureThread = std::thread(&WebRtcSender::CaptureAndStreamLoop, this);
    return true;
}

void WebRtcSender::Stop() {
    std::lock_guard<std::mutex> lifecycleLock(m_lifecycleMutex);
    StopInternal();
}

void WebRtcSender::StopInternal() {
    if (!m_running.exchange(false)) {
        return;
    }

    CloseWebSocket();
    CloseAllPeers();

    if (m_captureThread.joinable()) {
        m_captureThread.join();
    }
    // The thread may have been reconnecting at this moment; its new connection would sit in the room without a picture.
    CloseWebSocket();
    CloseAllPeers();

    m_encoder.Shutdown();
    m_capturer.Shutdown();
    m_injector.SetTargetDisplayBounds(0, 0, 0, 0);
    m_capturerReady.store(false);
    m_encoderReady.store(false);
    ReleaseOwnership();
}

bool WebRtcSender::IsRunning() const {
    return m_running.load();
}

NativeStreamConfig WebRtcSender::GetConfig() const {
    std::lock_guard<std::mutex> lock(m_configMutex);
    return m_config;
}

std::string WebRtcSender::GetSenderToken() const {
    std::lock_guard<std::mutex> lock(m_tokenMutex);
    return m_senderToken;
}

void WebRtcSender::SetSenderToken(const std::string& token) {
    std::lock_guard<std::mutex> lock(m_tokenMutex);
    m_senderToken = token;
}

void WebRtcSender::SetDelegateToService(bool isDelegating) {
    m_delegateToService.store(isDelegating);
}

// A direct connection that broke while the viewer is still in the room: offer a new one, like the sender page does.
void WebRtcSender::SchedulePeerRepair(const std::string& viewerId) {
    static constexpr int MaxAttempts = 3;
    static constexpr ULONGLONG DelaysMs[MaxAttempts] = { 1000, 5000, 15000 };
    std::lock_guard<std::mutex> lock(m_repairMutex);
    PeerRepair& repair = m_peerRepairs[viewerId];
    if (repair.dueMs != 0 || repair.attempts >= MaxAttempts) {
        return;
    }
    repair.dueMs = GetTickCount64() + DelaysMs[repair.attempts];
    ++repair.attempts;
}

void WebRtcSender::RepairFailedPeers() {
    std::vector<std::string> due;
    {
        std::lock_guard<std::mutex> lock(m_repairMutex);
        for (auto& entry : m_peerRepairs) {
            if (entry.second.dueMs != 0 && GetTickCount64() >= entry.second.dueMs) {
                entry.second.dueMs = 0;
                due.push_back(entry.first);
            }
        }
    }
    for (const std::string& viewerId : due) {
        bool isStillInRoom = false;
        {
            std::lock_guard<std::mutex> lock(m_peersMutex);
            isStillInRoom = m_peers.count(viewerId) > 0;
        }
        if (isStillInRoom && m_roomJoined.load()) {
            std::cout << "[WEBRTC] Offering a new connection to a viewer whose connection broke." << std::endl;
            CreatePeerForViewer(viewerId);
        }
    }
}

void WebRtcSender::ReleaseControllerInput() {
    ScreenCapturer::SwitchToActiveInputDesktop();
    m_safetyManager.ReleaseAll();
}

void WebRtcSender::SyncWithPersistedConfig() {
    if (m_evicted.exchange(false)) {
        std::cout << "[WEBRTC] The sender page took the room back; background streaming is off." << std::endl;
        NativeStreamConfig saved;
        if (LoadPersistedConfig(saved)) {
            saved.autoStart = false;
            if (!SavePersistedConfig(saved)) {
                SetLastError("Could not switch background streaming off in host-stream.json.");
                std::cerr << "[WEBRTC] Could not write host-stream.json; background streaming may start again." << std::endl;
            }
        }
        Stop();
        return;
    }

    NativeStreamConfig persisted;
    if (!LoadPersistedConfig(persisted)) {
        return;
    }

    if (!persisted.autoStart) {
        if (m_running.load()) {
            std::cout << "[WEBRTC] autoStart cleared in host-stream.json; stopping native sender." << std::endl;
            Stop();
        }
        return;
    }

    if (m_delegateToService.load()) {
        if (m_running.load()) {
            Stop();
        }
        return;
    }

    if (m_running.load()) {
        if (!ConfigsEquivalent(persisted, GetConfig())) {
            std::cout << "[WEBRTC] host-stream.json changed; restarting native sender." << std::endl;
            Stop();
            if (!m_serverApproval || m_serverApproval(HttpGuard::CanonicalServerOrigin(persisted.serverUrl))) {
                Start(persisted);
            }
        }
        return;
    }

    if (IsOwnedByOtherInstance()) {
        return;
    }
    if (m_serverApproval && !m_serverApproval(HttpGuard::CanonicalServerOrigin(persisted.serverUrl))) {
        return;
    }
    std::cout << "[WEBRTC] Starting native sender for room: " << persisted.roomId << std::endl;
    Start(persisted);
}

bool WebRtcSender::HasPeers() const {
    std::lock_guard<std::mutex> lock(const_cast<std::mutex&>(m_peersMutex));
    return !m_peers.empty();
}

std::string WebRtcSender::GetStatusJson() const {
    NativeStreamConfig cfg = GetConfig();
    if (!m_running.load()) {
        LoadPersistedConfig(cfg); // the stream may run in the other helper instance; describe that one, not our defaults
    }
    size_t peerCount = 0;
    size_t openTracks = 0;
    {
        std::lock_guard<std::mutex> pLock(const_cast<std::mutex&>(m_peersMutex));
        peerCount = m_peers.size();
        for (const auto& kv : m_peers) {
            if (kv.second && kv.second->trackOpen) {
                ++openTracks;
            }
        }
    }
    bool delegated = IsOwnedByOtherInstance();
    std::ostringstream oss;
    oss << "{\"handover\":true,\"running\":" << ((m_running.load() || delegated) ? "true" : "false")
        << ",\"owner\":\"" << (m_running.load() ? "self" : (delegated ? "other" : "none")) << "\""
        << ",\"wsConnected\":" << (m_wsConnected.load() ? "true" : "false")
        << ",\"roomJoined\":" << (m_roomJoined.load() ? "true" : "false")
        << ",\"roomId\":\"" << EscapeJson(cfg.roomId) << "\""
        << ",\"serverUrl\":\"" << EscapeJson(cfg.serverUrl) << "\""
        << ",\"peers\":" << peerCount
        << ",\"openTracks\":" << openTracks
        << ",\"capturerReady\":" << (m_capturerReady.load() ? "true" : "false")
        << ",\"encoderReady\":" << (m_encoderReady.load() ? "true" : "false")
        << ",\"framesSent\":" << m_framesSent.load()
        << ",\"width\":" << m_capturer.GetWidth()
        << ",\"height\":" << m_capturer.GetHeight()
        << ",\"lastError\":\"" << EscapeJson(GetLastErrorText()) << "\"}";
    return oss.str();
}

void WebRtcSender::ConnectWebSocket() {
    NativeStreamConfig cfg = GetConfig();
    // rtc::WebSocket::open throws for a non-ws/wss address, which on a worker thread ends the whole process. A bad
    // address saved in host-stream.json must be reported, not crash the helper on every start.
    if (!HttpGuard::IsValidServerUrl(cfg.serverUrl)) {
        SetLastError("Invalid server address: " + cfg.serverUrl);
        std::cerr << "[WEBRTC] Invalid server address in the stream configuration." << std::endl;
        return;
    }
    std::string wsUrl = cfg.serverUrl;
    if (wsUrl.rfind("http://", 0) == 0) {
        wsUrl = "ws://" + wsUrl.substr(7);
    } else if (wsUrl.rfind("https://", 0) == 0) {
        wsUrl = "wss://" + wsUrl.substr(8);
    }
    if (!wsUrl.empty() && wsUrl.back() == '/') {
        wsUrl.pop_back();
    }
    wsUrl += "/socket.io/?EIO=4&transport=websocket";

    std::shared_ptr<rtc::WebSocket> ws = std::make_shared<rtc::WebSocket>();
    // Events of a connection that was already replaced arrive late; they must not change the state of the new one.
    const std::weak_ptr<rtc::WebSocket> self = ws;
    ws->onOpen([this, self]() {
        if (!IsCurrentWebSocket(self)) {
            return;
        }
        std::cout << "[WEBRTC] Socket.IO WebSocket connected." << std::endl;
        m_wsConnected.store(true);
    });

    ws->onClosed([this, self]() {
        if (!IsCurrentWebSocket(self)) {
            return;
        }
        std::cout << "[WEBRTC] Socket.IO WebSocket closed." << std::endl;
        m_wsConnected.store(false);
        m_roomJoined.store(false);
        ResetClipboardLease();
    });

    ws->onError([this, self](std::string err) {
        if (!IsCurrentWebSocket(self)) {
            return;
        }
        SetLastError(err);
        std::cerr << "[WEBRTC] Socket.IO WebSocket error: " << err << std::endl;
    });

    ws->onMessage([this, self](rtc::message_variant data) {
        if (IsCurrentWebSocket(self) && std::holds_alternative<std::string>(data)) {
            HandleSocketIoMessage(std::get<std::string>(data));
        }
    });

    {
        std::lock_guard<std::mutex> lock(m_wsMutex);
        m_ws = ws;
    }
    try {
        ws->open(wsUrl);
    } catch (const std::exception& ex) {
        SetLastError(std::string("WebSocket open failed: ") + ex.what());
        std::cerr << "[WEBRTC] WebSocket open failed: " << ex.what() << std::endl;
    }
}

bool WebRtcSender::IsCurrentWebSocket(const std::weak_ptr<rtc::WebSocket>& socket) const {
    const std::shared_ptr<rtc::WebSocket> candidate = socket.lock();
    return candidate != nullptr && candidate == GetWebSocket();
}

void WebRtcSender::JoinRoom() {
    NativeStreamConfig cfg = GetConfig();
    const std::string token = GetSenderToken();
    std::ostringstream payload;
    payload << "{\"roomId\":\"" << EscapeJson(cfg.roomId)
            << "\",\"role\":\"sender\""
            << ",\"pin\":\"" << EscapeJson(cfg.pin)
            << "\",\"displayName\":\"Background screen\"";
    if (!token.empty()) {
        // Replaces the sender page (or this helper's own lost connection) at once and keeps the viewers' control session.
        payload << ",\"reconnect\":true,\"senderToken\":\"" << EscapeJson(token) << "\"";
    }
    payload << ",\"mediaMode\":\"webrtc\"}";
    SendSocketIoEvent("room:join", payload.str(), m_nextAckId.fetch_add(1));
}

void WebRtcSender::HandleJoinAnswer(const std::string& body) {
    if (!ExtractJsonBool(body, "success", false)) {
        const std::string error = ExtractJsonString(body, "error");
        SetLastError(error);
        std::cerr << "[WEBRTC] room:join rejected: " << error << std::endl;
        const std::string code = ExtractJsonString(body, "code");
        if (code == "SENDER_BUSY") {
            SetSenderToken(std::string()); // somebody else owns the room by now: wait for a free place instead
        } else if (code == "INVALID_PIN" || code == "INVALID_ROOM_ID" || code == "MODE_MISMATCH") {
            // Asking again cannot help, and a wrong PIN locks out everybody behind the same address.
            m_refusedForGood.store(true);
        }
        // The capture loop reconnects after a pause: the previous sender (a browser tab that just left, or the
        // worker killed during a session switch) may still be registered for a few seconds.
        m_joinRefusals.fetch_add(1);
        m_joinRejected.store(true);
        return;
    }

    m_joinRefusals.store(0);
    m_roomJoined.store(true);
    SetLastError("");
    SetSenderToken(ExtractJsonString(body, "senderToken"));
    std::cout << "[WEBRTC] Joined room as native sender." << std::endl;

    NativeStreamConfig cfg = GetConfig();
    if (ExtractJsonBool(body, "enabled", false) && !ExtractJsonString(body, "sessionPin").empty()) {
        // Taken over from the sender page: its Control PIN and the viewer that is in control stay as they are.
        const std::string controllerId = ExtractJsonString(body, "controllerId");
        m_leaseTracker.OnControlState(!controllerId.empty(), controllerId);
    } else {
        // The headless host has no screen to show a random PIN on, so the PIN shown by the sender page is used again.
        SendSocketIoEvent("control:enable", "{\"roomId\":\"" + EscapeJson(cfg.roomId) + "\",\"enabled\":true,\"sessionPin\":\"" +
                          EscapeJson(cfg.controlPin.empty() ? cfg.pin : cfg.controlPin) + "\"}");
    }
    for (const std::string& viewerId : ExtractJsonStringArray(body, "peerSocketIds")) {
        CreatePeerForViewer(viewerId);
    }
}

void WebRtcSender::HandleSocketIoMessage(const std::string& raw) {
    if (raw.empty() || !m_running.load()) {
        return;
    }

    // Engine.IO ping -> respond with pong
    if (raw == "2") {
        std::shared_ptr<rtc::WebSocket> ws = GetWebSocket();
        if (ws && ws->isOpen()) {
            ws->send("3");
        }
        return;
    }

    // Engine.IO open -> connect to Socket.IO default namespace "/"
    if (raw[0] == '0') {
        std::shared_ptr<rtc::WebSocket> ws = GetWebSocket();
        if (ws && ws->isOpen()) {
            ws->send("40");
        }
        return;
    }

    // Socket.IO namespace connect ack -> join room
    if (raw.rfind("40", 0) == 0) {
        JoinRoom();
        return;
    }

    // Socket.IO ack packet: 43<id>[{...}]
    if (raw.rfind("43", 0) == 0) {
        size_t bracketPos = raw.find('[');
        if (bracketPos != std::string::npos) {
            HandleJoinAnswer(raw.substr(bracketPos));
        }
        return;
    }

    // Socket.IO event packet: 42["eventName",{...}]
    if (raw.rfind("42", 0) == 0) {
        size_t bracketPos = raw.find('[');
        if (bracketPos == std::string::npos) {
            return;
        }
        std::string arr = raw.substr(bracketPos);
        size_t q1 = arr.find('"');
        if (q1 == std::string::npos) return;
        size_t q2 = arr.find('"', q1 + 1);
        if (q2 == std::string::npos) return;

        std::string eventName = arr.substr(q1 + 1, q2 - q1 - 1);
        size_t comma = arr.find(',', q2 + 1);
        std::string payload = (comma != std::string::npos && arr.size() > comma + 1)
            ? arr.substr(comma + 1, arr.size() - comma - 2)
            : "{}";

        HandleSocketIoEvent(eventName, payload);
    }
}

void WebRtcSender::HandleSocketIoEvent(const std::string& eventName, const std::string& jsonPayload) {
    if (eventName == "peer:joined") {
        std::string role = ExtractJsonString(jsonPayload, "role");
        std::string peerId = ExtractJsonString(jsonPayload, "peerId");
        if (role == "viewer" && !peerId.empty()) {
            CreatePeerForViewer(peerId);
        }
    } else if (eventName == "peer:left") {
        std::string peerId = ExtractJsonString(jsonPayload, "peerId");
        if (!peerId.empty()) {
            RemovePeer(peerId);
        }
    } else if (eventName == "webrtc:answer") {
        std::string senderId = ExtractJsonString(jsonPayload, "senderId");
        std::string sdp = ExtractJsonString(jsonPayload, "sdp");
        std::shared_ptr<PeerSession> session;
        {
            std::lock_guard<std::mutex> lock(m_peersMutex);
            auto it = m_peers.find(senderId);
            if (it != m_peers.end()) {
                session = it->second;
            }
        }
        if (session && session->pc && !sdp.empty()) {
            try {
                session->pc->setRemoteDescription(rtc::Description(sdp, "answer"));
                m_encoder.ForceKeyFrame();
            } catch (const std::exception& e) {
                std::cerr << "[WEBRTC] setRemoteDescription error: " << e.what() << std::endl;
            }
        }
    } else if (eventName == "webrtc:ice-candidate") {
        std::string senderId = ExtractJsonString(jsonPayload, "senderId");
        std::string candidate = ExtractJsonString(jsonPayload, "candidate");
        std::string sdpMid = ExtractJsonString(jsonPayload, "sdpMid");
        if (candidate.empty()) {
            return;
        }
        std::shared_ptr<PeerSession> session;
        {
            std::lock_guard<std::mutex> lock(m_peersMutex);
            auto it = m_peers.find(senderId);
            if (it != m_peers.end()) {
                session = it->second;
            }
        }
        if (session && session->pc) {
            try {
                session->pc->addRemoteCandidate(rtc::Candidate(candidate, sdpMid));
            } catch (...) {}
        }
    } else if (eventName == "sender:evicted") {
        // Only the holder of the sender token can do this: the page on this PC streams again. The main loop stops this
        // sender; stopping here would wait for the very thread that delivers this event.
        m_evicted.store(true);
    } else if (eventName == "control:input") {
        if (!ExtractJsonBool(jsonPayload, "injected", false)) { // true: the server drives a helper on this PC itself
            DispatchControlMessage(jsonPayload);
        }
    } else if (eventName == "control:controller-disconnected") {
        ReleaseControllerInput(); // the lease waits for the controller to come back, its key-up events do not
    } else if (eventName == "control:controller-joined") {
        // Clipboard sync follows the control lease (docs/architecture.md 26.5): only the active controller may use it.
        const std::string controllerId = ExtractJsonString(jsonPayload, "controllerId");
        if (!controllerId.empty()) {
            if (!m_leaseTracker.IsActiveController(controllerId)) {
                ReleaseControllerInput();
            }
            m_leaseTracker.OnControllerJoined(controllerId);
            ApplyClipboardLease();
        }
    } else if (eventName == "control:controller-left") {
        m_leaseTracker.OnControllerLeft(ExtractJsonString(jsonPayload, "controllerId"));
        ReleaseControllerInput();
        ApplyClipboardLease();
    } else if (eventName == "control:state") {
        bool enabled = true;
        bool hasController = false;
        if (TryReadJsonBool(jsonPayload, "enabled", enabled) && !enabled) {
            m_leaseTracker.OnControlState(false, std::string()); // control switched off: the lease is gone
            ReleaseControllerInput();
            ApplyClipboardLease();
        } else if (TryReadJsonBool(jsonPayload, "hasController", hasController)) {
            m_leaseTracker.OnControlState(hasController, ExtractJsonString(jsonPayload, "controllerId"));
            ApplyClipboardLease();
        }
    }
}

void WebRtcSender::SendSocketIoEvent(const std::string& eventName, const std::string& jsonPayload, int ackId) {
    std::shared_ptr<rtc::WebSocket> ws = GetWebSocket();
    if (!ws || !ws->isOpen()) {
        return;
    }
    std::ostringstream oss;
    oss << "42";
    if (ackId >= 0) {
        oss << ackId;
    }
    oss << "[\"" << EscapeJson(eventName) << "\"," << jsonPayload << "]";
    try {
        ws->send(oss.str());
    } catch (...) {}
}

void WebRtcSender::CreatePeerForViewer(const std::string& viewerId) {
    RemovePeer(viewerId);

    rtc::Configuration rtcCfg;
    NativeStreamConfig cfgSnapshot = GetConfig();
    if (!cfgSnapshot.iceUrls.empty()) {
        for (const std::string& iceUrl : cfgSnapshot.iceUrls) {
            if (!iceUrl.empty()) {
                try {
                    rtcCfg.iceServers.emplace_back(iceUrl);
                } catch (...) {}
            }
        }
    }
    if (rtcCfg.iceServers.empty()) {
        rtcCfg.iceServers.emplace_back("stun:stun.l.google.com:19302");
    }

    auto session = std::make_shared<PeerSession>();
    session->peerId = viewerId;
    session->pc = std::make_shared<rtc::PeerConnection>(rtcCfg);

    session->pc->onLocalDescription([this, viewerId](rtc::Description desc) {
        std::ostringstream oss;
        oss << "{\"sdp\":\"" << EscapeJson(std::string(desc))
            << "\",\"type\":\"" << desc.typeString()
            << "\",\"targetId\":\"" << EscapeJson(viewerId) << "\"}";
        SendSocketIoEvent("webrtc:offer", oss.str());
    });

    session->pc->onLocalCandidate([this, viewerId](rtc::Candidate cand) {
        std::ostringstream oss;
        oss << "{\"candidate\":\"" << EscapeJson(std::string(cand))
            << "\",\"sdpMid\":\"" << EscapeJson(cand.mid())
            << "\",\"sdpMLineIndex\":0"
            << ",\"targetId\":\"" << EscapeJson(viewerId) << "\"}";
        SendSocketIoEvent("webrtc:ice-candidate", oss.str());
    });

    rtc::Description::Video media("video", rtc::Description::Direction::SendOnly);
    media.addH264Codec(96);
    media.addSSRC(42, "lancam-screen", "stream0", "video0");

    session->rtpConfig = std::make_shared<rtc::RtpPacketizationConfig>(
        42, "lancam-screen", 96, rtc::H264RtpPacketizer::defaultClockRate);
    session->packetizer = std::make_shared<rtc::H264RtpPacketizer>(
        rtc::NalUnit::Separator::LongStartSequence, session->rtpConfig);

    auto srReporter = std::make_shared<rtc::RtcpSrReporter>(session->rtpConfig);
    session->packetizer->addToChain(srReporter);
    auto nackResponder = std::make_shared<rtc::RtcpNackResponder>();
    session->packetizer->addToChain(nackResponder);
    // A browser asks for a fresh IDR frame (PLI) after packet loss; without this the picture freezes until the next GOP.
    auto pliHandler = std::make_shared<rtc::PliHandler>([this]() {
        m_encoder.ForceKeyFrame();
    });
    session->packetizer->addToChain(pliHandler);

    session->videoTrack = session->pc->addTrack(media);
    session->videoTrack->setMediaHandler(session->packetizer);

    std::weak_ptr<PeerSession> weakSession = session;
    session->videoTrack->onOpen([this, weakSession]() {
        if (auto s = weakSession.lock()) {
            s->trackOpen = true;
            m_encoder.ForceKeyFrame();
        }
    });
    session->videoTrack->onClosed([weakSession]() {
        if (auto s = weakSession.lock()) {
            s->trackOpen = false;
        }
    });

    session->pc->onStateChange([this, viewerId, weakSession](rtc::PeerConnection::State state) {
        const std::shared_ptr<PeerSession> s = weakSession.lock();
        if (!s) {
            return;
        }
        if (state == rtc::PeerConnection::State::Connected) {
            std::lock_guard<std::mutex> lock(m_repairMutex);
            m_peerRepairs.erase(viewerId);
        } else if (state == rtc::PeerConnection::State::Failed) {
            if (m_leaseTracker.IsActiveController(viewerId)) {
                ReleaseControllerInput();
            }
            SchedulePeerRepair(viewerId);
        }
    });

    session->controlDc = session->pc->createDataChannel("lancam-control");
    if (m_clipboard != nullptr) {
        // Host clipboard changes are pushed to the viewer on this channel, but only once the viewer is the active
        // controller and has subscribed.
        session->clipboardId.store(m_clipboard->Subscribe([weakSession](const std::string& message) {
            const std::shared_ptr<PeerSession> target = weakSession.lock();
            return target != nullptr && target->controlDc != nullptr && SendOnControlChannel(target->controlDc, message);
        }));
    }
    session->controlDc->onMessage([this, weakSession](rtc::message_variant msg) {
        if (std::holds_alternative<std::string>(msg)) {
            HandleControlChannelMessage(weakSession.lock(), std::get<std::string>(msg));
        }
    });

    {
        std::lock_guard<std::mutex> lock(m_peersMutex);
        m_peers[viewerId] = session;
    }

    session->pc->setLocalDescription();
}

void WebRtcSender::RemovePeer(const std::string& viewerId) {
    std::shared_ptr<PeerSession> removed;
    {
        std::lock_guard<std::mutex> lock(m_peersMutex);
        auto it = m_peers.find(viewerId);
        if (it != m_peers.end()) {
            removed = it->second;
            m_peers.erase(it);
        }
    }
    ReleaseClipboardSession(removed);
    if (removed && m_leaseTracker.IsActiveController(viewerId)) {
        ReleaseControllerInput(); // its connection is gone, so its key-up events will never arrive
    }
    if (removed && removed->pc) {
        try {
            removed->pc->close();
        } catch (...) {}
    }
}

void WebRtcSender::CloseAllPeers() {
    std::map<std::string, std::shared_ptr<PeerSession>> copy;
    {
        std::lock_guard<std::mutex> lock(m_peersMutex);
        copy.swap(m_peers);
    }
    for (auto& kv : copy) {
        ReleaseClipboardSession(kv.second);
        if (kv.second && kv.second->pc) {
            try {
                kv.second->pc->close();
            } catch (...) {}
        }
    }
}

void WebRtcSender::CaptureAndStreamLoop() {
    NativeStreamConfig cfg = GetConfig();
    uint32_t frameIntervalMs = cfg.fps > 0 ? (1000 / cfg.fps) : 33;

    bool capturerReady = false;
    bool encoderReady = false;
    int64_t startUs = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();

    std::vector<uint8_t> annexB;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> lastTex;

    while (m_running.load()) {
        auto frameStart = std::chrono::steady_clock::now();

        if (m_evicted.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100)); // the main loop is about to stop this sender
            continue;
        }

        if (m_joinRejected.exchange(false)) {
            // Drop the rejected connection, wait for the old sender to disappear, then join again. A room that stays
            // taken is asked less and less often (3 s, then up to 15 s).
            CloseAllPeers();
            CloseWebSocket();
            const int pauses = m_refusedForGood.exchange(false) ? 6000 : std::min(30 * std::max(1, m_joinRefusals.load()), 150);
            for (int waited = 0; waited < pauses && m_running.load(); ++waited) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            if (m_running.load()) {
                ConnectWebSocket();
            }
            continue;
        }

        RepairFailedPeers();

        if (!m_wsConnected.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1000));
            std::shared_ptr<rtc::WebSocket> ws = GetWebSocket();
            if (m_running.load() && (!ws || ws->isClosed())) {
                CloseAllPeers();
                ConnectWebSocket();
            }
            continue;
        }

        if (!capturerReady) {
            if (m_capturer.Initialize(cfg.outputIndex)) {
                capturerReady = true;
                m_capturerReady.store(true);
                // Clicks belong on the monitor that viewers see, which is not always the primary one.
                const RECT bounds = m_capturer.GetDesktopBounds();
                m_injector.SetTargetDisplayBounds(bounds.left, bounds.top, bounds.right - bounds.left, bounds.bottom - bounds.top);
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
                continue;
            }
        }

        if (!encoderReady) {
            encoderReady = m_encoder.Initialize(
                m_capturer.GetWidth(), m_capturer.GetHeight(), cfg.fps, cfg.bitrateBps);
            m_encoderReady.store(encoderReady);
            if (!encoderReady) {
                SetLastError("H.264 encoder initialization failed.");
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
                continue;
            }
        }

        bool reinit = false;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
        bool gotNew = m_capturer.CaptureFrame(frameIntervalMs, tex, reinit);
        if (reinit) {
            capturerReady = false;
            encoderReady = false;
            m_capturerReady.store(false);
            m_encoderReady.store(false);
            m_encoder.Shutdown();
            lastTex.Reset(); // belongs to the old graphics device; the next encoder must not read it
            m_capturer.Shutdown();
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            continue;
        }

        if (gotNew && tex) {
            lastTex = tex;
        }

        if (encoderReady && lastTex) {
            bool anyOpen = false;
            {
                std::lock_guard<std::mutex> lock(m_peersMutex);
                for (const auto& kv : m_peers) {
                    if (kv.second && kv.second->trackOpen) {
                        anyOpen = true;
                        break;
                    }
                }
            }

            if (anyOpen) {
                int64_t nowUs = std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count();
                int64_t elapsedUs = nowUs - startUs;
                int64_t ts100Ns = elapsedUs * 10;

                if (m_encoder.EncodeFrame(m_capturer.GetContext(), lastTex.Get(), m_capturer.GetRotation(), ts100Ns, annexB)) {
                    double seconds = static_cast<double>(elapsedUs) / 1000000.0;
                    std::lock_guard<std::mutex> lock(m_peersMutex);
                    for (auto& kv : m_peers) {
                        auto& session = kv.second;
                        if (session && session->trackOpen && session->videoTrack && session->videoTrack->isOpen()) {
                            try {
                                session->rtpConfig->timestamp = session->rtpConfig->startTimestamp +
                                    session->rtpConfig->secondsToTimestamp(seconds);
                                session->videoTrack->send(
                                    reinterpret_cast<const std::byte*>(annexB.data()), annexB.size());
                                m_framesSent.fetch_add(1);
                            } catch (...) {}
                        }
                    }
                }
            }
        }

        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - frameStart);
        if (elapsed.count() < static_cast<long long>(frameIntervalMs)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(frameIntervalMs - elapsed.count()));
        }
    }
}

void WebRtcSender::DispatchControlMessage(const std::string& jsonMsg) {
    ScreenCapturer::SwitchToActiveInputDesktop();

    std::string type = ExtractJsonString(jsonMsg, "type");
    if (type == "mouse_move" || type == "mousemove" || type == "pointermove") {
        float x = ExtractJsonFloat(jsonMsg, "x", 0.5f);
        float y = ExtractJsonFloat(jsonMsg, "y", 0.5f);
        m_injector.InjectMouseMove(x, y);
    } else if (type == "mouse_move_relative" || type == "mousemoverel" || type == "mousemove_rel") {
        int dx = ExtractJsonInt(jsonMsg, "dx", 0);
        int dy = ExtractJsonInt(jsonMsg, "dy", 0);
        m_injector.InjectMouseMoveRelative(dx, dy);
    } else if (type == "mouse_down" || type == "mousedown" || type == "pointerdown") {
        std::string btn = ExtractJsonString(jsonMsg, "button");
        if (btn.empty()) btn = "left";
        m_injector.InjectMouseButton(btn, true);
    } else if (type == "mouse_up" || type == "mouseup" || type == "pointerup") {
        std::string btn = ExtractJsonString(jsonMsg, "button");
        if (btn.empty()) btn = "left";
        m_injector.InjectMouseButton(btn, false);
    } else if (type == "mouse_click" || type == "mouseclick") {
        std::string btn = ExtractJsonString(jsonMsg, "button");
        if (btn.empty()) btn = "left";
        m_injector.InjectMouseClick(btn);
    } else if (type == "mouse_wheel" || type == "wheel") {
        int dx = ExtractJsonInt(jsonMsg, "deltaX", 0);
        int dy = ExtractJsonInt(jsonMsg, "deltaY", 0);
        m_injector.InjectMouseWheel(dy, dx);
    } else if (type == "key_down" || type == "keydown") {
        std::string code = ExtractJsonString(jsonMsg, "code");
        if (!code.empty()) {
            m_injector.InjectKeyDown(code);
        }
    } else if (type == "key_up" || type == "keyup") {
        std::string code = ExtractJsonString(jsonMsg, "code");
        if (!code.empty()) {
            m_injector.InjectKeyUp(code);
        }
    } else if (type == "key_tap" || type == "keytap") {
        std::string code = ExtractJsonString(jsonMsg, "code");
        if (!code.empty()) {
            m_injector.InjectKeyTap(code);
        }
    } else if (type == "text") {
        std::string text = ExtractJsonString(jsonMsg, "text");
        if (!text.empty()) {
            int wlen = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
            if (wlen > 1) {
                std::wstring wtext(static_cast<size_t>(wlen - 1), L'\0');
                MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, wtext.data(), wlen);
                m_injector.InjectText(wtext);
            }
        }
    } else if (type == "release_all") {
        m_safetyManager.ReleaseAll();
    }
}

void WebRtcSender::HandleControlChannelMessage(const std::shared_ptr<PeerSession>& session, const std::string& jsonMsg) {
    // Every viewer has this channel, but only the one holding the control lease may use this PC. The server cannot check
    // it: these messages never pass through it. Without this rule anybody in the room could type here.
    if (!session || !m_leaseTracker.IsActiveController(session->peerId)) {
        return;
    }
    if (!IsClipboardControlType(ExtractJsonString(jsonMsg, "type"))) {
        DispatchControlMessage(jsonMsg);
        return;
    }
    // The service attaches to the input desktop itself.
    if (m_clipboard == nullptr) {
        return;
    }
    const uint64_t clipboardId = session->clipboardId.load();
    if (clipboardId != 0) {
        m_clipboard->HandleMessage(clipboardId, jsonMsg);
    }
}

void WebRtcSender::ApplyClipboardLease() {
    if (m_clipboard == nullptr) {
        return;
    }
    const std::string controllerId = m_leaseTracker.ActiveController();
    std::vector<uint64_t> toDisable;
    {
        std::lock_guard<std::mutex> lock(m_peersMutex);
        for (const auto& entry : m_peers) {
            const std::shared_ptr<PeerSession>& session = entry.second;
            const uint64_t clipboardId = session ? session->clipboardId.load() : 0;
            if (clipboardId != 0 && (controllerId.empty() || session->peerId != controllerId)) {
                toDisable.push_back(clipboardId);
            }
        }
    }
    for (uint64_t clipboardId : toDisable) {
        m_clipboard->SetSubscribed(clipboardId, false);
    }
}

void WebRtcSender::ResetClipboardLease() {
    if (!m_leaseTracker.ActiveController().empty()) {
        ReleaseControllerInput();
    }
    m_leaseTracker.Reset();
    ApplyClipboardLease();
}

void WebRtcSender::ReleaseClipboardSession(const std::shared_ptr<PeerSession>& session) {
    if (m_clipboard == nullptr || !session) {
        return;
    }
    const uint64_t clipboardId = session->clipboardId.exchange(0);
    if (clipboardId != 0) {
        m_clipboard->Remove(clipboardId);
    }
}

std::string WebRtcSender::EscapeJson(const std::string& s) {
    return JsonLite::EscapeString(s);
}

std::string WebRtcSender::ExtractJsonString(const std::string& json, const std::string& key) {
    return JsonLite::ExtractString(json, key);
}

float WebRtcSender::ExtractJsonFloat(const std::string& json, const std::string& key, float def) {
    return JsonLite::ExtractFloat(json, key, def);
}

int WebRtcSender::ExtractJsonInt(const std::string& json, const std::string& key, int def) {
    return JsonLite::ExtractInt(json, key, def);
}

bool WebRtcSender::ExtractJsonBool(const std::string& json, const std::string& key, bool def) {
    return JsonLite::ExtractBool(json, key, def);
}

std::vector<std::string> WebRtcSender::ExtractJsonStringArray(const std::string& json, const std::string& key) {
    return JsonLite::ExtractStringArray(json, key);
}

} // namespace RemoteControl
