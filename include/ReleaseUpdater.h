#pragma once

// Installs a newer release of this program from its GitHub repository. Used by processes that run as SYSTEM.
// The same file is in the remote-control-helper and the DirectShow (vcam) repository; change both together.
//
// What is trusted: the repository compiled into the program, reached over HTTPS with a checked certificate. Whoever can
// publish a release there can run code on every PC that updates itself. When the running program is signed, the
// installer must carry a valid signature of the same publisher as well.

#include <windows.h>
#include <winhttp.h>
#include <softpub.h>
#include <wintrust.h>
#include <wincrypt.h>
#include <algorithm>
#include <cstdint>
#include <cwctype>
#include <string>
#include <vector>

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "wintrust.lib")
#pragma comment(lib, "crypt32.lib")
#pragma comment(lib, "version.lib")
#pragma comment(lib, "advapi32.lib")

namespace ReleaseUpdate {

// ---------------------------------------------------------------- versions

struct Version {
    unsigned parts[3] = {0, 0, 0};
    bool isValid = false;
};

// Accepts "1.0.48" and "v1.0.48", nothing else: the text becomes part of an address and a file name.
inline Version ParseVersion(std::wstring text) {
    Version version;
    if (!text.empty() && (text[0] == L'v' || text[0] == L'V')) {
        text.erase(0, 1);
    }
    size_t position = 0;
    for (int part = 0; part < 3; ++part) {
        const size_t start = position;
        while (position < text.size() && text[position] >= L'0' && text[position] <= L'9') {
            version.parts[part] = version.parts[part] * 10 + static_cast<unsigned>(text[position] - L'0');
            ++position;
        }
        if (position == start || position - start > 6) {
            return Version();
        }
        if (part < 2) {
            if (position >= text.size() || text[position] != L'.') {
                return Version();
            }
            ++position;
        }
    }
    version.isValid = position == text.size();
    return version.isValid ? version : Version();
}

inline bool IsNewer(const Version& candidate, const Version& installed) {
    if (!candidate.isValid || !installed.isValid) {
        return false;
    }
    return std::lexicographical_compare(installed.parts, installed.parts + 3, candidate.parts, candidate.parts + 3);
}

// "https://github.com/<repository>/releases/tag/1.0.48" -> "1.0.48", or empty for any other address.
inline std::wstring TagFromLocation(const std::wstring& location, const std::wstring& tagPrefix) {
    if (location.compare(0, tagPrefix.size(), tagPrefix) != 0) {
        return L"";
    }
    const std::wstring tag = location.substr(tagPrefix.size());
    return ParseVersion(tag).isValid ? tag : L"";
}

// ---------------------------------------------------------------- settings of a program

struct Source {
    std::wstring repository;     // "owner/name"
    std::wstring assetName;      // file of the release; {version} is replaced
    std::wstring productName;    // must be the product name inside the installer
    std::wstring currentVersion; // version of the running program
    std::wstring registryKey;    // under HKLM: AutoUpdate = 0 switches updates off; the last attempt is kept here
    std::wstring workDirectory;  // only administrators may write here
    std::wstring installerArguments;
    std::wstring host = L"github.com";
    INTERNET_PORT port = INTERNET_DEFAULT_HTTPS_PORT;
    bool isSecure = true;        // false only in tests against a server on this PC
};

enum class Result { UpToDate, SwitchedOff, Unreachable, Refused, TriedRecently, InUse, InstallerStarted };

inline const wchar_t* Describe(Result result) {
    switch (result) {
        case Result::UpToDate: return L"up to date";
        case Result::SwitchedOff: return L"switched off";
        case Result::Unreachable: return L"the release could not be read";
        case Result::Refused: return L"the downloaded installer was refused";
        case Result::TriedRecently: return L"this release was tried a short while ago";
        case Result::InUse: return L"postponed, because it is in use";
        case Result::InstallerStarted: return L"the installer was started";
    }
    return L"";
}

// ---------------------------------------------------------------- HTTP

class InternetHandle {
public:
    explicit InternetHandle(HINTERNET handle = nullptr) : m_handle(handle) {}
    ~InternetHandle() {
        if (m_handle) {
            WinHttpCloseHandle(m_handle);
        }
    }
    InternetHandle(const InternetHandle&) = delete;
    InternetHandle& operator=(const InternetHandle&) = delete;
    HINTERNET Get() const { return m_handle; }

private:
    HINTERNET m_handle;
};

inline bool QueryNumber(HINTERNET request, DWORD header, DWORD& value) {
    DWORD size = sizeof(value);
    return WinHttpQueryHeaders(request, header | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &value, &size,
                               WINHTTP_NO_HEADER_INDEX) != FALSE;
}

inline HINTERNET OpenSession() {
    HINTERNET session = WinHttpOpen(L"lan-camera-updater", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                                    WINHTTP_NO_PROXY_BYPASS, 0);
    if (session) {
        WinHttpSetTimeouts(session, 10000, 10000, 15000, 30000);
    }
    return session;
}

// Asks the address of the latest release. It answers with a redirect to the tag, which needs no API and has no rate limit.
inline std::wstring FetchLatestTag(const Source& source) {
    const InternetHandle session(OpenSession());
    const InternetHandle connection(session.Get() ? WinHttpConnect(session.Get(), source.host.c_str(), source.port, 0) : nullptr);
    const std::wstring path = L"/" + source.repository + L"/releases/latest";
    const InternetHandle request(connection.Get() ? WinHttpOpenRequest(connection.Get(), L"HEAD", path.c_str(), nullptr,
        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, source.isSecure ? WINHTTP_FLAG_SECURE : 0) : nullptr);
    if (!request.Get()) {
        return L"";
    }
    DWORD noRedirects = WINHTTP_DISABLE_REDIRECTS;
    WinHttpSetOption(request.Get(), WINHTTP_OPTION_DISABLE_FEATURE, &noRedirects, sizeof(noRedirects));
    DWORD status = 0;
    if (!WinHttpSendRequest(request.Get(), WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(request.Get(), nullptr) || !QueryNumber(request.Get(), WINHTTP_QUERY_STATUS_CODE, status) ||
        status != HTTP_STATUS_REDIRECT) {
        return L"";
    }
    wchar_t location[1024] = {0};
    DWORD size = sizeof(location) - sizeof(wchar_t);
    if (!WinHttpQueryHeaders(request.Get(), WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX, location, &size,
                             WINHTTP_NO_HEADER_INDEX)) {
        return L"";
    }
    const std::wstring origin = source.isSecure ? L"https://" + source.host
                                                : L"http://" + source.host + L":" + std::to_wstring(source.port);
    return TagFromLocation(location, origin + L"/" + source.repository + L"/releases/tag/");
}

// Downloads into a file that did not exist before. WinHTTP follows the redirect to GitHub's file server, but never from
// https to http. Returns false unless the whole file arrived.
inline bool DownloadAsset(const Source& source, const std::wstring& tag, const std::wstring& assetName, const std::wstring& target) {
    static constexpr DWORD MaxInstallerBytes = 200 * 1024 * 1024;
    const InternetHandle session(OpenSession());
    const InternetHandle connection(session.Get() ? WinHttpConnect(session.Get(), source.host.c_str(), source.port, 0) : nullptr);
    const std::wstring path = L"/" + source.repository + L"/releases/download/" + tag + L"/" + assetName;
    const InternetHandle request(connection.Get() ? WinHttpOpenRequest(connection.Get(), L"GET", path.c_str(), nullptr,
        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, source.isSecure ? WINHTTP_FLAG_SECURE : 0) : nullptr);
    DWORD status = 0;
    DWORD expectedSize = 0;
    if (!request.Get() || !WinHttpSendRequest(request.Get(), WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(request.Get(), nullptr) || !QueryNumber(request.Get(), WINHTTP_QUERY_STATUS_CODE, status) ||
        status != HTTP_STATUS_OK || !QueryNumber(request.Get(), WINHTTP_QUERY_CONTENT_LENGTH, expectedSize) ||
        expectedSize == 0 || expectedSize > MaxInstallerBytes) {
        return false;
    }

    DeleteFileW(target.c_str());
    HANDLE file = CreateFileW(target.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    std::vector<BYTE> buffer(64 * 1024);
    DWORD received = 0;
    bool isComplete = true;
    while (isComplete) {
        DWORD count = 0;
        DWORD written = 0;
        if (!WinHttpReadData(request.Get(), buffer.data(), static_cast<DWORD>(buffer.size()), &count)) {
            isComplete = false;
        } else if (count == 0) {
            break;
        } else if (count > expectedSize - received || !WriteFile(file, buffer.data(), count, &written, nullptr) || written != count) {
            isComplete = false;
        } else {
            received += count;
        }
    }
    CloseHandle(file);
    if (!isComplete || received != expectedSize) {
        DeleteFileW(target.c_str());
        return false;
    }
    return true;
}

// ---------------------------------------------------------------- checks of the downloaded file

inline std::wstring ReadVersionText(const std::wstring& path, const wchar_t* name) {
    DWORD unused = 0;
    const DWORD size = GetFileVersionInfoSizeW(path.c_str(), &unused);
    std::vector<BYTE> data(size);
    if (size == 0 || !GetFileVersionInfoW(path.c_str(), 0, size, data.data())) {
        return L"";
    }
    struct Translation {
        WORD language;
        WORD codePage;
    };
    Translation* translation = nullptr;
    UINT length = 0;
    if (!VerQueryValueW(data.data(), L"\\VarFileInfo\\Translation", reinterpret_cast<void**>(&translation), &length) ||
        length < sizeof(Translation)) {
        return L"";
    }
    wchar_t block[80];
    swprintf_s(block, L"\\StringFileInfo\\%04x%04x\\%s", translation->language, translation->codePage, name);
    wchar_t* value = nullptr;
    if (!VerQueryValueW(data.data(), block, reinterpret_cast<void**>(&value), &length) || !value) {
        return L"";
    }
    std::wstring text(value);
    while (!text.empty() && std::iswspace(text.back())) {
        text.pop_back(); // Inno Setup fills the field with spaces
    }
    return text;
}

// Name of the publisher whose valid signature the file carries, or empty.
inline std::wstring GetTrustedPublisher(const std::wstring& path) {
    WINTRUST_FILE_INFO file = {};
    file.cbStruct = sizeof(file);
    file.pcwszFilePath = path.c_str();
    WINTRUST_DATA data = {};
    data.cbStruct = sizeof(data);
    data.dwUIChoice = WTD_UI_NONE;
    data.fdwRevocationChecks = WTD_REVOKE_WHOLECHAIN;
    data.dwUnionChoice = WTD_CHOICE_FILE;
    data.pFile = &file;
    data.dwStateAction = WTD_STATEACTION_VERIFY;
    GUID policy = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    const LONG verdict = WinVerifyTrust(static_cast<HWND>(INVALID_HANDLE_VALUE), &policy, &data);

    std::wstring publisher;
    if (verdict == ERROR_SUCCESS) {
        CRYPT_PROVIDER_DATA* provider = WTHelperProvDataFromStateData(data.hWVTStateData);
        CRYPT_PROVIDER_SGNR* signer = provider ? WTHelperGetProvSignerFromChain(provider, 0, FALSE, 0) : nullptr;
        CRYPT_PROVIDER_CERT* certificate = signer ? WTHelperGetProvCertFromChain(signer, 0) : nullptr;
        if (certificate) {
            wchar_t name[512] = {0};
            CertGetNameStringW(certificate->pCert, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, nullptr, name, 512);
            publisher = name;
        }
    }
    data.dwStateAction = WTD_STATEACTION_CLOSE;
    WinVerifyTrust(static_cast<HWND>(INVALID_HANDLE_VALUE), &policy, &data);
    return publisher;
}

// The version inside the installer decides, not the name of the release: a release that by mistake contains an old
// installer would otherwise be installed again and again.
inline bool IsAcceptableInstaller(const Source& source, const std::wstring& path, const std::wstring& ownPublisher) {
    if (ReadVersionText(path, L"ProductName") != source.productName ||
        !IsNewer(ParseVersion(ReadVersionText(path, L"ProductVersion")), ParseVersion(source.currentVersion))) {
        return false;
    }
    return ownPublisher.empty() || GetTrustedPublisher(path) == ownPublisher;
}

// ---------------------------------------------------------------- state in the registry

inline bool ReadRegistryNumber(const std::wstring& key, const wchar_t* name, DWORD& value) {
    DWORD size = sizeof(value);
    return RegGetValueW(HKEY_LOCAL_MACHINE, key.c_str(), name, RRF_RT_REG_DWORD | RRF_SUBKEY_WOW6464KEY, nullptr, &value, &size) == ERROR_SUCCESS;
}

inline ULONGLONG NowMinutes() {
    FILETIME time = {};
    GetSystemTimeAsFileTime(&time);
    return ((static_cast<ULONGLONG>(time.dwHighDateTime) << 32) | time.dwLowDateTime) / 600000000ULL;
}

// One attempt per release and day, so an installer that fails is not started at every check.
inline bool WasTriedRecently(const Source& source, const std::wstring& tag) {
    static constexpr DWORD RetryAfterMinutes = 24 * 60;
    wchar_t lastTag[64] = {0};
    DWORD size = sizeof(lastTag);
    DWORD lastMinutes = 0;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, source.registryKey.c_str(), L"UpdateTriedVersion", RRF_RT_REG_SZ | RRF_SUBKEY_WOW6464KEY,
                     nullptr, lastTag, &size) != ERROR_SUCCESS || tag != lastTag ||
        !ReadRegistryNumber(source.registryKey, L"UpdateTriedMinutes", lastMinutes)) {
        return false;
    }
    const DWORD now = static_cast<DWORD>(NowMinutes());
    return now >= lastMinutes && now - lastMinutes < RetryAfterMinutes;
}

inline void RememberAttempt(const Source& source, const std::wstring& tag) {
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, source.registryKey.c_str(), 0, nullptr, 0, KEY_SET_VALUE | KEY_WOW64_64KEY, nullptr,
                        &key, nullptr) != ERROR_SUCCESS) {
        return;
    }
    const DWORD now = static_cast<DWORD>(NowMinutes());
    RegSetValueExW(key, L"UpdateTriedVersion", 0, REG_SZ, reinterpret_cast<const BYTE*>(tag.c_str()),
                   static_cast<DWORD>((tag.size() + 1) * sizeof(wchar_t)));
    RegSetValueExW(key, L"UpdateTriedMinutes", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&now), sizeof(now));
    RegCloseKey(key);
}

// ---------------------------------------------------------------- the update

inline std::wstring GetInstallerPath(const Source& source) {
    return source.workDirectory + L"\\update-setup.exe";
}

// update.log next to the installer: readable for everybody, writable for administrators only.
inline void WriteLog(const Source& source, const std::wstring& text) {
    static constexpr DWORD MaxLogBytes = 256 * 1024;
    CreateDirectoryW(source.workDirectory.c_str(), nullptr);
    HANDLE file = CreateFileW((source.workDirectory + L"\\update.log").c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, OPEN_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return;
    }
    SYSTEMTIME time = {};
    GetLocalTime(&time);
    wchar_t line[600];
    const int length = _snwprintf_s(line, _TRUNCATE, L"%04d-%02d-%02d %02d:%02d:%02d %s (installed: %s)\r\n", time.wYear, time.wMonth,
                                    time.wDay, time.wHour, time.wMinute, time.wSecond, text.c_str(), source.currentVersion.c_str());
    if (length > 0 && GetFileSize(file, nullptr) < MaxLogBytes) {
        char utf8[1800];
        const int size = WideCharToMultiByte(CP_UTF8, 0, line, length, utf8, sizeof(utf8), nullptr, nullptr);
        DWORD written = 0;
        WriteFile(file, utf8, static_cast<DWORD>(size), &written, nullptr);
    }
    CloseHandle(file);
}

inline bool StartInstaller(const std::wstring& path, const std::wstring& arguments) {
    std::wstring commandLine = L"\"" + path + L"\" " + arguments;
    STARTUPINFOW startup = {};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process = {};
    if (!CreateProcessW(path.c_str(), &commandLine[0], nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process)) {
        return false;
    }
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return true;
}

// Looks for a newer release and starts its installer without any window. The installer replaces the running program.
// waitUntilUnused is called last, because the download can take a while; when it returns false, the update is postponed.
template <typename WaitUntilUnused>
Result Run(const Source& source, WaitUntilUnused waitUntilUnused) {
    DWORD isSwitchedOn = 1;
    if ((ReadRegistryNumber(source.registryKey, L"AutoUpdate", isSwitchedOn) && isSwitchedOn == 0) ||
        !ParseVersion(source.currentVersion).isValid || source.currentVersion == L"0.0.0") {
        return Result::SwitchedOff; // 0.0.0 is a build without a version, made by a developer
    }
    const std::wstring tag = FetchLatestTag(source);
    if (tag.empty()) {
        return Result::Unreachable;
    }
    if (!IsNewer(ParseVersion(tag), ParseVersion(source.currentVersion))) {
        return Result::UpToDate;
    }
    if (WasTriedRecently(source, tag)) {
        return Result::TriedRecently;
    }

    std::wstring assetName = source.assetName;
    const std::wstring placeholder = L"{version}";
    const size_t position = assetName.find(placeholder);
    if (position != std::wstring::npos) {
        assetName.replace(position, placeholder.size(), tag[0] == L'v' || tag[0] == L'V' ? tag.substr(1) : tag);
    }
    CreateDirectoryW(source.workDirectory.c_str(), nullptr);
    const std::wstring installer = GetInstallerPath(source);
    if (!DownloadAsset(source, tag, assetName, installer)) {
        return Result::Unreachable;
    }

    wchar_t ownPath[MAX_PATH] = {0};
    GetModuleFileNameW(nullptr, ownPath, MAX_PATH);
    if (!IsAcceptableInstaller(source, installer, GetTrustedPublisher(ownPath))) {
        DeleteFileW(installer.c_str());
        RememberAttempt(source, tag);
        return Result::Refused;
    }
    if (!waitUntilUnused()) {
        return Result::InUse;
    }
    RememberAttempt(source, tag);
    return StartInstaller(installer, source.installerArguments) ? Result::InstallerStarted : Result::Refused;
}

} // namespace ReleaseUpdate
