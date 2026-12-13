// DumpDiverStarfieldTestHost.exe: a stand-in Starfield executable. It loads Data\SFSE\Plugins\DumpDiver.dll
// the way SFSE does (SFSEPlugin_Load, SFSEInterface with runtime 1.16.236, TaskInterface with AddTask +
// AddPermanentTask, MessagingInterface with kPostLoad / kPostDataLoad), uses Starfield Creation Engine 2
// locks (BSReadWriteLock 0x00400000 and BSSpinLock 0x00010000 waiting via WaitOnAddress), Starfield RTTI
// layouts (LoadingMenu vtable slots 7/8, TESForm/TESFullName/TESObjectREFR + BSStringPool::Entry, and
// BSResource::LooseFileStream reading Starfield v2 BTDX .ba2 archives), and reproduces each crash/freeze
// scenario on request.
//
//   DumpDiverStarfieldTestHost.exe <scenario>

#define DD_GAME_STARFIELD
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
    // --- SFSE stand-in -------------------------------------------------------------------

    std::mutex                      g_taskLock;
    std::vector<void*>              g_queued;
    std::vector<void*>              g_permanent;
    std::vector<xse::EventCallback> g_listeners;

    void HostAddTask(void* task)
    {
        std::lock_guard lock(g_taskLock);
        g_queued.push_back(task);
    }

    void HostAddPermanentTask(void* task)
    {
        std::lock_guard lock(g_taskLock);
        g_permanent.push_back(task);
    }

    bool HostRegisterListener(xse::PluginHandle, const char*, xse::EventCallback callback)
    {
        g_listeners.push_back(callback);
        return true;
    }

    TestTaskInterface       g_taskInterface{ 1, &HostAddTask, &HostAddPermanentTask };
    xse::MessagingInterface g_messaging{ 1, &HostRegisterListener };

    void* HostQueryInterface(std::uint32_t id)
    {
        if (id == xse::sfse::kInterface_Task)
            return &g_taskInterface;
        if (id == xse::sfse::kInterface_Messaging)
            return &g_messaging;
        return nullptr;
    }

    xse::PluginHandle HostPluginHandle() { return 1; }
    const void*       HostPluginInfo(const char*) { return nullptr; }

    void Send(std::uint32_t type)
    {
        for (const auto listener : g_listeners) {
            xse::Message message{ "SFSE", type, 0, nullptr };
            listener(&message);
        }
    }

    DWORD WINAPI StartupThread(LPVOID)
    {
        Send(xse::sfse::kPostLoad);
        Send(xse::sfse::kPostDataLoad);
        return 0;
    }

    void RunTasks()
    {
        std::vector<void*> tasks;
        std::vector<void*> permanent;
        {
            std::lock_guard lock(g_taskLock);
            tasks.swap(g_queued);
            permanent = g_permanent;
        }
        for (void* p : tasks) {
            auto* task = static_cast<xse::SfseTask*>(p);
            task->Run();
            task->Destroy();
        }
        for (void* p : permanent) {
            auto* task = static_cast<xse::SfseTask*>(p);
            task->Run();
        }
    }

    // --- Creation Engine 2 locks (Starfield) ---------------------------------------------
    // Shaped like Starfield.exe's BSReadWriteLock::LockWrite and BSSpinLock::Lock:
    // owner check via GetCurrentThreadId(), atomic lock cmpxchg / lock xadd on dword [r+4],
    // waiting via KERNELBASE!WaitOnAddress (ntdll!NtWaitForAlertByThreadId).

    EngineLock             g_rwLock{ 0, 0 };
    EngineLock             g_spinLock{ 0, 0 };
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

    // Starfield BSReadWriteLock: bits 22..31 = active write count (+0x00400000).
    __declspec(noinline) void EngineRwLockWrite(EngineLock* lock)
    {
        EngineLock* volatile keepLock = lock;
        const long self = static_cast<long>(GetCurrentThreadId());
        if (lock->owner == self) {
            InterlockedExchangeAdd(&lock->count, 0x00400000L);
            return;
        }
        for (;;) {
            if (InterlockedCompareExchange(&lock->count, 0x00400000L, 0) == 0) {
                lock->owner = self;
                return;
            }
            long observed = lock->count;
            if (observed != 0)
                WaitOnAddress(const_cast<long*>(&lock->count), &observed, sizeof(observed), INFINITE);
            g_engineSink = reinterpret_cast<std::uintptr_t>(keepLock);
        }
    }

    // Starfield BSSpinLock: bit 16 (0x00010000) = acquired, bits 17..30 (+0x00020000) = nested count.
    __declspec(noinline) void EngineSpinLockAcquire(EngineLock* lock)
    {
        EngineLock* volatile keepLock = lock;
        const long self = static_cast<long>(GetCurrentThreadId());
        if (lock->owner == self) {
            InterlockedExchangeAdd(&lock->count, 0x00020000L);
            return;
        }
        for (;;) {
            if (InterlockedCompareExchange(&lock->count, 0x00010000L, 0) == 0) {
                lock->owner = self;
                return;
            }
            long observed = lock->count;
            if (observed != 0)
                WaitOnAddress(const_cast<long*>(&lock->count), &observed, sizeof(observed), INFINITE);
            g_engineSink = reinterpret_cast<std::uintptr_t>(keepLock);
        }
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

    // Starfield BSStringPool::Entry: C string sits inline at +0x18 when bit 1 of flags (+0x14) is 0.
    struct BSStringEntry
    {
        std::uint64_t left = 0;
        std::uint64_t lengthOrRight = 0;
        std::uint32_t refCount = 1;
        std::uint32_t flags = 0;
        char          text[128]{};
    };
    static_assert(offsetof(BSStringEntry, flags) == 0x14);
    static_assert(offsetof(BSStringEntry, text) == 0x18);

    BSStringEntry MakeEntry(const char* text)
    {
        BSStringEntry e;
        e.lengthOrRight = std::strlen(text);
        std::memcpy(e.text, text, e.lengthOrRight + 1);
        return e;
    }
}

// Game-shaped classes outside anonymous namespace so their RTTI names match Starfield.exe.

// --- Starfield LoadingMenu (vtable slot 0 = dtor, slot 7 = Func7 advance, slot 8 = ProcessMessage) ---

class IMenuLike
{
public:
    virtual ~IMenuLike() = default;      // 00
    virtual void Unk01() {}              // 01
    virtual void Unk02() {}              // 02
    virtual void Unk03() {}              // 03
    virtual void Unk04() {}              // 04
    virtual void Unk05() {}              // 05
    virtual void Unk06() {}              // 06
    virtual void Func7() {}              // 07 (kAdvanceSlot on Starfield)
    virtual int  ProcessMessage(void*) { return 0; }  // 08 (kProcessMessageSlot on Starfield)
};

class LoadingMenu final : public IMenuLike
{
public:
    ~LoadingMenu() override { g_advances = 0; }
    void Func7() override { g_advances = g_advances + 1; }
    int  ProcessMessage(void*) override { return 1; }
};

// --- Starfield game records (Records.cpp LayoutFor(Game::kStarfield)) ----------------

struct TESFile
{
    std::uint8_t pad[0x38];
    char         fileName[260];
};
static_assert(offsetof(TESFile, fileName) == 0x38);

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
    std::uint8_t  pad08[0x10]{};     // 08
    TESFileArray* files = nullptr;   // 18
    std::uint32_t formFlags = 0;     // 20
    std::uint32_t pad24 = 0;         // 24
    std::uint32_t formID = 0;        // 28
    std::uint16_t inGameFlags = 0;   // 2C
    std::uint8_t  formType = 0;      // 2E
    std::uint8_t  pad2F = 0;         // 2F
};
static_assert(offsetof(TESForm, files) == 0x18);
static_assert(offsetof(TESForm, formID) == 0x28);
static_assert(offsetof(TESForm, formType) == 0x2E);
static_assert(sizeof(TESForm) == 0x30);

class TESFullName
{
public:
    virtual ~TESFullName() = default;
    const BSStringEntry* fullName = nullptr;  // +0x08 (BSFixedString -> BSStringPool::Entry)
};

class TESNPC final : public TESForm, public TESFullName
{};

class TESObjectCELL final : public TESForm
{};

class TESObjectREFR : public TESForm
{
public:
    std::uint8_t pad30[0x68]{};
    TESForm*     baseObject = nullptr;  // 98
    std::uint8_t padA0[0x10]{};
    TESForm*     parentCell = nullptr;  // B0
};
static_assert(offsetof(TESObjectREFR, baseObject) == 0x98);
static_assert(offsetof(TESObjectREFR, parentCell) == 0xB0);

class Actor final : public TESObjectREFR
{};

// --- Starfield BSResource::LooseFileStream (StreamBase at +0x00, LooseFileStreamBase at +0x10,
//     names at +0x18/+0x20/+0x28 as BSStringPool::Entry pointers, HANDLE at +0x38) ---

namespace BSResource
{
    class StreamBase
    {
    public:
        virtual ~StreamBase() = default;
        virtual bool DoRead(void* out, std::uint32_t bytes, std::uint32_t& read) = 0;
        std::uint32_t totalSize = 0;
        std::uint32_t flags = 0;
    };

    class LooseFileStreamBase
    {
    public:
        virtual ~LooseFileStreamBase() = default;
        const BSStringEntry* prefix = nullptr;  // +0x18 in LooseFileStream
        const BSStringEntry* folder = nullptr;  // +0x20 in LooseFileStream
        const BSStringEntry* name = nullptr;    // +0x28 in LooseFileStream
        std::uint64_t        fileState = 0;     // +0x30: BSSystemFile
        HANDLE               file = nullptr;    // +0x38: Windows HANDLE
    };

    class LooseFileStream final : public StreamBase, public LooseFileStreamBase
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

    // A Starfield v2 BTDX GNRL archive with two files: textures\test\a.dds (fits) and textures\test\b.dds (cut short).
    std::vector<std::uint8_t> CutShortBa2V2()
    {
        std::vector<std::uint8_t> b;
        const auto u16 = [&](std::uint16_t v) { b.push_back(static_cast<std::uint8_t>(v)); b.push_back(static_cast<std::uint8_t>(v >> 8)); };
        const auto u32 = [&](std::uint32_t v) { for (int i = 0; i < 4; ++i) b.push_back(static_cast<std::uint8_t>(v >> (8 * i))); };
        const auto u64 = [&](std::uint64_t v) { u32(static_cast<std::uint32_t>(v)); u32(static_cast<std::uint32_t>(v >> 32)); };

        const std::string nameA = "textures\\test\\a.dds";
        const std::string nameB = "textures\\test\\b.dds";
        const std::uint64_t headerSize = 32;
        const std::uint64_t tableSize = 36ull * 2;
        const std::uint64_t dataAOffset = headerSize + tableSize;           // 104
        const std::uint64_t nameTableOffset = dataAOffset + 100;            // 204
        const std::uint64_t nameTableBytes = 2 + nameA.size() + 2 + nameB.size();
        const std::uint64_t dataBOffset = nameTableOffset + nameTableBytes;

        // 32-byte Starfield BA2 v2 header
        b.insert(b.end(), { 'B', 'T', 'D', 'X' });
        u32(2);                               // Starfield BA2 version 2
        b.insert(b.end(), { 'G', 'N', 'R', 'L' });
        u32(2);                               // fileCount
        u64(nameTableOffset);                 // nameTableOffset (still inside file so firstPastEnd resolves)
        u32(0);                               // unk18
        u32(0);                               // unk1C

        // Record 0: a.dds (valid, 100 bytes)
        u32(0x11111111u); b.insert(b.end(), { 'd', 'd', 's', 0 }); u32(0x22222222u); u32(0x00100100u);
        u64(dataAOffset); u32(100); u32(100); u32(0xBAADF00Du);
        // Record 1: b.dds (packed=200, unpacked=400, truncated to 50 bytes)
        u32(0x33333333u); b.insert(b.end(), { 'd', 'd', 's', 0 }); u32(0x44444444u); u32(0x00100100u);
        u64(dataBOffset); u32(200); u32(400); u32(0xBAADF00Du);

        // a.dds payload
        b.insert(b.end(), 100, 0x41);
        // name table
        u16(static_cast<std::uint16_t>(nameA.size()));
        b.insert(b.end(), nameA.begin(), nameA.end());
        u16(static_cast<std::uint16_t>(nameB.size()));
        b.insert(b.end(), nameB.begin(), nameB.end());
        // truncated b.dds payload (only 50 of 200 bytes)
        b.insert(b.end(), 50, 0x5A);
        return b;
    }

    BSStringEntry g_strData = MakeEntry("Data");
    BSStringEntry g_strArchive = MakeEntry("DDTestCutSF.ba2");
    BSStringEntry g_strVasco = MakeEntry("Vasco");

    __declspec(noinline) DWORD WINAPI UnpackFromCutBa2(LPVOID)
    {
        wchar_t self[MAX_PATH]{};
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        const fs::path archive = fs::path(self).parent_path() / L"Data" / L"DDTestCutSF.ba2";
        const auto     bytes = CutShortBa2V2();
        HANDLE         out = CreateFileW(archive.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (out == INVALID_HANDLE_VALUE)
            return 1;
        DWORD written = 0;
        WriteFile(out, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr);
        CloseHandle(out);

        auto* stream = new BSResource::LooseFileStream();
        if (reinterpret_cast<std::uint8_t*>(&stream->prefix) - reinterpret_cast<std::uint8_t*>(stream) != 0x18 ||
            reinterpret_cast<std::uint8_t*>(&stream->file) - reinterpret_cast<std::uint8_t*>(stream) != 0x38)
            ExitProcess(7);
        stream->prefix = &g_strData;
        stream->name = &g_strArchive;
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

    TESFile      g_master{ {}, "Starfield.esm" };
    TESFile      g_mod{ {}, "DDTestStarfield.esm" };
    TESFile*     g_npcFiles[2] = { &g_master, &g_mod };
    TESFile*     g_refFiles[1] = { &g_mod };
    TESFile*     g_cellFiles[1] = { &g_master };
    TESFileArray g_npcArray{ g_npcFiles, 2, 0 };
    TESFileArray g_refArray{ g_refFiles, 1, 0 };
    TESFileArray g_cellArray{ g_cellFiles, 1, 0 };

    Actor* MakeVascoRef()
    {
        auto* npc = new TESNPC();
        npc->files = &g_npcArray;
        npc->formID = 0x000057BE;
        npc->formType = 45;
        npc->fullName = &g_strVasco;
        auto* cell = new TESObjectCELL();
        cell->files = &g_cellArray;
        cell->formID = 0x000124F0;
        cell->formType = 63;
        auto* ref = new Actor();
        ref->files = &g_refArray;
        ref->formID = 0x0A000801;
        ref->formType = 65;
        ref->baseObject = npc;
        ref->parentCell = cell;
        return ref;
    }

    __declspec(noinline) void EngineProcessStarfieldRef(TESObjectREFR* reference)
    {
        TESObjectREFR* volatile keep = reference;
        std::uint64_t x = g_engineSink;
        for (;;) {
            x = x * 2862933555777941757ull + keep->formID;
            g_engineSink = x;
        }
    }

    __declspec(noinline) void EngineCrashWithStarfieldRef(TESObjectREFR* reference)
    {
        TESObjectREFR* volatile keep = reference;
        g_engineSink = keep->formID;
        *reinterpret_cast<volatile int*>(0x10) = static_cast<int>(keep->formID);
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
        if (g_scenario == L"sf-permanent-task-spin") {
            Export<void (*)()>(g_culprit, "Culprit_QueueSfPermanentLoopingTask")();
        } else if (g_scenario == L"sf-ce2-rwlock-wait") {
            g_job = Export<void (*)()>(g_culprit, "Culprit_TakeEngineLockAndHang");
            SetEvent(g_jobReady);
            Sleep(300);
            EngineRwLockWrite(&g_rwLock);
        } else if (g_scenario == L"sf-ce2-spinlock-wait") {
            g_job = Export<void (*)()>(g_culprit, "Culprit_TakeEngineLockAndHang");
            SetEvent(g_jobReady);
            Sleep(300);
            EngineSpinLockAcquire(&g_spinLock);
        } else if (g_scenario == L"sf-ce2-lock-left-held") {
            EngineRwLockWrite(&g_rwLock);
        } else if (g_scenario == L"sf-ba2-cut-short") {
            g_menu = new LoadingMenu();
            CloseHandle(CreateThread(nullptr, 0, &UnpackFromCutBa2, nullptr, 0, nullptr));
        } else if (g_scenario == L"sf-loading-normal") {
            g_menu = new LoadingMenu();
            g_menuCloseTick = GetTickCount64() + 2000;
        } else if (g_scenario == L"sf-engine-loop-record") {
            EngineProcessStarfieldRef(MakeVascoRef());
        } else if (g_scenario == L"sf-hidden-dialog") {
            Export<void (*)()>(g_culprit, "Culprit_ShowError")();
        } else if (g_scenario == L"sf-deadlock") {
            EnterCriticalSection(&g_engineCs);
            Export<void (*)()>(g_culprit, "Culprit_Deadlock")();
        } else if (g_scenario == L"sf-crash-av-plugin" || g_scenario == L"sf-crash-with-trainwreck") {
            Export<void (*)()>(g_culprit, "Culprit_CrashAccessViolation")();
        } else if (g_scenario == L"sf-crash-null-call") {
            Export<void (*)()>(g_culprit, "Culprit_CrashNullCall")();
        } else if (g_scenario == L"sf-crash-form-fullname") {
            CloseHandle(CreateThread(nullptr, 0, [](LPVOID) -> DWORD { EngineCrashWithStarfieldRef(MakeVascoRef()); return 0; },
                                     nullptr, 0, nullptr));
        } else if (g_scenario == L"sf-crash-heap") {
            auto* fn = Export<void (*)()>(g_culprit, "Culprit_CrashHeap");
            CloseHandle(CreateThread(nullptr, 0, [](LPVOID f) -> DWORD { reinterpret_cast<void (*)()>(f)(); return 0; },
                                     reinterpret_cast<void*>(fn), 0, nullptr));
        } else if (g_scenario == L"sf-crash-stack") {
            auto* fn = Export<void (*)()>(g_culprit, "Culprit_CrashStackOverflow");
            CloseHandle(CreateThread(nullptr, 0, [](LPVOID f) -> DWORD { reinterpret_cast<void (*)()>(f)(); return 0; },
                                     reinterpret_cast<void*>(fn), 0, nullptr));
        } else if (g_scenario == L"sf-crash-abort") {
            auto* fn = Export<void (*)()>(g_crtCulprit, "CrtCulprit_Abort");
            CloseHandle(CreateThread(nullptr, 0, [](LPVOID f) -> DWORD { reinterpret_cast<void (*)()>(f)(); return 0; },
                                     reinterpret_cast<void*>(fn), 0, nullptr));
        } else if (g_scenario == L"sf-crash-fastfail") {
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
            g_menu->Func7();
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

extern "C" __declspec(dllexport) int DumpDiverStarfieldTestHostMarker = 1;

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
    windowClass.lpszClassName = L"DumpDiverStarfieldTestHost";
    RegisterClassW(&windowClass);
    HWND window = CreateWindowW(L"DumpDiverStarfieldTestHost", L"Dump Diver Starfield test host",
                                WS_OVERLAPPEDWINDOW | WS_VISIBLE, 100, 100, 640, 360, nullptr, nullptr,
                                windowClass.hInstance, nullptr);
    if (!window)
        return 3;

    wchar_t self[MAX_PATH]{};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    const fs::path plugins = fs::path(self).parent_path() / L"Data" / L"SFSE" / L"Plugins";

    if (g_scenario == L"sf-crash-fastfail") {
        SetErrorMode(0);
        WerSetFlags(WER_FAULT_REPORTING_NO_UI);
    }

    HMODULE plugin = LoadLibraryW((plugins / L"DumpDiver.dll").c_str());
    if (!plugin)
        return 4;
    xse::Interface sfse{ 0x00020010, dd::PackVersion(1, 16, 236), 1, &HostQueryInterface, &HostPluginHandle, &HostPluginInfo };
    auto           load = Export<bool (*)(const xse::Interface*)>(plugin, "SFSEPlugin_Load");
    if (!load || !load(&sfse))
        return 5;

    const std::wstring mappingName = std::wstring(dd::kMappingPrefix) + std::to_wstring(GetCurrentProcessId());
    if (HANDLE mapping = OpenFileMappingW(FILE_MAP_READ, FALSE, mappingName.c_str()))
        g_shared = static_cast<const dd::Header*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, sizeof(dd::Header)));

    g_culprit = LoadLibraryW((plugins / L"DDTestCulprit.dll").c_str());
    g_decoy = LoadLibraryW((plugins / L"DDTestDecoy.dll").c_str());
    g_crtCulprit = LoadLibraryW((plugins / L"DDTestCrtCulprit.dll").c_str());
    if (!g_culprit || !g_decoy)
        return 6;
    if (g_scenario == L"sf-crash-with-trainwreck") {
        HMODULE logger = LoadLibraryW((plugins / L"Trainwreck.dll").c_str());
        if (!logger)
            return 7;
        const fs::path marker = fs::path(self).parent_path() / L"out" / L"trainwreck_log.txt";
        Export<void (*)(const wchar_t*)>(logger, "TestLogger_Install")(marker.c_str());
    }

    const bool useSpin = g_scenario == L"sf-ce2-spinlock-wait";
    static HostApi api{ &g_taskInterface,
                        &EngineLoopForever,
                        useSpin ? &EngineSpinLockAcquire : &EngineRwLockWrite,
                        useSpin ? &g_spinLock : &g_rwLock,
                        &EngineEnterCriticalSection,
                        &EngineAllocate,
                        reinterpret_cast<TestMessagingInterface*>(&g_messaging) };
    Export<void (*)(const HostApi*)>(g_culprit, "Culprit_Init")(&api);
    Export<void (*)()>(g_decoy, "Decoy_Init")();
    auto decoyOnFrame = Export<void (*)(void (*)())>(g_decoy, "Decoy_OnFrame");

    if (g_scenario == L"sf-ce2-lock-left-held") {
        Export<void (*)()>(g_culprit, "Culprit_RegisterLeakySfseListener")();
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
