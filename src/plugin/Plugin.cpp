// Dump Diver - game plugin.
//
// The plugin only records; the helper process does all the work. It keeps a heartbeat
// (a task the game runs every 100 ms), the main thread id, which plugin queued each task
// that is running, and recent load/save events, all in shared memory that the helper can
// read even when every game thread is stuck. It touches no game code and no game
// structures, so one build loads on every runtime its script extender supports.

#include "plugin/Plugin.h"

#include "plugin/CrashCapture.h"
#include "plugin/LoadingScreen.h"
#include "plugin/LockWatch.h"
#include "plugin/Log.h"
#include "plugin/Menu.h"
#include "plugin/StarfieldRuntime.h"
#include "plugin/TaskTracking.h"

#include <intrin.h>
#include <shlobj.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <new>
#include <string>
#include <thread>

namespace fs = std::filesystem;

namespace dd::plugin
{
    namespace
    {
#if defined(DD_GAME_SKYRIM)
        constexpr Game           kGame = Game::kSkyrim;
        constexpr const wchar_t* kGameArg = L"skyrim";
#elif defined(DD_GAME_STARFIELD)
        constexpr Game           kGame = Game::kStarfield;
        constexpr const wchar_t* kGameArg = L"starfield";
#else
        constexpr Game           kGame = Game::kFallout4;
        constexpr const wchar_t* kGameArg = L"fallout4";
#endif

        struct Settings
        {
            bool          startHelper = true;
            bool          trackTasks = true;
            bool          trackLocks = true;
            std::uint32_t heartbeatMs = 100;
        };

        HANDLE               g_mapping = nullptr;
        Header*              g_shared = nullptr;
        Settings             g_settings;
        std::atomic<bool>    g_heartbeatQueued{ false };
        std::atomic<bool>    g_firstBeat{ true };
        std::atomic<bool>    g_savePending{ false };  // Skyrim: SKSE says when a save starts, not when it ends
        xse::TaskInterface*  g_tasks = nullptr;
        fs::path             g_ini;

        fs::path ModulePath(HMODULE module)
        {
            std::wstring buffer(32768, L'\0');
            const DWORD  n = GetModuleFileNameW(module, buffer.data(), static_cast<DWORD>(buffer.size()));
            buffer.resize(n);
            return buffer;
        }

        bool EqualsI(std::wstring_view a, std::wstring_view b)
        {
            if (a.size() != b.size())
                return false;
            for (std::size_t i = 0; i < a.size(); ++i) {
                if (std::towlower(a[i]) != std::towlower(b[i]))
                    return false;
            }
            return true;
        }

        // Documents\My Games\<game>\<SKSE|F4SE>, where the script extender keeps its logs.
        fs::path LoaderLogDir(const fs::path& exe)
        {
            wchar_t     overrideDir[32768];
            const DWORD n = GetEnvironmentVariableW(L"DUMPDIVER_LOGDIR", overrideDir, 32768);
            if (n && n < 32768)
                return overrideDir;  // the tests keep everything in their own folder

            const fs::path  gameDir = exe.parent_path();
            const wchar_t*  game = nullptr;
            std::error_code ec;
#if defined(DD_GAME_SKYRIM)
            if (EqualsI(exe.stem().native(), L"SkyrimVR"))
                game = L"Skyrim VR";
            else if (fs::exists(gameDir / L"Galaxy64.dll", ec))
                game = L"Skyrim Special Edition GOG";
            else
                game = L"Skyrim Special Edition";
            const wchar_t* loader = L"SKSE";
#elif defined(DD_GAME_STARFIELD)
            game = L"Starfield";
            const wchar_t* loader = L"SFSE";
#else
            game = EqualsI(exe.stem().native(), L"Fallout4VR") ? L"Fallout4VR" : L"Fallout4";
            const wchar_t* loader = L"F4SE";
#endif
            PWSTR documents = nullptr;
            if (FAILED(SHGetKnownFolderPath(FOLDERID_Documents, KF_FLAG_DEFAULT, nullptr, &documents)))
                return gameDir / L"Data" / loader / L"Plugins";
            fs::path dir = fs::path(documents) / L"My Games" / game / loader;
            CoTaskMemFree(documents);
            return dir;
        }

        std::uint32_t IniInt(const fs::path& ini, const wchar_t* section, const wchar_t* key, std::uint32_t fallback)
        {
            return GetPrivateProfileIntW(section, key, static_cast<INT>(fallback), ini.c_str());
        }

        std::wstring IniString(const fs::path& ini, const wchar_t* section, const wchar_t* key)
        {
            wchar_t     buffer[1024]{};
            const DWORD n = GetPrivateProfileStringW(section, key, L"", buffer, 1024, ini.c_str());
            std::wstring value(buffer, n);
            while (!value.empty() && (value.back() == L' ' || value.back() == L'\t'))
                value.pop_back();
            if (value.size() >= 2 && value.front() == L'"' && value.back() == L'"')
                value = value.substr(1, value.size() - 2);
            return value;
        }

        // "Ctrl+Shift+F10" -> MOD_CONTROL | MOD_SHIFT, VK_F10. Returns false for an empty or
        // unknown text.
        bool ParseHotkey(std::wstring text, std::uint32_t& modifiers, std::uint32_t& key)
        {
            modifiers = 0;
            key = 0;
            for (auto& c : text)
                c = static_cast<wchar_t>(std::towlower(c));
            std::size_t start = 0;
            while (start <= text.size()) {
                std::size_t end = text.find(L'+', start);
                if (end == std::wstring::npos)
                    end = text.size();
                std::wstring token = text.substr(start, end - start);
                while (!token.empty() && token.front() == L' ')
                    token.erase(token.begin());
                while (!token.empty() && token.back() == L' ')
                    token.pop_back();
                start = end + 1;
                if (token.empty())
                    continue;
                if (token == L"ctrl" || token == L"control")
                    modifiers |= MOD_CONTROL;
                else if (token == L"shift")
                    modifiers |= MOD_SHIFT;
                else if (token == L"alt")
                    modifiers |= MOD_ALT;
                else if (token == L"win")
                    modifiers |= MOD_WIN;
                else if (token.size() >= 2 && token[0] == L'f' && std::iswdigit(token[1])) {
                    const int n = _wtoi(token.c_str() + 1);
                    if (n < 1 || n > 24)
                        return false;
                    key = VK_F1 + static_cast<std::uint32_t>(n - 1);
                } else if (token.size() == 1 && (std::iswalpha(token[0]) || std::iswdigit(token[0])))
                    key = static_cast<std::uint32_t>(std::towupper(token[0]));
                else if (token == L"pause")
                    key = VK_PAUSE;
                else if (token == L"insert")
                    key = VK_INSERT;
                else if (token == L"delete")
                    key = VK_DELETE;
                else if (token == L"home")
                    key = VK_HOME;
                else if (token == L"end")
                    key = VK_END;
                else if (token == L"pageup")
                    key = VK_PRIOR;
                else if (token == L"pagedown")
                    key = VK_NEXT;
                else if (token == L"backspace")
                    key = VK_BACK;
                else
                    return false;
            }
            return key != 0;
        }

        // Fallout 4: Mod Configuration Menu saves what the player changes on Dump Diver's page to
        // Data\MCM\Settings\DumpDiver.ini; a value there wins over DumpDiver.ini. Empty on Skyrim.
        fs::path g_mcmSaved;

        // MCM's saved value for key, if it has one.
        bool McmValue(const wchar_t* section, const wchar_t* mcmKey, std::uint32_t& value)
        {
            if (g_mcmSaved.empty() || !mcmKey)
                return false;
            wchar_t     text[32]{};
            const DWORD n = GetPrivateProfileStringW(section, mcmKey, L"", text, 32, g_mcmSaved.c_str());
            if (!n)
                return false;
            wchar_t* end = nullptr;
            const unsigned long parsed = wcstoul(text, &end, 10);
            if (end == text)
                return false;
            value = static_cast<std::uint32_t>(parsed);
            return true;
        }

        // MCM's saved value, else DumpDiver.ini's, else the default.
        std::uint32_t Setting(const fs::path& ini, const wchar_t* section, const wchar_t* key, const wchar_t* mcmKey,
                              std::uint32_t fallback)
        {
            std::uint32_t value = 0;
            return McmValue(section, mcmKey, value) ? value : IniInt(ini, section, key, fallback);
        }

        // Options the helper reads from shared memory on every pass, so a change applies at once.
        struct LiveOption
        {
            const wchar_t*               key;
            const wchar_t*               mcmKey;
            std::uint32_t HelperSettings::*field;
            std::uint32_t                fallback;
            std::uint32_t                min;
            std::uint32_t                max;
        };
        constexpr std::uint32_t kAny = 0xFFFFFFFFu;
        constexpr LiveOption    kLiveOptions[] = {
            { L"FreezeSeconds", L"iFreezeSeconds", &HelperSettings::freezeSeconds, 10, 3, 600 },
            { L"LoadingSeconds", L"iLoadingSeconds", &HelperSettings::loadingSeconds, 120, 10, 3600 },
            { L"LoadingScreenSeconds", L"iLoadingScreenSeconds", &HelperSettings::loadingScreenSeconds, 180, 1, 3600 },
            { L"LoadingScreenAdaptive", L"bLoadingScreenAdaptive", &HelperSettings::loadingScreenAdaptive, 1, 0, kAny },
            { L"FreezePrompt", L"bFreezePrompt", &HelperSettings::freezePrompt, 1, 0, kAny },
            { L"WriteDump", L"bWriteDump", &HelperSettings::writeDump, 1, 0, kAny },
            { L"KeepRecoveredStalls", L"bKeepRecoveredStalls", &HelperSettings::keepRecovered, 0, 0, kAny },
            { L"MaxReports", L"iMaxReports", &HelperSettings::maxReports, 20, 1, 1000 },
        };

        std::uint32_t LiveValue(const fs::path& ini, const LiveOption& o)
        {
            return std::clamp<std::uint32_t>(Setting(ini, L"Freeze", o.key, o.mcmKey, o.fallback), o.min, o.max);
        }

        void LoadSettings(const fs::path& ini, HelperSettings& helper, const fs::path& defaultOutput)
        {
            g_settings.startHelper = IniInt(ini, L"General", L"StartHelper", 1) != 0;
            g_settings.trackTasks = Setting(ini, L"General", L"TrackTasks", L"bTrackTasks", 1) != 0;
            g_settings.trackLocks = Setting(ini, L"General", L"TrackLocks", L"bTrackLocks", 1) != 0;
            g_settings.heartbeatMs = std::clamp<std::uint32_t>(IniInt(ini, L"General", L"HeartbeatMs", 100), 20, 1000);

            helper.startupSeconds = std::clamp<std::uint32_t>(IniInt(ini, L"Freeze", L"StartupSeconds", 600), 60, 7200);
            helper.sampleMilliseconds =
                std::clamp<std::uint32_t>(IniInt(ini, L"Freeze", L"SampleMilliseconds", 3000), 500, 20000);
            helper.sampleHz = std::clamp<std::uint32_t>(IniInt(ini, L"Freeze", L"SampleHz", 40), 5, 200);
            helper.fullMemoryDump = IniInt(ini, L"Freeze", L"FullMemoryDump", 0);
            helper.crashPrompt = IniInt(ini, L"Crash", L"CrashPrompt", 1) != 0;
            for (const LiveOption& o : kLiveOptions)
                helper.*o.field = LiveValue(ini, o);

            std::wstring hotkey = IniString(ini, L"Freeze", L"ManualHotkey");
            if (hotkey.empty())
                hotkey = L"Ctrl+Shift+F10";
            if (!(hotkey == L"0" || hotkey == L"none" || hotkey == L"None")) {
                std::uint32_t modifiers = 0;
                std::uint32_t key = 0;
                if (ParseHotkey(hotkey, modifiers, key)) {
                    helper.hotkeyModifiers = modifiers;
                    helper.hotkeyKey = key;
                } else {
                    DD_LOG_WARN("ManualHotkey '%ls' is not understood; the manual capture key is off", hotkey.c_str());
                }
            }

            fs::path output = IniString(ini, L"General", L"OutputDir");
            if (output.empty())
                output = defaultOutput;
            else if (output.is_relative())
                output = ini.parent_path() / output;
            const std::wstring outputText = output.lexically_normal().wstring();
            wcsncpy_s(helper.outputDir, outputText.c_str(), _TRUNCATE);
        }

        // Write time and size: nothing is read again while neither changes.
        std::uint64_t Stamp(const fs::path& file)
        {
            WIN32_FILE_ATTRIBUTE_DATA data{};
            if (!GetFileAttributesExW(file.c_str(), GetFileExInfoStandard, &data))
                return 0;
            const std::uint64_t time =
                (static_cast<std::uint64_t>(data.ftLastWriteTime.dwHighDateTime) << 32) | data.ftLastWriteTime.dwLowDateTime;
            return time ^ (static_cast<std::uint64_t>(data.nFileSizeLow) << 1);
        }

        // Fallout 4: applies what the player changes on the MCM page (or in DumpDiver.ini) while the game runs. Two
        // file checks a second on this thread; the files are read again only when one changed.
        void WatchSettings(fs::path ini)
        {
            std::uint64_t seen[2] = { Stamp(g_mcmSaved), Stamp(ini) };
            for (;;) {
                Sleep(1000);
                const std::uint64_t now[2] = { Stamp(g_mcmSaved), Stamp(ini) };
                if (now[0] == seen[0] && now[1] == seen[1])
                    continue;
                seen[0] = now[0];
                seen[1] = now[1];
                if (!g_shared)
                    continue;
                for (const LiveOption& o : kLiveOptions) {
                    auto&               field = g_shared->settings.*o.field;
                    const std::uint32_t value = LiveValue(ini, o);
                    if (value == field)
                        continue;
                    DD_LOG_INFO("setting %ls: %u -> %u", o.key, field, value);
                    InterlockedExchange(reinterpret_cast<volatile LONG*>(&field), static_cast<LONG>(value));
                }
            }
        }

        bool CreateShared()
        {
            const std::wstring name = std::wstring(kMappingPrefix) + std::to_wstring(GetCurrentProcessId());
            g_mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Header), name.c_str());
            if (!g_mapping) {
                DD_LOG_ERROR("cannot create the shared memory (error %lu)", GetLastError());
                return false;
            }
            g_shared = static_cast<Header*>(MapViewOfFile(g_mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Header)));
            if (!g_shared) {
                DD_LOG_ERROR("cannot map the shared memory (error %lu)", GetLastError());
                return false;
            }
            std::memset(g_shared, 0, sizeof(Header));
            LARGE_INTEGER frequency{};
            QueryPerformanceFrequency(&frequency);
            g_shared->version = kProtocolVersion;
            g_shared->size = sizeof(Header);
            g_shared->game = static_cast<std::uint32_t>(kGame);
            g_shared->pluginVersion = PackVersion(DD_VERSION_MAJOR, DD_VERSION_MINOR, DD_VERSION_PATCH);
            g_shared->processId = GetCurrentProcessId();
            g_shared->mainThreadId = GetCurrentThreadId();
            g_shared->qpcFrequency = static_cast<std::uint64_t>(frequency.QuadPart);
            g_shared->startQpc = Qpc();
            return true;
        }

        void Beat()
        {
            if (!g_shared)
                return;
            const std::uint64_t now = Qpc();
            CheckLoadingScreenClosed(now);
#if defined(DD_GAME_STARFIELD)
            PollStarfieldGameplayOptions(now);
#endif
            g_shared->heartbeatQpc = now;
            g_shared->heartbeatThreadId = GetCurrentThreadId();
            g_shared->heartbeatCount = g_shared->heartbeatCount + 1;
            // The main loop runs again, so the save it was writing is done.
            if (g_savePending.exchange(false))
                SetState(kState_Saving, false);
            if (g_firstBeat.exchange(false))
                PushEvent(EventType::kFirstHeartbeat);
            g_heartbeatQueued.store(false);
        }

        class HeartbeatTask final : public xse::Task
        {
        public:
            void Run() override { Beat(); }
#if defined(DD_GAME_SKYRIM)
            void Dispose() override { delete this; }
#elif defined(DD_GAME_STARFIELD)
            void Destroy() override { delete this; }
#endif
        };

        struct OwnWindowSearch
        {
            DWORD pid = 0;
            HWND  best = nullptr;
            LONG  area = 0;
        };

        BOOL CALLBACK FindOwnWindow(HWND hwnd, LPARAM param)
        {
            auto* search = reinterpret_cast<OwnWindowSearch*>(param);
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
            if (!search->best || area > search->area) {
                search->best = hwnd;
                search->area = area;
            }
            return TRUE;
        }

        // The game's main thread is the one that owns its window. F4SE 0.6 (Fallout 4 1.10.163) loads plugins on a
        // thread of its own that ends afterwards, so the thread seen at load is not always it: once the window
        // exists, its thread is recorded instead. Checked with the heartbeat until then, never again after.
        bool RecordMainThreadFromWindow()
        {
            OwnWindowSearch search{ GetCurrentProcessId() };
            EnumWindows(&FindOwnWindow, reinterpret_cast<LPARAM>(&search));
            const DWORD tid = search.best ? GetWindowThreadProcessId(search.best, nullptr) : 0;
            if (!tid || !g_shared)
                return false;
            if (tid != g_shared->mainThreadId) {
                DD_LOG_INFO("main thread: %lu (owns the game window), not %u (where the plugin was loaded)", tid,
                            g_shared->mainThreadId);
                InterlockedExchange(reinterpret_cast<volatile LONG*>(&g_shared->mainThreadId), static_cast<LONG>(tid));
            }
            return true;
        }

        void HeartbeatLoop()
        {
            bool mainKnown = false;
            for (;;) {
                if (!mainKnown)
                    mainKnown = RecordMainThreadFromWindow();
                if (!g_heartbeatQueued.exchange(true)) {
                    auto* task = new (std::nothrow) HeartbeatTask();
                    if (!task || !QueueUntracked(task)) {
                        delete task;
                        g_heartbeatQueued.store(false);
                    }
                }
                LogLockRecords();
                Sleep(g_settings.heartbeatMs);
            }
        }

        // State flags helper is defined at namespace dd::plugin scope below.

        void OnMessage(xse::Message* message)
        {
            if (!message)
                return;
#if defined(DD_GAME_SKYRIM)
            namespace m = xse::skse;
            switch (message->type) {
            case m::kPostLoad:
                PushEvent(EventType::kPostLoad);
                RefreshCrashCapture();  // runtimes other plugins brought in
                menu::Register(g_ini);  // after every plugin loaded, so SKSE Menu Framework is there if installed
                break;
            case m::kInputLoaded:
                PushEvent(EventType::kInputLoaded);
                break;
            case m::kDataLoaded:
                SetState(kState_DataLoaded, true);
                PushEvent(EventType::kDataLoaded);
                break;
            case m::kNewGame:
                PushEvent(EventType::kNewGame);
                break;
            case m::kPreLoadGame:
                g_shared->loadStartQpc = Qpc();
                SetState(kState_LoadingSave, true);
                PushEvent(EventType::kPreLoadGame);
                break;
            case m::kPostLoadGame:
                SetState(kState_LoadingSave, false);
                PushEvent(EventType::kPostLoadGame, reinterpret_cast<std::uint64_t>(message->data) != 0);
                break;
            case m::kSaveGame:
                // A big save keeps the main thread busy for a while: the helper waits as long as it does for a load.
                // SKSE sends no message when it ends; the next heartbeat clears it.
                SetState(kState_Saving, true);
                g_savePending.store(true);
                PushEvent(EventType::kSaveGame);
                break;
            case m::kDeleteGame:
                PushEvent(EventType::kDeleteGame);
                break;
            default:
                break;
            }
#elif defined(DD_GAME_STARFIELD)
            namespace m = xse::sfse;
            switch (message->type) {
            case m::kPostLoad:
                PushEvent(EventType::kPostLoad);
                RefreshCrashCapture();  // runtimes other plugins brought in
                InstallStarfieldSaveLoadHooks();
                break;
            case m::kPostDataLoad:
                SetState(kState_DataLoaded, true);
                PushEvent(EventType::kDataLoaded);
                InitStarfieldLoadingUi();
                OnStarfieldDataLoaded();
                break;
            default:
                break;
            }
#else
            namespace m = xse::f4se;
            switch (message->type) {
            case m::kPostLoad:
                PushEvent(EventType::kPostLoad);
                RefreshCrashCapture();  // runtimes other plugins brought in
                break;
            case m::kInputLoaded:
                PushEvent(EventType::kInputLoaded);
                break;
            case m::kGameDataReady:
                // F4SE passes the flag itself in the pointer, (void*)isReady, not a pointer to it.
                if ((reinterpret_cast<std::uintptr_t>(message->data) & 0xFF) != 0) {
                    SetState(kState_DataLoaded, true);
                    PushEvent(EventType::kDataLoaded);
                }
                break;
            case m::kNewGame:
                PushEvent(EventType::kNewGame);
                break;
            case m::kPreLoadGame:
                g_shared->loadStartQpc = Qpc();
                SetState(kState_LoadingSave, true);
                PushEvent(EventType::kPreLoadGame);
                break;
            case m::kPostLoadGame:
                SetState(kState_LoadingSave, false);
                PushEvent(EventType::kPostLoadGame, reinterpret_cast<std::uint64_t>(message->data) != 0);
                break;
            case m::kPreSaveGame:
                SetState(kState_Saving, true);
                PushEvent(EventType::kSaveGame);
                break;
            case m::kPostSaveGame:
                SetState(kState_Saving, false);
                PushEvent(EventType::kPostSaveGame);
                break;
            case m::kDeleteGame:
                PushEvent(EventType::kDeleteGame);
                break;
            default:
                break;
            }
#endif
        }

        bool StartHelper(const fs::path& helperExe)
        {
            std::error_code ec;
            if (!fs::exists(helperExe, ec)) {
                DD_LOG_ERROR("helper not found: %ls", helperExe.c_str());
                return false;
            }
            std::wstring command = L"\"" + helperExe.wstring() + L"\" --pid " + std::to_wstring(GetCurrentProcessId()) +
                                   L" --game " + kGameArg;
            STARTUPINFOW        startup{ sizeof(startup) };
            PROCESS_INFORMATION process{};
            const fs::path      workDir = helperExe.parent_path();
            // Break away from the game's job (if it has one) so the helper outlives a crash.
            DWORD flags = CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | CREATE_BREAKAWAY_FROM_JOB;
            BOOL  ok = CreateProcessW(helperExe.c_str(), command.data(), nullptr, nullptr, FALSE, flags, nullptr,
                                      workDir.c_str(), &startup, &process);
            if (!ok && GetLastError() == ERROR_ACCESS_DENIED) {
                flags &= ~static_cast<DWORD>(CREATE_BREAKAWAY_FROM_JOB);
                ok = CreateProcessW(helperExe.c_str(), command.data(), nullptr, nullptr, FALSE, flags, nullptr,
                                    workDir.c_str(), &startup, &process);
            }
            if (!ok) {
                DD_LOG_ERROR("cannot start the helper (error %lu)", GetLastError());
                return false;
            }
            g_shared->helperProcessId = process.dwProcessId;
            CloseHandle(process.hThread);
            SetCrashHelper(process.hProcess);  // kept open: a crashing thread stops waiting when the helper is gone
            PushEvent(EventType::kHelperStarted, process.dwProcessId);
            DD_LOG_INFO("helper started (pid %lu)", process.dwProcessId);
            return true;
        }
    }

    namespace
    {
        // Test-only (DiagnoseCrashes=1): logs where access violations happen. Dump Diver is not a
        // crash logger; this exists to find faults in its own hooks during lab runs.
        std::string AddressText(std::uint64_t address)
        {
            HMODULE module = nullptr;
            if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                    reinterpret_cast<LPCWSTR>(address), &module) ||
                !module) {
                char text[32];
                snprintf(text, sizeof(text), "0x%llx", static_cast<unsigned long long>(address));
                return text;
            }
            wchar_t path[MAX_PATH]{};
            GetModuleFileNameW(module, path, MAX_PATH);
            char text[400];
            snprintf(text, sizeof(text), "%ls+0x%llx", fs::path(path).filename().c_str(),
                     static_cast<unsigned long long>(address - reinterpret_cast<std::uint64_t>(module)));
            return text;
        }

        LONG CALLBACK CrashProbe(EXCEPTION_POINTERS* info)
        {
            static volatile LONG count = 0;
            const DWORD code = info->ExceptionRecord->ExceptionCode;
            if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_ILLEGAL_INSTRUCTION && code != EXCEPTION_PRIV_INSTRUCTION)
                return EXCEPTION_CONTINUE_SEARCH;
            if (InterlockedIncrement(&count) > 6)
                return EXCEPTION_CONTINUE_SEARCH;
            const CONTEXT& c = *info->ContextRecord;
            DD_LOG_ERROR("exception 0x%08lx at %s (thread %lu), %s 0x%llx", code, AddressText(c.Rip).c_str(), GetCurrentThreadId(),
                         info->ExceptionRecord->NumberParameters >= 2 && info->ExceptionRecord->ExceptionInformation[0] ? "writing" : "reading",
                         info->ExceptionRecord->NumberParameters >= 2 ? static_cast<unsigned long long>(info->ExceptionRecord->ExceptionInformation[1]) : 0ull);
            DD_LOG_ERROR("  rax=%llx rbx=%llx rcx=%llx rdx=%llx rsi=%llx rdi=%llx r8=%llx r9=%llx rsp=%llx",
                         c.Rax, c.Rbx, c.Rcx, c.Rdx, c.Rsi, c.Rdi, c.R8, c.R9, c.Rsp);
            const auto* stack = reinterpret_cast<const std::uint64_t*>(c.Rsp);
            int         shown = 0;
            for (int i = 0; i < 96 && shown < 14; ++i) {
                MEMORY_BASIC_INFORMATION mbi{};
                if (!VirtualQuery(&stack[i], &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT)
                    break;
                const std::uint64_t value = stack[i];
                if (!VirtualQuery(reinterpret_cast<LPCVOID>(value), &mbi, sizeof(mbi)) || mbi.Type != MEM_IMAGE ||
                    !(mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE)))
                    continue;
                DD_LOG_ERROR("  [rsp+%03x] %s", i * 8, AddressText(value).c_str());
                ++shown;
            }
            return EXCEPTION_CONTINUE_SEARCH;
        }
    }

    Header* Shared() { return g_shared; }

    void SetState(std::uint32_t flag, bool on)
    {
        if (!g_shared)
            return;
        auto* flags = reinterpret_cast<volatile LONG*>(&g_shared->stateFlags);
        if (on)
            InterlockedOr(flags, static_cast<LONG>(flag));
        else
            InterlockedAnd(flags, ~static_cast<LONG>(flag));
    }

    void PushEvent(EventType type, std::uint64_t a, std::uint64_t b)
    {
        if (!g_shared)
            return;
        const auto index =
            static_cast<std::uint64_t>(InterlockedIncrement64(reinterpret_cast<volatile LONG64*>(&g_shared->eventIndex))) - 1;
        Event& event = g_shared->events[index % kEventCount];
        event.qpc = Qpc();
        event.type = static_cast<std::uint32_t>(type);
        event.threadId = GetCurrentThreadId();
        event.a = a;
        event.b = b;
    }

    bool Load(HMODULE module, const xse::Interface* loader)
    {
        const fs::path dll = ModulePath(module);
        const fs::path exe = ModulePath(nullptr);
        const fs::path logDir = LoaderLogDir(exe);
#if defined(DD_GAME_STARFIELD)
        LogOpen(logDir / L"Logs" / L"DumpDiver.log");
#else
        LogOpen(logDir / L"DumpDiver.log");
#endif
        DD_LOG_INFO("Dump Diver " DD_VERSION_STRING " (%s)", xse::kLoaderName);
        DD_LOG_INFO("game: %ls", exe.c_str());

#if defined(DD_GAME_STARFIELD)
        if (!loader) {
            DD_LOG_INFO("not the game; nothing to do");
            return true;
        }
        {
            HMODULE pinned = nullptr;
            if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                                    reinterpret_cast<LPCWSTR>(&Load), &pinned)) {
                DD_LOG_WARN("failed to pin DumpDiver.dll (error %lu)", GetLastError());
            }
        }
#else
        if (!loader || loader->isEditor) {
            DD_LOG_INFO("not the game; nothing to do");
            return true;
        }
#endif
        const std::uint32_t runtime = loader->runtimeVersion;
        DD_LOG_INFO("runtime %u.%u.%u", runtime >> 24, (runtime >> 16) & 0xFF, (runtime >> 4) & 0xFFF);

        // Generating the grass cache (No Grass In Objects and the tools that drive it: PrecacheGrass.txt next to the
        // game) loads every cell for hours and looks frozen the whole time. Stay out of the way for that session.
        for (const wchar_t* name : { L"PrecacheGrass.txt", L"PrecacheGrass.txt.txt" }) {
            std::error_code ec;
            if (fs::exists(exe.parent_path() / name, ec)) {
                DD_LOG_INFO("%ls found: the grass cache is being generated, so Dump Diver stays off for this session", name);
                return true;
            }
        }

        if (!CreateShared())
            return true;
        g_shared->runtimeVersion = runtime;

        const fs::path ini = dll.parent_path() / L"DumpDiver.ini";
        g_ini = ini;
#if defined(DD_GAME_FALLOUT4)
        g_mcmSaved = exe.parent_path() / L"Data" / L"MCM" / L"Settings" / L"DumpDiver.ini";
#endif
        LoadSettings(ini, g_shared->settings, logDir / L"DumpDiver");
        DD_LOG_INFO("reports go to %ls", g_shared->settings.outputDir);

        g_tasks = static_cast<xse::TaskInterface*>(loader->QueryInterface(xse::kInterface_Task));
        if (!InitTasks(g_tasks)) {
            DD_LOG_ERROR("no task interface; freezes cannot be detected");
            return true;
        }
        if (g_settings.trackTasks) {
            if (InstallTaskTracking(g_tasks)) {
                g_shared->taskTracking = 1;
                DD_LOG_INFO("tracking which plugin queued each running task");
            }
        }

        if (g_settings.trackLocks && InitLockWatch())
            DD_LOG_INFO("checking threads that exit for engine locks they still hold");
        if (auto* messaging =
                static_cast<xse::MessagingInterface*>(loader->QueryInterface(xse::kInterface_Messaging))) {
            if (g_settings.trackLocks && InstallListenerTracking(messaging))
                DD_LOG_INFO("checking message handlers for engine locks they leave held");
            RegisterOwnListener(messaging, loader->GetPluginHandle(), xse::kLoaderName, &OnMessage);
        }

        if (IniInt(ini, L"General", L"DiagnoseCrashes", 0))
            AddVectoredExceptionHandler(1, &CrashProbe);
#if defined(DD_GAME_STARFIELD)
        InitStarfieldRuntime(dll.parent_path(), runtime);
#endif
        if (Setting(ini, L"General", L"WatchLoadingScreens", L"bWatchLoadingScreens", 1))
            InstallLoadingScreenWatch();
        // Crashes: the helper writes the dump from outside while the crashing thread waits ([Crash] in DumpDiver.ini).
        if (IniInt(ini, L"Crash", L"CaptureCrashes", 1)) {
            const std::uint32_t hold = std::clamp<std::uint32_t>(IniInt(ini, L"Crash", L"HoldSeconds", 20), 1, 120);
            InstallCrashCapture(g_shared, dll.parent_path() / L"DumpDiver", hold * 1000,
                                IniInt(ini, L"Crash", L"UseWindowsErrorReporting", 1) != 0);
        }

        // The shared memory is complete; the helper may map it from here on.
        _WriteBarrier();
        g_shared->magic = kMagic;
        PushEvent(EventType::kPluginLoaded);

        std::thread(HeartbeatLoop).detach();
        if (!g_mcmSaved.empty())
            std::thread(WatchSettings, ini).detach();

        if (g_settings.startHelper)
            StartHelper(dll.parent_path() / L"DumpDiver" / L"DumpDiverHelper.exe");
        else
            DD_LOG_INFO("StartHelper=0: start DumpDiverHelper.exe yourself to watch this game");
        return true;
    }
}
