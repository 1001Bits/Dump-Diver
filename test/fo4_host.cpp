// DumpDiverFallout4TestHost.exe: a stand-in Fallout 4 (1.11.240) executable. Loads Data\F4SE\Plugins\DumpDiver.dll
// via F4SEPlugin_Load, implements F4SE F4seTask (virtual destructor ABI), F4SE messaging (kGameDataReady),
// Fallout 4 LoadingMenu (vtable slot 4), Fallout 4 TESForm/TESObjectREFR/TESFullName layouts, Fallout 4 1.11.240
// BSResource::LooseFileStream reading truncated v8 BTDX .ba2 archives, engine locks, and crash-logger coexistence
// with Buffout4.dll.

#define DD_GAME_FALLOUT4
#include "../test/TestApi.h"
#include "common/Protocol.h"
#include "plugin/XseAbi.h"

#include <windows.h>

#include <werapi.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace
{
    // --- F4SE stand-in -------------------------------------------------------------------

    std::mutex                      g_taskLock;
    std::vector<void*>              g_queued;
    std::vector<xse::EventCallback> g_listeners;

    void HostAddTask(void* task)
    {
        std::lock_guard lock(g_taskLock);
        g_queued.push_back(task);
    }

    bool HostRegisterListener(xse::PluginHandle, const char*, xse::EventCallback callback)
    {
        g_listeners.push_back(callback);
        return true;
    }

    TestTaskInterface       g_taskInterface{ 2, &HostAddTask, &HostAddTask };
    xse::MessagingInterface g_messaging{ 1, &HostRegisterListener };

    void* HostQueryInterface(std::uint32_t id)
    {
        if (id == xse::f4se::kInterface_Task)
            return &g_taskInterface;
        if (id == xse::f4se::kInterface_Messaging)
            return &g_messaging;
        return nullptr;
    }

    xse::PluginHandle HostPluginHandle() { return 1; }

    void Send(std::uint32_t type, void* data = nullptr)
    {
        for (const auto listener : g_listeners) {
            xse::Message message{ "F4SE", type, 0, data };
            listener(&message);
        }
    }

    DWORD WINAPI StartupThread(LPVOID)
    {
        Send(xse::f4se::kPostLoad);
        Send(xse::f4se::kInputLoaded);
        Send(xse::f4se::kGameDataReady, reinterpret_cast<void*>(static_cast<std::uintptr_t>(1)));
        return 0;
    }

    void RunTasks()
    {
        std::vector<void*> tasks;
        {
            std::lock_guard lock(g_taskLock);
            tasks.swap(g_queued);
        }
        for (void* p : tasks) {
            auto* task = static_cast<xse::F4seTask*>(p);
            task->Run();
            delete task;
        }
    }

    // --- Engine code (Fallout 4 BSSpinLock / BSReadWriteLock shape) ----------------------

    EngineLock             g_engineLock{ 0, 0 };
    CRITICAL_SECTION       g_engineCs;
    volatile std::uint64_t g_engineSink = 0;

    __declspec(noinline) void EngineLoopForever()
    {
        std::uint64_t x = g_engineSink;
        for (;;) {
            x = x * 2862933555777941757ull + 3037000493ull;
            g_engineSink = x;
        }
    }

    __declspec(noinline) void EngineLockAcquire(EngineLock* lock)
    {
        const long self = static_cast<long>(GetCurrentThreadId());
        if (lock->owner == self) {
            InterlockedIncrement(&lock->count);
            return;
        }
        while (InterlockedCompareExchange(&lock->count, 1, 0) != 0)
            Sleep(1);
        lock->owner = self;
    }

    void EngineEnterCriticalSection() { EnterCriticalSection(&g_engineCs); }

    __declspec(noinline) void* EngineAllocate(std::size_t size)
    {
        std::uint64_t x = g_engineSink;
        for (int i = 0; i < 60000; ++i)
            x = x * 2862933555777941757ull + 3037000493ull;
        g_engineSink = x;
        static std::uint8_t pool[4096];
        return pool + (x % (sizeof(pool) - size));
    }

    HANDLE             g_jobReady = nullptr;
    HANDLE             g_jobDone = nullptr;
    void (*volatile g_job)() = nullptr;

    __declspec(noinline) DWORD WINAPI JobThread(LPVOID)
    {
        for (;;) {
            WaitForSingleObject(g_jobReady, INFINITE);
            if (g_job)
                g_job();
            SetEvent(g_jobDone);
        }
    }

    volatile std::uint32_t g_advances = 0;
}

// Game-shaped classes outside anonymous namespace so their RTTI names match Fallout4.exe.

// --- Fallout 4 LoadingMenu (vtable slot 0 = dtor, slot 4 = AdvanceMovie) ---

class IMenuLike
{
public:
    virtual ~IMenuLike() = default;                    // 00
    virtual void Unk01() {}                            // 01
    virtual void Unk02() {}                            // 02
    virtual int  ProcessMessage(void*) { return 0; }   // 03
    virtual void AdvanceMovie(float, std::uint64_t) {} // 04 (kAdvanceSlot on Fallout 4)
};

class LoadingMenu final : public IMenuLike
{
public:
    ~LoadingMenu() override { g_advances = 0; }
    void AdvanceMovie(float, std::uint64_t) override { g_advances = g_advances + 1; }
};

// --- Fallout 4 game records (Records.cpp LayoutFor(Game::kFallout4)) ---

struct TESFile
{
    std::uint8_t pad[0x70];
    char         fileName[260];
};
static_assert(offsetof(TESFile, fileName) == 0x70);

struct TESFileArray
{
    TESFile**     data;
    std::uint32_t size;
    std::uint32_t pad;
};

class TESForm
{
public:
    virtual ~TESForm() = default;
    TESFileArray* files = nullptr;   // 08
    std::uint32_t formFlags = 0;     // 10
    std::uint32_t formID = 0;        // 14
    std::uint16_t inGameFlags = 0;   // 18
    std::uint8_t  formType = 0;      // 1A
    std::uint8_t  pad1B = 0;
    std::uint32_t pad1C = 0;
};
static_assert(offsetof(TESForm, files) == 0x08);
static_assert(offsetof(TESForm, formID) == 0x14);
static_assert(offsetof(TESForm, formType) == 0x1A);

class TESFullName
{
public:
    virtual ~TESFullName() = default;
    const char* fullName = nullptr;  // +0x08 (direct BSFixedString C string on Fallout 4)
};

class TESNPC final : public TESForm, public TESFullName
{};

class TESObjectCELL final : public TESForm
{};

class TESObjectREFR : public TESForm
{
public:
    std::uint8_t pad20[0x98]{};
    TESForm*     parentCell = nullptr;  // B8
    std::uint8_t padC0[0x20]{};
    TESForm*     baseObject = nullptr;  // E0 (0xC0 + 0x20)
};
static_assert(offsetof(TESObjectREFR, parentCell) == 0xB8);
static_assert(offsetof(TESObjectREFR, baseObject) == 0xE0);

class Actor final : public TESObjectREFR
{};

// --- Fallout 4 1.11.240 BSResource::LooseFileStream (LooseFileStreamBase at +0x00, names at +0x08/+0x10/+0x18,
//     HANDLE at +0x28, StreamBase at +0x38) ---

namespace BSResource
{
    class LooseFileStreamBase
    {
    public:
        virtual ~LooseFileStreamBase() = default;
        const char*   prefix = nullptr;  // +0x08
        const char*   folder = nullptr;  // +0x10
        const char*   name = nullptr;    // +0x18
        std::uint64_t fileState = 0;     // +0x20: BSSystemFile
        HANDLE        file = nullptr;    // +0x28: Windows HANDLE
        std::uint64_t pad30 = 0;         // +0x30
    };

    class StreamBase
    {
    public:
        virtual ~StreamBase() = default;
        virtual bool DoRead(void* out, std::uint32_t bytes, std::uint32_t& read) = 0;
        std::uint32_t totalSize = 0;
        std::uint32_t flags = 0;
    };

    class LooseFileStream final : public LooseFileStreamBase, public StreamBase
    {
    public:
        bool DoRead(void* out, std::uint32_t bytes, std::uint32_t& read) override
        {
            DWORD      n = 0;
            const BOOL ok = ReadFile(file, out, bytes, &n, nullptr);
            read = n;
            return ok != FALSE;
        }
    };
}

namespace
{
    IMenuLike* volatile g_menu = nullptr;
    ULONGLONG           g_menuCloseTick = 0;

    // Fallout 4 NG/AE v8 BTDX GNRL archive (headerSize = 24): a.dds fits, b.dds cut short past EOF.
    std::vector<std::uint8_t> CutShortBa2V8()
    {
        std::vector<std::uint8_t> b;
        const auto u16 = [&](std::uint16_t v) { b.push_back(static_cast<std::uint8_t>(v)); b.push_back(static_cast<std::uint8_t>(v >> 8)); };
        const auto u32 = [&](std::uint32_t v) { for (int i = 0; i < 4; ++i) b.push_back(static_cast<std::uint8_t>(v >> (8 * i))); };
        const auto u64 = [&](std::uint64_t v) { u32(static_cast<std::uint32_t>(v)); u32(static_cast<std::uint32_t>(v >> 32)); };

        const std::string   nameA = "textures\\test\\a.dds";
        const std::string   nameB = "textures\\test\\b.dds";
        const std::uint64_t headerSize = 24;
        const std::uint64_t tableSize = 36ull * 2;
        const std::uint64_t dataAOffset = headerSize + tableSize;
        const std::uint64_t nameTableOffset = dataAOffset + 100;
        const std::uint64_t nameTableBytes = 2 + nameA.size() + 2 + nameB.size();
        const std::uint64_t dataBOffset = nameTableOffset + nameTableBytes;

        // 24-byte Fallout 4 BA2 v8 header
        b.insert(b.end(), { 'B', 'T', 'D', 'X' });
        u32(8);
        b.insert(b.end(), { 'G', 'N', 'R', 'L' });
        u32(2);
        u64(nameTableOffset);

        // Record 0: a.dds (100 bytes)
        u32(0x11111111u); b.insert(b.end(), { 'd', 'd', 's', 0 }); u32(0x22222222u); u32(0x00100100u);
        u64(dataAOffset); u32(100); u32(100); u32(0xBAADF00Du);
        // Record 1: b.dds (packed=200, unpacked=400, truncated to 50 bytes)
        u32(0x33333333u); b.insert(b.end(), { 'd', 'd', 's', 0 }); u32(0x44444444u); u32(0x00100100u);
        u64(dataBOffset); u32(200); u32(400); u32(0xBAADF00Du);

        b.insert(b.end(), 100, 0x41);
        u16(static_cast<std::uint16_t>(nameA.size()));
        b.insert(b.end(), nameA.begin(), nameA.end());
        u16(static_cast<std::uint16_t>(nameB.size()));
        b.insert(b.end(), nameB.begin(), nameB.end());
        b.insert(b.end(), 50, 0x5A);
        return b;
    }

    __declspec(noinline) DWORD WINAPI UnpackFromCutBa2(LPVOID)
    {
        wchar_t self[MAX_PATH]{};
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        const fs::path archive = fs::path(self).parent_path() / L"Data" / L"DDTestCutFO4.ba2";
        const auto     bytes = CutShortBa2V8();
        HANDLE         out = CreateFileW(archive.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (out == INVALID_HANDLE_VALUE)
            return 1;
        DWORD written = 0;
        WriteFile(out, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr);
        CloseHandle(out);

        auto* stream = new BSResource::LooseFileStream();
        if (reinterpret_cast<std::uint8_t*>(&stream->prefix) - reinterpret_cast<std::uint8_t*>(stream) != 0x08 ||
            reinterpret_cast<std::uint8_t*>(&stream->file) - reinterpret_cast<std::uint8_t*>(stream) != 0x28 ||
            reinterpret_cast<std::uint8_t*>(static_cast<BSResource::StreamBase*>(stream)) - reinterpret_cast<std::uint8_t*>(stream) != 0x38)
            ExitProcess(7);
        stream->prefix = "Data";
        stream->name = "DDTestCutFO4.ba2";
        stream->file = CreateFileW(archive.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (stream->file == INVALID_HANDLE_VALUE)
            return 1;
        SetFilePointer(stream->file, static_cast<LONG>(bytes.size()), nullptr, FILE_BEGIN);

        BSResource::StreamBase* volatile source = stream;
        std::uint8_t chunk[64];
        for (;;) {
            std::uint32_t read = 0;
            source->DoRead(chunk, sizeof(chunk), read);
        }
    }

    TESFile      g_master{ {}, "Fallout4.esm" };
    TESFile      g_mod{ {}, "DDTestFO4.esp" };
    TESFile*     g_npcFiles[2] = { &g_master, &g_mod };
    TESFile*     g_refFiles[1] = { &g_mod };
    TESFile*     g_cellFiles[1] = { &g_master };
    TESFileArray g_npcArray{ g_npcFiles, 2, 0 };
    TESFileArray g_refArray{ g_refFiles, 1, 0 };
    TESFileArray g_cellArray{ g_cellFiles, 1, 0 };

    Actor* MakeDogmeatRef()
    {
        auto* npc = new TESNPC();
        npc->files = &g_npcArray;
        npc->formID = 0x0001D15C;
        npc->formType = 45;
        npc->fullName = "Dogmeat";
        auto* cell = new TESObjectCELL();
        cell->files = &g_cellArray;
        cell->formID = 0x0000E05C;
        cell->formType = 63;
        auto* ref = new Actor();
        ref->files = &g_refArray;
        ref->formID = 0x0A000801;
        ref->formType = 65;
        ref->baseObject = npc;
        ref->parentCell = cell;
        return ref;
    }

    __declspec(noinline) void EngineProcessFo4Ref(TESObjectREFR* reference)
    {
        TESObjectREFR* volatile keep = reference;
        std::uint64_t x = g_engineSink;
        for (;;) {
            x = x * 2862933555777941757ull + keep->formID;
            g_engineSink = x;
        }
    }

    // --- scenario dispatch ---------------------------------------------------------------

    std::wstring      g_scenario;
    HMODULE           g_culprit = nullptr;
    HMODULE           g_decoy = nullptr;
    HMODULE           g_crtCulprit = nullptr;
    int               g_frame = 0;
    bool              g_heartbeatSeen = false;
    int               g_triggerFrame = -1;
    const dd::Header* g_shared = nullptr;

    template <class T>
    T Export(HMODULE module, const char* name)
    {
        return reinterpret_cast<T>(GetProcAddress(module, name));
    }

    __declspec(noinline) void Trigger()
    {
        if (g_scenario == L"fo4-task-spin") {
            Export<void (*)()>(g_culprit, "Culprit_QueueF4LoopingTask")();
        } else if (g_scenario == L"fo4-engine-lock") {
            g_job = Export<void (*)()>(g_culprit, "Culprit_TakeEngineLockAndHang");
            SetEvent(g_jobReady);
            Sleep(300);
            EngineLockAcquire(&g_engineLock);
        } else if (g_scenario == L"fo4-lock-left-held") {
            EngineLockAcquire(&g_engineLock);
        } else if (g_scenario == L"fo4-ba2-cut-short") {
            g_menu = new LoadingMenu();
            CloseHandle(CreateThread(nullptr, 0, &UnpackFromCutBa2, nullptr, 0, nullptr));
        } else if (g_scenario == L"fo4-loading-normal") {
            g_menu = new LoadingMenu();
            g_menuCloseTick = GetTickCount64() + 2000;
        } else if (g_scenario == L"fo4-engine-loop-record") {
            EngineProcessFo4Ref(MakeDogmeatRef());
        } else if (g_scenario == L"fo4-hidden-dialog") {
            Export<void (*)()>(g_culprit, "Culprit_ShowError")();
        } else if (g_scenario == L"fo4-deadlock") {
            EnterCriticalSection(&g_engineCs);
            Export<void (*)()>(g_culprit, "Culprit_Deadlock")();
        } else if (g_scenario == L"fo4-crash-av-plugin" || g_scenario == L"fo4-crash-with-buffout4") {
            Export<void (*)()>(g_culprit, "Culprit_CrashAccessViolation")();
        } else if (g_scenario == L"fo4-crash-null-call") {
            Export<void (*)()>(g_culprit, "Culprit_CrashNullCall")();
        } else if (g_scenario == L"fo4-crash-heap") {
            auto* fn = Export<void (*)()>(g_culprit, "Culprit_CrashHeap");
            CloseHandle(CreateThread(nullptr, 0, [](LPVOID f) -> DWORD { reinterpret_cast<void (*)()>(f)(); return 0; },
                                     reinterpret_cast<void*>(fn), 0, nullptr));
        } else if (g_scenario == L"fo4-crash-stack") {
            auto* fn = Export<void (*)()>(g_culprit, "Culprit_CrashStackOverflow");
            CloseHandle(CreateThread(nullptr, 0, [](LPVOID f) -> DWORD { reinterpret_cast<void (*)()>(f)(); return 0; },
                                     reinterpret_cast<void*>(fn), 0, nullptr));
        } else if (g_scenario == L"fo4-crash-abort") {
            auto* fn = Export<void (*)()>(g_crtCulprit, "CrtCulprit_Abort");
            CloseHandle(CreateThread(nullptr, 0, [](LPVOID f) -> DWORD { reinterpret_cast<void (*)()>(f)(); return 0; },
                                     reinterpret_cast<void*>(fn), 0, nullptr));
        } else if (g_scenario == L"fo4-crash-fastfail") {
            auto* fn = Export<void (*)()>(g_culprit, "Culprit_CrashFastFail");
            CloseHandle(CreateThread(nullptr, 0, [](LPVOID f) -> DWORD { reinterpret_cast<void (*)()>(f)(); return 0; },
                                     reinterpret_cast<void*>(fn), 0, nullptr));
        }
    }

    void FrameBody()
    {
        ++g_frame;
        if (!g_heartbeatSeen && g_shared && g_shared->heartbeatCount > 0) {
            g_heartbeatSeen = true;
            g_triggerFrame = g_frame + 120;
        }
        if (g_frame == g_triggerFrame)
            Trigger();
        if (g_menu) {
            g_menu->AdvanceMovie(0.016f, static_cast<std::uint64_t>(g_frame));
            if (g_menuCloseTick && GetTickCount64() >= g_menuCloseTick) {
                g_menuCloseTick = 0;
                IMenuLike* menu = g_menu;
                g_menu = nullptr;
                delete menu;
            }
        }
        Sleep(16);
    }

    LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
    {
        if (message == WM_DESTROY) {
            PostQuitMessage(0);
            return 0;
        }
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }
}

extern "C" __declspec(dllexport) int DumpDiverFallout4TestHostMarker = 1;

int wmain(int argc, wchar_t** argv)
{
    if (argc < 2)
        return 2;
    g_scenario = argv[1];

    InitializeCriticalSection(&g_engineCs);
    g_jobReady = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_jobDone = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    CloseHandle(CreateThread(nullptr, 0, &JobThread, nullptr, 0, nullptr));

    WNDCLASSW windowClass{};
    windowClass.lpfnWndProc = &WindowProc;
    windowClass.hInstance = GetModuleHandleW(nullptr);
    windowClass.lpszClassName = L"DumpDiverFallout4TestHost";
    RegisterClassW(&windowClass);
    HWND window = CreateWindowW(L"DumpDiverFallout4TestHost", L"Dump Diver Fallout 4 test host",
                                WS_OVERLAPPEDWINDOW | WS_VISIBLE, 100, 100, 640, 360, nullptr, nullptr,
                                windowClass.hInstance, nullptr);
    if (!window)
        return 3;

    wchar_t self[MAX_PATH]{};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    const fs::path plugins = fs::path(self).parent_path() / L"Data" / L"F4SE" / L"Plugins";

    if (g_scenario == L"fo4-crash-fastfail") {
        SetErrorMode(0);
        WerSetFlags(WER_FAULT_REPORTING_NO_UI);
    }

    HMODULE plugin = LoadLibraryW((plugins / L"DumpDiver.dll").c_str());
    if (!plugin)
        return 4;
    xse::Interface f4se{ 0x00070020, dd::PackVersion(1, 11, 240), 0, 0, &HostQueryInterface, &HostPluginHandle };
    auto           load = Export<bool (*)(const xse::Interface*)>(plugin, "F4SEPlugin_Load");
    if (!load || !load(&f4se))
        return 5;

    const std::wstring mappingName = std::wstring(dd::kMappingPrefix) + std::to_wstring(GetCurrentProcessId());
    if (HANDLE mapping = OpenFileMappingW(FILE_MAP_READ, FALSE, mappingName.c_str()))
        g_shared = static_cast<const dd::Header*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, sizeof(dd::Header)));

    g_culprit = LoadLibraryW((plugins / L"DDTestCulprit.dll").c_str());
    g_decoy = LoadLibraryW((plugins / L"DDTestDecoy.dll").c_str());
    g_crtCulprit = LoadLibraryW((plugins / L"DDTestCrtCulprit.dll").c_str());
    if (!g_culprit || !g_decoy)
        return 6;

    if (g_scenario == L"fo4-crash-with-buffout4") {
        HMODULE logger = LoadLibraryW((plugins / L"Buffout4.dll").c_str());
        if (!logger)
            return 7;
        const fs::path marker = fs::path(self).parent_path() / L"out" / L"buffout4_log.txt";
        Export<void (*)(const wchar_t*)>(logger, "TestLogger_Install")(marker.c_str());
    }

    static HostApi api{ &g_taskInterface,
                        &EngineLoopForever,
                        &EngineLockAcquire,
                        &g_engineLock,
                        &EngineEnterCriticalSection,
                        &EngineAllocate,
                        reinterpret_cast<TestMessagingInterface*>(&g_messaging) };
    Export<void (*)(const HostApi*)>(g_culprit, "Culprit_Init")(&api);
    Export<void (*)()>(g_decoy, "Decoy_Init")();
    auto decoyOnFrame = Export<void (*)(void (*)())>(g_decoy, "Decoy_OnFrame");

    if (g_scenario == L"fo4-lock-left-held") {
        Export<void (*)()>(g_culprit, "Culprit_RegisterLeakyF4seListener")();
        HANDLE startup = CreateThread(nullptr, 0, &StartupThread, nullptr, 0, nullptr);
        WaitForSingleObject(startup, INFINITE);
        CloseHandle(startup);
    } else {
        StartupThread(nullptr);
    }

    for (;;) {
        MSG message{};
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            if (message.message == WM_QUIT)
                return 0;
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        RunTasks();
        decoyOnFrame(&FrameBody);
    }
}
