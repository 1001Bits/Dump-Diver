#pragma once

// Shared memory between the game plugin and DumpDiverHelper.exe.
// The plugin creates "Local\DumpDiver.<pid>"; the helper maps it read-only.
// Bump kProtocolVersion on any layout change.

#include <cstdint>

namespace dd
{
    inline constexpr std::uint32_t kMagic = 0x31564444;  // "DDV1"
    inline constexpr std::uint32_t kProtocolVersion = 8;
    inline constexpr wchar_t       kMappingPrefix[] = L"Local\\DumpDiver.";

    enum class Game : std::uint32_t
    {
        kUnknown = 0,
        kSkyrim = 1,
        kFallout4 = 2,
        kStarfield = 3,
    };

    enum StateFlag : std::uint32_t
    {
        kState_DataLoaded = 1u << 0,
        kState_LoadingSave = 1u << 1,
        kState_Saving = 1u << 2,
    };

    enum class EventType : std::uint32_t
    {
        kNone = 0,
        kPluginLoaded,
        kHelperStarted,
        kPostLoad,
        kInputLoaded,
        kDataLoaded,
        kNewGame,
        kPreLoadGame,
        kPostLoadGame,  // a = 1 when the load succeeded
        kSaveGame,
        kPostSaveGame,
        kDeleteGame,
        kFirstHeartbeat,
        kLoadingScreenOpened,
        kLoadingScreenClosed,  // a = milliseconds it was up
    };

    struct Event
    {
        std::uint64_t qpc;
        std::uint32_t type;
        std::uint32_t threadId;
        std::uint64_t a;
        std::uint64_t b;
    };
    static_assert(sizeof(Event) == 32);

    // One slot per thread that has run a task queued through the script extender's task
    // interface. Only the owning thread writes it; sequence is odd while it does.
    struct TaskSlot
    {
        volatile std::uint32_t threadId;
        volatile std::uint32_t sequence;
        volatile std::uint64_t startQpc;       // 0 when the thread runs no tracked task
        volatile std::uint64_t runAddress;     // the task's Run function
        volatile std::uint64_t callerAddress;  // return address of the AddTask call that queued it
        volatile std::uint64_t queuedQpc;
        volatile std::uint64_t completed;
        volatile std::uint32_t kind;  // 0 = AddTask, 1 = AddUITask (Skyrim/FO4), 2 = AddPermanentTask (SFSE)
        volatile std::uint32_t depth;
    };
    static_assert(sizeof(TaskSlot) == 56);

    // Settings the plugin read from its ini, handed to the helper so it never has to find the
    // ini itself (under Mod Organizer the file may only exist in the virtual Data folder).
    struct HelperSettings
    {
        std::uint32_t freezeSeconds;
        std::uint32_t loadingSeconds;
        std::uint32_t startupSeconds;
        std::uint32_t sampleMilliseconds;
        std::uint32_t sampleHz;
        std::uint32_t writeDump;
        std::uint32_t fullMemoryDump;
        std::uint32_t keepRecovered;
        std::uint32_t hotkeyModifiers;
        std::uint32_t hotkeyKey;
        std::uint32_t maxReports;
        std::uint32_t loadingScreenSeconds;   // a loading screen up longer than this is endless
        std::uint32_t loadingScreenAdaptive;  // 1: the limit grows to 3x the longest loading screen seen
        std::uint32_t freezePrompt;           // 1: after a freeze report, ask whether to quit and open it
        std::uint32_t crashPrompt;            // 1: once a crashed game has closed, ask whether to open the crash report
        wchar_t       outputDir[520];
    };

    // An engine lock (BSReadWriteLock / BSSpinLock in the game executable's data) that a thread
    // still held at a moment it should have held none: when a plugin's message handler returned,
    // or when the thread exited. Nothing else releases such a lock, so the next thread that
    // wants it waits forever.
    enum class LockRecordKind : std::uint32_t
    {
        kNone = 0,
        kLeftByHandler = 1,  // a message handler returned holding it; code = the handler
        kHeldAtExit = 2,     // the thread exited holding it; code = the thread's start address
    };

    struct LockRecord
    {
        volatile std::uint64_t qpc;
        volatile std::uint64_t lockAddress;
        volatile std::uint64_t code;
        volatile std::uint32_t threadId;  // the thread holding the lock
        volatile std::uint32_t kind;
        volatile std::uint32_t lockWord;  // the lock's second half when it was seen
        volatile std::uint32_t messageType;
    };
    static_assert(sizeof(LockRecord) == 40);

    // A crash caught in the game (the first vectored handler, the unhandled-exception filter, the C runtime's error
    // handlers) or by Dump Diver's WER module in WerFault.exe: the faulting thread's exception and registers, so the
    // helper can write the dump from outside. The writer claims a free slot (state 0 -> 1), fills it, marks it ready (2),
    // signals kCrashEventPrefix<pid> and waits a bounded time on kCrashDonePrefix<pid>.<slot>, which the helper sets once
    // the dump is written. The helper only reads this memory.
    enum class CrashSource : std::uint32_t
    {
        kNone = 0,
        kVectored = 1,          // heap corruption or a stack overflow, seen by the first vectored handler
        kUnhandled = 2,         // an exception no handler took, before any crash logger's top-level filter
        kAbort = 3,             // the C runtime's abort (std::terminate included)
        kPureCall = 4,          // a pure virtual function was called
        kInvalidParameter = 5,  // a C runtime function was given an invalid parameter
        kWer = 6,               // Windows Error Reporting: a fast fail, which no handler in the game ever sees
    };

    enum CrashWatch : std::uint32_t
    {
        kCrashWatch_Vectored = 1u << 0,
        kCrashWatch_Unhandled = 1u << 1,
        kCrashWatch_Abort = 1u << 2,
        kCrashWatch_PureCall = 1u << 3,
        kCrashWatch_InvalidParameter = 1u << 4,
        kCrashWatch_Wer = 1u << 5,
    };

    struct CrashRecord  // EXCEPTION_RECORD without its chain pointer
    {
        std::uint32_t code;
        std::uint32_t flags;
        std::uint64_t address;
        std::uint32_t parameterCount;
        std::uint32_t reserved;
        std::uint64_t parameters[15];
    };
    static_assert(sizeof(CrashRecord) == 144);

    inline constexpr std::uint32_t kCrashContextBytes = 1232;  // sizeof(CONTEXT) on x64

    struct CrashSlot
    {
        volatile std::uint32_t state;  // 0 free, 1 being written, 2 ready for the helper
        std::uint32_t          threadId;
        std::uint32_t          source;  // CrashSource
        std::uint32_t          reserved;
        std::uint64_t          qpc;
        std::uint64_t          reserved2;
        CrashRecord            record;
        alignas(16) std::uint8_t context[kCrashContextBytes];
    };
    static_assert(sizeof(CrashSlot) == 32 + 144 + kCrashContextBytes);

    inline constexpr std::uint32_t kTaskSlots = 64;
    inline constexpr std::uint32_t kEventCount = 512;
    inline constexpr std::uint32_t kLockRecords = 32;
    inline constexpr std::uint32_t kCrashSlots = 4;
    inline constexpr std::uint32_t kExceptionCount = 32;

    // A non-noise first-chance exception seen before a freeze or crash (recorded lock-free in the VEH).
    struct ExceptionBreadcrumb
    {
        std::uint64_t qpc;
        std::uint32_t threadId;
        std::uint32_t code;
        std::uint64_t address;
        std::uint64_t param0;
        std::uint64_t param1;
    };
    static_assert(sizeof(ExceptionBreadcrumb) == 40);
    inline constexpr wchar_t       kCrashEventPrefix[] = L"Local\\DumpDiver.Crash.";      // + pid: a slot is ready
    inline constexpr wchar_t       kCrashDonePrefix[] = L"Local\\DumpDiver.CrashDone.";   // + pid + "." + slot: dump written
    inline constexpr wchar_t       kCrashCaptureMutexPrefix[] = L"Local\\CrashCapture.";  // + pid: one minidump per crash,
                                                                                         // shared with Buffout 4 Redux


    struct Header
    {
        std::uint32_t magic;
        std::uint32_t version;
        std::uint32_t size;
        std::uint32_t game;
        std::uint32_t pluginVersion;
        std::uint32_t runtimeVersion;  // packed the way the script extender reports it
        std::uint32_t processId;
        std::uint32_t mainThreadId;  // the game window's thread once it exists (until then the thread that loaded the plugin)
        std::uint64_t qpcFrequency;
        std::uint64_t startQpc;

        volatile std::uint64_t heartbeatQpc;  // 0 until the first heartbeat task ran
        volatile std::uint64_t heartbeatCount;
        volatile std::uint32_t heartbeatThreadId;
        volatile std::uint32_t stateFlags;
        volatile std::uint64_t loadStartQpc;
        volatile std::uint32_t helperProcessId;
        volatile std::uint32_t taskTracking;  // 1 when other plugins' tasks are tracked
        volatile std::uint32_t taskSlotCount;
        volatile std::uint32_t captureRequests;  // the settings page's "Write a report now": each change asks for a manual report
        volatile std::uint64_t tasksQueued;
        volatile std::uint64_t eventIndex;  // total events written; the ring holds the last kEventCount

        // Loading screen, seen through the game's LoadingMenu: opened at its first AdvanceMovie,
        // closed when it is destroyed or stops advancing while the game still runs tasks.
        volatile std::uint64_t loadingOpenQpc;     // 0 while no loading screen is up
        volatile std::uint64_t loadingAdvanceQpc;  // last AdvanceMovie of the loading screen
        volatile std::uint32_t loadingWatch;       // 1 when the LoadingMenu hooks are installed
        volatile std::uint32_t loadingCount;
        volatile std::uint32_t loadingLastMs;
        volatile std::uint32_t loadingLongestMs;

        HelperSettings settings;
        TaskSlot       tasks[kTaskSlots];
        Event          events[kEventCount];

        volatile std::uint32_t lockWatch;        // bit 0: message handlers checked, bit 1: thread exits checked
        volatile std::uint32_t lockRecordCount;  // total written; the ring holds the first kLockRecords
        LockRecord             lockRecords[kLockRecords];

        volatile std::uint32_t crashWatch;   // CrashWatch bits: what the plugin installed
        volatile std::uint32_t errorMode;    // the game's error mode at load: SEM_NOGPFAULTERRORBOX turns WER off
        volatile std::uint32_t crashClaims;  // slots claimed so far (a crash already handed over is not taken twice)
        volatile std::uint32_t crashHoldMs;  // how long a crashing thread waits for the helper's dump
        wchar_t                werModule[520];  // the WER module's real path, as registered for the current user
        CrashSlot              crashes[kCrashSlots];

        volatile std::uint64_t exceptionIndex;  // total first-chance exceptions recorded; ring holds last kExceptionCount
        ExceptionBreadcrumb    exceptions[kExceptionCount];
    };

    inline constexpr std::uint32_t PackVersion(std::uint32_t major, std::uint32_t minor, std::uint32_t build)
    {
        return (major << 24) | (minor << 16) | ((build & 0xFFF) << 4);
    }
}
