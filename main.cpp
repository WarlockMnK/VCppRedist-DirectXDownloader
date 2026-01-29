#define UNICODE
#define _UNICODE

#include <windows.h>
#include <winhttp.h>
#include <sddl.h>
#include <string>
#include <vector>
#include <iostream>
#include <sstream>
#include <iomanip>
#include <algorithm>

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "version.lib")
#pragma comment(lib, "shell32.lib")

static std::wstring ToLower(std::wstring s) {
    std::transform(s.begin(), s.end(), s.begin(), [](wchar_t c) { return (wchar_t)towlower(c); });
    return s;
}

static void PrintProgressBar(double fraction01) {
    if (fraction01 < 0) fraction01 = 0;
    if (fraction01 > 1) fraction01 = 1;
    const int width = 20;
    int filled = (int)(fraction01 * width + 0.5);
    if (filled > width) filled = width;

    std::wcout << L"\r[";
    for (int i = 0; i < filled; i++) std::wcout << L"=";
    for (int i = filled; i < width; i++) std::wcout << L" ";
    std::wcout << L"] " << std::setw(3) << (int)(fraction01 * 100 + 0.5) << L"%   " << std::flush;
}

static bool EnsureDirExists(const std::wstring& dir) {
    if (dir.empty()) return false;
    DWORD attr = GetFileAttributesW(dir.c_str());
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) return true;
    return CreateDirectoryW(dir.c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS;
}

static std::wstring JoinPath(const std::wstring& a, const std::wstring& b) {
    if (a.empty()) return b;
    if (a.back() == L'\\' || a.back() == L'/') return a + b;
    return a + L"\\" + b;
}

static bool IsProgramInstalled_DisplayNameContains(const std::wstring& needle) {
    const std::wstring needleL = ToLower(needle);

    struct RootView { HKEY root; REGSAM view; };
    const RootView views[] = {
        { HKEY_LOCAL_MACHINE, KEY_WOW64_64KEY },
        { HKEY_LOCAL_MACHINE, KEY_WOW64_32KEY }
    };

    const wchar_t* uninstallPath = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall";

    for (auto& rv : views) {
        HKEY hUninstall = nullptr;
        if (RegOpenKeyExW(rv.root, uninstallPath, 0, KEY_READ | rv.view, &hUninstall) != ERROR_SUCCESS)
            continue;

        DWORD index = 0;
        wchar_t subKeyName[256];
        DWORD subKeyLen = 256;

        while (true) {
            subKeyLen = 256;
            LONG r = RegEnumKeyExW(hUninstall, index++, subKeyName, &subKeyLen, nullptr, nullptr, nullptr, nullptr);
            if (r != ERROR_SUCCESS) break;

            HKEY hApp = nullptr;
            if (RegOpenKeyExW(hUninstall, subKeyName, 0, KEY_READ | rv.view, &hApp) == ERROR_SUCCESS) {
                wchar_t displayName[512];
                DWORD type = 0, size = sizeof(displayName);
                if (RegQueryValueExW(hApp, L"DisplayName", nullptr, &type, (LPBYTE)displayName, &size) == ERROR_SUCCESS
                    && (type == REG_SZ || type == REG_EXPAND_SZ)) {
                    std::wstring dn = ToLower(displayName);
                    if (dn.find(needleL) != std::wstring::npos) {
                        RegCloseKey(hApp);
                        RegCloseKey(hUninstall);
                        return true;
                    }
                }
                RegCloseKey(hApp);
            }
        }
        RegCloseKey(hUninstall);
    }

    return false;
}

static bool IsVCRuntimeV14Installed_Arch(const std::wstring& arch) {
    const std::wstring path = L"SOFTWARE\\Microsoft\\VisualStudio\\14.0\\VC\\Runtimes\\" + arch;

    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, path.c_str(), 0, KEY_READ | KEY_WOW64_64KEY, &hKey) != ERROR_SUCCESS)
        return false;

    DWORD installed = 0, type = 0, size = sizeof(installed);
    bool ok = (RegQueryValueExW(hKey, L"Installed", nullptr, &type, (LPBYTE)&installed, &size) == ERROR_SUCCESS
        && type == REG_DWORD && installed == 1);

    RegCloseKey(hKey);
    return ok;
}

struct ParsedUrl {
    std::wstring scheme;
    std::wstring host;
    std::wstring pathAndQuery;
    INTERNET_PORT port = 0;
    bool https = true;
};

static bool ParseUrl(const std::wstring& url, ParsedUrl& out) {
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);

    wchar_t host[256]; wchar_t path[2048]; wchar_t scheme[16];
    uc.lpszHostName = host; uc.dwHostNameLength = _countof(host);
    uc.lpszUrlPath = path;  uc.dwUrlPathLength = _countof(path);
    uc.lpszScheme = scheme; uc.dwSchemeLength = _countof(scheme);

    if (!WinHttpCrackUrl(url.c_str(), (DWORD)url.size(), 0, &uc))
        return false;

    out.scheme.assign(uc.lpszScheme, uc.dwSchemeLength);
    out.host.assign(uc.lpszHostName, uc.dwHostNameLength);
    out.pathAndQuery.assign(uc.lpszUrlPath, uc.dwUrlPathLength);

    if (uc.lpszExtraInfo && uc.dwExtraInfoLength > 0) {
        out.pathAndQuery.append(uc.lpszExtraInfo, uc.dwExtraInfoLength);
    }

    out.port = uc.nPort;
    out.https = (uc.nScheme == INTERNET_SCHEME_HTTPS);
    return true;
}

static bool HttpGetToString(const std::wstring& url, std::wstring& outBody) {
    ParsedUrl p;
    if (!ParseUrl(url, p)) return false;

    HINTERNET hSession = WinHttpOpen(L"RedistDownloader/1.0",
        WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) return false;

    HINTERNET hConnect = WinHttpConnect(hSession, p.host.c_str(), p.port, 0);
    if (!hConnect) { WinHttpCloseHandle(hSession); return false; }

    DWORD flags = p.https ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET hRequest = WinHttpOpenRequest(hConnect, L"GET", p.pathAndQuery.c_str(),
        nullptr, WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!hRequest) { WinHttpCloseHandle(hConnect); WinHttpCloseHandle(hSession); return false; }

    BOOL b = WinHttpSendRequest(hRequest,
        WINHTTP_NO_ADDITIONAL_HEADERS, 0,
        WINHTTP_NO_REQUEST_DATA, 0,
        0, 0);
    if (b) b = WinHttpReceiveResponse(hRequest, nullptr);
    if (!b) {
        WinHttpCloseHandle(hRequest); WinHttpCloseHandle(hConnect); WinHttpCloseHandle(hSession);
        return false;
    }

    std::wstring body;
    for (;;) {
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(hRequest, &avail) || avail == 0) break;

        std::vector<char> buf(avail + 1);
        DWORD read = 0;
        if (!WinHttpReadData(hRequest, buf.data(), avail, &read) || read == 0) break;

        int wlen = MultiByteToWideChar(CP_UTF8, 0, buf.data(), read, nullptr, 0);
        if (wlen <= 0) wlen = MultiByteToWideChar(CP_ACP, 0, buf.data(), read, nullptr, 0);
        if (wlen > 0) {
            std::wstring chunk((size_t)wlen, L'\0');
            MultiByteToWideChar((wlen > 0 ? CP_UTF8 : CP_ACP), 0, buf.data(), read, chunk.data(), wlen);
            body += chunk;
        }
    }

    WinHttpCloseHandle(hRequest);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);

    outBody = body;
    return true;
}

static bool DownloadFileWinHttp(const std::wstring& url, const std::wstring& outFile,
    void(*onProgress)(double)) {
    ParsedUrl p;
    if (!ParseUrl(url, p)) return false;

    HINTERNET hSession = WinHttpOpen(L"RedistDownloader/1.0",
        WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) return false;

    HINTERNET hConnect = WinHttpConnect(hSession, p.host.c_str(), p.port, 0);
    if (!hConnect) { WinHttpCloseHandle(hSession); return false; }

    DWORD flags = p.https ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET hRequest = WinHttpOpenRequest(hConnect, L"GET", p.pathAndQuery.c_str(),
        nullptr, WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!hRequest) { WinHttpCloseHandle(hConnect); WinHttpCloseHandle(hSession); return false; }

    BOOL b = WinHttpSendRequest(hRequest,
        WINHTTP_NO_ADDITIONAL_HEADERS, 0,
        WINHTTP_NO_REQUEST_DATA, 0,
        0, 0);
    if (b) b = WinHttpReceiveResponse(hRequest, nullptr);
    if (!b) {
        WinHttpCloseHandle(hRequest); WinHttpCloseHandle(hConnect); WinHttpCloseHandle(hSession);
        return false;
    }

    ULONGLONG contentLen = 0;
    {
        wchar_t cl[64]; DWORD clSize = sizeof(cl); DWORD idx = 0;
        if (WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX,
            cl, &clSize, &idx)) {
            contentLen = _wtoi64(cl);
        }
    }

    HANDLE hFile = CreateFileW(outFile.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        WinHttpCloseHandle(hRequest); WinHttpCloseHandle(hConnect); WinHttpCloseHandle(hSession);
        return false;
    }

    ULONGLONG downloaded = 0;
    const DWORD kChunk = 1 << 15;

    for (;;) {
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(hRequest, &avail)) { CloseHandle(hFile); return false; }
        if (avail == 0) break;

        DWORD toRead = std::min<DWORD>(avail, kChunk);
        std::vector<BYTE> buf(toRead);
        DWORD read = 0;
        if (!WinHttpReadData(hRequest, buf.data(), toRead, &read) || read == 0) break;

        DWORD written = 0;
        if (!WriteFile(hFile, buf.data(), read, &written, nullptr) || written != read) {
            CloseHandle(hFile);
            WinHttpCloseHandle(hRequest); WinHttpCloseHandle(hConnect); WinHttpCloseHandle(hSession);
            return false;
        }

        downloaded += read;
        if (contentLen > 0 && onProgress) {
            onProgress((double)downloaded / (double)contentLen);
        }
    }

    if (onProgress) onProgress(1.0);

    CloseHandle(hFile);
    WinHttpCloseHandle(hRequest);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    return true;
}

static bool ResolveDownloadCenterFileUrl(int id, const std::wstring& fileName, std::wstring& outUrl) {

    std::wstringstream ss;
    ss << L"https://www.microsoft.com/en-us/download/confirmation.aspx?id=" << id;

    std::wstring html;
    if (!HttpGetToString(ss.str(), html))
        return false;

    std::wstring htmlL = ToLower(html);
    std::wstring fnL = ToLower(fileName);

    size_t pos = htmlL.find(fnL);
    if (pos == std::wstring::npos) return false;

    size_t start = htmlL.rfind(L"https://", pos);
    if (start == std::wstring::npos) return false;

    size_t end = html.find(L"\"", start);
    if (end == std::wstring::npos) end = html.find(L"'", start);
    if (end == std::wstring::npos) return false;

    outUrl = html.substr(start, end - start);
    return true;
}

static bool RunInstaller(const std::wstring& exePath, const std::wstring& args) {
    std::wstring cmd = L"\"" + exePath + L"\" " + args;

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi))
        return false;

    WaitForSingleObject(pi.hProcess, INFINITE);

    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    return (code == 0 || code == 3010);
}

enum class DetectKind {
    V14RuntimeKey,

    DisplayNameContains

};

struct Package {
    std::wstring name;
    DetectKind detectKind;
    std::wstring detectValue;

    std::wstring directUrl;
    int downloadCenterId = 0;
    std::wstring downloadCenterFile;

    std::wstring savedAs;

    std::wstring installArgs;
};

static bool IsInstalled(const Package& p) {
    if (p.detectKind == DetectKind::V14RuntimeKey) {
        return IsVCRuntimeV14Installed_Arch(p.detectValue);
    }
    return IsProgramInstalled_DisplayNameContains(p.detectValue);
}

static bool IsRunningAsAdmin() {
    BOOL isAdmin = FALSE;
    PSID adminGroup = nullptr;
    SID_IDENTIFIER_AUTHORITY ntAuthority = SECURITY_NT_AUTHORITY;

    if (AllocateAndInitializeSid(&ntAuthority, 2, SECURITY_BUILTIN_DOMAIN_RID,
        DOMAIN_ALIAS_RID_ADMINS, 0, 0, 0, 0, 0, 0, &adminGroup)) {
        CheckTokenMembership(nullptr, adminGroup, &isAdmin);
        FreeSid(adminGroup);
    }
    return isAdmin == TRUE;
}

static bool RequestAdminElevation(int argc, wchar_t** argv) {
    wchar_t exePath[MAX_PATH];
    if (GetModuleFileNameW(nullptr, exePath, MAX_PATH) == 0)
        return false;

    std::wstring cmdLine;
    for (int i = 1; i < argc; i++) {
        if (i > 1) cmdLine += L" ";
        std::wstring arg = argv[i];

        if (arg.find(L" ") != std::wstring::npos) {
            cmdLine += L"\"" + arg + L"\"";
        }
        else {
            cmdLine += arg;
        }
    }

    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.lpVerb = L"runas";
    sei.lpFile = exePath;
    if (!cmdLine.empty()) {
        std::vector<wchar_t> params(cmdLine.size() + 1);
        wcscpy_s(params.data(), params.size(), cmdLine.c_str());
        sei.lpParameters = params.data();
    }
    sei.nShow = SW_NORMAL;
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;

    if (ShellExecuteExW(&sei)) {
        if (sei.hProcess) {
            WaitForSingleObject(sei.hProcess, INFINITE);
            CloseHandle(sei.hProcess);
        }
        return true;
    }
    return false;
}

int wmain(int argc, wchar_t** argv) {

    if (!IsRunningAsAdmin()) {
        if (RequestAdminElevation(argc, argv)) {
            return 0;

        }
        std::wcerr << L"Warning: Not running as administrator. Installations may require elevation.\n";
    }

    std::wstring outDir = L".\\downloads";
    bool doInstall = false;

    for (int i = 1; i < argc; i++) {
        std::wstring a = argv[i];
        if (a == L"--dir" && i + 1 < argc) {
            outDir = argv[++i];
        }
        else if (a == L"--install") {
            doInstall = true;
        }
    }

    if (!EnsureDirExists(outDir)) {
        std::wcerr << L"Failed to create output dir: " << outDir << L"\n";
        return 1;
    }

    std::vector<Package> pkgs = {

        { L"Microsoft Visual C++ 2015-2022+ Redistributable (x64)", DetectKind::V14RuntimeKey, L"x64",
          L"https://aka.ms/vc14/vc_redist.x64.exe", 0, L"", L"Microsoft Visual C++ 2015-2022 Redistributable (x64) Installer.exe", L"/install /quiet /norestart" },

        { L"Microsoft Visual C++ 2015-2022+ Redistributable (x86)", DetectKind::V14RuntimeKey, L"x86",
          L"https://aka.ms/vc14/vc_redist.x86.exe", 0, L"", L"Microsoft Visual C++ 2015-2022 Redistributable (x86) Installer.exe", L"/install /quiet /norestart" },

          { L"Microsoft Visual C++ 2015-2022+ Redistributable (ARM64)", DetectKind::V14RuntimeKey, L"arm64",
            L"https://aka.ms/vc14/vc_redist.arm64.exe", 0, L"", L"Microsoft Visual C++ 2015-2022 Redistributable (ARM64) Installer.exe", L"/install /quiet /norestart" },

            { L"Microsoft Visual C++ 2013 Redistributable (x64)", DetectKind::DisplayNameContains, L"visual c++ 2013 redistributable (x64)",
            L"https://aka.ms/highdpimfc2013x64enu", 0, L"", L"Microsoft Visual C++ 2013 Redistributable (x64) Installer.exe", L"/install /quiet /norestart" },

            { L"Microsoft Visual C++ 2013 Redistributable (x86)", DetectKind::DisplayNameContains, L"visual c++ 2013 redistributable (x86)",
            L"https://aka.ms/highdpimfc2013x86enu", 0, L"", L"Microsoft Visual C++ 2013 Redistributable (x86) Installer.exe", L"/install /quiet /norestart" },

            { L"Microsoft Visual C++ 2012 Redistributable (x64)", DetectKind::DisplayNameContains, L"visual c++ 2012 redistributable (x64)",
              L"https://download.microsoft.com/download/1/6/B/16B06F60-3B20-4FF2-B699-5E9B7962F9AE/VSU_4/vcredist_x64.exe",
              0, L"", L"vcredist2012_x64.exe", L"/install /quiet /norestart" },

            { L"Microsoft Visual C++ 2012 Redistributable (x86)", DetectKind::DisplayNameContains, L"visual c++ 2012 redistributable (x86)",
              L"https://download.microsoft.com/download/1/6/B/16B06F60-3B20-4FF2-B699-5E9B7962F9AE/VSU_4/vcredist_x86.exe",
              0, L"", L"vcredist2012_x86.exe", L"/install /quiet /norestart" },

                { L"DirectX End-User Runtime Web Installer", DetectKind::DisplayNameContains, L"directx",
                  L"", 35, L"dxwebsetup.exe", L"DirectX End-User Runtime Web Installer.exe", L"/Q" },

    };

    SYSTEM_INFO si{};
    GetNativeSystemInfo(&si);
    bool isArm64 = (si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_ARM64);

    std::vector<Package> todo;
    for (auto& p : pkgs) {
        if (!isArm64 && p.detectKind == DetectKind::V14RuntimeKey && p.detectValue == L"arm64")
            continue;
        if (IsInstalled(p)) {
            std::wcout << L"[SKIP] " << p.name << L" (already installed)\n";
        }
        else {
            std::wcout << L"[NEED] " << p.name << L"\n";
            todo.push_back(p);
        }
    }

    if (todo.empty()) {
        std::wcout << L"\nNothing to download.\n";
        return 0;
    }

    std::wcout << L"\nDownloading to: " << outDir << L"\n\n";

    struct DownloadedFile {
        std::wstring path;
        std::wstring installArgs;
        std::wstring name;
    };
    std::vector<DownloadedFile> downloadedFiles;

    for (size_t i = 0; i < todo.size(); i++) {
        auto& p = todo[i];

        std::wstring url = p.directUrl;
        if (url.empty()) {
            if (!ResolveDownloadCenterFileUrl(p.downloadCenterId, p.downloadCenterFile, url)) {
                std::wcerr << L"\n[FAIL] Could not resolve download URL for " << p.name
                    << L" (id=" << p.downloadCenterId << L", file=" << p.downloadCenterFile << L")\n";
                continue;
            }
        }

        std::wstring outFile = JoinPath(outDir, p.savedAs);

        std::wcout << L"\n" << p.name << L"\n";
        std::wcout << L"URL: " << url << L"\n";

        auto progressCb = [&](double fileFrac) {

            double overall = (double)i / (double)todo.size() + fileFrac / (double)todo.size();
            PrintProgressBar(overall);
            };

        struct CbState { decltype(progressCb)* fn; };
        CbState st{ &progressCb };
        auto ccb = [](double frac) {

            };

        bool ok = DownloadFileWinHttp(url, outFile, [](double) {});

        std::wcout << L"\nFile progress:\n";
        bool ok2 = DownloadFileWinHttp(url, outFile, [](double frac) { PrintProgressBar(frac); });
        std::wcout << L"\n";

        if (!ok2) {
            std::wcerr << L"[FAIL] Download failed: " << p.savedAs << L"\n";
            continue;
        }

        std::wcout << L"[OK] Downloaded: " << p.savedAs << L"\n";
        downloadedFiles.push_back({ outFile, p.installArgs, p.name });
    }

    if (!downloadedFiles.empty()) {
        std::wcout << L"\nRunning PowerShell window to launch and install the downloads\n";

        std::wstring scriptPath = JoinPath(outDir, L"install_all.ps1");
        HANDLE hScript = CreateFileW(scriptPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);

        if (hScript != INVALID_HANDLE_VALUE) {
            std::wstring scriptContent = L"Write-Host 'Installing downloaded packages...' -ForegroundColor Cyan\n";
            scriptContent += L"Write-Host ''\n";

            for (const auto& df : downloadedFiles) {

                std::wstring escapedPath = df.path;
                size_t pos = 0;
                while ((pos = escapedPath.find(L"'", pos)) != std::wstring::npos) {
                    escapedPath.replace(pos, 1, L"''");
                    pos += 2;
                }

                scriptContent += L"Write-Host 'Installing: " + df.name + L"...' -ForegroundColor Yellow\n";
                scriptContent += L"$proc = Start-Process -FilePath '" + escapedPath + L"' -ArgumentList '" + df.installArgs + L"' -Wait -PassThru\n";
                scriptContent += L"if ($proc.ExitCode -eq 0 -or $proc.ExitCode -eq 3010) {\n";
                scriptContent += L"    Write-Host '  [OK] Successfully installed: " + df.name + L"' -ForegroundColor Green\n";
                scriptContent += L"} else {\n";
                scriptContent += L"    Write-Host '  [WARN] Installer returned code: ' + $proc.ExitCode + ' for: " + df.name + L"' -ForegroundColor Red\n";
                scriptContent += L"}\n";
                scriptContent += L"Write-Host ''\n";
            }

            scriptContent += L"Write-Host 'All installations complete!' -ForegroundColor Cyan\n";
            scriptContent += L"Write-Host ''\n";
            scriptContent += L"Write-Host 'This window will now close in 3 seconds.' -ForegroundColor Cyan\n";
            scriptContent += L"Start-Sleep -Seconds 3\n";
            scriptContent += L"exit\n";

            DWORD written = 0;
            std::string scriptBytes;
            int wlen = WideCharToMultiByte(CP_UTF8, 0, scriptContent.c_str(), -1, nullptr, 0, nullptr, nullptr);
            if (wlen > 0) {
                scriptBytes.resize(wlen);
                WideCharToMultiByte(CP_UTF8, 0, scriptContent.c_str(), -1, scriptBytes.data(), wlen, nullptr, nullptr);
                WriteFile(hScript, scriptBytes.data(), wlen - 1, &written, nullptr);
            }
            CloseHandle(hScript);

            std::wstring psCmd = L"powershell.exe -ExecutionPolicy Bypass -File \"" + scriptPath + L"\"";
            std::vector<wchar_t> cmdBuf(psCmd.size() + 1);
            wcscpy_s(cmdBuf.data(), cmdBuf.size(), psCmd.c_str());

            STARTUPINFOW si{};
            si.cb = sizeof(si);
            PROCESS_INFORMATION pi{};
            if (CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
                CloseHandle(pi.hThread);
                CloseHandle(pi.hProcess);
            }
        }
    }
    return 0;
}

