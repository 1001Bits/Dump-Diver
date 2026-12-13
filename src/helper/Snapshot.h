#pragma once

// Everything a capture collects. The analysis reads only this, so it can be tested with
// hand-made snapshots.

#include "common/Protocol.h"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace dd::helper
{
    enum class ModuleKind
    {
        kOther,
        kGame,             // the game executable
        kSystem,           // Windows
        kRuntime,          // C/C++ runtimes shared by everything
        kGraphics,         // Direct3D / DXGI and GPU drivers
        kGraphicsInjector, // d3d11.dll / dxgi.dll / ENB / ReShade in the game folder
        kOverlay,          // Steam, Discord, RivaTuner, recording tools
        kScriptExtender,   // SKSE / F4SE runtime
        kGameLibrary,      // libraries that ship with the game (Bink, Steam API, NVIDIA GameWorks)
        kModTool,          // Mod Organizer's virtual file system
        kSelf,             // Dump Diver
        kPlugin,           // SKSE / F4SE plugins and other mod DLLs
        kTestHarness,      // test tools that drive the game (never a culprit)
    };

    struct Module
    {
        std::wstring  name;      // file name
        std::wstring  path;      // as the game sees it
        std::wstring  realPath;  // the file actually mapped (Mod Organizer's real mod folder)
        std::wstring  modName;   // Mod Organizer mod folder, if any
        std::wstring  version;
        std::uint64_t base = 0;
        std::uint64_t size = 0;
        ModuleKind    kind = ModuleKind::kOther;
        std::wstring  pdbId;     // CodeView RSDS "<GUID>-<age> <pdb>", read from PE debug dir at capture (file version 15)
        std::wstring  sha256;    // SHA-256 hex digest of suspect/involved plugin DLL on disk (file version 15)

        bool Contains(std::uint64_t address) const { return address >= base && address < base + size; }
    };

    struct Sample
    {
        std::vector<std::uint64_t> frames;  // frames[0] is the instruction pointer
    };

    struct Registers
    {
        std::uint64_t rip = 0, rsp = 0, rbp = 0, rbx = 0, rsi = 0, rdi = 0;
        std::uint64_t r12 = 0, r13 = 0, r14 = 0, r15 = 0;
        std::uint64_t rax = 0, rcx = 0, rdx = 0, r8 = 0, r9 = 0, r10 = 0, r11 = 0;
    };

    // A game record (TESForm) found in a thread's registers or stack.
    struct FormInfo
    {
        std::uint64_t             address = 0;
        std::uint32_t             formId = 0;
        std::uint8_t              formType = 0;
        std::wstring              className;  // from the game's RTTI: TESNPC, Character, TESObjectCELL...
        std::vector<std::wstring> files;      // plugins with this record, in load order: defined in the first,
                                              // last changed by the last
        int                       baseForm = -1;  // references: their base object
        int                       cell = -1;      // references: their cell
        std::wstring              problem;        // broken data found in the record, e.g. a face NPC loop
    };

    struct FormRef
    {
        int           form = -1;     // index into Snapshot::forms
        std::uint32_t samples = 0;   // samples it was seen in
        std::uint32_t offset = 0;    // 0 = a register, else bytes above RSP (smaller = nearer the running code)
    };

    struct ValueStat
    {
        std::uint32_t samples = 0;
        std::uint32_t offset = 0xFFFFFFFF;
    };

    struct ThreadData
    {
        std::uint32_t       tid = 0;
        std::wstring        name;
        std::uint64_t       startAddress = 0;
        std::uint64_t       cpuTime100ns = 0;   // user + kernel time spent during the sample window
        std::uint64_t       contextSwitches = 0; // during the sample window
        std::uint32_t       state = 0;           // KTHREAD_STATE at the end of the window
        std::uint32_t       waitReason = 0;
        bool                isMain = false;
        bool                ranHeartbeat = false;
        std::vector<Sample> samples;
        Registers           registers;   // from the last sample
        std::vector<std::uint8_t> stackTop; // the top of the stack from rsp, last sample
        std::vector<FormRef> forms;         // game records it was working on, most often seen first
    };

    enum class WctObject : std::uint32_t
    {
        kCriticalSection = 1,
        kSendMessage,
        kMutex,
        kAlpc,
        kCom,
        kThreadWait,
        kProcessWait,
        kThread,
        kComActivation,
        kUnknown,
        kSocketIo,
        kSmbIo,
    };

    struct WctNode
    {
        WctObject     type = WctObject::kUnknown;
        std::uint32_t processId = 0;  // thread nodes
        std::uint32_t threadId = 0;   // thread nodes
        std::uint32_t waitTime = 0;   // thread nodes, ms
        std::uint32_t contextSwitches = 0;
        std::uint32_t status = 0;
        std::wstring  objectName;
    };

    struct WaitChain
    {
        std::uint32_t        threadId = 0;
        bool                 cycle = false;
        std::vector<WctNode> nodes;  // nodes[0] is the thread itself
        // Windows was asked twice, before and after the sample window: 1 = the same wait both times,
        // 2 = it changed (it may be passing), 0 = asked once (older captures).
        std::uint8_t         confirmed = 0;
    };

    struct Dialog
    {
        std::uint32_t threadId = 0;
        std::wstring  title;
        std::wstring  text;
        std::wstring  className;
        bool          visible = false;
    };

    // A lock held by another thread, found near a thread that sleeps in a retry loop.
    // An error or warning the graphics driver (or Windows' display service) logged to the System event log
    // while the game ran, such as a driver reset after a GPU timeout (Display 4101, nvlddmkm 153).
    struct GpuDriverEvent
    {
        std::wstring  time;  // local time
        std::wstring  provider;
        std::uint32_t id = 0;
        std::uint32_t level = 0;  // 1 critical, 2 error, 3 warning
        double        secondsBefore = 0;  // before the capture
        std::wstring  message;
    };

    // Video memory of one graphics card at the capture, from Windows' GPU memory counters (what Task Manager shows).
    struct VideoMemory
    {
        std::wstring  adapter;            // e.g. "NVIDIA GeForce RTX 3070"
        std::uint64_t dedicatedTotal = 0; // the card's own memory
        std::uint64_t dedicatedUsed = 0;  // in use by every program
        std::uint64_t gameDedicated = 0;  // in use by the game
        std::uint64_t gameShared = 0;     // the game's graphics data kept in system memory instead
    };

    // A list of jobs in the game's own job system (BSJobs) that a thread waits for, read from memory: the game hands
    // the jobs out to its job threads one by one, and the waiting thread goes on once each has run.
    struct JobEntry
    {
        std::uint64_t function = 0;  // the code the job runs
        std::uint64_t argument = 0;  // what it runs on
        int           form = -1;     // the argument as a game record (index into forms), if it is one
    };

    struct JobListWait
    {
        std::uint32_t         threadId = 0;   // the thread waiting for the list
        std::uint64_t         address = 0;
        std::uint32_t         count = 0;      // jobs in the list
        std::uint32_t         handedOut = 0;  // jobs given to a thread so far
        std::uint32_t         stages = 0;
        std::int64_t          pending = 0;    // jobs of the last stage not finished
        std::uint64_t         generation = 0; // counts the list's runs: a list run again in between is not stuck
        bool                  confirmed = false;  // the same a few seconds later
        std::vector<JobEntry> notHandedOut;   // jobs no thread has taken (at most 16)
        bool                       closed = false;  // the game's start step added its closing entry (a marker, not a job)
        std::vector<std::uint64_t> jobCodes;        // the functions its jobs run (up to 8): finds the threads running them
    };

    // A thread inside the game's read/write lock wait (BSReadWriteLock::LockForRead / LockForWrite), and the lock it
    // waits for, read from that function's own frame (it keeps the lock in RDI): exact even when the memory no longer
    // holds a lock, and for a thread asleep between tries.
    // Something in memory that still points at the object an overwritten lock sits in (or into it, up to the lock). Code
    // that kept such a pointer after the game freed that object and reused the memory is the likeliest thing that wrote
    // over the lock: its own data structures still hold the address.
    enum class RefPlace : std::uint8_t
    {
        kHeap,    // somewhere in the heap
        kStack,   // on a thread's stack
        kModule,  // reached from a DLL's own global variables (directly, or through a container they hold)
    };

    struct LockReference
    {
        std::uint64_t address = 0;       // where the pointer is
        std::uint64_t target = 0;        // the address it holds
        RefPlace      place = RefPlace::kHeap;
        std::uint32_t threadId = 0;      // kStack: whose stack
        std::wstring  module;            // kModule: the DLL whose globals lead to it
        std::uint64_t moduleOffset = 0;  // kModule: the global's offset in that DLL
        std::wstring  how;               // kModule: "a pointer", "a std::vector", "a std::set or std::map", ...
        std::wstring  heldAmong;         // the class most entries next to it (or in its container) point at, if any
        std::uint32_t heldAmongCount = 0;
    };

    // A file a busy thread was reading at the capture (a BSResource::LooseFileStream on its stack or in a register;
    // a .bsa archive when the game unpacks an archived file), with what is on disk (file version 14).
    struct FileRead
    {
        std::uint32_t threadId = 0;
        std::wstring  stream;            // the game's path: "Data\Skyrim - Textures5.bsa"
        std::wstring  realPath;          // the file on disk (the mod manager's folder for a mod's file); empty: unknown
        std::uint64_t fileSize = 0;
        bool          archiveChecked = false;  // a .bsa whose contents list was read from disk
        std::uint32_t entries = 0;
        std::uint32_t pastEnd = 0;       // entries whose data runs past the end of the file: the archive is cut short
        std::wstring  firstPastEnd;      // the first of them: "textures\architecture\solitude\swall01.dds"
    };

    struct LockWait
    {
        std::uint32_t threadId = 0;
        std::uint64_t lockAddress = 0;
        bool          forWrite = false;
        double        share = 0;       // the thread's samples inside the wait
        bool          readable = false;
        std::uint64_t raw = 0;         // the lock's 8 bytes at capture: writer thread id, then the count word
        bool          valid = false;   // they make sense as a lock

        // When it is not a lock (filled by the capture's reference search, file version 9):
        std::uint64_t              objectAddress = 0;  // the object the lock sits in, named by its RTTI (0: none found)
        std::wstring               objectType;
        std::vector<LockReference> references;         // the ones kept (the totals below count all)
        std::uint32_t              moduleReferences = 0, heapReferences = 0, stackReferences = 0;
        std::wstring               formerType;         // the class the memory most likely held before (from references)
        std::uint32_t              formerTypeVotes = 0;
        std::uint64_t              scannedBytes = 0;
        std::uint32_t              scanMilliseconds = 0;
        bool                       scanComplete = false;
    };

    // A job added to a game job list at the wrong moment, from the job list watch of a 1.0.3 test build (removed):
    // kept only so its captures still load.
    struct JobAddInfo
    {
        std::uint64_t              qpc = 0;
        std::uint64_t              list = 0;  // the same address JobListWait::address reports
        std::uint64_t              code = 0;
        std::uint64_t              argument = 0;
        std::uint64_t              generation = 0;
        std::uint32_t              threadId = 0;       // the thread that added it
        std::uint32_t              otherThreadId = 0;  // the thread filling the list in the same run (0: none)
        std::uint32_t              index = 0;          // its place in the list (0 = first)
        std::uint32_t              started = 0;        // 1: the list had already started
        std::vector<std::uint64_t> frames;             // the adding code's stack, innermost first
        std::uint64_t              otherCallSite = 0;  // the code that started the filling thread's run of adds
    };

    struct LockHit
    {
        std::uint32_t waiterTid = 0;
        std::uint64_t lockAddress = 0;
        std::uint32_t ownerTid = 0;
        std::uint32_t count = 0;
        bool          readWrite = false;  // BSReadWriteLock held for writing
        bool          inGameData = false; // inside the game executable's data, not the heap
        std::wstring  foundIn;            // "RBX", "RSP+0x28"
        bool          ownerAlive = true;  // false: the owner thread has exited, nothing will release it
        bool          broken = false;     // writer flag with no count: unlocked in the wrong order
        // BSReadWriteLock held for reading: it records no owner, so ownerTid is the first of the threads that
        // hold the lock's address in a register (the likely holders).
        bool                       readHeld = false;
        std::vector<std::uint32_t> likelyHolders;
        // The object a heap lock is a known member of (a mesh's vertex data lock: BSDynamicTriShape), read at
        // capture: its class and its own name (a head mesh is named after its head part). Empty when not known.
        std::wstring objectClass;
        std::wstring objectName;
    };

    // From the game plugin: an engine lock a thread still held when a message handler returned or
    // when the thread exited (see LockRecord in Protocol.h), and what the lock looked like at capture.
    struct LockRecordInfo
    {
        std::uint64_t  qpc = 0;
        std::uint64_t  lockAddress = 0;
        std::uint64_t  code = 0;  // the handler, or the thread's start address
        std::uint32_t  threadId = 0;
        LockRecordKind kind = LockRecordKind::kNone;
        std::uint32_t  lockWord = 0;
        std::uint32_t  messageType = 0;
        std::uint64_t  current = 0;  // the lock's 8 bytes at capture
    };

    struct TaskInFlight
    {
        std::uint32_t threadId = 0;
        std::uint64_t startQpc = 0;
        std::uint64_t runAddress = 0;
        std::uint64_t callerAddress = 0;
        std::uint64_t queuedQpc = 0;
        std::uint32_t kind = 0;
    };

    struct EventRecord
    {
        std::uint64_t qpc = 0;
        EventType     type = EventType::kNone;
        std::uint32_t threadId = 0;
        std::uint64_t a = 0;
    };

    enum class CaptureReason
    {
        kFreeze,
        kStartup,
        kManual,
        kEndlessLoading,
        kCrash,      // the game crashed: one of its handlers or the WER module handed the crash over
        kGameEnded,  // the game ended with an error code and nothing handed a crash over (file version 10)
    };

    // A register of the crashing thread at the crash, and what it pointed at (file version 11).
    struct RegisterValue
    {
        std::wstring  name;  // "RAX"
        std::uint64_t value = 0;
        bool          readable = false;  // the memory it points at could be read
        std::wstring  className;         // the class of the object it points at (its vtable's RTTI); empty: none
        std::int32_t  classOffset = 0;   // where that vtable sits in the whole object (not 0: a base class part)
        std::wstring  objectName;        // the object's own name: a behavior node's or scene graph object's name, or a
                                         // game record's form ID and display name ("[0x00109910] \"Salmon\"")
    };

    // An object the crashing thread's stack points at, named by its RTTI (file version 11).
    struct StackObject
    {
        std::uint32_t offset = 0;   // bytes above RSP
        std::uint64_t address = 0;  // the value on the stack
        std::wstring  className;
        std::int32_t  classOffset = 0;
        std::wstring  objectName;
    };

    // The crash a capture is about (kCrash), or how the game ended (kGameEnded).
    struct CrashInfo
    {
        std::uint32_t              source = 0;  // CrashSource (Protocol.h)
        std::uint32_t              threadId = 0;
        std::uint32_t              code = 0;
        std::uint64_t              address = 0;
        std::vector<std::uint64_t> parameters;
        std::uint32_t              crashWatch = 0;  // CrashWatch bits the plugin installed
        std::uint32_t              errorMode = 0;   // the game's error mode (SEM_NOGPFAULTERRORBOX: no WER)
        bool                       dumpSkipped = false;  // another tool writes the minidump of this crash
        std::wstring               dumpOwner;
        // kGameEnded:
        std::uint32_t              exitCode = 0;
        bool                       eventFound = false;  // Windows' Application log Event 1000 for this process
        std::wstring               faultModule;
        std::wstring               faultModuleVersion;
        std::uint64_t              faultOffset = 0;
        std::uint32_t              eventCode = 0;
        std::wstring               localDump;  // a WER LocalDumps file for this crash, if one was written
        std::vector<std::uint8_t>  instruction;   // kCrash: up to 16 code bytes at the crash address (file version 11)
        std::vector<RegisterValue> registers;     // kCrash: the crashing thread's registers (file version 11)
        std::vector<StackObject>   stackObjects;  // kCrash: objects its stack points at, nearest first (file version 11)
    };

    // A non-noise first-chance exception seen before the capture (file version 15).
    struct ExceptionNote
    {
        std::uint64_t qpc = 0;
        std::uint32_t threadId = 0;
        std::uint32_t code = 0;
        std::uint64_t address = 0;
        std::uint64_t param0 = 0;
        std::uint64_t param1 = 0;
    };

    struct Snapshot
    {
        Game          game = Game::kUnknown;
        CaptureReason reason = CaptureReason::kFreeze;
        std::uint32_t processId = 0;
        std::uint32_t mainThreadId = 0;
        std::uint32_t heartbeatThreadId = 0;
        std::uint32_t runtimeVersion = 0;
        std::uint32_t stateFlags = 0;
        std::uint64_t qpcFrequency = 1;
        std::uint64_t captureQpc = 0;
        std::uint64_t heartbeatQpc = 0;
        std::uint64_t loadStartQpc = 0;
        double        heartbeatAgeSeconds = 0;
        double        sampleSeconds = 0;
        bool          windowHung = false;
        bool          windowForeground = false;
        bool          recovered = false;  // the heartbeat came back during the capture
        bool          taskTracking = false;
        bool          loadingWatch = false;
        std::uint32_t lockWatch = 0;  // bit 0: message handlers checked, bit 1: thread exits checked
        double        loadingScreenSeconds = 0;  // how long the current loading screen has been up; 0 = none
        std::wstring  exePath;
        std::wstring  timeText;  // local time of the capture

        std::vector<Module>       modules;
        std::vector<ThreadData>   threads;
        std::vector<WaitChain>    chains;
        std::vector<Dialog>       dialogs;
        std::vector<LockHit>      locks;
        std::vector<TaskInFlight> tasks;
        std::vector<EventRecord>  events;
        std::vector<FormInfo>     forms;
        std::vector<LockRecordInfo> lockRecords;
        std::vector<GpuDriverEvent> gpuEvents;  // newest first
        std::vector<VideoMemory>    videoMemory;  // cards the game uses, most used first
        std::vector<JobListWait>    jobLists;     // game job lists that threads wait for
        std::uint32_t               jobWatch = 0;  // test-build captures only (the job list watch was removed)
        std::vector<JobAddInfo>     jobAdds;       // test-build captures only
        std::vector<LockWait>       lockWaits;     // threads in the game's lock wait, with the lock they wait for
        CrashInfo                   crash;         // kCrash and kGameEnded captures
        std::vector<FileRead>       fileReads;     // files busy threads were reading (freeze captures)
        std::vector<ExceptionNote>  recentExceptions;  // recent non-noise first-chance exceptions before capture (file version 15)

        std::map<std::uint64_t, std::wstring> symbols;       // address -> "module!function+0x12"
        // Game code -> "Class::Function+0x12" from the GameNames file for this build, shown in the text report only; the
        // analysis keeps the plain "SkyrimSE.exe+0x..." of symbols (file version 11).
        std::map<std::uint64_t, std::wstring> gameFunctions;
        std::map<std::uint64_t, bool>         gpuPollSites;  // return address in the game -> polls a GPU query

        int ModuleAt(std::uint64_t address) const
        {
            for (std::size_t i = 0; i < modules.size(); ++i) {
                if (modules[i].Contains(address))
                    return static_cast<int>(i);
            }
            return -1;
        }

        const ThreadData* Thread(std::uint32_t tid) const
        {
            for (const auto& t : threads) {
                if (t.tid == tid)
                    return &t;
            }
            return nullptr;
        }

        double Seconds(std::uint64_t from, std::uint64_t to) const
        {
            if (!from || to < from || !qpcFrequency)
                return 0;
            return static_cast<double>(to - from) / static_cast<double>(qpcFrequency);
        }
    };
}
