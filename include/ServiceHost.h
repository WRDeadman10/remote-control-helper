#pragma once

#include <windows.h>
#include <string>
#include <atomic>
#include <cstdint>

namespace RemoteControl {

class ServiceHost {
public:
    static constexpr const wchar_t* ServiceName = L"LanCamRemoteService";
    static constexpr const wchar_t* ServiceDisplayName = L"LAN Camera Remote Control & Screen Service";

    static bool InstallService();
    static bool UninstallService();
    static int RunService();

    // Moves an active RDP session to the physical console (tscon <id> /dest:console) so the desktop keeps rendering
    // on the console (virtual) display after the RDP client disconnects. Needs SYSTEM; preferredSessionId selects
    // the caller's own session (0xFFFFFFFF = first active RDP session).
    static bool DisconnectRdpToConsole(std::string& outMessage, DWORD preferredSessionId = 0xFFFFFFFF);

    // Called by the unprivileged helper: forwards the transfer to LanCamRemoteService (runs as SYSTEM) through the
    // broker files in the data directory and waits for the real result. Falls back to a direct attempt when the
    // service is not running.
    static bool RequestRdpTransfer(std::string& outMessage);

private:
    static VOID WINAPI ServiceMain(DWORD argc, LPWSTR* argv);
    static VOID WINAPI ServiceCtrlHandler(DWORD ctrlCode);
    static void ReportServiceStatus(DWORD currentState, DWORD win32ExitCode, DWORD waitHint);
    static void ServiceWorkerLoop();
    static void ProcessRdpTransferRequest();
    static bool IsServiceRunning();
    static HANDLE LaunchWorkerInConsoleSession(DWORD sessionId, const std::wstring& exePath);
    static std::wstring GetExecutablePath();

    static SERVICE_STATUS s_serviceStatus;
    static SERVICE_STATUS_HANDLE s_statusHandle;
    static HANDLE s_stopEvent;
    static std::atomic<bool> s_running;
};

} // namespace RemoteControl
