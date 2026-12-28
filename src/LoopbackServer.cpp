#include "LoopbackServer.h"
#include "WebRtcSender.h"
#include "ServiceHost.h"
#include "ClipboardSync.h"
#include "DataPaths.h"
#include "JsonLite.h"
#include "HelperVersion.h"
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <shlobj.h>
#include <wincrypt.h>
#include <algorithm>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <vector>
#include <sstream>

namespace RemoteControl {

namespace {

constexpr size_t MaxHeaderBytes = 16 * 1024;
constexpr size_t MaxBodyBytes = 64 * 1024;
constexpr size_t MaxWebSocketPayloadBytes = 1024 * 1024;
constexpr int MaxActiveClients = 64;
constexpr DWORD HttpReceiveTimeoutMs = 15000;
// A WebSocket peer that stops reading must not block the clipboard watcher thread forever.
constexpr DWORD WebSocketSendTimeoutMs = 5000;
constexpr size_t MaxConsentPromptsPerWindow = 3;
constexpr ULONGLONG ConsentWindowMs = 10ULL * 60ULL * 1000ULL;
constexpr ULONGLONG ConsentDenyMemoryMs = 10ULL * 60ULL * 1000ULL;

std::wstring ToWide(const std::string& ascii) {
    return std::wstring(ascii.begin(), ascii.end());
}

// True when this process can show a dialog the user will see (false in a service / session 0).
bool HasInteractiveDesktop() {
    HWINSTA station = GetProcessWindowStation();
    if (station == nullptr) {
        return false;
    }
    USEROBJECTFLAGS flags = {};
    DWORD needed = 0;
    if (!GetUserObjectInformationW(station, UOI_FLAGS, &flags, sizeof(flags), &needed)) {
        return false;
    }
    return (flags.dwFlags & WSF_VISIBLE) != 0;
}

// 127.0.0.1 is shared by everybody signed in to this PC. A page of another user must not control this user's desktop.
bool IsFromOtherUserSession(SOCKET clientSocket) {
    sockaddr_in peer = {};
    int peerLength = sizeof(peer);
    if (getpeername(clientSocket, reinterpret_cast<sockaddr*>(&peer), &peerLength) != 0) {
        return false;
    }
    std::vector<BYTE> buffer(64 * 1024);
    DWORD size = static_cast<DWORD>(buffer.size());
    DWORD result = GetExtendedTcpTable(buffer.data(), &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_CONNECTIONS, 0);
    if (result == ERROR_INSUFFICIENT_BUFFER) {
        buffer.resize(size + 4096);
        size = static_cast<DWORD>(buffer.size());
        result = GetExtendedTcpTable(buffer.data(), &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_CONNECTIONS, 0);
    }
    if (result != NO_ERROR) {
        return false;
    }
    DWORD ownSession = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &ownSession);
    const auto* table = reinterpret_cast<const MIB_TCPTABLE_OWNER_PID*>(buffer.data());
    for (DWORD i = 0; i < table->dwNumEntries; ++i) {
        const MIB_TCPROW_OWNER_PID& row = table->table[i];
        if (row.dwLocalAddr == peer.sin_addr.s_addr && static_cast<u_short>(row.dwLocalPort) == peer.sin_port) {
            DWORD peerSession = 0;
            // Session 0 holds services, for example a LAN Camera server installed as one.
            return ProcessIdToSessionId(row.dwOwningPid, &peerSession) && peerSession != ownSession && peerSession != 0;
        }
    }
    return false;
}

std::wstring LocalAppDataLanCameraDir() {
    wchar_t localAppData[MAX_PATH] = {0};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, localAppData))) {
        return std::wstring(localAppData) + L"\\LanCamera";
    }
    return std::wstring();
}

void ReadOriginFile(const std::wstring& path, std::set<std::string>& into) {
    std::ifstream in(path);
    if (!in.is_open()) {
        return;
    }
    std::string line;
    while (std::getline(in, line)) {
        line = HttpGuard::Trim(line);
        if (line.empty() || line[0] == '#') {
            continue;
        }
        std::string normalized = HttpGuard::NormalizeOrigin(line);
        if (!normalized.empty()) {
            into.insert(normalized);
        }
    }
}

bool LooksLikeHttp(const std::string& buffer) {
    return !buffer.empty() && buffer[0] >= 'A' && buffer[0] <= 'Z';
}

} // namespace

// One accepted connection. Replies on a WebSocket are written by the connection's own thread, while the clipboard watcher
// pushes frames from another thread, so every write is serialised here and a frame is always written completely. After
// Close() nothing is written any more, so a late write can never reach a socket handle that Windows already gave to a
// newer connection.
class LoopbackServer::ClientConnection {
public:
    explicit ClientConnection(SOCKET socket)
        : m_socket(socket) {
    }
    ClientConnection(const ClientConnection&) = delete;
    ClientConnection& operator=(const ClientConnection&) = delete;

    // Clipboard subscriber id of this connection (0 = none). Only the connection's own thread touches it.
    uint64_t clipboardId = 0;

    // Raw TCP clients get the text as is; browsers need it wrapped in a WebSocket text frame.
    bool SendText(bool viaWebSocket, const std::string& text) {
        if (viaWebSocket) {
            std::string payload = text;
            while (!payload.empty() && (payload.back() == '\n' || payload.back() == '\r')) {
                payload.pop_back();
            }
            return SendWebSocketFrame(0x1, payload);
        }
        std::lock_guard<std::mutex> lock(m_writeMutex);
        return SendLocked(text.data(), text.size());
    }

    bool SendWebSocketFrame(uint8_t opcode, const std::string& payload) {
        std::string frame;
        frame.reserve(payload.size() + 10);
        frame.push_back(static_cast<char>(0x80 | (opcode & 0x0F)));
        if (payload.size() < 126) {
            frame.push_back(static_cast<char>(payload.size()));
        } else if (payload.size() <= 0xFFFF) {
            frame.push_back(126);
            frame.push_back(static_cast<char>((payload.size() >> 8) & 0xFF));
            frame.push_back(static_cast<char>(payload.size() & 0xFF));
        } else {
            frame.push_back(127);
            for (int shift = 56; shift >= 0; shift -= 8) {
                frame.push_back(static_cast<char>((static_cast<uint64_t>(payload.size()) >> shift) & 0xFF));
            }
        }
        frame += payload;
        std::lock_guard<std::mutex> lock(m_writeMutex);
        return SendLocked(frame.data(), frame.size());
    }

    // Closes the socket exactly once; the connection's own thread calls it when it is done with the connection.
    void Close() {
        std::lock_guard<std::mutex> lock(m_writeMutex);
        if (!m_closed) {
            m_closed = true;
            closesocket(m_socket);
        }
    }

private:
    bool SendLocked(const char* data, size_t length) {
        if (m_closed || m_broken) {
            return false;
        }
        size_t sent = 0;
        while (sent < length) {
            const int chunk = static_cast<int>(std::min<size_t>(length - sent, 1u << 20));
            const int written = send(m_socket, data + sent, chunk, 0);
            if (written <= 0) {
                // A half written frame cannot be repaired: stop writing and wake the reader so it closes the connection.
                m_broken = true;
                shutdown(m_socket, SD_BOTH);
                return false;
            }
            sent += static_cast<size_t>(written);
        }
        return true;
    }

    SOCKET m_socket;
    std::mutex m_writeMutex;
    bool m_closed = false;
    bool m_broken = false;
};

LoopbackServer::LoopbackServer(int port, const std::string& authToken, bool requireAuth,
                               InputInjector& injector, SafetyManager& safetyManager)
    : m_port(port),
      m_authToken(authToken),
      m_requireAuth(requireAuth),
      m_injector(injector),
      m_safetyManager(safetyManager),
      m_listenSocket(INVALID_SOCKET),
      m_isRunning(false) {
}

LoopbackServer::~LoopbackServer() {
    Stop();
}

void LoopbackServer::SetWebRtcSender(WebRtcSender* webrtcSender) {
    m_webrtcSender = webrtcSender;
}

void LoopbackServer::SetClipboardService(ClipboardService* clipboardService) {
    m_clipboardService = clipboardService;
}

static void WriteHelperPortFile(int port) {
    std::wstring dataDir = GetDataDirectory();
    if (!dataDir.empty()) {
        std::wstring filePath = dataDir + L"\\helper-port.json";
        if (!WriteFileFresh(filePath, "{\"port\":" + std::to_string(port) + ",\"pid\":" + std::to_string(GetCurrentProcessId()) + "}\n")) {
            std::cerr << "[SERVER] Could not write helper-port.json: " << GetLastError() << std::endl;
        }
    }
    if (IsDataDirectoryOverridden()) {
        return;
    }
    std::wstring dir = LocalAppDataLanCameraDir();
    if (!dir.empty()) {
        CreateDirectoryW(dir.c_str(), nullptr);
        std::wstring filePath = dir + L"\\helper-port.json";
        std::ofstream ofs(filePath, std::ios::trunc);
        if (ofs.is_open()) {
            ofs << "{\"port\":" << port << ",\"pid\":" << GetCurrentProcessId() << "}\n";
            ofs.close();
        }
    }
}

static void RemoveHelperPortFile(const std::wstring& dir) {
    if (dir.empty()) {
        return;
    }
    const std::wstring filePath = dir + L"\\helper-port.json";
    std::ifstream ifs(filePath);
    std::stringstream content;
    content << ifs.rdbuf();
    ifs.close();
    if (JsonLite::ExtractInt(content.str(), "pid", 0) == static_cast<int>(GetCurrentProcessId())) {
        DeleteFileW(filePath.c_str());
    }
}

void LoopbackServer::ForgetRefusals() {
    std::unique_lock<std::mutex> lock(m_promptMutex, std::try_to_lock);
    if (lock.owns_lock()) { // otherwise a dialog is open at this moment
        m_deniedUntilMs.clear();
    }
}

void LoopbackServer::AllowOrigin(const std::string& origin) {
    std::string normalized = HttpGuard::NormalizeOrigin(origin);
    if (normalized.empty()) {
        return;
    }
    std::lock_guard<std::mutex> lock(m_originMutex);
    m_allowedOrigins.insert(normalized);
}

void LoopbackServer::LoadAllowedOrigins() {
    std::set<std::string> loaded;

    std::wstring dataDir = GetDataDirectory();
    if (!dataDir.empty()) {
        ReadOriginFile(dataDir + L"\\allowed-origins.txt", loaded);
    }
    if (!IsDataDirectoryOverridden()) {
        std::wstring userDir = LocalAppDataLanCameraDir();
        if (!userDir.empty()) {
            ReadOriginFile(userDir + L"\\allowed-origins.txt", loaded);
        }
    }

    wchar_t envValue[2048] = {0};
    DWORD envLength = GetEnvironmentVariableW(L"LANCAM_ALLOWED_ORIGINS", envValue, 2048);
    if (envLength > 0 && envLength < 2048) {
        std::string list;
        for (DWORD i = 0; i < envLength; ++i) {
            list += static_cast<char>(envValue[i] < 128 ? envValue[i] : '?');
        }
        std::stringstream stream(list);
        std::string item;
        while (std::getline(stream, item, ';')) {
            std::string normalized = HttpGuard::NormalizeOrigin(item);
            if (!normalized.empty()) {
                loaded.insert(normalized);
            }
        }
    }

    std::lock_guard<std::mutex> lock(m_originMutex);
    m_allowedOrigins.insert(loaded.begin(), loaded.end());
}

void LoopbackServer::PersistAllowedOrigin(const std::string& normalizedOrigin) {
    std::wstring dir = IsDataDirectoryOverridden() ? GetDataDirectory() : LocalAppDataLanCameraDir();
    if (dir.empty()) {
        return;
    }
    CreateDirectoryW(dir.c_str(), nullptr);
    std::ofstream out(dir + L"\\allowed-origins.txt", std::ios::app);
    if (out.is_open()) {
        out << normalizedOrigin << "\n";
    }
}

bool LoopbackServer::IsOriginAuthorized(const std::string& normalizedOrigin) {
    std::lock_guard<std::mutex> lock(m_originMutex);
    return m_allowedOrigins.find(normalizedOrigin) != m_allowedOrigins.end();
}

// Asks the person at the PC whether a web page may use this helper. Only one dialog is shown at a time, a refused origin
// is not asked again for ten minutes, and at most three dialogs appear per ten minutes, so a hostile page cannot nag or
// click-fatigue the user into saying yes.
bool LoopbackServer::RequestOriginConsent(const std::string& normalizedOrigin, int& retryAfterSeconds) {
    retryAfterSeconds = 0;
    std::lock_guard<std::mutex> promptLock(m_promptMutex);
    if (IsOriginAuthorized(normalizedOrigin)) {
        return true;
    }

    ULONGLONG now = GetTickCount64();
    auto denied = m_deniedUntilMs.find(normalizedOrigin);
    if (denied != m_deniedUntilMs.end() && denied->second > now) {
        retryAfterSeconds = static_cast<int>((denied->second - now) / 1000) + 1;
        return false;
    }
    while (!m_promptTimesMs.empty() && now - m_promptTimesMs.front() > ConsentWindowMs) {
        m_promptTimesMs.pop_front();
    }
    if (m_promptTimesMs.size() >= MaxConsentPromptsPerWindow) {
        retryAfterSeconds = static_cast<int>((m_promptTimesMs.front() + ConsentWindowMs - now) / 1000) + 1;
        std::cerr << "[SERVER] Too many consent prompts; refusing " << normalizedOrigin << std::endl;
        return false;
    }
    if (!HasInteractiveDesktop()) {
        std::cerr << "[SERVER] No interactive desktop to ask for consent; refusing " << normalizedOrigin << std::endl;
        return false;
    }

    m_promptTimesMs.push_back(now);
    std::wstring text =
        L"The web page\n\n    " + ToWide(normalizedOrigin) +
        L"\n\nwants to use the LAN Camera helper on this PC: it can share this screen and control the keyboard and mouse.\n\n"
        L"Only allow this if you just opened that page yourself and trust its server.\n\nAllow it?";
    int answer = MessageBoxW(nullptr, text.c_str(), L"LAN Camera Control Helper",
                             MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2 | MB_TOPMOST | MB_SETFOREGROUND);
    if (answer == IDYES) {
        AllowOrigin(normalizedOrigin);
        PersistAllowedOrigin(normalizedOrigin);
        std::cout << "[SERVER] Origin allowed by user: " << normalizedOrigin << std::endl;
        return true;
    }
    m_deniedUntilMs[normalizedOrigin] = GetTickCount64() + ConsentDenyMemoryMs;
    std::cout << "[SERVER] Origin refused by user: " << normalizedOrigin << std::endl;
    return false;
}

LoopbackServer::OriginVerdict LoopbackServer::EvaluateOrigin(const HttpGuard::HttpRequest& request, std::string& normalizedOrigin) {
    normalizedOrigin.clear();
    const std::string rawOrigin = request.Header("origin");
    if (rawOrigin.empty()) {
        // Native clients (curl, other local programs) send no Origin. A browser request without one that it marks as
        // coming from another site (e.g. a no-cors GET) is a cross-site probe and gets no access.
        const std::string site = HttpGuard::ToLower(request.Header("sec-fetch-site"));
        if (site == "cross-site" || site == "same-site") {
            return OriginVerdict::Unauthorized;
        }
        return OriginVerdict::NoOrigin;
    }
    normalizedOrigin = HttpGuard::NormalizeOrigin(rawOrigin);
    if (normalizedOrigin.empty()) {
        return OriginVerdict::Malformed;
    }
    if (HttpGuard::IsLoopbackOrigin(normalizedOrigin) || IsOriginAuthorized(normalizedOrigin)) {
        return OriginVerdict::Authorized;
    }
    return OriginVerdict::Unauthorized;
}

bool LoopbackServer::Start() {
    if (m_isRunning.load()) {
        return true;
    }

    LoadAllowedOrigins();

    m_listenSocket = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (m_listenSocket == INVALID_SOCKET) {
        std::cerr << "[SERVER] Failed to create socket: " << WSAGetLastError() << std::endl;
        return false;
    }

    // Exclusive: with SO_REUSEADDR another process could bind the same loopback port and receive part of the traffic.
    int opt = 1;
    setsockopt(m_listenSocket, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&opt), sizeof(opt));

    int preferredPort = (m_port > 0 && m_port <= 65535) ? m_port : 8765;
    bool bound = false;

    for (int offset = 0; offset <= 20; ++offset) {
        int candidate = preferredPort + offset;
        if (candidate > 65535) break;

        sockaddr_in serverAddr = {};
        serverAddr.sin_family = AF_INET;
        serverAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK); // Strict 127.0.0.1
        serverAddr.sin_port = htons(static_cast<u_short>(candidate));

        if (bind(m_listenSocket, reinterpret_cast<sockaddr*>(&serverAddr), sizeof(serverAddr)) != SOCKET_ERROR) {
            bound = true;
            break;
        }
        if (offset == 0) {
            std::cout << "[SERVER] Preferred port " << candidate << " unavailable (Error: "
                      << WSAGetLastError() << "), trying dynamic fallback..." << std::endl;
        }
    }

    // Final fallback: let OS assign an ephemeral port (port 0)
    if (!bound) {
        sockaddr_in serverAddr = {};
        serverAddr.sin_family = AF_INET;
        serverAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        serverAddr.sin_port = 0;
        if (bind(m_listenSocket, reinterpret_cast<sockaddr*>(&serverAddr), sizeof(serverAddr)) != SOCKET_ERROR) {
            bound = true;
        }
    }

    if (!bound) {
        std::cerr << "[SERVER] Failed to bind to any loopback port. Error: " << WSAGetLastError() << std::endl;
        closesocket(m_listenSocket);
        m_listenSocket = INVALID_SOCKET;
        return false;
    }

    sockaddr_in boundAddr = {};
    int boundLen = sizeof(boundAddr);
    if (getsockname(m_listenSocket, reinterpret_cast<sockaddr*>(&boundAddr), &boundLen) == 0) {
        m_port = ntohs(boundAddr.sin_port);
    }

    if (listen(m_listenSocket, SOMAXCONN) == SOCKET_ERROR) {
        std::cerr << "[SERVER] Failed to listen on socket. Error: " << WSAGetLastError() << std::endl;
        closesocket(m_listenSocket);
        m_listenSocket = INVALID_SOCKET;
        return false;
    }

    WriteHelperPortFile(m_port);
    m_isRunning.store(true);
    std::cout << "[SERVER] Listening on loopback 127.0.0.1:" << m_port << std::endl;

    m_serverThread = std::thread(&LoopbackServer::ServerLoop, this);
    return true;
}

void LoopbackServer::Stop() {
    if (!m_isRunning.exchange(false)) {
        return;
    }

    if (m_listenSocket != INVALID_SOCKET) {
        closesocket(m_listenSocket);
        m_listenSocket = INVALID_SOCKET;
    }

    if (m_serverThread.joinable()) {
        m_serverThread.join();
    }

    m_safetyManager.ReleaseAll();
    RemoveHelperPortFile(GetDataDirectory());
    if (!IsDataDirectoryOverridden()) {
        RemoveHelperPortFile(LocalAppDataLanCameraDir());
    }
    std::cout << "[SERVER] Stopped." << std::endl;
}

bool LoopbackServer::IsRunning() const {
    return m_isRunning.load();
}

int LoopbackServer::GetPort() const {
    return m_port;
}

void LoopbackServer::ServerLoop() {
    while (m_isRunning.load()) {
        sockaddr_in clientAddr = {};
        int clientAddrLen = sizeof(clientAddr);

        SOCKET clientSocket = accept(m_listenSocket, reinterpret_cast<sockaddr*>(&clientAddr), &clientAddrLen);
        if (clientSocket == INVALID_SOCKET) {
            if (!m_isRunning.load()) {
                break;
            }
            // A transient accept failure (connection reset before accept, resource blip) must not end the listener
            // while helper-port.json still advertises this port.
            std::cerr << "[SERVER] Accept error: " << WSAGetLastError() << std::endl;
            Sleep(50);
            continue;
        }

        // Verify connecting client is strictly from loopback
        if (clientAddr.sin_addr.s_addr != htonl(INADDR_LOOPBACK)) {
            std::cerr << "[SERVER] Rejected non-loopback connection." << std::endl;
            closesocket(clientSocket);
            continue;
        }

        if (m_activeClients.load() >= MaxActiveClients) {
            std::cerr << "[SERVER] Too many open connections; rejecting one." << std::endl;
            closesocket(clientSocket);
            continue;
        }

        // Enable TCP_NODELAY for sub-millisecond input dispatch
        int flag = 1;
        setsockopt(clientSocket, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&flag), sizeof(flag));

        m_activeClients.fetch_add(1);
        try {
            std::thread clientThread(&LoopbackServer::HandleClient, this, clientSocket);
            clientThread.detach();
        } catch (const std::exception& ex) {
            m_activeClients.fetch_sub(1);
            std::cerr << "[SERVER] Could not start a client thread: " << ex.what() << std::endl;
            closesocket(clientSocket);
        }
    }
}

void LoopbackServer::HandleClient(SOCKET clientSocket) {
    const std::shared_ptr<ClientConnection> connection = std::make_shared<ClientConnection>(clientSocket);
    bool isAuthenticated = !m_requireAuth;
    bool isWebSocket = false;
    bool persistentChannel = false; // WebSocket or line-JSON: input arrives over the connection's lifetime
    bool touchedInput = false;
    std::string buffer;
    char recvBuffer[4096];

    // An HTTP request must arrive promptly; this stops a client that opens a socket and never speaks from holding a
    // thread forever. The timeout is lifted for WebSocket and line-JSON connections, which are idle between inputs.
    DWORD receiveTimeout = HttpReceiveTimeoutMs;
    setsockopt(clientSocket, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&receiveTimeout), sizeof(receiveTimeout));

    auto liftTimeout = [&]() {
        DWORD none = 0;
        setsockopt(clientSocket, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&none), sizeof(none));
    };
    auto rejectAndClose = [&](int status, const char* text, const char* code) {
        std::string body = std::string("{\"status\":\"error\",\"error\":\"") + code + "\"}\n";
        std::string response = BuildJsonResponse(status, text, body, "");
        send(clientSocket, response.c_str(), static_cast<int>(response.length()), 0);
    };

    const bool isForeignSession = IsFromOtherUserSession(clientSocket);

    try {
        while (m_isRunning.load()) {
            int bytesRead = recv(clientSocket, recvBuffer, sizeof(recvBuffer), 0);
            if (bytesRead <= 0) {
                break; // Client disconnected, timed out or error
            }

            if (isForeignSession) {
                rejectAndClose(403, "Forbidden", "wrong_session");
                break;
            }

            buffer.append(recvBuffer, bytesRead);
            if (buffer.size() > MaxHeaderBytes + MaxBodyBytes) {
                rejectAndClose(413, "Payload Too Large", "payload_too_large");
                break;
            }

            if (isWebSocket) {
                if (!HandleWebSocketFrames(connection, buffer, isAuthenticated, touchedInput)) {
                    break;
                }
                continue;
            }

            if (LooksLikeHttp(buffer)) {
                size_t headerEnd = buffer.find("\r\n\r\n");
                size_t separatorLength = 4;
                if (headerEnd == std::string::npos) {
                    headerEnd = buffer.find("\n\n");
                    separatorLength = 2;
                }
                if (headerEnd == std::string::npos) {
                    if (buffer.size() > MaxHeaderBytes) {
                        rejectAndClose(431, "Request Header Fields Too Large", "headers_too_large");
                        break;
                    }
                    continue; // wait for the rest of the request head
                }
                if (headerEnd > MaxHeaderBytes) {
                    rejectAndClose(431, "Request Header Fields Too Large", "headers_too_large");
                    break;
                }

                HttpGuard::HttpRequest head;
                if (!HttpGuard::ParseHttpRequest(buffer.substr(0, headerEnd + separatorLength), head)) {
                    rejectAndClose(400, "Bad Request", "bad_request");
                    break;
                }
                if (!head.Header("transfer-encoding").empty()) {
                    rejectAndClose(501, "Not Implemented", "chunked_not_supported");
                    break;
                }

                size_t contentLength = 0;
                const std::string lengthText = head.Header("content-length");
                if (!lengthText.empty()) {
                    if (lengthText.size() > 9 || !std::all_of(lengthText.begin(), lengthText.end(), [](char c) { return c >= '0' && c <= '9'; })) {
                        rejectAndClose(400, "Bad Request", "bad_content_length");
                        break;
                    }
                    contentLength = static_cast<size_t>(std::stoul(lengthText));
                    if (contentLength > MaxBodyBytes) {
                        rejectAndClose(413, "Payload Too Large", "payload_too_large");
                        break;
                    }
                }

                const size_t requestSize = headerEnd + separatorLength + contentLength;
                if (buffer.size() < requestSize) {
                    continue; // wait for the full body
                }

                bool keepOpen = HandleHttpRequest(clientSocket, buffer.substr(0, requestSize), isWebSocket);
                if (!keepOpen) {
                    break;
                }
                if (isWebSocket) {
                    persistentChannel = true;
                    liftTimeout();
                    DWORD sendTimeout = WebSocketSendTimeoutMs;
                    setsockopt(clientSocket, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&sendTimeout), sizeof(sendTimeout));
                    buffer.erase(0, requestSize);
                    if (!buffer.empty() && !HandleWebSocketFrames(connection, buffer, isAuthenticated, touchedInput)) {
                        break;
                    }
                    continue;
                }
                break;
            }

            // Normal line-delimited JSON (the Node.js control bridge over plain TCP). Anything else, for example the TLS
            // greeting of a browser, is not a client of ours and must not be searched for commands.
            if (!persistentChannel && buffer[0] != '{') {
                break;
            }
            persistentChannel = true;
            liftTimeout();
            size_t newlinePos = 0;
            while ((newlinePos = buffer.find('\n')) != std::string::npos) {
                std::string line = buffer.substr(0, newlinePos);
                buffer.erase(0, newlinePos + 1);

                if (!line.empty() && line.back() == '\r') {
                    line.pop_back();
                }

                if (!line.empty()) {
                    if (line.front() != '{') {
                        throw std::runtime_error("a line that is not a JSON object");
                    }
                    if (ProcessMessage(connection, line, isAuthenticated, false)) {
                        touchedInput = true;
                    }
                }
            }
            if (buffer.size() > MaxBodyBytes) {
                break; // a "line" that never ends
            }
        }
    } catch (const std::exception& ex) {
        std::cerr << "[SERVER] Client handler error: " << ex.what() << std::endl;
    } catch (...) {
        std::cerr << "[SERVER] Client handler error (unknown)." << std::endl;
    }

    // Stop clipboard pushes to this connection before its socket goes away, and drop an unfinished incoming transfer.
    if (connection->clipboardId != 0 && m_clipboardService != nullptr) {
        m_clipboardService->Remove(connection->clipboardId);
        connection->clipboardId = 0;
    }

    // Safety release: a connection that was driving input must not leave keys or buttons held when it goes away.
    // Short-lived HTTP exchanges (health polls, preflights, one-shot /input posts) must NOT do this: closing them would
    // cancel keys and drags that another, still-open input connection is holding.
    if (touchedInput && persistentChannel) {
        m_safetyManager.ReleaseAll();
    }
    connection->Close();
    m_activeClients.fetch_sub(1);
}

std::string LoopbackServer::BuildJsonResponse(int status, const char* statusText, const std::string& body, const std::string& corsOrigin) {
    std::string response = "HTTP/1.1 " + std::to_string(status) + " " + statusText + "\r\n";
    if (!corsOrigin.empty()) {
        response += "Access-Control-Allow-Origin: " + corsOrigin + "\r\n";
        response += "Access-Control-Allow-Private-Network: true\r\n";
    }
    response += "Vary: Origin\r\n";
    response += "Cache-Control: no-store\r\n";
    response += "Content-Type: application/json\r\n";
    response += "Content-Length: " + std::to_string(body.length()) + "\r\n";
    response += "Connection: close\r\n\r\n";
    response += body;
    return response;
}

bool LoopbackServer::HandleHttpRequest(SOCKET clientSocket, const std::string& rawRequest, bool& isWebSocket) {
    auto sendRaw = [&](const std::string& response) {
        send(clientSocket, response.c_str(), static_cast<int>(response.length()), 0);
    };

    HttpGuard::HttpRequest request;
    if (!HttpGuard::ParseHttpRequest(rawRequest, request)) {
        sendRaw(BuildJsonResponse(400, "Bad Request", "{\"status\":\"error\",\"error\":\"bad_request\"}\n", ""));
        return false;
    }

    // DNS-rebinding guard: a page on evil.com that resolves to 127.0.0.1 still sends "Host: evil.com".
    if (!HttpGuard::IsAllowedHostHeader(request.Header("host"), m_port)) {
        sendRaw(BuildJsonResponse(403, "Forbidden", "{\"status\":\"error\",\"error\":\"bad_host\"}\n", ""));
        return false;
    }

    std::string origin;
    const OriginVerdict verdict = EvaluateOrigin(request, origin);
    if (verdict == OriginVerdict::Malformed) {
        sendRaw(BuildJsonResponse(403, "Forbidden", "{\"status\":\"error\",\"error\":\"bad_origin\"}\n", ""));
        return false;
    }
    // Browsers may read a reply only when it names their origin. It is echoed for every well-formed origin so a page
    // that is not (yet) allowed can still read the "origin_not_authorized" explanation and offer the user a way to fix it.
    const std::string cors = (verdict == OriginVerdict::NoOrigin) ? std::string() : origin;
    const bool mayUse = verdict == OriginVerdict::NoOrigin || verdict == OriginVerdict::Authorized;
    auto respond = [&](int status, const char* text, const std::string& body) {
        sendRaw(BuildJsonResponse(status, text, body, cors));
    };

    // 1. CORS preflight (also Chrome's Private Network Access preflight). Real requests are what get gated.
    if (request.method == "OPTIONS") {
        std::string response = "HTTP/1.1 204 No Content\r\n";
        if (!cors.empty()) {
            response += "Access-Control-Allow-Origin: " + cors + "\r\n";
            response += "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n";
            response += "Access-Control-Allow-Headers: Content-Type, Authorization, X-Auth-Token\r\n";
            response += "Access-Control-Allow-Private-Network: true\r\n";
            response += "Access-Control-Max-Age: 600\r\n";
        }
        response += "Vary: Origin\r\nCache-Control: no-store\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        sendRaw(response);
        return false;
    }

    // 2. WebSocket upgrade (browsers always send Origin on this, so the same gate applies)
    if (HttpGuard::ToLower(request.Header("upgrade")) == "websocket") {
        if (!mayUse) {
            respond(403, "Forbidden", "{\"status\":\"error\",\"error\":\"origin_not_authorized\"}\n");
            return false;
        }
        if (HandleWebSocketHandshake(clientSocket, request)) {
            isWebSocket = true;
            return true;
        }
        return false;
    }

    if (request.method != "GET" && request.method != "POST") {
        respond(405, "Method Not Allowed", "{\"status\":\"error\",\"error\":\"method_not_allowed\"}\n");
        return false;
    }

    // 3. Health / status: open to every page so it can discover that a helper exists, but it only describes the
    //    stream (server address, room) to pages that are allowed to use the helper.
    if (request.method == "GET" && (request.path == "/" || request.path == "/health" || request.path == "/status" || request.path == "/ping")) {
        std::string body = std::string("{\"status\":\"ok\",\"running\":true,\"authorized\":") + (mayUse ? "true" : "false") +
                           ",\"heldKeys\":" + std::to_string(m_safetyManager.GetHeldKeyCount()) +
                           ",\"emergencyStop\":" + (m_safetyManager.IsEmergencyStopped() ? "true" : "false");
        if (mayUse) {
            body += std::string(",\"version\":\"") + HELPER_VERSION + "\"";
            body += ",\"nativeStream\":" + (m_webrtcSender ? m_webrtcSender->GetStatusJson() : std::string("null"));
        }
        body += "}\n";
        respond(200, "OK", body);
        return false;
    }

    // 4. Ask the user to allow the calling page (shows a confirmation dialog on this PC).
    if (request.method == "POST" && request.path == "/authorize") {
        if (mayUse) {
            respond(200, "OK", "{\"success\":true,\"authorized\":true}\n");
            return false;
        }
        int retryAfterSeconds = 0;
        const bool allowed = !origin.empty() && RequestOriginConsent(origin, retryAfterSeconds);
        if (allowed) {
            respond(200, "OK", "{\"success\":true,\"authorized\":true}\n");
        } else if (retryAfterSeconds > 0) {
            respond(403, "Forbidden", "{\"success\":false,\"authorized\":false,\"error\":\"denied_recently\",\"retryAfterSeconds\":" +
                    std::to_string(retryAfterSeconds) + "}\n");
        } else {
            respond(403, "Forbidden", "{\"success\":false,\"authorized\":false,\"error\":\"denied\"}\n");
        }
        return false;
    }

    // Everything below can start a screen stream or move the mouse: only for allowed pages and local programs.
    if (!mayUse) {
        respond(403, "Forbidden", "{\"status\":\"error\",\"error\":\"origin_not_authorized\",\"hint\":\"POST /authorize\"}\n");
        return false;
    }

    // A cross-origin POST with a JSON content type forces a CORS preflight; refuse "simple" content types so a page
    // can never send a request this server would act on without that preflight having been answered.
    if (request.method == "POST" && !request.body.empty()) {
        const std::string contentType = HttpGuard::ToLower(request.Header("content-type"));
        if (contentType.rfind("application/json", 0) != 0) {
            respond(415, "Unsupported Media Type", "{\"status\":\"error\",\"error\":\"json_required\"}\n");
            return false;
        }
    }

    // 5. Native Screen Stream Status (GET /screen/status)
    if (request.method == "GET" && request.path == "/screen/status") {
        respond(200, "OK", m_webrtcSender ? m_webrtcSender->GetStatusJson() : std::string("{\"running\":false}"));
        return false;
    }

    // 6. Start or Prepare Native Screen Stream
    if (request.method == "POST" && (request.path == "/screen/start" || request.path == "/screen/prepare")) {
        const bool isPrepareOnly = request.path == "/screen/prepare";
        const std::string& reqBody = request.body;
        const std::string url = JsonLite::ExtractString(reqBody, "serverUrl");

        if (!url.empty()) {
            if (!HttpGuard::IsValidServerUrl(url)) {
                respond(400, "Bad Request", "{\"success\":false,\"error\":\"invalid_server_url\"}\n");
                return false;
            }
            // A web page may only point the stream at the server it was loaded from. Otherwise any allowed page could
            // be turned against the user by passing another address.
            if (verdict == OriginVerdict::Authorized && HttpGuard::CanonicalServerOrigin(url) != HttpGuard::CanonicalServerOrigin(origin)) {
                respond(403, "Forbidden", "{\"success\":false,\"error\":\"server_url_must_match_origin\"}\n");
                return false;
            }
        }

        bool ok = false;
        if (m_webrtcSender) {
            // Start from what is saved: this process only knows its own stream, and the other helper instance may run it.
            NativeStreamConfig cfg = m_webrtcSender->GetConfig();
            WebRtcSender::LoadPersistedConfig(cfg);
            const std::string room = JsonLite::ExtractString(reqBody, "roomId");
            const std::string pin = JsonLite::ExtractString(reqBody, "pin");
            if (!url.empty()) cfg.serverUrl = url;
            if (!room.empty()) cfg.roomId = room;
            if (!pin.empty()) cfg.pin = pin;
            std::vector<std::string> iceUrls = JsonLite::ExtractStringArray(reqBody, "iceUrls");
            if (!iceUrls.empty()) {
                cfg.iceUrls = iceUrls;
            }
            int fps = ExtractIntField(reqBody, "fps", static_cast<int>(cfg.fps));
            int bitrate = ExtractIntField(reqBody, "bitrateBps", static_cast<int>(cfg.bitrateBps));
            int outIdx = ExtractIntField(reqBody, "outputIndex", static_cast<int>(cfg.outputIndex));
            if (fps > 0) cfg.fps = static_cast<uint32_t>(std::min(fps, 120));
            if (bitrate > 0) cfg.bitrateBps = static_cast<uint32_t>(std::min(std::max(bitrate, 100000), 50000000));
            if (outIdx >= 0) cfg.outputIndex = static_cast<uint32_t>(std::min(outIdx, 31));
            cfg.autoStart = ExtractBoolField(reqBody, "autoStart", true);
            cfg.senderToken = JsonLite::ExtractString(reqBody, "senderToken");
            cfg.controlPin = JsonLite::ExtractString(reqBody, "controlPin");
            cfg.keepScreen = false;
            ok = WebRtcSender::SavePersistedConfig(cfg);
            if (!isPrepareOnly) {
                // Another helper instance (the console-session service worker) may already own the stream;
                // it picks the saved config up on its next sync, so that still counts as started.
                ok = ok && (m_webrtcSender->Start(cfg) || m_webrtcSender->IsDelegating() || m_webrtcSender->IsOwnedByOtherInstance());
            }
        }
        respond(200, "OK", std::string("{\"success\":") + (ok ? "true" : "false") + "}\n");
        return false;
    }

    // 7. Stop Native Screen Stream
    if (request.method == "POST" && request.path == "/screen/stop") {
        bool saved = true;
        if (m_webrtcSender) {
            NativeStreamConfig cfg = m_webrtcSender->GetConfig();
            WebRtcSender::LoadPersistedConfig(cfg);
            cfg.autoStart = false;
            cfg.keepScreen = false;
            saved = WebRtcSender::SavePersistedConfig(cfg);
            m_webrtcSender->Stop();
        }
        // Without the saved file the other helper instance keeps streaming: say so instead of claiming success.
        respond(saved ? 200 : 500, saved ? "OK" : "Internal Server Error", std::string("{\"success\":") + (saved ? "true" : "false") + "}\n");
        return false;
    }

    // 8. Disconnect RDP Session to Console
    if (request.method == "POST" && request.path == "/rdp/disconnect-to-console") {
        std::string transferMessage;
        bool transferred = ServiceHost::RequestRdpTransfer(transferMessage);
        NativeStreamConfig cfg;
        if (transferred && WebRtcSender::LoadPersistedConfig(cfg) && cfg.autoStart) {
            // Connecting with RDP again takes the desktop back; closing that window must not end the stream either.
            cfg.keepScreen = true;
            WebRtcSender::SavePersistedConfig(cfg);
        }
        respond(200, "OK", std::string("{\"success\":") + (transferred ? "true" : "false") +
                           ",\"message\":\"" + JsonLite::EscapeString(transferMessage) + "\"}\n");
        return false;
    }

    // 9. HTTP POST /input
    if (request.method == "POST" && request.path == "/input") {
        bool isAuthenticated = !m_requireAuth;

        if (!isAuthenticated) {
            const std::string authorization = request.Header("authorization");
            if (authorization.size() > 7 && HttpGuard::ToLower(authorization.substr(0, 7)) == "bearer " && authorization.substr(7) == m_authToken) {
                isAuthenticated = true;
            }
        }
        if (!isAuthenticated) {
            const std::string headerToken = request.Header("x-auth-token");
            if (!headerToken.empty() && headerToken == m_authToken) {
                isAuthenticated = true;
            }
        }
        if (!isAuthenticated && !request.body.empty()) {
            const std::string inlineToken = JsonLite::ExtractString(request.body, "token");
            if (!inlineToken.empty() && inlineToken == m_authToken) {
                isAuthenticated = true;
            }
        }

        if (m_requireAuth && !isAuthenticated) {
            respond(401, "Unauthorized", "{\"status\":\"error\",\"error\":\"Unauthorized. Valid token required.\"}\n");
            return false;
        }

        if (!request.body.empty()) {
            // A one-shot POST has no channel for pushed frames: clipboard sync is refused here and never subscribes.
            if (IsClipboardControlType(JsonLite::ExtractString(request.body, "type"))) {
                respond(400, "Bad Request", "{\"status\":\"error\",\"error\":\"clipboard_requires_websocket\"}\n");
                return false;
            }
            ProcessMessage(nullptr, request.body, isAuthenticated, false);
        }
        respond(200, "OK", "{\"status\":\"ok\"}\n");
        return false;
    }

    respond(404, "Not Found", "{\"status\":\"error\",\"error\":\"not_found\"}\n");
    return false;
}

bool LoopbackServer::HandleWebSocketHandshake(SOCKET clientSocket, const HttpGuard::HttpRequest& request) {
    const std::string clientKey = request.Header("sec-websocket-key");
    if (clientKey.empty()) {
        return false;
    }
    std::string combined = clientKey + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";

    HCRYPTPROV hProv = 0;
    HCRYPTHASH hHash = 0;
    BYTE sha1Hash[20] = {0};
    DWORD hashLen = sizeof(sha1Hash);

    if (CryptAcquireContextW(&hProv, NULL, NULL, PROV_RSA_FULL, CRYPT_VERIFYCONTEXT)) {
        if (CryptCreateHash(hProv, CALG_SHA1, 0, 0, &hHash)) {
            CryptHashData(hHash, reinterpret_cast<const BYTE*>(combined.c_str()), static_cast<DWORD>(combined.length()), 0);
            CryptGetHashParam(hHash, HP_HASHVAL, sha1Hash, &hashLen, 0);
            CryptDestroyHash(hHash);
        }
        CryptReleaseContext(hProv, 0);
    }

    char base64Buf[64] = {0};
    DWORD base64Len = sizeof(base64Buf);
    CryptBinaryToStringA(sha1Hash, hashLen, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, base64Buf, &base64Len);
    std::string acceptKey(base64Buf);

    std::string response =
        "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Accept: " + acceptKey + "\r\n\r\n";

    send(clientSocket, response.c_str(), static_cast<int>(response.length()), 0);
    return true;
}

bool LoopbackServer::HandleWebSocketFrames(const std::shared_ptr<ClientConnection>& connection, std::string& buffer, bool& isAuthenticated,
                                           bool& touchedInput) {
    while (buffer.size() >= 2) {
        const uint8_t* data = reinterpret_cast<const uint8_t*>(buffer.data());
        const bool isFinal = (data[0] & 0x80) != 0;
        const uint8_t opcode = data[0] & 0x0F;
        const bool isMasked = (data[1] & 0x80) != 0;
        uint64_t payloadLen = data[1] & 0x7F;
        size_t headerSize = 2;

        if (payloadLen == 126) {
            if (buffer.size() < 4) {
                return true;
            }
            payloadLen = (static_cast<uint64_t>(data[2]) << 8) | data[3];
            headerSize = 4;
        } else if (payloadLen == 127) {
            if (buffer.size() < 10) {
                return true;
            }
            payloadLen = 0;
            for (int i = 0; i < 8; ++i) {
                payloadLen = (payloadLen << 8) | data[2 + i];
            }
            headerSize = 10;
        }

        // Reject before any arithmetic or allocation: a hostile length would otherwise wrap or exhaust memory.
        if (payloadLen > MaxWebSocketPayloadBytes || !isMasked) {
            connection->SendWebSocketFrame(0x8, std::string());
            return false;
        }

        const size_t maskOffset = headerSize;
        headerSize += 4;
        const size_t payloadSize = static_cast<size_t>(payloadLen);
        if (buffer.size() < headerSize + payloadSize) {
            return true;
        }

        std::string payload(payloadSize, '\0');
        const uint8_t* mask = data + maskOffset;
        const uint8_t* payloadData = data + headerSize;
        for (size_t i = 0; i < payloadSize; ++i) {
            payload[i] = static_cast<char>(payloadData[i] ^ mask[i % 4]);
        }

        buffer.erase(0, headerSize + payloadSize);

        if (opcode == 0x08) {
            connection->SendWebSocketFrame(0x8, std::string()); // echo the close; the caller closes the socket once
            return false;
        } else if (opcode == 0x09) {
            connection->SendWebSocketFrame(0xA, payload);
        } else if ((opcode == 0x01 || opcode == 0x02) && isFinal) {
            if (!payload.empty() && ProcessMessage(connection, payload, isAuthenticated, true)) {
                touchedInput = true;
            }
        }
        // Fragmented messages and other control frames are ignored: input events are tiny single-frame messages.
    }
    return true;
}

bool LoopbackServer::ProcessMessage(const std::shared_ptr<ClientConnection>& connection, const std::string& line, bool& isAuthenticated,
                                    bool viaWebSocket) {
    auto reply = [&](const char* text) {
        if (connection) {
            connection->SendText(viaWebSocket, text);
        }
    };

    std::string type = ExtractStringField(line, "type");
    if (type.empty()) {
        reply("{\"status\":\"error\",\"error\":\"Missing message type\"}\n");
        return false;
    }

    // Auth handling
    if (type == "auth") {
        std::string token = ExtractStringField(line, "token");
        if (!m_requireAuth || token == m_authToken) {
            isAuthenticated = true;
            reply("{\"status\":\"ok\",\"authenticated\":true}\n");
        } else {
            reply("{\"status\":\"error\",\"error\":\"Invalid authentication token\"}\n");
        }
        return false;
    }

    if (!isAuthenticated) {
        reply("{\"status\":\"error\",\"error\":\"Unauthorized. Send auth message first.\"}\n");
        return false;
    }

    if (type == "ping") {
        reply("{\"status\":\"ok\",\"type\":\"pong\"}\n");
        return false;
    }

    // Clipboard sync (docs/architecture.md section 26). It needs a connection the helper can push frames to, so only an
    // authenticated WebSocket may use it; the one-shot HTTP path and the raw TCP line path refuse it and never subscribe.
    // It is never an input command either: returning false keeps ReleaseAll-on-close exactly as it was.
    if (IsClipboardControlType(type)) {
        if (!viaWebSocket || !connection) {
            reply("{\"status\":\"error\",\"error\":\"Clipboard sync requires a WebSocket connection\"}\n");
            return false;
        }
        if (m_clipboardService == nullptr) {
            reply("{\"status\":\"error\",\"error\":\"Clipboard sync is not available\"}\n");
            return false;
        }
        if (connection->clipboardId == 0) {
            const std::weak_ptr<ClientConnection> weakConnection = connection;
            connection->clipboardId = m_clipboardService->Subscribe([weakConnection](const std::string& message) {
                const std::shared_ptr<ClientConnection> target = weakConnection.lock();
                return target != nullptr && target->SendWebSocketFrame(0x1, message);
            });
        }
        m_clipboardService->HandleMessage(connection->clipboardId, line);
        return false;
    }

    if (type == "status") {
        std::ostringstream ss;
        ss << "{\"status\":\"ok\",\"emergencyStop\":"
           << (m_safetyManager.IsEmergencyStopped() ? "true" : "false")
           << ",\"heldKeys\":" << m_safetyManager.GetHeldKeyCount()
           << ",\"heldButtons\":" << m_safetyManager.GetHeldButtonCount()
           << "}\n";
        reply(ss.str().c_str());
        return false;
    }

    if (type == "release_all") {
        m_safetyManager.ReleaseAll();
        reply("{\"status\":\"ok\"}\n");
        return false;
    }

    if (type == "emergency_stop") {
        m_safetyManager.TriggerEmergencyStop();
        reply("{\"status\":\"ok\",\"emergencyStop\":true}\n");
        return false;
    }

    if (type == "reset_emergency_stop") {
        m_safetyManager.ResetEmergencyStop();
        reply("{\"status\":\"ok\",\"emergencyStop\":false}\n");
        return false;
    }

    if (type == "set_display_bounds") {
        int left = ExtractIntField(line, "left", 0);
        int top = ExtractIntField(line, "top", 0);
        int width = ExtractIntField(line, "width", 0);
        int height = ExtractIntField(line, "height", 0);
        m_injector.SetTargetDisplayBounds(left, top, width, height);
        reply("{\"status\":\"ok\"}\n");
        return false;
    }

    // Input injection commands
    bool success = false;

    if (type == "mouse_move") {
        float x = ExtractFloatField(line, "x", 0.0f);
        float y = ExtractFloatField(line, "y", 0.0f);
        success = m_injector.InjectMouseMove(x, y);
    } else if (type == "mouse_move_relative") {
        int dx = ExtractIntField(line, "dx", 0);
        int dy = ExtractIntField(line, "dy", 0);
        success = m_injector.InjectMouseMoveRelative(dx, dy);
    } else if (type == "mouse_down") {
        std::string button = ExtractStringField(line, "button");
        success = m_injector.InjectMouseButton(button, true);
    } else if (type == "mouse_up") {
        std::string button = ExtractStringField(line, "button");
        success = m_injector.InjectMouseButton(button, false);
    } else if (type == "mouse_click") {
        std::string button = ExtractStringField(line, "button");
        success = m_injector.InjectMouseClick(button);
    } else if (type == "mouse_wheel") {
        int deltaY = ExtractIntField(line, "deltaY", 0);
        int deltaX = ExtractIntField(line, "deltaX", 0);
        success = m_injector.InjectMouseWheel(deltaY, deltaX);
    } else if (type == "key_down") {
        std::string code = ExtractStringField(line, "code");
        success = m_injector.InjectKeyDown(code);
    } else if (type == "key_up") {
        std::string code = ExtractStringField(line, "code");
        success = m_injector.InjectKeyUp(code);
    } else if (type == "key_tap") {
        std::string code = ExtractStringField(line, "code");
        success = m_injector.InjectKeyTap(code);
    } else if (type == "text") {
        std::string utf8Text = ExtractStringField(line, "text");
        if (utf8Text.empty()) {
            success = true;
        } else {
            int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8Text.c_str(), -1, NULL, 0);
            if (wlen > 1) {
                std::vector<wchar_t> wstr(wlen);
                MultiByteToWideChar(CP_UTF8, 0, utf8Text.c_str(), -1, wstr.data(), wlen);
                std::wstring textStr(wstr.data());
                success = m_injector.InjectText(textStr);
            } else {
                success = true;
            }
        }
    } else {
        reply("{\"status\":\"error\",\"error\":\"Unknown command\"}\n");
        return false;
    }

    // A WebSocket client sends input at mouse-move rate; acknowledging every event would double the traffic for no
    // benefit, so only failures are reported back on that channel.
    if (success) {
        if (!viaWebSocket) {
            reply("{\"status\":\"ok\"}\n");
        }
    } else {
        reply("{\"status\":\"error\",\"error\":\"Injection failed or rejected\"}\n");
    }
    return true;
}

std::string LoopbackServer::ExtractStringField(const std::string& json, const std::string& key) {
    return JsonLite::ExtractString(json, key);
}

float LoopbackServer::ExtractFloatField(const std::string& json, const std::string& key, float defaultVal) {
    return JsonLite::ExtractFloat(json, key, defaultVal);
}

int LoopbackServer::ExtractIntField(const std::string& json, const std::string& key, int defaultVal) {
    return JsonLite::ExtractInt(json, key, defaultVal);
}

bool LoopbackServer::ExtractBoolField(const std::string& json, const std::string& key, bool defaultVal) {
    return JsonLite::ExtractBool(json, key, defaultVal);
}

} // namespace RemoteControl
