#include "plugin/CrashCapture.h"

#include "plugin/Log.h"
#include "plugin/Plugin.h"

#include <psapi.h>
#include <werapi.h>

#include <csignal>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <string>

namespace fs = std::filesystem;

extern "C" IMAGE_DOS_HEADER __ImageBase;

namespace dd::plugin
{
    namespace
    {
        static_assert(sizeof(CONTEXT) == kCrashContextBytes);

        constexpr DWORD kHeapCorruption = 0xC0000374;       // STATUS_HEAP_CORRUPTION
        constexpr DWORD kFatalAppExit = 0x40000015;         // STATUS_FATAL_APP_EXIT: abort, pure call
        constexpr DWORD kInvalidCrtParameter = 0xC0000417;  // STATUS_INVALID_CRUNTIME_PARAMETER
        constexpr DWORD kWerMagic = 0x52574444;             // "DDWR"

        Header*         g_shared = nullptr;
        HANDLE          g_ready = nullptr;            // set when a slot is ready; the helper waits on it
        HANDLE          g_done[kCrashSlots]{};        // the helper sets one when that slot's dump is written
        HANDLE volatile g_helper = nullptr;
        DWORD           g_holdMs = 20000;
        thread_local int           t_depth = 0;       // a fault inside the hand-over is not handed over again
        thread_local DWORD         t_lastCode = 0;    // the exception this thread handed over last
        thread_local std::uint64_t t_lastAddress = 0;

        struct WerContext  // read by the WER module from this process's memory
        {
            DWORD magic;
            DWORD pid;
        };
        WerContext g_werContext{};

        // Hands one crash to the helper. No heap, no locks, no logging: the heap may be what broke, and another thread may
        // hold any lock. Copies the exception and registers into a free slot, signals the helper and waits until it has
        // written the dump, the helper is gone or the hold time is up.
        void HandOver(CrashSource source, const EXCEPTION_RECORD& record, const CONTEXT& context)
        {
            Header*      shared = g_shared;
            const HANDLE helper = g_helper;
            if (!shared || !g_ready || !helper || t_depth || IsDebuggerPresent())
                return;
            const auto address = reinterpret_cast<std::uint64_t>(record.ExceptionAddress);
            if (t_lastCode == record.ExceptionCode && t_lastAddress == address)
                return;  // handed over already: the vectored handler, then the filter, for one stack overflow
            ++t_depth;
            std::uint32_t slot = kCrashSlots;
            for (std::uint32_t i = 0; i < kCrashSlots && slot == kCrashSlots; ++i) {
                if (InterlockedCompareExchange(reinterpret_cast<volatile LONG*>(&shared->crashes[i].state), 1, 0) == 0)
                    slot = i;
            }
            if (slot < kCrashSlots) {
                CrashSlot& s = shared->crashes[slot];
                s.threadId = GetCurrentThreadId();
                s.source = static_cast<std::uint32_t>(source);
                s.qpc = Qpc();
                s.record.code = record.ExceptionCode;
                s.record.flags = record.ExceptionFlags;
                s.record.address = address;
                const DWORD count = record.NumberParameters < 15 ? record.NumberParameters : 15;
                s.record.parameterCount = count;
                for (DWORD k = 0; k < 15; ++k)
                    s.record.parameters[k] = k < count ? record.ExceptionInformation[k] : 0;
                std::memcpy(s.context, &context, sizeof(CONTEXT));
                InterlockedIncrement(reinterpret_cast<volatile LONG*>(&shared->crashClaims));
                InterlockedExchange(reinterpret_cast<volatile LONG*>(&s.state), 2);
                SetEvent(g_ready);
                HANDLE      waits[2] = { g_done[slot], helper };
                const DWORD result = WaitForMultipleObjects(2, waits, FALSE, g_holdMs);
                if (result == WAIT_OBJECT_0)
                    InterlockedExchange(reinterpret_cast<volatile LONG*>(&s.state), 0);  // the helper has read it
                t_lastCode = record.ExceptionCode;
                t_lastAddress = address;
            }
            --t_depth;
        }

        // Lock-free ring-buffer record of non-noise first-chance exceptions so freezes/crashes that follow
        // a handled fault show what happened right before. Zero heap allocations, zero locks.
        void RecordFirstChance(const EXCEPTION_RECORD& record)
        {
            Header* shared = g_shared;
            if (!shared || t_depth)
                return;
            const DWORD code = record.ExceptionCode;
            // Filter out benign debugger / thread-naming / debug-print / RPC status notifications.
            if (code == 0x406D1388u /*SetThreadName*/ || code == 0x40010006u /*OutputDebugStringA*/ ||
                code == 0x4001000Au /*OutputDebugStringW*/ || code == EXCEPTION_BREAKPOINT ||
                code == EXCEPTION_SINGLE_STEP || code == 0x000006BAu || code == 0x000006BFu || code == 0x0000071Au)
                return;
            const auto index = static_cast<std::uint64_t>(
                                   InterlockedIncrement64(reinterpret_cast<volatile LONG64*>(&shared->exceptionIndex))) -
                               1;
            ExceptionBreadcrumb& b = shared->exceptions[index % kExceptionCount];
            b.qpc = Qpc();
            b.threadId = GetCurrentThreadId();
            b.code = code;
            b.address = reinterpret_cast<std::uint64_t>(record.ExceptionAddress);
            b.param0 = record.NumberParameters >= 1 ? record.ExceptionInformation[0] : 0;
            b.param1 = record.NumberParameters >= 2 ? record.ExceptionInformation[1] : 0;
        }

        // Heap corruption is only ever delivered to a vectored handler; a stack overflow leaves the later handlers too
        // little stack. Everything else is left to the unhandled-exception filter: a handler in the game or a mod may
        // still take an access violation, and reporting it here would report crashes that never happen.
        LONG CALLBACK FirstChance(EXCEPTION_POINTERS* info)
        {
            if (!info || !info->ExceptionRecord)
                return EXCEPTION_CONTINUE_SEARCH;
            RecordFirstChance(*info->ExceptionRecord);
            const DWORD code = info->ExceptionRecord->ExceptionCode;
            if (code != kHeapCorruption && code != EXCEPTION_STACK_OVERFLOW)
                return EXCEPTION_CONTINUE_SEARCH;
            HandOver(CrashSource::kVectored, *info->ExceptionRecord, *info->ContextRecord);
            return EXCEPTION_CONTINUE_SEARCH;
        }

        // ntdll runs this for an exception no handler took, on any thread, before UnhandledExceptionFilter (which calls the
        // top-level filter crash loggers install with SetUnhandledExceptionFilter). The exception then goes on unchanged.
        LONG WINAPI Unhandled(EXCEPTION_POINTERS* info)
        {
            HandOver(CrashSource::kUnhandled, *info->ExceptionRecord, *info->ContextRecord);
            return UnhandledExceptionFilter(info);
        }

        // --- the C runtime's fatal paths ---------------------------------------------------------------------------------

        using AbortHandler = void(__cdecl*)(int);
        using SignalFn = AbortHandler(__cdecl*)(int, AbortHandler);
        using PureCallHandler = void(__cdecl*)();
        using SetPureCallFn = PureCallHandler(__cdecl*)(PureCallHandler);
        using InvalidParameterHandler = void(__cdecl*)(const wchar_t*, const wchar_t*, const wchar_t*, unsigned int, std::uintptr_t);
        using SetInvalidParameterFn = InvalidParameterHandler(__cdecl*)(InvalidParameterHandler);

        constexpr const wchar_t* kRuntimes[] = { L"msvcr110.dll", L"ucrtbase.dll", L"vcruntime140.dll" };
        constexpr int            kRuntimeCount = sizeof(kRuntimes) / sizeof(kRuntimes[0]);
        SignalFn                 g_signal[kRuntimeCount]{};  // the runtimes whose SIGABRT handler is ours
        bool                     g_runtimeDone[kRuntimeCount]{};  // handlers looked at (installed or left to others)
        std::uint64_t            g_runtimeBase[kRuntimeCount]{};
        std::uint64_t            g_runtimeEnd[kRuntimeCount]{};

        std::uint64_t            g_selfBase = 0, g_selfEnd = 0;

        bool InRuntime(std::uint64_t address)
        {
            for (int i = 0; i < kRuntimeCount; ++i) {
                if (address >= g_runtimeBase[i] && address < g_runtimeEnd[i])
                    return true;
            }
            return false;
        }

        bool InSelf(std::uint64_t address) { return address >= g_selfBase && address < g_selfEnd; }

        // Moves registers captured in a handler out of this DLL and the runtime frames that called it, onto the code that
        // called into the runtime: the abort() call, the virtual call that reached a pure virtual function, the call that
        // passed the invalid parameter. A handler another mod installed and that calls this one on (Tullius CTD Logger's
        // SIGABRT handler does) sits between the runtime and this DLL: the frame wanted is the first one past the runtime's
        // frames, and only without any runtime frame the first one outside this DLL. Keeps the captured registers when the
        // unwind fails.
        void UnwindToCaller(CONTEXT& context)
        {
            CONTEXT walked = context;
            bool    outsideFound = false, passedRuntime = false;
            for (int i = 0; i < 64 && walked.Rip; ++i) {
                if (InRuntime(walked.Rip)) {
                    passedRuntime = true;
                } else if (!InSelf(walked.Rip)) {
                    if (passedRuntime) {
                        context = walked;
                        return;
                    }
                    if (!outsideFound) {
                        context = walked;  // the fallback: the first frame outside this DLL
                        outsideFound = true;
                    }
                }
                DWORD64    imageBase = 0;
                const auto function = RtlLookupFunctionEntry(walked.Rip, &imageBase, nullptr);
                if (!function)
                    return;
                void*   handlerData = nullptr;
                DWORD64 establisher = 0;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, walked.Rip, function, &walked, &handlerData, &establisher, nullptr);
            }
        }

        // Runtimes loaded since the handlers were installed are still runtime frames to unwind past.
        void RefreshRuntimeRanges()
        {
            for (int i = 0; i < kRuntimeCount; ++i) {
                if (g_runtimeBase[i])
                    continue;
                MODULEINFO info{};
                const HMODULE module = GetModuleHandleW(kRuntimes[i]);
                if (module && GetModuleInformation(GetCurrentProcess(), module, &info, sizeof(info))) {
                    g_runtimeBase[i] = reinterpret_cast<std::uint64_t>(info.lpBaseOfDll);
                    g_runtimeEnd[i] = g_runtimeBase[i] + info.SizeOfImage;
                }
            }
        }

        __declspec(noinline) void HandOverRuntime(CrashSource source, DWORD code)
        {
            RefreshRuntimeRanges();
            CONTEXT context{};
            RtlCaptureContext(&context);
            UnwindToCaller(context);
            EXCEPTION_RECORD record{};
            record.ExceptionCode = code;
            record.ExceptionFlags = EXCEPTION_NONCONTINUABLE;
            record.ExceptionAddress = reinterpret_cast<void*>(context.Rip);
            HandOver(source, record, context);
        }

        void __cdecl OnAbort(int)
        {
            // raise() resets the handler before calling it: put it back, so another thread aborting meanwhile is handed
            // over too. After this returns, abort() ends the process as it always does.
            for (const SignalFn setSignal : g_signal) {
                if (setSignal)
                    setSignal(SIGABRT, &OnAbort);
            }
            HandOverRuntime(CrashSource::kAbort, kFatalAppExit);
        }

        // After this returns, the runtime's _purecall calls abort(), as it does with no handler.
        void __cdecl OnPureCall() { HandOverRuntime(CrashSource::kPureCall, kFatalAppExit); }

        // With no handler the runtime ends the process here (a fast fail); a handler that returns would let the program go
        // on after the error instead, so this ends it the same way.
        void __cdecl OnInvalidParameter(const wchar_t*, const wchar_t*, const wchar_t*, unsigned int, std::uintptr_t)
        {
            HandOverRuntime(CrashSource::kInvalidParameter, kInvalidCrtParameter);
            __fastfail(FAST_FAIL_INVALID_ARG);
        }

        std::uint32_t InstallRuntimeHandlers()
        {
            std::uint32_t bits = 0;
            std::string   hooked, kept;
            MODULEINFO    self{};
            if (GetModuleInformation(GetCurrentProcess(), reinterpret_cast<HMODULE>(&__ImageBase), &self, sizeof(self))) {
                g_selfBase = reinterpret_cast<std::uint64_t>(self.lpBaseOfDll);
                g_selfEnd = g_selfBase + self.SizeOfImage;
            }
            for (int i = 0; i < kRuntimeCount; ++i) {
                const HMODULE module = g_runtimeDone[i] ? nullptr : GetModuleHandleW(kRuntimes[i]);
                if (!module)
                    continue;
                g_runtimeDone[i] = true;
                MODULEINFO info{};
                if (GetModuleInformation(GetCurrentProcess(), module, &info, sizeof(info))) {
                    g_runtimeBase[i] = reinterpret_cast<std::uint64_t>(info.lpBaseOfDll);
                    g_runtimeEnd[i] = g_runtimeBase[i] + info.SizeOfImage;
                }
                char name[64]{};
                std::snprintf(name, sizeof(name), " %ls:", kRuntimes[i]);
                hooked += name;
                kept += name;
                if (const auto setSignal = reinterpret_cast<SignalFn>(GetProcAddress(module, "signal"))) {
                    const AbortHandler previous = setSignal(SIGABRT, &OnAbort);
                    if (previous == SIG_DFL || previous == &OnAbort) {
                        g_signal[i] = setSignal;
                        bits |= kCrashWatch_Abort;
                        hooked += " abort";
                    } else if (previous != SIG_ERR) {
                        setSignal(SIGABRT, previous);  // something else handles it: keep that
                        kept += " abort";
                    }
                }
                if (const auto setPureCall = reinterpret_cast<SetPureCallFn>(GetProcAddress(module, "_set_purecall_handler"))) {
                    const PureCallHandler previous = setPureCall(&OnPureCall);
                    if (previous && previous != &OnPureCall) {
                        setPureCall(previous);
                        kept += " purecall";
                    } else {
                        bits |= kCrashWatch_PureCall;
                        hooked += " purecall";
                    }
                }
                if (const auto setInvalid = reinterpret_cast<SetInvalidParameterFn>(GetProcAddress(module, "_set_invalid_parameter_handler"))) {
                    const InvalidParameterHandler previous = setInvalid(&OnInvalidParameter);
                    if (previous && previous != &OnInvalidParameter) {
                        setInvalid(previous);
                        kept += " invalid_parameter";
                    } else {
                        bits |= kCrashWatch_InvalidParameter;
                        hooked += " invalid_parameter";
                    }
                }
            }
            if (!hooked.empty() || !kept.empty())
                DD_LOG_INFO("crash capture in the C runtimes:%s (left to their own handlers:%s)", hooked.empty() ? " none" : hooked.c_str(),
                            kept.empty() ? " none" : kept.c_str());
            return bits;
        }

        // --- Windows Error Reporting ---------------------------------------------------------------------------------------

        // The real path of a file the game sees: Mod Organizer's virtual Data folder exists only inside the game, and
        // WerFault.exe loads the module from the real file.
        std::wstring RealPath(const fs::path& file)
        {
            const HMODULE module = LoadLibraryExW(file.c_str(), nullptr, LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE);
            if (!module)
                return {};
            wchar_t     device[1024]{};
            const DWORD n = GetMappedFileNameW(GetCurrentProcess(),
                                               reinterpret_cast<void*>(reinterpret_cast<std::uintptr_t>(module) & ~std::uintptr_t(3)),
                                               device, 1024);
            FreeLibrary(module);
            if (!n)
                return {};
            wchar_t drives[512]{};
            GetLogicalDriveStringsW(511, drives);
            for (const wchar_t* d = drives; *d; d += wcslen(d) + 1) {
                const wchar_t name[3] = { d[0], L':', 0 };
                wchar_t       target[1024]{};
                if (!QueryDosDeviceW(name, target, 1024))
                    continue;
                const std::size_t length = wcslen(target);
                if (_wcsnicmp(device, target, length) == 0 && device[length] == L'\\')
                    return std::wstring(name) + (device + length);
            }
            return {};
        }

        bool RegisterWer(Header* shared, const fs::path& helperDir)
        {
            const fs::path module = helperDir / L"DumpDiverWer.dll";
            std::error_code ec;
            if (!fs::exists(module, ec)) {
                DD_LOG_INFO("no WER module (%ls): fast fails leave only the exit code", module.c_str());
                return false;
            }
            const std::wstring real = RealPath(module);
            if (real.empty()) {
                DD_LOG_ERROR("cannot find the real path of %ls; fast fails leave only the exit code", module.c_str());
                return false;
            }
            // Windows loads only modules listed here (for the current user: no administrator rights needed).
            const DWORD zero = 0;
            const LONG  set = RegSetKeyValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\Windows Error Reporting\\RuntimeExceptionHelperModules",
                                              real.c_str(), REG_DWORD, &zero, sizeof(zero));
            if (set != ERROR_SUCCESS) {
                DD_LOG_ERROR("cannot list the WER module for this user (error %ld)", set);
                return false;
            }
            g_werContext = { kWerMagic, GetCurrentProcessId() };
            const HRESULT hr = WerRegisterRuntimeExceptionModule(real.c_str(), &g_werContext);
            if (FAILED(hr)) {
                DD_LOG_ERROR("WerRegisterRuntimeExceptionModule failed (0x%08lx)", static_cast<unsigned long>(hr));
                return false;
            }
            wcsncpy_s(shared->werModule, real.c_str(), _TRUNCATE);
            DD_LOG_INFO("WER module registered: %ls", real.c_str());
            return true;
        }
    }

    void SetCrashHelper(HANDLE process) { g_helper = process; }

    void RefreshCrashCapture()
    {
        if (!g_shared || !g_ready)
            return;
        const std::uint32_t bits = InstallRuntimeHandlers();
        InterlockedOr(reinterpret_cast<volatile LONG*>(&g_shared->crashWatch), static_cast<LONG>(bits));
    }

    std::uint32_t InstallCrashCapture(Header* shared, const fs::path& helperDir, std::uint32_t holdMs, bool wer)
    {
        g_shared = shared;
        g_holdMs = holdMs;
        shared->crashHoldMs = holdMs;
        const std::wstring pid = std::to_wstring(GetCurrentProcessId());
        g_ready = CreateEventW(nullptr, FALSE, FALSE, (std::wstring(kCrashEventPrefix) + pid).c_str());
        for (std::uint32_t i = 0; i < kCrashSlots; ++i)
            g_done[i] = CreateEventW(nullptr, FALSE, FALSE, (std::wstring(kCrashDonePrefix) + pid + L"." + std::to_wstring(i)).c_str());
        if (!g_ready || !g_done[kCrashSlots - 1]) {
            DD_LOG_ERROR("cannot create the crash events (error %lu); crashes are not captured", GetLastError());
            return 0;
        }

        std::uint32_t bits = 0;
        if (AddVectoredExceptionHandler(1, &FirstChance))
            bits |= kCrashWatch_Vectored;
        using RtlSetFilter = void(NTAPI*)(PTOP_LEVEL_EXCEPTION_FILTER);
        if (const auto set = reinterpret_cast<RtlSetFilter>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlSetUnhandledExceptionFilter"))) {
            set(&Unhandled);
            bits |= kCrashWatch_Unhandled;
        }
        bits |= InstallRuntimeHandlers();

        // An error mode with SEM_NOGPFAULTERRORBOX (inherited from whatever started the game) turns Windows Error
        // Reporting off for the game: then a fast fail leaves nothing but its exit code.
        shared->errorMode = GetErrorMode();
        if (wer && RegisterWer(shared, helperDir))
            bits |= kCrashWatch_Wer;
        if (shared->errorMode & SEM_NOGPFAULTERRORBOX)
            DD_LOG_INFO("the game's error mode (0x%x) turns Windows Error Reporting off: fast fails leave only the exit code",
                        shared->errorMode);
        shared->crashWatch = bits;
        DD_LOG_INFO("crash capture: vectored %s, unhandled %s, WER %s; a crashing thread waits up to %u ms for the dump",
                    bits & kCrashWatch_Vectored ? "on" : "off", bits & kCrashWatch_Unhandled ? "on" : "off",
                    bits & kCrashWatch_Wer ? "on" : "off", holdMs);
        return bits;
    }
}
