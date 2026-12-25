#pragma once

#include <windows.h>
#include <winsock2.h>
#include <string>
#include <atomic>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include "InputInjector.h"
#include "SafetyManager.h"
#include "HttpGuard.h"

namespace RemoteControl {

class WebRtcSender;
class ClipboardService;

class LoopbackServer {
public:
    LoopbackServer(int port, const std::string& authToken, bool requireAuth,
                   InputInjector& injector, SafetyManager& safetyManager);
    ~LoopbackServer();

    void SetWebRtcSender(WebRtcSender* webrtcSender);
    // Enables clipboard sync on WebSocket connections (docs/architecture.md section 26). Without a service the clipboard
    // messages are answered with an error.
    void SetClipboardService(ClipboardService* clipboardService);
    bool Start();
    void Stop();
    bool IsRunning() const;
    int GetPort() const;

    // Pre-approve a web origin (command line, tests, managed installs). The user can also approve one from the browser
    // page, which makes the helper show a confirmation dialog.
    void AllowOrigin(const std::string& origin);

    // The user started the helper again on purpose: sites refused earlier may ask once more.
    void ForgetRefusals();

private:
    enum class OriginVerdict { NoOrigin, Authorized, Unauthorized, Malformed };

    // One accepted connection: serialises every write (the clipboard watcher pushes frames from another thread) and
    // refuses writes once the socket is closed.
    class ClientConnection;

    int m_port;
    std::string m_authToken;
    bool m_requireAuth;
    InputInjector& m_injector;
    SafetyManager& m_safetyManager;
    WebRtcSender* m_webrtcSender = nullptr;
    ClipboardService* m_clipboardService = nullptr;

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
    // connection is null for the one-shot HTTP /input path, which has no channel to reply on.
    bool ProcessMessage(const std::shared_ptr<ClientConnection>& connection, const std::string& line, bool& isAuthenticated,
                        bool viaWebSocket);

    bool HandleHttpRequest(SOCKET clientSocket, const std::string& request, bool& isWebSocket);
    bool HandleWebSocketHandshake(SOCKET clientSocket, const HttpGuard::HttpRequest& request);
    // Returns false when the connection must be closed.
    bool HandleWebSocketFrames(const std::shared_ptr<ClientConnection>& connection, std::string& buffer, bool& isAuthenticated,
                               bool& touchedInput);

    OriginVerdict EvaluateOrigin(const HttpGuard::HttpRequest& request, std::string& normalizedOrigin);
    bool IsOriginAuthorized(const std::string& normalizedOrigin);
    // retryAfterSeconds > 0: refused a short while ago, so no dialog was shown.
    bool RequestOriginConsent(const std::string& normalizedOrigin, int& retryAfterSeconds);
    void LoadAllowedOrigins();
    void PersistAllowedOrigin(const std::string& normalizedOrigin);

    static std::string BuildJsonResponse(int status, const char* statusText, const std::string& body, const std::string& corsOrigin);

    static std::string ExtractStringField(const std::string& json, const std::string& key);
    static float ExtractFloatField(const std::string& json, const std::string& key, float defaultVal = 0.0f);
    static int ExtractIntField(const std::string& json, const std::string& key, int defaultVal = 0);
    static bool ExtractBoolField(const std::string& json, const std::string& key, bool defaultVal = false);
};

} // namespace RemoteControl
