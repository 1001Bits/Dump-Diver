// DDTestCulprit.dll: causes each kind of freeze the scenarios check. Dump Diver must name it.

#include "TestApi.h"

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace
{
    const HostApi*    g_api = nullptr;
    CRITICAL_SECTION  g_lockA;
    volatile std::uint64_t g_sink = 0;

    __declspec(noinline) void BusyWork()
    {
        std::uint64_t x = g_sink;
        for (int i = 0; i < 100000; ++i)
            x = x * 6364136223846793005ull + 1442695040888963407ull;
        g_sink = x;
    }

    class LoopingTask final : public TestTask
    {
    public:
        void Run() override { g_api->EngineLoopForever(); }
        void Dispose() override { delete this; }
    };

    DWORD WINAPI DeadlockWorker(LPVOID param)
    {
        EnterCriticalSection(&g_lockA);
        SetEvent(static_cast<HANDLE>(param));
        g_api->EngineEnterCriticalSection();  // the main thread holds it
        LeaveCriticalSection(&g_lockA);
        return 0;
    }
}

extern "C" __declspec(dllexport) void Culprit_Init(const HostApi* api)
{
    g_api = api;
    InitializeCriticalSection(&g_lockA);
}

extern "C" __declspec(dllexport) __declspec(noinline) void Culprit_SpinForever()
{
    for (;;)
        BusyWork();
}

extern "C" __declspec(dllexport) void Culprit_QueueLoopingTask()
{
    // Through the interface table at call time, like every plugin.
    g_api->tasks->AddTask(new LoopingTask());
}

// Runs on the game's loading thread and never finishes.
extern "C" __declspec(dllexport) __declspec(noinline) void Culprit_LoaderSpin()
{
    for (;;)
        BusyWork();
}

// SkyPatcher 7.1.2's shape: an endless loop in this DLL that calls a game function on every pass, so
// most samples land in the game's code.
__forceinline void* AllocateNode() { return g_api->EngineAllocate(32); }
__forceinline void* NewNode() { return AllocateNode(); }
__forceinline std::uint64_t PushFront() { return reinterpret_cast<std::uint64_t>(NewNode()); }

extern "C" __declspec(dllexport) __declspec(noinline) void Culprit_LoopAroundEngine()
{
    for (;;) {
        std::uint64_t x = PushFront();
        for (int i = 0; i < 3000; ++i)
            x = x * 6364136223846793005ull + 1442695040888963407ull;
        g_sink = g_sink + x;
    }
}

extern "C" __declspec(dllexport) __declspec(noinline) void Culprit_JobSpin()
{
    for (;;)
        BusyWork();
}

// The calls below are followed by a write so the compiler cannot turn them into tail jumps,
// which would drop this DLL's frame from the stack.
extern "C" __declspec(dllexport) __declspec(noinline) void Culprit_TakeEngineLockAndHang()
{
    g_api->EngineLockAcquire(g_api->engineLock);
    for (;;) {
        Sleep(INFINITE);
        g_sink = g_sink + 1;
    }
}

// Its data-loaded handler takes the engine lock and returns without releasing it (Dynamic Gamma 1.0.9
// released a game lock in the wrong order on the startup thread).
__declspec(noinline) void LeakyListener(void* message)
{
    struct Message
    {
        const char*   sender;
        std::uint32_t type;
    };
    if (static_cast<Message*>(message)->type == 8)  // kDataLoaded
        g_api->EngineLockAcquire(g_api->engineLock);
}

extern "C" __declspec(dllexport) void Culprit_RegisterLeakyListener()
{
    g_api->messaging->RegisterListener(2, "SKSE", &LeakyListener);
}

// Starfield (SFSE) equivalents: permanent task (ITaskDelegate with Destroy), SFSE kPostDataLoad (type 2), and null function pointer jump.
namespace
{
    class SfPermanentLoopTask
    {
    public:
        virtual void Run() { g_api->EngineLoopForever(); }
        virtual void Destroy() { delete this; }
    };

    __declspec(noinline) void LeakySfseListener(void* message)
    {
        struct Message
        {
            const char*   sender;
            std::uint32_t type;
        };
        if (static_cast<Message*>(message)->type == 2)  // xse::sfse::kPostDataLoad
            g_api->EngineLockAcquire(g_api->engineLock);
    }
}

extern "C" __declspec(dllexport) void Culprit_QueueSfPermanentLoopingTask()
{
    g_api->tasks->AddUITask(new SfPermanentLoopTask());  // SFSE slot 2: AddPermanentTask
}

extern "C" __declspec(dllexport) void Culprit_RegisterLeakySfseListener()
{
    g_api->messaging->RegisterListener(2, "SFSE", &LeakySfseListener);
}

extern "C" __declspec(dllexport) __declspec(noinline) void Culprit_CrashNullCall()
{
    void (*volatile fn)() = nullptr;
    fn();
    g_sink = g_sink + 1;
}

// Fallout 4 (F4SE) equivalents: F4seTask (virtual destructor at slot 0, Run at slot 1) and kGameDataReady (type 10).
namespace
{
    class F4LoopingTask
    {
    public:
        virtual ~F4LoopingTask() = default;
        virtual void Run() { g_api->EngineLoopForever(); }
    };

    __declspec(noinline) void LeakyF4seListener(void* message)
    {
        struct Message
        {
            const char*   sender;
            std::uint32_t type;
            std::uint32_t dataLen;
            void*         data;
        };
        const auto* m = static_cast<const Message*>(message);
        if (m->type == 10 && m->data != nullptr)  // xse::f4se::kGameDataReady
            g_api->EngineLockAcquire(g_api->engineLock);
    }
}

extern "C" __declspec(dllexport) void Culprit_QueueF4LoopingTask()
{
    g_api->tasks->AddTask(new F4LoopingTask());
}

extern "C" __declspec(dllexport) void Culprit_RegisterLeakyF4seListener()
{
    g_api->messaging->RegisterListener(2, "F4SE", &LeakyF4seListener);
}

// Called by the main thread while it holds the engine's critical section.
extern "C" __declspec(dllexport) __declspec(noinline) void Culprit_Deadlock()
{
    HANDLE held = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    CloseHandle(CreateThread(nullptr, 0, &DeadlockWorker, held, 0, nullptr));
    WaitForSingleObject(held, INFINITE);
    Sleep(200);  // let the worker block on the engine lock
    EnterCriticalSection(&g_lockA);
    LeaveCriticalSection(&g_lockA);
}

extern "C" __declspec(dllexport) __declspec(noinline) void Culprit_ShowError()
{
    MessageBoxW(nullptr, L"DDTestCulprit requires version 2 of something.", L"DDTestCulprit", MB_OK | MB_ICONERROR);
    g_sink = g_sink + 1;
}

// --- crashes, one kind each (the crash scenarios) ------------------------------------------------------------------

namespace
{
    __declspec(noinline) int Recurse(int depth)
    {
        volatile char pad[4096];
        pad[0] = static_cast<char>(depth);
        if (depth < 1000000000)
            return Recurse(depth + 1) + pad[0];
        return pad[0];
    }

    struct PureBase
    {
        PureBase() { CallPure(); }
        virtual ~PureBase() = default;
        __declspec(noinline) void CallPure() { Pure(); }  // in the base's constructor: the pure function itself runs
        virtual void Pure() = 0;
    };
    struct PureDerived : PureBase
    {
        void Pure() override {}
    };
}

extern "C" __declspec(dllexport) __declspec(noinline) void Culprit_CrashAccessViolation()
{
    *reinterpret_cast<volatile int*>(0x10) = 1;
}

// A stand-in for Havok's behavior node base: a class with this RTTI name keeps its name at +0x38.
class hkbNode
{
public:
    virtual ~hkbNode() = default;
    char        pad[0x30]{};
    const char* name = "TestNode";  // +0x38
};

namespace culprit
{
    // An object with RTTI that a register still points at when the crash happens (the report names its class, and
    // through its hkbNode base, its name).
    struct Widget : hkbNode
    {
        virtual int Value() const { return 7; }
        volatile int* target = nullptr;
    };
    static_assert(offsetof(Widget, name) == 0x38);

    Widget* volatile g_widget = nullptr;

    // The object stays in a register across the virtual call, then its null target is written.
    __declspec(noinline) void WriteThrough(Widget* widget) { *widget->target = widget->Value(); }
}

extern "C" __declspec(dllexport) __declspec(noinline) void Culprit_CrashOnObject()
{
    culprit::g_widget = new culprit::Widget;
    culprit::WriteThrough(culprit::g_widget);
}

extern "C" __declspec(dllexport) __declspec(noinline) void Culprit_CrashHandled()
{
    __try {
        *reinterpret_cast<volatile int*>(0x10) = 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

extern "C" __declspec(dllexport) __declspec(noinline) void Culprit_CrashHeap()
{
    HANDLE heap = HeapCreate(0, 0, 0);
    HeapSetInformation(heap, HeapEnableTerminationOnCorruption, nullptr, 0);
    void* block = HeapAlloc(heap, 0, 64);
    HeapFree(heap, 0, block);
    HeapFree(heap, 0, block);
    HeapFree(heap, 0, block);
}

extern "C" __declspec(dllexport) __declspec(noinline) void Culprit_CrashStackOverflow() { Recurse(0); }

extern "C" __declspec(dllexport) __declspec(noinline) void Culprit_CrashAbort() { abort(); }

extern "C" __declspec(dllexport) __declspec(noinline) void Culprit_CrashPureCall() { PureDerived object; }

extern "C" __declspec(dllexport) __declspec(noinline) void Culprit_CrashInvalidParameter()
{
    char        buffer[4]{};
    const char* none = nullptr;
    strcpy_s(buffer, sizeof(buffer), none);
}

extern "C" __declspec(dllexport) __declspec(noinline) void Culprit_CrashFastFail() { __fastfail(FAST_FAIL_INVALID_ARG); }

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH)
        DisableThreadLibraryCalls(module);
    return TRUE;
}
