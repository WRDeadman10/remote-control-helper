#pragma once

#include <windows.h>
#include <winsock2.h>
#include <string>
#include <atomic>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include "InputInjector.h"
#include "SafetyManager.h"
#include "HttpGuard.h"

namespace RemoteControl {

class WebRtcSender;

class LoopbackServer {
public:
    LoopbackServer(int port, const std::string& authToken, bool requireAuth,
                   InputInjector& injector, SafetyManager& safetyManager);
    ~LoopbackServer();

    void SetWebRtcSender(WebRtcSender* webrtcSender);
    bool Start();
    void Stop();
    bool IsRunning() const;
    int GetPort() const;

    // Pre-approve a web origin (command line, tests, managed installs). The user can also approve one from the browser
    // page, which makes the helper show a confirmation dialog.
    void AllowOrigin(const std::string& origin);

private:
    enum class OriginVerdict { NoOrigin, Authorized, Unauthorized, Malformed };

    int m_port;
    std::string m_authToken;
    bool m_requireAuth;
    InputInjector& m_injector;
    SafetyManager& m_safetyManager;
    WebRtcSender* m_webrtcSender = nullptr;

    SOCKET m_listenSocket;
    std::atomic<bool> m_isRunning;
    std::thread m_serverThread;
    std::atomic<int> m_activeClients{0};

    // Web origins allowed to use the helper from a browser (besides loopback pages).
    std::mutex m_originMutex;
    std::set<std::string> m_allowedOrigins;
    std::mutex m_promptMutex;
    std::map<std::string, ULONGLONG> m_deniedUntilMs;
    std::deque<ULONGLONG> m_promptTimesMs;

    void ServerLoop();
    void HandleClient(SOCKET clientSocket);
    // Returns true when the message was an input command (so the connection must release held keys when it closes).
    bool ProcessMessage(SOCKET clientSocket, const std::string& line, bool& isAuthenticated, bool viaWebSocket);

    bool HandleHttpRequest(SOCKET clientSocket, const std::string& request, bool& isWebSocket);
    bool HandleWebSocketHandshake(SOCKET clientSocket, const HttpGuard::HttpRequest& request);
    // Returns false when the connection must be closed.
    bool HandleWebSocketFrames(SOCKET clientSocket, std::string& buffer, bool& isAuthenticated, bool& touchedInput);

    OriginVerdict EvaluateOrigin(const HttpGuard::HttpRequest& request, std::string& normalizedOrigin);
    bool IsOriginAuthorized(const std::string& normalizedOrigin);
    bool RequestOriginConsent(const std::string& normalizedOrigin);
    void LoadAllowedOrigins();
    void PersistAllowedOrigin(const std::string& normalizedOrigin);

    static void SendText(SOCKET clientSocket, bool viaWebSocket, const std::string& text);
    static void SendWebSocketFrame(SOCKET clientSocket, uint8_t opcode, const std::string& payload);
    static std::string BuildJsonResponse(int status, const char* statusText, const std::string& body, const std::string& corsOrigin);

    static std::string ExtractStringField(const std::string& json, const std::string& key);
    static float ExtractFloatField(const std::string& json, const std::string& key, float defaultVal = 0.0f);
    static int ExtractIntField(const std::string& json, const std::string& key, int defaultVal = 0);
    static bool ExtractBoolField(const std::string& json, const std::string& key, bool defaultVal = false);
};

} // namespace RemoteControl
