#include "helper/Process.h"

#include "helper/Util.h"

#include <bcrypt.h>
#include <psapi.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <filesystem>

namespace fs = std::filesystem;

namespace dd::helper
{
    namespace
    {
        // Layouts of the x64 NtQuerySystemInformation(SystemProcessInformation) records.
        struct SystemThreadInformation
        {
            LARGE_INTEGER kernelTime;
            LARGE_INTEGER userTime;
            LARGE_INTEGER createTime;
            ULONG         waitTime;
            PVOID         startAddress;
            HANDLE        uniqueProcess;
            HANDLE        uniqueThread;
            LONG          priority;
            LONG          basePriority;
            ULONG         contextSwitches;
            ULONG         threadState;
            ULONG         waitReason;
        };
        static_assert(sizeof(SystemThreadInformation) == 0x50);

        struct SystemProcessInformation
        {
            ULONG         nextEntryOffset;
            ULONG         numberOfThreads;
            std::uint8_t  reserved1[0x48];
            HANDLE        uniqueProcessId;
            std::uint8_t  reserved2[0xA8];
            // SystemThreadInformation threads[numberOfThreads] follows at 0x100
        };
        static_assert(offsetof(SystemProcessInformation, uniqueProcessId) == 0x50);
        static_assert(sizeof(SystemProcessInformation) == 0x100);

        using NtQuerySystemInformationFn = LONG(NTAPI*)(ULONG, PVOID, ULONG, PULONG);
        using NtQueryInformationThreadFn = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);

        FARPROC NtProc(const char* name) { return GetProcAddress(GetModuleHandleW(L"ntdll.dll"), name); }

        // "\Device\HarddiskVolume3\Games\x.dll" -> "C:\Games\x.dll"
        std::wstring DevicePathToDos(const std::wstring& path)
        {
            wchar_t drives[512]{};
            if (!GetLogicalDriveStringsW(511, drives))
                return path;
            for (const wchar_t* drive = drives; *drive; drive += wcslen(drive) + 1) {
                const std::wstring letter(drive, 2);  // "C:"
                wchar_t            device[MAX_PATH]{};
                if (!QueryDosDeviceW(letter.c_str(), device, MAX_PATH))
                    continue;
                const std::wstring prefix = device;
                if (path.size() > prefix.size() && StartsWithI(path, prefix) && path[prefix.size()] == L'\\')
                    return letter + path.substr(prefix.size());
            }
            return path;
        }

        std::wstring FileVersion(const std::wstring& file)
        {
            DWORD       handle = 0;
            const DWORD size = GetFileVersionInfoSizeW(file.c_str(), &handle);
            if (!size)
                return {};
            std::vector<std::uint8_t> data(size);
            VS_FIXEDFILEINFO*         info = nullptr;
            UINT                      length = 0;
            if (!GetFileVersionInfoW(file.c_str(), 0, size, data.data()) ||
                !VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&info), &length) || !info) {
                return {};
            }
            return Format(L"%u.%u.%u.%u", HIWORD(info->dwFileVersionMS), LOWORD(info->dwFileVersionMS),
                          HIWORD(info->dwFileVersionLS), LOWORD(info->dwFileVersionLS));
        }

        bool InList(const std::wstring& name, std::initializer_list<const wchar_t*> list)
        {
            for (const wchar_t* item : list) {
                if (EqualsI(name, item))
                    return true;
            }
            return false;
        }
    }

    bool ReadMemory(HANDLE process, std::uint64_t address, void* out, std::size_t size)
    {
        SIZE_T read = 0;
        return ReadProcessMemory(process, reinterpret_cast<LPCVOID>(address), out, size, &read) && read == size;
    }

    // Reads the PE CodeView (RSDS) debug record from target process memory: "<GUID>-<age> <pdbName>".
    std::wstring ReadModulePdbId(HANDLE process, std::uint64_t base, std::uint64_t size)
    {
        if (!base || size < sizeof(IMAGE_DOS_HEADER) + sizeof(IMAGE_NT_HEADERS64))
            return {};
        IMAGE_DOS_HEADER dos{};
        if (!ReadMemory(process, base, &dos, sizeof(dos)) || dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew < 0 ||
            static_cast<std::uint64_t>(dos.e_lfanew) + sizeof(IMAGE_NT_HEADERS64) > size)
            return {};
        IMAGE_NT_HEADERS64 nt{};
        if (!ReadMemory(process, base + static_cast<std::uint64_t>(dos.e_lfanew), &nt, sizeof(nt)) ||
            nt.Signature != IMAGE_NT_SIGNATURE || nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC)
            return {};
        const auto& dir = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];
        if (!dir.VirtualAddress || dir.Size < sizeof(IMAGE_DEBUG_DIRECTORY) ||
            static_cast<std::uint64_t>(dir.VirtualAddress) + dir.Size > size)
            return {};
        const std::size_t count = std::min<std::size_t>(dir.Size / sizeof(IMAGE_DEBUG_DIRECTORY), 16);
        for (std::size_t i = 0; i < count; ++i) {
            IMAGE_DEBUG_DIRECTORY entry{};
            if (!ReadMemory(process, base + dir.VirtualAddress + i * sizeof(entry), &entry, sizeof(entry)))
                break;
            if (entry.Type != IMAGE_DEBUG_TYPE_CODEVIEW || !entry.AddressOfRawData || entry.SizeOfData < 25 ||
                entry.SizeOfData > 512 || static_cast<std::uint64_t>(entry.AddressOfRawData) + entry.SizeOfData > size)
                continue;
            std::vector<std::uint8_t> cv(entry.SizeOfData);
            if (!ReadMemory(process, base + entry.AddressOfRawData, cv.data(), cv.size()))
                continue;
            if (std::memcmp(cv.data(), "RSDS", 4) != 0)
                continue;
            GUID          guid{};
            std::uint32_t age = 0;
            std::memcpy(&guid, cv.data() + 4, sizeof(guid));
            std::memcpy(&age, cv.data() + 20, sizeof(age));
            const char* rawName = reinterpret_cast<const char*>(cv.data() + 24);
            const std::size_t maxLen = cv.size() - 24;
            const std::size_t len = strnlen(rawName, maxLen);
            std::wstring pdbName = Wide(std::string_view(rawName, len));
            const std::size_t slash = pdbName.find_last_of(L"\\/");
            if (slash != std::wstring::npos)
                pdbName = pdbName.substr(slash + 1);
            return Format(L"%08X%04X%04X%02X%02X%02X%02X%02X%02X%02X%02X-%u%s%s", guid.Data1, guid.Data2, guid.Data3,
                          guid.Data4[0], guid.Data4[1], guid.Data4[2], guid.Data4[3], guid.Data4[4], guid.Data4[5],
                          guid.Data4[6], guid.Data4[7], age, pdbName.empty() ? L"" : L" ", pdbName.c_str());
        }
        return {};
    }

    // Computes lowercase SHA-256 hex digest of a file on disk using Windows CNG (called only at capture time for suspects).
    std::wstring FileSha256(const std::wstring& path)
    {
        if (path.empty())
            return {};
        HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (file == INVALID_HANDLE_VALUE)
            return {};
        BCRYPT_ALG_HANDLE  alg = nullptr;
        BCRYPT_HASH_HANDLE hash = nullptr;
        std::wstring       out;
        if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0) {
            DWORD objSize = 0, cbData = 0;
            if (BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&objSize), sizeof(objSize), &cbData, 0) == 0) {
                std::vector<std::uint8_t> obj(objSize);
                if (BCryptCreateHash(alg, &hash, obj.data(), objSize, nullptr, 0, 0) == 0) {
                    std::uint8_t buf[65536];
                    DWORD        read = 0;
                    bool         ok = true;
                    while (ReadFile(file, buf, sizeof(buf), &read, nullptr) && read > 0) {
                        if (BCryptHashData(hash, buf, read, 0) != 0) {
                            ok = false;
                            break;
                        }
                    }
                    std::uint8_t digest[32]{};
                    if (ok && BCryptFinishHash(hash, digest, sizeof(digest), 0) == 0) {
                        wchar_t hex[65]{};
                        for (int i = 0; i < 32; ++i)
                            swprintf_s(hex + i * 2, 3, L"%02x", digest[i]);
                        out.assign(hex, 64);
                    }
                    BCryptDestroyHash(hash);
                }
            }
            BCryptCloseAlgorithmProvider(alg, 0);
        }
        CloseHandle(file);
        return out;
    }

    std::wstring ProcessImagePath(HANDLE process)
    {
        std::wstring buffer(32768, L'\0');
        DWORD        size = static_cast<DWORD>(buffer.size());
        if (!QueryFullProcessImageNameW(process, 0, buffer.data(), &size))
            return {};
        buffer.resize(size);
        return buffer;
    }

    std::wstring ModNameFromPath(const std::wstring& realPath, const std::wstring& gamePath, const std::wstring& gameDir)
    {
        const std::wstring lower = Lower(realPath);
        const std::size_t  mods = lower.rfind(L"\\mods\\");
        if (mods != std::wstring::npos) {
            const std::size_t start = mods + 6;
            const std::size_t end = realPath.find(L'\\', start);
            if (end != std::wstring::npos && end > start)
                return realPath.substr(start, end - start);
        }
        if (lower.find(L"\\overwrite\\") != std::wstring::npos)
            return L"Overwrite";
        if (realPath.empty() || gamePath.empty() || EqualsI(realPath, gamePath))
            return {};
        if (!gameDir.empty()) {
            std::wstring dir = gameDir;
            if (dir.back() != L'\\' && dir.back() != L'/')
                dir.push_back(L'\\');
            if (StartsWithI(realPath, dir))
                return {};
        }
        // Custom staging folder without a "\mods\" segment (e.g. Vortex staging on another folder): strip the file's
        // relative path under Data\ (or the game folder) from realPath and take its parent folder name.
        std::wstring lowGame = Lower(gamePath);
        std::replace(lowGame.begin(), lowGame.end(), L'/', L'\\');
        std::wstring rel;
        if (const std::size_t data = lowGame.rfind(L"\\data\\"); data != std::wstring::npos)
            rel = lowGame.substr(data + 6);
        else if (lowGame.starts_with(L"data\\"))
            rel = lowGame.substr(5);
        else if (!gameDir.empty()) {
            std::wstring dir = Lower(gameDir);
            std::replace(dir.begin(), dir.end(), L'/', L'\\');
            if (dir.back() != L'\\')
                dir.push_back(L'\\');
            if (lowGame.starts_with(dir))
                rel = lowGame.substr(dir.size());
        }
        if (rel.empty()) {
            const std::size_t slash = lowGame.find_last_of(L'\\');
            rel = slash == std::wstring::npos ? lowGame : lowGame.substr(slash + 1);
        }
        std::wstring lowReal = lower;
        std::replace(lowReal.begin(), lowReal.end(), L'/', L'\\');
        const std::wstring suffix = L"\\" + rel;
        if (rel.empty() || lowReal.size() <= suffix.size() ||
            lowReal.compare(lowReal.size() - suffix.size(), suffix.size(), suffix) != 0)
            return {};
        const std::size_t folderEnd = realPath.size() - suffix.size();
        const std::size_t folderStart = realPath.find_last_of(L"\\/", folderEnd - 1);
        if (folderStart == std::wstring::npos || folderStart <= 2 || folderStart + 1 >= folderEnd)
            return {};
        const std::wstring candidate = realPath.substr(folderStart + 1, folderEnd - folderStart - 1);
        if (InList(candidate, { L"data", L"mods", L"plugins", L"skse", L"f4se", L"sfse", L"skyrim", L"skyrim special edition",
                                L"skyrim vr", L"skyrimvr", L"fallout 4", L"fallout4", L"fallout 4 vr", L"starfield", L"steamapps",
                                L"common", L"users", L"windows" }))
            return {};
        return candidate;
    }

    std::wstring ResolveHardlinkOutside(const std::wstring& path, const std::wstring& gameDir)
    {
        if (path.size() < 3 || path[1] != L':' || (path[2] != L'\\' && path[2] != L'/'))
            return {};
        std::wstring dir = gameDir;
        if (!dir.empty() && dir.back() != L'\\' && dir.back() != L'/')
            dir.push_back(L'\\');
        const std::wstring drive = path.substr(0, 2);
        std::wstring       buf(4096, L'\0');
        DWORD              len = static_cast<DWORD>(buf.size());
        HANDLE             h = FindFirstFileNameW(path.c_str(), 0, &len, buf.data());
        if (h == INVALID_HANDLE_VALUE && GetLastError() == ERROR_MORE_DATA && len > buf.size()) {
            buf.assign(len + 1, L'\0');
            len = static_cast<DWORD>(buf.size());
            h = FindFirstFileNameW(path.c_str(), 0, &len, buf.data());
        }
        if (h == INVALID_HANDLE_VALUE)
            return {};

        std::wstring fallback;
        for (;;) {
            const std::wstring link(buf.c_str());
            if (!link.empty() && link.front() == L'\\') {
                const std::wstring full = drive + link;
                if (!EqualsI(full, path) && (dir.empty() || !StartsWithI(full, dir)) &&
                    !StartsWithI(full, drive + L"\\Windows\\") && !StartsWithI(full, drive + L"\\$Recycle.Bin\\")) {
                    if (!ModNameFromPath(full).empty()) {
                        FindClose(h);
                        return full;
                    }
                    if (fallback.empty())
                        fallback = full;
                }
            }
            len = static_cast<DWORD>(buf.size());
            BOOL more = FindNextFileNameW(h, &len, buf.data());
            if (!more && GetLastError() == ERROR_MORE_DATA && len > buf.size()) {
                buf.assign(len + 1, L'\0');
                len = static_cast<DWORD>(buf.size());
                more = FindNextFileNameW(h, &len, buf.data());
            }
            if (!more)
                break;
        }
        FindClose(h);
        return fallback;
    }

    ModuleKind ClassifyModule(const Module& module, const std::wstring& gameDir, std::uint64_t exeBase)
    {
        const std::wstring& name = module.name;
        const std::wstring  path = Lower(module.path);

        if (module.base == exeBase)
            return ModuleKind::kGame;
        if (EqualsI(name, L"DumpDiver.dll"))
            return ModuleKind::kSelf;
        if (IsTestHarness(name))
            return ModuleKind::kTestHarness;

        if (InList(name, { L"ucrtbase.dll", L"vcruntime140.dll", L"vcruntime140_1.dll", L"msvcp140.dll",
                           L"msvcp140_1.dll", L"msvcp140_2.dll", L"msvcp140_atomic_wait.dll", L"concrt140.dll",
                           L"vcomp140.dll", L"msvcrt.dll", L"msvcp110.dll", L"msvcr110.dll", L"msvcp120.dll",
                           L"msvcr120.dll" }))  // Fallout 4 ships the 2012 runtime in its folder
            return ModuleKind::kRuntime;

        if (InList(name, { L"usvfs_x64.dll", L"usvfs_proxy_x64.dll" }))
            return ModuleKind::kModTool;

        if (StartsWithI(name, L"skse64_") || StartsWithI(name, L"sksevr_") || StartsWithI(name, L"f4se_") ||
            StartsWithI(name, L"f4sevr_") || StartsWithI(name, L"sfse_"))
            return ModuleKind::kScriptExtender;

        if (InList(name, { L"GameOverlayRenderer64.dll", L"DiscordHook64.dll", L"RTSSHooks64.dll", L"nvspcap64.dll",
                           L"graphics-hook64.dll", L"overlay64.dll", L"medal-hook64.dll", L"fraps64.dll",
                           L"action_x64.dll", L"bdcamvk64.dll", L"EOSOVH-Win64-Shipping.dll", L"GameBarPresenceWriter.dll",
                           L"OverwolfOverlay64.dll", L"owclient.dll", L"OWExplorer.dll", L"TwitchNativeOverlay64.dll",
                           L"k_fps64.dll" }))
            return ModuleKind::kOverlay;

        if (InList(name, { L"MpOav.dll", L"amsi.dll" }))
            return ModuleKind::kSystem;

        const bool inGameDir = !gameDir.empty() && StartsWithI(module.path, gameDir);
        const bool graphicsName =
            InList(name, { L"d3d11.dll", L"dxgi.dll", L"d3d12.dll", L"d3d9.dll", L"d3d12core.dll", L"d3d11on12.dll",
                           L"d3d10warp.dll", L"dxcore.dll", L"d3dcompiler_47.dll", L"d3dcompiler_46e.dll",
                           L"d3dcompiler_43.dll", L"dxcompiler.dll", L"dxil.dll", L"d3dscache.dll",
                           L"nvapi64.dll", L"nvapi64_impl.dll", L"nvwgf2umx.dll", L"nvldumdx.dll", L"nvd3dumx.dll",
                           L"nvgpucomp64.dll", L"nvppex.dll", L"nvmessagebus.dll", L"nvmemmapstoragex.dll",
                           L"nvcuda64.dll", L"nvdxgdmal64.dll", L"nvobjectloader64.dll", L"_nvngx.dll",
                           L"nvtelemetryapi64.dll", L"nvtelemetrybridge64.dll",
                           L"atidxx64.dll", L"amdxx64.dll", L"amdxc64.dll", L"amdxcffx64.dll", L"amdvlk64.dll",
                           L"aticfx64.dll", L"amdihk64.dll", L"igd10iumd64.dll", L"igd12umd64.dll",
                           L"igd12dxva64.dll", L"igdgmm64.dll", L"igdusc64.dll", L"igc64.dll" });
        if (inGameDir && InList(name, { L"d3d11.dll", L"dxgi.dll", L"d3d12.dll", L"d3d9.dll" }))
            return ModuleKind::kGraphicsInjector;  // ENB, ReShade, DXVK, OptiScaler or similar
        if (StartsWithI(name, L"ReShade") || StartsWithI(name, L"enb") || StartsWithI(name, L"OptiScaler") ||
            StartsWithI(name, L"dlssg_to_fsr3") || StartsWithI(name, L"SpecialK") || StartsWithI(name, L"RenoDX") ||
            InList(name, { L"StarfieldUpscaler.dll", L"UpscalerBasePlugin.dll" }))
            return ModuleKind::kGraphicsInjector;
        if (graphicsName || path.find(L"\\driverstore\\") != std::wstring::npos)
            return ModuleKind::kGraphics;

        if (InList(name, { L"bink2w64.dll", L"binkw64.dll", L"steam_api64.dll", L"Galaxy64.dll", L"steamclient64.dll",
                           L"tier0_s64.dll", L"vstdlib_s64.dll", L"EOSSDK-Win64-Shipping.dll", L"flexExtRelease_x64.dll",
                           L"flexRelease_x64.dll", L"nvToolsExt64_1.dll", L"cudart64_75.dll", L"xinput1_3.dll",
                           L"x3daudio1_7.dll", L"xaudio2_7.dll", L"openvr_api.dll", L"flowchartx64.dll",
                           L"ssce5564.dll", L"libxess.dll", L"NRD.dll", L"NvLowLatencyVk.dll", L"DejaInsight.x64.dll",
                           L"libHttpClient.GDK.dll", L"XCurl.dll", L"amd_fidelityfx_dx12.dll", L"amd_fidelityfx_vk.dll",
                           L"amd_ags_x64.dll", L"ffx_fsr2_api_x64.dll",
                           L"dstorage.dll", L"dstoragecore.dll", L"clang_rt.asan_dynamic-x86_64.dll",
                           L"flexRelease_x64.dll", L"flexExtRelease_x64.dll" }) ||
            StartsWithI(name, L"GFSDK_") || StartsWithI(name, L"PhysX") || StartsWithI(name, L"sl.") ||
            StartsWithI(name, L"nvngx_") || StartsWithI(name, L"ffx_") || StartsWithI(name, L"cudart64_"))
            return ModuleKind::kGameLibrary;

        wchar_t windowsDir[MAX_PATH]{};
        GetWindowsDirectoryW(windowsDir, MAX_PATH);
        if (windowsDir[0] && StartsWithI(module.path, windowsDir))
            return ModuleKind::kSystem;

        if (inGameDir || !module.modName.empty())
            return ModuleKind::kPlugin;
        return ModuleKind::kOther;
    }

    bool IsInfrastructure(ModuleKind kind)
    {
        switch (kind) {
        case ModuleKind::kSystem:
        case ModuleKind::kRuntime:
        case ModuleKind::kModTool:
        case ModuleKind::kScriptExtender:
        case ModuleKind::kSelf:
        case ModuleKind::kTestHarness:
            return true;
        default:
            return false;
        }
    }

    bool IsTestHarness(const std::wstring& name)
    {
        return EqualsI(name, L"ModTestProbe.dll");  // Mod Test Lab's in-game probe
    }

    // Plugins that change game records while the game runs (distributors, patchers, swappers). Broken data
    // that no plugin file can hold points at them.
    bool IsRuntimeRecordPatcher(const std::wstring& name)
    {
        return InList(name, { L"SkyPatcher.dll", L"po3_SpellPerkItemDistributor.dll", L"po3_KeywordItemDistributor.dll",
                              L"po3_BaseObjectSwapper.dll", L"po3_ItemDistributor.dll", L"FormListManipulator.dll",
                              L"po3_SpellPerkItemDistributorVR.dll", L"SkyPatcherVR.dll", L"FLM.dll",
                              L"BaseObjectSwapperSF.dll", L"SF_BaseObjectSwapper.dll", L"RealTimeFormPatcher.dll",
                              L"SpellPerkItemDistributorSF.dll", L"KeywordItemDistributorSF.dll",
                              L"FormListManipulatorSF.dll",
                              L"RobCo_Patcher.dll", L"SpellPerkItemDistributorF4.dll", L"BaseObjectSwapperF4.dll",
                              L"KeywordItemDistributorF4.dll", L"FormListManipulatorF4.dll" });
    }

    // The runtime patchers that can set an NPC's face template (the rest add keywords, items or swap objects).
    bool CanChangeNpcFaces(const std::wstring& name)
    {
        return InList(name, { L"SkyPatcher.dll", L"SkyPatcherVR.dll" });
    }

    bool IsShaderCompiler(const std::wstring& moduleName)
    {
        return ContainsI(moduleName, L"d3dcompiler") || EqualsI(moduleName, L"dxcompiler.dll") ||
               EqualsI(moduleName, L"dxil.dll") || EqualsI(moduleName, L"nvgpucomp64.dll") ||
               EqualsI(moduleName, L"amdxc64.dll") || EqualsI(moduleName, L"amdxcffx64.dll") ||
               EqualsI(moduleName, L"igc64.dll");
    }

    bool DecodeLock(std::uint64_t raw, std::uint32_t& owner, std::uint32_t& count, bool& readWrite)
    {
        return DecodeLockFor(Game::kSkyrim, raw, owner, count, readWrite);
    }

    bool DecodeLockFor(Game game, std::uint64_t raw, std::uint32_t& owner, std::uint32_t& count, bool& readWrite)
    {
        owner = static_cast<std::uint32_t>(raw);
        const auto high = static_cast<std::uint32_t>(raw >> 32);
        if (owner == 0 || (owner & 3) != 0)
            return false;  // thread ids are multiples of 4
        if (game == Game::kStarfield) {
            if (owner >= 0x1000000u)
                return false;
            // Creation Engine 2 (Starfield):
            //   BSReadWriteLock: bits 22..31 = active write count (+0x00400000), bits 12..21 = waiting writers, bits 0..11 = readers.
            //   BSSpinLock:      bit 16 (0x00010000) = acquired, bits 17..30 (+0x00020000) = nested count, bits 0..15 = waiters, bit 31 = 0.
            if (high & 0xFFC00000u) {
                const std::uint32_t writes = high >> 22;
                const std::uint32_t waiters = (high >> 12) & 0x3FFu;
                const std::uint32_t readers = high & 0xFFFu;
                if (writes < 1 || writes >= 0x100u || waiters >= 0x100u || readers >= 0x400u)
                    return false;
                count = writes;
                readWrite = true;
                return true;
            }
            if ((high & 0x80000000u) == 0 && (high & 0x00010000u) != 0) {
                const std::uint32_t nested = (high >> 17) & 0x3FFFu;
                const std::uint32_t waiters = high & 0xFFFFu;
                if (nested >= 0x100u || waiters >= 0x100u)
                    return false;
                count = 1u + nested;
                readWrite = false;
                return true;
            }
            return false;
        }
        if (high & 0x80000000u) {
            count = high & 0x7FFFFFFFu;
            readWrite = true;
            return count <= 0xFFFF;  // 0: the writer flag left behind by an unlock in the wrong order
        }
        count = high;
        readWrite = false;
        return count >= 1 && count <= 0xFFFF;
    }

    bool LooksLikeReadWriteLock(std::uint64_t raw)
    {
        return LooksLikeReadWriteLockFor(Game::kSkyrim, raw);
    }

    bool LooksLikeReadWriteLockFor(Game game, std::uint64_t raw)
    {
        const auto writer = static_cast<std::uint32_t>(raw);
        const auto word = static_cast<std::uint32_t>(raw >> 32);
        if (word == 0)
            return writer == 0 || game != Game::kStarfield;  // free
        if (game == Game::kStarfield) {
            const std::uint32_t writes = word >> 22;
            const std::uint32_t waiters = (word >> 12) & 0x3FFu;
            const std::uint32_t readers = word & 0xFFFu;
            if (writes != 0)
                return writes < 0x100u && waiters < 0x100u && readers < 0x400u && writer != 0 && writer < 0x1000000u && (writer & 3) == 0;
            // Read-held (or writers queued behind readers): UnlockWrite clears owner before clearing write bits.
            return writer == 0 && waiters < 0x100u && readers < 0x400u;
        }
        if (word & 0x70000000)
            return false;                 // bits the game never sets: the wait can never succeed
        const std::uint32_t count = word & 0x0FFFFFFF;
        if (word & 0x80000000)            // held for writing: an owner thread and a small count
            return count >= 1 && count < 0x10000 && writer != 0 && writer < 0x1000000 && (writer & 3) == 0;
        return count < 0x10000;           // held for reading
    }

    bool IsBlameable(ModuleKind kind)
    {
        switch (kind) {
        case ModuleKind::kPlugin:
        case ModuleKind::kGraphicsInjector:
        case ModuleKind::kOverlay:
        case ModuleKind::kOther:
            return true;
        default:
            return false;
        }
    }

    const char* KindName(ModuleKind kind)
    {
        switch (kind) {
        case ModuleKind::kGame:
            return "game";
        case ModuleKind::kSystem:
            return "windows";
        case ModuleKind::kRuntime:
            return "runtime";
        case ModuleKind::kGraphics:
            return "graphics";
        case ModuleKind::kGraphicsInjector:
            return "graphics-injector";
        case ModuleKind::kOverlay:
            return "overlay";
        case ModuleKind::kScriptExtender:
            return "script-extender";
        case ModuleKind::kGameLibrary:
            return "game-library";
        case ModuleKind::kModTool:
            return "mod-manager";
        case ModuleKind::kSelf:
            return "dump-diver";
        case ModuleKind::kTestHarness:
            return "test-harness";
        case ModuleKind::kPlugin:
            return "plugin";
        default:
            return "other";
        }
    }

    std::vector<Module> EnumerateModules(HANDLE process, const std::wstring& exePath)
    {
        std::vector<Module>  modules;
        std::vector<HMODULE> handles(1024);
        DWORD                needed = 0;
        for (;;) {
            if (!EnumProcessModulesEx(process, handles.data(), static_cast<DWORD>(handles.size() * sizeof(HMODULE)),
                                      &needed, LIST_MODULES_64BIT))
                return modules;
            if (needed <= handles.size() * sizeof(HMODULE))
                break;
            handles.resize(needed / sizeof(HMODULE) + 64);
        }
        handles.resize(needed / sizeof(HMODULE));

        const std::wstring gameDir = fs::path(exePath).parent_path().wstring() + L"\\";
        std::uint64_t      exeBase = 0;

        for (HMODULE handle : handles) {
            Module       module;
            MODULEINFO   info{};
            std::wstring buffer(32768, L'\0');
            if (!GetModuleInformation(process, handle, &info, sizeof(info)))
                continue;
            module.base = reinterpret_cast<std::uint64_t>(info.lpBaseOfDll);
            module.size = info.SizeOfImage;
            DWORD n = GetModuleFileNameExW(process, handle, buffer.data(), static_cast<DWORD>(buffer.size()));
            module.path.assign(buffer.c_str(), n);
            n = GetMappedFileNameW(process, info.lpBaseOfDll, buffer.data(), static_cast<DWORD>(buffer.size()));
            module.realPath = n ? DevicePathToDos(std::wstring(buffer.c_str(), n)) : module.path;
            module.name = fs::path(module.path).filename().wstring();
            module.modName = ModNameFromPath(module.realPath, module.path, gameDir);
            if (module.modName.empty() && StartsWithI(module.realPath, gameDir)) {
                const std::wstring staged = ResolveHardlinkOutside(module.realPath, gameDir);
                if (!staged.empty()) {
                    module.realPath = staged;
                    module.modName = ModNameFromPath(module.realPath, module.path, gameDir);
                }
            }
            module.version = FileVersion(module.realPath);
            if (exeBase == 0 && EqualsI(module.path, exePath))
                exeBase = module.base;
            modules.push_back(std::move(module));
        }
        if (!exeBase && !modules.empty())
            exeBase = modules.front().base;  // EnumProcessModules lists the executable first
        for (auto& module : modules) {
            module.kind = ClassifyModule(module, gameDir, exeBase);
            if (module.kind == ModuleKind::kPlugin || module.kind == ModuleKind::kGame ||
                module.kind == ModuleKind::kGraphicsInjector || module.kind == ModuleKind::kScriptExtender ||
                module.kind == ModuleKind::kSelf) {
                module.pdbId = ReadModulePdbId(process, module.base, module.size);
            }
        }
        return modules;
    }

    std::vector<SystemThread> QuerySystemThreads(std::uint32_t pid)
    {
        std::vector<SystemThread> threads;
        static const auto query = reinterpret_cast<NtQuerySystemInformationFn>(NtProc("NtQuerySystemInformation"));
        if (!query)
            return threads;
        std::vector<std::uint8_t> buffer(1 << 20);
        for (int attempt = 0; attempt < 8; ++attempt) {
            ULONG      needed = 0;
            const LONG status = query(5 /*SystemProcessInformation*/, buffer.data(), static_cast<ULONG>(buffer.size()), &needed);
            if (status == 0)
                break;
            if (status != static_cast<LONG>(0xC0000004))  // STATUS_INFO_LENGTH_MISMATCH
                return threads;
            buffer.resize(std::max<std::size_t>(buffer.size() * 2, needed + 65536));
        }
        std::size_t offset = 0;
        for (;;) {
            const auto* process = reinterpret_cast<const SystemProcessInformation*>(buffer.data() + offset);
            if (static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(process->uniqueProcessId)) == pid) {
                const auto* entries = reinterpret_cast<const SystemThreadInformation*>(process + 1);
                for (ULONG i = 0; i < process->numberOfThreads; ++i) {
                    SystemThread t;
                    t.tid = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(entries[i].uniqueThread));
                    t.cpuTime100ns = static_cast<std::uint64_t>(entries[i].kernelTime.QuadPart + entries[i].userTime.QuadPart);
                    t.contextSwitches = entries[i].contextSwitches;
                    t.state = entries[i].threadState;
                    t.waitReason = entries[i].waitReason;
                    threads.push_back(t);
                }
                break;
            }
            if (!process->nextEntryOffset)
                break;
            offset += process->nextEntryOffset;
        }
        return threads;
    }

    std::vector<Section> ImageSections(HANDLE process, std::uint64_t base)
    {
        std::vector<Section> sections;
        IMAGE_DOS_HEADER     dos{};
        if (!ReadMemory(process, base, &dos, sizeof(dos)) || dos.e_magic != IMAGE_DOS_SIGNATURE)
            return sections;
        IMAGE_NT_HEADERS64 nt{};
        if (!ReadMemory(process, base + static_cast<std::uint64_t>(dos.e_lfanew), &nt, sizeof(nt)) ||
            nt.Signature != IMAGE_NT_SIGNATURE)
            return sections;
        const std::uint64_t first = base + static_cast<std::uint64_t>(dos.e_lfanew) +
                                    offsetof(IMAGE_NT_HEADERS64, OptionalHeader) + nt.FileHeader.SizeOfOptionalHeader;
        std::vector<IMAGE_SECTION_HEADER> headers(nt.FileHeader.NumberOfSections);
        if (headers.empty() || !ReadMemory(process, first, headers.data(), headers.size() * sizeof(IMAGE_SECTION_HEADER)))
            return sections;
        for (const auto& h : headers) {
            Section s;
            s.start = base + h.VirtualAddress;
            s.end = s.start + std::max<std::uint64_t>(h.Misc.VirtualSize, h.SizeOfRawData);
            s.writable = (h.Characteristics & IMAGE_SCN_MEM_WRITE) != 0;
            s.executable = (h.Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0;
            sections.push_back(s);
        }
        return sections;
    }

    std::uint64_t ThreadStartAddress(HANDLE thread)
    {
        static const auto query = reinterpret_cast<NtQueryInformationThreadFn>(NtProc("NtQueryInformationThread"));
        if (!query)
            return 0;
        PVOID start = nullptr;
        if (query(thread, 9 /*ThreadQuerySetWin32StartAddress*/, &start, sizeof(start), nullptr) != 0)
            return 0;
        return reinterpret_cast<std::uint64_t>(start);
    }

    // The committed part of a thread's stack, from its TEB (NT_TIB: StackBase at +8, StackLimit at +0x10).
    bool ThreadStack(HANDLE process, HANDLE thread, std::uint64_t& low, std::uint64_t& high)
    {
        static const auto query = reinterpret_cast<NtQueryInformationThreadFn>(NtProc("NtQueryInformationThread"));
        struct
        {
            LONG          exitStatus;
            std::uint64_t teb;
            std::uint64_t clientId[2];
            std::uint64_t affinity;
            LONG          priority;
            LONG          basePriority;
        } basic{};
        if (!query || query(thread, 0 /*ThreadBasicInformation*/, &basic, sizeof(basic), nullptr) != 0 || !basic.teb)
            return false;
        std::uint64_t tib[2]{};
        if (!ReadMemory(process, basic.teb + 8, tib, sizeof(tib)) || tib[1] >= tib[0])
            return false;
        high = tib[0];
        low = tib[1];
        return true;
    }

    std::wstring ThreadName(HANDLE thread)
    {
        PWSTR description = nullptr;
        if (FAILED(GetThreadDescription(thread, &description)) || !description)
            return {};
        std::wstring name = description;
        LocalFree(description);
        return name;
    }

    namespace
    {
        struct WindowSearch
        {
            DWORD pid;
            HWND  best;
            LONG  bestArea;
        };

        BOOL CALLBACK FindWindowCallback(HWND hwnd, LPARAM param)
        {
            auto* search = reinterpret_cast<WindowSearch*>(param);
            DWORD pid = 0;
            GetWindowThreadProcessId(hwnd, &pid);
            if (pid != search->pid || GetWindow(hwnd, GW_OWNER) || !IsWindowVisible(hwnd))
                return TRUE;
            wchar_t className[64]{};
            GetClassNameW(hwnd, className, 64);
            if (wcscmp(className, L"#32770") == 0)
                return TRUE;  // a dialog, not the game window
            RECT rect{};
            GetWindowRect(hwnd, &rect);
            const LONG area = (rect.right - rect.left) * (rect.bottom - rect.top);
            if (!search->best || area > search->bestArea) {
                search->best = hwnd;
                search->bestArea = area;
            }
            return TRUE;
        }
    }

    HWND FindGameWindow(std::uint32_t pid)
    {
        WindowSearch search{ pid, nullptr, 0 };
        EnumWindows(&FindWindowCallback, reinterpret_cast<LPARAM>(&search));
        return search.best;
    }
}
