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
    // isExact: only that session, never another user's.
    static bool DisconnectRdpToConsole(std::string& outMessage, DWORD preferredSessionId = 0xFFFFFFFF, bool isExact = false);

    // Called by the unprivileged helper: forwards the transfer to LanCamRemoteService (runs as SYSTEM) through the
    // broker files in the data directory and waits for the real result. Falls back to a direct attempt when the
    // service is not running.
    static bool RequestRdpTransfer(std::string& outMessage);

    static bool IsServiceRunning();

    // Called by the unprivileged helper when it starts: the service looks for a new release (at most every 10 minutes).
    static void RequestUpdateCheck();

    // May the SYSTEM worker stream this PC to, and accept input from, that server? The saved stream can be written by any
    // program of the user, and the worker can confirm administrator prompts, so the person at the PC decides once per
    // server. The dialog belongs to SYSTEM, which ordinary programs cannot click, and the answer is stored where they
    // cannot write. Returns false until there is a "yes".
    static bool IsServerApproved(const std::string& serverOrigin);

private:
    static VOID WINAPI ServiceMain(DWORD argc, LPWSTR* argv);
    static VOID WINAPI ServiceCtrlHandler(DWORD ctrlCode);
    static void ReportServiceStatus(DWORD currentState, DWORD win32ExitCode, DWORD waitHint);
    static void ServiceWorkerLoop();
    static void ProcessRdpTransferRequest();
    static void KeepStreamedScreenOn(DWORD workerSessionId);
    static bool MoveSessionToConsole(DWORD sessionId, std::string& outMessage);
    static void PrepareDataDirectory();
    static void UpdateLoop();
    static bool LaunchHelperForUser(DWORD sessionId, const std::wstring& exePath);
    static HANDLE LaunchWorkerInConsoleSession(DWORD sessionId, const std::wstring& exePath);
    static std::wstring GetExecutablePath();

    static SERVICE_STATUS s_serviceStatus;
    static SERVICE_STATUS_HANDLE s_statusHandle;
    static HANDLE s_stopEvent;
    static HANDLE s_updateEvent;
    static std::atomic<bool> s_running;
};

} // namespace RemoteControl
