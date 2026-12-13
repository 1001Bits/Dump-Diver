// DDTestDecoy.dll: looks like the mods freeze tools wrongly blame. It hooks the main loop (so it
// sits below every wait the main thread makes) and keeps a pool of idle worker threads that
// wait in its own code. Dump Diver must never suspect it.

#include <windows.h>

namespace
{
    HANDLE g_work = nullptr;

    __declspec(noinline) DWORD WINAPI IdleWorker(LPVOID)
    {
        for (;;)
            WaitForSingleObject(g_work, INFINITE);
    }
}

extern "C" __declspec(dllexport) void Decoy_Init()
{
    g_work = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    for (int i = 0; i < 6; ++i)
        CloseHandle(CreateThread(nullptr, 0, &IdleWorker, nullptr, 0, nullptr));
}

volatile unsigned g_frames = 0;

// The write after the call keeps this frame on the stack (no tail jump), like a real hook.
extern "C" __declspec(dllexport) __declspec(noinline) void Decoy_OnFrame(void (*body)())
{
    body();
    g_frames = g_frames + 1;
}

// A crash tool's SIGABRT handler in the shared C runtime that calls the one it replaced, as Tullius CTD Logger's does:
// on an abort its frame sits between the runtime and Dump Diver's handler, and it must not be blamed for the abort.
namespace
{
    using AbortHandler = void(__cdecl*)(int);
    AbortHandler      g_previousAbort = nullptr;
    volatile unsigned g_aborts = 0;

    __declspec(noinline) void __cdecl ChainedAbort(int signal)
    {
        if (g_previousAbort)
            g_previousAbort(signal);
        g_aborts = g_aborts + 1;
    }
}

extern "C" __declspec(dllexport) void Decoy_ChainAbortHandler()
{
    using SignalFn = AbortHandler(__cdecl*)(int, AbortHandler);
    const HMODULE runtime = GetModuleHandleW(L"ucrtbase.dll");
    const auto    setSignal = runtime ? reinterpret_cast<SignalFn>(GetProcAddress(runtime, "signal")) : nullptr;
    if (setSignal)
        g_previousAbort = setSignal(22 /* SIGABRT */, &ChainedAbort);
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH)
        DisableThreadLibraryCalls(module);
    return TRUE;
}
