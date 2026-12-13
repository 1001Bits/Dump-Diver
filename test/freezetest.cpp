// DumpDiverFreezeTest.dll: freezes the real game on request, for the in-game lab tests.
// Never shipped. It waits for a trigger file in %MODTESTLAB_DIR% (the lab run's folder):
//   ddfreeze.task-spin  queue a task through the script extender that never returns
//   ddfreeze.dialog     queue a task that shows a message box on the game's task thread
//   ddfreeze.freed-lock-read / freed-lock-write   (Skyrim) the main thread waits in the game's own read/write lock
//                       wait on memory that holds two floats instead of a lock, like the player's 2026-11-19 freezes
//                       (read: spins; write: sleeps between tries)
//   ddfreeze.freed-lock-stale   (Skyrim) like freed-lock-write, but the "lock" sits 0x110 bytes into an object built in the
//                       memory of an object of another class whose address this DLL still keeps in a global std::set and
//                       std::vector, like CS Water Mod's WaterWind.dll and a creature's path follower (2026-11-21): the
//                       report must name this DLL
//   ddfreeze.task-queue-lock  queue a task that blocks, then queue another from a thread of this DLL: the script
//                       extender keeps its task queue locked while a task runs, so the second AddTask waits for the first
//   ddfreeze.crash-<kind>  crash the game one way, for the crash capture tests: av (in a task), av-worker, handled (an
//                       access violation this DLL handles: no crash), heap, stack, abort-shared, purecall-shared,
//                       invalid-parameter-shared (through the game's shared C runtime), fastfail and abort-static (this
//                       DLL's own C runtime; both need Windows Error Reporting, which they turn on for the game first),
//                       av-form (Skyrim, in a task: a write through a null pointer + 0x48 with the player's reference in
//                       a register and on the stack)

#include "AddressLibrary.h"
#include "plugin/XseAbi.h"

#include <windows.h>
#include <werapi.h>
#include <shlobj.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <filesystem>
#include <new>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace
{
    HMODULE             g_module = nullptr;
    xse::TaskInterface* g_tasks = nullptr;
    FILE*               g_log = nullptr;
    volatile std::uint64_t g_sink = 0;

    void Log(const char* text)
    {
        if (!g_log)
            return;
        SYSTEMTIME time{};
        GetLocalTime(&time);
        fprintf(g_log, "%02u:%02u:%02u.%03u %s\n", time.wHour, time.wMinute, time.wSecond, time.wMilliseconds, text);
        fflush(g_log);
    }

    __declspec(noinline) void SpinForever()
    {
        std::uint64_t x = g_sink;
        for (;;) {
            for (int i = 0; i < 100000; ++i)
                x = x * 6364136223846793005ull + 1442695040888963407ull;
            g_sink = x;
        }
    }

    __declspec(noinline) void ShowDialog()
    {
        MessageBoxW(nullptr, L"DumpDiverFreezeTest: this message box blocks the game on purpose.", L"DumpDiverFreezeTest",
                    MB_OK | MB_ICONWARNING);
        g_sink = g_sink + 1;
    }

    // A stall that ends by itself: the main thread sleeps (or burns a core) for a while, then the game goes on.
    __declspec(noinline) void Stall(DWORD milliseconds, bool spin)
    {
        const ULONGLONG end = GetTickCount64() + milliseconds;
        std::uint64_t   x = g_sink;
        while (GetTickCount64() < end) {
            if (spin) {
                for (int i = 0; i < 100000; ++i)
                    x = x * 6364136223846793005ull + 1442695040888963407ull;
            } else {
                Sleep(50);
            }
        }
        g_sink = x;
    }

    std::uint32_t g_runtime = 0;

#if defined(DD_GAME_SKYRIM)
    // This DLL's folder, where the Address Library files are.
    fs::path PluginDir()
    {
        wchar_t path[MAX_PATH]{};
        GetModuleFileNameW(g_module, path, MAX_PATH);
        return fs::path(path).parent_path();
    }
#endif

#if defined(DD_GAME_SKYRIM) || defined(DD_GAME_FALLOUT4) || defined(DD_GAME_STARFIELD)
    // freed-lock-stale: the object this DLL keeps using, and the one built in its memory after it was destroyed.
    struct StaleFormer
    {
        virtual ~StaleFormer() = default;
        virtual int Kind() const { return 1; }
        std::uint64_t data[40]{};
    };
    struct StaleVictim
    {
        virtual ~StaleVictim() = default;
        virtual int Kind() const { return 2; }
        std::uint8_t  data[0x108]{};
        std::uint32_t lock[2]{};  // at +0x110, like the path follower's
        std::uint64_t tail[4]{};
    };
    std::set<const void*>     g_staleSeen;
    std::vector<StaleFormer*> g_staleList;

    // The memory the lock function waits on: two floats in a static array, or (stale) inside a StaleVictim whose memory
    // held a StaleFormer this DLL still lists.
    std::uint32_t* LockMemory(bool stale)
    {
        static std::uint32_t garbage[4] = { 0x3f691c40, 0x3d7cd000, 0x3f2fa460, 0x3ec2ab10 };
        if (!stale)
            return garbage;
        void* block = ::operator new(sizeof(StaleFormer) > sizeof(StaleVictim) ? sizeof(StaleFormer) : sizeof(StaleVictim));
        auto* former = new (block) StaleFormer();
        for (int i = 0; i < 6; ++i)
            g_staleList.push_back(new StaleFormer());
        g_staleList.insert(g_staleList.begin() + 2, former);
        g_staleSeen = { g_staleList[0], former, g_staleList[1] };
        former->~StaleFormer();
        auto* victim = new (block) StaleVictim();
        victim->lock[0] = garbage[0];
        victim->lock[1] = garbage[1];
        return victim->lock;
    }

    // The game's BSReadWriteLock::LockForRead / LockForWrite on memory holding two floats: the game's wait can never succeed.
    class FreedLockTask final : public xse::Task
    {
    public:
        FreedLockTask(bool write, bool stale) : write_(write), stale_(stale) {}
        void Run() override
        {
            std::string   why;
            std::uint32_t offset = 0;
#if defined(DD_GAME_SKYRIM)
            offset = dd::plugin::AddressLibraryOffset(PluginDir(), g_runtime, write_ ? 66977 : 66976,
                                                      write_ ? 68234 : 68233, why);
#elif defined(DD_GAME_FALLOUT4)
            if (g_runtime == 0x010A0A30u)  // Fallout 4 1.10.163
                offset = write_ ? 0x1B109B0u : 0x1B10930u;
            else if (g_runtime == 0x010B0F00u)  // Fallout 4 1.11.240
                offset = write_ ? 0x1659480u : 0x1659400u;
            else
                why = "unknown Fallout 4 runtime version";
#elif defined(DD_GAME_STARFIELD)
            if (g_runtime == 0x01100EC0u)  // Starfield 1.16.236
                offset = write_ ? 0x22CEA30u : 0x22CE9B0u;
            else if (g_runtime == 0x01100F40u)  // Starfield 1.16.244
                offset = write_ ? 0x22CC3D0u : 0x22CC350u;
            else
                why = "unknown Starfield runtime version";
#endif
            if (!offset) {
                Log(("freed-lock: not available here (" + why + ")").c_str());
                return;
            }
            std::uint32_t* memory = LockMemory(stale_);
            Log(stale_  ? "task running: taking a lock in freed memory this DLL still lists, for writing"
                : write_ ? "task running: taking a lock in freed memory for writing"
                         : "task running: taking a lock in freed memory for reading");
            auto* lock = reinterpret_cast<void (*)(void*)>(reinterpret_cast<std::uint8_t*>(GetModuleHandleW(nullptr)) + offset);
            lock(memory);
            Log("freed-lock: returned (unexpected)");
        }
#if defined(DD_GAME_SKYRIM)
        void Dispose() override { delete this; }
#elif defined(DD_GAME_STARFIELD)
        void Destroy() override { delete this; }
#endif

    private:
        bool write_;
        bool stale_;
    };
#endif

    std::atomic<bool> g_taskStarted{ false };

    class TestTask final : public xse::Task
    {
    public:
        explicit TestTask(bool dialog, DWORD stallMs = 0, bool spin = false) :
            dialog_(dialog), stallMs_(stallMs), spin_(spin)
        {}
        void Run() override
        {
            g_taskStarted = true;
            if (stallMs_) {
                Log(spin_ ? "task running: busy stall" : "task running: sleeping stall");
                Stall(stallMs_, spin_);
                Log("stall over");
                return;
            }
            Log(dialog_ ? "task running: showing the message box" : "task running: spinning forever");
            if (dialog_)
                ShowDialog();
            else
                SpinForever();
        }
#if defined(DD_GAME_SKYRIM)
        void Dispose() override { delete this; }
#elif defined(DD_GAME_STARFIELD)
        void Destroy() override { delete this; }
#endif

    private:
        bool  dialog_;
        DWORD stallMs_;
        bool  spin_;
    };

    // --- crashes ---------------------------------------------------------------------------------------------------

    __declspec(noinline) void CrashAccessViolation() { *reinterpret_cast<volatile int*>(0x10) = 1; }

    __declspec(noinline) void CrashHandled()
    {
        __try {
            *reinterpret_cast<volatile int*>(0x10) = 1;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            Log("crash-handled: the access violation was handled; the game goes on");
        }
    }

    __declspec(noinline) void CrashHeap()
    {
        HANDLE heap = HeapCreate(0, 0, 0);
        HeapSetInformation(heap, HeapEnableTerminationOnCorruption, nullptr, 0);
        void* block = HeapAlloc(heap, 0, 64);
        HeapFree(heap, 0, block);
        HeapFree(heap, 0, block);
        HeapFree(heap, 0, block);
    }

    __declspec(noinline) int Recurse(int depth)
    {
        volatile char pad[4096];
        pad[0] = static_cast<char>(depth);
        if (depth < 1000000000)
            return Recurse(depth + 1) + pad[0];
        return pad[0];
    }

    __declspec(noinline) void CrashStack() { Recurse(0); }

#if defined(DD_GAME_SKYRIM)
    // av-form: a write through a field of a null pointer read at run time, with the player's reference passed in a
    // register (and kept there for the store after it) and held in the caller's frame.
    struct NullHolder
    {
        std::uint8_t pad[0x48];
        volatile int value;
    };
    NullHolder* volatile g_nullHolder = nullptr;
    void* volatile       g_lastForm = nullptr;

    __declspec(noinline) void WriteThroughNull(void* form)
    {
        NullHolder* holder = g_nullHolder;
        holder->value = static_cast<int>(reinterpret_cast<std::uintptr_t>(form));
        g_lastForm = form;
    }

    __declspec(noinline) void CrashNearForm()
    {
        // PlayerCharacter's singleton pointer: Address Library ids SE 517014, AE 403521
        std::string         why;
        const std::uint32_t offset = dd::plugin::AddressLibraryOffset(PluginDir(), g_runtime, 517014, 403521, why);
        if (!offset) {
            Log(("crash-av-form: not available here (" + why + ")").c_str());
            return;
        }
        void* player = *reinterpret_cast<void**>(reinterpret_cast<std::uint8_t*>(GetModuleHandleW(nullptr)) + offset);
        if (!player) {
            Log("crash-av-form: no player yet");
            return;
        }
        void* volatile held = player;
        WriteThroughNull(held);
        g_lastForm = held;
    }
#endif

    // The game's shared C runtime: ucrtbase (with vcruntime140) on Skyrim and Fallout 4 NG/AE, msvcr110 on Fallout 4 OG.
    FARPROC SharedRuntime(const char* name, std::initializer_list<const wchar_t*> modules)
    {
        for (const wchar_t* module : modules) {
            if (HMODULE handle = GetModuleHandleW(module)) {
                if (FARPROC function = GetProcAddress(handle, name))
                    return function;
            }
        }
        return nullptr;
    }

    __declspec(noinline) void CrashAbortShared()
    {
        if (auto abortFn = reinterpret_cast<void(__cdecl*)()>(SharedRuntime("abort", { L"ucrtbase.dll", L"msvcr110.dll" })))
            abortFn();
        Log("crash-abort-shared: no shared runtime abort here");
    }

    __declspec(noinline) void CrashPureCallShared()
    {
        if (auto pure = reinterpret_cast<void(__cdecl*)()>(SharedRuntime("_purecall", { L"vcruntime140.dll", L"ucrtbase.dll", L"msvcr110.dll" })))
            pure();
        Log("crash-purecall-shared: no shared runtime _purecall here");
    }

    __declspec(noinline) void CrashInvalidParameterShared()
    {
        using StrcpyS = int(__cdecl*)(char*, std::size_t, const char*);
        if (auto copy = reinterpret_cast<StrcpyS>(SharedRuntime("strcpy_s", { L"ucrtbase.dll", L"msvcr110.dll" }))) {
            char buffer[4]{};
            copy(buffer, sizeof(buffer), nullptr);
        }
        Log("crash-invalid-parameter-shared: no shared runtime strcpy_s here, or it returned");
    }

    // Only Windows Error Reporting sees these: on for the game first (the lab starts it with it off), with no dialog.
    void WerOn()
    {
        SetErrorMode(0);
        WerSetFlags(WER_FAULT_REPORTING_NO_UI);
    }

    __declspec(noinline) void CrashFastFail()
    {
        WerOn();
        __fastfail(FAST_FAIL_INVALID_ARG);
    }

    __declspec(noinline) void CrashAbortStatic()
    {
        WerOn();
        abort();  // this DLL's own (static) C runtime: no handler in the game sees it
    }

    struct CrashKind
    {
        const char* mode;
        void (*function)();
        bool        inTask;  // run by the game's task queue (else on a thread of its own)
    };
    constexpr CrashKind kCrashes[] = {
        { "crash-av", &CrashAccessViolation, true },
        { "crash-av-worker", &CrashAccessViolation, false },
        { "crash-handled", &CrashHandled, true },
        { "crash-heap", &CrashHeap, false },
        { "crash-stack", &CrashStack, false },
        { "crash-abort-shared", &CrashAbortShared, false },
        { "crash-purecall-shared", &CrashPureCallShared, false },
        { "crash-invalid-parameter-shared", &CrashInvalidParameterShared, false },
        { "crash-fastfail", &CrashFastFail, false },
        { "crash-abort-static", &CrashAbortStatic, false },
#if defined(DD_GAME_SKYRIM)
        { "crash-av-form", &CrashNearForm, true },
#endif
    };

    class CrashTask final : public xse::Task
    {
    public:
        explicit CrashTask(const CrashKind& kind) : kind_(kind) {}
        void Run() override
        {
            Log((std::string("task running: ") + kind_.mode).c_str());
            kind_.function();
        }
#if defined(DD_GAME_SKYRIM)
        void Dispose() override { delete this; }
#elif defined(DD_GAME_STARFIELD)
        void Destroy() override { delete this; }
#endif

    private:
        const CrashKind& kind_;
    };

    DWORD WINAPI CrashThread(LPVOID param)
    {
        const auto& kind = *static_cast<const CrashKind*>(param);
        Log((std::string("thread running: ") + kind.mode).c_str());
        kind.function();
        return 0;
    }

    // task-queue-lock: once the blocking task runs, queue another one; this thread then waits for the task queue lock.
    DWORD WINAPI QueueWhileLocked(LPVOID)
    {
        while (!g_taskStarted)
            Sleep(50);
        Sleep(500);
        Log("queuing a second task while the first one runs");
        g_tasks->AddTask(new TestTask(false, 1000, false));
        Log("second task queued (the task queue was not locked)");
        return 0;
    }

    void Watch(fs::path folder)
    {
        Log(("waiting for a trigger file in " + folder.string()).c_str());
        for (;;) {
            Sleep(250);
            // ddfreeze.stall / ddfreeze.stall-spin hold "<seconds>": a stall that ends; keep watching afterwards
            for (const char* mode : { "stall", "stall-spin" }) {
                const fs::path trigger = folder / (std::string("ddfreeze.") + mode);
                std::error_code ec;
                if (!fs::exists(trigger, ec))
                    continue;
                double seconds = 8;
                FILE*  f = nullptr;
                if (_wfopen_s(&f, trigger.c_str(), L"r") == 0 && f) {
                    if (fscanf_s(f, "%lf", &seconds) != 1)
                        seconds = 8;
                    fclose(f);
                }
                fs::remove(trigger, ec);
                Log((std::string("trigger: ") + mode).c_str());
                g_tasks->AddTask(new TestTask(false, static_cast<DWORD>(seconds * 1000), std::string(mode) == "stall-spin"));
            }
#if defined(DD_GAME_SKYRIM) || defined(DD_GAME_FALLOUT4) || defined(DD_GAME_STARFIELD)
            for (const char* mode : { "freed-lock-read", "freed-lock-write", "freed-lock-stale" }) {
                const fs::path trigger = folder / (std::string("ddfreeze.") + mode);
                std::error_code ec;
                if (!fs::exists(trigger, ec))
                    continue;
                fs::remove(trigger, ec);
                Log((std::string("trigger: ") + mode).c_str());
                g_tasks->AddTask(new FreedLockTask(std::string(mode) != "freed-lock-read", std::string(mode) == "freed-lock-stale"));
                Log("task queued");
                return;
            }
#endif
            for (const CrashKind& kind : kCrashes) {
                const fs::path trigger = folder / (std::string("ddfreeze.") + kind.mode);
                std::error_code ec;
                if (!fs::exists(trigger, ec))
                    continue;
                fs::remove(trigger, ec);
                Log((std::string("trigger: ") + kind.mode).c_str());
                if (kind.inTask)
                    g_tasks->AddTask(new CrashTask(kind));
                else
                    CloseHandle(CreateThread(nullptr, 0, &CrashThread, const_cast<CrashKind*>(&kind), 0, nullptr));
                Log("crash queued");
            }
            {
                const fs::path  trigger = folder / "ddfreeze.task-queue-lock";
                std::error_code ec;
                if (fs::exists(trigger, ec)) {
                    fs::remove(trigger, ec);
                    Log("trigger: task-queue-lock");
                    g_tasks->AddTask(new TestTask(false, INFINITE, false));  // a sleeping stall of about 49 days
                    CloseHandle(CreateThread(nullptr, 0, &QueueWhileLocked, nullptr, 0, nullptr));
                    Log("task queued");
                    return;
                }
            }
            for (const char* mode : { "task-spin", "dialog" }) {
                const fs::path trigger = folder / (std::string("ddfreeze.") + mode);
                std::error_code ec;
                if (!fs::exists(trigger, ec))
                    continue;
                fs::remove(trigger, ec);
                Log((std::string("trigger: ") + mode).c_str());
                // Through the interface table, like any plugin (so Dump Diver's task tracking sees it).
                g_tasks->AddTask(new TestTask(std::string(mode) == "dialog"));
                Log("task queued");
                return;
            }
        }
    }

    fs::path g_labDir;  // MODTESTLAB_DIR

    // ddfreeze.savestall holds "<seconds>": the next save sleeps that long on the thread that saves, like a big
    // save on a heavy load order (Skyrim: SKSE's SaveGame message comes while the save is written).
    void OnMessage(xse::Message* message)
    {
#if defined(DD_GAME_SKYRIM)
        if (!message || message->type != xse::skse::kSaveGame || g_labDir.empty())
            return;
        const fs::path trigger = g_labDir / "ddfreeze.savestall";
        std::error_code ec;
        if (!fs::exists(trigger, ec))
            return;
        double seconds = 20;
        FILE*  f = nullptr;
        if (_wfopen_s(&f, trigger.c_str(), L"r") == 0 && f) {
            if (fscanf_s(f, "%lf", &seconds) != 1)
                seconds = 20;
            fclose(f);
        }
        fs::remove(trigger, ec);
        Log("save stall: sleeping in the save");
        Sleep(static_cast<DWORD>(seconds * 1000));
        Log("save stall over");
#else
        (void)message;
#endif
    }

    bool Load(const xse::Interface* loader)
    {
        PWSTR documents = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, KF_FLAG_DEFAULT, nullptr, &documents))) {
#if defined(DD_GAME_SKYRIM)
            const fs::path dir = fs::path(documents) / L"My Games" / L"Skyrim Special Edition" / L"SKSE";
#elif defined(DD_GAME_STARFIELD)
            const fs::path dir = fs::path(documents) / L"My Games" / L"Starfield" / L"SFSE";
#else
            const fs::path dir = fs::path(documents) / L"My Games" / L"Fallout4" / L"F4SE";
#endif
            CoTaskMemFree(documents);
            std::error_code ec;
            fs::create_directories(dir, ec);
            g_log = _wfsopen((dir / L"DumpDiverFreezeTest.log").c_str(), L"w", _SH_DENYWR);
        }
        Log("DumpDiverFreezeTest loaded");
#if defined(DD_GAME_STARFIELD)
        if (!loader)
            return true;
#else
        if (!loader || loader->isEditor)
            return true;
#endif
        g_tasks = static_cast<xse::TaskInterface*>(loader->QueryInterface(xse::kInterface_Task));
        g_runtime = loader->runtimeVersion;
        wchar_t     folder[MAX_PATH]{};
        const DWORD n = GetEnvironmentVariableW(L"MODTESTLAB_DIR", folder, MAX_PATH);
        if (!g_tasks || !n || n >= MAX_PATH) {
            Log("no task interface or no MODTESTLAB_DIR: idle");
            return true;
        }
        g_labDir = fs::path(folder);
        if (auto* messaging = static_cast<xse::MessagingInterface*>(loader->QueryInterface(xse::kInterface_Messaging)))
            messaging->RegisterListener(loader->GetPluginHandle(), xse::kLoaderName, &OnMessage);
        std::thread(Watch, fs::path(folder)).detach();
        return true;
    }

    constexpr std::uint32_t kVersion = 1 << 24;
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH) {
        g_module = module;
        DisableThreadLibraryCalls(module);
    }
    return TRUE;
}

#if defined(DD_GAME_SKYRIM)
struct SKSEPluginVersionData
{
    std::uint32_t dataVersion;
    std::uint32_t pluginVersion;
    char          name[256];
    char          author[256];
    char          supportEmail[252];
    std::uint32_t versionIndependenceEx;
    std::uint32_t versionIndependence;
    std::uint32_t compatibleVersions[16];
    std::uint32_t seVersionRequired;
};
extern "C" __declspec(dllexport) SKSEPluginVersionData SKSEPlugin_Version = {
    1, kVersion, "DumpDiverFreezeTest", "Asciimov", "", 1 << 0, 1 << 1, { 0 }, 0,
};
extern "C" __declspec(dllexport) bool SKSEPlugin_Query(const xse::Interface*, xse::PluginInfo* info)
{
    info->infoVersion = 1;
    info->name = "DumpDiverFreezeTest";
    info->version = kVersion;
    return true;
}
extern "C" __declspec(dllexport) bool SKSEPlugin_Load(const xse::Interface* skse) { return Load(skse); }
#elif defined(DD_GAME_STARFIELD)
struct SFSEPluginVersionData
{
    std::uint32_t dataVersion;
    std::uint32_t pluginVersion;
    char          name[256];
    char          author[256];
    std::uint32_t addressIndependence;
    std::uint32_t structureCompatibility;
    std::uint32_t compatibleVersions[16];
    std::uint32_t xseMinimum;
    std::uint32_t reservedNonBreaking;
    std::uint32_t reservedBreaking;
};
static_assert(sizeof(SFSEPluginVersionData) == 0x25C);
extern "C" __declspec(dllexport) SFSEPluginVersionData SFSEPlugin_Version = {
    1, kVersion, "DumpDiverFreezeTest", "Asciimov", 1 << 0, 1 << 0, { 0 }, 0, 0, 0,
};
extern "C" __declspec(dllexport) bool SFSEPlugin_Load(const xse::Interface* sfse) { return Load(sfse); }
#else
struct F4SEPluginVersionData
{
    std::uint32_t dataVersion;
    std::uint32_t pluginVersion;
    char          name[256];
    char          author[256];
    std::uint32_t addressIndependence;
    std::uint32_t structureIndependence;
    std::uint32_t compatibleVersions[16];
    std::uint32_t xseMinimum;
    std::uint32_t reservedNonBreaking;
    std::uint32_t reservedBreaking;
    std::uint8_t  reserved[512];
};
extern "C" __declspec(dllexport) F4SEPluginVersionData F4SEPlugin_Version = {
    1, kVersion, "DumpDiverFreezeTest", "Asciimov", 1 << 0, 1 << 0, { 0 }, 0, 0, 0, { 0 },
};
extern "C" __declspec(dllexport) bool F4SEPlugin_Query(const xse::Interface*, xse::PluginInfo* info)
{
    info->infoVersion = 1;
    info->name = "DumpDiverFreezeTest";
    info->version = kVersion;
    return true;
}
extern "C" __declspec(dllexport) bool F4SEPlugin_Load(const xse::Interface* f4se) { return Load(f4se); }
#endif
