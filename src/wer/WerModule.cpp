// DumpDiverWer.dll: Dump Diver's Windows Error Reporting runtime exception module. The game registers it at startup
// (WerRegisterRuntimeExceptionModule, listed for the current user under RuntimeExceptionHelperModules). When the game
// dies, WerFault.exe loads it while the game still exists. That is the only code that ever runs for a fast fail (a /GS
// cookie, CFG, ntdll's checks, a C runtime linked into a DLL): no handler in the game sees those. It fills a crash slot in
// the game's shared memory the way the game's own handlers do, signals the helper and waits for the dump. It never
// claims the crash, so Windows goes on as always afterwards (its own report, the Application log's Event 1000).

#include "common/Protocol.h"

#include <windows.h>
#include <werapi.h>

#include <cstring>
#include <string>

namespace
{
    constexpr DWORD kWerMagic = 0x52574444;  // "DDWR"

    struct WerContext  // in the game's memory (plugin/CrashCapture.cpp)
    {
        DWORD magic;
        DWORD pid;
    };

    std::uint64_t Qpc()
    {
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        return static_cast<std::uint64_t>(now.QuadPart);
    }

    void Capture(const WER_RUNTIME_EXCEPTION_INFORMATION& info, DWORD pid)
    {
        const std::wstring id = std::to_wstring(pid);
        HANDLE mapping = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, (std::wstring(dd::kMappingPrefix) + id).c_str());
        if (!mapping)
            return;
        auto* shared = static_cast<dd::Header*>(MapViewOfFile(mapping, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(dd::Header)));
        if (!shared) {
            CloseHandle(mapping);
            return;
        }
        const DWORD thread = GetThreadId(info.hThread);
        bool        handed = false;  // the game handed this thread's crash over itself (its own handlers ran first)
        for (std::uint32_t i = 0; i < dd::kCrashSlots; ++i)
            handed |= shared->crashes[i].qpc != 0 && shared->crashes[i].threadId == thread;
        std::uint32_t slot = dd::kCrashSlots;
        if (shared->magic == dd::kMagic && shared->version == dd::kProtocolVersion && shared->helperProcessId && !handed) {
            for (std::uint32_t i = 0; i < dd::kCrashSlots && slot == dd::kCrashSlots; ++i) {
                if (InterlockedCompareExchange(reinterpret_cast<volatile LONG*>(&shared->crashes[i].state), 1, 0) == 0)
                    slot = i;
            }
        }
        if (slot < dd::kCrashSlots) {
            dd::CrashSlot& s = shared->crashes[slot];
            s.threadId = thread;
            s.source = static_cast<std::uint32_t>(dd::CrashSource::kWer);
            s.qpc = Qpc();
            const EXCEPTION_RECORD& r = info.exceptionRecord;
            s.record.code = r.ExceptionCode;
            s.record.flags = r.ExceptionFlags;
            s.record.address = reinterpret_cast<std::uint64_t>(r.ExceptionAddress);
            const DWORD count = r.NumberParameters < 15 ? r.NumberParameters : 15;
            s.record.parameterCount = count;
            for (DWORD k = 0; k < 15; ++k)
                s.record.parameters[k] = k < count ? r.ExceptionInformation[k] : 0;
            static_assert(sizeof(CONTEXT) == dd::kCrashContextBytes);
            std::memcpy(s.context, &info.context, sizeof(CONTEXT));
            InterlockedIncrement(reinterpret_cast<volatile LONG*>(&shared->crashClaims));
            InterlockedExchange(reinterpret_cast<volatile LONG*>(&s.state), 2);
            HANDLE ready = OpenEventW(EVENT_MODIFY_STATE, FALSE, (std::wstring(dd::kCrashEventPrefix) + id).c_str());
            HANDLE done = OpenEventW(SYNCHRONIZE, FALSE, (std::wstring(dd::kCrashDonePrefix) + id + L"." + std::to_wstring(slot)).c_str());
            HANDLE helper = OpenProcess(SYNCHRONIZE, FALSE, shared->helperProcessId);
            if (ready && done && helper) {
                SetEvent(ready);
                HANDLE waits[2] = { done, helper };
                WaitForMultipleObjects(2, waits, FALSE, shared->crashHoldMs + 10000);
            }
            for (HANDLE h : { ready, done, helper }) {
                if (h)
                    CloseHandle(h);
            }
        }
        UnmapViewOfFile(shared);
        CloseHandle(mapping);
    }
}

extern "C" __declspec(dllexport) HRESULT WINAPI OutOfProcessExceptionEventCallback(PVOID context, const PWER_RUNTIME_EXCEPTION_INFORMATION info,
                                                                                    BOOL* ownershipClaimed, PWSTR, PDWORD, PDWORD)
{
    *ownershipClaimed = FALSE;
    WerContext c{};
    SIZE_T     read = 0;
    const DWORD pid = GetProcessId(info->hProcess);
    if (ReadProcessMemory(info->hProcess, context, &c, sizeof(c), &read) && read == sizeof(c) && c.magic == kWerMagic && c.pid == pid)
        Capture(*info, pid);
    return S_OK;
}

extern "C" __declspec(dllexport) HRESULT WINAPI OutOfProcessExceptionEventSignatureCallback(PVOID, const PWER_RUNTIME_EXCEPTION_INFORMATION, DWORD,
                                                                                             PWSTR, PDWORD, PWSTR, PDWORD)
{
    return E_FAIL;  // never called: the crash is never claimed
}

extern "C" __declspec(dllexport) HRESULT WINAPI OutOfProcessExceptionEventDebuggerLaunchCallback(PVOID, const PWER_RUNTIME_EXCEPTION_INFORMATION, PBOOL,
                                                                                                  PWSTR, PDWORD, PBOOL)
{
    return E_FAIL;
}
