// Unit tests of the analysis on hand-made snapshots. Starts no processes.

#include "helper/Analyze.h"
#include "helper/Archives.h"
#include "helper/SnapshotFile.h"
#include "helper/Capture.h"
#include "helper/GameLabels.h"
#include "helper/GameNames.h"
#include "helper/Process.h"
#include "helper/Records.h"
#include "helper/References.h"
#include "helper/Report.h"

#include <windows.h>
#include <psapi.h>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <new>
#include <set>
#include <vector>

using namespace dd;
using namespace dd::helper;

struct TESFile
{
    std::uint8_t pad[0x58];
    char         fileName[260];
};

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
    TESFileArray* files = nullptr;
    std::uint32_t formFlags = 0;
    std::uint32_t formID = 0;
    std::uint16_t inGameFlags = 0;
    std::uint8_t  formType = 0;
    std::uint8_t  pad1B = 0;
    std::uint32_t pad1C = 0;
};

class TESNPC final : public TESForm
{};

class TESObjectREFR : public TESForm
{
public:
    std::uint8_t pad20[0x20]{};
    TESForm*     baseObject = nullptr;
    std::uint8_t pad48[0x18]{};
    TESForm*     parentCell = nullptr;
};

class Character final : public TESObjectREFR
{};

class NotAForm
{
public:
    virtual ~NotAForm() = default;
    std::uint64_t value = 0x14;
};

namespace
{
    int g_failed = 0;

#define CHECK(condition)                                                              \
    do {                                                                              \
        if (!(condition)) {                                                           \
            ++g_failed;                                                               \
            std::printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition);       \
        }                                                                             \
    } while (0)

    constexpr std::uint64_t kGame = 0x140000000;
    constexpr std::uint64_t kNtdll = 0x7FF800000000;
    constexpr std::uint64_t kKernelBase = 0x7FF810000000;
    constexpr std::uint64_t kUser32 = 0x7FF820000000;
    constexpr std::uint64_t kDriver = 0x7FF830000000;
    constexpr std::uint64_t kCulprit = 0x180000000;
    constexpr std::uint64_t kDecoy = 0x190000000;
    constexpr std::uint64_t kExtender = 0x1A0000000;

    constexpr std::uint64_t kNtDelay = kNtdll + 0x1014;
    constexpr std::uint64_t kNtWait = kNtdll + 0x2014;
    constexpr std::uint64_t kSleepEx = kKernelBase + 0x3000;
    constexpr std::uint64_t kWaitSingle = kKernelBase + 0x4000;
    constexpr std::uint64_t kUserWait = kUser32 + 0x5014;
    constexpr std::uint64_t kMessageBox = kUser32 + 0x6000;
    constexpr std::uint64_t kEnterCs = kNtdll + 0x7000;
    constexpr std::uint64_t kThreadStart = kKernelBase + 0x8000;
    constexpr std::uint64_t kNtRead = kNtdll + 0x9014;
    constexpr std::uint64_t kReadFile = kKernelBase + 0xA000;

    Module MakeModule(const wchar_t* name, std::uint64_t base, ModuleKind kind)
    {
        Module m;
        m.name = name;
        m.path = name;
        m.realPath = name;
        m.base = base;
        m.size = 0x1000000;
        m.kind = kind;
        return m;
    }

    Snapshot BaseSnapshot()
    {
        Snapshot s;
        s.game = Game::kSkyrim;
        s.processId = 100;
        s.mainThreadId = 4;
        s.qpcFrequency = 10000000;
        s.captureQpc = 200000000;
        s.heartbeatQpc = 100000000;
        s.heartbeatAgeSeconds = 10;
        s.sampleSeconds = 3;
        s.taskTracking = true;
        s.modules = {
            MakeModule(L"SkyrimSE.exe", kGame, ModuleKind::kGame),
            MakeModule(L"ntdll.dll", kNtdll, ModuleKind::kSystem),
            MakeModule(L"KERNELBASE.dll", kKernelBase, ModuleKind::kSystem),
            MakeModule(L"user32.dll", kUser32, ModuleKind::kSystem),
            MakeModule(L"nvwgf2umx.dll", kDriver, ModuleKind::kGraphics),
            MakeModule(L"Culprit.dll", kCulprit, ModuleKind::kPlugin),
            MakeModule(L"Decoy.dll", kDecoy, ModuleKind::kPlugin),
            MakeModule(L"skse64_1_5_97.dll", kExtender, ModuleKind::kScriptExtender),
        };
        s.symbols[kNtDelay] = L"ntdll.dll!NtDelayExecution+0x14";
        s.symbols[kNtWait] = L"ntdll.dll!NtWaitForSingleObject+0x14";
        s.symbols[kSleepEx] = L"KERNELBASE.dll!SleepEx+0x9a";
        s.symbols[kNtRead] = L"ntdll.dll!NtReadFile+0x14";
        s.symbols[kReadFile] = L"KERNELBASE.dll!ReadFile+0x8d";
        s.symbols[kWaitSingle] = L"KERNELBASE.dll!WaitForSingleObjectEx+0x8e";
        s.symbols[kUserWait] = L"user32.dll!NtUserWaitMessage+0x14";
        s.symbols[kMessageBox] = L"user32.dll!MessageBoxW+0x40";
        s.symbols[kEnterCs] = L"ntdll.dll!RtlEnterCriticalSection+0x30";
        return s;
    }

    ThreadData MakeThread(std::uint32_t tid, std::vector<std::uint64_t> frames, double cpuShare, std::uint64_t start = kThreadStart)
    {
        ThreadData t;
        t.tid = tid;
        t.startAddress = start;
        t.cpuTime100ns = static_cast<std::uint64_t>(cpuShare * 3 * 1e7);
        t.contextSwitches = cpuShare > 0.1 ? 30 : 0;
        for (int i = 0; i < 40; ++i)
            t.samples.push_back({ frames });
        return t;
    }

    // A running thread whose top frame changes from sample to sample.
    ThreadData MakeBusyThread(std::uint32_t tid, std::uint64_t base, std::vector<std::uint64_t> below, std::uint64_t start = kThreadStart)
    {
        ThreadData t = MakeThread(tid, {}, 0.95, start);
        t.samples.clear();
        for (int i = 0; i < 40; ++i) {
            std::vector<std::uint64_t> frames{ base + 0x100 + static_cast<std::uint64_t>(i % 7) * 0x10 };
            frames.insert(frames.end(), below.begin(), below.end());
            t.samples.push_back({ frames });
        }
        return t;
    }

    // Six idle decoy workers waiting in their own code.
    void AddDecoyPool(Snapshot& s)
    {
        for (std::uint32_t i = 0; i < 6; ++i)
            s.threads.push_back(MakeThread(100 + i * 4, { kNtWait, kWaitSingle, kDecoy + 0x500 }, 0, kDecoy + 0x400));
    }

    bool HasSuspect(const Verdict& v, const Snapshot& s, const wchar_t* name)
    {
        for (const auto& suspect : v.suspects) {
            if (s.modules[static_cast<std::size_t>(suspect.module)].name == name)
                return true;
        }
        return false;
    }

    const wchar_t* Top(const Verdict& v, const Snapshot& s)
    {
        return v.suspects.empty() ? L"" : s.modules[static_cast<std::size_t>(v.suspects.front().module)].name.c_str();
    }

    void MainBusyInPlugin()
    {
        std::printf("main thread busy in a plugin\n");
        Snapshot s = BaseSnapshot();
        s.threads.push_back(MakeBusyThread(4, kCulprit, { kDecoy + 0x100, kGame + 0x2000 }));
        AddDecoyPool(s);
        const Verdict v = Analyze(s);
        CHECK(v.kind == L"main_thread_loop_in_plugin");
        CHECK(std::wstring(Top(v, s)) == L"Culprit.dll");
        CHECK(!v.suspects.empty() && v.suspects.front().confidence == Confidence::kHigh);
        CHECK(!HasSuspect(v, s, L"Decoy.dll"));
    }

    void EngineWaitWithHookOnPathBlamesNobody()
    {
        std::printf("engine wait with a hook below it blames nobody\n");
        Snapshot s = BaseSnapshot();
        s.threads.push_back(MakeThread(4, { kNtWait, kWaitSingle, kGame + 0x3000, kDecoy + 0x100, kGame + 0x2000 }, 0));
        AddDecoyPool(s);
        const Verdict v = Analyze(s);
        CHECK(v.kind == L"engine_wait");
        CHECK(v.suspects.empty());
    }

    void EngineWaitWithBusyWorker()
    {
        std::printf("engine wait while a game thread is busy in a plugin\n");
        Snapshot s = BaseSnapshot();
        s.threads.push_back(MakeThread(4, { kNtWait, kWaitSingle, kGame + 0x3000, kDecoy + 0x100 }, 0));
        s.threads.push_back(MakeBusyThread(8, kCulprit, { kGame + 0x4000 }, kGame + 0x9000));
        AddDecoyPool(s);
        const Verdict v = Analyze(s);
        CHECK(v.kind == L"engine_wait");
        CHECK(std::wstring(Top(v, s)) == L"Culprit.dll");
        CHECK(!v.suspects.empty() && v.suspects.front().confidence == Confidence::kMedium);
        CHECK(!HasSuspect(v, s, L"Decoy.dll"));
    }

    void BusyWorkerRunsOwnTask()
    {
        std::printf("a game thread runs a plugin's own unfinished task\n");
        Snapshot s = BaseSnapshot();
        s.threads.push_back(MakeThread(4, { kNtWait, kWaitSingle, kGame + 0x3000 }, 0));
        s.threads.push_back(MakeBusyThread(8, kCulprit, { kCulprit + 0x900, kGame + 0x4000 }, kGame + 0x9000));
        TaskInFlight task;
        task.threadId = 8;
        task.startQpc = 100050000;  // 5 ms after the last heartbeat: the task that stopped it
        task.runAddress = kCulprit + 0x900;
        task.callerAddress = kCulprit + 0xA00;
        s.tasks.push_back(task);
        const Verdict v = Analyze(s);
        CHECK(v.kind == L"engine_wait");
        CHECK(std::wstring(Top(v, s)) == L"Culprit.dll");
        CHECK(!v.suspects.empty() && v.suspects.front().confidence == Confidence::kHigh);
        CHECK(!v.suspects.empty() && v.suspects.front().reasons.size() == 2);
    }

    void PluginLoopAroundEngine()
    {
        std::printf("a plugin loops around game functions (most samples in game code)\n");
        Snapshot   s = BaseSnapshot();
        ThreadData t = MakeThread(4, {}, 0.95);
        t.samples.clear();
        for (int i = 0; i < 100; ++i) {
            const std::uint64_t alloc = kGame + 0x5000 + static_cast<std::uint64_t>(i % 5) * 0x10;
            if (i % 20 == 0)
                t.samples.push_back({ { kCulprit + 0x2280, kGame + 0x2000 } });  // back in its own code
            else
                t.samples.push_back({ { alloc, kGame + 0x6000, kCulprit + 0x228C, kGame + 0x2000 } });
        }
        s.threads.push_back(t);
        const Verdict v = Analyze(s);
        CHECK(v.kind == L"main_thread_loop_in_plugin");
        CHECK(std::wstring(Top(v, s)) == L"Culprit.dll");
        CHECK(!v.suspects.empty() && v.suspects.front().confidence == Confidence::kHigh);
    }

    void StuckInExtenderCallback()
    {
        std::printf("a loader thread stuck inside a plugin's SKSE callback, main thread spin-waiting\n");
        Snapshot s = BaseSnapshot();
        s.reason = CaptureReason::kStartup;
        s.heartbeatQpc = 0;
        ThreadData main = MakeThread(4, { kNtDelay, kSleepEx, kGame + 0x3000, kGame + 0x2000 }, 0.9);
        main.contextSwitches = 3000;
        s.threads.push_back(main);
        ThreadData loader = MakeThread(8, {}, 0.95, kGame + 0x9000);
        loader.samples.clear();
        for (int i = 0; i < 100; ++i) {
            const std::uint64_t alloc = kGame + 0x5000 + static_cast<std::uint64_t>(i % 5) * 0x10;
            loader.samples.push_back({ { alloc, kGame + 0x6000, kCulprit + 0x228C, kExtender + 0x100, kGame + 0x7000 } });
        }
        s.threads.push_back(loader);
        AddDecoyPool(s);
        const Verdict v = Analyze(s);
        CHECK(v.kind == L"engine_wait");
        CHECK(std::wstring(Top(v, s)) == L"Culprit.dll");
        CHECK(!v.suspects.empty() && v.suspects.front().confidence >= Confidence::kMedium);
        CHECK(!HasSuspect(v, s, L"Decoy.dll"));
    }

    void SpinWaitBetweenSleeps()
    {
        std::printf("the main thread spin-waits with Sleep but is caught between sleeps in half the samples\n");
        Snapshot s = BaseSnapshot();
        s.reason = CaptureReason::kStartup;
        s.heartbeatQpc = 0;
        ThreadData main = MakeThread(4, {}, 0.97);
        main.samples.clear();
        for (int i = 0; i < 100; ++i) {
            if (i % 2)
                main.samples.push_back({ { kNtDelay, kSleepEx, kGame + 0x3000, kGame + 0x2000 } });
            else
                main.samples.push_back({ { kGame + 0x3010 + static_cast<std::uint64_t>(i % 3) * 8, kGame + 0x2000 } });
        }
        main.contextSwitches = 6000;  // 2000 a second
        s.threads.push_back(main);
        ThreadData loader = MakeThread(8, {}, 0.95, kGame + 0x9000);
        loader.samples.clear();
        for (int i = 0; i < 100; ++i) {
            const std::uint64_t alloc = kGame + 0x5000 + static_cast<std::uint64_t>(i % 5) * 0x10;
            loader.samples.push_back({ { alloc, kGame + 0x6000, kCulprit + 0x228C, kExtender + 0x100, kGame + 0x7000 } });
        }
        FormInfo faction;
        faction.formId = 0x05000800;
        faction.className = L"TESFaction";
        faction.files = { L"DDTestFaction.esp" };
        s.forms = { faction };
        loader.forms = { { 0, 100, 0 } };  // in a register in every sample
        s.threads.push_back(loader);
        AddDecoyPool(s);
        const Verdict v = Analyze(s);
        CHECK(v.kind == L"engine_wait");
        CHECK(std::wstring(Top(v, s)) == L"Culprit.dll");
        CHECK(!HasSuspect(v, s, L"Decoy.dll"));
        CHECK(!v.records.empty() && v.records.front().form == 0);  // the record the stuck callback works on
        CHECK(!v.advice.empty() && v.advice.front().starts_with(L"Disable Culprit.dll"));

        // The same thread with few context switches is a real loop in the game, not a spin-wait.
        Snapshot busy = s;
        busy.threads[0].contextSwitches = 60;
        CHECK(Analyze(busy).kind == L"main_thread_loop_in_game");
    }

    void JobThreadLoopsInPlugin()
    {
        std::printf("the main thread spin-waits for a game job thread that loops in a plugin (Splashes of Skyrim 1.0)\n");
        Snapshot s = BaseSnapshot();
        ThreadData main = MakeThread(4, { kNtDelay, kSleepEx, kGame + 0x3000, kGame + 0x2000 }, 0.96);
        main.contextSwitches = 2300;
        s.threads.push_back(main);
        s.threads.push_back(MakeBusyThread(8, kCulprit, { kCulprit + 0x1339, kGame + 0x6000 }, kGame + 0x9000));
        AddDecoyPool(s);
        const Verdict v = Analyze(s);
        CHECK(v.kind == L"engine_wait");
        CHECK(std::wstring(Top(v, s)) == L"Culprit.dll");
        CHECK(!v.suspects.empty() && v.suspects.front().confidence == Confidence::kHigh);
        CHECK(!HasSuspect(v, s, L"Decoy.dll"));

        // A second busy thread in another DLL's code: no single thread to tie the wait to.
        Snapshot two = s;
        two.threads.push_back(MakeBusyThread(12, kDecoy, { kGame + 0x6000 }, kGame + 0x9000));
        const Verdict w = Analyze(two);
        CHECK(!w.suspects.empty() && w.suspects.front().confidence == Confidence::kMedium);
    }

    void CosaveReadLoop()
    {
        std::printf("a plugin's cosave load loops over file reads that return at once (Papyrus Extender 6.2.1)\n");
        Snapshot s = BaseSnapshot();
        s.stateFlags |= kState_LoadingSave;
        ThreadData main = MakeThread(4, { kNtRead, kReadFile, kExtender + 0x200, kCulprit + 0x13F, kExtender + 0x300,
                                          kGame + 0x7000, kGame + 0x2000 }, 0.94);
        main.contextSwitches = 2400;
        s.threads.push_back(main);
        const Verdict v = Analyze(s);
        CHECK(v.kind == L"main_thread_loop_in_plugin");
        CHECK(std::wstring(Top(v, s)) == L"Culprit.dll");
        CHECK(!v.suspects.empty() && v.suspects.front().confidence == Confidence::kHigh);

        // The same stack with the thread idle is a read the disk does not answer.
        Snapshot blocked = s;
        blocked.threads[0].cpuTime100ns = static_cast<std::uint64_t>(0.01 * 3 * 1e7);
        blocked.threads[0].contextSwitches = 20;
        CHECK(Analyze(blocked).kind == L"file_io_wait");
    }

    void SnapshotRoundTrip()
    {
        std::printf("a capture saved to .ddsnap and read back gives the same verdict\n");
        Snapshot s = BaseSnapshot();
        ThreadData main = MakeThread(4, { kNtDelay, kSleepEx, kGame + 0x3000, kGame + 0x2000 }, 0.96);
        main.contextSwitches = 2300;
        main.stackTop = { 1, 2, 3, 4 };
        s.threads.push_back(main);
        s.threads.push_back(MakeBusyThread(8, kCulprit, { kCulprit + 0x1339, kGame + 0x6000 }, kGame + 0x9000));
        FormInfo world;
        world.formId = 0x3C;
        world.className = L"TESWorldSpace";
        world.files = { L"Skyrim.esm" };
        s.forms = { world };
        s.threads[1].forms = { { 0, 40, 0 } };
        s.chains.push_back({ 4, false, { { WctObject::kThread, 100, 4, 10, 0, 0, L"x" } } });
        s.gpuPollSites[kGame + 0x10] = true;
        s.videoMemory.push_back({ L"Test GPU", 8ull << 30, 7ull << 30, 5ull << 30, 1ull << 29 });
        AddDecoyPool(s);
        const std::filesystem::path file = std::filesystem::temp_directory_path() / L"dd_roundtrip.ddsnap";
        CHECK(SaveSnapshot(s, file));
        Snapshot back;
        CHECK(LoadSnapshot(file, back));
        std::error_code ec;
        std::filesystem::remove(file, ec);
        const Verdict a = Analyze(s);
        const Verdict b = Analyze(back);
        CHECK(a.kind == b.kind && a.suspects.size() == b.suspects.size() && a.records.size() == b.records.size());
        CHECK(!b.suspects.empty() && b.suspects.front().module == a.suspects.front().module &&
              b.suspects.front().confidence == a.suspects.front().confidence);
        CHECK(back.symbols == s.symbols && back.threads.size() == s.threads.size() && back.threads[0].stackTop == s.threads[0].stackTop);
        CHECK(back.videoMemory.size() == 1 && back.videoMemory[0].adapter == L"Test GPU" &&
              back.videoMemory[0].gameShared == (1ull << 29) && back.videoMemory[0].dedicatedTotal == (8ull << 30));
    }

    void BrokenRecordNamesPatcher()
    {
        std::printf("an engine loop on an NPC whose face NPC is itself names the runtime patcher (SkyPatcher copyVisualStyle)\n");
        Snapshot s = BaseSnapshot();
        constexpr std::uint64_t kPatcher = 0x1B0000000;
        s.modules.push_back(MakeModule(L"SkyPatcher.dll", kPatcher, ModuleKind::kPlugin));
        s.modules.push_back(MakeModule(L"ModTestProbe.dll", 0x1C0000000, ModuleKind::kPlugin));
        FormInfo npc;
        npc.formId = 0x13479;
        npc.className = L"TESNPC";
        npc.files = { L"Skyrim.esm" };
        npc.problem = L"its face NPC is itself, so loading its face never ends";
        s.forms = { npc };
        ThreadData main = MakeBusyThread(4, kGame, { kGame + 0x3000, 0x1C0000100, kGame + 0x2000 });
        main.forms = { { 0, 40, 0 } };
        s.threads.push_back(main);
        s.tasks.push_back({ 4, 1, 0x1C0000200, 0x1C0000300, 1, 0 });  // the lab probe's task started the cell load
        AddDecoyPool(s);
        const Verdict v = Analyze(s);
        CHECK(v.kind == L"main_thread_loop_in_game");
        CHECK(std::wstring(Top(v, s)) == L"SkyPatcher.dll");
        CHECK(!v.suspects.empty() && v.suspects.front().confidence == Confidence::kMedium);
        CHECK(!HasSuspect(v, s, L"ModTestProbe.dll"));
        CHECK(!HasSuspect(v, s, L"Decoy.dll"));

        // A distributor that cannot set face templates stays out, and SkyPatcher keeps Medium.
        Snapshot spid = s;
        spid.modules.push_back(MakeModule(L"po3_SpellPerkItemDistributor.dll", 0x1D0000000, ModuleKind::kPlugin));
        const Verdict u = Analyze(spid);
        CHECK(std::wstring(Top(u, spid)) == L"SkyPatcher.dll");
        CHECK(!u.suspects.empty() && u.suspects.front().confidence == Confidence::kMedium);
        CHECK(!HasSuspect(u, spid, L"po3_SpellPerkItemDistributor.dll"));

        // Two patchers that can both set face templates: both are leads, neither more than Low.
        Snapshot two = s;
        two.modules.push_back(MakeModule(L"SkyPatcherVR.dll", 0x1D0000000, ModuleKind::kPlugin));
        const Verdict w = Analyze(two);
        CHECK(!w.suspects.empty() && w.suspects.front().confidence == Confidence::kLow);
    }

    void PluginWalkingBrokenRecord()
    {
        std::printf("a hook DLL looping over an NPC whose face NPC is itself names the patcher, the hook only Low (RaceMenu)\n");
        Snapshot s = BaseSnapshot();
        constexpr std::uint64_t kHook = 0x1E0000000;
        s.modules.push_back(MakeModule(L"skee64.dll", kHook, ModuleKind::kPlugin));
        s.modules.push_back(MakeModule(L"SkyPatcher.dll", 0x1B0000000, ModuleKind::kPlugin));
        s.modules.push_back(MakeModule(L"po3_KeywordItemDistributor.dll", 0x1D0000000, ModuleKind::kPlugin));
        FormInfo npc;
        npc.formId = 0x13479;
        npc.className = L"TESNPC";
        npc.files = { L"Skyrim.esm" };
        npc.problem = L"its face NPC is itself, so loading its face never ends";
        s.forms = { npc };
        ThreadData main = MakeBusyThread(4, kHook + 0x400, { kHook + 0x300, kGame + 0x2800, kGame + 0x2000 });
        main.forms = { { 0, 40, 0 } };
        s.threads.push_back(main);
        AddDecoyPool(s);
        const Verdict v = Analyze(s);
        CHECK(std::wstring(Top(v, s)) == L"SkyPatcher.dll");
        CHECK(!v.suspects.empty() && v.suspects.front().confidence == Confidence::kMedium);
        for (const auto& suspect : v.suspects) {
            if (s.modules[static_cast<std::size_t>(suspect.module)].name == L"skee64.dll")
                CHECK(suspect.confidence == Confidence::kLow);
        }
        CHECK(!HasSuspect(v, s, L"po3_KeywordItemDistributor.dll"));

        // The same loop without a broken record still blames the DLL.
        Snapshot clean = s;
        clean.forms[0].problem.clear();
        const Verdict c = Analyze(clean);
        CHECK(std::wstring(Top(c, clean)) == L"skee64.dll");
        CHECK(!c.suspects.empty() && c.suspects.front().confidence == Confidence::kHigh);
    }

    void SelfDeadlockOnReentry()
    {
        std::printf("a thread re-enters a DLL and waits for a lock there: a self-deadlock (Actor Value Generator 2.2.12)\n");
        Snapshot s = BaseSnapshot();
        constexpr std::uint64_t kAlertWait = kNtdll + 0xA014;
        constexpr std::uint64_t kAcquireSrw = kNtdll + 0xB04D;
        s.symbols[kAlertWait] = L"ntdll.dll!ZwWaitForAlertByThreadId+0x14";
        s.symbols[kAcquireSrw] = L"ntdll.dll!RtlAcquireSRWLockExclusive+0x4d";
        ThreadData main = MakeThread(4, { kAlertWait, kAcquireSrw, kCulprit + 0x100, kDecoy + 0x200, kCulprit + 0x300, kGame + 0x2000 }, 0.0);
        s.threads.push_back(main);
        AddDecoyPool(s);
        const Verdict v = Analyze(s);
        CHECK(v.kind == L"main_waits_in_plugin");
        CHECK(std::wstring(Top(v, s)) == L"Culprit.dll");
        CHECK(!v.suspects.empty() && v.suspects.front().confidence == Confidence::kHigh);
        CHECK(!HasSuspect(v, s, L"Decoy.dll"));

        // No second entry, and no other thread anywhere in the DLL (Mu Facial Expression Extended 0.4.6): the
        // lock can only be held by this thread's own outer call, or it leaked.
        Snapshot alone = s;
        alone.threads[0].samples.assign(40, Sample{ { kAlertWait, kAcquireSrw, kCulprit + 0x100, kGame + 0x2000 } });
        const Verdict a = Analyze(alone);
        CHECK(!a.suspects.empty() && a.suspects.front().confidence == Confidence::kHigh);

        // The same wait while another thread is in the DLL's code: that thread may hold the lock.
        Snapshot shared = alone;
        shared.threads.push_back(MakeThread(9, { kNtWait, kCulprit + 0x500, kThreadStart }, 0.0, kCulprit + 0x10));
        const Verdict w = Analyze(shared);
        CHECK(!w.suspects.empty() && w.suspects.front().confidence == Confidence::kMedium);
    }

    void TaskQueueLockedByRunningTask()
    {
        std::printf("a task that does not return keeps SKSE's task queue locked while a game thread queues one (Skyrim VR)\n");
        Snapshot s = BaseSnapshot();
        constexpr std::uint64_t kAlertWait = kNtdll + 0xA014;
        s.symbols[kAlertWait] = L"ntdll.dll!ZwWaitForAlertByThreadId+0x14";
        s.symbols[kDecoy + 0xE1] = L"Decoy.dll!SKSE::TaskInterface::AddTask+0xe1";
        s.threads.push_back(MakeThread(4, { kNtWait, kWaitSingle, kGame + 0x3000 }, 0));
        // SKSE's task loop runs Culprit's task, which loads a cell and sleeps until the loader threads are done.
        s.threads.push_back(
            MakeThread(8, { kNtDelay, kSleepEx, kGame + 0x5000, kCulprit + 0x900, kExtender + 0x2153, kGame + 0x6000 }, 0, kGame + 0x9000));
        // A loader thread queues a task through Decoy's copy of CommonLib's AddTask and waits for SKSE's lock.
        s.threads.push_back(MakeThread(12, { kAlertWait, kEnterCs, kExtender + 0x21A6, kDecoy + 0xE1, kDecoy + 0x164, kGame + 0x7000 }, 0,
                                       kGame + 0x9100));
        TaskInFlight task;
        task.threadId = 8;
        task.startQpc = 99900000;
        task.runAddress = kCulprit + 0x900;
        task.callerAddress = kCulprit + 0xA00;
        s.tasks.push_back(task);
        WaitChain chain;
        chain.threadId = 12;
        WctNode waiter;
        waiter.type = WctObject::kThread;
        waiter.processId = 100;
        waiter.threadId = 12;
        WctNode cs;
        cs.type = WctObject::kCriticalSection;
        WctNode holder = waiter;
        holder.threadId = 8;
        chain.nodes = { waiter, cs, holder };
        s.chains.push_back(chain);
        const Verdict v = Analyze(s);
        CHECK(v.kind == L"engine_wait");
        CHECK(std::wstring(Top(v, s)) == L"Culprit.dll");
        CHECK(!v.suspects.empty() && v.suspects.front().confidence == Confidence::kHigh);
        CHECK(!HasSuspect(v, s, L"Decoy.dll"));

        // Without the wait chain the only running task is still the likely holder, but less certain.
        Snapshot unconfirmed = s;
        unconfirmed.chains.clear();
        const Verdict u = Analyze(unconfirmed);
        CHECK(std::wstring(Top(u, unconfirmed)) == L"Culprit.dll");
        CHECK(!u.suspects.empty() && u.suspects.front().confidence == Confidence::kMedium);
        CHECK(!HasSuspect(u, unconfirmed, L"Decoy.dll"));

        // Without task tracking, the plugin that only queues a task is never blamed for SKSE's lock.
        Snapshot untracked = unconfirmed;
        untracked.tasks.clear();
        untracked.taskTracking = false;
        const Verdict n = Analyze(untracked);
        CHECK(!HasSuspect(n, untracked, L"Decoy.dll"));

        // The main thread itself queues the task.
        Snapshot fromMain = s;
        fromMain.threads[0].samples.assign(40, Sample{ { kAlertWait, kEnterCs, kExtender + 0x21A6, kDecoy + 0xE1, kGame + 0x2000 } });
        fromMain.threads.pop_back();
        fromMain.chains[0].threadId = 4;
        fromMain.chains[0].nodes[0].threadId = 4;
        const Verdict m = Analyze(fromMain);
        CHECK(m.kind == L"task_queue_locked");
        CHECK(std::wstring(Top(m, fromMain)) == L"Culprit.dll");
        CHECK(!m.suspects.empty() && m.suspects.front().confidence == Confidence::kHigh);
        CHECK(!HasSuspect(m, fromMain, L"Decoy.dll"));
    }

    void Deadlock()
    {
        std::printf("deadlock reported by Windows\n");
        Snapshot s = BaseSnapshot();
        s.threads.push_back(MakeThread(4, { kNtWait, kEnterCs, kCulprit + 0x200, kGame + 0x3000 }, 0));
        s.threads.push_back(MakeThread(8, { kNtWait, kEnterCs, kGame + 0x5000, kCulprit + 0x300 }, 0, kCulprit + 0x380));
        WaitChain chain;
        chain.threadId = 4;
        chain.cycle = true;
        WctNode t4;
        t4.type = WctObject::kThread;
        t4.processId = 100;
        t4.threadId = 4;
        WctNode cs;
        cs.type = WctObject::kCriticalSection;
        WctNode t8 = t4;
        t8.threadId = 8;
        chain.nodes = { t4, cs, t8, cs, t4 };
        s.chains.push_back(chain);
        const Verdict v = Analyze(s);
        CHECK(v.kind == L"deadlock");
        CHECK(std::wstring(Top(v, s)) == L"Culprit.dll");
        CHECK(!v.suspects.empty() && v.suspects.front().confidence == Confidence::kHigh);

        // The same cycle at both readings keeps High; a cycle that changed between them is only Medium.
        Snapshot same = s;
        same.chains[0].confirmed = 1;
        const Verdict c = Analyze(same);
        CHECK(c.kind == L"deadlock" && !c.suspects.empty() && c.suspects.front().confidence == Confidence::kHigh);
        Snapshot changed = s;
        changed.chains[0].confirmed = 2;
        const Verdict p = Analyze(changed);
        CHECK(p.kind == L"deadlock" && std::wstring(Top(p, changed)) == L"Culprit.dll");
        CHECK(!p.suspects.empty() && p.suspects.front().confidence == Confidence::kMedium);
    }

    void HiddenDialog()
    {
        std::printf("message box behind the game\n");
        Snapshot s = BaseSnapshot();
        s.threads.push_back(MakeThread(4, { kUserWait, kMessageBox, kCulprit + 0x600, kGame + 0x3000 }, 0));
        s.dialogs.push_back({ 4, L"Culprit", L"needs version 2", L"#32770", true });
        const Verdict v = Analyze(s);
        CHECK(v.kind == L"hidden_dialog");
        CHECK(std::wstring(Top(v, s)) == L"Culprit.dll");
        CHECK(!v.suspects.empty() && v.suspects.front().confidence == Confidence::kHigh);
    }

    void EngineLockOwnedByPluginThread()
    {
        std::printf("main thread retries an engine lock held by a thread inside a plugin\n");
        Snapshot s = BaseSnapshot();
        s.threads.push_back(MakeThread(4, { kNtDelay, kSleepEx, kGame + 0x3000, kDecoy + 0x100 }, 0.01));
        s.threads.push_back(MakeThread(8, { kNtDelay, kSleepEx, kCulprit + 0x700, kGame + 0x6000 }, 0, kGame + 0x9000));
        AddDecoyPool(s);
        LockHit lock;
        lock.waiterTid = 4;
        lock.ownerTid = 8;
        lock.count = 1;
        lock.lockAddress = kGame + 0x2F3B8E8;
        lock.inGameData = true;
        lock.foundIn = L"RBX";
        s.locks.push_back(lock);
        const Verdict v = Analyze(s);
        CHECK(v.kind == L"engine_lock_wait");
        CHECK(std::wstring(Top(v, s)) == L"Culprit.dll");
        CHECK(!v.suspects.empty() && v.suspects.front().confidence >= Confidence::kMedium);
        CHECK(!HasSuspect(v, s, L"Decoy.dll"));
    }

    void ReadHeldLockLikelyHolder()
    {
        std::printf("main thread retries a lock held for reading; a plugin thread holds its address\n");
        Snapshot s = BaseSnapshot();
        s.threads.push_back(MakeThread(4, { kNtDelay, kSleepEx, kGame + 0x3000, kDecoy + 0x100 }, 0.01));
        s.threads.push_back(MakeThread(8, { kNtDelay, kSleepEx, kCulprit + 0x700, kGame + 0x6000 }, 0, kGame + 0x9000));
        AddDecoyPool(s);
        LockHit lock;
        lock.waiterTid = 4;
        lock.ownerTid = 8;
        lock.count = 1;
        lock.readWrite = true;
        lock.readHeld = true;
        lock.likelyHolders = { 8 };
        lock.lockAddress = kGame + 0x2F3B8E8;
        lock.inGameData = true;
        lock.foundIn = L"RBX";
        s.locks.push_back(lock);
        const Verdict v = Analyze(s);
        CHECK(v.kind == L"engine_lock_wait");
        CHECK(std::wstring(Top(v, s)) == L"Culprit.dll");
        bool told = false;
        for (const auto& e : v.evidence)
            told |= e.find(L"likely holder") != std::wstring::npos;
        CHECK(told);
        CHECK(!HasSuspect(v, s, L"Decoy.dll"));
    }

    void CrashLoggerThreadDump()
    {
        std::printf("Crash Logger's thread dump paused the main thread and is stuck\n");
        Snapshot s = BaseSnapshot();
        constexpr std::uint64_t kLogger = 0x1C0000000;
        s.modules.push_back(MakeModule(L"CrashLogger.dll", kLogger, ModuleKind::kPlugin));
        ThreadData main = MakeThread(4, { kGame + 0x3000, kCulprit + 0x100 }, 0);
        main.state = 5;       // waiting
        main.waitReason = 5;  // suspended
        s.threads.push_back(main);
        s.threads.push_back(MakeThread(8, { kNtWait, kEnterCs, kLogger + 0x400, kLogger + 0x500 }, 0, kLogger + 0x600));
        AddDecoyPool(s);
        const Verdict v = Analyze(s);
        CHECK(v.kind == L"crash_logger_thread_dump");
        CHECK(std::wstring(Top(v, s)) == L"CrashLogger.dll");
        CHECK(!v.suspects.empty() && v.suspects.front().confidence == Confidence::kHigh);
        CHECK(!HasSuspect(v, s, L"Culprit.dll"));

        // Crash Logger loaded but nothing paused: not this verdict.
        Snapshot idle = s;
        idle.threads[0].state = 0;
        idle.threads[0].waitReason = 0;
        CHECK(Analyze(idle).kind != L"crash_logger_thread_dump");
    }

    void ShaderCompileTooLong()
    {
        std::printf("the main thread has been compiling shaders for minutes\n");
        Snapshot s = BaseSnapshot();
        constexpr std::uint64_t kCompiler = 0x7FF840000000;
        s.modules.push_back(MakeModule(L"d3dcompiler_47.dll", kCompiler, ModuleKind::kGraphics));
        s.threads.push_back(MakeBusyThread(4, kCompiler, { kCulprit + 0x100, kGame + 0x2000 }));
        AddDecoyPool(s);
        const Verdict v = Analyze(s);
        CHECK(v.kind == L"shader_compile");
        CHECK(v.suspects.empty() || v.suspects.front().confidence == Confidence::kLow);
    }

    void GpuDriverEventsAreEvidence()
    {
        std::printf("graphics driver errors from the System log are shown\n");
        Snapshot s = BaseSnapshot();
        s.threads.push_back(MakeThread(4, { kNtDelay, kSleepEx, kGame + 0x3000, kDecoy + 0x100 }, 0.01));
        s.gpuPollSites[kGame + 0x3000] = true;
        GpuDriverEvent e;
        e.provider = L"Display";
        e.id = 4101;
        e.level = 3;
        e.secondsBefore = 14;
        e.message = L"Display driver nvlddmkm stopped responding and has successfully recovered.";
        s.gpuEvents.push_back(e);
        const Verdict v = Analyze(s);
        CHECK(v.kind == L"gpu_wait");
        bool told = false;
        for (const auto& ev : v.evidence)
            told |= ev.find(L"Display 4101") != std::wstring::npos;
        CHECK(told);
    }

    // The main thread spins on a game lock whose owner thread has exited (Dynamic Gamma 1.0.9: unlocked in the
    // wrong order on the startup thread, which then exits).
    Snapshot LeftHeldLockSnapshot()
    {
        Snapshot s = BaseSnapshot();
        s.threads.push_back(MakeThread(4, { kNtDelay, kSleepEx, kGame + 0x3000, kDecoy + 0x100 }, 0.01));
        AddDecoyPool(s);
        LockHit lock;
        lock.waiterTid = 4;
        lock.ownerTid = 0x2A10;  // no such thread
        lock.count = 0;
        lock.readWrite = true;
        lock.broken = true;
        lock.ownerAlive = false;
        lock.lockAddress = kGame + 0x2F3B8E8;
        lock.inGameData = true;
        lock.foundIn = L"RBX";
        s.locks.push_back(lock);
        s.lockWatch = 3;
        return s;
    }

    LockRecordInfo MakeLockRecord(LockRecordKind kind, std::uint64_t code)
    {
        LockRecordInfo r;
        r.kind = kind;
        r.lockAddress = kGame + 0x2F3B8E8;
        r.threadId = 0x2A10;
        r.code = code;
        r.messageType = 8;  // DataLoaded
        r.lockWord = 0x80000000;
        r.current = (0x80000000ull << 32) | 0x2A10;
        r.qpc = 20000000;
        return r;
    }

    void LockLeftHeldByHandler()
    {
        std::printf("main thread waits for a game lock a plugin's message handler left held\n");
        Snapshot s = LeftHeldLockSnapshot();
        s.lockRecords.push_back(MakeLockRecord(LockRecordKind::kHeldAtExit, kGame + 0x5000));
        s.lockRecords.push_back(MakeLockRecord(LockRecordKind::kLeftByHandler, kCulprit + 0x22CE0));
        const Verdict v = Analyze(s);
        CHECK(v.kind == L"lock_left_held");
        CHECK(std::wstring(Top(v, s)) == L"Culprit.dll");
        CHECK(!v.suspects.empty() && v.suspects.front().confidence == Confidence::kHigh);
        CHECK(!HasSuspect(v, s, L"Decoy.dll"));
    }

    void LockLeftHeldUnrecorded()
    {
        std::printf("main thread waits for a game lock whose owner exited, nothing recorded: no mod is named\n");
        Snapshot s = LeftHeldLockSnapshot();
        s.lockWatch = 0;
        const Verdict v = Analyze(s);
        CHECK(v.kind == L"lock_left_held");
        CHECK(v.suspects.empty() || v.suspects.front().confidence == Confidence::kLow);
        CHECK(!HasSuspect(v, s, L"Decoy.dll"));
    }

    void LockLeftHeldByPluginThread()
    {
        std::printf("a thread a plugin started exited holding the game lock the main thread waits for\n");
        Snapshot s = LeftHeldLockSnapshot();
        s.lockRecords.push_back(MakeLockRecord(LockRecordKind::kHeldAtExit, kCulprit + 0x900));
        const Verdict v = Analyze(s);
        CHECK(v.kind == L"lock_left_held");
        CHECK(std::wstring(Top(v, s)) == L"Culprit.dll");
        CHECK(!v.suspects.empty() && v.suspects.front().confidence == Confidence::kMedium);
    }

    void LockLeftHeldFromRecordOnly()
    {
        std::printf("no lock found near the spinning main thread, but a recorded one is still held\n");
        Snapshot s = LeftHeldLockSnapshot();
        s.locks.clear();
        s.lockRecords.push_back(MakeLockRecord(LockRecordKind::kLeftByHandler, kCulprit + 0x22CE0));
        Verdict v = Analyze(s);
        CHECK(v.kind == L"lock_left_held");
        CHECK(std::wstring(Top(v, s)) == L"Culprit.dll");
        CHECK(!v.suspects.empty() && v.suspects.front().confidence == Confidence::kMedium);
        // released since the record: not the lock the game waits for
        s.lockRecords[0].current = 0;
        v = Analyze(s);
        CHECK(v.kind != L"lock_left_held");
        CHECK(!HasSuspect(v, s, L"Culprit.dll"));
    }

    void LockRecordsRoundTrip()
    {
        std::printf("lock records survive a .ddsnap round trip\n");
        Snapshot s = LeftHeldLockSnapshot();
        s.lockRecords.push_back(MakeLockRecord(LockRecordKind::kLeftByHandler, kCulprit + 0x22CE0));
        const std::filesystem::path file = std::filesystem::temp_directory_path() / L"dd_lockrecords.ddsnap";
        CHECK(SaveSnapshot(s, file));
        Snapshot back;
        CHECK(LoadSnapshot(file, back));
        std::error_code ec;
        std::filesystem::remove(file, ec);
        CHECK(back.lockWatch == 3 && back.lockRecords.size() == 1 && back.lockRecords[0].code == kCulprit + 0x22CE0 &&
              back.lockRecords[0].kind == LockRecordKind::kLeftByHandler && back.lockRecords[0].current == s.lockRecords[0].current);
        CHECK(back.locks.size() == 1 && !back.locks[0].ownerAlive && back.locks[0].broken);
        CHECK(Analyze(back).kind == L"lock_left_held");
    }

    void GpuWait()
    {
        std::printf("waiting in the graphics driver\n");
        Snapshot s = BaseSnapshot();
        s.threads.push_back(MakeThread(4, { kNtWait, kWaitSingle, kDriver + 0x100, kGame + 0x3000, kDecoy + 0x100 }, 0));
        AddDecoyPool(s);
        const Verdict v = Analyze(s);
        CHECK(v.kind == L"gpu_wait");
        CHECK(v.suspects.empty());
        CHECK(v.title.find(L"video memory") == std::wstring::npos);  // no numbers, no claim

        std::printf("waiting in the graphics driver with video memory full\n");
        Snapshot full = s;
        // 7.8 of 8 GB in use, the game 6.5 GB of it, 1.5 GB of its data pushed to system memory
        full.videoMemory.push_back({ L"Test GPU", 8ull << 30, (8ull << 30) - (200ull << 20), 6656ull << 20, 1536ull << 20 });
        const Verdict f = Analyze(full);
        CHECK(f.kind == L"gpu_wait");
        CHECK(f.suspects.empty());
        CHECK(f.title.find(L"video memory is full") != std::wstring::npos);
        CHECK(f.summary.find(L"7.8 of 8.0 GB") != std::wstring::npos);
        bool evidence = false;
        for (const auto& line : f.evidence)
            evidence |= line.find(L"video memory on Test GPU") != std::wstring::npos && line.find(L"(full)") != std::wstring::npos &&
                        line.find(L"1.5 GB of the game's graphics data") != std::wstring::npos;
        CHECK(evidence);
        CHECK(!f.advice.empty() && f.advice.front().find(L"smaller texture mods") != std::wstring::npos);

        std::printf("plenty of video memory left: shown, not blamed\n");
        Snapshot room = s;
        room.videoMemory.push_back({ L"Test GPU", 12ull << 30, 6ull << 30, 5ull << 30, 0 });
        const Verdict r = Analyze(room);
        CHECK(r.title.find(L"video memory") == std::wstring::npos);
        bool shown = false;
        for (const auto& line : r.evidence)
            shown |= line.find(L"video memory on Test GPU") != std::wstring::npos && line.find(L"(full)") == std::wstring::npos;
        CHECK(shown);

        std::printf("integrated graphics (no memory of its own): never called full\n");
        Snapshot igpu = s;
        igpu.videoMemory.push_back({ L"Test iGPU", 128ull << 20, 128ull << 20, 100ull << 20, 2ull << 30 });
        CHECK(Analyze(igpu).title.find(L"video memory is full") == std::wstring::npos);
    }

    // The counters are read on this machine: whatever they say, reading them must work and stay within the card.
    void VideoMemoryCounters()
    {
        std::printf("reading the video memory counters of this process\n");
        const auto mine = CollectVideoMemory(GetCurrentProcessId());
        for (const auto& m : mine)
            CHECK(m.dedicatedTotal == 0 || m.gameDedicated <= m.dedicatedTotal + (1ull << 30));
        // DD_VRAM_PID=<pid>: print what a running game shows (read only).
        wchar_t pid[16]{};
        if (GetEnvironmentVariableW(L"DD_VRAM_PID", pid, 16)) {
            for (const auto& m : CollectVideoMemory(wcstoul(pid, nullptr, 10)))
                std::printf("  %ls: game %.2f GB, all %.2f of %.2f GB, shared %.2f GB\n", m.adapter.c_str(), m.gameDedicated / 1073741824.0,
                            m.dedicatedUsed / 1073741824.0, m.dedicatedTotal / 1073741824.0, m.gameShared / 1073741824.0);
        }
    }

    void GpuPollInGame()
    {
        std::printf("the game polls a GPU query\n");
        Snapshot s = BaseSnapshot();
        s.threads.push_back(MakeThread(4, { kNtDelay, kSleepEx, kGame + 0x3000, kDecoy + 0x100 }, 0.01));
        s.gpuPollSites[kGame + 0x3000] = true;
        const Verdict v = Analyze(s);
        CHECK(v.kind == L"gpu_wait");
        CHECK(v.suspects.empty());
    }

    void EngineLoopInTask()
    {
        std::printf("engine loop inside a task a plugin queued\n");
        Snapshot s = BaseSnapshot();
        s.threads.push_back(MakeBusyThread(4, kGame, { kCulprit + 0x800, kGame + 0x2000 }));
        TaskInFlight task;
        task.threadId = 4;
        task.startQpc = 90000000;
        task.runAddress = kCulprit + 0x800;
        task.callerAddress = kCulprit + 0x900;
        s.tasks.push_back(task);
        const Verdict v = Analyze(s);
        CHECK(v.kind == L"main_thread_loop_in_game");
        CHECK(std::wstring(Top(v, s)) == L"Culprit.dll");
        CHECK(!v.suspects.empty() && v.suspects.front().confidence == Confidence::kMedium);
    }

    void CodeShapes()
    {
        std::printf("code and lock decoding\n");
        const std::uint8_t poll[] = { 0x48, 0x8B, 0x01, 0xFF, 0x90, 0xE8, 0x00, 0x00, 0x00, 0x85, 0xC0, 0xB9, 0x01, 0x00 };
        CHECK(LooksLikeGpuPoll(poll, sizeof(poll)));
        const std::uint8_t other[] = { 0x48, 0x8B, 0x01, 0xFF, 0x90, 0xE0, 0x00, 0x00, 0x00, 0x85, 0xC0 };
        CHECK(!LooksLikeGpuPoll(other, sizeof(other)));
        // mov rax,[rcx]; mov rdx,[rax+0E8h]; call rdx
        const std::uint8_t viaRegister[] = { 0x48, 0x8B, 0x01, 0x48, 0x8B, 0x90, 0xE8, 0x00, 0x00, 0x00, 0xFF, 0xD2, 0x85, 0xC0 };
        CHECK(LooksLikeGpuPoll(viaRegister, sizeof(viaRegister)));
        // the loaded register is not the one called
        const std::uint8_t otherRegister[] = { 0x48, 0x8B, 0x01, 0x48, 0x8B, 0x90, 0xE8, 0x00, 0x00, 0x00, 0xFF, 0xD0, 0x85, 0xC0 };
        CHECK(!LooksLikeGpuPoll(otherRegister, sizeof(otherRegister)));

        CHECK(Demangle(".?AVTESObjectREFR@@") == L"TESObjectREFR");
        CHECK(Demangle(".?AVInner@Outer@@") == L"Outer::Inner");
        CHECK(Demangle(".?AUStaleVictim@?A0x1a2b3c4d@@") == L"`anonymous namespace'::StaleVictim");
        CHECK(IsPluginName("Skyrim.esm") && IsPluginName("My Mod.esp") && IsPluginName("ccBGSSSE001-Fish.ESL"));
        CHECK(!IsPluginName("Skyrim.bsa") && !IsPluginName(".esp") && !IsPluginName("bad\x01name.esp"));

        std::uint32_t owner = 0, count = 0;
        bool          rw = false;
        CHECK(DecodeLock((1ull << 32) | 0x1F2C, owner, count, rw) && owner == 0x1F2C && count == 1 && !rw);
        CHECK(DecodeLock((0x80000001ull << 32) | 0x1F2C, owner, count, rw) && rw && count == 1);
        CHECK(!DecodeLock(0, owner, count, rw));
        CHECK(!DecodeLock((1ull << 32) | 0x1F2D, owner, count, rw));       // not a thread id
        CHECK(!DecodeLock((0x20000ull << 32) | 0x1F2C, owner, count, rw)); // count out of range
        CHECK(DecodeLock((0x80000000ull << 32) | 0x1F2C, owner, count, rw) && rw && count == 0);  // unlocked in the wrong order
    }

    void RecordsInOwnProcess()
    {
        std::printf("game records read through RTTI\n");
        const auto  base = reinterpret_cast<std::uint64_t>(GetModuleHandleW(nullptr));
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + static_cast<std::uint64_t>(dos->e_lfanew));
        Module      exe = MakeModule(L"dd_analysis_tests.exe", base, ModuleKind::kGame);
        exe.size = nt->OptionalHeader.SizeOfImage;

        static TESFile master{ {}, "DDTestMaster.esm" };
        static TESFile records{ {}, "DDTestRecords.esp" };
        static TESFile broken{ {}, "not a plugin" };
        TESFile*       npcFiles[2] = { &master, &records };
        TESFile*       refFiles[1] = { &records };
        TESFile*       badFiles[1] = { &broken };
        TESFileArray   npcArray{ npcFiles, 2, 0 };
        TESFileArray   refArray{ refFiles, 1, 0 };
        TESFileArray   badArray{ badFiles, 1, 0 };

        auto* npc = new TESNPC();
        npc->files = &npcArray;
        npc->formID = 0x0A0012F3;
        auto* reference = new Character();
        reference->files = &refArray;
        reference->formID = 0x0A000801;
        reference->baseObject = npc;
        auto* odd = new TESNPC();
        odd->files = &badArray;
        odd->formID = 0x0B000001;
        auto* other = new NotAForm();

        Snapshot     s;
        FormResolver resolver(GetCurrentProcess(), exe, Game::kSkyrim);
        const int    index = resolver.Resolve(reinterpret_cast<std::uint64_t>(reference), s);
        CHECK(index >= 0);
        if (index >= 0) {
            const FormInfo& f = s.forms[static_cast<std::size_t>(index)];
            CHECK(f.className == L"Character");
            CHECK(f.formId == 0x0A000801);
            CHECK(f.files.size() == 1 && f.files[0] == L"DDTestRecords.esp");
            CHECK(f.baseForm >= 0);
            if (f.baseForm >= 0) {
                const FormInfo& b = s.forms[static_cast<std::size_t>(f.baseForm)];
                CHECK(b.className == L"TESNPC");
                CHECK(b.files.size() == 2 && b.files[0] == L"DDTestMaster.esm" && b.files[1] == L"DDTestRecords.esp");
            }
            CHECK(f.cell == -1);
        }
        const int oddIndex = resolver.Resolve(reinterpret_cast<std::uint64_t>(odd), s);
        CHECK(oddIndex >= 0 && s.forms[static_cast<std::size_t>(oddIndex)].files.empty());
        CHECK(resolver.Resolve(reinterpret_cast<std::uint64_t>(other), s) == -1);
        CHECK(resolver.Resolve(reinterpret_cast<std::uint64_t>(&master), s) == -1);
        CHECK(resolver.Resolve(0x10, s) == -1);
        delete npc;
        delete reference;
        delete odd;
        delete other;
    }

    void EndlessLoading()
    {
        std::printf("endless loading screen with a loader thread busy in a plugin\n");
        Snapshot s = BaseSnapshot();
        s.reason = CaptureReason::kEndlessLoading;
        s.loadingWatch = true;
        s.loadingScreenSeconds = 200;
        s.heartbeatAgeSeconds = 0.05;
        s.threads.push_back(MakeThread(4, { kNtDelay, kSleepEx, kGame + 0x3000, kDecoy + 0x100, kGame + 0x2000 }, 0.05));
        s.threads.push_back(MakeBusyThread(8, kCulprit, { kGame + 0x4000 }, kGame + 0x9000));
        AddDecoyPool(s);
        const Verdict v = Analyze(s);
        CHECK(v.kind == L"endless_loading");
        CHECK(std::wstring(Top(v, s)) == L"Culprit.dll");
        CHECK(!v.suspects.empty() && v.suspects.front().confidence == Confidence::kMedium);
        CHECK(!HasSuspect(v, s, L"Decoy.dll"));

        std::printf("endless loading screen with no mod code and no records (Fallout 4 loads on worker threads)\n");
        Snapshot quiet = BaseSnapshot();
        quiet.reason = CaptureReason::kEndlessLoading;
        quiet.loadingWatch = true;
        quiet.loadingScreenSeconds = 200;
        quiet.heartbeatAgeSeconds = 0.05;
        quiet.threads.push_back(MakeBusyThread(4, kGame, { kGame + 0x2000 }));
        const Verdict q = Analyze(quiet);
        CHECK(q.kind == L"endless_loading");
        CHECK(q.suspects.empty());
        CHECK(q.records.empty());
        CHECK(q.summary.find(L"listed below") == std::wstring::npos);
        for (const auto& a : q.advice)
            CHECK(a.find(L"Records involved") == std::wstring::npos);
    }

    void RecordLeads()
    {
        std::printf("records an engine loop works on\n");
        Snapshot s = BaseSnapshot();
        FormInfo npc;
        npc.formId = 0x0A0012F3;
        npc.className = L"TESNPC";
        npc.files = { L"DDTestMaster.esm", L"DDTestRecords.esp" };
        FormInfo player;
        player.formId = 0x14;
        player.className = L"PlayerCharacter";
        player.files = { L"Skyrim.esm" };
        FormInfo reference;
        reference.formId = 0x0A000801;
        reference.className = L"Character";
        reference.files = { L"DDTestRecords.esp" };
        reference.baseForm = 0;
        s.forms = { npc, player, reference };
        ThreadData main = MakeBusyThread(4, kGame, { kDecoy + 0x100, kGame + 0x2000 });
        main.forms = { { 1, 40, 0x20 }, { 2, 40, 0x28 }, { 0, 10, 0x300 } };
        s.threads.push_back(main);
        const Verdict v = Analyze(s);
        CHECK(v.kind == L"main_thread_loop_in_game");
        CHECK(v.suspects.empty());  // the decoy on the call path is evidence, not a suspect
        CHECK(!v.records.empty() && v.records.front().form == 2 && v.records.front().confidence == Confidence::kMedium);
        bool player_listed = false;
        bool npc_listed = false;
        for (const auto& lead : v.records) {
            player_listed |= lead.form == 1;
            npc_listed |= lead.form == 0;
        }
        CHECK(!player_listed);  // the player is on every stack
        CHECK(!npc_listed);     // seen in 25% of samples only
    }
}

    // The movement job freeze from a player report (Skyrim 1.7.104): the main thread waits for a job thread that
    // spins on a job list whose last job no thread ever takes.
    void JobNeverRun()
    {
        std::printf("a game job list with a job no thread takes\n");
        Snapshot s = BaseSnapshot();
        s.threads.push_back(MakeThread(4, { kNtWait, kWaitSingle, kGame + 0x6568f8, kGame + 0x65931e, kDecoy + 0x100, kGame + 0x651465 }, 0));
        s.threads.push_back(MakeBusyThread(8, kGame, { kGame + 0xebc52e, kGame + 0x6e515c, kGame + 0xebab9a }, kGame + 0xceb1a0));
        FormInfo creature;
        creature.formId = 0x00107C90;
        creature.className = L"Character";
        creature.files = { L"Skyrim.esm" };
        s.forms = { creature };
        JobListWait list;
        list.threadId = 8;
        list.address = 0x1db6f2d9fa0;
        list.count = 28;
        list.handedOut = 27;
        list.stages = 1;
        list.pending = 1;
        list.confirmed = true;
        list.notHandedOut = { { kGame + 0x6e5300, 0x1db00001000, 0 } };
        s.jobLists = { list };
        const Verdict v = Analyze(s);
        CHECK(v.kind == L"job_never_run");
        CHECK(v.suspects.empty());  // the stuck job runs the game's own code; the hook on the main thread is not evidence
        CHECK(!v.records.empty() && v.records.front().form == 0 && v.records.front().confidence == Confidence::kMedium);
        bool told = false;
        for (const auto& line : v.evidence)
            told |= line.find(L"27 of its 28 jobs") != std::wstring::npos && line.find(L"job 28") != std::wstring::npos &&
                    line.find(L"never handed out") != std::wstring::npos && line.find(L"Character 00107C90") != std::wstring::npos;
        CHECK(told);

        std::printf("a job list read only once is not trusted\n");
        Snapshot once = s;
        once.jobLists[0].confirmed = false;
        CHECK(Analyze(once).kind != L"job_never_run");

        std::printf("a job whose code is in a mod DLL names that DLL\n");
        Snapshot mod = s;
        mod.jobLists[0].notHandedOut[0].function = kCulprit + 0x1200;
        const Verdict m = Analyze(mod);
        CHECK(std::wstring(Top(m, mod)) == L"Culprit.dll");
        CHECK(!m.suspects.empty() && m.suspects.front().confidence == Confidence::kHigh);
        CHECK(!HasSuspect(m, mod, L"Decoy.dll"));
    }

    // The reader on a job list laid out like the game's, in this process: it must find it from a register and list
    // the job that was never handed out, and ignore memory that only looks a little like one.
    void JobListReader()
    {
        std::printf("reading a job list laid out like the game's\n");
        HMODULE self = GetModuleHandleW(nullptr);
        MODULEINFO info{};
        GetModuleInformation(GetCurrentProcess(), self, &info, sizeof(info));
        const auto base = reinterpret_cast<std::uint64_t>(info.lpBaseOfDll);
        const std::uint64_t code = reinterpret_cast<std::uint64_t>(&JobListReader);
        std::vector<std::uint64_t> entries(28 * 2);
        for (int i = 0; i < 28; ++i) {
            entries[i * 2] = code + static_cast<std::uint64_t>(i);
            entries[i * 2 + 1] = 0x1000 + static_cast<std::uint64_t>(i);
        }
        std::int64_t counters[1] = { 1 };
        alignas(16) std::uint8_t list[0xE0]{};
        const std::uint64_t entriesAt = reinterpret_cast<std::uint64_t>(entries.data());
        const std::uint64_t countersAt = reinterpret_cast<std::uint64_t>(counters);
        const std::uint32_t count = 28, stages = 1, handedOut = 27;
        std::memcpy(list + 0x00, &entriesAt, 8);
        std::memcpy(list + 0x10, &count, 4);
        std::memcpy(list + 0x18, &countersAt, 8);
        std::memcpy(list + 0x28, &stages, 4);
        std::memcpy(list + 0x90, &handedOut, 4);

        Snapshot s;
        s.modules = { MakeModule(L"dd_analysis_tests.exe", base, ModuleKind::kGame) };
        s.modules[0].size = info.SizeOfImage;
        ThreadData t;
        t.tid = 8;
        t.registers.rbx = reinterpret_cast<std::uint64_t>(list);
        t.registers.rdi = base + 0x10;  // inside the image: not a candidate
        s.threads.push_back(t);
        auto found = FindJobLists(GetCurrentProcess(), s);
        CHECK(found.size() == 1);
        if (!found.empty()) {
            CHECK(found[0].count == 28 && found[0].handedOut == 27 && found[0].pending == 1 && found[0].threadId == 8);
            CHECK(found[0].notHandedOut.size() == 1 && found[0].notHandedOut[0].function == code + 27 &&
                  found[0].notHandedOut[0].argument == 0x1000 + 27);
            ConfirmJobLists(GetCurrentProcess(), found);
            CHECK(found[0].confirmed);
            const std::uint64_t run = 7;  // run again in between, with the same numbers: not confirmed
            std::memcpy(list + 0xA0, &run, 8);
            ConfirmJobLists(GetCurrentProcess(), found);
            CHECK(!found[0].confirmed);
            std::memset(list + 0xA0, 0, 8);
            ConfirmJobLists(GetCurrentProcess(), found);
            CHECK(found[0].confirmed);
            counters[0] = 0;  // finished meanwhile: not confirmed
            ConfirmJobLists(GetCurrentProcess(), found);
            CHECK(!found[0].confirmed);
        }

        std::printf("memory that is not a job list is ignored\n");
        counters[0] = 1;
        for (int i = 0; i < 28; ++i)
            entries[i * 2] = 0x1234 + static_cast<std::uint64_t>(i);  // entries pointing nowhere
        CHECK(FindJobLists(GetCurrentProcess(), s).empty());
        entries[0] = code;
        const std::uint32_t tooMany = 100000;
        std::memcpy(list + 0x10, &tooMany, 4);
        CHECK(FindJobLists(GetCurrentProcess(), s).empty());
    }

    void GameLabels()
    {
        std::printf("plain labels for game functions, per game version\n");
        CHECK(std::wstring(GameLabelAt(Game::kSkyrim, 0x01070680, 0x6E515C)) == L"actor movement jobs");
        CHECK(std::wstring(GameLabelAt(Game::kSkyrim, 0x01070680, 0x6568F8)) == L"main loop: draw the frame");
        CHECK(std::wstring(GameLabelAt(Game::kSkyrim, 0x01070680, 0xEBC105)) == L"wait for a game job list to finish");
        CHECK(std::wstring(GameLabelAt(Game::kFallout4, 0x010A0A30, 0xD371AF)) == L"quitting: shutting the game down");
        CHECK(GameLabelAt(Game::kSkyrim, 0x01050610, 0x6E515C) == nullptr);  // another version: another layout
        CHECK(GameLabelAt(Game::kSkyrim, 0x01070680, 0x10) == nullptr);
    }

    // The player's freeze from 2026-11-19 22:07 (Skyrim 1.7.104): every job of the actor movement list was handed out
    // (its last entry is the closing marker the game's start step adds), one never finished, and the thread running it
    // waits for a "lock" whose memory holds two floats: freed and reused.
    Snapshot UnfinishedJobFreeze()
    {
        Snapshot s = BaseSnapshot();
        s.runtimeVersion = PackVersion(1, 7, 104);  // the label table knows this version's job and lock functions
        for (auto& m : s.modules) {
            if (m.base == kGame)
                m.size = 0x4000000;  // SkyrimSE.exe 1.7.104 with its data
        }
        s.threads.push_back(MakeThread(4, { kNtWait, kWaitSingle, kGame + 0x6568f8, kGame + 0x65931e, kGame + 0x651465 }, 0));
        s.threads.push_back(MakeBusyThread(8, kGame, { kGame + 0xebc52e, kGame + 0xebc105, kGame + 0x6e515c, kGame + 0xebc248 }, kGame + 0xceb1a0));
        s.threads.push_back(MakeBusyThread(12, kGame, { kGame + 0xce32b3, kGame + 0x11ce3f6, kGame + 0x12132e6, kGame + 0x67c674,
                                                         kCulprit + 0x1b3, kGame + 0x67bbc0, kGame + 0xebc248 }, kGame + 0xceb1a0));
        JobListWait list;
        list.threadId = 8;
        list.address = 0x1cd00001000;
        list.count = 24;
        list.handedOut = 23;
        list.stages = 1;
        list.pending = 1;
        list.confirmed = true;
        list.closed = true;
        list.jobCodes = { kGame + 0x67bac0 };
        list.notHandedOut = {};  // the closing entry is not a job
        s.jobLists = { list };
        LockWait w;
        w.threadId = 12;
        w.lockAddress = 0x1cd48f4a490;
        w.share = 1.0;
        w.readable = true;
        w.raw = 0x3d7cd0003f691c40ull;  // two floats, not a lock
        w.valid = false;
        s.lockWaits = { w };
        return s;
    }

    void UnfinishedJobAndFreedLock()
    {
        std::printf("a read/write lock is told from memory that holds other data\n");
        CHECK(LooksLikeReadWriteLock(0));                         // free
        CHECK(LooksLikeReadWriteLock(0x0000000200000000ull));     // two readers
        CHECK(LooksLikeReadWriteLock(0x8000000100003e48ull));     // held for writing by thread 0x3e48
        CHECK(!LooksLikeReadWriteLock(0x3d7cd0003f691c40ull));    // the player's 22:07 freeze
        CHECK(!LooksLikeReadWriteLock(0x3ec2ab103f2fa460ull));    // the player's 15:27 freeze
        CHECK(!LooksLikeReadWriteLock(0x8000000100000000ull));    // a writer flag with no owner

        std::printf("every job handed out, one never finishes, its thread waits on a lock in freed memory\n");
        const Snapshot s = UnfinishedJobFreeze();
        const Verdict  v = Analyze(s);
        CHECK(v.kind == L"lock_in_freed_memory");
        CHECK(std::find(v.path.begin(), v.path.end(), 12u) != v.path.end());
        bool said = false;
        for (const auto& line : v.evidence)
            said |= line.find(L"holds no lock any more") != std::wstring::npos && line.find(L"running one of its jobs") != std::wstring::npos;
        CHECK(said);
        CHECK(!HasSuspect(v, s, L"Culprit.dll") || v.suspects.front().confidence == Confidence::kLow);  // a hook on the path only

        std::printf("the same with a real lock held by another thread: the job never finishes, the holder is named\n");
        Snapshot held = s;
        held.lockWaits[0].raw = 0x8000000100000010ull;  // held for writing by thread 16
        held.lockWaits[0].valid = true;
        const Verdict h = Analyze(held);
        CHECK(h.kind != L"lock_in_freed_memory");
        bool named = false;
        for (const auto& line : h.evidence)
            named |= line.find(L"held for writing by") != std::wstring::npos;
        CHECK(named);

        std::printf("the main thread waits for a thread that waits on an overwritten lock: that is the verdict\n");
        Snapshot onPath = BaseSnapshot();
        onPath.runtimeVersion = PackVersion(1, 7, 104);
        for (auto& m : onPath.modules) {
            if (m.base == kGame)
                m.size = 0x4000000;
        }
        onPath.threads.push_back(MakeThread(4, { kNtWait, kWaitSingle, kGame + 0x6568f8, kGame + 0x651465 }, 0));
        onPath.threads.push_back(MakeBusyThread(12, kGame, { kGame + 0xce32b3, kCulprit + 0x2000, kGame + 0x5e1000 }));
        TaskInFlight task;
        task.threadId = 12;
        task.startQpc = onPath.captureQpc > 1000 ? onPath.captureQpc - 1000 : 1;
        task.runAddress = kCulprit + 0x2000;
        task.callerAddress = kCulprit + 0x100;
        onPath.tasks = { task };
        onPath.lockWaits = { held.lockWaits[0] };
        onPath.lockWaits[0].threadId = 12;
        onPath.lockWaits[0].raw = 0x3d7cd0003f691c40ull;
        onPath.lockWaits[0].valid = false;
        const Verdict p = Analyze(onPath);
        bool overwritten = false;
        for (const auto& line : p.evidence)
            overwritten |= line.find(L"holds no lock any more") != std::wstring::npos;
        CHECK(overwritten);

        std::printf("the main thread waits in the game's code inside a task a plugin queued: that plugin is named\n");
        Snapshot ownTask = onPath;
        ownTask.threads.clear();
        ownTask.threads.push_back(MakeThread(4, { kNtWait, kWaitSingle, kGame + 0xce332b, kCulprit + 0x2000, kGame + 0x5e1000 }, 0));
        ownTask.tasks[0].threadId = 4;
        ownTask.tasks[0].startQpc = ownTask.heartbeatQpc ? ownTask.heartbeatQpc - 1 : 1;  // started as the game stopped answering
        ownTask.lockWaits[0].threadId = 4;
        const Verdict ot = Analyze(ownTask);
        CHECK(std::wstring(Top(ot, ownTask)) == L"Culprit.dll");
        bool stillSaid = false;
        for (const auto& line : ot.evidence)
            stillSaid |= line.find(L"holds no lock any more") != std::wstring::npos;
        CHECK(stillSaid);

        std::printf("an older capture without lock reading still finds the thread running the job\n");
        Snapshot old = s;
        old.lockWaits.clear();
        old.jobLists[0].jobCodes.clear();
        const Verdict o = Analyze(old);
        CHECK(o.kind == L"job_never_finishes");
        CHECK(std::find(o.path.begin(), o.path.end(), 12u) != o.path.end());

        std::printf("the closing entry in an older capture is not read as a job that was never handed out\n");
        Snapshot marker = old;
        marker.jobLists[0].closed = false;
        marker.jobLists[0].notHandedOut = { { kGame + 0xebdea0, kGame + 0x3301888, -1 } };
        CHECK(Analyze(marker).kind == L"job_never_finishes");
    }

    // A player's freeze from 2026-12-03 (Skyrim 1.5.97, Dump Diver 1.0.4): the face morphing job list never finishes;
    // the job left waits in BSSpinLock::Lock for a head mesh's vertex data lock that an idle job thread holds twice.
    // The game's function that adds a face morph returns without unlocking when the morph has more vertices than the
    // mesh.
    Snapshot FaceMorphFreeze()
    {
        Snapshot s = BaseSnapshot();
        s.runtimeVersion = PackVersion(1, 5, 97);
        s.threads.push_back(MakeThread(4, { kNtWait, kWaitSingle, kGame + 0x5765ff, kGame + 0x5b35dd, kGame + 0x5af4f4, kGame + 0x5acc05 }, 0));
        s.threads.push_back(MakeBusyThread(8, kGame + 0xc33d00, { kGame + 0xc32d2c, kGame + 0xc32929, kGame + 0x640f52, kGame + 0xc32a81,
                                                                  kGame + 0xc34c48, kGame + 0xc0d6bd }));
        s.threads.push_back(MakeThread(12, { kNtDelay, kSleepEx, kGame + 0x132c5a, kGame + 0xc723d7, kGame + 0x3d647a, kGame + 0x3d7839,
                                             kGame + 0x3d8f67, kGame + 0x3d8bf4, kGame + 0x3d9868, kGame + 0xc32a81, kGame + 0xc34c48 },
                                       0.01));
        s.threads.push_back(MakeThread(16, { kNtWait, kWaitSingle, kGame + 0xc349c3, kGame + 0xc0d6bd }, 0));
        JobListWait list;
        list.threadId = 8;
        list.address = 0x2116c000000;
        list.count = 6;
        list.handedOut = 6;
        list.stages = 1;
        list.pending = 1;
        list.confirmed = true;
        s.jobLists = { list };
        LockHit lock;
        lock.waiterTid = 12;
        lock.lockAddress = 0x2116cb0d468;
        lock.ownerTid = 16;
        lock.count = 2;
        lock.foundIn = L"RSP+0xb0";
        s.locks = { lock };
        return s;
    }

    void FaceMorphLeftLocked()
    {
        std::printf("the face morph function and the mesh lock are labelled in every Skyrim version\n");
        CHECK(std::wstring(GameLabelAt(Game::kSkyrim, PackVersion(1, 5, 97), 0x3D68B5)) == kFaceMorph);
        CHECK(std::wstring(GameLabelAt(Game::kSkyrim, PackVersion(1, 6, 1170), 0x42FD25)) == kFaceMorph);
        CHECK(std::wstring(GameLabelAt(Game::kSkyrim, PackVersion(1, 6, 1179), 0x42FE65)) == kFaceMorph);
        CHECK(std::wstring(GameLabelAt(Game::kSkyrim, PackVersion(1, 7, 104), 0x4370B5)) == kFaceMorph);
        CHECK(std::wstring(GameLabelAt(Game::kSkyrim, PackVersion(1, 4, 15), 0x3E5DE5)) == kFaceMorph);
        CHECK(std::wstring(GameLabelAt(Game::kSkyrim, PackVersion(1, 5, 97), 0xC723D7)) == kMeshDataLock);
        CHECK(std::wstring(GameLabelAt(Game::kSkyrim, PackVersion(1, 4, 15), 0xCB87A7)) == kMeshDataLock);

        std::printf("a face morph job waits for a head mesh lock an idle job thread left held: the game bug is named\n");
        const Snapshot s = FaceMorphFreeze();
        const Verdict  v = Analyze(s);
        CHECK(v.kind == L"face_morph_lock");
        CHECK(v.suspects.empty());
        CHECK(std::find(v.path.begin(), v.path.end(), 12u) != v.path.end());
        CHECK(std::find(v.path.begin(), v.path.end(), 16u) != v.path.end());
        CHECK(v.summary.find(L"A thread the game waits for") != std::wstring::npos);
        bool morph = false;
        bool leftHeld = false;
        for (const auto& line : v.evidence) {
            morph |= line.find(L"adds a face morph to a head mesh") != std::wstring::npos;
            leftHeld |= line.find(L"taken 2 times and never released") != std::wstring::npos;
        }
        CHECK(morph);
        CHECK(leftHeld);
        CHECK(!v.advice.empty() && v.advice.front().find(L"note who is close") != std::wstring::npos);

        std::printf("with the locked mesh read at capture, the report names the head part\n");
        Snapshot named = s;
        named.locks[0].objectClass = L"BSDynamicTriShape";
        named.locks[0].objectName = L"\"MaleHeadNord\"";
        const Verdict n = Analyze(named);
        CHECK(n.kind == L"face_morph_lock");
        CHECK(n.summary.find(L"head mesh \"MaleHeadNord\"") != std::wstring::npos);
        CHECK(!n.advice.empty() && n.advice.front().find(L"\"MaleHeadNord\"") != std::wstring::npos);

        std::printf("the main thread drawing that face waits for the same lock: the same verdict\n");
        Snapshot drawing = s;
        drawing.threads[0] = MakeThread(4, { kNtDelay, kSleepEx, kGame + 0x132c5a, kGame + 0xc723d7, kGame + 0x1308a5a, kGame + 0x5b1100,
                                             kGame + 0x5af4f4 },
                                        0.01);
        drawing.jobLists.clear();
        drawing.threads.erase(drawing.threads.begin() + 2);  // no morph job waiting this time
        drawing.locks[0].waiterTid = 4;
        const Verdict d = Analyze(drawing);
        CHECK(d.kind == L"face_morph_lock");
        CHECK(d.summary.find(L"The main thread") == 0);

        std::printf("a lock held by a job thread that is running a job is not called left held\n");
        Snapshot busyOwner = s;
        busyOwner.threads[3] = MakeBusyThread(16, kGame + 0x400000, { kGame + 0xc32a81, kGame + 0xc34c48, kGame + 0xc0d6bd });
        CHECK(Analyze(busyOwner).kind != L"face_morph_lock");

        std::printf("a spin lock wait elsewhere in the game is not read as a face morph\n");
        Snapshot elsewhere = s;
        elsewhere.threads[2] = MakeThread(12, { kNtDelay, kSleepEx, kGame + 0x132c5a, kGame + 0x200100, kGame + 0xc32a81, kGame + 0xc34c48 }, 0.01);
        CHECK(Analyze(elsewhere).kind != L"face_morph_lock");
    }

    // A player's startup hang from 2026-12-06 (Skyrim 1.6.1170, Dump Diver 1.0.4): the main thread pumps window messages
    // behind the first loading screen through the Steam overlay's PeekMessage hook, while the data loading thread sets
    // up an NPC from a patch (through SPID's InitItem hook). 1.0.4 blamed the overlay at Medium.
    constexpr std::uint64_t kWin32u = 0x7FF840000000;
    constexpr std::uint64_t kOverlay = 0x1B0000000;

    Snapshot StartupHang()
    {
        Snapshot s = BaseSnapshot();
        s.reason = CaptureReason::kStartup;
        s.runtimeVersion = PackVersion(1, 6, 1170);
        s.heartbeatQpc = 0;
        s.modules.push_back(MakeModule(L"win32u.dll", kWin32u, ModuleKind::kSystem));
        s.modules.push_back(MakeModule(L"gameoverlayrenderer64.dll", kOverlay, ModuleKind::kOverlay));
        s.symbols[kWin32u + 0x1014] = L"win32u.dll!NtUserPeekMessage+0x14";
        s.symbols[kUser32 + 0x7100] = L"USER32.dll!PeekMessageW+0x1df";
        s.symbols[kUser32 + 0x7200] = L"USER32.dll!PeekMessageA+0x179";
        ThreadData main = MakeThread(4, { kNtDelay, kSleepEx, kOverlay + 0xb3e10, kGame + 0x6415e5, kGame + 0x63e997 }, 0.09);
        for (std::size_t i = 0; i < main.samples.size(); i += 5)
            main.samples[i].frames = { kWin32u + 0x1014, kUser32 + 0x7100, kUser32 + 0x7200, kOverlay + 0xb3dd6, kGame + 0x6415e5, kGame + 0x63e997 };
        s.threads.push_back(main);
        ThreadData loader = MakeBusyThread(36, kGame + 0x18a800, { kGame + 0x18a945, kGame + 0x1e068f, kGame + 0x49b8a1, kGame + 0x3ba586,
                                                                     kCulprit + 0x2100, kGame + 0x1be227, kGame + 0x1b9a48, kGame + 0x642f16,
                                                                     kGame + 0x64c5bc, kGame + 0xcd0dbd });
        FormInfo npc;
        npc.address = 0x2a000001000;
        npc.formId = 0x140D25FE;
        npc.className = L"TESNPC";
        npc.files = { L"BSHeartland TKAA Patch.esp" };
        FormInfo list;
        list.address = 0x2a000002000;
        list.formId = 0x143002C9;
        list.className = L"TESLevItem";
        list.files = { L"BSHeartland.esm" };
        s.forms = { npc, list };
        loader.forms = { { 0, 40, 0 }, { 1, 40, 0x168 } };
        s.threads.push_back(loader);
        return s;
    }

    void StartupLoadAndOverlayHook()
    {
        std::printf("the data loading thread is labelled in every Skyrim version\n");
        CHECK(std::wstring(GameLabelAt(Game::kSkyrim, PackVersion(1, 5, 97), 0x5B85FC)) == kDataLoader);
        CHECK(std::wstring(GameLabelAt(Game::kSkyrim, PackVersion(1, 6, 1170), 0x64C5BC)) == kDataLoader);
        CHECK(std::wstring(GameLabelAt(Game::kSkyrim, PackVersion(1, 6, 1179), 0x64E81C)) == kDataLoader);
        CHECK(std::wstring(GameLabelAt(Game::kSkyrim, PackVersion(1, 7, 104), 0x65EFAC)) == kDataLoader);
        CHECK(std::wstring(GameLabelAt(Game::kSkyrim, PackVersion(1, 4, 15), 0x5C060C)) == kDataLoader);

        std::printf("a startup hang: the overlay hooking the message loop is not blamed, the loader's record is the lead\n");
        const Snapshot s = StartupHang();
        const Verdict  v = Analyze(s);
        CHECK(v.kind == L"startup_data_load");
        CHECK(!HasSuspect(v, s, L"gameoverlayrenderer64.dll"));
        CHECK(!HasSuspect(v, s, L"Culprit.dll"));  // a hook below the game's code: on the path only
        CHECK(v.summary.find(L"working on TESNPC 140D25FE from BSHeartland TKAA Patch.esp") != std::wstring::npos);
        CHECK(!v.advice.empty() && v.advice.front().starts_with(L"Disable BSHeartland TKAA Patch.esp"));
        CHECK(std::find(v.path.begin(), v.path.end(), 36u) != v.path.end());
        bool overlaySaid = false;
        bool hookSaid = false;
        for (const auto& line : v.evidence) {
            overlaySaid |= line.find(L"gameoverlayrenderer64.dll only passes that call through") != std::wstring::npos;
            hookSaid |= line.find(L"Culprit.dll is on the data loading thread's stack below the game's code") != std::wstring::npos;
        }
        CHECK(overlaySaid);
        CHECK(hookSaid);

        std::printf("the same message loop in a freeze after startup: still no overlay to blame\n");
        Snapshot later = s;
        later.reason = CaptureReason::kFreeze;
        later.heartbeatQpc = 100000000;
        later.threads.pop_back();
        const Verdict l = Analyze(later);
        CHECK(l.kind != L"main_waits_in_plugin");
        CHECK(!HasSuspect(l, later, L"gameoverlayrenderer64.dll"));

        std::printf("an overlay waiting in its own code is still named\n");
        Snapshot own = later;
        own.threads[0] = MakeThread(4, { kNtWait, kWaitSingle, kOverlay + 0x100, kOverlay + 0x200, kGame + 0x5b35dd }, 0);
        const Verdict o = Analyze(own);
        CHECK(o.kind == L"main_waits_in_plugin");
        CHECK(std::wstring(Top(o, own)) == L"gameoverlayrenderer64.dll");
    }

    // A small Skyrim SE archive (version 105, folder and file names kept): one folder, two files after the contents list.
    std::vector<std::uint8_t> TwoFileBsa()
    {
        std::vector<std::uint8_t> b;
        const auto u32 = [&](std::uint32_t v) { for (int i = 0; i < 4; ++i) b.push_back(static_cast<std::uint8_t>(v >> (8 * i))); };
        const auto u64 = [&](std::uint64_t v) { u32(static_cast<std::uint32_t>(v)); u32(static_cast<std::uint32_t>(v >> 32)); };
        const char folder[] = "textures\\test";   // 14 bytes with its zero
        const char names[] = "a.dds\0b.dds";       // 12 bytes with the last zero
        const std::uint32_t data = 36 + 24 + 1 + 14 + 32 + 12;
        b.insert(b.end(), { 'B', 'S', 'A', 0 });
        u32(105); u32(36); u32(0x3); u32(1); u32(2); u32(14); u32(12); u32(0);
        u64(0x1111); u32(2); u32(0); u64(36 + 24);  // the folder record
        b.push_back(14);
        b.insert(b.end(), folder, folder + 14);
        u64(0x2222); u32(100); u32(data);         // a.dds: 100 bytes
        u64(0x3333); u32(0x40000000 | 200); u32(data + 100);  // b.dds: 200 bytes, the compression flag set
        b.insert(b.end(), names, names + 12);
        b.resize(data + 300, 0x5A);
        return b;
    }

    BsaCheck CheckBytes(const std::vector<std::uint8_t>& bytes)
    {
        // Plain Windows file calls: a C runtime stream would leave its buffers in this program's memory, where the
        // reference search test below could find a stale copy of an address
        wchar_t folder[MAX_PATH]{};
        GetTempPathW(MAX_PATH, folder);
        const std::wstring file = std::wstring(folder) + L"dd_test_archive.bsa";
        BsaCheck           check;
        HANDLE             h = CreateFileW(file.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                                           FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            DWORD written = 0;
            if (WriteFile(h, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) && written == bytes.size())
                check = CheckBsa(h, bytes.size());
            CloseHandle(h);  // deleted on close
        }
        return check;
    }

    // A player's freeze at Haemar's Shame (2026-12-07, Skyrim 1.5.97, Dump Diver 1.0.5): the main thread drew a lamp's
    // shadow map at 39% CPU and 915 switches a second, its samples split between the game, the NVIDIA driver and
    // Direct3D, the driver's own thread was busy, and 0.9 GB of the game's graphics data had been moved to system memory.
    // 1.0.5 called it a loop in the game's code.
    void GpuMemoryStallVerdict()
    {
        constexpr std::uint64_t kD3d11 = 0x7FF860000000;
        std::printf("a waiting main thread in the graphics driver with video memory over its limit: a paging stall, not a loop\n");
        Snapshot s = BaseSnapshot();
        s.modules.push_back(MakeModule(L"d3d11.dll", kD3d11, ModuleKind::kGraphics));
        ThreadData main = MakeThread(4, { kGame + 0x1308100, kGame + 0x1308030, kGame + 0x12cc3c0, kGame + 0x5b1100 }, 0.39);
        main.contextSwitches = 915 * 3;
        for (std::size_t i = 0; i < main.samples.size(); ++i) {
            if (i % 8 >= 5)
                continue;  // 15 of 40 samples stay in the game's own code
            main.samples[i].frames.insert(main.samples[i].frames.begin(), i % 2 ? kDriver + 0x4000 : kD3d11 + 0x2000);
        }
        s.threads.push_back(main);
        s.threads.push_back(MakeBusyThread(8, kDriver + 0x1000, { kDriver + 0x2000 }, kDriver + 0x10));
        VideoMemory card;
        card.adapter = L"NVIDIA GeForce RTX 4060";
        card.dedicatedTotal = 7800ull << 20;
        card.dedicatedUsed = 7200ull << 20;
        card.gameDedicated = 7200ull << 20;
        card.gameShared = 900ull << 20;
        s.videoMemory = { card };
        const Verdict v = Analyze(s);
        CHECK(v.kind == L"gpu_memory_full");
        CHECK(v.suspects.empty());
        CHECK(v.summary.find(L"is not looping") != std::wstring::npos);
        bool waiting = false;
        for (const auto& line : v.evidence)
            waiting |= line.find(L"mostly waiting, not spinning") != std::wstring::npos;
        CHECK(waiting);
        const std::wstring text = ReportText(s, v);
        CHECK(text.find(L"samples by innermost module:") != std::wstring::npos && text.find(L"SkyrimSE.exe") != std::wstring::npos);

        std::printf("the same main thread spinning at a full core is still a loop\n");
        Snapshot spin = s;
        spin.threads[0] = MakeThread(4, { kGame + 0x1308100, kGame + 0x1308030, kGame + 0x12cc3c0, kGame + 0x5b1100 }, 0.97);
        CHECK(Analyze(spin).kind == L"main_thread_loop_in_game");

        std::printf("a waiting main thread with video memory to spare: still the game's code, said to be mostly waiting\n");
        Snapshot roomy = s;
        roomy.videoMemory[0].dedicatedUsed = roomy.videoMemory[0].gameDedicated = 3000ull << 20;
        roomy.videoMemory[0].gameShared = 0;
        const Verdict r = Analyze(roomy);
        CHECK(r.kind == L"main_thread_loop_in_game");
        CHECK(r.summary.find(L"may be a long stall") != std::wstring::npos);
    }

    // A player's endless load at Solitude (2026-12-07, Skyrim 1.7.104): the loading thread kept reading a compressed
    // texture past the end of an archive that was cut short; the game's archive reader never stops at the file's end.
    void ArchiveCutShortVerdict()
    {
        std::printf("an archive's contents list is checked against the file's size\n");
        const auto whole = TwoFileBsa();
        const BsaCheck ok = CheckBytes(whole);
        CHECK(ok.valid && ok.entries == 2 && ok.pastEnd == 0);
        auto cut = whole;
        cut.resize(cut.size() - 150);  // b.dds loses its last 150 bytes
        const BsaCheck short_ = CheckBytes(cut);
        CHECK(short_.valid && short_.pastEnd == 1 && short_.firstPastEnd == L"textures\\test\\b.dds");
        CHECK(!CheckBytes({ 'N', 'O', 'P', 'E' }).valid);

        std::printf("the unpacking function is labelled in every Skyrim version\n");
        CHECK(std::wstring(GameLabelAt(Game::kSkyrim, PackVersion(1, 5, 97), 0xC3D53F)) == kArchiveRefill);
        CHECK(std::wstring(GameLabelAt(Game::kSkyrim, PackVersion(1, 6, 1170), 0xD02C60)) == kArchiveRefill);
        CHECK(std::wstring(GameLabelAt(Game::kSkyrim, PackVersion(1, 6, 1179), 0xD04680)) == kArchiveRefill);
        CHECK(std::wstring(GameLabelAt(Game::kSkyrim, PackVersion(1, 7, 104), 0xEC7620)) == kArchiveRefill);
        CHECK(std::wstring(GameLabelAt(Game::kSkyrim, PackVersion(1, 4, 15), 0xC825EF)) == kArchiveRefill);

        std::printf("a loading thread stuck in an archive cut short: the archive and its mod are named\n");
        Snapshot s = BaseSnapshot();
        s.runtimeVersion = PackVersion(1, 7, 104);
        for (auto& m : s.modules) {
            if (m.base == kGame)
                m.size = 0x4000000;
        }
        s.threads.push_back(MakeThread(4, { kNtWait, kWaitSingle, kGame + 0x600000, kGame + 0x658a00 }, 0));
        s.threads.push_back(MakeBusyThread(8, kGame + 0xec0500, { kGame + 0xed6100, kGame + 0xec7620, kGame + 0x1000000 }));
        FileRead read;
        read.threadId = 8;
        read.stream = L"Data\\SolitudeTextures.bsa";
        read.realPath = L"C:\\Modding\\MO2\\mods\\Solitude Textures 2K\\SolitudeTextures.bsa";
        read.fileSize = 52428800;
        read.archiveChecked = true;
        read.entries = 500;
        read.pastEnd = 3;
        read.firstPastEnd = L"textures\\architecture\\solitude\\swall01.dds";
        s.fileReads = { read };
        const Verdict v = Analyze(s);
        CHECK(v.kind == L"archive_cut_short");
        CHECK(v.confidence == Confidence::kHigh);
        CHECK(v.title == L"A mod archive is cut short");
        CHECK(v.suspects.empty());
        CHECK(v.summary.find(L"SolitudeTextures.bsa") != std::wstring::npos);
        CHECK(v.summary.find(L"Solitude Textures 2K") != std::wstring::npos);
        CHECK(v.summary.find(L"3 of its 500 files") != std::wstring::npos);
        CHECK(!v.advice.empty() && v.advice.front().find(L"\"Solitude Textures 2K\"") != std::wstring::npos);
        CHECK(v.advice.front().find(L"Verify integrity") == std::wstring::npos);
        const std::wstring text = ReportText(s, v);
        CHECK(text.find(L"[confidence: High]") != std::wstring::npos);
        CHECK(text.find(L"the archive is cut short: 3 of its 500 files run past the end of the file") != std::wstring::npos);

        std::printf("a mod archive directly in Data: plugin hint, no Steam verify, no duplicate path\n");
        Snapshot direct = s;
        direct.exePath = L"C:\\Games\\Skyrim\\SkyrimSE.exe";
        direct.fileReads[0].stream = L"c:\\games\\skyrim\\data\\cos - Textures.bsa";
        direct.fileReads[0].realPath = L"C:\\Games\\Skyrim\\Data\\cos - textures.bsa";
        const Verdict d = Analyze(direct);
        CHECK(d.kind == L"archive_cut_short");
        CHECK(d.confidence == Confidence::kHigh);
        CHECK(d.title == L"A mod archive is cut short");
        CHECK(!d.advice.empty() && d.advice.front().find(L"cos.esp/.esm/.esl") != std::wstring::npos);
        CHECK(d.advice.front().find(L"Verify integrity") == std::wstring::npos);
        const std::wstring directText = ReportText(direct, d);
        CHECK(directText.find(L"on disk") == std::wstring::npos);
        CHECK(directText.find(L"C:\\Games\\Skyrim\\Data\\cos - textures.bsa (50.0 MB)") != std::wstring::npos);

        std::printf("a base-game or Creation Club archive cut short: called a game archive, advises Steam verify\n");
        Snapshot vanilla = direct;
        vanilla.fileReads[0].stream = L"Data\\Skyrim - Textures0.bsa";
        vanilla.fileReads[0].realPath = L"C:\\Games\\Skyrim\\Data\\Skyrim - Textures0.bsa";
        const Verdict van = Analyze(vanilla);
        CHECK(van.kind == L"archive_cut_short" && van.confidence == Confidence::kHigh);
        CHECK(van.title == L"A game archive is cut short");
        CHECK(!van.advice.empty() && van.advice.front().find(L"Verify integrity") != std::wstring::npos);
        Snapshot cc = direct;
        cc.fileReads[0].stream = L"Data\\ccbgssse001-fish.bsa";
        cc.fileReads[0].realPath = L"C:\\Games\\Skyrim\\Data\\ccbgssse001-fish.bsa";
        const Verdict ccv = Analyze(cc);
        CHECK(ccv.kind == L"archive_cut_short" && ccv.title == L"A game archive is cut short");

        std::printf("Vortex hardlink deployment: staging path and mod name recovered for both default and custom staging folders\n");
        {
            std::error_code ec;
            const auto      root = std::filesystem::temp_directory_path() / L"dd_vortex_hardlink_test";
            std::filesystem::remove_all(root, ec);
            const auto gameDir = root / L"Game";
            const auto gameData = gameDir / L"Data";
            const auto customMod = root / L"VortexStaging" / L"skyrimse" / L"City Overhaul-12345-1-0";
            const auto defaultMod = root / L"Vortex" / L"skyrimse" / L"mods" / L"Faster Archives-99999-1-1-2" / L"SKSE" / L"Plugins";
            std::filesystem::create_directories(gameData / L"SKSE" / L"Plugins", ec);
            std::filesystem::create_directories(customMod, ec);
            std::filesystem::create_directories(defaultMod, ec);

            const auto stagedBsa = customMod / L"cos - textures.bsa";
            const auto gameBsa = gameData / L"cos - textures.bsa";
            {
                std::ofstream out(stagedBsa, std::ios::binary);
                out << "BSA";
            }
            if (CreateHardLinkW(gameBsa.c_str(), stagedBsa.c_str(), nullptr)) {
                const std::wstring resolved = ResolveHardlinkOutside(gameBsa.wstring(), gameDir.wstring() + L"\\");
                CHECK(!resolved.empty());
                CHECK(ModNameFromPath(resolved, gameBsa.wstring(), gameDir.wstring() + L"\\") == L"City Overhaul-12345-1-0");
            }

            const auto stagedDll = defaultMod / L"FasterArchives.dll";
            const auto gameDll = gameData / L"SKSE" / L"Plugins" / L"FasterArchives.dll";
            {
                std::ofstream out(stagedDll, std::ios::binary);
                out << "MZ";
            }
            if (CreateHardLinkW(gameDll.c_str(), stagedDll.c_str(), nullptr)) {
                const std::wstring resolved = ResolveHardlinkOutside(gameDll.wstring(), gameDir.wstring() + L"\\");
                CHECK(!resolved.empty());
                CHECK(ModNameFromPath(resolved, gameDll.wstring(), gameDir.wstring() + L"\\") == L"Faster Archives-99999-1-1-2");
            }
            std::filesystem::remove_all(root, ec);
        }

        std::printf("an archive whose contents fit is only listed, not blamed\n");
        Snapshot fits = s;
        fits.fileReads[0].pastEnd = 0;
        fits.fileReads[0].firstPastEnd.clear();
        const Verdict f = Analyze(fits);
        CHECK(f.kind != L"archive_cut_short");
        CHECK(ReportText(fits, f).find(L"its contents list fits the file (500 files)") != std::wstring::npos);

        std::printf("the files being read survive a .ddsnap round trip (file version 14)\n");
        const auto file = std::filesystem::temp_directory_path() / L"dd_fileread.ddsnap";
        CHECK(SaveSnapshot(s, file));
        Snapshot back;
        CHECK(LoadSnapshot(file, back));
        std::error_code ec;
        std::filesystem::remove(file, ec);
        CHECK(back.fileReads.size() == 1 && back.fileReads[0].pastEnd == 3 && back.fileReads[0].realPath == read.realPath);
    }

    // Community Shaders compiles on worker threads while the main thread waits in its code for the shaders.
    void ShaderCompileOnWorkerThreads()
    {
        constexpr std::uint64_t kShaders = 0x1C0000000;
        constexpr std::uint64_t kCompiler = 0x7FF850000000;
        std::printf("worker threads compiling shaders while the main thread waits in the shader mod: a shader compile, nobody blamed\n");
        Snapshot s = BaseSnapshot();
        s.modules.push_back(MakeModule(L"CommunityShaders.dll", kShaders, ModuleKind::kPlugin));
        s.modules.push_back(MakeModule(L"d3dcompiler_47.dll", kCompiler, ModuleKind::kGraphics));
        s.threads.push_back(MakeThread(4, { kNtWait, kWaitSingle, kShaders + 0x1000, kGame + 0x5b35dd }, 0));
        for (std::uint32_t tid = 20; tid < 36; tid += 4)
            s.threads.push_back(MakeBusyThread(tid, kCompiler + 0x5000, { kCompiler + 0x7db47, kShaders + 0x37f36 }));
        const Verdict v = Analyze(s);
        CHECK(v.kind == L"shader_compile");
        CHECK(v.suspects.empty());
        bool said = false;
        for (const auto& line : v.evidence)
            said |= line.find(L"4 thread(s) are compiling shaders in d3dcompiler_47.dll, for CommunityShaders.dll") != std::wstring::npos;
        CHECK(said);

        std::printf("the same wait in the shader mod with no compile running: that mod is named\n");
        Snapshot idle = s;
        idle.threads.resize(1);
        const Verdict i = Analyze(idle);
        CHECK(i.kind == L"main_waits_in_plugin");
        CHECK(std::wstring(Top(i, idle)) == L"CommunityShaders.dll");
    }

    void TimerLoopIsAWait()
    {
        std::printf("the main thread reading the clock in a DLL while its thread is busy in the graphics driver: a wait, Low\n");
        Snapshot s = BaseSnapshot();
        const std::uint64_t qpc = kNtdll + 0x9f000;
        s.symbols[qpc] = L"ntdll.dll!RtlQueryPerformanceCounter+0x57";
        s.threads.push_back(MakeBusyThread(4, kCulprit, { kCulprit + 0xc18e, kGame + 0x656bb6, kGame + 0x65931e }));
        for (auto& sample : s.threads.back().samples)
            sample.frames.insert(sample.frames.begin(), qpc);
        s.threads.push_back(MakeBusyThread(9, kDriver, { kCulprit + 0xd212 }, kCulprit + 0x100));
        const Verdict v = Analyze(s);
        CHECK(v.kind == L"main_waits_in_timer_loop");
        CHECK(!v.suspects.empty() && v.suspects.front().confidence == Confidence::kLow);
    }

// DLLs that ship with a game in its own folder are the game's, not mods (Fallout 4's 2012 runtime, OpenVR).
void GameFolderLibrariesAreNotMods()
{
    const std::wstring game = L"C:\\Games\\Fallout 4";
    auto kind = [&](const wchar_t* name, const std::wstring& folder) {
        Module m;
        m.name = name;
        m.path = folder + L"\\" + name;
        m.base = 0x180000000;
        return ClassifyModule(m, game, 0x140000000);
    };
    CHECK(kind(L"msvcr110.dll", game) == ModuleKind::kRuntime);
    CHECK(kind(L"msvcp110.dll", game) == ModuleKind::kRuntime);
    CHECK(kind(L"openvr_api.dll", game) == ModuleKind::kGameLibrary);
    CHECK(kind(L"f4sevr_1_2_72.dll", game) == ModuleKind::kScriptExtender);
    CHECK(kind(L"SomeMod.dll", game + L"\\Data\\F4SE\\Plugins") == ModuleKind::kPlugin);
}

// The reference search on this process: an object is destroyed and one of another class built in its memory, while a
// global std::set and std::vector of this program still keep the old address (what WaterWind.dll did to a creature's
// path follower, 2026-11-21).
namespace dd_reftest
{
    struct FormerThing
    {
        virtual ~FormerThing() = default;
        virtual int Kind() const { return 1; }
        std::uint64_t data[40]{};
    };
    struct NewThing
    {
        virtual ~NewThing() = default;
        virtual int Kind() const { return 2; }
        std::uint8_t  data[0x108]{};
        std::uint64_t lock = 0;  // at +0x110, like the path follower's
        std::uint64_t tail[4]{};
    };
    std::set<const void*>     g_seen;
    std::vector<FormerThing*> g_list;
}

void ReferenceSearchInThisProcess()
{
    using namespace dd_reftest;
    std::printf("the reference search names the object and finds the program's globals that still keep its old address\n");
    // Fresh pages, not the heap: a heap block can reuse an address that the C runtime's own data still holds from an
    // earlier test, and the search would rightly find that stale copy
    void* block = VirtualAlloc(nullptr, sizeof(FormerThing) > sizeof(NewThing) ? sizeof(FormerThing) : sizeof(NewThing),
                               MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    auto* former = new (block) FormerThing();
    std::vector<FormerThing*> others;
    for (int i = 0; i < 6; ++i)
        others.push_back(new FormerThing());
    g_list = { others[0], others[1], former, others[2], others[3], others[4], others[5] };
    g_seen = { others[0], former, others[1] };
    former->~FormerThing();
    auto* now = new (block) NewThing();
    now->lock = 0x3d7cd0003f691c40ull;  // two floats written over it

    MODULEINFO info{};
    GetModuleInformation(GetCurrentProcess(), GetModuleHandleW(nullptr), &info, sizeof(info));
    Module self;
    self.name = L"dd_analysis_tests.exe";
    self.base = reinterpret_cast<std::uint64_t>(info.lpBaseOfDll);
    self.size = info.SizeOfImage;
    self.kind = ModuleKind::kPlugin;
    StackRange stack;
    stack.threadId = GetCurrentThreadId();
    CHECK(ThreadStack(GetCurrentProcess(), GetCurrentThread(), stack.low, stack.high));

    LockWait w;
    w.lockAddress = reinterpret_cast<std::uint64_t>(&now->lock);
    w.readable = true;
    w.raw = now->lock;
    TraceOverwrittenLock(GetCurrentProcess(), { self }, { stack }, w, 10.0);
    CHECK(w.objectAddress == reinterpret_cast<std::uint64_t>(block));
    CHECK(w.objectType.find(L"NewThing") != std::wstring::npos);
    bool inSet = false, inVector = false;
    for (const auto& r : w.references) {
        if (r.place != RefPlace::kModule || r.module != self.name)
            continue;
        inSet |= r.how.find(L"std::set") != std::wstring::npos && r.heldAmong.find(L"FormerThing") != std::wstring::npos;
        inVector |= r.how.find(L"std::vector") != std::wstring::npos && r.heldAmong.find(L"FormerThing") != std::wstring::npos;
    }
    CHECK(inSet);
    CHECK(inVector);
    CHECK(w.formerType.find(L"FormerThing") != std::wstring::npos);
    CHECK(w.scanComplete);

    std::printf("nothing in the program's memory keeps the address: no DLL is reported\n");
    g_seen.clear();
    g_list.clear();
    g_list.shrink_to_fit();
    // A fresh object no earlier search has seen: in this test's own process the first search's results (freed or not)
    // still hold the first object's address in the heap, next to structures this program's globals point to. In the
    // game the search's data lives in the helper, so only the game's and the mods' memory is searched there.
    void* fresh = VirtualAlloc(nullptr, sizeof(NewThing), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    auto* lonely = new (fresh) NewThing();
    lonely->lock = 0x3d7cd0003f691c40ull;
    LockWait quiet;
    quiet.lockAddress = reinterpret_cast<std::uint64_t>(&lonely->lock);
    quiet.readable = true;
    quiet.raw = lonely->lock;
    TraceOverwrittenLock(GetCurrentProcess(), { self }, { stack }, quiet, 10.0);
    // Containers only: "a structure it points to" reads a fixed block at each global pointer, and in this test's own
    // process that block can reach the search's working data, which holds the address being searched for.
    std::size_t fromGlobals = 0;
    for (const auto& r : quiet.references) {
        if (r.place != RefPlace::kModule || r.how == L"a pointer" || r.how == L"a structure it points to")
            continue;
        ++fromGlobals;
        std::printf("  found in %ls's globals at +0x%llx as %ls (among %ls)\n", r.module.c_str(),
                    static_cast<unsigned long long>(r.moduleOffset), r.how.c_str(), r.heldAmong.c_str());
    }
    CHECK(fromGlobals == 0);

    lonely->~NewThing();
    VirtualFree(fresh, 0, MEM_RELEASE);
    now->~NewThing();
    VirtualFree(block, 0, MEM_RELEASE);
    for (auto* o : others)
        delete o;
}

// The analysis of an overwritten lock with what the capture found still pointing at its object.
void OverwrittenLockNamesTheHolder()
{
    std::printf("an overwritten lock whose object a DLL still keeps among pointers to another class: that DLL is named\n");
    Snapshot s = UnfinishedJobFreeze();
    LockWait& w = s.lockWaits[0];
    w.objectAddress = w.lockAddress - 0x110;
    w.objectType = L"MovementAgentPathFollowerStandard";
    LockReference held;
    held.address = 0x1cd00200000;
    held.target = w.objectAddress;
    held.place = RefPlace::kModule;
    held.module = L"Decoy.dll";
    held.moduleOffset = 0x9cfc0;
    held.how = L"a std::set or std::map";
    held.heldAmong = L"BSWaterShaderMaterial";
    held.heldAmongCount = 12;
    LockReference heap;
    heap.address = 0x1cd00300000;
    heap.target = w.objectAddress;
    heap.heldAmong = L"BSWaterShaderMaterial";
    heap.heldAmongCount = 4;
    w.references = { held, heap };
    w.moduleReferences = 1;
    w.heapReferences = 40;
    w.formerType = L"BSWaterShaderMaterial";
    w.formerTypeVotes = 41;
    w.scannedBytes = 8ull << 30;
    w.scanMilliseconds = 3200;
    w.scanComplete = true;
    const Verdict v = Analyze(s);
    CHECK(v.kind == L"lock_in_freed_memory");
    CHECK(std::wstring(Top(v, s)) == L"Decoy.dll");
    CHECK(!v.suspects.empty() && v.suspects.front().confidence == Confidence::kMedium);
    CHECK(v.summary.find(L"Decoy.dll still keeps the address") != std::wstring::npos);
    CHECK(v.summary.find(L"no sign that they wrote over it") != std::wstring::npos);
    bool former = false;
    for (const auto& line : v.evidence)
        former |= line.find(L"most likely held a BSWaterShaderMaterial") != std::wstring::npos;
    CHECK(former);

    std::printf("the same DLL keeping it among other objects of its class only uses it: nobody is named for it\n");
    Snapshot same = s;
    same.lockWaits[0].references[0].heldAmong = L"MovementAgentPathFollowerStandard";
    same.lockWaits[0].formerType.clear();
    const Verdict sv = Analyze(same);
    CHECK(sv.kind == L"lock_in_freed_memory");
    CHECK(!HasSuspect(sv, same, L"Decoy.dll"));
    CHECK(sv.summary.find(L"no DLL still keeps the address") != std::wstring::npos);

    std::printf("a bare pointer in a DLL's globals, with nothing to tell what it was stored as: named, Low\n");
    Snapshot bare = s;
    bare.lockWaits[0].references[0].heldAmong.clear();
    bare.lockWaits[0].references[0].how = L"a pointer";
    const Verdict bv = Analyze(bare);
    CHECK(HasSuspect(bv, bare, L"Decoy.dll"));
    for (const auto& suspect : bv.suspects) {
        if (bare.modules[static_cast<std::size_t>(suspect.module)].name == L"Decoy.dll")
            CHECK(suspect.confidence == Confidence::kLow);
    }

    std::printf("the search results survive saving and loading the capture (file version 9)\n");
    const std::filesystem::path file = std::filesystem::temp_directory_path() / L"dd_references.ddsnap";
    CHECK(SaveSnapshot(s, file));
    Snapshot back;
    CHECK(LoadSnapshot(file, back));
    std::error_code ec;
    std::filesystem::remove(file, ec);
    CHECK(back.lockWaits.size() == 1);
    if (back.lockWaits.size() == 1) {
        const LockWait& b = back.lockWaits[0];
        CHECK(b.objectAddress == w.objectAddress && b.objectType == w.objectType && b.formerType == w.formerType);
        CHECK(b.references.size() == 2 && b.references[0].module == L"Decoy.dll" && b.references[0].moduleOffset == 0x9cfc0);
        CHECK(b.references[0].place == RefPlace::kModule && b.references[1].place == RefPlace::kHeap);
        CHECK(b.heapReferences == 40 && b.formerTypeVotes == 41 && b.scannedBytes == (8ull << 30) && b.scanComplete);
        CHECK(std::wstring(Top(Analyze(back), back)) == L"Decoy.dll");
    }
}

// The crash verdicts on hand-made captures.
void CrashVerdicts()
{
    std::printf("an access violation in a plugin's code: that plugin, Medium\n");
    Snapshot s = BaseSnapshot();
    s.reason = CaptureReason::kCrash;
    s.threads.push_back(MakeThread(30, { kCulprit + 0x1234, kGame + 0x5000, kNtdll + 0x100 }, 0));
    s.crash.source = static_cast<std::uint32_t>(CrashSource::kUnhandled);
    s.crash.threadId = 30;
    s.crash.code = 0xC0000005;
    s.crash.address = kCulprit + 0x1234;
    s.crash.parameters = { 0, 0x18 };
    Verdict v = Analyze(s);
    CHECK(v.kind == L"crash");
    CHECK(std::wstring(Top(v, s)) == L"Culprit.dll");
    CHECK(!v.suspects.empty() && v.suspects.front().confidence == Confidence::kMedium);
    CHECK(v.summary.find(L"reading from 0x18 (a null pointer)") != std::wstring::npos);

    std::printf("a crash in the game's code with a plugin below it on the stack: that plugin, Low\n");
    Snapshot inGame = s;
    inGame.threads.back() = MakeThread(30, { kGame + 0x5000, kCulprit + 0x1234, kNtdll + 0x100 }, 0);
    inGame.crash.address = kGame + 0x5000;
    v = Analyze(inGame);
    CHECK(std::wstring(Top(v, inGame)) == L"Culprit.dll");
    CHECK(!v.suspects.empty() && v.suspects.front().confidence == Confidence::kLow);

    std::printf("heap corruption found in a plugin's code is only a lead: Low\n");
    Snapshot heap = s;
    heap.crash.source = static_cast<std::uint32_t>(CrashSource::kVectored);
    heap.crash.code = 0xC0000374;
    heap.crash.parameters.clear();
    v = Analyze(heap);
    CHECK(std::wstring(Top(v, heap)) == L"Culprit.dll");
    CHECK(!v.suspects.empty() && v.suspects.front().confidence == Confidence::kLow);
    CHECK(v.summary.find(L"found later than it is made") != std::wstring::npos);

    std::printf("no mod on the stack and no records: the summary points at no records it does not have\n");
    Snapshot noMod = s;
    noMod.threads.back() = MakeThread(30, { kGame + 0x5000, kGame + 0x6000, kNtdll + 0x100 }, 0);
    noMod.crash.source = static_cast<std::uint32_t>(CrashSource::kInvalidParameter);
    noMod.crash.code = 0xC0000417;
    noMod.crash.address = kGame + 0x5000;
    noMod.crash.parameters.clear();
    v = Analyze(noMod);
    CHECK(v.suspects.empty());
    CHECK(v.summary.find(L"records below") == std::wstring::npos);
    CHECK(v.summary.ends_with(L"a mod left behind."));

    std::printf("the same while it read a loose file: the summary and the advice name that file\n");
    noMod.crash.stackObjects = { { 0x4f8, 0x2000, L"BSResourceNiBinaryStream", 0, L"" },
                                 { 0x508, 0x3000, L"BSResource::`anonymous namespace'::LooseFileStream", 0,
                                   L"\"Data\\Meshes\\AnimationDataSingleFile.txt\"" } };
    v = Analyze(noMod);
    CHECK(v.summary.find(L"(the file it was reading: \"Data\\Meshes\\AnimationDataSingleFile.txt\").") != std::wstring::npos);
    CHECK(!v.advice.empty() && v.advice.front().find(L"AnimationDataSingleFile.txt") != std::wstring::npos);
    bool readEvidence = false;
    for (const auto& line : v.evidence)
        readEvidence |= line.find(L"reading the loose file") != std::wstring::npos;
    CHECK(readEvidence);

    std::printf("a loaded crash logger: the report says whether it gets to log this kind of crash\n");
    {
        Snapshot logged = s;
        logged.modules.push_back(MakeModule(L"CrashLogger.dll", 0x1E0000000, ModuleKind::kPlugin));
        logged.modules.push_back(MakeModule(L"SkyrimDiag.dll", 0x1E8000000, ModuleKind::kPlugin));
        const auto says = [](const Verdict& verdict, const wchar_t* text) {
            for (const auto& line : verdict.evidence) {
                if (line.find(text) != std::wstring::npos)
                    return true;
            }
            return false;
        };
        v = Analyze(logged);  // an exception no handler took: both log it
        CHECK(says(v, L"CrashLogger.dll is loaded too and writes its own crash log"));
        CHECK(says(v, L"SkyrimDiag.dll is loaded too and writes its own crash log"));
        logged.crash.source = static_cast<std::uint32_t>(CrashSource::kVectored);
        logged.crash.code = 0xC0000374;
        v = Analyze(logged);  // heap corruption: Tullius dumps it, Crash Logger never sees it
        CHECK(says(v, L"CrashLogger.dll is loaded too but never sees this kind of crash"));
        CHECK(says(v, L"SkyrimDiag.dll is loaded too and writes its own crash log"));
        logged.crash.source = static_cast<std::uint32_t>(CrashSource::kAbort);
        logged.crash.code = 0x40000015;
        v = Analyze(logged);  // the C runtime's abort: neither sees it
        CHECK(says(v, L"CrashLogger.dll is loaded too but never sees this kind of crash"));
        CHECK(says(v, L"SkyrimDiag.dll is loaded too but never sees this kind of crash"));
        CHECK(!says(v, L"writes its own crash log"));
    }

    std::printf("the game ended with a fast fail that Windows recorded in a plugin: that plugin, Medium\n");
    Snapshot ended = BaseSnapshot();
    ended.reason = CaptureReason::kGameEnded;
    ended.threads.clear();
    ended.crash.exitCode = 0xC0000409;
    ended.crash.eventFound = true;
    ended.crash.faultModule = L"Culprit.dll";
    ended.crash.faultModuleVersion = L"1.0.0.0";
    ended.crash.faultOffset = 0x1b5;
    ended.crash.eventCode = 0xC0000409;
    ended.crash.crashWatch = kCrashWatch_Vectored | kCrashWatch_Unhandled;
    v = Analyze(ended);
    CHECK(v.kind == L"game_ended");
    CHECK(std::wstring(Top(v, ended)) == L"Culprit.dll");
    CHECK(v.summary.find(L"A fast fail ends the game without running any handler") != std::wstring::npos);

    std::printf("the same with Windows Error Reporting off and no record: nobody is named, and it says why\n");
    Snapshot silent = ended;
    silent.crash.eventFound = false;
    silent.crash.faultModule.clear();
    silent.crash.errorMode = SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX;
    v = Analyze(silent);
    CHECK(v.suspects.empty());
    bool off = false;
    for (const auto& line : v.evidence)
        off |= line.find(L"turned Windows Error Reporting off") != std::wstring::npos;
    CHECK(off);

    std::printf("exit codes: crashes, not quits\n");
    CHECK(IsCrashExitCode(0xC0000005) && IsCrashExitCode(0xC0000409) && IsCrashExitCode(0x40000015) && IsCrashExitCode(3));
    CHECK(!IsCrashExitCode(0) && !IsCrashExitCode(1) && !IsCrashExitCode(0xC000013A));

    std::printf("the report names what the crashing thread's registers point at, and the register a bad address came from\n");
    s.crash.parameters = { 1, 0x1d };
    s.crash.registers = {
        { L"RAX", 0x15, false, L"", 0 },
        { L"RDX", 0x2423834b280, true, L"BSTriShape", 0 },
        { L"RSI", 0x241b56f6500, true, L"TESWaterObject", 0 },
        { L"R8", 0x241bda5ed60, true, L"", 0 },
        { L"R9", 0, false, L"", 0 },
        { L"R10", 0x24100001000, true, L"NiNode", 0x10 },
    };
    s.crash.instruction = { 0xF0, 0xFF, 0x40, 0x08 };  // lock inc dword ptr [rax+8], as in the Unified Water crash
    s.threads.back().registers.rax = 0x15;
    const std::wstring text = ReportText(s, Analyze(s));
    CHECK(text.find(L"writing to 0x1d = RAX + 0x8, and RAX holds 0x15, which is not a pointer") != std::wstring::npos);
    CHECK(text.find(L"Registers at the crash") != std::wstring::npos);
    CHECK(text.find(L"RAX 0000000000000015  a small number, not a pointer") != std::wstring::npos);
    CHECK(text.find(L"RDX 000002423834B280  BSTriShape") != std::wstring::npos);
    CHECK(text.find(L"R8  00000241BDA5ED60  readable memory, no known object") != std::wstring::npos);
    CHECK(text.find(L"NiNode (a part at +0x10 of its object)") != std::wstring::npos);
    CHECK(ReportJson(s, Analyze(s)).find("\"name\": \"RDX\", \"value\": \"0x2423834b280\", \"points_at\": \"BSTriShape\"") != std::string::npos);
    Snapshot nullBase = s;
    nullBase.crash.parameters = { 0, 0x10 };
    CHECK(ReportText(nullBase, Analyze(nullBase)).find(L"reading 0x10 = a null pointer + 0x10") != std::wstring::npos);
    nullBase.crash.parameters = { 0, 0x241b56f6508 };
    nullBase.crash.registers.push_back({ L"R14", 0x241b56f6500, true, L"TESWaterObject", 0 });
    CHECK(ReportText(nullBase, Analyze(nullBase)).find(L"reading 0x241b56f6508 = RSI/R14 + 0x8") != std::wstring::npos);

    std::printf("the crashing instruction tells which register the address came from\n");
    const auto access = [&s](std::vector<std::uint8_t> code, std::uint64_t accessed, bool write, auto setRegisters) {
        Snapshot one = s;
        one.crash.instruction = std::move(code);
        one.crash.parameters = { write ? 1u : 0u, accessed };
        one.threads.back().registers = Registers{};
        setRegisters(one.threads.back().registers);
        const std::wstring report = ReportText(one, Analyze(one));
        const std::size_t  at = report.find(L"  writing to ") != std::wstring::npos ? report.find(L"  writing to ") : report.find(L"  reading ");
        return at == std::wstring::npos ? std::wstring() : report.substr(at, report.find(L'\n', at) - at);
    };
    // mov dword ptr [0x10], 1 (the lab's test crash), while RDX happens to hold 15
    CHECK(access({ 0xC7, 0x04, 0x25, 0x10, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00 }, 0x10, true, [](Registers& r) { r.rdx = 0xF; }) ==
          L"  writing to 0x10 = the fixed address 0x10 in the instruction (a null pointer plus a field offset)");
    // mov eax, [rcx+rdx*8+0x20]
    CHECK(access({ 0x8B, 0x44, 0xD1, 0x20 }, 0x10000030, false, [](Registers& r) { r.rcx = 0x10000000; r.rdx = 2; }) ==
          L"  reading 0x10000030 = RCX + RDX*8 + 0x20");
    // mov rax, [rcx+0x10] with RCX 0
    CHECK(access({ 0x48, 0x8B, 0x41, 0x10 }, 0x10, false, [](Registers&) {}) == L"  reading 0x10 = RCX + 0x10, and RCX is 0 (a null pointer)");
    // mov eax, [r14-0x8] (REX.B)
    CHECK(access({ 0x41, 0x8B, 0x46, 0xF8 }, 0x7FF00000FF8, false, [](Registers& r) { r.r14 = 0x7FF00001000; }) ==
          L"  reading 0x7ff00000ff8 = R14 - 0x8");
    // vmovss xmm0, [rdi+8] (VEX)
    CHECK(access({ 0xC5, 0xFA, 0x10, 0x47, 0x08 }, 0x20000008, false, [](Registers& r) { r.rdi = 0x20000000; }) == L"  reading 0x20000008 = RDI + 0x8");
    // rep movsd: writes to [RDI]
    CHECK(access({ 0xF3, 0xA5 }, 0x30000000, true, [](Registers& r) { r.rdi = 0x30000000; r.rsi = 0x40000000; }) == L"  writing to 0x30000000 = RDI");
    // an operand that does not give the address with these registers says nothing from the instruction (falls back)
    CHECK(access({ 0x48, 0x8B, 0x41, 0x10 }, 0x50000010, false, [](Registers& r) { r.rcx = 0x60000000; }) == L"  reading 0x50000010");
    // RIP-relative and GS-based operands are not decoded
    CHECK(access({ 0x8B, 0x05, 0x00, 0x10, 0x00, 0x00 }, 0x10, false, [](Registers&) {}) == L"  reading 0x10 = a null pointer + 0x10");
    CHECK(access({ 0x65, 0x48, 0x8B, 0x04, 0x25, 0x58, 0x00, 0x00, 0x00 }, 0x58, false, [](Registers&) {}) == L"  reading 0x58 = a null pointer + 0x58");

    std::printf("objects get their own names: behavior nodes, records; the stack's objects are listed\n");
    s.crash.registers.push_back({ L"RBX", 0x294d6f28f40, true, L"hkbManualSelectorGenerator", 0, L"\"MT_Idle_MSG\"" });
    s.crash.stackObjects = {
        { 0x80, 0x295e2a03880, L"hkbBehaviorGraph", 0, L"\"0_Master.hkb\"" },
        { 0x430, 0x2950000a000, L"TESObjectREFR", 0, L"[0x00109910] \"Salmon\"" },
    };
    const std::wstring named = ReportText(s, Analyze(s));
    CHECK(named.find(L"RBX 00000294D6F28F40  hkbManualSelectorGenerator \"MT_Idle_MSG\"") != std::wstring::npos);
    CHECK(named.find(L"Objects on the crashing thread's stack") != std::wstring::npos);
    CHECK(named.find(L"RSP+80    hkbBehaviorGraph \"0_Master.hkb\"") != std::wstring::npos);
    CHECK(named.find(L"RSP+430   TESObjectREFR [0x00109910] \"Salmon\"") != std::wstring::npos);
    CHECK(ReportJson(s, Analyze(s)).find("\"stack_objects\": [{\"offset\": 128, \"address\": \"0x295e2a03880\", \"class\": \"hkbBehaviorGraph\"") !=
          std::string::npos);

    std::printf("the game's own frames carry their function name in the text report, not in what the analysis reads\n");
    Snapshot gameCrash = inGame;
    gameCrash.gameFunctions[kGame + 0x5000] = L"TESWaterSystem::AddWater+0x697";
    const std::wstring withNames = ReportText(gameCrash, Analyze(gameCrash));
    CHECK(withNames.find(L"exception 0xC0000005 at SkyrimSE.exe!TESWaterSystem::AddWater+0x697") != std::wstring::npos);
    CHECK(withNames.find(L"#00 SkyrimSE.exe!TESWaterSystem::AddWater+0x697") != std::wstring::npos);
    CHECK(withNames.find(L"the crashing thread's stack: SkyrimSE.exe!TESWaterSystem::AddWater+0x697 <- ") != std::wstring::npos);
    CHECK(std::wstring(Top(Analyze(gameCrash), gameCrash)) == L"Culprit.dll");
    CHECK(ReportJson(gameCrash, Analyze(gameCrash)).find("\"stack\": [\"0x140005000\"") != std::string::npos);  // JSON stacks stay plain

    std::printf("a crash capture survives saving and loading (file version 11: with the registers)\n");
    const std::filesystem::path file = std::filesystem::temp_directory_path() / L"dd_crash.ddsnap";
    CHECK(SaveSnapshot(s, file));
    Snapshot back;
    CHECK(LoadSnapshot(file, back));
    std::error_code ec;
    std::filesystem::remove(file, ec);
    CHECK(back.reason == CaptureReason::kCrash && back.crash.code == 0xC0000005 && back.crash.threadId == 30 &&
          back.crash.parameters.size() == 2 && back.crash.parameters[1] == 0x1d);
    CHECK(back.crash.registers.size() == 7 && back.crash.registers[1].className == L"BSTriShape" &&
          back.crash.registers[5].classOffset == 0x10 && !back.crash.registers[0].readable &&
          back.crash.registers[6].objectName == L"\"MT_Idle_MSG\"");
    CHECK(back.crash.instruction == std::vector<std::uint8_t>({ 0xF0, 0xFF, 0x40, 0x08 }));
    CHECK(back.crash.stackObjects.size() == 2 && back.crash.stackObjects[1].offset == 0x430 &&
          back.crash.stackObjects[1].objectName == L"[0x00109910] \"Salmon\"");
    CHECK(Analyze(back).kind == L"crash");
    CHECK(SaveSnapshot(gameCrash, file));
    Snapshot gameBack;
    CHECK(LoadSnapshot(file, gameBack));
    std::filesystem::remove(file, ec);
    CHECK(gameBack.gameFunctions.size() == 1 && gameBack.gameFunctions[kGame + 0x5000] == L"TESWaterSystem::AddWater+0x697");
}

// A .ddnames file for this test program itself (its own PE stamp), packed the way make_ddnames.py packs: the helper's
// loader must find it, unpack it and name offsets inside the functions it lists, and nothing outside them.
void GameNamesFile()
{
    std::printf("function names load only for the matching build, and name offsets inside the listed functions\n");
    const auto base = reinterpret_cast<std::uint64_t>(GetModuleHandleW(nullptr));
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + static_cast<std::uint64_t>(dos->e_lfanew));

    std::vector<std::uint8_t> raw;
    const auto put = [&raw](std::uint32_t v) { raw.insert(raw.end(), reinterpret_cast<std::uint8_t*>(&v), reinterpret_cast<std::uint8_t*>(&v) + 4); };
    put(0x1000); put(0x40); put(0);   // "First::Function"
    put(0x2000); put(0x10); put(16);  // "Second"
    const char nameText[] = "First::Function\0Second\0";
    raw.insert(raw.end(), nameText, nameText + sizeof(nameText) - 1);

    using WorkspaceSizeFn = LONG(WINAPI*)(USHORT, PULONG, PULONG);
    using CompressFn = LONG(WINAPI*)(USHORT, PUCHAR, ULONG, PUCHAR, ULONG, ULONG, PULONG, PVOID);
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    const auto    workspaceSize = reinterpret_cast<WorkspaceSizeFn>(GetProcAddress(ntdll, "RtlGetCompressionWorkSpaceSize"));
    const auto    compress = reinterpret_cast<CompressFn>(GetProcAddress(ntdll, "RtlCompressBuffer"));
    ULONG         bufferWorkspace = 0, fragmentWorkspace = 0;
    CHECK(workspaceSize && compress && workspaceSize(4 | 0x100, &bufferWorkspace, &fragmentWorkspace) >= 0);
    std::vector<std::uint8_t> workspace(bufferWorkspace + 1), packed(raw.size() + 4096);
    ULONG                     packedSize = 0;
    CHECK(compress(4 | 0x100, raw.data(), static_cast<ULONG>(raw.size()), packed.data(), static_cast<ULONG>(packed.size()), 4096,
                   &packedSize, workspace.data()) >= 0);

    const std::filesystem::path folder = std::filesystem::temp_directory_path() / L"dd_game_names";
    std::error_code             ec;
    std::filesystem::remove_all(folder, ec);
    std::filesystem::create_directories(folder);
    const auto write = [&](const wchar_t* fileName, std::uint32_t stamp) {
        const std::uint32_t header[8] = { 0x4E474444, 1, stamp, nt->OptionalHeader.SizeOfImage, 2, static_cast<std::uint32_t>(raw.size()),
                                          packedSize, 0 };
        FILE* f = _wfsopen((folder / fileName).c_str(), L"wb", _SH_DENYWR);
        CHECK(f != nullptr);
        if (f) {
            fwrite(header, sizeof(header), 1, f);
            fwrite(packed.data(), 1, packedSize, f);
            fclose(f);
        }
    };
    write(L"other-build.ddnames", nt->FileHeader.TimeDateStamp + 1);  // another build of the same size: never used
    GameNames other;
    CHECK(!other.Load(folder, GetCurrentProcess(), base) && !other.Loaded());

    write(L"this-build.ddnames", nt->FileHeader.TimeDateStamp);
    GameNames names;
    CHECK(names.Load(folder, GetCurrentProcess(), base) && names.Loaded());
    CHECK(names.Name(0x1000) == L"First::Function+0x0");
    CHECK(names.Name(0x1012) == L"First::Function+0x12");
    CHECK(names.Name(0x2005) == L"Second+0x5");
    CHECK(names.Name(0x1040).empty() && names.Name(0x0fff).empty() && names.Name(0x2010).empty());
    std::filesystem::remove_all(folder, ec);
}

void StarfieldSupport()
{
    std::printf("Starfield: GameLayout, TESForm/TESFile/TESObjectREFR resolution, BA2 v2/v3 validation, module classification, reports\n");

    // 1. Exact verified Starfield 1.16.236/1.16.244 GameLayout offsets
    const GameLayout sf = LayoutFor(Game::kStarfield);
    CHECK(sf.formFileArray == 0x18 && sf.formId == 0x28 && sf.formType == 0x2E &&
          sf.fileName == 0x38 && sf.refBase == 0x98 && sf.refCell == 0xB0 && sf.npcFace == 0);

    // 2. FormResolver with Starfield layout in this process (using real RTTI vtables from TESNPC / Character / TESForm)
    {
        struct SfTESFile
        {
            std::uint8_t pad[0x38]{};
            char         fileName[260]{};
        };
        SfTESFile master{};
        strcpy_s(master.fileName, "Starfield.esm");
        SfTESFile mod{};
        strcpy_s(mod.fileName, "ShipMod.esm");
        SfTESFile*   npcFiles[2] = { &master, &mod };
        SfTESFile*   refFiles[1] = { &mod };
        struct { SfTESFile** data; std::uint32_t size; std::uint32_t pad; } npcArr{ npcFiles, 2, 0 }, refArr{ refFiles, 1, 0 };

        TESNPC    protoNpc;
        TESForm   protoCell;
        Character protoRef;

        alignas(8) std::uint8_t sfNpc[0x38]{};
        alignas(8) std::uint8_t sfCell[0x38]{};
        alignas(8) std::uint8_t sfRef[0xC0]{};

        std::memcpy(sfNpc, &protoNpc, 8);
        const auto npcArrPtr = reinterpret_cast<std::uint64_t>(&npcArr);
        const std::uint32_t npcId = 0x01001234;
        std::memcpy(sfNpc + 0x18, &npcArrPtr, 8);
        std::memcpy(sfNpc + 0x28, &npcId, 4);
        sfNpc[0x2E] = 43;

        std::memcpy(sfCell, &protoCell, 8);
        const std::uint32_t cellId = 0x0000ABCD;
        std::memcpy(sfCell + 0x28, &cellId, 4);
        sfCell[0x2E] = 60;

        std::memcpy(sfRef, &protoRef, 8);
        const auto refArrPtr = reinterpret_cast<std::uint64_t>(&refArr);
        const std::uint32_t refId = 0x01005678;
        const auto npcPtr = reinterpret_cast<std::uint64_t>(sfNpc);
        const auto cellPtr = reinterpret_cast<std::uint64_t>(sfCell);
        std::memcpy(sfRef + 0x18, &refArrPtr, 8);
        std::memcpy(sfRef + 0x28, &refId, 4);
        sfRef[0x2E] = 62;
        std::memcpy(sfRef + 0x98, &npcPtr, 8);
        std::memcpy(sfRef + 0xB0, &cellPtr, 8);

        MODULEINFO info{};
        GetModuleInformation(GetCurrentProcess(), GetModuleHandleW(nullptr), &info, sizeof(info));
        Module exe = MakeModule(L"Starfield.exe", reinterpret_cast<std::uint64_t>(info.lpBaseOfDll), ModuleKind::kGame);
        exe.size = info.SizeOfImage;
        Snapshot     s;
        FormResolver resolver(GetCurrentProcess(), exe, Game::kStarfield);
        const int    refIdx = resolver.Resolve(reinterpret_cast<std::uint64_t>(sfRef), s);
        CHECK(refIdx >= 0);
        if (refIdx >= 0) {
            const FormInfo& r = s.forms[static_cast<std::size_t>(refIdx)];
            CHECK(r.formId == 0x01005678 && r.formType == 62 && r.className == L"Character");
            CHECK(r.files.size() == 1 && r.files[0] == L"ShipMod.esm");
            CHECK(r.baseForm >= 0 && s.forms[static_cast<std::size_t>(r.baseForm)].formId == 0x01001234 &&
                  s.forms[static_cast<std::size_t>(r.baseForm)].files.size() == 2 &&
                  s.forms[static_cast<std::size_t>(r.baseForm)].files[0] == L"Starfield.esm" &&
                  s.forms[static_cast<std::size_t>(r.baseForm)].files[1] == L"ShipMod.esm");
            CHECK(r.cell >= 0 && s.forms[static_cast<std::size_t>(r.cell)].formId == 0x0000ABCD);
        }
    }

    // 3. BA2 (BTDX) v2 GNRL and v3 DX10 truncation validation
    {
        const auto checkBytes = [](const std::vector<std::uint8_t>& bytes, const wchar_t* fileName) {
            const auto path = std::filesystem::temp_directory_path() / fileName;
            {
                std::ofstream out(path, std::ios::binary);
                out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
            }
            HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            BsaCheck r{};
            if (h != INVALID_HANDLE_VALUE) {
                r = CheckBsa(h, bytes.size());
                CloseHandle(h);
            }
            std::error_code ec;
            std::filesystem::remove(path, ec);
            return r;
        };
        auto putU16 = [](std::vector<std::uint8_t>& b, std::uint16_t v) {
            b.push_back(static_cast<std::uint8_t>(v));
            b.push_back(static_cast<std::uint8_t>(v >> 8));
        };
        auto putU32 = [](std::vector<std::uint8_t>& b, std::uint32_t v) {
            for (int i = 0; i < 4; ++i) b.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
        };
        auto putU64 = [&](std::vector<std::uint8_t>& b, std::uint64_t v) {
            putU32(b, static_cast<std::uint32_t>(v));
            putU32(b, static_cast<std::uint32_t>(v >> 32));
        };

        // BA2 v2 GNRL: 2 files, second file runs past end (but name table sits before the missing payload so name is read)
        std::vector<std::uint8_t> gnrl;
        const std::uint64_t       gnrlData = 32 + 2 * 36;
        const std::uint64_t       gnrlNames = gnrlData + 100;
        gnrl.insert(gnrl.end(), { 'B', 'T', 'D', 'X' });
        putU32(gnrl, 2);
        gnrl.insert(gnrl.end(), { 'G', 'N', 'R', 'L' });
        putU32(gnrl, 2);
        putU64(gnrl, gnrlNames);
        putU32(gnrl, 1); putU32(gnrl, 0);  // v2 extra 8 bytes
        // file 0: fits (offset=gnrlData, packed=50)
        putU32(gnrl, 0x1111); gnrl.insert(gnrl.end(), { 'n', 'i', 'f', 0 }); putU32(gnrl, 0x2222); putU32(gnrl, 0);
        putU64(gnrl, gnrlData); putU32(gnrl, 50); putU32(gnrl, 80); putU32(gnrl, 0xBAADF00Du);
        // file 1: past end (offset=gnrlData+50, packed=5000)
        putU32(gnrl, 0x3333); gnrl.insert(gnrl.end(), { 'n', 'i', 'f', 0 }); putU32(gnrl, 0x4444); putU32(gnrl, 0);
        putU64(gnrl, gnrlData + 50); putU32(gnrl, 5000); putU32(gnrl, 8000); putU32(gnrl, 0xBAADF00Du);
        gnrl.resize(static_cast<std::size_t>(gnrlNames), 0xAA);
        const char n0[] = "meshes\\a.nif", n1[] = "meshes\\ship\\hull.nif";
        putU16(gnrl, static_cast<std::uint16_t>(sizeof(n0) - 1)); gnrl.insert(gnrl.end(), n0, n0 + sizeof(n0) - 1);
        putU16(gnrl, static_cast<std::uint16_t>(sizeof(n1) - 1)); gnrl.insert(gnrl.end(), n1, n1 + sizeof(n1) - 1);
        const BsaCheck gCut = checkBytes(gnrl, L"dd_test_gnrl_cut.ba2");
        CHECK(gCut.valid && gCut.entries == 2 && gCut.pastEnd == 1 && gCut.firstPastEnd == L"meshes\\ship\\hull.nif");

        // Intact BA2 v2 GNRL
        gnrl.resize(static_cast<std::size_t>(gnrlData + 50 + 5000), 0xBB);
        const BsaCheck gOk = checkBytes(gnrl, L"dd_test_gnrl_ok.ba2");
        CHECK(gOk.valid && gOk.entries == 2 && gOk.pastEnd == 0);

        // BA2 v3 DX10: 1 texture with 2 chunks, second chunk runs past end
        std::vector<std::uint8_t> dx10;
        const std::uint64_t       dx10Data = 36 + 24 + 2 * 24;
        dx10.insert(dx10.end(), { 'B', 'T', 'D', 'X' });
        putU32(dx10, 3);
        dx10.insert(dx10.end(), { 'D', 'X', '1', '0' });
        putU32(dx10, 1);
        putU64(dx10, 0);
        putU32(dx10, 1); putU32(dx10, 0); putU32(dx10, 3);  // v3 extra 12 bytes
        // 24-byte texture header: numChunks = 2 at byte 13
        std::uint8_t texHdr[24]{};
        texHdr[13] = 2;
        dx10.insert(dx10.end(), texHdr, texHdr + 24);
        // chunk 0: fits
        putU64(dx10, dx10Data); putU32(dx10, 32); putU32(dx10, 64); putU16(dx10, 0); putU16(dx10, 0); putU32(dx10, 0xBAADF00Du);
        // chunk 1: past end
        putU64(dx10, dx10Data + 32); putU32(dx10, 4096); putU32(dx10, 8192); putU16(dx10, 1); putU16(dx10, 4); putU32(dx10, 0xBAADF00Du);
        dx10.resize(static_cast<std::size_t>(dx10Data + 64), 0xCC);
        const BsaCheck dCut = checkBytes(dx10, L"dd_test_dx10_cut.ba2");
        CHECK(dCut.valid && dCut.entries == 1 && dCut.pastEnd == 1);
        dx10.resize(static_cast<std::size_t>(dx10Data + 32 + 4096), 0xCC);
        const BsaCheck dOk = checkBytes(dx10, L"dd_test_dx10_ok.ba2");
        CHECK(dOk.valid && dOk.entries == 1 && dOk.pastEnd == 0);
    }

    // 4. Module classification for Starfield
    {
        const std::wstring game = L"C:\\Games\\Starfield";
        auto kind = [&](const wchar_t* name, const std::wstring& folder) {
            Module m;
            m.name = name;
            m.path = folder + L"\\" + name;
            m.base = 0x180000000;
            return ClassifyModule(m, game, 0x140000000);
        };
        CHECK(kind(L"sfse_1_16_236.dll", game) == ModuleKind::kScriptExtender);
        CHECK(kind(L"sfse_1_16_244.dll", game) == ModuleKind::kScriptExtender);
        CHECK(kind(L"sl.interposer.dll", game) == ModuleKind::kGameLibrary);
        CHECK(kind(L"nvngx_dlss.dll", game) == ModuleKind::kGameLibrary);
        CHECK(kind(L"libxess.dll", game) == ModuleKind::kGameLibrary);
        CHECK(kind(L"NRD.dll", game) == ModuleKind::kGameLibrary);
        CHECK(kind(L"SomeMod.dll", game + L"\\Data\\SFSE\\Plugins") == ModuleKind::kPlugin);
    }

    // 5. Starfield vanilla BA2 whitelist, SFSE message names, Trainwreck coexist, and Starfield report text
    {
        Snapshot s = BaseSnapshot();
        s.game = Game::kStarfield;
        s.exePath = L"C:\\Games\\Starfield\\Starfield.exe";
        s.modules[0] = MakeModule(L"Starfield.exe", kGame, ModuleKind::kGame);
        s.modules[7] = MakeModule(L"sfse_1_16_244.dll", kExtender, ModuleKind::kScriptExtender);
        s.threads.push_back(MakeThread(4, { kNtWait, kWaitSingle, kGame + 0x3000 }, 0));
        s.threads.push_back(MakeBusyThread(8, kGame, { kGame + 0x4000 }, kGame + 0x9000));
        for (const wchar_t* vanillaName : { L"Starfield - Textures01.ba2", L"ShatteredSpace - Main.ba2", L"SFBGS003 - Main.ba2",
                                            L"OldMars - Textures.ba2", L"Constellation - Textures.ba2",
                                            L"BlueprintShips-Starfield - Localization.ba2" }) {
            Snapshot one = s;
            FileRead r;
            r.threadId = 8;
            r.stream = std::wstring(L"Data\\") + vanillaName;
            r.realPath = std::wstring(L"C:\\Games\\Starfield\\Data\\") + vanillaName;
            r.fileSize = 10485760;
            r.archiveChecked = true;
            r.entries = 100;
            r.pastEnd = 2;
            one.fileReads = { r };
            const Verdict v = Analyze(one);
            CHECK(v.kind == L"archive_cut_short" && v.title == L"A game archive is cut short");
        }
        {
            Snapshot modArc = s;
            FileRead r;
            r.threadId = 8;
            r.stream = L"Data\\CoolShips - Main.ba2";
            r.realPath = L"C:\\Games\\Starfield\\Data\\CoolShips - Main.ba2";
            r.fileSize = 10485760;
            r.archiveChecked = true;
            r.entries = 50;
            r.pastEnd = 1;
            modArc.fileReads = { r };
            const Verdict v = Analyze(modArc);
            CHECK(v.kind == L"archive_cut_short" && v.title == L"A mod archive is cut short");
        }

        // SFSE message name ("PostDataLoad") in lock-left-held evidence + "Starfield" / "queued through SFSE" in ReportText
        Snapshot lockSnap = s;
        lockSnap.lockWatch = 3;
        LockHit hit;
        hit.waiterTid = 4;
        hit.lockAddress = kGame + 0x5E70000;
        hit.ownerTid = 99;
        hit.count = 1;
        hit.readWrite = true;
        hit.inGameData = true;
        hit.ownerAlive = false;
        lockSnap.locks = { hit };
        LockRecordInfo lr;
        lr.qpc = 150000000;
        lr.lockAddress = hit.lockAddress;
        lr.code = kCulprit + 0x100;
        lr.threadId = 99;
        lr.kind = LockRecordKind::kLeftByHandler;
        lr.messageType = 2;  // SFSE kPostDataLoad
        lockSnap.lockRecords = { lr };
        TaskInFlight task;
        task.threadId = 8;
        task.startQpc = 100000000;
        task.runAddress = kCulprit + 0x200;
        task.callerAddress = kCulprit + 0x300;
        lockSnap.tasks = { task };
        const Verdict lv = Analyze(lockSnap);
        const std::wstring report = ReportText(lockSnap, lv);
        CHECK(lv.kind == L"lock_left_held" && std::wstring(Top(lv, lockSnap)) == L"Culprit.dll");
        CHECK(report.find(L"Starfield freeze report") != std::wstring::npos);
        CHECK(report.find(L"PostDataLoad message") != std::wstring::npos);
        CHECK(report.find(L"queued through SFSE") != std::wstring::npos);
        CHECK(ReportJson(lockSnap, lv).find("\"game\": \"Starfield\"") != std::string::npos);

        // Trainwreck.dll coexist on Starfield crash
        Snapshot crashSnap = s;
        crashSnap.reason = CaptureReason::kCrash;
        crashSnap.modules.push_back(MakeModule(L"Trainwreck.dll", 0x1B0000000, ModuleKind::kPlugin));
        crashSnap.crash.source = static_cast<std::uint32_t>(CrashSource::kUnhandled);
        crashSnap.crash.threadId = 4;
        crashSnap.crash.code = 0xC0000005;
        crashSnap.crash.address = kCulprit + 0x400;
        crashSnap.threads = { MakeThread(4, { kCulprit + 0x400, kGame + 0x2000 }, 0) };
        const Verdict cv = Analyze(crashSnap);
        bool sawTrainwreck = false;
        for (const auto& line : cv.evidence)
            sawTrainwreck |= line.find(L"Trainwreck.dll is loaded too and writes its own crash log") != std::wstring::npos;
        CHECK(cv.kind == L"crash" && sawTrainwreck);
    }
}

void StarfieldConfirmedReports()
{
    std::printf("Starfield confirmed fixed crash & freeze reports\n");

    auto makeStarfield = [](std::uint32_t runtime = 0x01100EC0) {
        Snapshot s = BaseSnapshot();
        s.game = Game::kStarfield;
        s.runtimeVersion = runtime;  // 1.16.236 by default; 0x01100F40 = 1.16.244
        s.exePath = L"C:\\Games\\Starfield\\Starfield.exe";
        s.modules = {
            MakeModule(L"Starfield.exe", kGame, ModuleKind::kGame),
            MakeModule(L"ntdll.dll", kNtdll, ModuleKind::kSystem),
            MakeModule(L"KERNELBASE.dll", kKernelBase, ModuleKind::kSystem),
            MakeModule(L"user32.dll", kUser32, ModuleKind::kSystem),
            MakeModule(L"nvwgf2umx.dll", kDriver, ModuleKind::kGraphics),
            MakeModule(L"Culprit.dll", kCulprit, ModuleKind::kPlugin),
            MakeModule(L"Decoy.dll", kDecoy, ModuleKind::kPlugin),
            MakeModule(L"sfse_1_16_236.dll", kExtender, ModuleKind::kScriptExtender),
        };
        s.modules[0].size = 0x9000000;
        s.symbols[kNtdll + 0xA014] = L"ntdll.dll!ZwWaitForAlertByThreadId+0x14";
        s.symbols[kKernelBase + 0xB000] = L"KERNELBASE.dll!WaitOnAddress+0x38";
        return s;
    };

    // 1. Starfield Creation Engine 2 lock bitfields (BSReadWriteLock & BSSpinLock)
    {
        std::uint32_t owner = 0, count = 0;
        bool          rw = false;
        // Write-held BSReadWriteLock: owner=44, write count=2 (2 << 22 = 0x00800000), 1 waiting writer (0x1000)
        const std::uint64_t rwWrite = (static_cast<std::uint64_t>(0x00801000u) << 32) | 44u;
        CHECK(DecodeLockFor(Game::kStarfield, rwWrite, owner, count, rw) && rw && owner == 44u && count == 2u);
        CHECK(LooksLikeReadWriteLockFor(Game::kStarfield, rwWrite));
        // Read-held BSReadWriteLock: owner=0, 3 readers
        const std::uint64_t rwRead = (static_cast<std::uint64_t>(3u) << 32) | 0u;
        CHECK(!DecodeLockFor(Game::kStarfield, rwRead, owner, count, rw));
        CHECK(LooksLikeReadWriteLockFor(Game::kStarfield, rwRead));
        // Held BSSpinLock: owner=68, bit 16 set + 2 nested locks (0x00050000) + 1 waiter (1)
        const std::uint64_t spinHeld = (static_cast<std::uint64_t>(0x00050001u) << 32) | 68u;
        CHECK(DecodeLockFor(Game::kStarfield, spinHeld, owner, count, rw) && !rw && owner == 68u && count == 3u);
        // Float garbage from overwritten/freed memory is rejected
        const std::uint64_t garbage = (static_cast<std::uint64_t>(0x3d7cd000u) << 32) | 0x3f691c40u;
        CHECK(!LooksLikeReadWriteLockFor(Game::kStarfield, garbage));
        CHECK(!DecodeLockFor(Game::kStarfield, garbage, owner, count, rw));
    }

    // 2. Expanded Starfield 1.16.236 & 1.16.244 GameLabels + Module classifications + Runtime record patchers
    {
        CHECK(std::wstring(GameLabelAt(Game::kStarfield, 0x01100EC0, 0x593080)) == kDataLoader);
        CHECK(std::wstring(GameLabelAt(Game::kStarfield, 0x01100F40, 0x5924E0)) == kDataLoader);
        CHECK(std::wstring(GameLabelAt(Game::kStarfield, 0x01100EC0, 0x28D735A)) == kJobThread);
        CHECK(std::wstring(GameLabelAt(Game::kStarfield, 0x01100F40, 0x28D2FAA)) == kJobThread);
        CHECK(std::wstring(GameLabelAt(Game::kStarfield, 0x01100EC0, 0x27E2260)) == kArchiveRefill);
        CHECK(std::wstring(GameLabelAt(Game::kStarfield, 0x01100F40, 0x27DFB90)) == kArchiveRefill);
        CHECK(std::wstring(GameLabelAt(Game::kStarfield, 0x01100EC0, 0x27DFA20)) == L"archive index (BA2)");
        CHECK(std::wstring(GameLabelAt(Game::kStarfield, 0x01100EC0, 0x2491030)) == L"texture streaming (BA2)");
        CHECK(std::wstring(GameLabelAt(Game::kStarfield, 0x01100EC0, 0x2B6970)) == L"pointer handle lookup");
        CHECK(std::wstring(GameLabelAt(Game::kStarfield, 0x01100EC0, 0x2CD8A00)) == L"audio (Wwise)");
        CHECK(std::wstring(GameLabelAt(Game::kStarfield, 0x01100EC0, 0x1B2CEB0)) == L"physics (Havok)");

        const std::wstring game = L"C:\\Games\\Starfield\\";
        auto classify = [&](const wchar_t* name, const std::wstring& dir) {
            Module m;
            m.name = name;
            m.path = dir + L"\\" + name;
            m.base = 0x180000000;
            return ClassifyModule(m, game, 0x140000000);
        };
        CHECK(classify(L"MpOav.dll", L"C:\\ProgramData\\Microsoft\\Windows Defender\\Platform\\4.18") == ModuleKind::kSystem);
        CHECK(classify(L"NvTelemetryAPI64.dll", L"C:\\Program Files\\NVIDIA Corporation\\NvTelemetry") == ModuleKind::kGraphics);
        CHECK(classify(L"_nvngx.dll", L"C:\\Windows\\System32") == ModuleKind::kGraphics);
        CHECK(classify(L"nvgpucomp64.dll", L"C:\\Windows\\System32") == ModuleKind::kGraphics);
        CHECK(classify(L"amdxcffx64.dll", L"C:\\Windows\\System32") == ModuleKind::kGraphics);
        CHECK(classify(L"OptiScaler.dll", game) == ModuleKind::kGraphicsInjector);
        CHECK(classify(L"dlssg_to_fsr3_amd_is_better.dll", game) == ModuleKind::kGraphicsInjector);
        CHECK(classify(L"SpecialK64.dll", game) == ModuleKind::kGraphicsInjector);
        CHECK(classify(L"OverwolfOverlay64.dll", L"C:\\Program Files\\Overwolf") == ModuleKind::kOverlay);
        CHECK(classify(L"ffx_fsr3_x64.dll", game) == ModuleKind::kGameLibrary);
        CHECK(classify(L"amd_ags_x64.dll", game) == ModuleKind::kGameLibrary);
        CHECK(IsRuntimeRecordPatcher(L"BaseObjectSwapperSF.dll"));
        CHECK(IsRuntimeRecordPatcher(L"RealTimeFormPatcher.dll"));
    }

    // 3. Real crash 2026-07-31-22-55-50.log: DLSS Frame Generation (sl.dlss_g.dll -> nvngx_dlssg.dll -> D3D12Core.dll)
    {
        Snapshot s = makeStarfield();
        s.reason = CaptureReason::kCrash;
        const std::uint64_t kD3d12 = 0x7FF840000000, kDlssg = 0x7FF850000000, kNvngx = 0x7FF860000000, kSlCommon = 0x7FF870000000,
                            kSlDlssg = 0x7FF880000000;
        s.modules.push_back(MakeModule(L"D3D12Core.dll", kD3d12, ModuleKind::kGraphics));
        s.modules.push_back(MakeModule(L"nvngx_dlssg.dll", kDlssg, ModuleKind::kGameLibrary));
        s.modules.push_back(MakeModule(L"_nvngx.dll", kNvngx, ModuleKind::kGraphics));
        s.modules.push_back(MakeModule(L"sl.common.dll", kSlCommon, ModuleKind::kGameLibrary));
        s.modules.push_back(MakeModule(L"sl.dlss_g.dll", kSlDlssg, ModuleKind::kGameLibrary));
        s.crash.source = static_cast<std::uint32_t>(CrashSource::kUnhandled);
        s.crash.threadId = 20;
        s.crash.code = 0xC0000005;
        s.crash.address = kD3d12 + 0x23BFD0;
        s.crash.parameters = { 0, 0xFC600078F31E7ull };
        s.threads = { MakeThread(20, { kD3d12 + 0x23BFD0, kDlssg + 0x96FB3, kNvngx + 0x64F2A, kSlCommon + 0x5A5A0, kSlDlssg + 0x17796 }, 0) };
        const Verdict v = Analyze(s);
        CHECK(v.kind == L"crash" && v.suspects.empty());
        CHECK(v.summary.find(L"DLSS Frame Generation") != std::wstring::npos);
        bool hasFgAdvice = false, hasPipelineAdvice = false, hasEnb = false;
        for (const auto& a : v.advice) {
            hasFgAdvice |= a.find(L"Turn off DLSS Frame Generation") != std::wstring::npos;
            hasPipelineAdvice |= a.find(L"Pipeline.cache") != std::wstring::npos;
            hasEnb |= a.find(L"ENB") != std::wstring::npos;
        }
        CHECK(hasFgAdvice && hasPipelineAdvice && !hasEnb);
    }

    // 4. Real crash 2026-08-02-01-22-10.log (Starfield 1.16.244): nvwgf2umx.dll + sl.interposer.dll + nvlddmkm 153
    {
        Snapshot s = makeStarfield(0x01100F40);
        s.reason = CaptureReason::kCrash;
        const std::uint64_t kSlInterposer = 0x7FF850000000;
        s.modules.push_back(MakeModule(L"sl.interposer.dll", kSlInterposer, ModuleKind::kGameLibrary));
        s.gpuEvents.push_back({ L"01:22:09", L"nvlddmkm", 153, 2, 1.0, L"The description for Event ID 153" });
        s.crash.source = static_cast<std::uint32_t>(CrashSource::kUnhandled);
        s.crash.threadId = 24;
        s.crash.code = 0xC0000005;
        s.crash.address = kDriver + 0x6C0823;
        s.crash.parameters = { 0, 0x2B8A };
        s.threads = { MakeThread(24, { kDriver + 0x6C0823, kSlInterposer + 0x1FE11, kGame + 0x29D14B8 }, 0) };
        const Verdict v = Analyze(s);
        CHECK(v.kind == L"crash" && v.suspects.empty());
        CHECK(v.summary.find(L"Streamline") != std::wstring::npos);
        bool hasDriverAdvice = false;
        for (const auto& a : v.advice)
            hasDriverAdvice |= a.find(L"Pipeline.cache") != std::wstring::npos;
        CHECK(hasDriverAdvice);
    }

    // 5. Real crash rPZPNJDT.txt: invalid function pointer jump (0xEE39) from Starfield.exe+0xE47968 (evaluate a condition)
    {
        Snapshot s = makeStarfield();
        s.reason = CaptureReason::kCrash;
        s.crash.source = static_cast<std::uint32_t>(CrashSource::kUnhandled);
        s.crash.threadId = 32;
        s.crash.code = 0xC0000005;
        s.crash.address = 0xEE39;
        s.crash.parameters = { 8, 0xEE39 };
        FormInfo cond;
        cond.formId = 0x0C00B6CA;
        cond.className = L"BGSConditionForm";
        cond.files = { L"darkstar.esm" };
        s.forms.push_back(cond);
        ThreadData t = MakeThread(32, { 0xEE39, kGame + 0xE47968, kGame + 0x28D735A }, 0);
        t.forms.push_back({ 0, 40, 0x10 });
        s.threads = { t };
        const Verdict v = Analyze(s);
        CHECK(v.kind == L"crash" && v.suspects.empty());
        CHECK(v.summary.find(L"invalid function pointer") != std::wstring::npos);
        CHECK(v.summary.find(L"evaluate a condition") != std::wstring::npos);
        CHECK(!v.records.empty() && s.forms[static_cast<std::size_t>(v.records.front().form)].formId == 0x0C00B6CA);
        bool hasSf1Edit = false;
        for (const auto& a : v.advice)
            hasSf1Edit |= a.find(L"SF1Edit") != std::wstring::npos;
        CHECK(hasSf1Edit);
    }

    // 6. Real crash 2026-05-19-01-15-27.log: null call (0x0) from Starfield.exe called by CellOffsetGeneratorSF.dll
    {
        Snapshot s = makeStarfield();
        s.reason = CaptureReason::kCrash;
        s.modules.push_back(MakeModule(L"CellOffsetGeneratorSF.dll", 0x1B0000000, ModuleKind::kPlugin));
        s.crash.source = static_cast<std::uint32_t>(CrashSource::kUnhandled);
        s.crash.threadId = 40;
        s.crash.code = 0xC0000005;
        s.crash.address = 0;
        s.crash.parameters = { 8, 0 };
        s.threads = { MakeThread(40, { 0, kGame + 0xBC1CCC, kGame + 0xBB8635, 0x1B001136Full }, 0) };
        const Verdict v = Analyze(s);
        CHECK(v.kind == L"crash" && std::wstring(Top(v, s)) == L"CellOffsetGeneratorSF.dll");
        CHECK(v.summary.find(L"invalid function pointer") != std::wstring::npos);
    }

    // 7. Starfield subsystem crashes: BA2 256-limit, Pointer Handle, DirectStorage, Bink, Wwise, Havok, AMD FSR3
    {
        // BA2 Archive2::Index overflow
        Snapshot ba2 = makeStarfield();
        ba2.reason = CaptureReason::kCrash;
        ba2.crash.source = static_cast<std::uint32_t>(CrashSource::kUnhandled);
        ba2.crash.threadId = 4;
        ba2.crash.code = 0xC0000005;
        ba2.crash.address = kGame + 0x27DFA40;
        ba2.threads = { MakeThread(4, { kGame + 0x27DFA40 }, 0) };
        const Verdict vBa2 = Analyze(ba2);
        bool hasBa2Hint = false;
        for (const auto& a : vBa2.advice)
            hasBa2Hint |= a.find(L"255 .ba2 archives") != std::wstring::npos;
        CHECK(vBa2.kind == L"crash" && hasBa2Hint);

        // Pointer handle lookup
        Snapshot ph = makeStarfield();
        ph.reason = CaptureReason::kCrash;
        ph.crash.source = static_cast<std::uint32_t>(CrashSource::kUnhandled);
        ph.crash.threadId = 4;
        ph.crash.code = 0xC0000005;
        ph.crash.address = kGame + 0x2B6980;
        ph.threads = { MakeThread(4, { kGame + 0x2B6980 }, 0) };
        const Verdict vPh = Analyze(ph);
        bool hasPhHint = false;
        for (const auto& a : vPh.advice)
            hasPhHint |= a.find(L"2,097,151") != std::wstring::npos;
        CHECK(vPh.kind == L"crash" && hasPhHint);

        // DirectStorage crash
        Snapshot ds = makeStarfield();
        ds.reason = CaptureReason::kCrash;
        ds.modules.push_back(MakeModule(L"dstorage.dll", 0x7FF850000000, ModuleKind::kGameLibrary));
        ds.crash.source = static_cast<std::uint32_t>(CrashSource::kUnhandled);
        ds.crash.threadId = 4;
        ds.crash.code = 0xC0000005;
        ds.crash.address = 0x7FF850001234ull;
        ds.threads = { MakeThread(4, { 0x7FF850001234ull, kGame + 0x27E2260 }, 0) };
        const Verdict vDs = Analyze(ds);
        CHECK(vDs.kind == L"crash" && vDs.summary.find(L"DirectStorage") != std::wstring::npos);

        // Bink video crash
        Snapshot bk = makeStarfield();
        bk.reason = CaptureReason::kCrash;
        bk.modules.push_back(MakeModule(L"bink2w64.dll", 0x7FF850000000, ModuleKind::kGameLibrary));
        bk.crash.source = static_cast<std::uint32_t>(CrashSource::kUnhandled);
        bk.crash.threadId = 4;
        bk.crash.code = 0xC0000005;
        bk.crash.address = 0x7FF850004321ull;
        bk.threads = { MakeThread(4, { 0x7FF850004321ull }, 0) };
        const Verdict vBk = Analyze(bk);
        CHECK(vBk.kind == L"crash" && vBk.summary.find(L"Bink video") != std::wstring::npos);

        // Wwise audio & Havok physics
        Snapshot ww = makeStarfield();
        ww.reason = CaptureReason::kCrash;
        ww.crash.source = static_cast<std::uint32_t>(CrashSource::kUnhandled);
        ww.crash.threadId = 4;
        ww.crash.code = 0xC0000005;
        ww.crash.address = kGame + 0x2CD8A10;
        ww.threads = { MakeThread(4, { kGame + 0x2CD8A10 }, 0) };
        const Verdict vWw = Analyze(ww);
        bool hasWwHint = false;
        for (const auto& a : vWw.advice)
            hasWwHint |= a.find(L"Wwise") != std::wstring::npos;
        CHECK(hasWwHint);

        Snapshot hk = makeStarfield();
        hk.reason = CaptureReason::kCrash;
        hk.crash.source = static_cast<std::uint32_t>(CrashSource::kUnhandled);
        hk.crash.threadId = 4;
        hk.crash.code = 0xC0000005;
        hk.crash.address = kGame + 0x1B2CEB0;
        hk.threads = { MakeThread(4, { kGame + 0x1B2CEB0 }, 0) };
        const Verdict vHk = Analyze(hk);
        bool hasHkHint = false;
        for (const auto& a : vHk.advice)
            hasHkHint |= a.find(L"Havok") != std::wstring::npos;
        CHECK(hasHkHint);

        // AMD FSR3 crash
        Snapshot fsr = makeStarfield();
        fsr.reason = CaptureReason::kCrash;
        fsr.modules.push_back(MakeModule(L"ffx_fsr3_x64.dll", 0x7FF850000000, ModuleKind::kGameLibrary));
        fsr.crash.source = static_cast<std::uint32_t>(CrashSource::kUnhandled);
        fsr.crash.threadId = 4;
        fsr.crash.code = 0xC0000005;
        fsr.crash.address = 0x7FF850002222ull;
        fsr.threads = { MakeThread(4, { 0x7FF850002222ull }, 0) };
        const Verdict vFsr = Analyze(fsr);
        CHECK(vFsr.summary.find(L"AMD FidelityFX / FSR") != std::wstring::npos);
    }

    // 8. Starfield crash logger coexistence: Trainwreck.dll & StarfieldEngineFixes.dll do not see WER fast fails
    {
        Snapshot s = makeStarfield();
        s.reason = CaptureReason::kCrash;
        s.modules.push_back(MakeModule(L"Trainwreck.dll", 0x1B0000000, ModuleKind::kPlugin));
        s.modules.push_back(MakeModule(L"StarfieldEngineFixes.dll", 0x1C0000000, ModuleKind::kPlugin));
        s.crash.source = static_cast<std::uint32_t>(CrashSource::kWer);
        s.crash.threadId = 4;
        s.crash.code = 0xC0000409;
        s.crash.parameters = { 5 };
        s.crash.address = kCulprit + 0x100;
        s.threads = { MakeThread(4, { kCulprit + 0x100 }, 0) };
        const Verdict v = Analyze(s);
        bool twNo = false, sefNo = false;
        for (const auto& line : v.evidence) {
            twNo |= line.find(L"Trainwreck.dll is loaded too but never sees") != std::wstring::npos;
            sefNo |= line.find(L"StarfieldEngineFixes.dll is loaded too but never sees") != std::wstring::npos;
        }
        CHECK(twNo && sefNo);
    }

    // 9. Starfield CE2 LockFromRecords via WaitOnAddress (kAlert) with CE2 write-lock bits (0x00400000)
    {
        Snapshot s = makeStarfield();
        s.lockWatch = 3;
        s.threads = { MakeThread(4, { kNtdll + 0xA014, kKernelBase + 0xB000, kGame + 0x22CEA50 }, 0) };
        LockRecordInfo lr;
        lr.qpc = 150000000;
        lr.lockAddress = kGame + 0x5E70000;
        lr.code = kCulprit + 0x100;
        lr.threadId = 88;
        lr.kind = LockRecordKind::kLeftByHandler;
        lr.messageType = 2;  // SFSE PostDataLoad
        lr.current = (static_cast<std::uint64_t>(0x00400000u) << 32) | 88u;
        s.lockRecords = { lr };
        const Verdict v = Analyze(s);
        CHECK(v.kind == L"lock_left_held" && std::wstring(Top(v, s)) == L"Culprit.dll");
    }

    // 10. Starfield D3D12 shader compile (nvgpucomp64.dll busy vs idle decoy) & Streamline GPU wait
    {
        Snapshot busyShader = makeStarfield();
        busyShader.modules.push_back(MakeModule(L"nvgpucomp64.dll", 0x7FF850000000, ModuleKind::kGraphics));
        busyShader.threads = {
            MakeThread(4, { kNtdll + 0xA014, kKernelBase + 0xB000, kGame + 0x3000 }, 0),
            MakeBusyThread(8, 0x7FF850000000, { kGame + 0x4000 }, kGame + 0x9000),
        };
        const Verdict vs = Analyze(busyShader);
        CHECK(vs.kind == L"shader_compile" && vs.summary.find(L"DirectX 12") != std::wstring::npos);
        bool hasPipeline = false, hasEnb = false;
        for (const auto& a : vs.advice) {
            hasPipeline |= a.find(L"Pipeline.cache") != std::wstring::npos;
            hasEnb |= a.find(L"ENB") != std::wstring::npos;
        }
        CHECK(hasPipeline && !hasEnb);

        // Idle nvgpucomp64.dll thread must NOT false-trigger shader_compile
        Snapshot idleShader = makeStarfield();
        idleShader.modules.push_back(MakeModule(L"nvgpucomp64.dll", 0x7FF850000000, ModuleKind::kGraphics));
        idleShader.threads = {
            MakeThread(4, { kNtdll + 0xA014, kKernelBase + 0xB000, kGame + 0x3000 }, 0),
            MakeThread(8, { kNtWait, kWaitSingle, 0x7FF850001000ull }, 0, 0x7FF850000100ull),
        };
        CHECK(Analyze(idleShader).kind != L"shader_compile");

        // Main thread waiting in sl.dlss_g.dll counts as gpu_wait (with no ENB advice)
        Snapshot slWait = makeStarfield();
        slWait.modules.push_back(MakeModule(L"sl.dlss_g.dll", 0x7FF850000000, ModuleKind::kGameLibrary));
        slWait.threads = { MakeThread(4, { kNtWait, kWaitSingle, 0x7FF850001000ull, kGame + 0x3000 }, 0) };
        const Verdict vSl = Analyze(slWait);
        CHECK(vSl.kind == L"gpu_wait" && vSl.suspects.empty());
    }

    // 11. Starfield StartupDataLoad & EndlessLoading (ContentCatalog.txt advice)
    {
        Snapshot start = makeStarfield();
        start.reason = CaptureReason::kStartup;
        start.heartbeatQpc = 0;
        FormInfo rec;
        rec.formId = 0x05000800;
        rec.className = L"TESObjectCELL";
        rec.files = { L"Starfield.esm", L"BrokenPatch.esm" };
        start.forms.push_back(rec);
        start.threads = { MakeThread(4, { kUserWait, kGame + 0x1000 }, 0) };
        ThreadData loader = MakeBusyThread(8, kGame, { kGame + 0x593090, kDecoy + 0x100 }, kGame + 0x9000);
        loader.forms.push_back({ 0, 40, 0x10 });
        start.threads.push_back(loader);
        const Verdict vStart = Analyze(start);
        CHECK(vStart.kind == L"startup_data_load" && vStart.suspects.empty());
        CHECK(!vStart.records.empty());
        CHECK(vStart.summary.find(L"BrokenPatch.esm") != std::wstring::npos);

        Snapshot load = makeStarfield();
        load.reason = CaptureReason::kEndlessLoading;
        load.loadingScreenSeconds = 95;
        load.threads = { MakeBusyThread(4, kGame, { kGame + 0x2000 }) };
        const Verdict vLoad = Analyze(load);
        bool hasCatalog = false;
        for (const auto& a : vLoad.advice)
            hasCatalog |= a.find(L"ContentCatalog.txt") != std::wstring::npos;
        CHECK(vLoad.kind == L"endless_loading" && hasCatalog);
    }
}

// --- Fallout 4 confirmed crash & freeze reports + cross-game crash-logger coexistence ---
void Fallout4ConfirmedReports()
{
    std::printf("Fallout 4 confirmed crash & freeze reports + crash-logger coexistence\n");

    const auto makeFo4 = [](std::uint32_t runtime = 0x010B0F00u) {
        Snapshot s = BaseSnapshot();
        s.game = Game::kFallout4;
        s.runtimeVersion = runtime;
        s.exePath = L"C:\\Games\\Fallout 4\\Fallout4.exe";
        s.modules[0].name = L"Fallout4.exe";
        s.modules[0].path = s.exePath;
        s.modules[0].size = 0x6000000;
        return s;
    };

    const auto topSuspect = [](const Snapshot& s, const Verdict& v) -> std::wstring {
        return v.suspects.empty() ? L"" : s.modules[static_cast<std::size_t>(v.suspects.front().module)].name;
    };

    // 1. Fallout 4 1.10.163 & 1.11.240 lock labels + module classification + runtime patchers
    {
        CHECK(std::wstring(GameLabelAt(Game::kFallout4, 0x010A0A30u, 0x1B10940)) == L"wait to take a game read/write lock for reading");
        CHECK(std::wstring(GameLabelAt(Game::kFallout4, 0x010A0A30u, 0x1B109C0)) == L"wait to take a game read/write lock for writing");
        CHECK(std::wstring(GameLabelAt(Game::kFallout4, 0x010B0F00u, 0x1659410)) == L"wait to take a game read/write lock for reading");
        CHECK(std::wstring(GameLabelAt(Game::kFallout4, 0x010B0F00u, 0x1659490)) == L"wait to take a game read/write lock for writing");

        const std::wstring game = L"C:\\Games\\Fallout 4\\";
        auto classify = [&](const wchar_t* name, const std::wstring& dir) {
            Module m;
            m.name = name;
            m.path = dir + L"\\" + name;
            m.base = 0x180000000;
            return ClassifyModule(m, game, 0x140000000);
        };
        CHECK(classify(L"flexRelease_x64.dll", game) == ModuleKind::kGameLibrary);
        CHECK(classify(L"flexExtRelease_x64.dll", game) == ModuleKind::kGameLibrary);
        CHECK(classify(L"cudart64_75.dll", game) == ModuleKind::kGameLibrary);
        CHECK(classify(L"d3d11.dll", game) == ModuleKind::kGraphicsInjector);
        CHECK(IsRuntimeRecordPatcher(L"RobCo_Patcher.dll"));
        CHECK(IsRuntimeRecordPatcher(L"SpellPerkItemDistributorF4.dll"));
        CHECK(IsRuntimeRecordPatcher(L"BaseObjectSwapperF4.dll"));
    }

    // 2. NVIDIA Weapon Debris (flexRelease_x64.dll) crash on Fallout 4
    {
        Snapshot s = makeFo4();
        s.reason = CaptureReason::kCrash;
        const std::uint64_t kFlex = 0x7FF840000000ull, kBuffout = 0x7FF850000000ull;
        s.modules.push_back(MakeModule(L"flexRelease_x64.dll", kFlex, ModuleKind::kGameLibrary));
        s.modules.push_back(MakeModule(L"Buffout4.dll", kBuffout, ModuleKind::kPlugin));
        s.crash.source = static_cast<std::uint32_t>(CrashSource::kUnhandled);
        s.crash.threadId = 4;
        s.crash.code = 0xC0000005u;
        s.crash.address = kFlex + 0x12340;
        s.crash.parameters = { 0, 0x18 };
        s.threads = { MakeThread(4, { kFlex + 0x12340, kGame + 0x1D6C900 }, 0) };
        const Verdict v = Analyze(s);
        CHECK(v.kind == L"crash" && v.suspects.empty());
        CHECK(v.summary.find(L"Weapon Debris") != std::wstring::npos);
        CHECK(std::any_of(v.advice.begin(), v.advice.end(),
                          [](const std::wstring& a) { return a.find(L"Weapon Debris Crash Fix") != std::wstring::npos; }));
        CHECK(std::any_of(v.evidence.begin(), v.evidence.end(),
                          [](const std::wstring& e) {
                              return e.find(L"Buffout4.dll") != std::wstring::npos &&
                                     e.find(L"writes its own crash log") != std::wstring::npos;
                          }));
    }

    // 3. Fallout 4 F4SE plugin crash (F4FS.dll) with Buffout4_NG.dll coexistence
    {
        Snapshot s = makeFo4();
        s.reason = CaptureReason::kCrash;
        const std::uint64_t kF4fs = 0x7FFB5D290000ull, kBuffoutNg = 0x7FFB60000000ull;
        s.modules.push_back(MakeModule(L"F4FS.dll", kF4fs, ModuleKind::kPlugin));
        s.modules.push_back(MakeModule(L"Buffout4_NG.dll", kBuffoutNg, ModuleKind::kPlugin));
        s.crash.source = static_cast<std::uint32_t>(CrashSource::kUnhandled);
        s.crash.threadId = 4;
        s.crash.code = 0xC0000005u;
        s.crash.address = kF4fs + 0x4C7B91;
        s.crash.parameters = { 0, 0x210 };
        s.threads = { MakeThread(4, { kF4fs + 0x4C7B91, kGame + 0xC33300 }, 0) };
        const Verdict v = Analyze(s);
        CHECK(v.kind == L"crash" && topSuspect(s, v) == L"F4FS.dll" && v.suspects[0].confidence == Confidence::kMedium);
        CHECK(std::any_of(v.evidence.begin(), v.evidence.end(),
                          [](const std::wstring& e) { return e.find(L"Buffout4_NG.dll") != std::wstring::npos; }));
    }

    // 4. Fallout 4 Precombine crash (BSMultiStreamInstanceTriShape + TESObjectCELL) with AddictolCrashLogger.dll
    {
        Snapshot s = makeFo4();
        s.reason = CaptureReason::kCrash;
        s.modules.push_back(MakeModule(L"AddictolCrashLogger.dll", 0x7FFB61000000ull, ModuleKind::kPlugin));
        s.crash.source = static_cast<std::uint32_t>(CrashSource::kUnhandled);
        s.crash.threadId = 8;
        s.crash.code = 0xC0000005u;
        s.crash.address = kGame + 0x17D7BBC;
        s.crash.parameters = { 0, 0x3F };
        RegisterValue r;
        r.name = L"R12";
        r.value = 0x200001000ull;
        r.className = L"BSMultiStreamInstanceTriShape";
        r.objectName = L"\"DriedGrassLongObj02:0\"";
        s.crash.registers.push_back(r);
        FormInfo cell;
        cell.formId = 0x0000E05Cu;
        cell.className = L"TESObjectCELL";
        cell.files = { L"Fallout4.esm", L"BrokenPrecombineMod.esp" };
        s.forms.push_back(cell);
        ThreadData worker = MakeThread(8, { kGame + 0x17D7BBC, kGame + 0x1687CF0 }, 0);
        worker.forms.push_back({ 0, 20, 0x50 });
        s.threads = { MakeThread(4, { kGame + 0xC31500 }, 0), worker };
        const Verdict v = Analyze(s);
        CHECK(v.kind == L"crash" && v.suspects.empty());
        CHECK(!v.records.empty());
        CHECK(std::any_of(v.advice.begin(), v.advice.end(),
                          [](const std::wstring& a) { return a.find(L"Previsibines Repair Pack") != std::wstring::npos; }));
        CHECK(std::any_of(v.advice.begin(), v.advice.end(),
                          [](const std::wstring& a) { return a.find(L"FO4Edit") != std::wstring::npos; }));
        CHECK(std::any_of(v.evidence.begin(), v.evidence.end(),
                          [](const std::wstring& e) { return e.find(L"AddictolCrashLogger.dll") != std::wstring::npos; }));
    }

    // 5. Fallout 4 Buffout4.dll & Starfield Trainwreck.dll / StarfieldEngineFixes.dll thread dump deadlock
    const struct
    {
        Game           game;
        std::uint32_t  runtime;
        const wchar_t* logger;
    } kLoggerDumps[] = {
        { Game::kFallout4, 0x010B0F00u, L"Buffout4.dll" },
        { Game::kStarfield, 0x01100EC0u, L"Trainwreck.dll" },
        { Game::kStarfield, 0x01100EC0u, L"StarfieldEngineFixes.dll" },
    };
    for (const auto& c : kLoggerDumps) {
        Snapshot s = BaseSnapshot();
        s.game = c.game;
        s.runtimeVersion = c.runtime;
        const std::uint64_t kLogger = 0x7FF870000000ull;
        s.modules.push_back(MakeModule(c.logger, kLogger, ModuleKind::kPlugin));
        ThreadData main = MakeThread(4, { kGame + 0x1000 }, 0);
        main.state = 5;       // Waiting
        main.waitReason = 5;  // Suspended
        ThreadData dumper = MakeThread(8, { kUserWait, kLogger + 0x12340 }, 0);
        s.threads = { main, dumper };
        const Verdict v = Analyze(s);
        CHECK(v.kind == L"crash_logger_thread_dump");
        CHECK(topSuspect(s, v) == c.logger && v.suspects[0].confidence == Confidence::kHigh);
    }

    // 6. WER fast-fail with Buffout4_NG.dll: clearly states Buffout4_NG never sees WER fast fails
    {
        Snapshot s = makeFo4();
        s.reason = CaptureReason::kCrash;
        const std::uint64_t kBuffoutNg = 0x7FFB60000000ull, kBad = 0x7FFB70000000ull;
        s.modules.push_back(MakeModule(L"Buffout4_NG.dll", kBuffoutNg, ModuleKind::kPlugin));
        s.modules.push_back(MakeModule(L"BadMod.dll", kBad, ModuleKind::kPlugin));
        s.crash.source = static_cast<std::uint32_t>(CrashSource::kWer);
        s.crash.threadId = 8;
        s.crash.code = 0xC0000409u;
        s.crash.address = kBad + 0x2000;
        s.threads = { MakeThread(4, { kGame + 0xC31500 }, 0), MakeThread(8, { kBad + 0x2000 }, 0) };
        const Verdict v = Analyze(s);
        CHECK(v.kind == L"crash" && topSuspect(s, v) == L"BadMod.dll");
        CHECK(std::any_of(v.evidence.begin(), v.evidence.end(),
                          [](const std::wstring& e) {
                              return e.find(L"Buffout4_NG.dll") != std::wstring::npos &&
                                     e.find(L"never sees this kind of crash") != std::wstring::npos;
                          }));
    }
}

// --- Forensics (PDB GUID/age, SHA-256, first-chance exception journal, .ddsnap v15 round-trip) ---
void ForensicsAndExceptionJournal()
    {
        std::printf("forensics: PDB GUID/age, suspect SHA-256, first-chance exception journal (.ddsnap v15)\n");

        // 1. ReadModulePdbId (on ntdll.dll, which always carries an RSDS CodeView directory) & FileSha256 on self
        wchar_t selfPath[MAX_PATH]{};
        GetModuleFileNameW(nullptr, selfPath, MAX_PATH);
        MODULEINFO ntdllInfo{};
        CHECK(GetModuleInformation(GetCurrentProcess(), GetModuleHandleW(L"ntdll.dll"), &ntdllInfo, sizeof(ntdllInfo)) != FALSE);
        const std::wstring pdb = ReadModulePdbId(GetCurrentProcess(), reinterpret_cast<std::uint64_t>(ntdllInfo.lpBaseOfDll),
                                                 ntdllInfo.SizeOfImage);
        CHECK(!pdb.empty() && pdb.find(L"ntdll.pdb") != std::wstring::npos);

        const std::wstring sha = FileSha256(selfPath);
        CHECK(sha.size() == 64 && sha == FileSha256(selfPath));
        bool allHex = true;
        for (const wchar_t ch : sha)
            allHex &= (ch >= L'0' && ch <= L'9') || (ch >= L'a' && ch <= L'f');
        CHECK(allHex);

        // 2. Round-trip .ddsnap v15 with pdbId, sha256, and recentExceptions + verify text/JSON output
        Snapshot s = BaseSnapshot();
        s.modules[1].pdbId = L"0123456789ABCDEF0123456789ABCDEF-1 TestMod.pdb";
        s.modules[1].sha256 = sha;
        s.recentExceptions.push_back({ s.captureQpc - s.qpcFrequency * 2, 4, 0xC0000005u, kCulprit + 0x456, 0, 0x10 });
        s.symbols[kCulprit + 0x456] = L"TestMod.dll+0x456";
        s.threads = { MakeBusyThread(4, kCulprit, { kCulprit + 0x100 }) };

        wchar_t tempDir[MAX_PATH]{};
        GetTempPathW(MAX_PATH, tempDir);
        const std::filesystem::path file = std::filesystem::path(tempDir) / L"dd_v15_forensics.ddsnap";
        CHECK(SaveSnapshot(s, file));
        Snapshot loaded;
        CHECK(LoadSnapshot(file, loaded));
        std::error_code ec;
        std::filesystem::remove(file, ec);

        CHECK(loaded.modules.size() == s.modules.size());
        CHECK(loaded.modules[1].pdbId == s.modules[1].pdbId);
        CHECK(loaded.modules[1].sha256 == sha);
        CHECK(loaded.recentExceptions.size() == 1 && loaded.recentExceptions[0].code == 0xC0000005u &&
              loaded.recentExceptions[0].address == kCulprit + 0x456);

        const Verdict      v = Analyze(loaded);
        const std::wstring txt = ReportText(loaded, v);
        const std::string  js = ReportJson(loaded, v);
        CHECK(txt.find(L"Recent exceptions (seconds before the capture)") != std::wstring::npos);
        CHECK(txt.find(L"TestMod.dll+0x456") != std::wstring::npos);
        CHECK(txt.find(L"pdb: 0123456789ABCDEF0123456789ABCDEF-1 TestMod.pdb") != std::wstring::npos);
        CHECK(txt.find(L"sha256: " + sha) != std::wstring::npos);
        CHECK(js.find("\"recent_exceptions\": [") != std::string::npos);
        CHECK(js.find("\"pdb\": \"0123456789ABCDEF0123456789ABCDEF-1 TestMod.pdb\"") != std::string::npos);
        CHECK(js.find("\"sha256\": \"") != std::string::npos);
}

int main()
{
    MainBusyInPlugin();
    EngineWaitWithHookOnPathBlamesNobody();
    EngineWaitWithBusyWorker();
    BusyWorkerRunsOwnTask();
    PluginLoopAroundEngine();
    StuckInExtenderCallback();
    SpinWaitBetweenSleeps();
    CosaveReadLoop();
    JobThreadLoopsInPlugin();
    SnapshotRoundTrip();
    BrokenRecordNamesPatcher();
    PluginWalkingBrokenRecord();
    SelfDeadlockOnReentry();
    TaskQueueLockedByRunningTask();
    Deadlock();
    HiddenDialog();
    EngineLockOwnedByPluginThread();
    LockLeftHeldByHandler();
    LockLeftHeldUnrecorded();
    LockLeftHeldByPluginThread();
    LockLeftHeldFromRecordOnly();
    LockRecordsRoundTrip();
    GpuWait();
    GpuPollInGame();
    ReadHeldLockLikelyHolder();
    CrashLoggerThreadDump();
    ShaderCompileTooLong();
    GpuDriverEventsAreEvidence();
    EngineLoopInTask();
    CodeShapes();
    RecordsInOwnProcess();
    EndlessLoading();
    RecordLeads();
    GameFolderLibrariesAreNotMods();
    VideoMemoryCounters();
    JobNeverRun();
    JobListReader();
    GameLabels();
    UnfinishedJobAndFreedLock();
    FaceMorphLeftLocked();
    StartupLoadAndOverlayHook();
    ShaderCompileOnWorkerThreads();
    ArchiveCutShortVerdict();
    GpuMemoryStallVerdict();
    TimerLoopIsAWait();
    OverwrittenLockNamesTheHolder();
    ReferenceSearchInThisProcess();
    CrashVerdicts();
    GameNamesFile();
    StarfieldSupport();
    StarfieldConfirmedReports();
    Fallout4ConfirmedReports();
    ForensicsAndExceptionJournal();
    std::printf("%d check(s) failed\n", g_failed);
    return g_failed ? 1 : 0;
}
