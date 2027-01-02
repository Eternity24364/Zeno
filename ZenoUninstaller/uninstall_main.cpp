// Zeno 轻量彻底卸载程序（纯 Win32 API，零第三方依赖，静态链接 CRT）
// 覆盖便携版与 MSIX 版全部运行态、注册表、缓存、证书、快捷方式与自删除清理。
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <commctrl.h>
#include <objbase.h>
#include <oleauto.h>
#include <shellapi.h>
#include <shlobj.h>
#include <taskschd.h>
#include <tlhelp32.h>
#include <wincrypt.h>

#include <algorithm>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#ifndef KF_FLAG_NO_PACKAGE_REDIRECTION
#define KF_FLAG_NO_PACKAGE_REDIRECTION 0x00010000
#endif
#ifndef PROC_THREAD_ATTRIBUTE_DESKTOP_APP_POLICY
#define PROC_THREAD_ATTRIBUTE_DESKTOP_APP_POLICY ProcThreadAttributeValue(18, FALSE, TRUE, FALSE)
#endif
#ifndef PROCESS_CREATION_DESKTOP_APP_BREAKAWAY_OVERRIDE
#define PROCESS_CREATION_DESKTOP_APP_BREAKAWAY_OVERRIDE 0x04
#endif

namespace fs = std::filesystem;

namespace
{
    constexpr wchar_t kAppName[] = L"Zeno";
    constexpr wchar_t kHostWindowClass[] = L"Zeno_HostWindow";
    constexpr wchar_t kTrayGuidString[] = L"{6B93C412-8E51-4A9D-B324-71D84F62A915}";
    constexpr wchar_t kDefaultPackageFamily[] = L"Zeno_14nvv5dpn6gt6";
    constexpr wchar_t kCertCommonName[] = L"CN=Zeno";

    constexpr int kBtnUninstall = 1001;
    constexpr int kBtnCancel = 1002;

    struct Options
    {
        bool silent = false;
        bool machineCleanup = false;
        bool noRestartExplorer = false;
        bool tempSelfDelete = false;
        std::wstring explicitDir;
    };

    struct CertMatch
    {
        bool isLocalMachine = false;
        std::wstring storeName;
    };

    struct ScanResult
    {
        std::vector<fs::path> portableDirs;
        bool selfInPortableDir = false;
        bool zenoRunning = false;
        bool kugouPluginRunning = false;
        bool explorerHasZenoDll = false;

        std::vector<std::wstring> msixFullNames;
        std::vector<std::wstring> msixFamilyNames;
        std::vector<fs::path> msixPackageDataDirs;
        bool hasExecutionAlias = false;

        std::vector<CertMatch> userCerts;
        std::vector<CertMatch> machineCerts;

        bool hasRunKey = false;
        bool hasScheduledTask = false;
        bool hasStartupApproved = false;
        bool hasNotifyIconSettings = false;
        bool hasLyricsDataDir = false;
        bool hasTempDllDir = false;
        bool hasCrashDumps = false;
        std::vector<fs::path> shortcuts;
    };

    struct UninstallReport
    {
        bool closedProcesses = false;
        bool restartedExplorer = false;
        int msixRemoved = 0;
        int certsRemoved = 0;
        int certsSkippedNeedAdmin = 0;
        int regItemsRemoved = 0;
        int shortcutsRemoved = 0;
        int filesOrDirsRemoved = 0;
        bool scheduledSelfDelete = false;
        std::vector<std::wstring> deferredRebootPaths;
        std::vector<std::wstring> failedPaths;
        std::vector<std::wstring> warnings;
    };

    std::wstring ToLower(std::wstring_view s)
    {
        std::wstring out(s);
        std::transform(out.begin(), out.end(), out.begin(),
                       [](wchar_t ch) { return static_cast<wchar_t>(std::towlower(ch)); });
        return out;
    }

    bool StartsWithI(std::wstring_view text, std::wstring_view prefix)
    {
        if (text.size() < prefix.size())
            return false;
        return _wcsnicmp(text.data(), prefix.data(), prefix.size()) == 0;
    }

    bool EndsWithI(std::wstring_view text, std::wstring_view suffix)
    {
        if (text.size() < suffix.size())
            return false;
        return _wcsnicmp(text.data() + (text.size() - suffix.size()), suffix.data(), suffix.size()) == 0;
    }

    bool ContainsI(std::wstring_view text, std::wstring_view needle)
    {
        if (needle.empty())
            return true;
        const std::wstring hay = ToLower(text);
        const std::wstring sub = ToLower(needle);
        return hay.find(sub) != std::wstring::npos;
    }

    std::wstring TrimWhitespaceAndQuotes(std::wstring_view s)
    {
        size_t b = 0;
        size_t e = s.size();
        while (b < e && (std::iswspace(s[b]) || s[b] == L'"'))
            ++b;
        while (e > b && (std::iswspace(s[e - 1]) || s[e - 1] == L'"'))
            --e;
        return std::wstring(s.substr(b, e - b));
    }

    fs::path NormalizePath(const fs::path& p)
    {
        std::error_code ec;
        fs::path norm = fs::weakly_canonical(p, ec);
        if (ec || norm.empty())
            norm = p.lexically_normal();
        std::wstring s = norm.wstring();
        while (s.size() > 3 && (s.back() == L'\\' || s.back() == L'/'))
            s.pop_back();
        return fs::path(s);
    }

    bool PathEqualsI(const fs::path& a, const fs::path& b)
    {
        return _wcsicmp(NormalizePath(a).c_str(), NormalizePath(b).c_str()) == 0;
    }

    fs::path GetSelfExePath()
    {
        std::wstring buf(32768, L'\0');
        const DWORD len = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (len == 0 || len >= buf.size())
            return {};
        buf.resize(len);
        return NormalizePath(fs::path(buf));
    }

    std::optional<fs::path> GetKnownFolder(REFKNOWNFOLDERID id)
    {
        PWSTR raw = nullptr;
        if (FAILED(SHGetKnownFolderPath(id, KF_FLAG_DEFAULT, nullptr, &raw)) || !raw)
            return std::nullopt;
        fs::path p = NormalizePath(fs::path(raw));
        CoTaskMemFree(raw);
        return p;
    }

    fs::path GetTempDir()
    {
        std::wstring buf(MAX_PATH + 1, L'\0');
        DWORD len = GetTempPathW(static_cast<DWORD>(buf.size()), buf.data());
        if (len > buf.size())
        {
            buf.resize(len + 1);
            len = GetTempPathW(static_cast<DWORD>(buf.size()), buf.data());
        }
        if (len == 0)
            return {};
        buf.resize(len);
        return NormalizePath(fs::path(buf));
    }

    bool IsElevated()
    {
        HANDLE token = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
            return false;
        TOKEN_ELEVATION elevation{};
        DWORD size = 0;
        const BOOL ok = GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &size);
        CloseHandle(token);
        return ok && elevation.TokenIsElevated != 0;
    }

    bool IsSourceRepoDir(const fs::path& dir)
    {
        std::error_code ec;
        if (fs::exists(dir / L"Zeno.slnx", ec) || fs::exists(dir / L".git", ec))
            return true;
        if (dir.has_parent_path())
        {
            const fs::path parent = dir.parent_path();
            if (fs::exists(parent / L"Zeno.slnx", ec) && _wcsicmp(dir.filename().c_str(), L"scripts") == 0)
                return true;
        }
        return false;
    }

    bool IsProtectedDirectory(const fs::path& dir)
    {
        const fs::path norm = NormalizePath(dir);
        const std::wstring s = norm.wstring();
        if (s.size() <= 3) // e.g. "C:\" or "C:"
            return true;
        if (norm == norm.root_path())
            return true;

        static const KNOWNFOLDERID kProtectedIds[] = {
            FOLDERID_Profile,
            FOLDERID_Desktop,
            FOLDERID_Downloads,
            FOLDERID_Documents,
            FOLDERID_Public,
            FOLDERID_PublicDesktop,
            FOLDERID_RoamingAppData,
            FOLDERID_LocalAppData,
            FOLDERID_ProgramData,
            FOLDERID_ProgramFiles,
            FOLDERID_ProgramFilesX86,
            FOLDERID_ProgramFilesCommon,
            FOLDERID_Windows,
            FOLDERID_System,
            FOLDERID_StartMenu,
            FOLDERID_Programs,
            FOLDERID_Startup,
            FOLDERID_CommonStartMenu,
            FOLDERID_CommonPrograms,
        };
        for (const auto& id : kProtectedIds)
        {
            if (auto kf = GetKnownFolder(id); kf && PathEqualsI(norm, *kf))
                return true;
        }
        if (const fs::path tmp = GetTempDir(); !tmp.empty() && PathEqualsI(norm, tmp))
            return true;
        if (IsSourceRepoDir(norm))
            return true;
        return false;
    }

    // 用版本资源确认是本项目的 Zeno.exe，避免误伤同名程序。
    bool IsOurZenoExe(const fs::path& exe)
    {
        DWORD ignored = 0;
        const DWORD size = GetFileVersionInfoSizeW(exe.c_str(), &ignored);
        if (size == 0)
            return false;
        std::vector<BYTE> data(size);
        if (!GetFileVersionInfoW(exe.c_str(), 0, size, data.data()))
            return false;
        const auto matches = [&](const wchar_t* key, const wchar_t* expected) {
            void* value = nullptr;
            UINT len = 0;
            const std::wstring query = std::wstring(L"\\StringFileInfo\\040904b0\\") + key;
            return VerQueryValueW(data.data(), query.c_str(), &value, &len) && len > 0 &&
                   _wcsicmp(static_cast<const wchar_t*>(value), expected) == 0;
        };
        return matches(L"CompanyName", L"Zeno") && matches(L"OriginalFilename", L"Zeno.exe");
    }

    bool LooksLikeZenoDir(const fs::path& dir)
    {
        std::error_code ec;
        if (!fs::exists(dir, ec) || !fs::is_directory(dir, ec))
            return false;
        if (ContainsI(dir.wstring(), L"\\WindowsApps\\"))
            return false;
        if (fs::exists(dir / L"Zeno.exe", ec))
            return IsOurZenoExe(dir / L"Zeno.exe");
        // 其他特征文件与上游软件同名，只认 Zeno 自己的日志
        return fs::exists(dir / L"logs" / L"zeno.log", ec);
    }

    void AddUniqueDir(std::vector<fs::path>& dirs, const fs::path& candidate)
    {
        if (candidate.empty())
            return;
        const fs::path norm = NormalizePath(candidate);
        for (const auto& existing : dirs)
        {
            if (PathEqualsI(existing, norm))
                return;
        }
        dirs.push_back(norm);
    }

    std::optional<std::wstring> ReadRegString(HKEY root, const wchar_t* subKey, const wchar_t* valueName)
    {
        HKEY hKey = nullptr;
        if (RegOpenKeyExW(root, subKey, 0, KEY_READ, &hKey) != ERROR_SUCCESS)
            return std::nullopt;
        DWORD type = 0;
        DWORD bytes = 0;
        std::optional<std::wstring> result;
        if (RegQueryValueExW(hKey, valueName, nullptr, &type, nullptr, &bytes) == ERROR_SUCCESS &&
            (type == REG_SZ || type == REG_EXPAND_SZ) && bytes >= sizeof(wchar_t))
        {
            std::wstring val(bytes / sizeof(wchar_t), L'\0');
            if (RegQueryValueExW(hKey, valueName, nullptr, &type, reinterpret_cast<LPBYTE>(val.data()), &bytes) == ERROR_SUCCESS)
            {
                while (!val.empty() && val.back() == L'\0')
                    val.pop_back();
                result = std::move(val);
            }
        }
        RegCloseKey(hKey);
        return result;
    }

    bool RegValueExists(HKEY root, const wchar_t* subKey, const wchar_t* valueName)
    {
        HKEY hKey = nullptr;
        if (RegOpenKeyExW(root, subKey, 0, KEY_READ, &hKey) != ERROR_SUCCESS)
            return false;
        const LONG err = RegQueryValueExW(hKey, valueName, nullptr, nullptr, nullptr, nullptr);
        RegCloseKey(hKey);
        return err == ERROR_SUCCESS;
    }

    bool DeleteRegValueIfPresent(HKEY root, const wchar_t* subKey, const wchar_t* valueName)
    {
        HKEY hKey = nullptr;
        if (RegOpenKeyExW(root, subKey, 0, KEY_SET_VALUE, &hKey) != ERROR_SUCCESS)
            return false;
        const LONG err = RegDeleteValueW(hKey, valueName);
        RegCloseKey(hKey);
        return err == ERROR_SUCCESS;
    }

    std::vector<DWORD> FindProcessesByName(const wchar_t* exeName)
    {
        std::vector<DWORD> pids;
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap == INVALID_HANDLE_VALUE)
            return pids;
        PROCESSENTRY32W pe{};
        pe.dwSize = sizeof(pe);
        if (Process32FirstW(snap, &pe))
        {
            do
            {
                if (_wcsicmp(pe.szExeFile, exeName) == 0)
                    pids.push_back(pe.th32ProcessID);
            } while (Process32NextW(snap, &pe));
        }
        CloseHandle(snap);
        return pids;
    }

    std::optional<fs::path> GetProcessImagePath(DWORD pid)
    {
        HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!h)
            return std::nullopt;
        std::wstring buf(32768, L'\0');
        DWORD size = static_cast<DWORD>(buf.size());
        std::optional<fs::path> out;
        if (QueryFullProcessImageNameW(h, 0, buf.data(), &size) && size > 0)
        {
            buf.resize(size);
            out = NormalizePath(fs::path(buf));
        }
        CloseHandle(h);
        return out;
    }

    std::vector<DWORD> FindOurZenoPids()
    {
        std::vector<DWORD> result;
        for (DWORD pid : FindProcessesByName(L"Zeno.exe"))
        {
            if (auto img = GetProcessImagePath(pid); img && IsOurZenoExe(*img))
                result.push_back(pid);
        }
        return result;
    }

    // 插件与上游同名，只认位于 Zeno 目录 plugins\ 下的那一个。
    std::vector<DWORD> FindOurPluginPids()
    {
        std::vector<DWORD> result;
        for (DWORD pid : FindProcessesByName(L"kugou-timeline.exe"))
        {
            if (auto img = GetProcessImagePath(pid);
                img && IsOurZenoExe(img->parent_path().parent_path() / L"Zeno.exe"))
                result.push_back(pid);
        }
        return result;
    }

    std::vector<DWORD> FindCurrentSessionExplorerPids()
    {
        DWORD mySession = 0;
        ProcessIdToSessionId(GetCurrentProcessId(), &mySession);
        std::vector<DWORD> result;
        for (DWORD pid : FindProcessesByName(L"explorer.exe"))
        {
            DWORD sid = 0;
            if (ProcessIdToSessionId(pid, &sid) && sid == mySession)
                result.push_back(pid);
        }
        return result;
    }

    bool IsZenoInjectedDllPath(const fs::path& dllPath,
                               const std::vector<fs::path>& portableDirs,
                               const std::vector<std::wstring>& msixFamilies)
    {
        const std::wstring fileName = dllPath.filename().wstring();
        if (_wcsicmp(fileName.c_str(), L"ExplorerTAP.dll") != 0 &&
            _wcsicmp(fileName.c_str(), L"ExplorerHooks.dll") != 0)
        {
            return false;
        }

        const fs::path norm = NormalizePath(dllPath);
        const fs::path parent = norm.parent_path();

        const fs::path tempZeno = GetTempDir() / kAppName;
        if (!tempZeno.empty() && PathEqualsI(parent, tempZeno))
            return true;

        for (const auto& dir : portableDirs)
        {
            if (PathEqualsI(parent, dir))
                return true;
        }

        const std::wstring lowerPath = ToLower(norm.wstring());
        if (lowerPath.find(ToLower(std::wstring(L"\\packages\\") + kDefaultPackageFamily + L"\\")) != std::wstring::npos)
            return true;
        for (const auto& fam : msixFamilies)
        {
            if (lowerPath.find(ToLower(L"\\packages\\" + fam + L"\\")) != std::wstring::npos)
                return true;
        }
        return false;
    }

    bool IsZenoDllLoadedInExplorer(const std::vector<fs::path>& portableDirs,
                                   const std::vector<std::wstring>& msixFamilies)
    {
        for (DWORD pid : FindCurrentSessionExplorerPids())
        {
            HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, pid);
            if (snap == INVALID_HANDLE_VALUE)
                continue;
            MODULEENTRY32W me{};
            me.dwSize = sizeof(me);
            if (Module32FirstW(snap, &me))
            {
                do
                {
                    if (IsZenoInjectedDllPath(fs::path(me.szExePath), portableDirs, msixFamilies))
                    {
                        CloseHandle(snap);
                        return true;
                    }
                } while (Module32NextW(snap, &me));
            }
            CloseHandle(snap);
        }
        return false;
    }

    bool IsZenoSelfSignedCodeSigningCert(PCCERT_CONTEXT cert)
    {
        if (!cert || !cert->pCertInfo)
            return false;

        wchar_t subject[256]{};
        wchar_t issuer[256]{};
        CertNameToStrW(X509_ASN_ENCODING, &cert->pCertInfo->Subject, CERT_X500_NAME_STR,
                       subject, static_cast<DWORD>(std::size(subject)));
        CertNameToStrW(X509_ASN_ENCODING, &cert->pCertInfo->Issuer, CERT_X500_NAME_STR,
                       issuer, static_cast<DWORD>(std::size(issuer)));
        if (_wcsicmp(subject, kCertCommonName) != 0 || _wcsicmp(issuer, kCertCommonName) != 0)
            return false;

        DWORD ekuBytes = 0;
        if (!CertGetEnhancedKeyUsage(cert, CERT_FIND_EXT_ONLY_ENHKEY_USAGE_FLAG, nullptr, &ekuBytes) || ekuBytes == 0)
            return false;
        std::vector<BYTE> buf(ekuBytes);
        auto* eku = reinterpret_cast<PCERT_ENHKEY_USAGE>(buf.data());
        if (!CertGetEnhancedKeyUsage(cert, CERT_FIND_EXT_ONLY_ENHKEY_USAGE_FLAG, eku, &ekuBytes))
            return false;

        for (DWORD i = 0; i < eku->cUsageIdentifier; ++i)
        {
            if (eku->rgpszUsageIdentifier[i] &&
                strcmp(eku->rgpszUsageIdentifier[i], szOID_PKIX_KP_CODE_SIGNING) == 0)
            {
                return true;
            }
        }
        return false;
    }

    int ScanOrDeleteCertsInStore(bool localMachine, const wchar_t* storeName, bool doDelete, bool* accessDeniedOut = nullptr)
    {
        const DWORD flags = (localMachine ? CERT_SYSTEM_STORE_LOCAL_MACHINE : CERT_SYSTEM_STORE_CURRENT_USER) |
                            CERT_STORE_OPEN_EXISTING_FLAG |
                            (doDelete ? 0 : CERT_STORE_READONLY_FLAG);
        HCERTSTORE store = CertOpenStore(CERT_STORE_PROV_SYSTEM_W, 0, 0, flags, storeName);
        if (!store)
        {
            if (accessDeniedOut && GetLastError() == ERROR_ACCESS_DENIED)
                *accessDeniedOut = true;
            return 0;
        }

        std::vector<PCCERT_CONTEXT> matches;
        PCCERT_CONTEXT cur = nullptr;
        while ((cur = CertEnumCertificatesInStore(store, cur)) != nullptr)
        {
            if (IsZenoSelfSignedCodeSigningCert(cur))
                matches.push_back(CertDuplicateCertificateContext(cur));
        }

        int count = 0;
        for (PCCERT_CONTEXT ctx : matches)
        {
            if (doDelete)
            {
                if (CertDeleteCertificateFromStore(ctx))
                    ++count;
                // CertDeleteCertificateFromStore always frees ctx.
            }
            else
            {
                ++count;
                CertFreeCertificateContext(ctx);
            }
        }

        CertCloseStore(store, 0);
        return count;
    }

    void DetectMsixInstallations(ScanResult& scan)
    {
        std::set<std::wstring> fullNamesLower;
        std::set<std::wstring> familyNamesLower;

        auto recordFamily = [&](const std::wstring& family) {
            const std::wstring low = ToLower(family);
            if (!low.empty() && familyNamesLower.insert(low).second)
                scan.msixFamilyNames.push_back(family);
        };
        auto recordFull = [&](const std::wstring& full) {
            const std::wstring low = ToLower(full);
            if (!low.empty() && fullNamesLower.insert(low).second)
                scan.msixFullNames.push_back(full);
        };

        // Fast registry check of current user's AppModel repository (no PowerShell spawn needed!)
        constexpr wchar_t kRepoPath[] =
            L"Software\\Classes\\Local Settings\\Software\\Microsoft\\Windows\\CurrentVersion\\AppModel\\Repository\\Packages";
        HKEY hRepo = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, kRepoPath, 0, KEY_READ, &hRepo) == ERROR_SUCCESS)
        {
            DWORD idx = 0;
            wchar_t subName[256]{};
            DWORD subLen = static_cast<DWORD>(std::size(subName));
            while (RegEnumKeyExW(hRepo, idx++, subName, &subLen, nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS)
            {
                const std::wstring name(subName, subLen);
                subLen = static_cast<DWORD>(std::size(subName));
                if (!StartsWithI(name, L"Zeno_"))
                    continue;

                const std::wstring pkgSubKey = std::wstring(kRepoPath) + L"\\" + name;
                const auto rootFolder = ReadRegString(HKEY_CURRENT_USER, pkgSubKey.c_str(), L"PackageRootFolder");
                bool verified = EndsWithI(name, L"_14nvv5dpn6gt6");
                if (!verified && rootFolder)
                {
                    std::error_code ec;
                    const fs::path root(*rootFolder);
                    verified = fs::exists(root / L"Zeno.exe", ec) &&
                               (fs::exists(root / L"ExplorerTAP.dll", ec) || fs::exists(root / L"ExplorerHooks.dll", ec));
                }
                if (verified)
                {
                    recordFull(name);
                    // PackageFullName format: Name_Version_Arch_ResourceId_PublisherId -> Family = Name_PublisherId
                    const size_t lastUnderscore = name.rfind(L'_');
                    if (lastUnderscore != std::wstring::npos && lastUnderscore + 1 < name.size())
                        recordFamily(L"Zeno_" + name.substr(lastUnderscore + 1));
                }
            }
            RegCloseKey(hRepo);
        }

        // Check %LOCALAPPDATA%\Packages\Zeno_* leftover folders
        if (auto localAppData = GetKnownFolder(FOLDERID_LocalAppData))
        {
            const fs::path packagesDir = *localAppData / L"Packages";
            std::error_code ec;
            if (fs::exists(packagesDir, ec))
            {
                const fs::path defaultPkg = packagesDir / kDefaultPackageFamily;
                if (fs::exists(defaultPkg, ec))
                {
                    recordFamily(kDefaultPackageFamily);
                    AddUniqueDir(scan.msixPackageDataDirs, defaultPkg);
                }
                for (const auto& fam : scan.msixFamilyNames)
                {
                    const fs::path famDir = packagesDir / fam;
                    if (fs::exists(famDir, ec))
                        AddUniqueDir(scan.msixPackageDataDirs, famDir);
                }
            }

            const fs::path aliasExe = *localAppData / L"Microsoft" / L"WindowsApps" / L"zeno.exe";
            if (fs::exists(aliasExe, ec))
                scan.hasExecutionAlias = true;
        }
    }

    std::optional<fs::path> ResolveShortcutTarget(const fs::path& lnkPath)
    {
        IShellLinkW* psl = nullptr;
        if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&psl))) || !psl)
            return std::nullopt;

        std::optional<fs::path> target;
        IPersistFile* ppf = nullptr;
        if (SUCCEEDED(psl->QueryInterface(IID_PPV_ARGS(&ppf))) && ppf)
        {
            if (SUCCEEDED(ppf->Load(lnkPath.c_str(), STGM_READ)))
            {
                wchar_t buf[MAX_PATH * 2]{};
                if (SUCCEEDED(psl->GetPath(buf, static_cast<int>(std::size(buf)), nullptr, SLGP_RAWPATH)) && buf[0] != L'\0')
                {
                    target = NormalizePath(fs::path(buf));
                }
                else if (SUCCEEDED(psl->GetPath(buf, static_cast<int>(std::size(buf)), nullptr, 0)) && buf[0] != L'\0')
                {
                    target = NormalizePath(fs::path(buf));
                }
            }
            ppf->Release();
        }
        psl->Release();
        return target;
    }

    bool IsOurShortcutTarget(const fs::path& target)
    {
        if (_wcsicmp(target.filename().c_str(), L"Zeno.exe") != 0)
            return false;
        if (ContainsI(target.wstring(), L"\\WindowsApps\\Zeno_"))
            return true;
        std::error_code ec;
        if (fs::exists(target, ec))
            return IsOurZenoExe(target);
        return fs::exists(target.parent_path() / L"logs" / L"zeno.log", ec);
    }

    void ScanShortcutsInDir(const fs::path& dir, int maxDepth, std::vector<fs::path>& out)
    {
        std::error_code ec;
        if (!fs::exists(dir, ec) || !fs::is_directory(dir, ec))
            return;

        for (fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end;
             !ec && it != end; it.increment(ec))
        {
            const fs::path p = it->path();
            if (it->is_directory(ec))
            {
                if (maxDepth > 0)
                    ScanShortcutsInDir(p, maxDepth - 1, out);
                continue;
            }
            if (!EndsWithI(p.extension().wstring(), L".lnk"))
                continue;
            if (auto target = ResolveShortcutTarget(p))
            {
                if (IsOurShortcutTarget(*target))
                    out.push_back(NormalizePath(p));
            }
        }
    }

    std::vector<fs::path> FindZenoShortcuts(bool includePublic)
    {
        std::vector<fs::path> found;
        if (auto desktop = GetKnownFolder(FOLDERID_Desktop))
            ScanShortcutsInDir(*desktop, 0, found);
        if (auto programs = GetKnownFolder(FOLDERID_Programs))
            ScanShortcutsInDir(*programs, 2, found);
        if (auto startup = GetKnownFolder(FOLDERID_Startup))
            ScanShortcutsInDir(*startup, 0, found);
        if (includePublic)
        {
            if (auto pubDesktop = GetKnownFolder(FOLDERID_PublicDesktop))
                ScanShortcutsInDir(*pubDesktop, 0, found);
            if (auto commonPrograms = GetKnownFolder(FOLDERID_CommonPrograms))
                ScanShortcutsInDir(*commonPrograms, 2, found);
        }
        return found;
    }

    bool HasZenoNotifyIconSettings()
    {
        HKEY hRoot = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Control Panel\\NotifyIconSettings", 0, KEY_READ, &hRoot) != ERROR_SUCCESS)
            return false;
        bool found = false;
        DWORD idx = 0;
        wchar_t sub[128]{};
        DWORD subLen = static_cast<DWORD>(std::size(sub));
        while (RegEnumKeyExW(hRoot, idx++, sub, &subLen, nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS)
        {
            const std::wstring keyPath = std::wstring(L"Control Panel\\NotifyIconSettings\\") + std::wstring(sub, subLen);
            subLen = static_cast<DWORD>(std::size(sub));

            if (auto guid = ReadRegString(HKEY_CURRENT_USER, keyPath.c_str(), L"IconGuid");
                guid && _wcsicmp(guid->c_str(), kTrayGuidString) == 0)
            {
                found = true;
                break;
            }
            if (auto exe = ReadRegString(HKEY_CURRENT_USER, keyPath.c_str(), L"ExecutablePath");
                exe && EndsWithI(*exe, L"\\Zeno.exe"))
            {
                found = true;
                break;
            }
        }
        RegCloseKey(hRoot);
        return found;
    }

    std::vector<fs::path> FindZenoCrashDumps()
    {
        std::vector<fs::path> dumps;
        auto localAppData = GetKnownFolder(FOLDERID_LocalAppData);
        if (!localAppData)
            return dumps;
        const fs::path dumpDir = *localAppData / L"CrashDumps";
        std::error_code ec;
        if (!fs::exists(dumpDir, ec))
            return dumps;
        for (fs::directory_iterator it(dumpDir, fs::directory_options::skip_permission_denied, ec), end;
             !ec && it != end; it.increment(ec))
        {
            const std::wstring name = it->path().filename().wstring();
            if ((StartsWithI(name, L"Zeno.exe.") || StartsWithI(name, L"kugou-timeline.exe.")) &&
                EndsWithI(name, L".dmp"))
            {
                dumps.push_back(it->path());
            }
        }
        return dumps;
    }

    bool QueryZenoScheduledTask(std::wstring* outActionPath);

    ScanResult ScanSystem(const Options& opt)
    {
        ScanResult scan;
        const fs::path selfExe = GetSelfExePath();
        const fs::path selfDir = selfExe.empty() ? fs::path{} : selfExe.parent_path();

        // 1. Candidate portable dirs
        if (!opt.explicitDir.empty())
        {
            const fs::path d = NormalizePath(fs::path(opt.explicitDir));
            if (LooksLikeZenoDir(d))
                AddUniqueDir(scan.portableDirs, d);
        }
        if (!selfDir.empty() && LooksLikeZenoDir(selfDir))
        {
            AddUniqueDir(scan.portableDirs, selfDir);
            scan.selfInPortableDir = !IsSourceRepoDir(selfDir);
        }
        if (auto runVal = ReadRegString(HKEY_CURRENT_USER,
                                        L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
                                        kAppName))
        {
            scan.hasRunKey = true;
            const std::wstring cleaned = TrimWhitespaceAndQuotes(*runVal);
            if (!cleaned.empty())
            {
                const fs::path runDir = fs::path(cleaned).parent_path();
                if (LooksLikeZenoDir(runDir))
                    AddUniqueDir(scan.portableDirs, runDir);
            }
        }
        {
            std::wstring taskActionPath;
            if (QueryZenoScheduledTask(&taskActionPath))
            {
                scan.hasScheduledTask = true;
                const std::wstring cleaned = TrimWhitespaceAndQuotes(taskActionPath);
                if (!cleaned.empty())
                {
                    const fs::path taskDir = fs::path(cleaned).parent_path();
                    if (LooksLikeZenoDir(taskDir))
                        AddUniqueDir(scan.portableDirs, taskDir);
                }
            }
        }

        const auto zenoPids = FindOurZenoPids();
        scan.zenoRunning = !zenoPids.empty();
        for (DWORD pid : zenoPids)
        {
            if (auto img = GetProcessImagePath(pid))
            {
                const fs::path runDir = img->parent_path();
                if (LooksLikeZenoDir(runDir))
                    AddUniqueDir(scan.portableDirs, runDir);
            }
        }
        scan.kugouPluginRunning = !FindOurPluginPids().empty();

        // 2. MSIX
        DetectMsixInstallations(scan);

        // 3. Explorer injected DLLs
        scan.explorerHasZenoDll = IsZenoDllLoadedInExplorer(scan.portableDirs, scan.msixFamilyNames);

        // 4. Certificates (CN=Zeno self-signed code signing)
        for (const wchar_t* storeName : { L"Root", L"TrustedPeople" })
        {
            if (ScanOrDeleteCertsInStore(false, storeName, false) > 0)
                scan.userCerts.push_back({ false, storeName });
            if (ScanOrDeleteCertsInStore(true, storeName, false) > 0)
                scan.machineCerts.push_back({ true, storeName });
        }

        // 5. Registry / Data / Temp / Shortcuts
        scan.hasStartupApproved =
            RegValueExists(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run", kAppName) ||
            RegValueExists(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\StartupFolder", L"Zeno.lnk");
        scan.hasNotifyIconSettings = HasZenoNotifyIconSettings();

        std::error_code ec;
        if (auto appData = GetKnownFolder(FOLDERID_RoamingAppData))
            scan.hasLyricsDataDir = fs::exists(*appData / L"TaskbarLyricsLite", ec);
        if (const fs::path tempDir = GetTempDir(); !tempDir.empty())
            scan.hasTempDllDir = fs::exists(tempDir / kAppName, ec);
        scan.hasCrashDumps = !FindZenoCrashDumps().empty();
        scan.shortcuts = FindZenoShortcuts(IsElevated());

        return scan;
    }

    bool QueryZenoScheduledTask(std::wstring* outActionPath)
    {
        ITaskService* service = nullptr;
        HRESULT hr = CoCreateInstance(CLSID_TaskScheduler, nullptr, CLSCTX_INPROC_SERVER,
                                      IID_ITaskService, reinterpret_cast<void**>(&service));
        if (FAILED(hr) || !service)
            return false;

        bool found = false;
        VARIANT empty{};
        VariantInit(&empty);
        if (SUCCEEDED(service->Connect(empty, empty, empty, empty)))
        {
            ITaskFolder* root = nullptr;
            BSTR rootPath = SysAllocString(L"\\");
            if (rootPath && SUCCEEDED(service->GetFolder(rootPath, &root)) && root)
            {
                IRegisteredTask* task = nullptr;
                BSTR taskName = SysAllocString(kAppName);
                if (taskName && SUCCEEDED(root->GetTask(taskName, &task)) && task)
                {
                    found = true;
                    if (outActionPath)
                    {
                        ITaskDefinition* def = nullptr;
                        if (SUCCEEDED(task->get_Definition(&def)) && def)
                        {
                            IActionCollection* actions = nullptr;
                            if (SUCCEEDED(def->get_Actions(&actions)) && actions)
                            {
                                IAction* action = nullptr;
                                if (SUCCEEDED(actions->get_Item(1, &action)) && action)
                                {
                                    IExecAction* exec = nullptr;
                                    if (SUCCEEDED(action->QueryInterface(IID_IExecAction, reinterpret_cast<void**>(&exec))) && exec)
                                    {
                                        BSTR pathBstr = nullptr;
                                        if (SUCCEEDED(exec->get_Path(&pathBstr)) && pathBstr)
                                        {
                                            *outActionPath = pathBstr;
                                            SysFreeString(pathBstr);
                                        }
                                        exec->Release();
                                    }
                                    action->Release();
                                }
                                actions->Release();
                            }
                            def->Release();
                        }
                    }
                    task->Release();
                }
                if (taskName)
                    SysFreeString(taskName);
                root->Release();
            }
            if (rootPath)
                SysFreeString(rootPath);
        }
        service->Release();
        return found;
    }

    bool DeleteZenoScheduledTask()
    {
        ITaskService* service = nullptr;
        HRESULT hr = CoCreateInstance(CLSID_TaskScheduler, nullptr, CLSCTX_INPROC_SERVER,
                                      IID_ITaskService, reinterpret_cast<void**>(&service));
        if (FAILED(hr) || !service)
            return false;

        bool deleted = false;
        VARIANT empty{};
        VariantInit(&empty);
        if (SUCCEEDED(service->Connect(empty, empty, empty, empty)))
        {
            ITaskFolder* root = nullptr;
            BSTR rootPath = SysAllocString(L"\\");
            if (rootPath && SUCCEEDED(service->GetFolder(rootPath, &root)) && root)
            {
                BSTR taskName = SysAllocString(kAppName);
                if (taskName && SUCCEEDED(root->DeleteTask(taskName, 0)))
                {
                    deleted = true;
                }
                if (taskName)
                    SysFreeString(taskName);
                root->Release();
            }
            if (rootPath)
                SysFreeString(rootPath);
        }
        service->Release();
        return deleted;
    }

    bool ClearReadOnlyAndDeleteFile(const fs::path& file)
    {
        DWORD attrs = GetFileAttributesW(file.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES)
            return true;
        if (attrs & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM))
        {
            SetFileAttributesW(file.c_str(), attrs & ~(FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM));
        }
        return DeleteFileW(file.c_str()) != FALSE;
    }

    bool RemoveFileWithRetry(const fs::path& file, int retries = 8, DWORD delayMs = 150)
    {
        for (int i = 0; i < retries; ++i)
        {
            if (ClearReadOnlyAndDeleteFile(file))
                return true;
            const DWORD err = GetLastError();
            if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND)
                return true;
            if (i + 1 < retries)
                Sleep(delayMs);
        }
        return false;
    }

    std::wstring GetSystem32Dir()
    {
        wchar_t buf[MAX_PATH]{};
        const UINT len = GetSystemDirectoryW(buf, static_cast<UINT>(std::size(buf)));
        if (len > 0 && len < std::size(buf))
            return std::wstring(buf, len);
        return {};
    }

    bool RemoveDirectoryTreeRobust(const fs::path& dir, std::vector<std::wstring>& failedPaths)
    {
        const DWORD rootAttrs = GetFileAttributesW(dir.c_str());
        if (rootAttrs == INVALID_FILE_ATTRIBUTES)
        {
            const DWORD err = GetLastError();
            return err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND;
        }

        // Block NTFS junctions / directory symlinks / mount points before enumerating children.
        if (rootAttrs & FILE_ATTRIBUTE_REPARSE_POINT)
        {
            const bool removed = (rootAttrs & FILE_ATTRIBUTE_DIRECTORY)
                ? (RemoveDirectoryW(dir.c_str()) != FALSE)
                : (DeleteFileW(dir.c_str()) != FALSE);
            if (!removed)
            {
                const DWORD err = GetLastError();
                if (err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND)
                {
                    failedPaths.push_back(dir.wstring());
                    return false;
                }
            }
            return true;
        }

        if ((rootAttrs & FILE_ATTRIBUTE_DIRECTORY) == 0)
        {
            if (!RemoveFileWithRetry(dir, 5, 100))
            {
                failedPaths.push_back(dir.wstring());
                return false;
            }
            return true;
        }

        bool allOk = true;
        std::error_code ec;
        for (fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end;
             !ec && it != end; it.increment(ec))
        {
            const fs::path p = it->path();
            const DWORD childAttrs = GetFileAttributesW(p.c_str());
            if (childAttrs == INVALID_FILE_ATTRIBUTES)
            {
                const DWORD err = GetLastError();
                if (err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND)
                {
                    allOk = false;
                    failedPaths.push_back(p.wstring());
                }
                continue;
            }

            if (childAttrs & FILE_ATTRIBUTE_REPARSE_POINT)
            {
                const bool removed = (childAttrs & FILE_ATTRIBUTE_DIRECTORY)
                    ? (RemoveDirectoryW(p.c_str()) != FALSE)
                    : (DeleteFileW(p.c_str()) != FALSE);
                if (!removed)
                {
                    const DWORD err = GetLastError();
                    if (err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND)
                    {
                        allOk = false;
                        failedPaths.push_back(p.wstring());
                    }
                }
            }
            else if (childAttrs & FILE_ATTRIBUTE_DIRECTORY)
            {
                if (!RemoveDirectoryTreeRobust(p, failedPaths))
                    allOk = false;
            }
            else
            {
                if (!RemoveFileWithRetry(p, 5, 100))
                {
                    allOk = false;
                    failedPaths.push_back(p.wstring());
                }
            }
        }

        DWORD attrs = GetFileAttributesW(dir.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_READONLY))
            SetFileAttributesW(dir.c_str(), attrs & ~FILE_ATTRIBUTE_READONLY);

        if (!RemoveDirectoryW(dir.c_str()))
        {
            const DWORD err = GetLastError();
            if (err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND)
            {
                allOk = false;
                failedPaths.push_back(dir.wstring());
            }
        }
        return allOk;
    }

    bool StopZenoProcesses()
    {
        bool hadAny = false;

        // 1. Graceful WM_CLOSE to all Zeno_HostWindow instances so taskbar appearance & tray icon restore cleanly
        HWND hwnd = nullptr;
        while ((hwnd = FindWindowExW(nullptr, hwnd, kHostWindowClass, nullptr)) != nullptr)
        {
            hadAny = true;
            PostMessageW(hwnd, WM_CLOSE, 0, 0);
        }

        // Wait up to 4s for graceful shutdown
        for (int i = 0; i < 40; ++i)
        {
            if (FindOurZenoPids().empty() && FindOurPluginPids().empty())
            {
                return hadAny;
            }
            Sleep(100);
        }

        // 2. Force-terminate any remaining Zeno / plugin processes
        std::vector<DWORD> remaining = FindOurZenoPids();
        const auto plugins = FindOurPluginPids();
        remaining.insert(remaining.end(), plugins.begin(), plugins.end());
        for (DWORD pid : remaining)
        {
            hadAny = true;
            HANDLE h = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid);
            if (h)
            {
                TerminateProcess(h, 0);
                WaitForSingleObject(h, 2000);
                CloseHandle(h);
            }
        }
        return hadAny;
    }

    bool RestartExplorerCleanly()
    {
        const auto pids = FindCurrentSessionExplorerPids();
        if (pids.empty())
            return false;

        std::vector<HANDLE> handles;
        for (DWORD pid : pids)
        {
            HANDLE h = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid);
            if (h)
            {
                TerminateProcess(h, 0);
                handles.push_back(h);
            }
        }
        if (!handles.empty())
        {
            WaitForMultipleObjects(static_cast<DWORD>(handles.size()), handles.data(), TRUE, 4000);
            for (HANDLE h : handles)
                CloseHandle(h);
        }

        // Windows winlogon automatically respawns non-elevated explorer.exe when AutoRestartShell=1.
        // Wait up to 2.5s for Shell_TrayWnd to return; if disabled, launch explorer.exe manually.
        for (int i = 0; i < 25; ++i)
        {
            if (FindWindowW(L"Shell_TrayWnd", nullptr) != nullptr)
                return true;
            Sleep(100);
        }

        // Fallback if AutoRestartShell is disabled
        if (auto winDir = GetKnownFolder(FOLDERID_Windows))
        {
            const fs::path explorerExe = *winDir / L"explorer.exe";
            STARTUPINFOW si{};
            si.cb = sizeof(si);
            PROCESS_INFORMATION pi{};
            std::wstring cmd = L"\"" + explorerExe.wstring() + L"\"";
            if (CreateProcessW(explorerExe.c_str(), cmd.data(), nullptr, nullptr, FALSE,
                               DETACHED_PROCESS, nullptr, nullptr, &si, &pi))
            {
                CloseHandle(pi.hThread);
                CloseHandle(pi.hProcess);
            }
        }
        return true;
    }

    bool RunHiddenPowerShell(const std::wstring& command)
    {
        const std::wstring sysDir = GetSystem32Dir();
        if (sysDir.empty())
            return false;
        const std::wstring psExe = sysDir + L"\\WindowsPowerShell\\v1.0\\powershell.exe";
        std::wstring cmdLine =
            L"\"" + psExe + L"\" -NoProfile -NonInteractive -WindowStyle Hidden -ExecutionPolicy Bypass -Command \"" +
            command + L"\"";

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(psExe.c_str(), cmdLine.data(), nullptr, nullptr, FALSE,
                            CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
        {
            return false;
        }
        WaitForSingleObject(pi.hProcess, 60000);
        DWORD exitCode = 1;
        GetExitCodeProcess(pi.hProcess, &exitCode);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return exitCode == 0;
    }

    int CleanNotifyIconSettings()
    {
        HKEY hRoot = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Control Panel\\NotifyIconSettings", 0, KEY_READ | KEY_WRITE, &hRoot) != ERROR_SUCCESS)
            return 0;

        std::vector<std::wstring> toDelete;
        DWORD idx = 0;
        wchar_t sub[128]{};
        DWORD subLen = static_cast<DWORD>(std::size(sub));
        while (RegEnumKeyExW(hRoot, idx++, sub, &subLen, nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS)
        {
            const std::wstring subName(sub, subLen);
            subLen = static_cast<DWORD>(std::size(sub));
            const std::wstring fullSub = L"Control Panel\\NotifyIconSettings\\" + subName;

            bool match = false;
            if (auto guid = ReadRegString(HKEY_CURRENT_USER, fullSub.c_str(), L"IconGuid");
                guid && _wcsicmp(guid->c_str(), kTrayGuidString) == 0)
            {
                match = true;
            }
            else if (auto exe = ReadRegString(HKEY_CURRENT_USER, fullSub.c_str(), L"ExecutablePath");
                     exe && EndsWithI(*exe, L"\\Zeno.exe"))
            {
                match = true;
            }
            if (match)
                toDelete.push_back(subName);
        }

        int removed = 0;
        for (const auto& subName : toDelete)
        {
            if (RegDeleteTreeW(hRoot, subName.c_str()) == ERROR_SUCCESS)
                ++removed;
        }
        RegCloseKey(hRoot);
        return removed;
    }

    int CleanMatchingRegValues(HKEY root, const wchar_t* subKey,
                               const std::vector<std::wstring>& needles)
    {
        HKEY hKey = nullptr;
        if (RegOpenKeyExW(root, subKey, 0, KEY_READ | KEY_SET_VALUE, &hKey) != ERROR_SUCCESS)
            return 0;

        std::vector<std::wstring> toDelete;
        DWORD idx = 0;
        std::vector<wchar_t> valName(16384);
        DWORD valLen = static_cast<DWORD>(valName.size());
        while (RegEnumValueW(hKey, idx++, valName.data(), &valLen, nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS)
        {
            const std::wstring name(valName.data(), valLen);
            valLen = static_cast<DWORD>(valName.size());
            for (const auto& needle : needles)
            {
                if (ContainsI(name, needle))
                {
                    toDelete.push_back(name);
                    break;
                }
            }
        }

        int removed = 0;
        for (const auto& name : toDelete)
        {
            if (RegDeleteValueW(hKey, name.c_str()) == ERROR_SUCCESS)
                ++removed;
        }
        RegCloseKey(hKey);
        return removed;
    }

    // 登记重启删除需要管理员权限，失败时如实记录。
    void DeferDelete(const std::wstring& path, UninstallReport& report)
    {
        if (MoveFileExW(path.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT))
            report.deferredRebootPaths.push_back(path);
        else
            report.failedPaths.push_back(path);
    }

    void CleanPortableDirectory(const fs::path& dir, const fs::path& selfExe, UninstallReport& report)
    {
        std::error_code ec;
        if (!fs::exists(dir, ec) || !fs::is_directory(dir, ec))
            return;

        const bool inRepo = IsSourceRepoDir(dir);

        // 1. Core binaries, data, and logs
        const wchar_t* coreFiles[] = {
            L"Zeno.exe",
            L"ExplorerHooks.dll",
            L"ExplorerTAP.dll",
            L"TrafficMonitorLite.ini",
            L"history_traffic.dat",
            L"history_traffic.dat.bak",
        };
        for (const wchar_t* f : coreFiles)
        {
            const fs::path p = dir / f;
            if (fs::exists(p, ec))
            {
                if (RemoveFileWithRetry(p))
                {
                    ++report.filesOrDirsRemoved;
                }
                else
                {
                    DeferDelete(p.wstring(), report);
                }
            }
        }

        // 2. Bundled docs/cert only when NOT inside a source repository
        if (!inRepo)
        {
            for (const wchar_t* doc : { L"LICENSE", L"THIRD_PARTY_NOTICES.md", L"Zeno-SelfSign.cer", L"Uninstall.bat" })
            {
                const fs::path p = dir / doc;
                if (fs::exists(p, ec) && RemoveFileWithRetry(p, 3, 100))
                    ++report.filesOrDirsRemoved;
            }
        }

        // 3. plugins\kugou-timeline.exe and empty plugins\ dir
        const fs::path pluginsDir = dir / L"plugins";
        const fs::path kugouExe = pluginsDir / L"kugou-timeline.exe";
        if (fs::exists(kugouExe, ec))
        {
            if (RemoveFileWithRetry(kugouExe))
                ++report.filesOrDirsRemoved;
            else
            {
                DeferDelete(kugouExe.wstring(), report);
            }
        }
        if (fs::exists(pluginsDir, ec) && RemoveDirectoryW(pluginsDir.c_str()))
            ++report.filesOrDirsRemoved;

        // 4. logs\zeno.log, logs\zeno.prev.log and empty logs\ dir
        const fs::path logsDir = dir / L"logs";
        for (const wchar_t* lf : { L"zeno.log", L"zeno.prev.log" })
        {
            const fs::path p = logsDir / lf;
            if (fs::exists(p, ec) && RemoveFileWithRetry(p, 4, 100))
                ++report.filesOrDirsRemoved;
        }
        if (fs::exists(logsDir, ec) && RemoveDirectoryW(logsDir.c_str()))
            ++report.filesOrDirsRemoved;

        // 5. Fallback lyrics data folder inside portable dir
        const fs::path fallbackLyrics = dir / L"TaskbarLyricsLiteData";
        if (fs::exists(fallbackLyrics, ec))
        {
            std::vector<std::wstring> failed;
            if (RemoveDirectoryTreeRobust(fallbackLyrics, failed))
                ++report.filesOrDirsRemoved;
            for (auto& fp : failed)
            {
                DeferDelete(fp, report);
            }
        }

        // 6. If Uninstall.exe is NOT in this dir, remove dir now if empty and safe
        const bool selfInsideThisDir = !selfExe.empty() && PathEqualsI(selfExe.parent_path(), dir);
        if (!selfInsideThisDir && !IsProtectedDirectory(dir))
        {
            if (RemoveDirectoryW(dir.c_str()))
                ++report.filesOrDirsRemoved;
        }
    }

    void ScheduleSelfDelete(const fs::path& selfExe)
    {
        if (selfExe.empty())
            return;

        const fs::path selfDir = selfExe.parent_path();
        const fs::path tempDir = GetTempDir();
        const bool canRemoveDir = !IsProtectedDirectory(selfDir);

        const std::wstring sysDir = GetSystem32Dir();
        if (sysDir.empty())
            return;
        const std::wstring cmdExe = sysDir + L"\\cmd.exe";

        // Zero temp-file self-delete via detached hidden cmd.exe.
        // Working directory is set to %TEMP% so cmd.exe never locks selfDir.
        // Uses `rmdir` WITHOUT `/s` so selfDir is removed ONLY when 100% empty.
        std::wstring cmd =
            L"\"" + cmdExe + L"\" /d /c for /L %i in (1,1,20) do ("
            L"del /f /q \"" + selfExe.wstring() + L"\" >nul 2>&1 & "
            L"if not exist \"" + selfExe.wstring() + L"\" (";
        if (canRemoveDir)
        {
            cmd += L"rmdir \"" + selfDir.wstring() + L"\" >nul 2>&1 & ";
        }
        cmd +=
            L"reg delete \"HKCU\\Software\\Microsoft\\Windows NT\\CurrentVersion\\AppCompatFlags\\Compatibility Assistant\\Store\" "
            L"/v \"" + selfExe.wstring() + L"\" /f >nul 2>&1 & "
            L"exit /b 0) & ping -n 2 127.0.0.1 >nul)";

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION pi{};
        if (CreateProcessW(cmdExe.c_str(), cmd.data(), nullptr, nullptr, FALSE,
                           CREATE_NO_WINDOW | DETACHED_PROCESS,
                           nullptr,
                           tempDir.empty() ? nullptr : tempDir.c_str(),
                           &si, &pi))
        {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
    }

    // 在提权子进程中运行：只处理机器级项目，不碰 HKCU / AppData。
    void RunMachineCleanup()
    {
        for (const wchar_t* storeName : { L"Root", L"TrustedPeople" })
            ScanOrDeleteCertsInStore(true, storeName, true);

        RunHiddenPowerShell(
            L"Get-AppxPackage -AllUsers -Name 'Zeno' | Where-Object { $_.Publisher -eq 'CN=Zeno' -or $_.PackageFamilyName -eq 'Zeno_14nvv5dpn6gt6' } | "
            L"Remove-AppxPackage -AllUsers -ErrorAction SilentlyContinue;"
            L" Get-AppxProvisionedPackage -Online | Where-Object { $_.DisplayName -eq 'Zeno' } | "
            L"Remove-AppxProvisionedPackage -Online -ErrorAction SilentlyContinue | Out-Null;");

        std::vector<fs::path> shortcuts;
        if (auto desktop = GetKnownFolder(FOLDERID_PublicDesktop))
            ScanShortcutsInDir(*desktop, 0, shortcuts);
        if (auto programs = GetKnownFolder(FOLDERID_CommonPrograms))
            ScanShortcutsInDir(*programs, 2, shortcuts);
        for (const auto& lnk : shortcuts)
            RemoveFileWithRetry(lnk, 3, 100);
    }

    // 返回 false 表示用户拒绝 UAC 或子进程启动失败。
    bool RunElevatedMachineCleanup()
    {
        const fs::path selfExe = GetSelfExePath();
        if (selfExe.empty())
            return false;

        SHELLEXECUTEINFOW sei{};
        sei.cbSize = sizeof(sei);
        sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
        sei.lpVerb = L"runas";
        sei.lpFile = selfExe.c_str();
        sei.lpParameters = L"--machine-cleanup";
        sei.nShow = SW_HIDE;
        if (!ShellExecuteExW(&sei) || !sei.hProcess)
            return false;
        WaitForSingleObject(sei.hProcess, INFINITE);
        CloseHandle(sei.hProcess);
        return true;
    }

    UninstallReport ExecuteUninstall(const ScanResult& scan, const Options& opt)
    {
        UninstallReport report;
        const fs::path selfExe = GetSelfExePath();
        const fs::path tempDir = GetTempDir();

        // Release directory handle on selfDir immediately
        if (!tempDir.empty())
            SetCurrentDirectoryW(tempDir.c_str());

        const auto countMachineCerts = [] {
            int count = 0;
            for (const wchar_t* storeName : { L"Root", L"TrustedPeople" })
                count += ScanOrDeleteCertsInStore(true, storeName, false);
            return count;
        };
        const int machineCertsBefore = countMachineCerts();

        // Step 1: Stop Zeno.exe (graceful first, then terminate) & kugou-timeline.exe
        report.closedProcesses = StopZenoProcesses();

        // Step 2: Unload injected ExplorerTAP.dll / ExplorerHooks.dll if still mapped in explorer.exe
        bool explorerRestarted = false;
        if (!opt.noRestartExplorer && IsZenoDllLoadedInExplorer(scan.portableDirs, scan.msixFamilyNames))
        {
            explorerRestarted = RestartExplorerCleanly();
            report.restartedExplorer = explorerRestarted;
        }

        // Step 3: Remove MSIX package(s) if detected
        if (!scan.msixFullNames.empty())
        {
            std::wstring psCmd =
                L"Get-AppxPackage -Name 'Zeno' | Where-Object { $_.Publisher -eq 'CN=Zeno' -or $_.PackageFamilyName -eq 'Zeno_14nvv5dpn6gt6' } | "
                L"Remove-AppxPackage -ErrorAction SilentlyContinue;";
            if (IsElevated())
            {
                psCmd +=
                    L" Get-AppxPackage -AllUsers -Name 'Zeno' | Where-Object { $_.Publisher -eq 'CN=Zeno' -or $_.PackageFamilyName -eq 'Zeno_14nvv5dpn6gt6' } | "
                    L"Remove-AppxPackage -AllUsers -ErrorAction SilentlyContinue;"
                    L" Get-AppxProvisionedPackage -Online | Where-Object { $_.DisplayName -eq 'Zeno' } | "
                    L"Remove-AppxProvisionedPackage -Online -ErrorAction SilentlyContinue | Out-Null;";
            }
            if (RunHiddenPowerShell(psCmd))
                report.msixRemoved = static_cast<int>(scan.msixFullNames.size());
            else
                report.warnings.push_back(L"MSIX 应用包卸载命令返回非零状态，请确认是否已从系统应用列表移除。");
        }

        // Clean leftover MSIX package data folders & execution alias
        for (const auto& pkgDir : scan.msixPackageDataDirs)
        {
            std::error_code ec;
            if (fs::exists(pkgDir, ec))
            {
                std::vector<std::wstring> failed;
                if (RemoveDirectoryTreeRobust(pkgDir, failed))
                    ++report.filesOrDirsRemoved;
                for (auto& fp : failed)
                {
                    DeferDelete(fp, report);
                }
            }
        }
        if (auto localAppData = GetKnownFolder(FOLDERID_LocalAppData))
        {
            const fs::path aliasExe = *localAppData / L"Microsoft" / L"WindowsApps" / L"zeno.exe";
            std::error_code ec;
            if (fs::exists(aliasExe, ec) && RemoveFileWithRetry(aliasExe, 3, 100))
                ++report.filesOrDirsRemoved;
        }

        // 此时 Zeno 已退出、注入模块已处理，再让子进程做机器级清理
        if (!opt.silent && !IsElevated() && !scan.machineCerts.empty())
            RunElevatedMachineCleanup();

        // Step 4: Remove self-signed code-signing certificate (CN=Zeno)
        for (const wchar_t* storeName : { L"Root", L"TrustedPeople" })
        {
            report.certsRemoved += ScanOrDeleteCertsInStore(false, storeName, true);
        }
        if (!scan.machineCerts.empty())
        {
            if (IsElevated())
            {
                for (const wchar_t* storeName : { L"Root", L"TrustedPeople" })
                {
                    bool denied = false;
                    report.certsRemoved += ScanOrDeleteCertsInStore(true, storeName, true, &denied);
                    if (denied)
                        ++report.certsSkippedNeedAdmin;
                }
            }
            else
            {
                // 提权子进程可能已删除证书，以实际剩余情况为准
                const int remaining = countMachineCerts();
                report.certsRemoved += machineCertsBefore - remaining;
                if (remaining > 0)
                {
                    report.certsSkippedNeedAdmin += remaining;
                    report.warnings.push_back(L"本地计算机存储中的 Zeno 自签名证书未删除（需要管理员权限）。");
                }
            }
        }

        // Step 5: Remove Scheduled Task, Registry entries & shell traces
        if (DeleteZenoScheduledTask())
            ++report.regItemsRemoved;
        if (DeleteRegValueIfPresent(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", kAppName))
            ++report.regItemsRemoved;
        if (DeleteRegValueIfPresent(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run", kAppName))
            ++report.regItemsRemoved;
        if (DeleteRegValueIfPresent(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\StartupFolder", L"Zeno.lnk"))
            ++report.regItemsRemoved;
        if (RegDeleteTreeW(HKEY_CURRENT_USER, L"Software\\Zeno") == ERROR_SUCCESS)
            ++report.regItemsRemoved;
        if (RegDeleteTreeW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\Zeno") == ERROR_SUCCESS)
            ++report.regItemsRemoved;

        report.regItemsRemoved += CleanNotifyIconSettings();

        const std::vector<std::wstring> cacheNeedles = { L"\\Zeno.exe", L"\\kugou-timeline.exe" };
        report.regItemsRemoved += CleanMatchingRegValues(
            HKEY_CURRENT_USER,
            L"Software\\Classes\\Local Settings\\Software\\Microsoft\\Windows\\Shell\\MuiCache",
            cacheNeedles);
        report.regItemsRemoved += CleanMatchingRegValues(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows NT\\CurrentVersion\\AppCompatFlags\\Compatibility Assistant\\Store",
            cacheNeedles);

        // Step 6: Remove %TEMP%\Zeno\ (injected DLL cache)
        if (!tempDir.empty())
        {
            const fs::path tempZeno = tempDir / kAppName;
            std::error_code ec;
            if (fs::exists(tempZeno, ec))
            {
                std::vector<std::wstring> failed;
                RemoveDirectoryTreeRobust(tempZeno, failed);
                // If locked by Explorer and we haven't restarted Explorer yet, restart once and retry
                if (!failed.empty() && !explorerRestarted && !opt.noRestartExplorer)
                {
                    explorerRestarted = RestartExplorerCleanly();
                    report.restartedExplorer = explorerRestarted;
                    Sleep(300);
                    failed.clear();
                    RemoveDirectoryTreeRobust(tempZeno, failed);
                }
                if (failed.empty())
                {
                    ++report.filesOrDirsRemoved;
                }
                else
                {
                    for (auto& fp : failed)
                    {
                        DeferDelete(fp, report);
                    }
                }
            }
        }

        // Step 7: Remove %APPDATA%\TaskbarLyricsLite\ (lyrics settings, manual lyrics, cover cache)
        if (auto appData = GetKnownFolder(FOLDERID_RoamingAppData))
        {
            const fs::path lyricsDir = *appData / L"TaskbarLyricsLite";
            std::error_code ec;
            if (fs::exists(lyricsDir, ec))
            {
                std::vector<std::wstring> failed;
                if (RemoveDirectoryTreeRobust(lyricsDir, failed))
                    ++report.filesOrDirsRemoved;
                for (auto& fp : failed)
                {
                    DeferDelete(fp, report);
                }
            }
        }

        // Step 8: Remove Windows CrashDumps for Zeno / kugou-timeline
        for (const auto& dmp : FindZenoCrashDumps())
        {
            if (RemoveFileWithRetry(dmp, 3, 100))
                ++report.filesOrDirsRemoved;
        }

        // Step 9: Remove Desktop / Start Menu / Startup shortcuts pointing to Zeno.exe
        for (const auto& lnk : FindZenoShortcuts(IsElevated()))
        {
            if (RemoveFileWithRetry(lnk, 3, 100))
            {
                ++report.shortcutsRemoved;
                const fs::path parent = lnk.parent_path();
                if (_wcsicmp(parent.filename().c_str(), kAppName) == 0 && !IsProtectedDirectory(parent))
                    RemoveDirectoryW(parent.c_str());
            }
        }

        // Step 10: Clean all detected portable program directories
        for (const auto& dir : scan.portableDirs)
            CleanPortableDirectory(dir, selfExe, report);

        report.scheduledSelfDelete = (scan.selfInPortableDir || opt.tempSelfDelete) && !selfExe.empty();
        return report;
    }

    fs::path GetRealTempDir()
    {
        PWSTR raw = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_NO_PACKAGE_REDIRECTION, nullptr, &raw)) && raw)
        {
            fs::path p = NormalizePath(fs::path(raw) / L"Temp");
            CoTaskMemFree(raw);
            std::error_code ec;
            fs::create_directories(p, ec);
            if (!ec)
                return p;
        }
        return GetTempDir();
    }

    bool IsRunningPackaged()
    {
        using PFN_GetCurrentPackageFullName = LONG(WINAPI*)(UINT32*, PWSTR);
        if (HMODULE k32 = GetModuleHandleW(L"kernel32.dll"))
        {
            auto fn = reinterpret_cast<PFN_GetCurrentPackageFullName>(
                reinterpret_cast<void*>(GetProcAddress(k32, "GetCurrentPackageFullName")));
            if (fn)
            {
                UINT32 len = 0;
                const LONG rc = fn(&len, nullptr);
                if (rc == ERROR_INSUFFICIENT_BUFFER || rc == ERROR_SUCCESS)
                    return true;
            }
        }
        const fs::path selfExe = GetSelfExePath();
        return !selfExe.empty() && ContainsI(selfExe.wstring(), L"\\WindowsApps\\");
    }

    bool RelaunchDetachedFromMsix(const Options& opt)
    {
        const fs::path selfExe = GetSelfExePath();
        const fs::path realTemp = GetRealTempDir();
        if (selfExe.empty() || realTemp.empty())
            return false;

        const fs::path tempExe = realTemp / (L"zeno-uninstall-" + std::to_wstring(GetCurrentProcessId()) + L".exe");
        if (!CopyFileW(selfExe.c_str(), tempExe.c_str(), FALSE))
            return false;

        std::wstring cmdLine = L"\"" + tempExe.wstring() + L"\" --temp-self-delete";
        if (opt.silent)
            cmdLine += L" --silent";
        if (opt.noRestartExplorer)
            cmdLine += L" --no-restart-explorer";
        if (!opt.explicitDir.empty())
            cmdLine += L" --dir \"" + opt.explicitDir + L"\"";

        // Break away from the MSIX package identity so Remove-AppxPackage won't kill the
        // uninstaller mid-run and registry/AppData operations touch real unvirtualized paths.
        SIZE_T attrSize = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
        if (attrSize > 0)
        {
            std::vector<BYTE> attrBuf(attrSize);
            auto* attrList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrBuf.data());
            if (InitializeProcThreadAttributeList(attrList, 1, 0, &attrSize))
            {
                DWORD policy = PROCESS_CREATION_DESKTOP_APP_BREAKAWAY_OVERRIDE;
                const BOOL attrOk = UpdateProcThreadAttribute(
                    attrList,
                    0,
                    PROC_THREAD_ATTRIBUTE_DESKTOP_APP_POLICY,
                    &policy,
                    sizeof(policy),
                    nullptr,
                    nullptr);

                STARTUPINFOEXW siex{};
                siex.StartupInfo.cb = sizeof(siex);
                siex.lpAttributeList = attrList;
                PROCESS_INFORMATION pi{};
                BOOL created = FALSE;
                if (attrOk)
                {
                    created = CreateProcessW(
                        tempExe.c_str(),
                        cmdLine.data(),
                        nullptr,
                        nullptr,
                        FALSE,
                        EXTENDED_STARTUPINFO_PRESENT,
                        nullptr,
                        realTemp.c_str(),
                        &siex.StartupInfo,
                        &pi);
                }
                DeleteProcThreadAttributeList(attrList);
                if (created)
                {
                    CloseHandle(pi.hThread);
                    CloseHandle(pi.hProcess);
                    return true;
                }
            }
        }

        // Fallback if breakaway attribute is unsupported
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        if (CreateProcessW(tempExe.c_str(), cmdLine.data(), nullptr, nullptr, FALSE,
                           0, nullptr, realTemp.c_str(), &si, &pi))
        {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            return true;
        }

        DeleteFileW(tempExe.c_str());
        return false;
    }

    std::wstring BuildScanDetailsText(const ScanResult& scan)
    {
        std::wstring text;
        auto addLine = [&](const std::wstring& line) {
            if (!text.empty())
                text += L"\n";
            text += L"• " + line;
        };

        if (scan.zenoRunning || scan.kugouPluginRunning)
            addLine(L"正在运行的进程：Zeno.exe / kugou-timeline.exe（将先安全退出并还原任务栏）");
        if (scan.explorerHasZenoDll)
            addLine(L"资源管理器注入模块：ExplorerTAP.dll / ExplorerHooks.dll（将短暂重启 Explorer 以彻底卸载）");
        for (const auto& dir : scan.portableDirs)
            addLine(L"便携版程序目录与配置：" + dir.wstring());
        for (const auto& pkg : scan.msixFullNames)
            addLine(L"MSIX 应用包：" + pkg);
        for (const auto& pkgDir : scan.msixPackageDataDirs)
            addLine(L"MSIX 数据目录：" + pkgDir.wstring());
        if (scan.hasExecutionAlias)
            addLine(L"应用执行别名：%LOCALAPPDATA%\\Microsoft\\WindowsApps\\zeno.exe");
        if (!scan.userCerts.empty() || !scan.machineCerts.empty())
            addLine(L"自签名代码签名证书：CN=Zeno（受信任根证书 / 受信任人存储）");
        if (scan.hasScheduledTask)
            addLine(L"开机自启动计划任务：\\Zeno");
        if (scan.hasRunKey || scan.hasStartupApproved)
            addLine(L"开机自启动注册表项：HKCU\\...\\Run\\Zeno 及 StartupApproved");
        if (scan.hasNotifyIconSettings)
            addLine(L"系统托盘图标残留设置：NotifyIconSettings");
        if (scan.hasLyricsDataDir)
            addLine(L"歌词设置、手动歌词与封面缓存：%APPDATA%\\TaskbarLyricsLite");
        if (scan.hasTempDllDir)
            addLine(L"临时注入 DLL 缓存：%TEMP%\\Zeno");
        if (scan.hasCrashDumps)
            addLine(L"崩溃转储文件：%LOCALAPPDATA%\\CrashDumps\\Zeno*");
        if (!scan.shortcuts.empty())
            addLine(L"指向 Zeno 的快捷方式：" + std::to_wstring(scan.shortcuts.size()) + L" 个");
        if (scan.selfInPortableDir)
            addLine(L"卸载完成后自动删除卸载程序自身及空安装目录");

        if (text.empty())
            text = L"未在当前系统中检测到明显的 Zeno 文件或注册表项，继续执行仍将进行一次全面扫描清理。";
        return text;
    }

    HRESULT CALLBACK ConfirmDialogCallback(HWND hwnd, UINT msg, WPARAM, LPARAM, LONG_PTR refData)
    {
        if (msg == TDN_CREATED && refData != 0)
        {
            SendMessageW(hwnd, TDM_SET_BUTTON_ELEVATION_REQUIRED_STATE, kBtnUninstall, TRUE);
        }
        return S_OK;
    }

    bool ShowConfirmDialog(const ScanResult& scan, bool needElevation)
    {
        const std::wstring details = BuildScanDetailsText(scan);
        const std::wstring content =
            needElevation
                ? L"将彻底移除 Zeno 程序文件、性能监控历史流量、歌词配置与封面缓存、开机自启动、注册表项、快捷方式及本地计算机自签名证书（需管理员权限）。"
                : L"将彻底移除 Zeno 程序文件、性能监控历史流量、歌词配置与封面缓存、开机自启动、临时注入 DLL、注册表项及快捷方式，不留任何残留。";

        TASKDIALOG_BUTTON buttons[] = {
            { kBtnUninstall, L"彻底卸载 Zeno" },
            { kBtnCancel, L"取消" },
        };

        TASKDIALOGCONFIG cfg{};
        cfg.cbSize = sizeof(cfg);
        cfg.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_EXPAND_FOOTER_AREA;
        cfg.pszWindowTitle = L"卸载 Zeno";
        cfg.pszMainIcon = TD_WARNING_ICON;
        cfg.pszMainInstruction = L"确认彻底卸载 Zeno？";
        cfg.pszContent = content.c_str();
        cfg.pszExpandedInformation = details.c_str();
        cfg.pszExpandedControlText = L"隐藏清理详情";
        cfg.pszCollapsedControlText = L"查看将清理的项目";
        cfg.pButtons = buttons;
        cfg.cButtons = static_cast<UINT>(std::size(buttons));
        cfg.nDefaultButton = kBtnCancel;
        cfg.pfCallback = ConfirmDialogCallback;
        cfg.lpCallbackData = needElevation ? 1 : 0;

        int clicked = kBtnCancel;
        if (SUCCEEDED(TaskDialogIndirect(&cfg, &clicked, nullptr, nullptr)))
            return clicked == kBtnUninstall;

        // Fallback to standard MessageBox if TaskDialog fails
        return MessageBoxW(nullptr, (content + L"\n\n" + details).c_str(), L"卸载 Zeno",
                           MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) == IDYES;
    }

    void ShowCompletionDialog(const UninstallReport& report)
    {
        std::wstring summary = report.failedPaths.empty() && report.deferredRebootPaths.empty()
            ? L"Zeno 已从您的计算机中移除。\n"
            : L"Zeno 卸载已执行，仍有文件未立即删除。\n";
        summary += L"\n• 已清理文件与目录项：" + std::to_wstring(report.filesOrDirsRemoved);
        summary += L"\n• 已清理注册表与托盘缓存项：" + std::to_wstring(report.regItemsRemoved);
        if (report.msixRemoved > 0)
            summary += L"\n• 已卸载 MSIX 应用包：" + std::to_wstring(report.msixRemoved);
        if (report.certsRemoved > 0)
            summary += L"\n• 已移除自签名证书：" + std::to_wstring(report.certsRemoved);
        if (report.shortcutsRemoved > 0)
            summary += L"\n• 已删除快捷方式：" + std::to_wstring(report.shortcutsRemoved);
        if (report.restartedExplorer)
            summary += L"\n• 已重启资源管理器并释放全部注入模块";
        if (report.scheduledSelfDelete)
            summary += L"\n• 关闭本窗口后将自动清除卸载程序自身及空目录";

        std::wstring footer;
        if (!report.warnings.empty())
        {
            for (const auto& w : report.warnings)
                footer += L"⚠ " + w + L"\n";
        }
        if (!report.deferredRebootPaths.empty())
        {
            footer += L"⚠ 有 " + std::to_wstring(report.deferredRebootPaths.size()) +
                      L" 个被系统占用的文件已登记在下次重启时自动删除。";
        }

        if (!report.failedPaths.empty())
        {
            footer += L"\n⚠ 以下项目删除失败，请关闭占用程序后手动删除：";
            for (size_t i = 0; i < report.failedPaths.size() && i < 5; ++i)
                footer += L"\n" + report.failedPaths[i];
            if (report.failedPaths.size() > 5)
                footer += L"\n等共 " + std::to_wstring(report.failedPaths.size()) + L" 项";
        }

        TASKDIALOGCONFIG cfg{};
        cfg.cbSize = sizeof(cfg);
        cfg.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION;
        cfg.dwCommonButtons = TDCBF_OK_BUTTON;
        cfg.pszWindowTitle = L"卸载 Zeno";
        cfg.pszMainIcon = footer.empty() ? TD_INFORMATION_ICON : TD_WARNING_ICON;
        cfg.pszMainInstruction = L"Zeno 卸载完成";
        cfg.pszContent = summary.c_str();
        if (!footer.empty())
            cfg.pszFooter = footer.c_str();

        if (FAILED(TaskDialogIndirect(&cfg, nullptr, nullptr, nullptr)))
        {
            MessageBoxW(nullptr, (summary + (footer.empty() ? L"" : L"\n\n" + footer)).c_str(),
                        L"卸载 Zeno", MB_OK | MB_ICONINFORMATION);
        }
    }

    Options ParseCommandLine()
    {
        Options opt;
        int argc = 0;
        LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
        if (!argv)
            return opt;

        for (int i = 1; i < argc; ++i)
        {
            const std::wstring_view arg = argv[i];
            if (_wcsicmp(arg.data(), L"/S") == 0 ||
                _wcsicmp(arg.data(), L"--silent") == 0 ||
                _wcsicmp(arg.data(), L"-s") == 0)
            {
                opt.silent = true;
            }
            else if (_wcsicmp(arg.data(), L"--machine-cleanup") == 0)
            {
                opt.machineCleanup = true;
            }
            else if (_wcsicmp(arg.data(), L"--no-restart-explorer") == 0)
            {
                opt.noRestartExplorer = true;
            }
            else if (_wcsicmp(arg.data(), L"--temp-self-delete") == 0)
            {
                opt.tempSelfDelete = true;
            }
            else if ((_wcsicmp(arg.data(), L"--dir") == 0 || _wcsicmp(arg.data(), L"-d") == 0) && i + 1 < argc)
            {
                opt.explicitDir = argv[++i];
            }
        }
        LocalFree(argv);
        return opt;
    }
} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int)
{
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    INITCOMMONCONTROLSEX icc{};
    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_STANDARD_CLASSES;
    InitCommonControlsEx(&icc);

    const HRESULT coHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    const Options opt = ParseCommandLine();

    if (opt.machineCleanup)
    {
        if (IsElevated())
            RunMachineCleanup();
        if (SUCCEEDED(coHr))
            CoUninitialize();
        return 0;
    }

    // When launched from MSIX (e.g. Start Menu "Uninstall Zeno"), trampoline to an
    // unpackaged copy in real %LOCALAPPDATA%\Temp before scanning or uninstalling.
    if (!opt.tempSelfDelete && IsRunningPackaged())
    {
        if (RelaunchDetachedFromMsix(opt))
        {
            if (SUCCEEDED(coHr))
                CoUninitialize();
            return 0;
        }
    }

    const ScanResult scan = ScanSystem(opt);
    const bool needElevation = !scan.machineCerts.empty() && !IsElevated();

    if (!opt.silent)
    {
        if (!ShowConfirmDialog(scan, needElevation))
        {
            if (opt.tempSelfDelete)
                ScheduleSelfDelete(GetSelfExePath());
            if (SUCCEEDED(coHr))
                CoUninitialize();
            return 0;
        }
    }

    const UninstallReport report = ExecuteUninstall(scan, opt);

    if (!opt.silent)
        ShowCompletionDialog(report);

    if (report.scheduledSelfDelete)
        ScheduleSelfDelete(GetSelfExePath());

    if (SUCCEEDED(coHr))
        CoUninitialize();
    return 0;
}
