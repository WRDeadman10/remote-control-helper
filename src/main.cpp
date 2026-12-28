#include <windows.h>
#include <iostream>
#include <string>
#include <fstream>
#include <random>
#include <vector>
#include "SafetyManager.h"
#include "InputInjector.h"
#include "LoopbackServer.h"
#include "ServiceHost.h"
#include "WebRtcSender.h"
#include "ClipboardSync.h"
#include "WindowsClipboardBackend.h"
#include "ScreenCapturer.h"
#include "DataPaths.h"
#include "VirtualDisplay.h"
#include "InUseMarker.h"

static std::atomic<bool> g_keepRunning(true);
static RemoteControl::SafetyManager* g_safetyManagerPtr = nullptr;
static RemoteControl::LoopbackServer* g_serverPtr = nullptr;

BOOL WINAPI ConsoleCtrlHandler(DWORD ctrlType) {
    switch (ctrlType) {
        case CTRL_C_EVENT:
        case CTRL_BREAK_EVENT:
        case CTRL_CLOSE_EVENT:
        case CTRL_SHUTDOWN_EVENT:
            std::cout << "\n[MAIN] Termination signal received. Stopping helper..." << std::endl;
            g_keepRunning.store(false);
            if (g_serverPtr) {
                g_serverPtr->Stop();
            }
            if (g_safetyManagerPtr) {
                g_safetyManagerPtr->ReleaseAll();
            }
            return TRUE;
        default:
            return FALSE;
    }
}

// Emergency stop: Pause/Break, or Ctrl+Alt+Shift+Esc, pressed by the person at this PC. A hook sees every key press (Pause
// can be shorter than any polling interval) and tells real ones from those a remote controller sends.
static LRESULT CALLBACK EmergencyKeyHook(int code, WPARAM wParam, LPARAM lParam) {
    if (code == HC_ACTION && (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN)) {
        const auto* key = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
        const bool isInjected = (key->flags & LLKHF_INJECTED) != 0;
        const auto isDown = [](int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; };
        const bool isCombo = key->vkCode == VK_ESCAPE && isDown(VK_CONTROL) && isDown(VK_MENU) && isDown(VK_SHIFT);
        if (!isInjected && (key->vkCode == VK_PAUSE || isCombo) && g_safetyManagerPtr && !g_safetyManagerPtr->IsEmergencyStopped()) {
            g_safetyManagerPtr->TriggerEmergencyStop();
        }
    }
    return CallNextHookEx(nullptr, code, wParam, lParam);
}

static void RunEmergencyKeyHook(std::atomic<DWORD>& threadId) {
    threadId.store(GetCurrentThreadId());
    HHOOK hook = SetWindowsHookExW(WH_KEYBOARD_LL, EmergencyKeyHook, GetModuleHandleW(nullptr), 0);
    if (!hook) {
        std::cerr << "[MAIN] Keyboard hook unavailable (" << GetLastError() << "); the emergency stop is polled." << std::endl;
        return;
    }
    MSG message;
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        DispatchMessageW(&message);
    }
    UnhookWindowsHookEx(hook);
}

static std::string GenerateRandomToken(size_t length = 32) {
    static const char alphabet[] = "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ";
    std::random_device rd;
    std::mt19937 gen(rd());
    std::uniform_int_distribution<size_t> dis(0, sizeof(alphabet) - 2);

    std::string token;
    token.reserve(length);
    for (size_t i = 0; i < length; ++i) {
        token += alphabet[dis(gen)];
    }
    return token;
}

static bool RegisterDeeplinkProtocol() {
    wchar_t szExePath[MAX_PATH] = {0};
    GetModuleFileNameW(NULL, szExePath, MAX_PATH);

    HKEY hKey = NULL;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\Classes\\lancam-control", 0, NULL, 0, KEY_WRITE, NULL, &hKey, NULL) == ERROR_SUCCESS) {
        RegSetValueExW(hKey, NULL, 0, REG_SZ, (const BYTE*)L"URL:LAN Camera Remote Control Protocol", sizeof(L"URL:LAN Camera Remote Control Protocol"));
        RegSetValueExW(hKey, L"URL Protocol", 0, REG_SZ, (const BYTE*)L"", sizeof(L""));
        RegCloseKey(hKey);
    }
    std::wstring cmdKeyPath = L"Software\\Classes\\lancam-control\\shell\\open\\command";
    if (RegCreateKeyExW(HKEY_CURRENT_USER, cmdKeyPath.c_str(), 0, NULL, 0, KEY_WRITE, NULL, &hKey, NULL) == ERROR_SUCCESS) {
        std::wstring cmdVal = L"\"" + std::wstring(szExePath) + L"\" \"%1\"";
        RegSetValueExW(hKey, NULL, 0, REG_SZ, (const BYTE*)cmdVal.c_str(), (DWORD)(cmdVal.length() + 1) * sizeof(wchar_t));
        RegCloseKey(hKey);
        return true;
    }
    return false;
}

static bool HasArgument(int argc, char* argv[], const char* name) {
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == name) {
            return true;
        }
    }
    return false;
}

int main(int argc, char* argv[]) {
    // Before anything asks for a screen size: otherwise Windows reports scaled sizes and clicks miss on mixed-DPI desktops.
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    // Single instance mutex per role and session. The console-session service worker (--worker) must not be blocked
    // by the interactive helper that the browser launches in the same session, otherwise the service relaunches it
    // forever and nothing ever streams after "Disconnect RDP (Keep Screen)".
    std::wstring mutexName = HasArgument(argc, argv, "--worker")
        ? L"Local\\LanCameraRemoteControlHelper_Worker"
        : L"Local\\LanCameraRemoteControlHelper_SingleInstance";
    if (RemoteControl::IsDataDirectoryOverridden()) {
        mutexName += L"_Isolated";
    }
    HANDLE hMutex = CreateMutexW(NULL, TRUE, mutexName.c_str());
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        std::cout << "[MAIN] Helper is already running in background. Exiting duplicate instance." << std::endl;
        if (argc > 1 && std::string(argv[1]).rfind("lancam-control://", 0) == 0) {
            HANDLE askAgain = OpenEventW(EVENT_MODIFY_STATE, FALSE, L"Local\\LanCameraRemoteControlHelper_AskAgain");
            if (askAgain) {
                SetEvent(askAgain);
                CloseHandle(askAgain);
            }
        }
        CloseHandle(hMutex);
        return 0;
    }

    // Ensure lancam-control:// protocol is registered for current user
    RegisterDeeplinkProtocol();

    int port = 8765;
    std::string token;
    std::string tokenFilePath;
    bool requireAuth = false; // Default to loopback-secured for local browser / deeplink usage
    bool isWorker = false;
    std::vector<std::string> preAllowedOrigins;

    // Parse command line arguments
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--service") {
            CloseHandle(hMutex);
            return RemoteControl::ServiceHost::RunService();
        } else if (arg == "--install-service") {
            CloseHandle(hMutex);
            return RemoteControl::ServiceHost::InstallService() ? 0 : 1;
        } else if (arg == "--uninstall-service") {
            CloseHandle(hMutex);
            return RemoteControl::ServiceHost::UninstallService() ? 0 : 1;
        } else if (arg == "--install-display" || arg == "--remove-display") {
            wchar_t exePath[MAX_PATH] = {0};
            GetModuleFileNameW(nullptr, exePath, MAX_PATH);
            const std::wstring exe(exePath);
            const std::wstring infPath = exe.substr(0, exe.find_last_of(L"\\")) + L"\\vdd\\MttVDD.inf";
            std::string msg;
            const bool ok = arg == "--install-display" ? RemoteControl::VirtualDisplay::Install(infPath, msg)
                                                       : RemoteControl::VirtualDisplay::Remove(msg);
            std::cout << "[MAIN] " << msg << std::endl;
            CloseHandle(hMutex);
            return ok ? 0 : 1;
        } else if (arg == "--rdp-to-console") {
            std::string msg;
            bool ok = RemoteControl::ServiceHost::DisconnectRdpToConsole(msg);
            std::cout << "[MAIN] " << msg << std::endl;
            CloseHandle(hMutex);
            return ok ? 0 : 1;
        } else if (arg == "--worker") {
            isWorker = true;
            requireAuth = false;
        } else if (arg == "--port" && i + 1 < argc) {
            port = std::stoi(argv[++i]);
        } else if (arg == "--token" && i + 1 < argc) {
            token = argv[++i];
            requireAuth = true;
        } else if (arg == "--token-file" && i + 1 < argc) {
            tokenFilePath = argv[++i];
            requireAuth = true;
        } else if (arg == "--require-auth") {
            requireAuth = true;
        } else if (arg == "--no-auth") {
            requireAuth = false;
        } else if (arg == "--allow-origin" && i + 1 < argc) {
            preAllowedOrigins.push_back(argv[++i]);
        } else if (arg == "--register") {
            RegisterDeeplinkProtocol();
            std::cout << "[MAIN] Registered lancam-control:// protocol handler successfully." << std::endl;
            CloseHandle(hMutex);
            return 0;
        } else if (arg.rfind("lancam-control://", 0) == 0) {
            std::cout << "[MAIN] Launched via deeplink: " << arg << std::endl;
            requireAuth = false;
        } else if (arg == "--help" || arg == "-h") {
            std::cout << "Remote Desktop Control Helper (Windows Native)" << std::endl;
            std::cout << "Usage: remote-control-helper.exe [options]" << std::endl;
            std::cout << "Options:" << std::endl;
            std::cout << "  --port <port>        Port to listen on (default: 8765)" << std::endl;
            std::cout << "  --token <token>      Authentication token for IPC clients" << std::endl;
            std::cout << "  --token-file <path>  Write authentication token to file" << std::endl;
            std::cout << "  --no-auth            Allow unauthenticated local connections" << std::endl;
            std::cout << "  --allow-origin <o>   Pre-approve a web origin (e.g. https://lan-camera.example.org)." << std::endl;
            std::cout << "                       Other sites must be approved in a dialog on this PC." << std::endl;
            std::cout << "  --register           Register lancam-control:// protocol handler and exit" << std::endl;
            CloseHandle(hMutex);
            return 0;
        }
    }

    // Auto-generate token if required and none supplied
    if (requireAuth && token.empty()) {
        token = GenerateRandomToken(32);
    }

    if (!tokenFilePath.empty() && !token.empty()) {
        std::ofstream tokenFile(tokenFilePath, std::ios::trunc);
        if (tokenFile.is_open()) {
            tokenFile << token;
            tokenFile.close();
            std::cout << "[MAIN] Wrote auth token to: " << tokenFilePath << std::endl;
        } else {
            std::cerr << "[MAIN] Warning: failed to write token to " << tokenFilePath << std::endl;
        }
    }

    // Initialize Winsock
    WSADATA wsaData;
    int wsaRes = WSAStartup(MAKEWORD(2, 2), &wsaData);
    if (wsaRes != 0) {
        std::cerr << "[MAIN] WSAStartup failed: " << wsaRes << std::endl;
        return 1;
    }

    RemoteControl::SafetyManager safetyManager;
    RemoteControl::InputInjector injector(safetyManager);

    // One clipboard service per process, shared by the loopback server (sender page, path A) and the native WebRTC sender
    // (path B). The interactive helper and the --worker process each run their own copy of everything below; the SYSTEM
    // service process (--service) only supervises the worker and has no clipboard of its own. It is declared before the
    // sender and the server so it outlives both. Clipboard sync pauses while the emergency stop is active.
    RemoteControl::WindowsClipboardBackend clipboardBackend([]() {
        RemoteControl::ScreenCapturer::SwitchToActiveInputDesktop();
    });
    RemoteControl::ClipboardService clipboardService(clipboardBackend);
    clipboardService.SetAllowedProvider([&safetyManager]() {
        return !safetyManager.IsEmergencyStopped();
    });

    RemoteControl::WebRtcSender webrtcSender(injector, safetyManager);
    RemoteControl::LoopbackServer server(port, token, requireAuth, injector, safetyManager);
    webrtcSender.SetClipboardService(&clipboardService);
    server.SetWebRtcSender(&webrtcSender);
    if (isWorker && !RemoteControl::IsDataDirectoryOverridden()) {
        webrtcSender.SetServerApproval(RemoteControl::ServiceHost::IsServerApproved);
    }
    server.SetClipboardService(&clipboardService);
    for (const std::string& origin : preAllowedOrigins) {
        server.AllowOrigin(origin);
    }

    g_safetyManagerPtr = &safetyManager;
    g_serverPtr = &server;

    SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);

    std::cout << "==========================================================" << std::endl;
    std::cout << "   LAN Camera Remote Desktop Control Helper (Native)      " << std::endl;
    std::cout << "   Listening on: 127.0.0.1:" << port << std::endl;
    std::cout << "   Auth Required: " << (requireAuth ? "YES" : "NO") << std::endl;
    std::cout << "   Emergency Stop: Press Pause/Break or Ctrl+Alt+Shift+Esc" << std::endl;
    std::cout << "==========================================================" << std::endl;

    // The SYSTEM worker only streams. Input and requests from this PC go to the helper of the signed-in user (ServiceHost).
    const bool hasLocalServer = !isWorker;
    if (hasLocalServer && !server.Start()) {
        std::cerr << "[MAIN] Failed to start loopback server. Exiting." << std::endl;
        WSACleanup();
        return 1;
    }
    if (hasLocalServer) {
        std::cout << "[MAIN] Active Loopback Port: " << server.GetPort() << std::endl;
    }
    HANDLE askAgainEvent = hasLocalServer ? CreateEventW(nullptr, FALSE, FALSE, L"Local\\LanCameraRemoteControlHelper_AskAgain") : nullptr;
    std::atomic<DWORD> hookThreadId(0);
    std::thread hookThread(RunEmergencyKeyHook, std::ref(hookThreadId));
    int serviceCheckCountdown = 0;

    // Background loop monitoring emergency stop hotkeys and keeping the native screen sender in step with
    // %ProgramData%\\LanCamera\\host-stream.json (autoStart is written by /screen/prepare before the RDP session moves).
    int syncCountdown = 0;
    constexpr ULONGLONG InputCountsAsUseMs = 10ULL * 60ULL * 1000ULL;
    RemoteControl::InUseMarker inUseMarker;
    if (!isWorker && !RemoteControl::IsDataDirectoryOverridden()) {
        RemoteControl::ServiceHost::RequestUpdateCheck();
    }
    while (g_keepRunning.load()) {
        Sleep(50);

        if (--syncCountdown <= 0) {
            syncCountdown = 20;
            if (!isWorker && !RemoteControl::IsDataDirectoryOverridden() && --serviceCheckCountdown <= 0) {
                serviceCheckCountdown = 5;
                webrtcSender.SetDelegateToService(RemoteControl::ServiceHost::IsServiceRunning());
            }
            webrtcSender.SyncWithPersistedConfig();
            if (!RemoteControl::IsDataDirectoryOverridden()) {
                const ULONGLONG lastInputMs = injector.GetLastInputMs();
                inUseMarker.Set(webrtcSender.HasPeers() || (lastInputMs != 0 && GetTickCount64() - lastInputMs < InputCountsAsUseMs));
            }
        }
        if (askAgainEvent && WaitForSingleObject(askAgainEvent, 0) == WAIT_OBJECT_0) {
            server.ForgetRefusals();
        }

        // The hook only sees the normal desktop; on the lock screen and UAC prompts the keys are polled:
        // 1. VK_PAUSE key (Pause/Break key)
        // 2. Ctrl + Alt + Shift + Escape combination
        // Keys pressed by a remote controller do not count.
        RemoteControl::ScreenCapturer::SwitchToActiveInputDesktop();
        bool pausePressed = (GetAsyncKeyState(VK_PAUSE) & 0x8000) != 0;
        bool comboPressed = !safetyManager.WasPressedByUs(VK_ESCAPE) &&
                            ((GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0) &&
                            ((GetAsyncKeyState(VK_MENU) & 0x8000) != 0) &&
                            ((GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0) &&
                            ((GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0);

        if (pausePressed || comboPressed) {
            if (!safetyManager.IsEmergencyStopped()) {
                safetyManager.TriggerEmergencyStop();
                std::cout << "[EMERGENCY STOP] Hardware key triggered emergency stop!" << std::endl;
            }
        }
    }

    PostThreadMessageW(hookThreadId.load(), WM_QUIT, 0, 0);
    if (hookThread.joinable()) {
        hookThread.join();
    }
    if (askAgainEvent) {
        CloseHandle(askAgainEvent);
    }
    webrtcSender.Stop();
    server.Stop();
    clipboardService.Stop();
    safetyManager.ReleaseAll();
    WSACleanup();

    std::cout << "[MAIN] Helper exited cleanly." << std::endl;
    return 0;
}
