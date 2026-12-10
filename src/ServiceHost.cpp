#include "ServiceHost.h"
#include "DataPaths.h"
#include <wtsapi32.h>
#include <userenv.h>
#include <fstream>
#include <iostream>
#include <sstream>
#include <vector>

namespace RemoteControl {

SERVICE_STATUS ServiceHost::s_serviceStatus = {};
SERVICE_STATUS_HANDLE ServiceHost::s_statusHandle = nullptr;
HANDLE ServiceHost::s_stopEvent = nullptr;
std::atomic<bool> ServiceHost::s_running(false);

std::wstring ServiceHost::GetExecutablePath() {
    wchar_t path[MAX_PATH] = {0};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    return std::wstring(path);
}

bool ServiceHost::InstallService() {
    SC_HANDLE hSCM = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_ALL_ACCESS);
    if (!hSCM) {
        std::cerr << "[SERVICE] OpenSCManager failed. Error: " << GetLastError()
                  << " (Administrator privileges required)" << std::endl;
        return false;
    }

    std::wstring exePath = GetExecutablePath();
    std::wstring binPath = L"\"" + exePath + L"\" --service";

    SC_HANDLE hService = OpenServiceW(hSCM, ServiceName, SERVICE_ALL_ACCESS);
    if (hService) {
        if (!ChangeServiceConfigW(
                hService,
                SERVICE_WIN32_OWN_PROCESS,
                SERVICE_AUTO_START,
                SERVICE_ERROR_NORMAL,
                binPath.c_str(),
                nullptr, nullptr, nullptr, nullptr, nullptr,
                ServiceDisplayName)) {
            std::cerr << "[SERVICE] ChangeServiceConfig failed: " << GetLastError() << std::endl;
            CloseServiceHandle(hService);
            CloseServiceHandle(hSCM);
            return false;
        }
    } else {
        hService = CreateServiceW(
            hSCM,
            ServiceName,
            ServiceDisplayName,
            SERVICE_ALL_ACCESS,
            SERVICE_WIN32_OWN_PROCESS,
            SERVICE_AUTO_START,
            SERVICE_ERROR_NORMAL,
            binPath.c_str(),
            nullptr, nullptr, nullptr,
            nullptr, // LocalSystem
            nullptr);

        if (!hService) {
            std::cerr << "[SERVICE] CreateService failed: " << GetLastError() << std::endl;
            CloseServiceHandle(hSCM);
            return false;
        }
    }

    SERVICE_DESCRIPTIONW desc = {};
    desc.lpDescription = const_cast<LPWSTR>(
        L"Runs LAN Camera native screen capture (DXGI + WebRTC) and remote input across console, lock screen, and UAC sessions.");
    ChangeServiceConfig2W(hService, SERVICE_CONFIG_DESCRIPTION, &desc);

    // Configure automatic restart on failure
    SC_ACTION actions[3] = {
        { SC_ACTION_RESTART, 3000 },
        { SC_ACTION_RESTART, 5000 },
        { SC_ACTION_RESTART, 10000 }
    };
    SERVICE_FAILURE_ACTIONSW failureActions = {};
    failureActions.dwResetPeriod = 86400;
    failureActions.cActions = 3;
    failureActions.lpsaActions = actions;
    ChangeServiceConfig2W(hService, SERVICE_CONFIG_FAILURE_ACTIONS, &failureActions);

    // Start the service immediately
    if (!StartServiceW(hService, 0, nullptr)) {
        DWORD err = GetLastError();
        if (err != ERROR_SERVICE_ALREADY_RUNNING) {
            std::cerr << "[SERVICE] StartService warning: " << err << std::endl;
        }
    }

    CloseServiceHandle(hService);
    CloseServiceHandle(hSCM);
    std::cout << "[SERVICE] Installed and started LanCamRemoteService." << std::endl;
    return true;
}

bool ServiceHost::UninstallService() {
    SC_HANDLE hSCM = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_ALL_ACCESS);
    if (!hSCM) {
        std::cerr << "[SERVICE] OpenSCManager failed: " << GetLastError() << std::endl;
        return false;
    }

    SC_HANDLE hService = OpenServiceW(hSCM, ServiceName, SERVICE_STOP | SERVICE_QUERY_STATUS | DELETE);
    if (!hService) {
        DWORD err = GetLastError();
        CloseServiceHandle(hSCM);
        if (err == ERROR_SERVICE_DOES_NOT_EXIST) {
            return true;
        }
        std::cerr << "[SERVICE] OpenService failed: " << err << std::endl;
        return false;
    }

    SERVICE_STATUS status = {};
    if (ControlService(hService, SERVICE_CONTROL_STOP, &status)) {
        for (int i = 0; i < 20; ++i) {
            if (!QueryServiceStatus(hService, &status) || status.dwCurrentState == SERVICE_STOPPED) {
                break;
            }
            Sleep(250);
        }
    }

    bool deleted = DeleteService(hService) != FALSE;
    CloseServiceHandle(hService);
    CloseServiceHandle(hSCM);
    return deleted;
}

int ServiceHost::RunService() {
    SERVICE_TABLE_ENTRYW serviceTable[] = {
        { const_cast<LPWSTR>(ServiceName), ServiceMain },
        { nullptr, nullptr }
    };

    if (!StartServiceCtrlDispatcherW(serviceTable)) {
        std::cerr << "[SERVICE] StartServiceCtrlDispatcher failed: " << GetLastError() << std::endl;
        return 1;
    }
    return 0;
}

VOID WINAPI ServiceHost::ServiceMain(DWORD /*argc*/, LPWSTR* /*argv*/) {
    s_statusHandle = RegisterServiceCtrlHandlerW(ServiceName, ServiceCtrlHandler);
    if (!s_statusHandle) {
        return;
    }

    s_serviceStatus.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    s_serviceStatus.dwServiceSpecificExitCode = 0;
    ReportServiceStatus(SERVICE_START_PENDING, NO_ERROR, 3000);

    s_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!s_stopEvent) {
        ReportServiceStatus(SERVICE_STOPPED, GetLastError(), 0);
        return;
    }

    s_running.store(true);
    ReportServiceStatus(SERVICE_RUNNING, NO_ERROR, 0);

    ServiceWorkerLoop();

    CloseHandle(s_stopEvent);
    s_stopEvent = nullptr;
    ReportServiceStatus(SERVICE_STOPPED, NO_ERROR, 0);
}

VOID WINAPI ServiceHost::ServiceCtrlHandler(DWORD ctrlCode) {
    switch (ctrlCode) {
        case SERVICE_CONTROL_STOP:
        case SERVICE_CONTROL_SHUTDOWN:
            ReportServiceStatus(SERVICE_STOP_PENDING, NO_ERROR, 5000);
            s_running.store(false);
            if (s_stopEvent) {
                SetEvent(s_stopEvent);
            }
            break;
        default:
            break;
    }
}

void ServiceHost::ReportServiceStatus(DWORD currentState, DWORD win32ExitCode, DWORD waitHint) {
    static DWORD checkPoint = 1;
    s_serviceStatus.dwCurrentState = currentState;
    s_serviceStatus.dwWin32ExitCode = win32ExitCode;
    s_serviceStatus.dwWaitHint = waitHint;

    if (currentState == SERVICE_START_PENDING) {
        s_serviceStatus.dwControlsAccepted = 0;
    } else {
        s_serviceStatus.dwControlsAccepted = SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN;
    }

    if (currentState == SERVICE_RUNNING || currentState == SERVICE_STOPPED) {
        s_serviceStatus.dwCheckPoint = 0;
    } else {
        s_serviceStatus.dwCheckPoint = checkPoint++;
    }

    SetServiceStatus(s_statusHandle, &s_serviceStatus);
}

HANDLE ServiceHost::LaunchWorkerInConsoleSession(DWORD sessionId, const std::wstring& exePath) {
    HANDLE hSystemToken = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ALL_ACCESS, &hSystemToken)) {
        return nullptr;
    }

    HANDLE hDupToken = nullptr;
    if (!DuplicateTokenEx(hSystemToken, MAXIMUM_ALLOWED, nullptr, SecurityIdentification, TokenPrimary, &hDupToken)) {
        CloseHandle(hSystemToken);
        return nullptr;
    }
    CloseHandle(hSystemToken);

    if (!SetTokenInformation(hDupToken, TokenSessionId, &sessionId, sizeof(sessionId))) {
        CloseHandle(hDupToken);
        return nullptr;
    }

    LPVOID envBlock = nullptr;
    CreateEnvironmentBlock(&envBlock, hDupToken, FALSE);

    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    si.lpDesktop = const_cast<LPWSTR>(L"winsta0\\default");

    PROCESS_INFORMATION pi = {};
    std::wstring cmdLine = L"\"" + exePath + L"\" --worker";

    BOOL created = CreateProcessAsUserW(
        hDupToken,
        nullptr,
        const_cast<LPWSTR>(cmdLine.c_str()),
        nullptr,
        nullptr,
        FALSE,
        CREATE_NO_WINDOW | (envBlock ? CREATE_UNICODE_ENVIRONMENT : 0),
        envBlock,
        nullptr,
        &si,
        &pi);

    if (envBlock) {
        DestroyEnvironmentBlock(envBlock);
    }
    CloseHandle(hDupToken);

    if (!created) {
        return nullptr;
    }

    CloseHandle(pi.hThread);
    return pi.hProcess;
}

static constexpr DWORD InvalidSessionId = 0xFFFFFFFF;
static constexpr ULONGLONG SessionSwitchDebounceMs = 4000;
static constexpr ULONGLONG RdpRequestMaxAgeMs = 30000;

// Returns the WTS connection state of a session, or -1 when the session no longer exists.
static int QuerySessionState(DWORD sessionId, std::wstring& outWinStation) {
    PWTS_SESSION_INFOW sessions = nullptr;
    DWORD count = 0;
    int state = -1;
    if (WTSEnumerateSessionsW(WTS_CURRENT_SERVER_HANDLE, 0, 1, &sessions, &count)) {
        for (DWORD i = 0; i < count; ++i) {
            if (sessions[i].SessionId == sessionId) {
                state = static_cast<int>(sessions[i].State);
                outWinStation = sessions[i].pWinStationName ? sessions[i].pWinStationName : L"";
                break;
            }
        }
        WTSFreeMemory(sessions);
    }
    return state;
}

// Picks the session the worker should stream. The current session is kept while it is still active, because
// "tscon <id> /dest:console" keeps the session id and only changes its WinStation from RDP-Tcp#N to Console.
static DWORD GetTargetSessionId(DWORD currentSessionId) {
    if (currentSessionId != InvalidSessionId) {
        std::wstring winStation;
        if (QuerySessionState(currentSessionId, winStation) == static_cast<int>(WTSActive)) {
            return currentSessionId;
        }
    }

    PWTS_SESSION_INFOW sessions = nullptr;
    DWORD count = 0;
    DWORD rdpActive = InvalidSessionId;
    DWORD anyActive = InvalidSessionId;

    if (WTSEnumerateSessionsW(WTS_CURRENT_SERVER_HANDLE, 0, 1, &sessions, &count)) {
        for (DWORD i = 0; i < count; ++i) {
            if (sessions[i].SessionId == 0) {
                continue;
            }
            if (sessions[i].State == WTSActive) {
                std::wstring name = sessions[i].pWinStationName ? sessions[i].pWinStationName : L"";
                if (name.rfind(L"RDP-Tcp", 0) == 0) {
                    rdpActive = sessions[i].SessionId;
                } else {
                    anyActive = sessions[i].SessionId;
                }
            }
        }
        WTSFreeMemory(sessions);
    }

    if (rdpActive != InvalidSessionId) {
        return rdpActive;
    }
    if (anyActive != InvalidSessionId) {
        return anyActive;
    }
    return WTSGetActiveConsoleSessionId();
}

static std::wstring GetRdpRequestPath() {
    return GetDataDirectory() + L"\\rdp-transfer.request";
}

static std::wstring GetRdpResultPath() {
    return GetDataDirectory() + L"\\rdp-transfer.result";
}

static bool ReadSmallFile(const std::wstring& path, std::string& outContent) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) {
        return false;
    }
    std::ostringstream ss;
    ss << ifs.rdbuf();
    outContent = ss.str();
    return true;
}

bool ServiceHost::IsServiceRunning() {
    SC_HANDLE hSCM = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!hSCM) {
        return false;
    }
    bool running = false;
    SC_HANDLE hService = OpenServiceW(hSCM, ServiceName, SERVICE_QUERY_STATUS);
    if (hService) {
        SERVICE_STATUS status = {};
        if (QueryServiceStatus(hService, &status)) {
            running = status.dwCurrentState == SERVICE_RUNNING;
        }
        CloseServiceHandle(hService);
    }
    CloseServiceHandle(hSCM);
    return running;
}

void ServiceHost::ServiceWorkerLoop() {
    std::wstring exePath = GetExecutablePath();
    HANDLE hWorker = nullptr;
    DWORD currentSessionId = InvalidSessionId;
    DWORD pendingSessionId = InvalidSessionId;
    ULONGLONG pendingSinceMs = 0;

    while (s_running.load()) {
        ProcessRdpTransferRequest();

        DWORD activeSessionId = GetTargetSessionId(currentSessionId);
        if (activeSessionId == InvalidSessionId) {
            WaitForSingleObject(s_stopEvent, 500);
            continue;
        }

        bool needLaunch = false;
        if (!hWorker) {
            needLaunch = true;
        } else if (WaitForSingleObject(hWorker, 0) == WAIT_OBJECT_0) {
            CloseHandle(hWorker);
            hWorker = nullptr;
            needLaunch = true;
        } else if (activeSessionId != currentSessionId) {
            // Session transitions (RDP -> console) briefly look like "no active session"; only move the worker
            // (which ends the stream) once the new target has been stable for a few seconds.
            ULONGLONG nowMs = GetTickCount64();
            if (pendingSessionId != activeSessionId) {
                pendingSessionId = activeSessionId;
                pendingSinceMs = nowMs;
            } else if (nowMs - pendingSinceMs >= SessionSwitchDebounceMs) {
                TerminateProcess(hWorker, 0);
                CloseHandle(hWorker);
                hWorker = nullptr;
                needLaunch = true;
            }
        } else {
            pendingSessionId = InvalidSessionId;
        }

        if (needLaunch) {
            hWorker = LaunchWorkerInConsoleSession(activeSessionId, exePath);
            pendingSessionId = InvalidSessionId;
            if (hWorker) {
                currentSessionId = activeSessionId;
            } else {
                // Do not hammer CreateProcessAsUser when it keeps failing.
                WaitForSingleObject(s_stopEvent, 2000);
            }
        }

        HANDLE waitHandles[2] = { s_stopEvent, hWorker ? hWorker : s_stopEvent };
        DWORD count = hWorker ? 2 : 1;
        WaitForMultipleObjects(count, waitHandles, FALSE, 500);
    }

    if (hWorker) {
        TerminateProcess(hWorker, 0);
        CloseHandle(hWorker);
    }
}

// Runs inside the SYSTEM service: executes a transfer requested by an unprivileged helper.
void ServiceHost::ProcessRdpTransferRequest() {
    std::wstring requestPath = GetRdpRequestPath();
    WIN32_FILE_ATTRIBUTE_DATA info = {};
    if (!GetFileAttributesExW(requestPath.c_str(), GetFileExInfoStandard, &info)) {
        return;
    }

    std::string content;
    bool readOk = ReadSmallFile(requestPath, content);
    DeleteFileW(requestPath.c_str());
    if (!readOk) {
        return;
    }

    FILETIME nowFt = {};
    GetSystemTimeAsFileTime(&nowFt);
    ULARGE_INTEGER nowUl = {};
    nowUl.LowPart = nowFt.dwLowDateTime;
    nowUl.HighPart = nowFt.dwHighDateTime;
    ULARGE_INTEGER writeUl = {};
    writeUl.LowPart = info.ftLastWriteTime.dwLowDateTime;
    writeUl.HighPart = info.ftLastWriteTime.dwHighDateTime;
    ULONGLONG ageMs = nowUl.QuadPart > writeUl.QuadPart ? (nowUl.QuadPart - writeUl.QuadPart) / 10000ULL : 0;
    if (ageMs > RdpRequestMaxAgeMs) {
        return;
    }

    // Request format: "<nonce>\n<requestingSessionId>\n"
    std::istringstream in(content);
    std::string nonce;
    std::string sessionText;
    std::getline(in, nonce);
    std::getline(in, sessionText);
    if (!nonce.empty() && nonce.back() == '\r') nonce.pop_back();
    if (nonce.empty() || nonce.size() > 64) {
        return;
    }
    DWORD requestedSession = InvalidSessionId;
    try {
        requestedSession = static_cast<DWORD>(std::stoul(sessionText));
    } catch (...) {}

    std::string message;
    bool ok = DisconnectRdpToConsole(message, requestedSession);

    std::ofstream out(GetRdpResultPath(), std::ios::trunc | std::ios::binary);
    if (out.is_open()) {
        out << nonce << "\n" << (ok ? "ok" : "fail") << "\n" << message << "\n";
    }
}

bool ServiceHost::RequestRdpTransfer(std::string& outMessage) {
    DWORD ownSession = InvalidSessionId;
    ProcessIdToSessionId(GetCurrentProcessId(), &ownSession);

    if (IsDataDirectoryOverridden() || !IsServiceRunning()) {
        return DisconnectRdpToConsole(outMessage, ownSession);
    }

    std::string nonce = std::to_string(GetTickCount64()) + "-" + std::to_string(GetCurrentProcessId());
    {
        std::ofstream out(GetRdpRequestPath(), std::ios::trunc | std::ios::binary);
        if (!out.is_open()) {
            outMessage = "Could not write the RDP transfer request file.";
            return false;
        }
        out << nonce << "\n" << ownSession << "\n";
    }

    for (int attempt = 0; attempt < 50; ++attempt) {
        Sleep(200);
        std::string result;
        if (!ReadSmallFile(GetRdpResultPath(), result)) {
            continue;
        }
        std::istringstream in(result);
        std::string resultNonce;
        std::string status;
        std::string message;
        std::getline(in, resultNonce);
        std::getline(in, status);
        std::getline(in, message);
        if (resultNonce != nonce) {
            continue;
        }
        outMessage = message;
        return status == "ok";
    }

    DeleteFileW(GetRdpRequestPath().c_str());
    outMessage = "LanCamRemoteService did not answer the RDP transfer request within 10 seconds.";
    return false;
}

bool ServiceHost::DisconnectRdpToConsole(std::string& outMessage, DWORD preferredSessionId) {
    PWTS_SESSION_INFOW sessions = nullptr;
    DWORD count = 0;
    if (!WTSEnumerateSessionsW(WTS_CURRENT_SERVER_HANDLE, 0, 1, &sessions, &count)) {
        outMessage = "Failed to enumerate Windows Terminal Sessions.";
        return false;
    }

    DWORD rdpSessionId = InvalidSessionId;
    for (DWORD i = 0; i < count; ++i) {
        if (sessions[i].State == WTSActive && sessions[i].pWinStationName) {
            std::wstring name(sessions[i].pWinStationName);
            if (name.rfind(L"RDP-Tcp", 0) == 0) {
                if (sessions[i].SessionId == preferredSessionId) {
                    rdpSessionId = sessions[i].SessionId;
                    break;
                }
                if (rdpSessionId == InvalidSessionId) {
                    rdpSessionId = sessions[i].SessionId;
                }
            }
        }
    }
    WTSFreeMemory(sessions);

    if (rdpSessionId == InvalidSessionId) {
        outMessage = "No active RDP session found.";
        return false;
    }

    wchar_t sysDir[MAX_PATH] = {0};
    GetSystemDirectoryW(sysDir, MAX_PATH);
    std::wstring tsconPath = std::wstring(sysDir) + L"\\tscon.exe";
    std::wstring cmdLine = L"\"" + tsconPath + L"\" " + std::to_wstring(rdpSessionId) + L" /dest:console";

    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi = {};

    if (!CreateProcessW(nullptr, const_cast<LPWSTR>(cmdLine.c_str()), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        outMessage = "Failed to launch tscon.exe (error " + std::to_string(GetLastError()) + ").";
        return false;
    }

    WaitForSingleObject(pi.hProcess, 5000);
    DWORD exitCode = 1;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    if (exitCode != 0) {
        outMessage = "tscon.exe exited with code " + std::to_string(exitCode) + " (requires SYSTEM; install the LAN Camera service).";
        return false;
    }

    outMessage = "Transferred RDP session " + std::to_string(rdpSessionId) + " to console.";
    return true;
}

} // namespace RemoteControl
