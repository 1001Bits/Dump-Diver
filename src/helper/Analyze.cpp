// Turns a capture into a verdict.
//
// A module is only suspected for one of three reasons:
//   1. its code is what a thread keeps running while the game is stuck,
//   2. it holds what the stuck thread waits for (a lock, a task it queued, a dialog it opened),
//   3. it is the code that waits, on the main thread or on a thread the main thread waits for.
// Being somewhere lower on a stuck thread's stack is never enough: hooks on the main loop sit
// below every wait the game makes.

#include "helper/Analyze.h"

#include "helper/GameLabels.h"
#include "helper/Process.h"
#include "helper/Util.h"

#include <algorithm>
#include <map>
#include <set>

namespace dd::helper
{
    const wchar_t* ConfidenceName(Confidence confidence)
    {
        switch (confidence) {
        case Confidence::kHigh:
            return L"High";
        case Confidence::kMedium:
            return L"Medium";
        case Confidence::kLow:
            return L"Low";
        default:
            return L"None";
        }
    }

    const wchar_t* WaitKindName(WaitKind kind)
    {
        switch (kind) {
        case WaitKind::kSleep:
            return L"sleep";
        case WaitKind::kObject:
            return L"wait for object";
        case WaitKind::kAlert:
            return L"lock or condition variable";
        case WaitKind::kKeyed:
            return L"keyed event";
        case WaitKind::kMessage:
            return L"window messages";
        case WaitKind::kFileIo:
            return L"file I/O";
        case WaitKind::kIoPort:
            return L"I/O completion port";
        case WaitKind::kWorker:
            return L"idle thread pool";
        case WaitKind::kAlpc:
            return L"inter-process call";
        default:
            return L"running";
        }
    }

    std::wstring FunctionName(const std::wstring& symbol)
    {
        const std::size_t bang = symbol.find(L'!');
        if (bang == std::wstring::npos)
            return {};
        const std::size_t plus = symbol.find(L'+', bang);
        return symbol.substr(bang + 1, plus == std::wstring::npos ? std::wstring::npos : plus - bang - 1);
    }

    // The window message calls a game's message loop makes (and the system calls under them).
    bool IsMessageCall(const std::wstring& function)
    {
        static const wchar_t* const kCalls[] = { L"PeekMessageA", L"PeekMessageW", L"NtUserPeekMessage", L"GetMessageA",
                                                 L"GetMessageW", L"NtUserGetMessage", L"MsgWaitForMultipleObjects",
                                                 L"MsgWaitForMultipleObjectsEx", L"NtUserMsgWaitForMultipleObjectsEx",
                                                 L"WaitMessage", L"NtUserWaitMessage", L"TranslateMessage",
                                                 L"DispatchMessageA", L"DispatchMessageW" };
        for (const wchar_t* call : kCalls) {
            if (function == call)
                return true;
        }
        return false;
    }

    WaitKind WaitKindOf(const std::wstring& function)
    {
        if (function.size() < 3)
            return WaitKind::kNone;
        std::wstring f = function;
        if (StartsWithI(f, L"Zw"))
            f = L"Nt" + f.substr(2);
        static const std::map<std::wstring, WaitKind> kinds = {
            { L"NtDelayExecution", WaitKind::kSleep },
            { L"NtWaitForSingleObject", WaitKind::kObject },
            { L"NtWaitForMultipleObjects", WaitKind::kObject },
            { L"NtSignalAndWaitForSingleObject", WaitKind::kObject },
            { L"NtWaitForAlertByThreadId", WaitKind::kAlert },
            { L"NtWaitForKeyedEvent", WaitKind::kKeyed },
            { L"NtUserMsgWaitForMultipleObjectsEx", WaitKind::kMessage },
            { L"NtUserGetMessage", WaitKind::kMessage },
            { L"NtUserWaitMessage", WaitKind::kMessage },
            { L"NtRemoveIoCompletion", WaitKind::kIoPort },
            { L"NtRemoveIoCompletionEx", WaitKind::kIoPort },
            { L"NtWaitForWorkViaWorkerFactory", WaitKind::kWorker },
            { L"NtAlpcSendWaitReceivePort", WaitKind::kAlpc },
            { L"NtReplyWaitReceivePort", WaitKind::kAlpc },
            { L"NtReplyWaitReceivePortEx", WaitKind::kAlpc },
            { L"NtRequestWaitReplyPort", WaitKind::kAlpc },
            { L"NtReadFile", WaitKind::kFileIo },
            { L"NtWriteFile", WaitKind::kFileIo },
            { L"NtCreateFile", WaitKind::kFileIo },
            { L"NtOpenFile", WaitKind::kFileIo },
            { L"NtQueryAttributesFile", WaitKind::kFileIo },
            { L"NtQueryFullAttributesFile", WaitKind::kFileIo },
            { L"NtQueryDirectoryFile", WaitKind::kFileIo },
            { L"NtQueryDirectoryFileEx", WaitKind::kFileIo },
            { L"NtFlushBuffersFile", WaitKind::kFileIo },
            { L"NtDeviceIoControlFile", WaitKind::kFileIo },
            { L"NtFsControlFile", WaitKind::kFileIo },
        };
        const auto it = kinds.find(f);
        return it == kinds.end() ? WaitKind::kNone : it->second;
    }

    namespace
    {
        double Gb(std::uint64_t bytes) { return static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0); }

        // A dedicated card (512 MB or more of its own memory) with 95% or more of it in use by all programs.
        bool VideoMemoryFull(const VideoMemory& m)
        {
            return m.dedicatedTotal >= (512ull << 20) && m.dedicatedUsed * 100 >= m.dedicatedTotal * 95;
        }

        std::wstring VideoMemoryText(const VideoMemory& m)
        {
            std::wstring text = Format(L"video memory on %s: the game used %.1f GB; all programs %.1f of %.1f GB%s", m.adapter.c_str(),
                                       Gb(m.gameDedicated), Gb(m.dedicatedUsed), Gb(m.dedicatedTotal),
                                       VideoMemoryFull(m) ? L" (full)" : L"");
            if (m.gameShared >= (256ull << 20))
                text += Format(L"; %.1f GB of the game's graphics data was kept in system memory instead", Gb(m.gameShared));
            return text;
        }

        class Analyzer
        {
        public:
            explicit Analyzer(const Snapshot& snapshot) :
                s_(snapshot)
            {}

            Verdict Run();

        private:
            const Snapshot& s_;
            Verdict         v_;
            std::map<std::uint32_t, std::size_t> index_;  // tid -> v_.threads index

            // --- helpers ---------------------------------------------------------------

            std::wstring Sym(std::uint64_t address) const
            {
                const auto it = s_.symbols.find(address);
                if (it != s_.symbols.end())
                    return it->second;
                const int m = s_.ModuleAt(address);
                return m >= 0 ? s_.modules[m].name + L"+" + Hex(address - s_.modules[m].base) : Hex(address);
            }

            std::wstring Func(std::uint64_t address) const { return FunctionName(Sym(address)); }

            // "SkyrimSE.exe+0x6e5300, actor movement jobs" for game code with a known label
            std::wstring WithLabel(std::uint64_t address) const
            {
                const std::wstring label = GameLabel(s_, address);
                return label.empty() ? Sym(address) : Sym(address) + L", " + label;
            }

            ModuleKind KindAt(int module) const
            {
                if (module < 0)
                    return ModuleKind::kOther;
                const Module& m = s_.modules[static_cast<std::size_t>(module)];
                // captures made before the test harness had a kind of its own
                return m.kind == ModuleKind::kPlugin && IsTestHarness(m.name) ? ModuleKind::kTestHarness : m.kind;
            }

            bool Blameable(int module) const { return module >= 0 && IsBlameable(KindAt(module)); }

            std::wstring ModuleLabel(int module) const
            {
                if (module < 0)
                    return L"unknown code";
                const Module& m = s_.modules[static_cast<std::size_t>(module)];
                if (!m.modName.empty() && !EqualsI(m.modName, L"Overwrite"))
                    return m.name + L" (" + m.modName + L")";
                return m.name;
            }

            // Index of the first frame that is not Windows, a runtime, the script extender, the
            // mod manager or Dump Diver itself; -1 if none.
            int FirstMeaningful(const Sample& sample) const
            {
                for (std::size_t i = 0; i < sample.frames.size(); ++i) {
                    const int m = s_.ModuleAt(sample.frames[i]);
                    if (m < 0)
                        continue;
                    if (!IsInfrastructure(KindAt(m)))
                        return static_cast<int>(PastMessageShim(sample, i));
                }
                return -1;
            }

            // An overlay's (or graphics injector's) frames that only pass a window message call or a sleep through for
            // the game: the Steam overlay hooks PeekMessage, so a main thread pumping messages behind a loading screen
            // shows a frame of it right above the game's own. Returns the index of the game frame below them, or i when
            // frame i is not such a pass-through (an overlay waiting in its own code is still its own wait).
            std::size_t PastMessageShim(const Sample& sample, std::size_t i) const
            {
                const int        m = s_.ModuleAt(sample.frames[i]);
                const ModuleKind kind = m >= 0 ? KindAt(m) : ModuleKind::kOther;
                if (m < 0 || (kind != ModuleKind::kOverlay && kind != ModuleKind::kGraphicsInjector))
                    return i;
                bool passed = false;
                for (std::size_t j = 0; j < i; ++j) {
                    const int above = s_.ModuleAt(sample.frames[j]);
                    if (above < 0 || KindAt(above) != ModuleKind::kSystem)
                        return i;
                    const std::wstring f = Func(sample.frames[j]);
                    passed |= IsMessageCall(f) || WaitKindOf(f) == WaitKind::kSleep;
                }
                if (!passed)
                    return i;
                std::size_t k = i;
                while (k < sample.frames.size() && k - i < 3 && s_.ModuleAt(sample.frames[k]) == m)
                    ++k;
                if (k >= sample.frames.size() || s_.ModuleAt(sample.frames[k]) < 0 ||
                    KindAt(s_.ModuleAt(sample.frames[k])) != ModuleKind::kGame)
                    return i;
                return k;
            }

            const ThreadSummary* Summary(std::uint32_t tid) const
            {
                const auto it = index_.find(tid);
                return it == index_.end() ? nullptr : &v_.threads[it->second];
            }

            // The stuck task usually starts right after the last heartbeat (it is what stopped it), so
            // allow a little time after the heartbeat.
            bool StartedWithFreeze(const TaskInFlight& task) const
            {
                if (!s_.heartbeatQpc)
                    return true;
                return task.startQpc <= s_.heartbeatQpc + 2 * s_.qpcFrequency;
            }

            const TaskInFlight* TaskOn(std::uint32_t tid) const
            {
                for (const auto& task : s_.tasks) {
                    if (task.threadId == tid && task.startQpc)
                        return &task;
                }
                return nullptr;
            }

            std::wstring ThreadLabel(std::uint32_t tid) const
            {
                if (tid == s_.mainThreadId)
                    return L"the main thread";
                std::wstring label = L"thread " + std::to_wstring(tid);
                if (const ThreadData* t = s_.Thread(tid); t && !t->name.empty())
                    label += L" \"" + t->name + L"\"";
                if (const ThreadSummary* ts = Summary(tid); ts && ts->startModule >= 0)
                    label += L" (started by " + s_.modules[static_cast<std::size_t>(ts->startModule)].name + L")";
                return label;
            }

            void AddSuspect(int module, Confidence confidence, const std::wstring& reason)
            {
                if (!Blameable(module))
                    return;
                for (auto& suspect : v_.suspects) {
                    if (suspect.module == module) {
                        suspect.confidence = std::max(suspect.confidence, confidence);
                        if (std::find(suspect.reasons.begin(), suspect.reasons.end(), reason) == suspect.reasons.end())
                            suspect.reasons.push_back(reason);
                        return;
                    }
                }
                v_.suspects.push_back({ module, confidence, { reason } });
            }

            void Evidence(const std::wstring& text) { v_.evidence.push_back(text); }

            // " (sleep, NtDelayExecution)", " (NtFoo)" or nothing: never an empty pair of brackets.
            static std::wstring WaitDetail(const ThreadSummary& t)
            {
                if (t.wait != WaitKind::kNone && !t.waitFunction.empty())
                    return L" (" + std::wstring(WaitKindName(t.wait)) + L", " + t.waitFunction + L")";
                return t.waitFunction.empty() ? std::wstring() : L" (" + t.waitFunction + L")";
            }
            static std::wstring InBrackets(const std::wstring& text) { return text.empty() ? text : L" (" + text + L")"; }
            static const wchar_t* WaitVerb(const ThreadSummary& t)
            {
                if (t.polling)
                    return L"spin-waiting";
                return t.wait == WaitKind::kNone ? L"idle, but not in a wait Dump Diver knows" : L"waiting";
            }

            ThreadSummary Summarize(const ThreadData& t) const;
            void          SuspectTask(const TaskInFlight& task, Confidence confidence, const std::wstring& what);
            void          ExplainThread(std::uint32_t tid, bool strongLink, int depth, std::set<std::uint32_t>& seen);
            bool          CheckDialog(const ThreadSummary& main);
            bool          CheckCrashLoggerDump(const ThreadSummary& main);
            void          MainRunning(const ThreadSummary& main);
            void          MainWaiting(const ThreadSummary& main);
            bool          IsGpuWait(const ThreadSummary& t) const;
            const WaitChain* ChainOf(std::uint32_t tid) const;
            std::vector<int> CallPathModules(const ThreadData& t, int belowFrame) const;

            // DLLs below a loop in game code are named as context only: hooks on the main loop
            // sit below everything the game does.
            bool BlameLoopAroundEngine(const ThreadSummary& ts, const std::wstring& label, bool strongLink);
            bool BlameBrokenRecords(const ThreadData& t, const std::wstring& label);
            bool HoldsBrokenRecord(const ThreadData& t) const;
            bool LoopsOnRecord(const ThreadData& t) const;
            std::uint32_t ChainOwner(std::uint32_t tid) const;
            int  LockTaker(const ThreadSummary& ts) const;
            int  WaitsOnOwnLock(const ThreadSummary& ts) const;
            bool BlameOwnLock(const ThreadSummary& ts, const std::wstring& label);
            bool WaitsInExtenderLock(const ThreadSummary& ts) const;
            bool BlameTaskQueueLock(std::set<std::uint32_t>& seen, std::set<std::uint32_t>& explainedTasks);
            void SafetyNet();

            // Engine locks nothing will ever release: the owner thread exited, or the game plugin saw a
            // message handler return still holding the lock (LockRecord in Protocol.h).
            const LockRecordInfo* RecordFor(const LockHit& lock, LockRecordKind kind) const;
            bool                  LeftHeld(const LockHit& lock) const;
            void                  ExplainLeftHeldLock(const LockHit& lock, Confidence handlerConfidence);
            void                  ExplainLockOwner(const LockHit& lock, bool strongLink, int depth, std::set<std::uint32_t>& seen);
            bool                  LockFromRecords(const ThreadSummary& main);
            std::wstring          MessageName(std::uint32_t type) const;
            int                   leftBy_ = -1;  // the DLL whose handler left the lock held
            std::set<std::uint64_t> explainedLocks_;

            void CallPathEvidence(const ThreadData& t, int belowFrame, const std::wstring& label)
            {
                std::wstring names;
                for (int m : CallPathModules(t, belowFrame))
                    names += (names.empty() ? L"" : L", ") + ModuleLabel(m);
                if (!names.empty())
                    Evidence(Format(L"below the loop on %s: %s (on the call path only, not a cause by itself)", label.c_str(), names.c_str()));
            }
            void          Context();
            void          Finish();
            void          EndlessLoading(const ThreadSummary& main);
            void          AddRecords(std::uint32_t tid, std::size_t max, const std::wstring& why, bool mayBeMedium);
            void          CollectRecords();
            void          JobLists();
            void          UnfinishedJobs(const JobListWait& list);
            void          FaceMorphLocks();
            bool          IdleJobThread(const ThreadSummary& ts) const;
            void          StartupDataLoad();
            void          ArchiveCutShort();
            bool          GpuMemoryStall(const ThreadSummary& main, const ThreadData& t);
            bool          ShaderCompileOnWorkers();
            bool          IsMarker(const JobEntry& job) const;
            const LockWait* LockWaitOf(std::uint32_t tid) const;
            bool          FreedLock(std::uint32_t tid, const wchar_t* doing);
            std::wstring  OverwriteReferences(const LockWait& w);
            void          Crash();
            void          GameEnded();
            void          FreedLocks();
            void          LockWaiters();
            double        TimerSpinShare(const ThreadData& t, int module) const;
            std::vector<std::uint32_t> loadingThreads_;
            bool                       noModLoading_ = false;  // endless loading with no mod code on any thread
        };

        ThreadSummary Analyzer::Summarize(const ThreadData& t) const
        {
            ThreadSummary ts;
            ts.tid = t.tid;
            const double seconds = s_.sampleSeconds > 0 ? s_.sampleSeconds : 1;
            ts.cpuPercent = static_cast<double>(t.cpuTime100ns) / (seconds * 1e7) * 100.0;
            ts.switchesPerSecond = static_cast<double>(t.contextSwitches) / seconds;
            ts.startModule = s_.ModuleAt(t.startAddress);

            std::map<std::wstring, int> waitFunctions;
            std::map<int, int>          attributed;
            std::map<int, int>          nearest, nearestSelf, nearestByExtender;
            std::map<int, std::vector<int>> nearestDepths;
            std::map<std::vector<std::uint64_t>, int> stacks;
            int                         waiting = 0;
            for (const auto& sample : t.samples) {
                if (sample.frames.empty())
                    continue;
                const std::wstring top = Func(sample.frames[0]);
                if (WaitKindOf(top) != WaitKind::kNone) {
                    ++waiting;
                    ++waitFunctions[top];
                }
                const int first = FirstMeaningful(sample);
                ++attributed[first >= 0 ? s_.ModuleAt(sample.frames[static_cast<std::size_t>(first)]) : -1];
                std::vector<std::uint64_t> key(sample.frames.begin(),
                                               sample.frames.begin() + std::min<std::size_t>(sample.frames.size(), 12));
                ++stacks[key];

                // The nearest blameable module: how deep it sits below game code, and who called it.
                for (std::size_t i = 0; i < sample.frames.size(); ++i) {
                    const int m = s_.ModuleAt(sample.frames[i]);
                    if (!Blameable(m) || PastMessageShim(sample, i) != i)
                        continue;
                    ++nearest[m];
                    int depth = 0;
                    for (std::size_t j = 0; j < i; ++j) {
                        const int above = s_.ModuleAt(sample.frames[j]);
                        if (above >= 0 && !IsInfrastructure(KindAt(above)))
                            ++depth;
                    }
                    nearestDepths[m].push_back(depth);
                    if (depth == 0)
                        ++nearestSelf[m];
                    std::size_t k = i;
                    while (k < sample.frames.size() && s_.ModuleAt(sample.frames[k]) == m)
                        ++k;
                    if (k < sample.frames.size() && KindAt(s_.ModuleAt(sample.frames[k])) == ModuleKind::kScriptExtender)
                        ++nearestByExtender[m];
                    break;
                }
            }
            const double count = static_cast<double>(std::max<std::size_t>(t.samples.size(), 1));
            ts.waitingShare = waiting / count;

            if (!waitFunctions.empty()) {
                const auto best = std::max_element(waitFunctions.begin(), waitFunctions.end(),
                                                   [](const auto& a, const auto& b) { return a.second < b.second; });
                ts.waitFunction = best->first;
                ts.wait = WaitKindOf(best->first);
            }
            if (!attributed.empty()) {
                const auto best = std::max_element(attributed.begin(), attributed.end(),
                                                   [](const auto& a, const auto& b) { return a.second < b.second; });
                ts.attributed = best->first;
                ts.attributedShare = best->second / count;
            }
            // The most common stack, from the samples whose first 12 frames agree most often.
            if (!stacks.empty()) {
                const auto best = std::max_element(stacks.begin(), stacks.end(),
                                                   [](const auto& a, const auto& b) { return a.second < b.second; });
                for (const auto& sample : t.samples) {
                    if (sample.frames.size() >= best->first.size() &&
                        std::equal(best->first.begin(), best->first.end(), sample.frames.begin())) {
                        ts.stack = sample.frames;
                        break;
                    }
                }
                Sample representative{ ts.stack };
                ts.attributedFrame = FirstMeaningful(representative);
            }

            if (!nearest.empty()) {
                const auto best = std::max_element(nearest.begin(), nearest.end(),
                                                   [](const auto& a, const auto& b) { return a.second < b.second; });
                ts.nearestPlugin = best->first;
                ts.nearestShare = best->second / count;
                ts.nearestSelfShare = nearestSelf[best->first] / count;
                ts.nearestByExtender = nearestByExtender[best->first] / count;
                auto depths = nearestDepths[best->first];
                std::nth_element(depths.begin(), depths.begin() + static_cast<std::ptrdiff_t>(depths.size() / 2), depths.end());
                ts.nearestDepth = depths[depths.size() / 2];
            }

            // Busy when it used a real share of a core, or ran in most samples. A thread that burns CPU
            // but is in a sleep in nearly every sample is spin-waiting for something else.
            const bool haveCpu = t.cpuTime100ns > 0 || t.contextSwitches > 0;
            // File reads are the exception: a thread that burns a core while always "in" a read is issuing
            // reads in a loop that each return at once (SKSE reads its cosave that way), not waiting for the disk.
            ts.polling = haveCpu && ts.cpuPercent >= 30.0 && ts.wait != WaitKind::kFileIo &&
                         (ts.waitingShare >= 0.8 ||
                          (ts.wait == WaitKind::kSleep && ts.waitingShare >= 0.4 && ts.switchesPerSecond >= 200));
            ts.running = !ts.polling && (haveCpu ? (ts.cpuPercent >= 30.0 || (ts.cpuPercent >= 10.0 && ts.waitingShare < 0.5))
                                                 : ts.waitingShare < 0.5);
            if (ts.running)
                ts.wait = WaitKind::kNone;

            ts.ownIdleWorker = !ts.running && ts.startModule >= 0 && ts.startModule == ts.attributed &&
                               IsBlameable(KindAt(ts.startModule));
            return ts;
        }

        const WaitChain* Analyzer::ChainOf(std::uint32_t tid) const
        {
            for (const auto& chain : s_.chains) {
                if (chain.threadId == tid)
                    return &chain;
            }
            return nullptr;
        }

        // The first other thread of the game that the thread's Windows wait chain leads to; 0 if none.
        std::uint32_t Analyzer::ChainOwner(std::uint32_t tid) const
        {
            const WaitChain* chain = ChainOf(tid);
            if (!chain)
                return 0;
            for (std::size_t i = 1; i < chain->nodes.size(); ++i) {
                const WctNode& node = chain->nodes[i];
                if (node.type == WctObject::kThread && node.processId == s_.processId && node.threadId != tid)
                    return node.threadId;
            }
            return 0;
        }

        // Blameable modules found in at least 90% of the thread's samples, below the given frame
        // of the representative stack. Used only as low-confidence context.
        std::vector<int> Analyzer::CallPathModules(const ThreadData& t, int belowFrame) const
        {
            std::map<int, int> counts;
            for (const auto& sample : t.samples) {
                std::set<int> seen;
                for (std::size_t i = static_cast<std::size_t>(std::max(belowFrame, 0)) + 1; i < sample.frames.size(); ++i) {
                    const int m = s_.ModuleAt(sample.frames[i]);
                    if (Blameable(m))
                        seen.insert(m);
                }
                for (int m : seen)
                    ++counts[m];
            }
            std::vector<int> out;
            const double     needed = 0.9 * static_cast<double>(t.samples.size());
            for (const auto& [module, n] : counts) {
                if (n >= needed && n > 0)
                    out.push_back(module);
            }
            return out;
        }

        void Analyzer::SuspectTask(const TaskInFlight& task, Confidence confidence, const std::wstring& what)
        {
            int owner = s_.ModuleAt(task.runAddress);
            if (!Blameable(owner))
                owner = s_.ModuleAt(task.callerAddress);
            const double seconds = s_.Seconds(task.startQpc, s_.captureQpc);
            const bool   permanentSfse = task.kind == 2 || (s_.game == Game::kStarfield && task.kind == 1);
            const std::wstring text =
                permanentSfse
                    ? Format(L"%s is running an SFSE permanent task registered by %s; it started %.1f s before the capture and has not finished",
                             what.c_str(), ModuleLabel(owner).c_str(), seconds)
                    : Format(L"%s is running a task queued by %s; it started %.1f s before the capture and has not finished",
                             what.c_str(), ModuleLabel(owner).c_str(), seconds);
            Evidence(text);
            AddSuspect(owner, confidence, text);
        }

        bool IsUpscalerLibrary(const std::wstring& name)
        {
            return StartsWithI(name, L"sl.") || StartsWithI(name, L"nvngx_") || StartsWithI(name, L"amd_fidelityfx") ||
                   StartsWithI(name, L"ffx_") || EqualsI(name, L"libxess.dll");
        }

        bool IsDlssFrameGen(const std::wstring& name)
        {
            return EqualsI(name, L"sl.dlss_g.dll") || EqualsI(name, L"nvngx_dlssg.dll");
        }

        bool IsFsrLibrary(const std::wstring& name)
        {
            return StartsWithI(name, L"amd_fidelityfx") || StartsWithI(name, L"ffx_");
        }

        bool Analyzer::IsGpuWait(const ThreadSummary& t) const
        {
            if (t.attributed >= 0) {
                const ModuleKind kind = KindAt(t.attributed);
                if (kind == ModuleKind::kGraphics || kind == ModuleKind::kGraphicsInjector)
                    return true;
                if (kind == ModuleKind::kGameLibrary &&
                    IsUpscalerLibrary(s_.modules[static_cast<std::size_t>(t.attributed)].name))
                    return true;
            }
            if (t.attributedFrame >= 0 && static_cast<std::size_t>(t.attributedFrame) < t.stack.size()) {
                const auto it = s_.gpuPollSites.find(t.stack[static_cast<std::size_t>(t.attributedFrame)]);
                if (it != s_.gpuPollSites.end() && it->second)
                    return true;
            }
            return false;
        }

        // Describes what a thread is doing and suspects whatever is responsible for it.
        // strongLink: the main thread provably waits for this thread (Windows wait chain or a
        // lock it owns), so the conclusion can be firmer.
        void Analyzer::ExplainThread(std::uint32_t tid, bool strongLink, int depth, std::set<std::uint32_t>& seen)
        {
            if (depth > 4 || !seen.insert(tid).second)
                return;
            const ThreadSummary* ts = Summary(tid);
            const ThreadData*    t = s_.Thread(tid);
            if (!ts || !t) {
                Evidence(Format(L"%s was not sampled", ThreadLabel(tid).c_str()));
                return;
            }
            v_.path.push_back(tid);
            const std::wstring label = ThreadLabel(tid);

            if (ts->running) {
                Evidence(Format(L"%s is busy (%.0f%% CPU); %.0f%% of its samples are in %s", label.c_str(), ts->cpuPercent,
                                ts->attributedShare * 100, ModuleLabel(ts->attributed).c_str()));
                if (Blameable(ts->attributed) && ts->attributedShare >= 0.5) {
                    // Two independent signals: the thread runs this DLL's code, and runs an unfinished task
                    // this same DLL queued before the game stopped.
                    const TaskInFlight* task = TaskOn(tid);
                    const bool ownTask = task && (s_.ModuleAt(task->runAddress) == ts->attributed ||
                                                  s_.ModuleAt(task->callerAddress) == ts->attributed) &&
                                         StartedWithFreeze(*task);
                    const Confidence c = (strongLink || ownTask) && ts->attributedShare >= 0.8 ? Confidence::kHigh : Confidence::kMedium;
                    AddSuspect(ts->attributed, c,
                               Format(L"%s keeps running this DLL's code (%.0f%% of samples) while the game is stuck",
                                      label.c_str(), ts->attributedShare * 100));
                    if (task)
                        SuspectTask(*task, ownTask ? c : Confidence::kLow, label);
                } else if (BlameLoopAroundEngine(*ts, label, strongLink)) {
                    if (const TaskInFlight* task = TaskOn(tid))
                        SuspectTask(*task, Confidence::kLow, label);
                } else if (const TaskInFlight* task = TaskOn(tid)) {
                    SuspectTask(*task, strongLink ? Confidence::kMedium : Confidence::kLow, label);
                } else if (KindAt(ts->attributed) == ModuleKind::kGame) {
                    BlameBrokenRecords(*t, label);
                    CallPathEvidence(*t, ts->attributedFrame, label);
                }
                return;
            }

            Evidence(Format(L"%s is %s%s, in %s", label.c_str(), WaitVerb(*ts), WaitDetail(*ts).c_str(),
                            ModuleLabel(ts->attributed).c_str()));

            if (const TaskInFlight* task = TaskOn(tid))
                SuspectTask(*task, strongLink ? Confidence::kMedium : Confidence::kLow, label);

            // Follow what this thread waits for.
            bool followed = false;
            if (const WaitChain* chain = ChainOf(tid); chain && chain->nodes.size() > 2) {
                for (std::size_t i = 1; i < chain->nodes.size(); ++i) {
                    const WctNode& node = chain->nodes[i];
                    if (node.type == WctObject::kThread && node.processId == s_.processId && node.threadId != tid) {
                        Evidence(Format(L"%s waits for %s (Windows wait chain)", label.c_str(), ThreadLabel(node.threadId).c_str()));
                        ExplainThread(node.threadId, true, depth + 1, seen);
                        followed = true;
                        break;
                    }
                }
            }
            for (const auto& lock : s_.locks) {
                if (lock.waiterTid != tid || followed)
                    continue;
                Evidence(Format(L"%s retries a %s lock at %s that %s holds", label.c_str(),
                                lock.readWrite ? L"read/write" : L"spin", Sym(lock.lockAddress).c_str(),
                                ThreadLabel(lock.ownerTid).c_str()));
                ExplainLockOwner(lock, lock.inGameData || strongLink, depth + 1, seen);
                followed = true;
            }

            if (!followed && Blameable(ts->attributed) && !ts->ownIdleWorker) {
                AddSuspect(ts->attributed, strongLink ? Confidence::kMedium : Confidence::kLow,
                           Format(L"%s is waiting inside this DLL's code%s", label.c_str(), InBrackets(ts->waitFunction).c_str()));
            }
        }

        // A busy thread whose samples land mostly in game code can still be looping in a DLL: one that
        // calls game functions (allocation, lookups) on every pass. Two shapes say so, and neither
        // fits a hook that merely sits below an engine loop:
        //  - the thread has been inside the DLL's script-extender callback (an event or a task it
        //    handles) in nearly every sample;
        //  - the DLL sits right below a few game frames in nearly every sample and its own code is on
        //    top in some: the thread keeps returning to it. An engine loop never returns to a hook.
        bool Analyzer::BlameLoopAroundEngine(const ThreadSummary& ts, const std::wstring& label, bool strongLink)
        {
            if (!Blameable(ts.nearestPlugin) || ts.nearestShare < 0.95)
                return false;
            if (ts.nearestByExtender >= 0.9) {
                // Callbacks return within milliseconds; one that has not returned for the whole sample window
                // while burning a core is the stuck work, whether its own code or the game functions it calls.
                const Confidence c = ts.nearestSelfShare > 0 || strongLink || ts.cpuPercent >= 50.0 ? Confidence::kHigh
                                                                                                    : Confidence::kMedium;
                AddSuspect(ts.nearestPlugin, c,
                           Format(L"%s has been inside this DLL's script extender callback (an event or task it handles) "
                                  L"in %.0f%% of samples, %.0f%% in its own code and the rest in game functions it calls",
                                  label.c_str(), ts.nearestShare * 100, ts.nearestSelfShare * 100));
                return true;
            }
            if (ts.nearestDepth <= 6 && ts.nearestSelfShare > 0) {
                const Confidence c = ts.nearestSelfShare >= 0.05 || strongLink ? Confidence::kHigh : Confidence::kMedium;
                AddSuspect(ts.nearestPlugin, c,
                           Format(L"%s keeps coming back to this DLL's code: %.0f%% of samples in its own code, and in "
                                  L"%.0f%% it is right below the game functions it calls (%d frames)",
                                  label.c_str(), ts.nearestSelfShare * 100, ts.nearestShare * 100, ts.nearestDepth));
                return true;
            }
            return false;
        }

        // When no rule names a mod, the mods busy threads kept running are still worth a look: a weak
        // lead instead of silence. Left out: a hook that only sits below the main thread's loop (its own
        // code never on top), and the main thread during endless loading, where it only draws frames.
        // Records the thread holds in nearly every sample that the capture found broken (a face NPC loop and
        // the like). No plugin file can hold such data, but DLLs that change records while the game runs can.
        bool Analyzer::HoldsBrokenRecord(const ThreadData& t) const
        {
            const double count = static_cast<double>(std::max<std::size_t>(t.samples.size(), 1));
            for (const auto& ref : t.forms) {
                if (ref.form < 0 || ref.samples / count < 0.5)
                    continue;
                const FormInfo& form = s_.forms[static_cast<std::size_t>(ref.form)];
                if (!form.problem.empty())
                    return true;
                if (form.baseForm >= 0 && !s_.forms[static_cast<std::size_t>(form.baseForm)].problem.empty())
                    return true;
            }
            return false;
        }

        bool Analyzer::BlameBrokenRecords(const ThreadData& t, const std::wstring& label)
        {
            const double count = static_cast<double>(std::max<std::size_t>(t.samples.size(), 1));
            bool         found = false;
            bool         faceOnly = true;  // every broken record is a face NPC loop
            for (const auto& ref : t.forms) {
                if (ref.form < 0 || ref.samples / count < 0.5)
                    continue;
                const FormInfo& form = s_.forms[static_cast<std::size_t>(ref.form)];
                const FormInfo* broken = !form.problem.empty() ? &form : nullptr;
                if (!broken && form.baseForm >= 0 && !s_.forms[static_cast<std::size_t>(form.baseForm)].problem.empty())
                    broken = &s_.forms[static_cast<std::size_t>(form.baseForm)];
                if (!broken)
                    continue;
                found = true;
                faceOnly &= broken->className == L"TESNPC" && broken->problem.find(L"face NPC") != std::wstring::npos;
                Evidence(Format(L"%s works on %s %08X, and %s", label.c_str(), broken->className.c_str(), broken->formId,
                                broken->problem.c_str()));
            }
            if (!found)
                return false;
            std::vector<int> patchers;
            for (std::size_t i = 0; i < s_.modules.size(); ++i) {
                if (IsRuntimeRecordPatcher(s_.modules[i].name))
                    patchers.push_back(static_cast<int>(i));
            }
            if (faceOnly) {
                // only a patcher that sets face templates can make that loop; keep the rest out unless none can
                std::vector<int> face;
                for (const int m : patchers) {
                    if (CanChangeNpcFaces(s_.modules[static_cast<std::size_t>(m)].name))
                        face.push_back(m);
                }
                if (!face.empty())
                    patchers = std::move(face);
            }
            for (const int m : patchers) {
                AddSuspect(m, patchers.size() == 1 ? Confidence::kMedium : Confidence::kLow,
                           L"a record the stuck loop works on is broken in a way no plugin file can store, and this DLL "
                           L"changes records while the game runs");
            }
            if (patchers.empty())
                v_.advice.push_back(L"A record the loop works on is broken; check the plugins (and any runtime patcher configs) that change it.");
            return true;
        }

        // An engine loop that holds the same game record in a register in nearly every sample is working
        // through that record's data: the data is the likelier cause than whoever started the work.
        bool Analyzer::LoopsOnRecord(const ThreadData& t) const
        {
            const double count = static_cast<double>(std::max<std::size_t>(t.samples.size(), 1));
            for (const auto& ref : t.forms) {
                if (ref.form < 0 || ref.offset != 0 || ref.samples / count < 0.9)
                    continue;
                if (s_.forms[static_cast<std::size_t>(ref.form)].formId != 0x14)  // the player is everywhere
                    return true;
            }
            return false;
        }

        // A thread that waits to take a lock (SRW lock, critical section, std::mutex) inside DLL X after it
        // entered X a second time further down the same stack: if X's outer call took that lock, the thread
        // waits for itself and never wakes. Windows wait chains cannot see SRW locks, so this is the only
        // trace such a self-deadlock leaves. Returns X, or -1.
        // A thread waiting to take a lock (SRW lock, critical section, std::mutex): the index of the frame whose
        // code takes it, the first one below Windows and the C++ runtime. -1 when the thread is not taking a lock.
        int Analyzer::LockTaker(const ThreadSummary& ts) const
        {
            if (ts.running || ts.stack.empty())
                return -1;
            static const wchar_t* const kAcquire[] = { L"AcquireSRWLock", L"RtlpWaitOnCriticalSection", L"EnterCriticalSection",
                                                       L"_Mtx_lock", L"_Smtx_lock", L"RtlpWaitOnAddress" };
            bool acquiring = false;
            for (std::size_t i = 0; i < ts.stack.size() && i < 8; ++i) {
                const int        m = s_.ModuleAt(ts.stack[i]);
                const ModuleKind kind = KindAt(m);
                if (m >= 0 && kind != ModuleKind::kSystem && kind != ModuleKind::kRuntime)
                    return acquiring ? static_cast<int>(i) : -1;
                const std::wstring fn = Func(ts.stack[i]);
                for (const wchar_t* name : kAcquire)
                    acquiring |= fn.find(name) != std::wstring::npos;
            }
            return -1;
        }

        int Analyzer::WaitsOnOwnLock(const ThreadSummary& ts) const
        {
            const int taker = LockTaker(ts);
            if (taker < 0)
                return -1;
            const std::size_t first = static_cast<std::size_t>(taker);
            const int         owner = s_.ModuleAt(ts.stack[first]);
            // The game, the script extender or a library takes the lock (a plugin calling their code, such as
            // SKSE's AddTask, only shows up further down): it is not the plugin's own lock.
            if (!Blameable(owner))
                return -1;
            // Windows names the thread that holds it: not this thread, so no self-deadlock.
            if (ChainOwner(ts.tid))
                return -1;
            bool left = false;
            for (std::size_t j = first + 1; j < ts.stack.size(); ++j) {
                const int m = s_.ModuleAt(ts.stack[j]);
                if (m != owner)
                    left = true;
                else if (left)
                    return owner;  // back in the same DLL below another module: it was entered twice
            }
            // No other thread is anywhere in the DLL's code: nobody else can be holding a lock it takes,
            // so this thread already holds it, or it was taken and never released.
            for (const auto& other : s_.threads) {
                if (other.tid == ts.tid)
                    continue;
                for (const auto& sample : other.samples) {
                    for (const std::uint64_t frame : sample.frames) {
                        if (s_.ModuleAt(frame) == owner)
                            return -1;
                    }
                }
            }
            return owner;
        }

        bool Analyzer::BlameOwnLock(const ThreadSummary& ts, const std::wstring& label)
        {
            const int owner = WaitsOnOwnLock(ts);
            if (owner < 0)
                return false;
            // Another thread waiting in the same DLL could be the real holder; then the case is weaker.
            bool others = false;
            for (const auto& other : v_.threads) {
                if (other.tid != ts.tid && !other.ownIdleWorker && other.attributed == owner)
                    others = true;
            }
            AddSuspect(owner, others ? Confidence::kMedium : Confidence::kHigh,
                       Format(L"%s waits for a lock this DLL takes (%s), and no other thread is in the DLL's code to "
                              L"hold it: the lock is held by this thread's own outer call or was never released",
                              label.c_str(), ts.waitFunction.c_str()));
            Evidence(Format(L"%s re-entered %s and waits for a lock there", label.c_str(), ModuleLabel(owner).c_str()));
            return true;
        }

        // A thread waiting for a critical section that the script extender's own code takes. SKSE and F4SE hold
        // their task queue's lock while they run the queued tasks, and AddTask takes it to queue one.
        bool Analyzer::WaitsInExtenderLock(const ThreadSummary& ts) const
        {
            const int taker = LockTaker(ts);
            return taker >= 0 && KindAt(s_.ModuleAt(ts.stack[static_cast<std::size_t>(taker)])) == ModuleKind::kScriptExtender;
        }

        // SKSEVR keeps its task queue locked while a queued task runs (on the main thread there), so a task that does
        // not return makes every thread that queues a task wait, the game's own threads included. The task is to
        // blame, not the code that queues one. SKSE64 (1.5.97, 1.6.1170, 1.7.104) does not: its AddTask returns while
        // a task runs, so this finds nothing there. Returns true when it named one; the task threads it explained go
        // into explainedTasks.
        bool Analyzer::BlameTaskQueueLock(std::set<std::uint32_t>& seen, std::set<std::uint32_t>& explainedTasks)
        {
            bool named = false;
            for (const auto& ts : v_.threads) {
                if (!WaitsInExtenderLock(ts))
                    continue;
                // The holder Windows names, or else the one thread running an unfinished task.
                std::uint32_t holder = ChainOwner(ts.tid);
                const bool    confirmed = holder != 0;
                if (!holder) {
                    int running = 0;
                    for (const auto& task : s_.tasks) {
                        if (task.startQpc && task.kind == 0 && task.threadId != ts.tid && StartedWithFreeze(task)) {
                            holder = task.threadId;
                            ++running;
                        }
                    }
                    if (running != 1)
                        continue;
                }
                const TaskInFlight* task = TaskOn(holder);
                if (!task || task->kind != 0)
                    continue;
                int owner = s_.ModuleAt(task->runAddress);
                if (!Blameable(owner))
                    owner = s_.ModuleAt(task->callerAddress);
                if (!Blameable(owner))
                    continue;
                const std::wstring waiter = ThreadLabel(ts.tid);
                const int          caller = ts.attributed;
                const double       seconds = s_.Seconds(task->startQpc, s_.captureQpc);
                AddSuspect(owner, confirmed ? Confidence::kHigh : Confidence::kMedium,
                           Format(L"%s has been running a task queued by this DLL for %.1f s, and the script extender keeps "
                                  L"its task queue locked while a task runs: %s waits for that lock%s",
                                  ThreadLabel(holder).c_str(), seconds, waiter.c_str(),
                                  confirmed ? L" (Windows wait chain)" : L""));
                Evidence(Format(L"%s waits for the script extender's task queue lock%s%s, held by %s%s", waiter.c_str(),
                                Blameable(caller) ? L" to queue a task from " : L"", Blameable(caller) ? ModuleLabel(caller).c_str() : L"",
                                ThreadLabel(holder).c_str(), confirmed ? L" (Windows wait chain)" : L", the only thread running a task"));
                Evidence(Format(L"%s is running a task queued by %s; it started %.1f s before the capture and has not finished",
                                ThreadLabel(holder).c_str(), ModuleLabel(owner).c_str(), seconds));
                seen.insert(ts.tid);
                seen.insert(holder);
                explainedTasks.insert(holder);
                if (std::find(v_.path.begin(), v_.path.end(), holder) == v_.path.end())
                    v_.path.push_back(holder);
                named = true;
            }
            return named;
        }

        std::wstring Analyzer::MessageName(std::uint32_t type) const
        {
            static const wchar_t* const kSkyrim[] = { L"PostLoad", L"PostPostLoad", L"PreLoadGame", L"PostLoadGame", L"SaveGame",
                                                      L"DeleteGame", L"InputLoaded", L"NewGame", L"DataLoaded" };
            static const wchar_t* const kFallout4[] = { L"PostLoad", L"PostPostLoad", L"PreLoadGame", L"PostLoadGame",
                                                        L"PreSaveGame", L"PostSaveGame", L"DeleteGame", L"InputLoaded",
                                                        L"NewGame", L"GameLoaded", L"GameDataReady" };
            static const wchar_t* const kStarfield[] = { L"PostLoad", L"PostPostLoad", L"PostDataLoad", L"PostPostDataLoad" };
            if (s_.game == Game::kStarfield && type < std::size(kStarfield))
                return kStarfield[type];
            if (s_.game == Game::kFallout4 && type < std::size(kFallout4))
                return kFallout4[type];
            if (s_.game != Game::kFallout4 && s_.game != Game::kStarfield && type < std::size(kSkyrim))
                return kSkyrim[type];
            return Format(L"%u", type);
        }

        const LockRecordInfo* Analyzer::RecordFor(const LockHit& lock, LockRecordKind kind) const
        {
            for (const auto& record : s_.lockRecords) {
                if (record.kind == kind && record.lockAddress == lock.lockAddress && record.threadId == lock.ownerTid)
                    return &record;
            }
            return nullptr;
        }

        bool Analyzer::LeftHeld(const LockHit& lock) const
        {
            return !lock.ownerAlive || RecordFor(lock, LockRecordKind::kLeftByHandler) != nullptr;
        }

        void Analyzer::ExplainLeftHeldLock(const LockHit& lock, Confidence handlerConfidence)
        {
            if (!explainedLocks_.insert(lock.lockAddress).second)
                return;
            const std::wstring where = Sym(lock.lockAddress);
            if (lock.broken)
                Evidence(Format(L"the lock at %s is marked as written with no writer count left: it was released in the "
                                L"wrong order",
                                where.c_str()));
            if (const LockRecordInfo* r = RecordFor(lock, LockRecordKind::kLeftByHandler)) {
                const int          module = s_.ModuleAt(r->code);
                const std::wstring text =
                    Format(L"its handler for the %s message returned while %s still held the lock at %s (%.0f s before the "
                           L"capture), and nothing released it afterwards",
                           MessageName(r->messageType).c_str(), ThreadLabel(r->threadId).c_str(), where.c_str(),
                           s_.Seconds(r->qpc, s_.captureQpc));
                Evidence(ModuleLabel(module) + L": " + text);
                if (Blameable(module)) {
                    AddSuspect(module, handlerConfidence, text);
                    leftBy_ = module;
                }
            } else if (const LockRecordInfo* exit = RecordFor(lock, LockRecordKind::kHeldAtExit)) {
                const int module = s_.ModuleAt(exit->code);
                Evidence(Format(L"thread %u (started by %s) exited %.0f s before the capture while still holding the lock "
                                L"at %s",
                                exit->threadId, ModuleLabel(module).c_str(), s_.Seconds(exit->qpc, s_.captureQpc), where.c_str()));
                AddSuspect(module, Confidence::kMedium,
                           Format(L"a thread this DLL started took the lock at %s and exited without releasing it", where.c_str()));
            } else if (!lock.ownerAlive) {
                Evidence(Format(L"thread %u holds the lock at %s but no longer exists: it took the lock and exited without "
                                L"releasing it",
                                lock.ownerTid, where.c_str()));
            }
            if (leftBy_ < 0) {
                if (!(s_.lockWatch & 1))
                    Evidence(L"message handlers were not checked for locks they leave held (an older plugin, or "
                             L"TrackLocks=0), so the code that left it locked could not be recorded");
                else
                    Evidence(L"no message handler registered after Dump Diver loaded was seen leaving it held");
            }
        }

        void Analyzer::ExplainLockOwner(const LockHit& lock, bool strongLink, int depth, std::set<std::uint32_t>& seen)
        {
            if (LeftHeld(lock)) {
                ExplainLeftHeldLock(lock, strongLink ? Confidence::kHigh : Confidence::kMedium);
                return;
            }
            ExplainThread(lock.ownerTid, strongLink, depth, seen);
        }

        // The main thread waits in the game's code and no lock was found near it, but a lock the plugin
        // recorded as left held is still held exactly as recorded: very likely the one it waits for.
        bool Analyzer::LockFromRecords(const ThreadSummary& main)
        {
            const bool lockWait = main.wait == WaitKind::kSleep || (s_.game == Game::kStarfield && main.wait == WaitKind::kAlert);
            if (!lockWait || KindAt(main.attributed) != ModuleKind::kGame)
                return false;
            bool found = false;
            for (const auto& record : s_.lockRecords) {
                std::uint32_t owner = 0, count = 0;
                bool          readWrite = false;
                if (!DecodeLockFor(s_.game, record.current, owner, count, readWrite) || owner != record.threadId || owner == main.tid)
                    continue;
                LockHit lock;
                lock.waiterTid = main.tid;
                lock.lockAddress = record.lockAddress;
                lock.ownerTid = owner;
                lock.readWrite = readWrite;
                lock.count = count;
                lock.broken = readWrite && count == 0;
                lock.inGameData = true;
                lock.ownerAlive = s_.Thread(owner) != nullptr;
                lock.foundIn = L"the game plugin's record";
                if (!LeftHeld(lock) && !RecordFor(lock, LockRecordKind::kHeldAtExit))
                    continue;
                if (!found) {
                    v_.kind = L"lock_left_held";
                    v_.title = L"A game lock was left locked";
                    Evidence(s_.game == Game::kStarfield
                                 ? L"the main thread waits in the game's code while a game lock recorded as left held is still held"
                                 : L"the main thread spin-waits in the game's code while a game lock recorded as left held is still held");
                }
                found = true;
                ExplainLeftHeldLock(lock, Confidence::kMedium);
            }
            return found;
        }

        void Analyzer::SafetyNet()
        {
            const std::wstring& k = v_.kind;
            if (!v_.suspects.empty() || k == L"gpu_wait" || k == L"no_data" || k == L"not_frozen" || k == L"hidden_dialog" ||
                k == L"face_morph_lock" || k == L"startup_data_load" || k == L"shader_compile" || k == L"archive_cut_short" ||
                k == L"gpu_memory_full")
                return;
            for (const auto& ts : v_.threads) {
                if (!ts.running || ts.ownIdleWorker || !Blameable(ts.nearestPlugin) || ts.nearestShare < 0.8)
                    continue;
                if (ts.tid == s_.mainThreadId && (ts.nearestSelfShare <= 0 || k == L"endless_loading"))
                    continue;
                AddSuspect(ts.nearestPlugin, Confidence::kLow,
                           Format(L"%s had this DLL on its stack in %.0f%% of samples while the game was stuck; no stronger "
                                  L"link was found",
                                  ThreadLabel(ts.tid).c_str(), ts.nearestShare * 100));
            }
        }

        bool IsCrashLoggerModule(const std::wstring& name)
        {
            return StartsWithI(name, L"CrashLogger") || EqualsI(name, L"Buffout4.dll") || EqualsI(name, L"Buffout4_NG.dll") ||
                   EqualsI(name, L"Buffout4Redux.dll") || EqualsI(name, L"AddictolCrashLogger.dll") ||
                   EqualsI(name, L"Trainwreck.dll") || EqualsI(name, L"SkyrimDiag.dll") ||
                   EqualsI(name, L"StarfieldEngineFixes.dll");
        }

        // A crash logger's thread dump pauses the game's threads one by one to write their stacks. When
        // it pauses a thread that holds something it needs itself, it waits for ever and the paused threads with it.
        // Seen as a thread running the crash logger's code while other threads stay paused (suspended) after our samples.
        bool Analyzer::CheckCrashLoggerDump(const ThreadSummary& main)
        {
            constexpr std::uint32_t kWaiting = 5, kSuspended = 5;  // KTHREAD_STATE Waiting, KWAIT_REASON Suspended
            int logger = -1;
            const ThreadData* dumper = nullptr;
            for (std::size_t i = 0; i < s_.modules.size() && !dumper; ++i) {
                if (!IsCrashLoggerModule(s_.modules[i].name))
                    continue;
                for (const auto& t : s_.threads) {
                    if (t.tid == main.tid || t.samples.empty())
                        continue;
                    std::size_t hits = 0;
                    for (const auto& sample : t.samples) {
                        if (std::any_of(sample.frames.begin(), sample.frames.end(),
                                        [&](std::uint64_t a) { return s_.ModuleAt(a) == static_cast<int>(i); }))
                            ++hits;
                    }
                    if (hits * 2 >= t.samples.size()) {
                        logger = static_cast<int>(i);
                        dumper = &t;
                        break;
                    }
                }
            }
            if (logger < 0 || !dumper)
                return false;
            std::size_t suspended = 0;
            bool        mainSuspended = false;
            for (const auto& t : s_.threads) {
                if (t.tid == dumper->tid || t.state != kWaiting || t.waitReason != kSuspended)
                    continue;
                ++suspended;
                mainSuspended |= t.tid == main.tid;
            }
            if (!suspended)
                return false;
            const ThreadSummary* ds = Summary(dumper->tid);
            const bool           dumperStuck = ds && !ds->running;
            const std::wstring   loggerTitle =
                StartsWithI(s_.modules[static_cast<std::size_t>(logger)].name, L"CrashLogger")
                    ? L"Crash Logger"
                    : s_.modules[static_cast<std::size_t>(logger)].name;
            v_.kind = L"crash_logger_thread_dump";
            v_.title = Format(L"%s's thread dump froze the game", loggerTitle.c_str());
            Evidence(Format(L"%s runs %s's code while %zu thread(s) stay paused%s", ThreadLabel(dumper->tid).c_str(),
                            ModuleLabel(logger).c_str(), suspended, mainSuspended ? L", the main thread among them" : L""));
            AddSuspect(logger, mainSuspended && dumperStuck ? Confidence::kHigh : Confidence::kMedium,
                       L"its thread dump paused the game's threads to write their stacks and is stuck waiting");
            v_.summary = Format(L"%s's thread dump pauses the game's threads one by one to write their stacks. It got "
                                L"stuck waiting for something a paused thread holds, so neither can go on. Your other mods are "
                                L"not the cause of this freeze.",
                                loggerTitle.c_str());
            v_.advice.push_back(Format(L"Avoid %s's thread dump hotkey, or update %s. To look at a freeze, use "
                                       L"Dump Diver's manual report key (Ctrl+Shift+F10) instead.",
                                       loggerTitle.c_str(), loggerTitle.c_str()));
            return true;
        }

        bool Analyzer::CheckDialog(const ThreadSummary& main)
        {
            if (main.running)
                return false;
            // A dialog on the main thread, or on another thread while the main thread waits (on
            // AE the script extender runs tasks on a game job thread the main thread waits for).
            const Dialog* dialog = nullptr;
            for (const auto& d : s_.dialogs) {
                if (d.visible && (!dialog || d.threadId == s_.mainThreadId))
                    dialog = &d;
            }
            if (!dialog)
                return false;
            const bool           onMain = dialog->threadId == s_.mainThreadId;
            const ThreadSummary* owner = onMain ? &main : Summary(dialog->threadId);
            if (!owner)
                return false;

            // The caller of MessageBox / DialogBox on the dialog's thread.
            int caller = -1;
            int deepest = -1;
            for (std::size_t i = 0; i < owner->stack.size(); ++i) {
                const std::wstring f = Func(owner->stack[i]);
                if (ContainsI(f, L"MessageBox") || ContainsI(f, L"DialogBox") || ContainsI(f, L"SoftModal"))
                    deepest = static_cast<int>(i);
            }
            // Without names for user32's internals, the first frame outside Windows is the caller.
            for (std::size_t i = static_cast<std::size_t>(deepest + 1); i < owner->stack.size(); ++i) {
                const int m = s_.ModuleAt(owner->stack[i]);
                if (m >= 0 && !IsInfrastructure(KindAt(m))) {
                    caller = m;
                    break;
                }
            }
            if (!onMain) {
                v_.path.push_back(dialog->threadId);
                Evidence(Format(L"the message box belongs to %s; the main thread waits (%s)", ThreadLabel(dialog->threadId).c_str(),
                                main.waitFunction.c_str()));
            }

            v_.kind = L"hidden_dialog";
            v_.title = L"A message box is waiting";
            v_.summary = Format(L"The game is not frozen: %s opened a message box (\"%s\") and the game waits until it is "
                                L"closed. It is probably behind the game window; Alt-Tab to it and read it.",
                                caller >= 0 ? ModuleLabel(caller).c_str() : L"something", dialog->title.c_str());
            Evidence(Format(L"message box \"%s\": %s", dialog->title.c_str(), dialog->text.c_str()));
            if (Blameable(caller)) {
                AddSuspect(caller, onMain ? Confidence::kHigh : Confidence::kMedium,
                           onMain ? L"it opened the message box the main thread is waiting on"
                                  : L"it opened a message box on a game thread while the main thread waits");
                v_.advice.push_back(L"The message box text usually says what the DLL is missing or which version it needs.");
            } else {
                v_.advice.push_back(L"The message comes from the game or the script extender; its text names the problem.");
            }
            v_.confidence = Blameable(caller) && onMain ? Confidence::kHigh : Confidence::kMedium;
            return true;
        }

        void Analyzer::MainRunning(const ThreadSummary& main)
        {
            const ThreadData& t = *s_.Thread(main.tid);
            Evidence(Format(L"the main thread is busy (%.0f%% CPU); %.0f%% of its samples are in %s", main.cpuPercent,
                            main.attributedShare * 100, ModuleLabel(main.attributed).c_str()));
            if (main.waitingShare >= 0.5 && WaitKindOf(main.waitFunction) == WaitKind::kFileIo) {
                Evidence(Format(L"it is in a file read (%s) in %.0f%% of samples while using a full core: it reads in a loop, "
                                L"each read returning at once, rather than waiting for the disk",
                                main.waitFunction.c_str(), main.waitingShare * 100));
            }
            const ModuleKind kind = KindAt(main.attributed);

            if (Blameable(main.attributed) && main.attributedShare >= 0.5 && HoldsBrokenRecord(t)) {
                // A DLL that hooks the engine's record code (RaceMenu's face code, say) loops when it walks a record
                // that refers back to itself. The DLL that broke the record is the cause, not the one reading it.
                v_.kind = L"main_thread_loop_in_plugin";
                v_.title = L"The main thread is stuck walking a broken record";
                BlameBrokenRecords(t, L"the main thread's loop");
                AddSuspect(main.attributed, Confidence::kLow,
                           Format(L"the main thread kept running this DLL's code in %.0f%% of the samples, but it walks a "
                                  L"broken record there: it may only be reading data another mod broke",
                                  main.attributedShare * 100));
                v_.summary = Format(L"The main thread keeps running %s on a record that is broken in a way no plugin file "
                                    L"can store, and never finishes the frame. The mod that broke the record is the likelier "
                                    L"cause than the code that reads it.",
                                    ModuleLabel(main.attributed).c_str());
                v_.advice.push_back(L"Check the runtime patchers and distributors that change this record (their config files too).");
                return;
            }
            if (const double timer = TimerSpinShare(t, main.attributed); Blameable(main.attributed) && main.attributedShare >= 0.5 &&
                                                                          timer >= 0.3) {
                // Reading the clock over and over inside a DLL is a timed wait (frame pacing, a frame limiter), not work.
                v_.kind = L"main_waits_in_timer_loop";
                v_.title = L"The main thread waits in a DLL's timing loop";
                Evidence(Format(L"in %.0f%% of its samples the main thread reads the clock inside %s: it keeps checking the time "
                                L"until it may go on, rather than doing work",
                                timer * 100, ModuleLabel(main.attributed).c_str()));
                std::wstring driver;
                for (const auto& ts : v_.threads) {
                    if (ts.tid == main.tid || ts.startModule != main.attributed || !ts.running)
                        continue;
                    const ModuleKind k = KindAt(ts.attributed);
                    if (k != ModuleKind::kGraphics && k != ModuleKind::kGraphicsInjector)
                        continue;
                    Evidence(Format(L"%s, started by %s, is busy in %s (%.0f%% CPU)", ThreadLabel(ts.tid).c_str(),
                                    ModuleLabel(main.attributed).c_str(), ModuleLabel(ts.attributed).c_str(), ts.cpuPercent));
                    driver = ModuleLabel(ts.attributed);
                    v_.path.push_back(ts.tid);
                    break;
                }
                AddSuspect(main.attributed, Confidence::kLow,
                           L"the main thread waited inside this DLL's timing loop: where the game waited, not proof that it is the cause");
                v_.summary = driver.empty()
                                 ? Format(L"The main thread keeps reading the clock inside %s, waiting until it may go on, and "
                                          L"that wait did not end in time. That is where the game waited, not proof that this "
                                          L"DLL is the cause.",
                                          ModuleLabel(main.attributed).c_str())
                                 : Format(L"The main thread keeps reading the clock inside %s, waiting to show the next frame, "
                                          L"while that DLL's own thread is busy in the graphics driver (%s). The game was waiting "
                                          L"for the graphics driver to show frames; this DLL is where it waited, not proof that "
                                          L"it is the cause.",
                                          ModuleLabel(main.attributed).c_str(), driver.c_str());
                v_.advice.push_back(L"If this happens often, update the graphics driver, and test once without this frame "
                                    L"generation, upscaler or frame limiter.");
                return;
            }
            if (Blameable(main.attributed) && main.attributedShare >= 0.5) {
                v_.kind = L"main_thread_loop_in_plugin";
                v_.title = L"The main thread is stuck running a DLL's code";
                AddSuspect(main.attributed, main.attributedShare >= 0.8 ? Confidence::kHigh : Confidence::kMedium,
                           Format(L"the main thread kept running this DLL's code in %.0f%% of the samples",
                                  main.attributedShare * 100));
                v_.summary = Format(L"The main thread never stopped running code in %s, so the game cannot draw the next "
                                    L"frame. That DLL is looping or doing far too much work.",
                                    ModuleLabel(main.attributed).c_str());
                v_.advice.push_back(L"Disable this mod and try the same place again; if the freeze is gone, report it to its author with this file.");
                return;
            }
            if (kind == ModuleKind::kGraphics && IsShaderCompiler(s_.modules[static_cast<std::size_t>(main.attributed)].name)) {
                v_.kind = L"shader_compile";
                v_.title = L"The game is still compiling shaders";
                Evidence(L"the main thread is in the shader compiler (" + s_.modules[static_cast<std::size_t>(main.attributed)].name + L")");
                if (Blameable(main.nearestPlugin) && main.nearestShare >= 0.5)
                    AddSuspect(main.nearestPlugin, Confidence::kLow, L"it asked for the shaders being compiled");
                if (s_.game == Game::kStarfield) {
                    v_.summary = L"Starfield is compiling DirectX 12 shaders and pipeline state, and the main thread waits for it. "
                                 L"A first compile, or one after a GPU driver or game update, can take several minutes; it is usually "
                                 L"a one-time wait once the cache is saved.";
                    v_.advice.push_back(L"Let it finish once. If it gets stuck on every start, delete %localappdata%\\Starfield\\Pipeline.cache "
                                        L"and let Starfield rebuild its shader cache cleanly.");
                } else {
                    v_.summary = L"The game, ENB or Community Shaders compiles shaders the first time they are needed, and the "
                                 L"main thread waits for it. This one has taken minutes. It is usually a one-time wait: the "
                                 L"shaders are kept for the next start.";
                    v_.advice.push_back(L"Let it finish once. If it happens on every start, check that the shader cache folder "
                                        L"of ENB or Community Shaders can be written, and update them.");
                }
                return;
            }
            // A main thread under 60% of a core that switches hundreds of times a second is mostly waiting, not looping.
            // With video memory full (or the game's graphics data moved to system memory) and the graphics driver busy,
            // the driver is moving data in and out of video memory and frames take seconds: a stall, not a loop.
            const bool spinning = main.cpuPercent >= 60.0 || main.switchesPerSecond < 300.0;
            if (!spinning && GpuMemoryStall(main, t))
                return;
            if (kind == ModuleKind::kGraphics || kind == ModuleKind::kGraphicsInjector) {
                v_.kind = L"main_thread_busy_in_graphics";
                v_.title = L"The main thread is stuck in the graphics driver";
                if (kind == ModuleKind::kGraphicsInjector)
                    AddSuspect(main.attributed, Confidence::kMedium, L"the main thread kept running this graphics injector's code");
                v_.summary = Format(L"The main thread keeps running code in %s. That points at the graphics driver or a "
                                    L"graphics injector rather than a gameplay mod.",
                                    ModuleLabel(main.attributed).c_str());
                v_.advice.push_back(s_.game == Game::kStarfield
                                        ? L"Update or roll back the graphics driver, delete %localappdata%\\Starfield\\Pipeline.cache, "
                                          L"and test without ReShade / OptiScaler / frame generation / upscalers."
                                        : L"Update or roll back the graphics driver, and test without ENB/ReShade/upscalers.");
                return;
            }

            if (BlameLoopAroundEngine(main, L"the main thread", false)) {
                v_.kind = L"main_thread_loop_in_plugin";
                v_.title = L"The main thread is stuck in a DLL's loop around game functions";
                v_.summary = Format(L"The main thread keeps running %s and the game functions it calls, and never finishes "
                                    L"the frame. Most samples land in the game's code (memory, lookups), but the loop "
                                    L"itself is in that DLL.",
                                    ModuleLabel(main.nearestPlugin).c_str());
                v_.advice.push_back(L"Disable this mod and try again; if the freeze is gone, report it to its author with this file.");
                return;
            }

            v_.kind = L"main_thread_loop_in_game";
            v_.title = L"The main thread is stuck in a loop in the game's code";
            const bool brokenData = BlameBrokenRecords(t, L"the main thread's loop");
            if (const TaskInFlight* task = TaskOn(main.tid)) {
                SuspectTask(*task, brokenData || LoopsOnRecord(t) ? Confidence::kLow : Confidence::kMedium, L"the main thread");
            }
            CallPathEvidence(t, main.attributedFrame, L"the main thread");
            v_.summary = L"The main thread keeps running the game's own code without finishing a frame. Engine loops "
                         L"like this usually come from bad data: a broken record in a plugin, or a damaged save.";
            if (!spinning) {
                Evidence(Format(L"the main thread used only %.0f%% of a core and switched %.0f times a second: it was mostly "
                                L"waiting, not spinning in a loop",
                                main.cpuPercent, main.switchesPerSecond));
                v_.summary = L"The main thread is in the game's own code without finishing a frame, but it mostly waits rather "
                             L"than loops, so this may be a long stall (the graphics driver, the disk) rather than an endless "
                             L"loop. If it is a loop, bad data is the usual cause: a broken record in a plugin, or a damaged save.";
            }
            v_.advice.push_back(L"Load an earlier save. If that one works, the save or a recent change in the load order is the cause.");
            v_.advice.push_back(L"If it happens at the same place every time, disable plugins that edit that area or the characters there.");
        }

        void Analyzer::MainWaiting(const ThreadSummary& main)
        {
            std::set<std::uint32_t> seen;
            seen.insert(main.tid);
            Evidence(Format(L"the main thread is %s%s, called from %s", WaitVerb(main), WaitDetail(main).c_str(),
                            ModuleLabel(main.attributed).c_str()));
            // An overlay that only passes the main thread's window message calls through: say so, it is not the wait.
            if (const ThreadData* t = s_.Thread(main.tid)) {
                for (const auto& sample : t->samples) {
                    std::size_t i = 0;
                    while (i < sample.frames.size() && (s_.ModuleAt(sample.frames[i]) < 0 || IsInfrastructure(KindAt(s_.ModuleAt(sample.frames[i])))))
                        ++i;
                    if (i < sample.frames.size() && PastMessageShim(sample, i) != i) {
                        Evidence(Format(L"the main thread pumps window messages; %s only passes that call through (it hooks it), "
                                        L"so it is not what the game waits for",
                                        ModuleLabel(s_.ModuleAt(sample.frames[i])).c_str()));
                        break;
                    }
                }
            }
            if (ShaderCompileOnWorkers())
                return;

            // A deadlock Windows can see.
            const WaitChain* chain = ChainOf(main.tid);
            if (chain && chain->cycle) {
                const bool passing = chain->confirmed == 2;
                v_.kind = L"deadlock";
                v_.title = L"Deadlock";
                std::map<int, int>      mentions;
                std::wstring            members;
                std::set<std::uint32_t> memberTids;
                for (const auto& node : chain->nodes) {
                    if (node.type != WctObject::kThread || node.processId != s_.processId ||
                        !memberTids.insert(node.threadId).second)
                        continue;
                    const ThreadSummary* ts = Summary(node.threadId);
                    if (!members.empty())
                        members += L", ";
                    members += ThreadLabel(node.threadId);
                    v_.path.push_back(node.threadId);
                    if (!ts)
                        continue;
                    int module = Blameable(ts->attributed) ? ts->attributed : -1;
                    if (module < 0 && Blameable(ts->startModule))
                        module = ts->startModule;
                    if (module >= 0) {
                        ++mentions[module];
                        AddSuspect(module, passing ? Confidence::kLow : Confidence::kMedium,
                                   Format(L"%s is part of the deadlock and waits in or belongs to this DLL",
                                          ThreadLabel(node.threadId).c_str()));
                    }
                }
                for (const auto& [module, n] : mentions) {
                    if (n >= 2)
                        AddSuspect(module, passing ? Confidence::kMedium : Confidence::kHigh, L"it is on both sides of the deadlock");
                }
                Evidence(L"Windows reports a wait cycle between: " + members);
                if (chain->confirmed == 1)
                    Evidence(L"Windows reported the same cycle before and after the samples, seconds apart");
                else if (passing)
                    Evidence(L"the cycle changed between the two readings before and after the samples; it may be passing");
                v_.summary = L"Threads are waiting for each other and none can continue (" + members + L").";
                v_.advice.push_back(L"Deadlocks need two pieces of code that take the same locks in different orders; report it to the author of the suspected DLL with this file.");
                return;
            }

            // The main thread queues a task while a task that does not return keeps the queue locked.
            if (WaitsInExtenderLock(main)) {
                std::set<std::uint32_t> holders;
                if (BlameTaskQueueLock(seen, holders)) {
                    v_.kind = L"task_queue_locked";
                    v_.title = L"A queued task keeps the script extender's task queue locked";
                    v_.summary = L"The main thread waits to queue a task, but the script extender keeps its task queue locked "
                                 L"while it runs a task that does not return.";
                    return;
                }
            }

            // The main thread waits for another thread Windows can name.
            if (chain && chain->nodes.size() > 2) {
                for (std::size_t i = 1; i < chain->nodes.size(); ++i) {
                    const WctNode& node = chain->nodes[i];
                    if (node.type == WctObject::kThread && node.processId == s_.processId && node.threadId != main.tid) {
                        v_.kind = L"main_waits_for_thread";
                        v_.title = L"The main thread waits for another thread";
                        Evidence(Format(L"Windows wait chain: the main thread waits for %s%s", ThreadLabel(node.threadId).c_str(),
                                        chain->confirmed == 1 ? L" (the same before and after the samples)"
                                        : chain->confirmed == 2 ? L" (it changed between the two readings)" : L""));
                        ExplainThread(node.threadId, chain->confirmed != 2, 1, seen);
                        v_.summary = Format(L"The main thread waits for %s, which does not finish.", ThreadLabel(node.threadId).c_str());
                        return;
                    }
                }
            }

            if (IsGpuWait(main)) {
                v_.kind = L"gpu_wait";
                v_.title = L"The game waits for the graphics card";
                if (KindAt(main.attributed) == ModuleKind::kGraphicsInjector)
                    AddSuspect(main.attributed, Confidence::kLow, L"the wait happens inside this graphics injector");
                v_.summary = L"The main thread waits for the graphics card or its driver to finish work. No gameplay mod "
                             L"can be named from this; the cause is on the graphics side.";
                const VideoMemory* card = s_.videoMemory.empty() ? nullptr : &s_.videoMemory.front();
                if (card && VideoMemoryFull(*card)) {
                    v_.title = L"The game waits for the graphics card, and video memory is full";
                    v_.summary = Format(L"The main thread waits for the graphics card or its driver to finish work, and the "
                                        L"card's video memory was full (%.1f of %.1f GB in use; the game used %.1f GB). When video "
                                        L"memory runs out, the driver has to move textures in and out of system memory, which can "
                                        L"stall the game or make the driver reset. No gameplay mod can be named from this.",
                                        Gb(card->dedicatedUsed), Gb(card->dedicatedTotal), Gb(card->gameDedicated));
                    v_.advice.push_back(s_.game == Game::kStarfield
                                            ? L"Lower the video memory load: use smaller texture mods (2K instead of 4K), lower texture, "
                                              L"shadow and volumetric lighting quality, disable Frame Generation if needed, and close other "
                                              L"programs that use the graphics card."
                                            : L"Lower the video memory load: use smaller texture mods (2K instead of 4K), lower the texture "
                                              L"and shadow quality (and ENB quality), and close other programs that use the graphics card.");
                    if (card->dedicatedUsed > card->gameDedicated + (1ull << 30))
                        v_.advice.push_back(Format(L"Other programs held %.1f GB of video memory at the time (browsers, video "
                                                   L"players, overlays); closing them leaves more for the game.",
                                                   Gb(card->dedicatedUsed - card->gameDedicated)));
                }
                v_.advice.push_back(L"Update (or roll back) the graphics driver, and undo GPU overclocks or undervolts.");
                v_.advice.push_back(s_.game == Game::kStarfield
                                        ? L"Test without ReShade / OptiScaler / RenoDX / DLSS or FSR3 frame generation, and with lower texture settings (video memory)."
                                        : L"Test without ENB / ReShade / frame generation / upscalers, and with lower texture settings (video memory).");
                std::wstring injectors;
                for (const auto& m : s_.modules) {
                    if (m.kind == ModuleKind::kGraphicsInjector)
                        injectors += (injectors.empty() ? L"" : L", ") + m.name;
                }
                if (!injectors.empty())
                    Evidence(L"graphics injectors loaded: " + injectors);
                return;
            }

            if (main.wait == WaitKind::kFileIo) {
                v_.kind = L"file_io_wait";
                v_.title = L"The main thread waits for the disk";
                AddSuspect(main.attributed, Confidence::kLow, L"it started the file operation the main thread waits on");
                v_.summary = L"The main thread is blocked in a file operation that does not return. That is usually "
                             L"antivirus scanning, a failing or network drive, or the mod manager's virtual file system.";
                v_.advice.push_back(L"Add the game and mod manager folders to the antivirus exclusions and check the drive's health.");
                return;
            }

            // The main thread waits inside a mod's own code.
            if (Blameable(main.attributed)) {
                v_.kind = L"main_waits_in_plugin";
                v_.title = L"The main thread waits inside a DLL";
                if (!BlameOwnLock(main, L"the main thread"))
                    AddSuspect(main.attributed, Confidence::kMedium,
                               Format(L"the main thread is waiting inside this DLL's code%s", InBrackets(main.waitFunction).c_str()));
                for (const auto& lock : s_.locks) {
                    if (lock.waiterTid == main.tid)
                        ExplainLockOwner(lock, true, 1, seen);
                }
                for (const auto& ts : v_.threads) {
                    if (ts.tid != main.tid && ts.running && ts.attributed == main.attributed)
                        AddSuspect(main.attributed, Confidence::kHigh, Format(L"%s is busy in the same DLL", ThreadLabel(ts.tid).c_str()));
                }
                v_.summary = Format(L"The main thread is stuck waiting inside %s.", ModuleLabel(main.attributed).c_str());
                v_.advice.push_back(L"Disable this mod and try the same place again; if the freeze is gone, report it to its author with this file.");
                return;
            }

            // The game itself waits: for a job, a lock, or a sleep loop.
            v_.kind = L"engine_wait";
            v_.title = L"The game waits for work that never finishes";
            bool                    linked = false;
            bool                    leftHeld = false;
            bool                    queueLocked = false;
            std::set<std::uint32_t> queueHolders;
            for (const auto& lock : s_.locks) {
                if (lock.waiterTid != main.tid)
                    continue;
                if (LeftHeld(lock)) {
                    v_.kind = L"lock_left_held";
                    v_.title = L"A game lock was left locked";
                    Evidence(Format(L"the main thread retries a %s lock at %s held by %s", lock.readWrite ? L"read/write" : L"spin",
                                    Sym(lock.lockAddress).c_str(), ThreadLabel(lock.ownerTid).c_str()));
                    ExplainLeftHeldLock(lock, Confidence::kHigh);
                    linked = leftHeld = true;
                    continue;
                }
                v_.kind = L"engine_lock_wait";
                v_.title = L"The main thread waits for a lock another thread holds";
                if (lock.readHeld) {
                    std::wstring holders;
                    for (const std::uint32_t tid : lock.likelyHolders)
                        holders += (holders.empty() ? L"" : L", ") + ThreadLabel(tid);
                    Evidence(Format(L"the main thread retries a read/write lock at %s held for reading by %u reader(s); its address "
                                    L"is in the registers of %s: the likely holder(s)",
                                    Sym(lock.lockAddress).c_str(), lock.count, holders.c_str()));
                    ExplainLockOwner(lock, false, 1, seen);  // a likely holder, not a recorded owner
                    linked = true;
                    continue;
                }
                Evidence(Format(L"the main thread retries a %s lock at %s held by %s", lock.readWrite ? L"read/write" : L"spin",
                                Sym(lock.lockAddress).c_str(), ThreadLabel(lock.ownerTid).c_str()));
                ExplainLockOwner(lock, lock.inGameData, 1, seen);
                linked = true;
            }
            if (!linked && LockFromRecords(main))
                linked = leftHeld = true;

            if (!linked) {
                // A task that keeps the script extender's task queue locked while other threads wait to queue one.
                queueLocked = BlameTaskQueueLock(seen, queueHolders);
                // The main thread itself is inside a task a plugin queued and waits there (in the game's code it
                // called): that task has not finished since the freeze began, and the game cannot go on until it does.
                if (const TaskInFlight* own = TaskOn(main.tid); own && StartedWithFreeze(*own) && !queueHolders.count(main.tid))
                    SuspectTask(*own, Confidence::kMedium, L"the main thread");
                // Tasks other plugins queued that are still running.
                for (const auto& task : s_.tasks) {
                    if (!task.startQpc || task.threadId == main.tid || queueHolders.count(task.threadId))
                        continue;
                    if (!StartedWithFreeze(task))
                        continue;  // started well after the freeze began
                    if (const ThreadSummary* ts = Summary(task.threadId); ts && ts->running)
                        continue;  // explained with the busy threads below, where its code is weighed too
                    SuspectTask(task, Confidence::kMedium, ThreadLabel(task.threadId));
                    // A task from the game, the script extender or a test tool names nobody: what its
                    // thread waits in is still looked at below.
                    if (Blameable(s_.ModuleAt(task.runAddress)) || Blameable(s_.ModuleAt(task.callerAddress)))
                        seen.insert(task.threadId);
                }
                // Busy threads, most CPU first.
                std::vector<const ThreadSummary*> busy;
                for (const auto& ts : v_.threads) {
                    if (ts.tid != main.tid && ts.running)
                        busy.push_back(&ts);
                }
                std::sort(busy.begin(), busy.end(), [](auto* a, auto* b) { return a->cpuPercent > b->cpuPercent; });
                // The main thread spin-waits in the game's own code and exactly one busy thread runs a DLL's
                // own code, a thread the game started (a job or worker the DLL hooks): the game is waiting
                // for that thread, so the link is as strong as a wait chain.
                std::uint32_t sole = 0;
                if (main.polling && KindAt(main.attributed) == ModuleKind::kGame) {
                    int candidates = 0;
                    for (const ThreadSummary* ts : busy) {
                        if (Blameable(ts->attributed) && ts->attributedShare >= 0.8) {
                            ++candidates;
                            if (KindAt(ts->startModule) == ModuleKind::kGame)
                                sole = ts->tid;
                        }
                    }
                    if (candidates != 1)
                        sole = 0;
                }
                if (sole) {
                    Evidence(Format(L"the main thread spin-waits while %s is the only busy thread in a mod's code: the game "
                                    L"is waiting for it",
                                    ThreadLabel(sole).c_str()));
                }
                for (const ThreadSummary* ts : busy)
                    ExplainThread(ts->tid, ts->tid == sole, 1, seen);

                // Game threads (started by the game) that wait inside a mod's code: the game may be
                // waiting for exactly that thread. A plugin's own idle threads look the same and are
                // ignored.
                for (const auto& ts : v_.threads) {
                    if (ts.tid == main.tid || ts.running || seen.count(ts.tid))
                        continue;
                    if (KindAt(ts.startModule) != ModuleKind::kGame || !Blameable(ts.attributed))
                        continue;
                    if (BlameOwnLock(ts, Format(L"game thread %u", ts.tid)))
                        continue;
                    // Windows names the thread it waits for: what that thread does is the lead, not this DLL.
                    if (const std::uint32_t holder = ChainOwner(ts.tid)) {
                        Evidence(Format(L"game thread %u waits in %s for %s (Windows wait chain)", ts.tid,
                                        ModuleLabel(ts.attributed).c_str(), ThreadLabel(holder).c_str()));
                        ExplainThread(holder, false, 1, seen);
                        continue;
                    }
                    if (WaitsInExtenderLock(ts))
                        continue;  // a lock of the script extender: this DLL only called it
                    AddSuspect(ts.attributed, Confidence::kLow,
                               Format(L"game thread %u is waiting inside this DLL's code%s", ts.tid, InBrackets(ts.waitFunction).c_str()));
                    Evidence(Format(L"game thread %u waits inside %s", ts.tid, ModuleLabel(ts.attributed).c_str()));
                }
                // Other threads retrying engine locks.
                for (const auto& lock : s_.locks) {
                    if (!seen.count(lock.waiterTid)) {
                        Evidence(Format(L"%s retries a lock held by %s", ThreadLabel(lock.waiterTid).c_str(),
                                        ThreadLabel(lock.ownerTid).c_str()));
                        ExplainLockOwner(lock, false, 1, seen);
                    }
                }
            }

            if (leftHeld) {
                if (leftBy_ >= 0)
                    v_.summary = Format(L"The main thread waits for a game lock that %s left locked. Nothing will ever "
                                        L"release it, so the game cannot continue.",
                                        ModuleLabel(leftBy_).c_str());
                else
                    v_.summary = L"The main thread waits for a game lock that a thread took and never released. That "
                                 L"thread has exited, so nothing will release it.";
                if (leftBy_ >= 0)
                    v_.advice.push_back(L"Disable this mod and try again; report it to its author with this file.");
                else
                    v_.advice.push_back(L"Code that ran at startup or during a load left the lock held; the mod log of "
                                        L"recently added SKSE/F4SE/SFSE plugins is the place to look.");
            } else if (v_.suspects.empty()) {
                v_.summary = L"The main thread waits inside the game's own code and no thread it could be waiting for "
                             L"is running a mod's code. The cause is not visible in this capture.";
                v_.advice.push_back(L"If it repeats at the same place, note where and when; an engine fix mod or an earlier save may help.");
            } else if (queueLocked) {
                v_.summary = L"The main thread waits inside the game's own code. A task queued through the script extender does "
                             L"not return, and the extender keeps its task queue locked while the task runs, so game threads "
                             L"that queue a task wait too.";
            } else {
                v_.summary = Format(L"The main thread waits inside the game's own code. %s",
                                    linked ? L"It waits for a lock held by another thread, described below."
                                           : L"Threads the game may be waiting for are running or waiting in mod code, listed below.");
            }
        }

        void Analyzer::Context()
        {
            if (s_.reason == CaptureReason::kManual)
                Evidence(L"captured with the manual hotkey");
            if (s_.reason == CaptureReason::kStartup)
                Evidence(L"the game never reached its main loop (no heartbeat since the plugin loaded)");
            if (s_.stateFlags & kState_LoadingSave)
                Evidence(Format(L"a save was being loaded (%.0f s before the capture)", s_.Seconds(s_.loadStartQpc, s_.captureQpc)));
            if (s_.stateFlags & kState_Saving)
                Evidence(L"the game was saving");
            if (s_.heartbeatQpc && s_.heartbeatAgeSeconds >= 1.0)
                Evidence(Format(L"no heartbeat for %.1f s", s_.heartbeatAgeSeconds));
            if (s_.windowHung)
                Evidence(L"Windows reports the game window as not responding");
            if (s_.recovered)
                Evidence(L"the game recovered during the capture: this was a long stall, not a permanent freeze");
            if (!s_.taskTracking)
                Evidence(L"task tracking was off; tasks queued by plugins could not be attributed");
            if (s_.loadingScreenSeconds > 0 && s_.reason != CaptureReason::kEndlessLoading)
                Evidence(Format(L"a loading screen was up (%.0f s)", s_.loadingScreenSeconds));
            if (!s_.loadingWatch)
                Evidence(L"loading screens were not watched in this game (see the plugin log)");
            if (!s_.gpuEvents.empty()) {
                const GpuDriverEvent& e = s_.gpuEvents.front();
                Evidence(Format(L"Windows logged %zu%s graphics driver error(s) or warning(s) since the game started; the latest, "
                                L"%.0f s before the capture: %s %u%s%s",
                                s_.gpuEvents.size(), s_.gpuEvents.size() >= 8 ? L" or more" : L"", e.secondsBefore,
                                e.provider.c_str(), e.id, e.message.empty() ? L"" : L": ", e.message.c_str()));
            }
            for (const VideoMemory& m : s_.videoMemory)
                Evidence(VideoMemoryText(m));
        }

        void Analyzer::Finish()
        {
            std::stable_sort(v_.suspects.begin(), v_.suspects.end(),
                             [](const Suspect& a, const Suspect& b) { return a.confidence > b.confidence; });
            if (!v_.suspects.empty())
                v_.confidence = std::max(v_.confidence, v_.suspects.front().confidence);
            if (s_.recovered && v_.confidence == Confidence::kHigh)
                v_.confidence = Confidence::kMedium;
            // A named suspect always comes with the first thing to try.
            if (!v_.suspects.empty() && v_.suspects.front().confidence >= Confidence::kMedium &&
                std::none_of(v_.advice.begin(), v_.advice.end(),
                             [](const std::wstring& line) { return line.starts_with(L"Disable this mod"); })) {
                v_.advice.insert(v_.advice.begin(),
                                 Format(L"Disable %s and try again; if the %s is gone, report it to its author with this file.",
                                        ModuleLabel(v_.suspects.front().module).c_str(),
                                        s_.reason == CaptureReason::kCrash || s_.reason == CaptureReason::kGameEnded ? L"crash" : L"freeze"));
            }
            // Full video memory is worth a try when no mod is clearly to blame (the graphics-card verdict says it itself).
            const bool clearSuspect = !v_.suspects.empty() && v_.suspects.front().confidence >= Confidence::kMedium;
            if (!clearSuspect && v_.kind != L"gpu_wait" && v_.kind != L"not_frozen" && v_.kind != L"face_morph_lock" &&
                v_.kind != L"startup_data_load" && v_.kind != L"archive_cut_short" && v_.kind != L"gpu_memory_full" &&
                !s_.videoMemory.empty() &&
                VideoMemoryFull(s_.videoMemory.front())) {
                v_.advice.push_back(s_.game == Game::kStarfield
                                        ? L"Video memory was full at the time, which can also cause long stalls: try smaller texture "
                                          L"mods and lower texture, shadow and volumetric lighting quality."
                                        : L"Video memory was full at the time, which can also cause long stalls: try smaller texture "
                                          L"mods and lower texture, shadow and ENB quality.");
            }
            if (s_.reason == CaptureReason::kManual && !s_.windowHung && s_.heartbeatAgeSeconds < 2.0) {
                v_.evidence.insert(v_.evidence.begin(),
                                   L"the game was still responding when this manual capture was taken; it shows normal activity");
                v_.confidence = std::min(v_.confidence, Confidence::kLow);
            }
        }

        void Analyzer::EndlessLoading(const ThreadSummary& main)
        {
            v_.kind = L"endless_loading";
            v_.title = L"The loading screen never finishes";
            Evidence(Format(L"the loading screen has been up for %.0f s while the game keeps running", s_.loadingScreenSeconds));
            std::set<std::uint32_t> seen;
            seen.insert(main.tid);

            // The main thread is not suspected here: the game still runs frames (the heartbeat is
            // fresh), so it is drawing the loading screen, not doing the loading. Frame limiters
            // and hooks on the frame loop would look guilty for no reason.
            Evidence(Format(L"the main thread keeps running frames (%.0f%% CPU), mostly in %s", main.cpuPercent,
                            ModuleLabel(main.attributed).c_str()));

            // Tasks that started long ago and are still running.
            for (const auto& task : s_.tasks) {
                if (!task.startQpc || task.threadId == main.tid || s_.Seconds(task.startQpc, s_.captureQpc) < 5.0)
                    continue;
                SuspectTask(task, Confidence::kMedium, ThreadLabel(task.threadId));
                if (seen.insert(task.threadId).second) {
                    loadingThreads_.push_back(task.threadId);
                    v_.path.push_back(task.threadId);
                }
            }

            // Busy threads: loading that never ends is often a thread that never stops working.
            std::vector<const ThreadSummary*> busy;
            for (const auto& ts : v_.threads) {
                if (ts.tid != main.tid && ts.running && !seen.count(ts.tid))
                    busy.push_back(&ts);
            }
            std::sort(busy.begin(), busy.end(), [](auto* a, auto* b) { return a->cpuPercent > b->cpuPercent; });
            for (const ThreadSummary* ts : busy) {
                loadingThreads_.push_back(ts->tid);
                ExplainThread(ts->tid, false, 1, seen);
            }

            bool fileStall = false;
            for (const auto& ts : v_.threads) {
                if (seen.count(ts.tid) || ts.running)
                    continue;
                const bool gameThread = KindAt(ts.startModule) == ModuleKind::kGame;
                if (ts.wait == WaitKind::kFileIo && ts.waitingShare >= 0.9) {
                    fileStall = true;
                    Evidence(Format(L"%s sat in file I/O (%s) for the whole capture", ThreadLabel(ts.tid).c_str(), ts.waitFunction.c_str()));
                    AddSuspect(ts.attributed, Confidence::kLow, Format(L"%s waits for a file operation it started", ThreadLabel(ts.tid).c_str()));
                    loadingThreads_.push_back(ts.tid);
                    v_.path.push_back(ts.tid);
                    seen.insert(ts.tid);
                } else if (gameThread && Blameable(ts.attributed)) {
                    AddSuspect(ts.attributed, Confidence::kLow,
                               Format(L"game thread %u is waiting inside this DLL's code%s", ts.tid, InBrackets(ts.waitFunction).c_str()));
                    Evidence(Format(L"game thread %u waits inside %s", ts.tid, ModuleLabel(ts.attributed).c_str()));
                    loadingThreads_.push_back(ts.tid);
                    v_.path.push_back(ts.tid);
                    seen.insert(ts.tid);
                }
            }

            for (const auto& lock : s_.locks) {
                if (seen.count(lock.waiterTid))
                    continue;
                Evidence(Format(L"%s retries a lock held by %s", ThreadLabel(lock.waiterTid).c_str(), ThreadLabel(lock.ownerTid).c_str()));
                loadingThreads_.push_back(lock.ownerTid);
                ExplainLockOwner(lock, lock.inGameData, 1, seen);
            }

            if (!v_.suspects.empty()) {
                v_.summary = Format(L"The loading screen has been up for %.0f s. The threads doing the loading are stuck in "
                                    L"mod code, listed below.",
                                    s_.loadingScreenSeconds);
            } else if (fileStall) {
                v_.summary = Format(L"The loading screen has been up for %.0f s and a thread is stuck reading or writing a "
                                    L"file. That is usually antivirus scanning, a failing or network drive, or the mod "
                                    L"manager's virtual file system.",
                                    s_.loadingScreenSeconds);
                v_.advice.push_back(L"Add the game and mod manager folders to the antivirus exclusions and check the drive's health.");
            } else {
                v_.summary = Format(L"The loading screen has been up for %.0f s and no thread is running a mod's code. The "
                                    L"records the game was loading are listed below; a broken record or a damaged save "
                                    L"is the usual cause.",
                                    s_.loadingScreenSeconds);
                noModLoading_ = true;
            }
            v_.advice.push_back(L"Try loading an earlier save, or loading into a different place (coc to another cell from the main menu).");
            v_.advice.push_back(L"If the same place never loads, disable the plugins named under Records involved one at a time.");
            if (s_.game == Game::kStarfield)
                v_.advice.push_back(L"If this happened when opening the Creations menu, delete %localappdata%\\Starfield\\ContentCatalog.txt so Starfield rebuilds it.");
        }

        void Analyzer::AddRecords(std::uint32_t tid, std::size_t max, const std::wstring& why, bool mayBeMedium)
        {
            const ThreadData*    t = s_.Thread(tid);
            const ThreadSummary* ts = Summary(tid);
            if (!t || t->forms.empty())
                return;
            const double count = static_cast<double>(std::max<std::size_t>(t->samples.size(), 1));
            std::size_t  added = 0;
            for (const FormRef& ref : t->forms) {
                if (added >= max)
                    break;
                const FormInfo& form = s_.forms[static_cast<std::size_t>(ref.form)];
                if (form.className == L"PlayerCharacter")
                    continue;  // on nearly every game thread's stack; says nothing
                const double share = ref.samples / count;
                // A busy thread moves on quickly, so a record in a sixth of its samples still matters; a
                // waiting thread shows everything in every sample.
                if (share < (ts && ts->running ? 0.15 : 0.3))
                    continue;
                Confidence confidence = Confidence::kLow;
                if (mayBeMedium && ts && ts->running && share >= 0.9 && ref.offset <= 0x100)
                    confidence = Confidence::kMedium;
                ++added;
                bool merged = false;
                for (auto& lead : v_.records) {
                    if (lead.form == ref.form) {
                        lead.confidence = std::max(lead.confidence, confidence);
                        lead.share = std::max(lead.share, share);
                        merged = true;
                        break;
                    }
                }
                if (!merged) {
                    v_.records.push_back({ ref.form, tid, share, confidence,
                                           Format(L"%s (%s, %.0f%% of its samples)", why.c_str(), ThreadLabel(tid).c_str(), share * 100),
                                           ref.offset });
                }
            }
        }

        void Analyzer::CollectRecords()
        {
            const std::uint32_t main = s_.mainThreadId;
            const std::wstring& k = v_.kind;
            if (k == L"main_thread_loop_in_game") {
                AddRecords(main, 5, L"the main thread's loop was working on it", true);
            } else if (k == L"engine_wait" || k == L"engine_lock_wait" || k == L"main_waits_for_thread" || k == L"task_queue_locked") {
                for (const std::uint32_t tid : v_.path) {
                    if (tid != main)
                        AddRecords(tid, 3, L"a thread the main thread waits for was working on it", true);
                }
                AddRecords(main, 3, L"the main thread was working on it", false);
            } else if (k == L"job_never_finishes" || k == L"lock_in_freed_memory" || k == L"face_morph_lock" || k == L"archive_cut_short") {
                for (const std::uint32_t tid : v_.path) {
                    if (tid != main)
                        AddRecords(tid, 3, L"the stuck code was working on it", true);
                }
            } else if (k == L"endless_loading") {
                for (const std::uint32_t tid : loadingThreads_)
                    AddRecords(tid, 4, L"a thread that is part of the loading was working on it", true);
                for (const std::uint32_t tid : v_.path) {
                    if (tid != main)
                        AddRecords(tid, 3, L"a thread that is part of the loading was working on it", true);
                }
                AddRecords(main, 3, L"the main thread was working on it", false);
            } else if (k == L"deadlock") {
                for (const std::uint32_t tid : v_.path)
                    AddRecords(tid, 3, L"a thread in the deadlock was working on it", false);
            } else if (k != L"gpu_wait" && k != L"no_data" && k != L"startup_data_load") {
                AddRecords(main, 3, L"the main thread was working on it", false);
            }
            // A reference's base object and cell are shown with the reference.
            std::set<int> shownWithReference;
            for (const auto& lead : v_.records) {
                const FormInfo& form = s_.forms[static_cast<std::size_t>(lead.form)];
                if (form.baseForm >= 0)
                    shownWithReference.insert(form.baseForm);
                if (form.cell >= 0)
                    shownWithReference.insert(form.cell);
            }
            std::erase_if(v_.records, [&](const RecordLead& lead) { return shownWithReference.count(lead.form) > 0; });
            std::stable_sort(v_.records.begin(), v_.records.end(), [](const RecordLead& a, const RecordLead& b) {
                if (a.confidence != b.confidence)
                    return a.confidence > b.confidence;
                if (a.share != b.share)
                    return a.share > b.share;
                return a.offset < b.offset;
            });
            if (v_.records.size() > 10)
                v_.records.resize(10);
            if (k == L"endless_loading" && v_.suspects.empty() && v_.records.empty() && noModLoading_) {
                // Fallout 4 loads on worker threads: when none was inside a record, there is no list to point at.
                v_.summary = Format(L"The loading screen has been up for %.0f s and no thread is running a mod's code or "
                                    L"working on a game record. A damaged save or a broken record that loads later is the "
                                    L"usual cause.",
                                    s_.loadingScreenSeconds);
                std::erase_if(v_.advice, [](const std::wstring& a) { return a.find(L"Records involved") != std::wstring::npos; });
                v_.advice.push_back(L"If the same place never loads, disable recently added plugins that change that area.");
            }
            // Low-confidence records are only bystanders on the stack; they get no advice of their own.
            if (!v_.records.empty() && v_.records.front().confidence >= Confidence::kMedium) {
                v_.advice.push_back(s_.game == Game::kStarfield
                                        ? L"Records involved: open them in SF1Edit (xEdit) and check the plugin that last changed them "
                                          L"for errors or missing masters; disabling that plugin is the quickest test."
                                        : L"Records involved: open them in xEdit (SSEEdit / FO4Edit / SF1Edit) and check the plugin that last "
                                          L"changed them for errors; disabling that plugin is the quickest test.");
            }
        }

        // --- crashes ----------------------------------------------------------------------------------------------------

        constexpr std::uint32_t kAccessViolation = 0xC0000005, kHeapCorruption = 0xC0000374, kStackOverflow = 0xC00000FD,
                                kFastFail = 0xC0000409, kFailFastException = 0xC0000602, kCppException = 0xE06D7363,
                                kFatalAppExit = 0x40000015, kInvalidCrtParameter = 0xC0000417;

        std::wstring FastFailText(std::uint64_t subcode)
        {
            switch (subcode) {
            case 2: return L"a fast fail: a stack buffer overrun (the /GS check found code that wrote past a local array)";
            case 3: return L"a fast fail: a corrupted list entry (memory around it was overwritten)";
            case 5: return L"a fast fail: an invalid argument to a C runtime function";
            case 7: return L"a fast fail: the C runtime ended the game (abort or std::terminate)";
            case 10: return L"a fast fail: a call through a damaged function pointer (Control Flow Guard)";
            case 14: return L"a fast fail: a broken reference count";
            case 27: return L"a fast fail: an exception inside the heap manager";
            case 28: return L"a fast fail: a lock in a broken state";
            case 42: return L"a fast fail: corrupted heap memory";
            default: return Format(L"a fast fail (code %llu): code ended the game at once after finding a broken state",
                                   static_cast<unsigned long long>(subcode));
            }
        }

        // A crash's code in plain words, with what its parameters add (an access violation's address and kind of access).
        std::wstring CrashCodeText(std::uint32_t code, const std::vector<std::uint64_t>& p, std::uint32_t source)
        {
            switch (code) {
            case kAccessViolation:
                if (p.size() >= 2)
                    return Format(L"an access violation %s 0x%llx%s", p[0] == 1 ? L"writing to" : p[0] == 8 ? L"running code at" : L"reading from",
                                  static_cast<unsigned long long>(p[1]), p[1] < 0x10000 ? L" (a null pointer)" : L"");
                return L"an access violation";
            case kHeapCorruption: return L"heap corruption: the memory manager found a damaged or twice-freed block";
            case kStackOverflow: return L"a stack overflow: a function called itself without end, or used too much stack";
            case kFastFail: return p.empty() ? std::wstring(L"a fast fail: code ended the game at once after finding a broken state")
                                             : FastFailText(p[0]);
            case kFailFastException: return L"a fail-fast exception: code ended the game on purpose after finding a broken state";
            case kCppException: return L"a C++ exception that nothing caught";
            case kFatalAppExit:
                return source == static_cast<std::uint32_t>(CrashSource::kPureCall)
                           ? L"a pure virtual function call: a virtual function was called on an object that was destroyed or not fully built"
                           : L"abort(): the C runtime ended the game (std::terminate, a failed check or an explicit abort)";
            case kInvalidCrtParameter: return L"an invalid parameter passed to a C runtime function";
            case 3: return L"abort(): the C runtime ended the game (exit code 3)";
            case 0x80000003: return L"a breakpoint: a debug check left in the code";
            case 0xC000001D: return L"an illegal instruction: this processor lacks it, or the code jumped into data";
            case 0xC0000096: return L"a privileged instruction";
            case 0xC0000094: return L"an integer division by zero";
            case 0xC0000006: return L"an in-page error: Windows could not read part of a file the game had mapped (disk or network)";
            case 0xC0000135: return L"a DLL the game needs was not found";
            case 0xC0000142: return L"a DLL failed to start";
            default: return Format(L"exception 0x%08X", code);
            }
        }

        enum class LoggerSees
        {
            kYes,
            kNo,
            kUnknown,
        };

        // Whether a crash logger that is loaded gets to log a crash that reached Dump Diver this way. A fast fail reaches no
        // handler in the game. Crash Logger SSE logs only exceptions no handler took (lab: no log for heap corruption, a
        // stack overflow, the C runtime's errors or a fast fail); Tullius CTD Logger also dumps heap corruption and stack
        // overflows, but not the C runtime's errors; Buffout 4 Redux has its own C runtime handlers (what its vectored
        // handler logs is not known). Of the other loggers only an exception no handler took is known to be logged.
        LoggerSees CrashLoggerSees(const std::wstring& name, CrashSource source)
        {
            if (source == CrashSource::kWer)
                return LoggerSees::kNo;
            const bool unhandled = source == CrashSource::kUnhandled;
            if (EqualsI(name, L"CrashLogger.dll") || EqualsI(name, L"Trainwreck.dll") || EqualsI(name, L"StarfieldEngineFixes.dll"))
                return unhandled ? LoggerSees::kYes : LoggerSees::kNo;
            if (EqualsI(name, L"SkyrimDiag.dll"))
                return unhandled || source == CrashSource::kVectored ? LoggerSees::kYes : LoggerSees::kNo;
            if (EqualsI(name, L"Buffout4Redux.dll"))
                return source == CrashSource::kVectored ? LoggerSees::kUnknown : LoggerSees::kYes;
            return unhandled ? LoggerSees::kYes : LoggerSees::kUnknown;
        }

        const wchar_t* CrashShortName(std::uint32_t code, std::uint32_t source)
        {
            switch (code) {
            case kAccessViolation: return L"access violation";
            case kHeapCorruption: return L"heap corruption";
            case kStackOverflow: return L"stack overflow";
            case kFastFail:
            case kFailFastException: return L"fast fail";
            case kCppException: return L"uncaught C++ exception";
            case kFatalAppExit: return source == static_cast<std::uint32_t>(CrashSource::kPureCall) ? L"pure virtual call" : L"abort";
            case kInvalidCrtParameter: return L"invalid parameter";
            case 3: return L"abort";
            default: return L"exception";
            }
        }

        Verdict Analyzer::Run()
        {
            for (const auto& t : s_.threads) {
                index_[t.tid] = v_.threads.size();
                v_.threads.push_back(Summarize(t));
            }
            Context();

            if (s_.reason == CaptureReason::kCrash || s_.reason == CaptureReason::kGameEnded) {
                if (s_.reason == CaptureReason::kCrash)
                    Crash();
                else
                    GameEnded();
                Finish();
                return v_;
            }

            const ThreadData* main = s_.Thread(s_.mainThreadId);
            if (!main || main->samples.empty()) {
                v_.kind = L"no_data";
                v_.title = L"The main thread could not be sampled";
                v_.summary = L"Dump Diver could not read the main thread, so it cannot say what the game was doing.";
                Finish();
                return v_;
            }
            const ThreadSummary mainSummary = *Summary(main->tid);
            v_.path.push_back(main->tid);

            if (s_.reason == CaptureReason::kEndlessLoading) {
                EndlessLoading(mainSummary);
            } else if (s_.reason == CaptureReason::kManual && !s_.windowHung && s_.heartbeatAgeSeconds < 2.0) {
                v_.kind = L"not_frozen";
                v_.title = L"The game was running normally";
                v_.summary = L"This manual capture was taken while the game still answered. It shows what each thread "
                             L"was doing at that moment; nothing in it is a fault by itself.";
                Evidence(Format(L"the main thread used %.0f%% CPU, mostly in %s", mainSummary.cpuPercent,
                                ModuleLabel(mainSummary.attributed).c_str()));
            } else if (!CheckDialog(mainSummary) && !CheckCrashLoggerDump(mainSummary)) {
                if (mainSummary.running)
                    MainRunning(mainSummary);
                else
                    MainWaiting(mainSummary);
            }
            JobLists();
            FaceMorphLocks();
            StartupDataLoad();
            ArchiveCutShort();
            FreedLocks();
            LockWaiters();
            SafetyNet();
            CollectRecords();
            Finish();
            return v_;
        }

        // A game job list a thread waits for that still holds a job no thread has taken, unchanged over the capture:
        // the job was added after the job threads had finished the list (or its hand-out was lost), so nothing will run
        // it and the waiting thread never goes on. The job's code names its DLL; the job's record is a lead.
        void Analyzer::JobLists()
        {
            if (v_.kind == L"not_frozen" || v_.kind == L"no_data")
                return;
            for (const auto& list : s_.jobLists) {
                if (!list.confirmed || list.pending <= 0)
                    continue;
                const bool           onPath = std::find(v_.path.begin(), v_.path.end(), list.threadId) != v_.path.end();
                const ThreadSummary* waiter = Summary(list.threadId);
                if (!onPath && list.threadId != s_.mainThreadId && !(waiter && waiter->running))
                    continue;
                // The closing entry and stage markers are not jobs (their argument is in the game's own data).
                const JobEntry* first = nullptr;
                for (const auto& entry : list.notHandedOut) {
                    if (!IsMarker(entry)) {
                        first = &entry;
                        break;
                    }
                }
                if (!first) {
                    UnfinishedJobs(list);  // every job was handed out; one never finished
                    break;
                }
                const JobEntry& job = *first;
                const int       module = s_.ModuleAt(job.function);
                std::wstring    on;
                if (job.form >= 0) {
                    const FormInfo& f = s_.forms[static_cast<std::size_t>(job.form)];
                    on = Format(L" for %s %08X", f.className.c_str(), f.formId);
                }
                Evidence(Format(L"%s waits for a game job list: %u of its %u jobs were handed out to job threads and %lld never "
                                L"finished; job %u (%s%s) was never handed out, so no thread will run it",
                                ThreadLabel(list.threadId).c_str(), list.handedOut, list.count, static_cast<long long>(list.pending),
                                list.handedOut + 1, WithLabel(job.function).c_str(), on.c_str()));
                if (Blameable(module))
                    AddSuspect(module, Confidence::kHigh,
                               L"a job it put in the game's job list is never run, and the game waits for that list");
                if (job.form >= 0) {
                    bool known = false;
                    for (auto& lead : v_.records) {
                        if (lead.form == job.form) {
                            lead.confidence = std::max(lead.confidence, Confidence::kMedium);
                            known = true;
                        }
                    }
                    if (!known)
                        v_.records.push_back({ job.form, list.threadId, 1.0, Confidence::kMedium,
                                               L"the job that is never run works on it", 0 });
                }
                if (v_.suspects.empty() || v_.suspects.front().confidence < Confidence::kMedium) {
                    v_.kind = L"job_never_run";
                    v_.title = L"A game job is never run";
                    v_.summary = L"The game waits for a list of jobs in its own job system, and one job in it is never handed to "
                                 L"a thread: it was most likely added after the job threads had finished the list. Something "
                                 L"added work to the game's update at the wrong moment, usually from another thread. The stuck "
                                 L"job runs the game's own code, so no mod can be named from this capture.";
                    v_.advice.insert(v_.advice.begin(),
                                     L"If it happens again with the same kind of record (see Records involved), test without mods "
                                     L"that change those records or act on them from their own threads (physics, animation, AI and "
                                     L"spawn mods).");
                }
                break;  // the first such list explains the freeze
            }
        }
    }

        bool Analyzer::IsMarker(const JobEntry& job) const
        {
            const int m = s_.ModuleAt(job.argument);
            return m >= 0 && KindAt(m) == ModuleKind::kGame;
        }

        const LockWait* Analyzer::LockWaitOf(std::uint32_t tid) const
        {
            for (const auto& w : s_.lockWaits) {
                if (w.threadId == tid)
                    return &w;
            }
            return nullptr;
        }

        double Analyzer::TimerSpinShare(const ThreadData& t, int module) const
        {
            if (module < 0 || t.samples.empty())
                return 0;
            std::size_t n = 0;
            for (const auto& sample : t.samples) {
                if (sample.frames.size() < 2 || s_.ModuleAt(sample.frames[1]) != module)
                    continue;
                const auto it = s_.symbols.find(sample.frames[0]);
                if (it == s_.symbols.end())
                    continue;
                const std::wstring& top = it->second;
                if (ContainsI(top, L"QueryPerformanceCounter") || ContainsI(top, L"GetTickCount") ||
                    ContainsI(top, L"QueryInterruptTime") || ContainsI(top, L"GetSystemTimePreciseAsFileTime"))
                    ++n;
            }
            return static_cast<double>(n) / static_cast<double>(t.samples.size());
        }

        // The game handed a crash over: what happened and where, the mod whose code it was in (or the nearest one below it
        // on the crashing thread), and the records the crashing code was working on.
        void Analyzer::Crash()
        {
            const CrashInfo&   c = s_.crash;
            const std::wstring what = CrashCodeText(c.code, c.parameters, c.source);
            const auto         source = static_cast<CrashSource>(c.source);
            v_.kind = L"crash";
            v_.title = Format(L"The game crashed: %s", CrashShortName(c.code, c.source));
            if (std::find(v_.path.begin(), v_.path.end(), c.threadId) == v_.path.end())
                v_.path.push_back(c.threadId);
            const std::wstring label = GameLabel(s_, c.address);
            const bool         invalidCodeAddress = c.code == kAccessViolation && c.address < 0x10000;
            std::uint64_t      callerAddress = 0;
            std::wstring       callerLabel;
            const ThreadSummary* ts = Summary(c.threadId);
            if (invalidCodeAddress && ts) {
                for (const std::uint64_t frame : ts->stack) {
                    if (frame >= 0x10000) {
                        callerAddress = frame;
                        callerLabel = GameLabel(s_, frame);
                        break;
                    }
                }
            }
            const std::wstring where =
                invalidCodeAddress && callerAddress
                    ? Format(L"%s (invalid function pointer called from %s%s)", Sym(c.address).c_str(), Sym(callerAddress).c_str(),
                             callerLabel.empty() ? L"" : (L" [" + callerLabel + L"]").c_str())
                    : Sym(c.address) + (label.empty() ? std::wstring() : L" (" + label + L")");
            std::wstring who = ThreadLabel(c.threadId);
            if (!who.empty())
                who[0] = static_cast<wchar_t>(towupper(who[0]));

            // Where the problem was only found, not made: the heap's own checks, a fast fail for damaged memory.
            const std::uint64_t subcode = c.parameters.empty() ? ~0ull : c.parameters[0];
            const bool foundOnly = c.code == kHeapCorruption || (c.code == kFastFail && (subcode == 3 || subcode == 27 || subcode == 42));
            const int            faultModule = s_.ModuleAt(c.address);
            int                  nearest = -1;
            std::size_t          depth = 0;
            if (Blameable(faultModule)) {
                nearest = faultModule;
            } else if (ts) {
                for (std::size_t i = 0; i < ts->stack.size() && nearest < 0; ++i) {
                    const int m = s_.ModuleAt(ts->stack[i]);
                    if (Blameable(m)) {
                        nearest = m;
                        depth = i;
                    }
                }
            }

            // Graphics / upscaler / DirectStorage / Bink / engine subsystem detection when no mod DLL sits on the stack.
            bool         graphicsCrash = false;
            bool         dlssFrameGen = false;
            bool         fsrCrash = false;
            std::wstring upscalerModule;
            if (nearest < 0 && !foundOnly) {
                const auto inspectModule = [&](int m) {
                    if (m < 0)
                        return;
                    const Module& mod = s_.modules[static_cast<std::size_t>(m)];
                    if (mod.kind == ModuleKind::kGraphics)
                        graphicsCrash = true;
                    if (mod.kind == ModuleKind::kGameLibrary && IsUpscalerLibrary(mod.name)) {
                        graphicsCrash = true;
                        if (upscalerModule.empty() || IsDlssFrameGen(mod.name))
                            upscalerModule = mod.name;
                        dlssFrameGen |= IsDlssFrameGen(mod.name);
                        fsrCrash |= IsFsrLibrary(mod.name);
                    }
                };
                inspectModule(faultModule);
                if (ts) {
                    for (std::size_t i = 0; i < ts->stack.size() && i < 14; ++i)
                        inspectModule(s_.ModuleAt(ts->stack[i]));
                }
            }
            const bool weaponDebrisCrash =
                nearest < 0 && !foundOnly && s_.game == Game::kFallout4 && faultModule >= 0 &&
                (EqualsI(s_.modules[static_cast<std::size_t>(faultModule)].name, L"flexRelease_x64.dll") ||
                 EqualsI(s_.modules[static_cast<std::size_t>(faultModule)].name, L"flexExtRelease_x64.dll") ||
                 StartsWithI(s_.modules[static_cast<std::size_t>(faultModule)].name, L"cudart64_"));
            const bool directStorageCrash =
                nearest < 0 && !foundOnly && faultModule >= 0 &&
                (EqualsI(s_.modules[static_cast<std::size_t>(faultModule)].name, L"dstorage.dll") ||
                 EqualsI(s_.modules[static_cast<std::size_t>(faultModule)].name, L"dstoragecore.dll"));
            const bool binkCrash =
                nearest < 0 && !foundOnly && faultModule >= 0 &&
                (EqualsI(s_.modules[static_cast<std::size_t>(faultModule)].name, L"bink2w64.dll") ||
                 EqualsI(s_.modules[static_cast<std::size_t>(faultModule)].name, L"binkw64.dll"));

            bool precombineObject = false;
            if (s_.game == Game::kFallout4 && nearest < 0) {
                auto isPrecombineClass = [](const std::wstring& cls) {
                    return cls == L"BSMultiStreamInstanceTriShape" || cls == L"BSPreCulledObjects" ||
                           cls == L"BGSCombinedCellGeometryDB" || ContainsI(cls, L"CombinedGeometry");
                };
                for (const auto& r : c.registers)
                    precombineObject |= isPrecombineClass(r.className);
                for (const auto& o : c.stackObjects)
                    precombineObject |= isPrecombineClass(o.className);
            }

            std::wstring activeLabel = !label.empty() ? label : callerLabel;
            if (activeLabel.empty() && ts && nearest < 0) {
                for (std::size_t i = 0; i < ts->stack.size() && i < 4 && activeLabel.empty(); ++i)
                    activeLabel = GameLabel(s_, ts->stack[i]);
            }

            std::wstring explanation;
            bool         dataLead = false;  // no mod on the stack: the file it read and the records are the leads
            if (nearest >= 0 && nearest == faultModule && !foundOnly) {
                const bool runtime = source == CrashSource::kAbort || source == CrashSource::kPureCall || source == CrashSource::kInvalidParameter;
                AddSuspect(nearest, Confidence::kMedium,
                           runtime ? L"its code made the call that ended the game (the C runtime's error handler was called from it)"
                                   : L"the crash happened in its own code");
                explanation = Format(L"The crash happened in %s's code.", ModuleLabel(nearest).c_str());
            } else if (nearest >= 0) {
                AddSuspect(nearest, Confidence::kLow,
                           nearest == faultModule ? L"its code was running when the damage was found (not necessarily what made it)"
                                                  : Format(L"its code called into the code that crashed (%zu frames below the crash)", depth));
                explanation = nearest == faultModule
                                  ? Format(L"%s's code was running when the damage was found; what damaged the memory ran earlier.",
                                           ModuleLabel(nearest).c_str())
                                  : Format(L"No mod's code was running at the crash itself; %s is the nearest mod below it on the stack.",
                                           ModuleLabel(nearest).c_str());
            } else if (dlssFrameGen) {
                explanation = Format(L"The crash happened inside NVIDIA DLSS Frame Generation (%s) and DirectX 12. No gameplay mod's "
                                     L"code is on the crashing thread's stack: the cause is on the graphics / Frame Generation side.",
                                     upscalerModule.c_str());
            } else if (fsrCrash) {
                explanation = Format(L"The crash happened inside AMD FidelityFX / FSR (%s) and the graphics pipeline. No gameplay mod's "
                                     L"code is on the crashing thread's stack: the cause is on the graphics / upscaler side.",
                                     upscalerModule.c_str());
            } else if (!upscalerModule.empty()) {
                explanation = Format(L"The crash happened inside the upscaler / Streamline graphics layer (%s). No gameplay mod's code "
                                     L"is on the crashing thread's stack: the cause is on the graphics side.",
                                     upscalerModule.c_str());
            } else if (graphicsCrash) {
                explanation = L"The crash happened inside the graphics driver or Direct3D, with no gameplay mod on the crashing thread's "
                              L"stack: the cause is on the graphics side (driver, shader cache, overclock, or an upscaler / overlay).";
            } else if (weaponDebrisCrash) {
                explanation = Format(L"The crash happened inside NVIDIA Flex (%s), which Fallout 4 uses for Weapon Debris. "
                                     L"This is a known crash on modern NVIDIA GPUs (RTX 20/30/40/50 series) and is not caused by a gameplay mod.",
                                     s_.modules[static_cast<std::size_t>(faultModule)].name.c_str());
            } else if (directStorageCrash) {
                explanation = L"The crash happened inside DirectStorage while streaming game data from disk, with no mod DLL on the stack.";
            } else if (binkCrash) {
                explanation = L"The crash happened inside the Bink video decoder, usually from a broken or incompatible video / intro replacer mod.";
            } else {
                explanation = invalidCodeAddress
                                  ? L"The code jumped to a null or invalid function pointer (often a damaged virtual table, a missing "
                                    L"hook target, or bad record data), with no mod DLL on the stack"
                                  : L"No mod's code is on the crashing thread's stack: the crash is in the game or Windows itself, often "
                                    L"from bad data a mod left behind";
                dataLead = true;
            }

            // A loose file the crashing thread was reading (its stream object on the stack or in a register, named at
            // capture): the data the game choked on is often in it.
            std::wstring file;
            for (const auto& o : c.stackObjects) {
                if (file.empty() && o.className.ends_with(L"LooseFileStream"))
                    file = o.objectName;
            }
            for (const auto& r : c.registers) {
                if (file.empty() && r.className.ends_with(L"LooseFileStream"))
                    file = r.objectName;
            }

            Evidence(Format(L"the crash was handed over by %s", source == CrashSource::kWer ? L"Windows Error Reporting (Dump Diver's WER module)"
                                                                 : source == CrashSource::kVectored ? L"the first vectored handler"
                                                                 : source == CrashSource::kUnhandled ? L"the unhandled-exception filter, before any crash logger's"
                                                                                                     : L"the C runtime's error handler"));
            if (invalidCodeAddress && callerAddress)
                Evidence(Format(L"the crashing thread jumped to invalid code address %s from %s", Sym(c.address).c_str(),
                                WithLabel(callerAddress).c_str()));
            if (dlssFrameGen)
                Evidence(Format(L"NVIDIA DLSS Frame Generation (%s) is on the crashing thread's stack", upscalerModule.c_str()));
            else if (!upscalerModule.empty())
                Evidence(Format(L"upscaler / graphics library %s is on the crashing thread's stack", upscalerModule.c_str()));
            else if (graphicsCrash && faultModule >= 0)
                Evidence(Format(L"the crash happened inside graphics module %s", s_.modules[static_cast<std::size_t>(faultModule)].name.c_str()));
            if (ts) {
                std::wstring frames;
                for (std::size_t i = 0; i < ts->stack.size() && i < 16; ++i) {
                    // for people: the game's own frames with their function name where this build has one
                    const auto named = s_.gameFunctions.find(ts->stack[i]);
                    const int  m = named != s_.gameFunctions.end() ? s_.ModuleAt(ts->stack[i]) : -1;
                    frames += (i ? L" <- " : L"") + (m >= 0 ? s_.modules[static_cast<std::size_t>(m)].name + L"!" + named->second : Sym(ts->stack[i]));
                }
                if (!frames.empty())
                    Evidence(L"the crashing thread's stack: " + frames);
            }
            if (c.dumpSkipped)
                Evidence(Format(L"%s writes the minidump of this crash; Dump Diver wrote only this report", c.dumpOwner.c_str()));
            for (std::size_t i = 0; i < s_.modules.size(); ++i) {
                const std::wstring& name = s_.modules[i].name;
                if (!IsCrashLoggerModule(name))
                    continue;
                switch (CrashLoggerSees(name, source)) {
                case LoggerSees::kYes:
                    Evidence(Format(L"%s is loaded too and writes its own crash log after this report", name.c_str()));
                    break;
                case LoggerSees::kNo:
                    Evidence(Format(L"%s is loaded too but never sees this kind of crash, so it writes no log of it", name.c_str()));
                    break;
                default:
                    Evidence(Format(L"%s is loaded too and may write its own crash log after this report", name.c_str()));
                    break;
                }
            }
            if (!file.empty())
                Evidence(L"the crashing thread was reading the loose file " + file);
            AddRecords(c.threadId, 4, L"the crashing code was working on it", false);

            if (dataLead) {
                std::wstring leads;
                if (!file.empty())
                    leads = L"the file it was reading: " + file;
                if (!v_.records.empty())
                    leads += (leads.empty() ? L"" : L", and ") + std::wstring(L"the records below");
                explanation += leads.empty() ? L"." : L" (" + leads + L").";
            }
            if (foundOnly)
                explanation += L" Heap damage is found later than it is made, so the code here is usually not what caused it.";
            v_.summary = Format(L"%s crashed with %s, in %s. %s", who.c_str(), what.c_str(), where.c_str(), explanation.c_str());
            if (dlssFrameGen) {
                v_.advice.push_back(L"Turn off DLSS Frame Generation in the Display settings, and update your NVIDIA driver and any Streamline / DLSS mod files.");
                v_.advice.push_back(s_.game == Game::kStarfield
                                        ? L"Test without ReShade, OptiScaler, RenoDX, or overlays (RTSS, Overwolf, Discord), and delete %localappdata%\\Starfield\\Pipeline.cache."
                                        : L"Test without ReShade, OptiScaler, or overlays (RTSS, Overwolf, Discord).");
            } else if (fsrCrash) {
                v_.advice.push_back(L"Turn off FSR3 Frame Generation or change the upscaler from the main menu, and update your graphics driver.");
                v_.advice.push_back(L"Test without ReShade, OptiScaler, or overlays (RTSS, Overwolf, Discord).");
            } else if (graphicsCrash) {
                v_.advice.push_back(L"Update or clean-reinstall the graphics driver (with DDU), and undo any GPU overclock or undervolt.");
                v_.advice.push_back(s_.game == Game::kStarfield
                                        ? L"Delete %localappdata%\\Starfield\\Pipeline.cache to rebuild shaders, and test without ReShade / OptiScaler / Frame Generation / overlays."
                                        : L"Test without ENB / ReShade / upscalers / overlays.");
            } else if (weaponDebrisCrash) {
                v_.advice.push_back(L"Turn off Weapon Debris in Fallout 4's launcher settings, or install Weapon Debris Crash Fix.");
            } else if (directStorageCrash) {
                v_.advice.push_back(L"Verify the game's files in Steam or the Xbox app to replace any damaged .ba2 archive, and make sure the game is installed on a healthy SSD.");
            } else if (binkCrash) {
                v_.advice.push_back(L"Disable any intro-skip, main menu video, or .bk2 video replacer mod and test again.");
            } else if (nearest < 0 && !foundOnly && s_.game == Game::kFallout4) {
                if (activeLabel == L"precombined geometry thread" || precombineObject) {
                    v_.advice.push_back(L"The crash involves Fallout 4 precombined geometry / previs data: check the load order of "
                                        L"Previsibines Repair Pack (PRP) and any cell-editing or settlement-scrapping mods.");
                } else if (activeLabel == L"physics (Havok)") {
                    v_.advice.push_back(L"The crash is inside Havok physics: check recently added mesh, skeleton, ragdoll, or collision mods.");
                } else if (activeLabel == L"audio thread") {
                    v_.advice.push_back(L"The crash is inside Fallout 4's audio thread: test without sound or radio mods and update your audio drivers.");
                }
            } else if (nearest < 0 && !foundOnly && s_.game == Game::kStarfield) {
                if (activeLabel == L"archive index (BA2)" || activeLabel == L"texture streaming (BA2)" || activeLabel == kArchiveRefill) {
                    v_.advice.push_back(L"The crash is inside Starfield's BA2 archive loader: check for a corrupted or incompatible .ba2 archive, "
                                        L"and if you have more than 255 .ba2 archives loaded, install BA2 Limit Fix or unpack small archives.");
                } else if (activeLabel == L"audio (Wwise)") {
                    v_.advice.push_back(L"The crash is inside Starfield's Wwise audio engine: test without sound/radio mods and update your audio drivers.");
                } else if (activeLabel == L"physics (Havok)") {
                    v_.advice.push_back(L"The crash is inside Havok physics: check recently added mesh, skeleton, ragdoll, or collision mods.");
                } else if (activeLabel == L"pointer handle lookup") {
                    v_.advice.push_back(L"The crash is near Starfield's pointer handle lookup: on very large load orders, check whether you are near "
                                        L"the 2,097,151 pointer handle limit (Pointer Handle Limit Fix).");
                }
            }
            if (!file.empty() && nearest < 0)
                v_.advice.push_back(L"Check which mods provide " + file +
                                    L": a broken or mismatched copy of that file is the likeliest cause. In the mod manager, see which "
                                    L"mod wins that file, or which tool generated it.");
            if (nearest < 0 && !v_.records.empty() && s_.game == Game::kStarfield) {
                v_.advice.push_back(L"Check the records listed under Records involved in SF1Edit for missing masters, broken conditions, "
                                    L"or plugins removed mid-save.");
            } else if (nearest < 0 && !v_.records.empty() && s_.game == Game::kFallout4) {
                v_.advice.push_back(L"Check the records listed under Records involved in FO4Edit for missing masters, deleted references, "
                                    L"or broken precombines.");
            }
            v_.advice.push_back(s_.game == Game::kStarfield
                                    ? L"If the game crashes at the same place again, test without the mods named here first. A crash "
                                      L"logger's log (Trainwreck, Starfield Engine Fixes) and the .dmp next to this report show the crash in more detail."
                                : s_.game == Game::kFallout4
                                    ? L"If the game crashes at the same place again, test without the mods named here first. A crash "
                                      L"logger's log (Buffout 4, Addictol, Trainwreck) and the .dmp next to this report show the crash in more detail."
                                    : L"If the game crashes at the same place again, test without the mods named here first. A crash "
                                      L"logger's log (Crash Logger, Buffout 4, Trainwreck) and the .dmp next to this report show the crash in more detail.");
        }

        // The game ended with an error code and handed no crash over: a fast fail with Windows Error Reporting off, a crash
        // before Dump Diver's handlers were in place, or a process killed from outside. Windows' own record (Event 1000)
        // names the faulting module.
        void Analyzer::GameEnded()
        {
            const CrashInfo&   c = s_.crash;
            const std::wstring what = CrashCodeText(c.exitCode, {}, 0);
            v_.kind = L"game_ended";
            v_.title = Format(L"The game closed with an error: %s", CrashShortName(c.exitCode, 0));
            Evidence(Format(L"the game's exit code was 0x%08X: %s", c.exitCode, what.c_str()));
            std::wstring where;
            if (c.eventFound) {
                where = Format(L" Windows recorded the crash in %s %s at offset 0x%llx (code 0x%08X).", c.faultModule.c_str(),
                               c.faultModuleVersion.c_str(), static_cast<unsigned long long>(c.faultOffset), c.eventCode);
                Evidence(Format(L"Windows' Application log (Event 1000): faulting module %s %s, offset 0x%llx, code 0x%08X",
                                c.faultModule.c_str(), c.faultModuleVersion.c_str(), static_cast<unsigned long long>(c.faultOffset),
                                c.eventCode));
                for (std::size_t i = 0; i < s_.modules.size(); ++i) {
                    if (EqualsI(s_.modules[i].name, c.faultModule) && Blameable(static_cast<int>(i)))
                        AddSuspect(static_cast<int>(i), Confidence::kMedium,
                                   Format(L"Windows recorded the crash in its code (offset 0x%llx)", static_cast<unsigned long long>(c.faultOffset)));
                }
            } else {
                where = L" Windows has no record of the crash either.";
                Evidence(L"no Event 1000 for this process in Windows' Application log");
            }
            const bool werOff = (c.errorMode & SEM_NOGPFAULTERRORBOX) != 0;
            if (werOff)
                Evidence(Format(L"the game's error mode (0x%X) turned Windows Error Reporting off, so no handler outside the game could "
                                L"see the crash either", c.errorMode));
            else if (!(c.crashWatch & kCrashWatch_Wer) && (c.exitCode == kFastFail || c.exitCode == kFailFastException))
                Evidence(L"Dump Diver's WER module was not registered for this game, so the fast fail could not be caught");
            if (!c.localDump.empty())
                Evidence(L"Windows wrote a dump of the crash: " + c.localDump);
            const wchar_t* why = c.exitCode == kFastFail || c.exitCode == kFailFastException
                                     ? L" A fast fail ends the game without running any handler inside it."
                                     : L" No handler inside the game ran for it.";
            v_.summary = Format(L"The game ended with %s, and nothing in it could report the crash.%s%s", what.c_str(), why, where.c_str());
            if (werOff)
                v_.advice.push_back(L"Windows Error Reporting is off for the game (its error mode, often set by the program that starts "
                                    L"it). Start the game another way, or without that tool, so the next crash of this kind gets a dump.");
            v_.advice.push_back(L"If it keeps happening, a crash logger's log from the same session may show more; test without the "
                                L"module Windows named first.");
        }

        // What the capture's search found still pointing at the object an overwritten lock sits in (captures from 1.0.4 on).
        // A DLL whose own memory still holds that address, stored among pointers to another class, most likely kept using
        // an object of its own there after the game freed it and reused the memory: it is named. One that keeps it among
        // objects of the same class only uses it. Returns the DLL named with the most confidence, or nothing.
        std::wstring Analyzer::OverwriteReferences(const LockWait& w)
        {
            const std::wstring object = w.objectType.empty() ? L"memory" : w.objectType;
            if (!w.objectType.empty())
                Evidence(Format(L"the lock sits 0x%llx bytes into a %s at %llx",
                                static_cast<unsigned long long>(w.lockAddress - w.objectAddress), w.objectType.c_str(),
                                static_cast<unsigned long long>(w.objectAddress)));
            if (w.scannedBytes || w.moduleReferences || w.heapReferences || w.stackReferences)
                Evidence(Format(L"what still points at it: %u places reached from DLLs' own memory, %u in the heap, %u on thread stacks "
                                L"(%llu MB searched in %.1f s%s)",
                                w.moduleReferences, w.heapReferences, w.stackReferences,
                                static_cast<unsigned long long>(w.scannedBytes >> 20), w.scanMilliseconds / 1000.0,
                                w.scanComplete ? L"" : L", stopped at the time limit"));
            if (!w.formerType.empty())
                Evidence(Format(L"%u of them store it among pointers to %s: the memory most likely held a %s before the game reused it "
                                L"for the %s",
                                w.formerTypeVotes, w.formerType.c_str(), w.formerType.c_str(), object.c_str()));
            std::wstring           culprit;
            Confidence             best = Confidence::kLow;
            std::set<std::wstring> named;
            for (const auto& r : w.references) {
                if (r.place != RefPlace::kModule)
                    continue;
                int m = -1;
                for (std::size_t i = 0; i < s_.modules.size() && m < 0; ++i)
                    m = EqualsI(s_.modules[i].name, r.module) ? static_cast<int>(i) : -1;
                if (m < 0 || !Blameable(m))
                    continue;
                if (!r.heldAmong.empty() && r.heldAmong == w.objectType) {
                    Evidence(Format(L"%s keeps it in %s among other %s objects (%s+0x%llx): it uses objects of this class, which "
                                    L"is no sign that it wrote over this one",
                                    r.module.c_str(), r.how.c_str(), r.heldAmong.c_str(), r.module.c_str(),
                                    static_cast<unsigned long long>(r.moduleOffset)));
                    continue;
                }
                if (!named.insert(r.module).second)
                    continue;
                const Confidence   c = r.heldAmong.empty() ? Confidence::kLow : Confidence::kMedium;
                const std::wstring among = r.heldAmong.empty() ? std::wstring() : L", among pointers to " + r.heldAmong;
                const std::wstring reason =
                    Format(L"still keeps the address of the overwritten %s in %s in its own memory (%s+0x%llx%s)", object.c_str(),
                           r.how.c_str(), r.module.c_str(), static_cast<unsigned long long>(r.moduleOffset), among.c_str());
                AddSuspect(m, c, reason);
                Evidence(r.module + L" " + reason);
                if (culprit.empty() || c > best) {
                    culprit = r.module;
                    best = c;
                }
            }
            return culprit;
        }

        // A thread waits to take a game lock whose memory holds no lock any more: the data around it was freed and the
        // memory reused, so the wait can never end. The code that freed it ran earlier and is in no capture.
        bool Analyzer::FreedLock(std::uint32_t tid, const wchar_t* doing)
        {
            const LockWait* w = LockWaitOf(tid);
            if (!w || !w->readable || w->valid)
                return false;
            const bool decided = !v_.suspects.empty() && v_.suspects.front().confidence >= Confidence::kMedium;
            std::wstring where;
            if (const ThreadSummary* ts = Summary(tid)) {
                for (const std::uint64_t f : ts->stack) {
                    const std::wstring label = GameLabel(s_, f);
                    if (!label.empty() && label != kReadLockWait && label != kWriteLockWait) {
                        where = L" (in " + label + L")";
                        break;
                    }
                }
            }
            Evidence(Format(L"%s%s waits to take a game lock for %s at %llx%s, but that memory holds no lock any more "
                            L"(%08X %08X): other data was written over it, so the wait can never end",
                            ThreadLabel(tid).c_str(), doing, w->forWrite ? L"writing" : L"reading",
                            static_cast<unsigned long long>(w->lockAddress), where.c_str(), static_cast<unsigned>(w->raw),
                            static_cast<unsigned>(w->raw >> 32)));
            const std::wstring culprit = OverwriteReferences(*w);
            if (std::find(v_.path.begin(), v_.path.end(), tid) == v_.path.end())
                v_.path.push_back(tid);
            if (decided)
                return true;
            std::wstring who = ThreadLabel(tid);
            if (!who.empty())
                who[0] = static_cast<wchar_t>(towupper(who[0]));
            const std::wstring inside = w->objectType.empty() ? std::wstring(L"game data") : L"a " + w->objectType;
            const std::wstring bystanders = L" The mods on the stuck thread's call path were only using it when the thread got "
                                            L"stuck; that is no sign that they wrote over it.";
            v_.kind = L"lock_in_freed_memory";
            v_.title = L"A game lock was overwritten";
            if (!culprit.empty()) {
                const std::wstring former = w->formerType.empty() ? std::wstring() : L", stored as a " + w->formerType;
                v_.summary = Format(L"%s waits for a lock inside %s, but something wrote other values over that lock, so it can never "
                                    L"be taken and the game waits forever. %s still keeps the address of that memory in its own "
                                    L"data%s: the likeliest explanation is that it kept writing to an object of its own there after "
                                    L"the game freed it and gave the memory to the %s.%s",
                                    who.c_str(), inside.c_str(), culprit.c_str(), former.c_str(),
                                    w->objectType.empty() ? L"game" : w->objectType.c_str(), bystanders.c_str());
                v_.advice.insert(v_.advice.begin(),
                                 Format(L"Test without %s first: it still holds the address of the memory that was written over. "
                                        L"Its author can use this report (the .dmp keeps the memory that still points there).",
                                        culprit.c_str()));
                return true;
            }
            v_.summary = Format(L"%s waits for a lock inside %s, but something wrote other values over that lock, so it "
                                L"can never be taken and the game waits forever. This is memory corruption: code that wrote "
                                L"to the wrong place (often a mod using the wrong offsets for this game version), or data used "
                                L"after it was freed. The code that wrote it ran earlier and is not in this capture, and no DLL "
                                L"still keeps the address of that memory, so no mod can be named from it; the records below are "
                                L"what the stuck code was working on.%s",
                                who.c_str(), inside.c_str(), bystanders.c_str());
            v_.advice.insert(v_.advice.begin(),
                             L"Something wrote over game data while the game still used it. If it keeps happening with the same "
                             L"records or in the same place, test without the mods that move actors there or change their AI, "
                             L"movement, pathing or animation, starting with any made for another game version.");
            v_.advice.insert(v_.advice.begin() + 1,
                             L"Set FullMemoryDump=1 under [Freeze] in DumpDiver.ini: the next freeze then saves all game memory "
                             L"(several GB), so someone can see what wrote over it.");
            return true;
        }

        // The main thread itself waiting on a lock in freed memory (outside any job list).
        void Analyzer::FreedLocks()
        {
            if (v_.kind == L"not_frozen" || v_.kind == L"no_data" || v_.kind == L"lock_in_freed_memory")
                return;
            // The main thread, or a thread it waits for (a task's thread, a lock holder): every thread on the path.
            const std::vector<std::uint32_t> path = v_.path;  // FreedLock may add to it
            for (const std::uint32_t tid : path) {
                if (FreedLock(tid, L""))
                    break;
            }
        }

        // The main thread waits in the game's code with nothing linked to it, while another thread sits in the game's
        // read/write lock wait, retrying or asleep between tries (a sleeping thread looks idle): the likeliest thing the
        // game waits for.
        void Analyzer::LockWaiters()
        {
            if (v_.kind != L"engine_wait")
                return;
            for (const auto& ts : v_.threads) {
                if (ts.tid == s_.mainThreadId || std::find(v_.path.begin(), v_.path.end(), ts.tid) != v_.path.end())
                    continue;
                std::wstring first;
                bool         inJob = false;
                for (const std::uint64_t f : ts.stack) {
                    const int m = s_.ModuleAt(f);
                    if (m < 0 || KindAt(m) != ModuleKind::kGame)
                        continue;
                    const std::wstring label = GameLabel(s_, f);
                    if (first.empty())
                        first = label.empty() ? L"-" : label;
                    inJob |= label == kJobRunner;
                }
                if (first != kReadLockWait && first != kWriteLockWait)
                    continue;
                if (FreedLock(ts.tid, inJob ? L", running a game job," : L""))
                    continue;
                Evidence(Format(L"%s%s waits to take a game lock for %s (%s) while the main thread waits in the game's code: the "
                                L"likeliest thing the game waits for",
                                ThreadLabel(ts.tid).c_str(), inJob ? L", running a game job," : L"",
                                first == kWriteLockWait ? L"writing" : L"reading",
                                ts.running ? L"retrying" : L"asleep between tries"));
                v_.path.push_back(ts.tid);
            }
        }

        // Every job of the list was handed out, and one never finished: the thread running it is stuck. Finds that
        // thread (by the list's job functions, or in older captures a job thread inside the game's job runner) and says
        // what it waits for.
        void Analyzer::UnfinishedJobs(const JobListWait& list)
        {
            Evidence(Format(L"%s waits for a game job list: every job in it was handed out to job threads, and %lld never finished",
                            ThreadLabel(list.threadId).c_str(), static_cast<long long>(list.pending)));
            if (std::find(v_.path.begin(), v_.path.end(), list.threadId) == v_.path.end())
                v_.path.push_back(list.threadId);
            std::vector<std::uint32_t> runners;
            for (const auto& ts : v_.threads) {
                if (ts.tid == list.threadId)
                    continue;
                bool runs = false;
                for (std::size_t i = 0; i < ts.stack.size() && !runs; ++i) {
                    const std::uint64_t f = ts.stack[i];
                    if (!list.jobCodes.empty()) {
                        for (const std::uint64_t code : list.jobCodes)
                            runs |= f > code && f - code < 0x1000;
                    } else if (i > 0) {
                        runs = GameLabel(s_, f) == kJobRunner;
                    }
                }
                if (runs)
                    runners.push_back(ts.tid);
            }
            bool freed = false;
            for (const std::uint32_t tid : runners) {
                if (std::find(v_.path.begin(), v_.path.end(), tid) == v_.path.end())
                    v_.path.push_back(tid);
                if (FreedLock(tid, L", running one of its jobs,")) {
                    freed = true;
                    continue;
                }
                if (const LockWait* w = LockWaitOf(tid)) {
                    std::uint32_t writer = 0, count = 0;
                    bool          rw = false;
                    const bool    held = DecodeLockFor(s_.game, w->raw, writer, count, rw) && rw;
                    Evidence(Format(L"%s, running one of its jobs, waits to take a game lock for %s at %llx%s",
                                    ThreadLabel(tid).c_str(), w->forWrite ? L"writing" : L"reading",
                                    static_cast<unsigned long long>(w->lockAddress),
                                    held ? (L", held for writing by " + ThreadLabel(writer)).c_str() : L""));
                    std::set<std::uint32_t> seen{ tid };
                    for (const auto& lock : s_.locks) {
                        if (lock.waiterTid == tid)
                            ExplainLockOwner(lock, false, 1, seen);
                    }
                } else if (const ThreadSummary* ts = Summary(tid)) {
                    Evidence(Format(L"%s, running one of its jobs, is %s (%.0f%% CPU), mostly in %s", ThreadLabel(tid).c_str(),
                                    ts->running ? L"busy" : L"waiting", ts->cpuPercent, ModuleLabel(ts->attributed).c_str()));
                }
            }
            if (freed || (!v_.suspects.empty() && v_.suspects.front().confidence >= Confidence::kMedium))
                return;
            v_.kind = L"job_never_finishes";
            v_.title = L"A game job never finishes";
            v_.summary = runners.empty()
                             ? L"The game waits for a list of jobs in its own job system. Every job was handed to a job thread, "
                               L"but one never finished, and the thread running it was not found in the capture."
                             : L"The game waits for a list of jobs in its own job system. Every job was handed to a job thread, "
                               L"but one never finished: the thread running it is stuck (see Threads involved).";
        }

        // A game job thread waiting for work: the first game frame on its stack is the job thread's own loop, so it runs
        // no job and nothing in it will release a lock it still holds.
        bool Analyzer::IdleJobThread(const ThreadSummary& ts) const
        {
            if (ts.running)
                return false;
            for (const std::uint64_t f : ts.stack) {
                const int m = s_.ModuleAt(f);
                if (m < 0 || KindAt(m) != ModuleKind::kGame)
                    continue;
                return GameLabel(s_, f) == kJobThread;
            }
            return false;
        }

        // The main thread mostly waits (see MainRunning) while video memory is full or the game's graphics data has been
        // moved to system memory, and the graphics driver is busy: in the main thread's own samples or on a driver
        // thread. The driver is moving textures and shadow maps in and out of video memory, and frames take seconds.
        bool Analyzer::GpuMemoryStall(const ThreadSummary& main, const ThreadData& t)
        {
            if (s_.videoMemory.empty())
                return false;
            const VideoMemory& card = s_.videoMemory.front();
            const bool          full = VideoMemoryFull(card);
            const bool          moved = card.gameShared >= (256ull << 20);
            if (!full && !moved)
                return false;
            std::size_t inGraphics = 0;
            for (const auto& sample : t.samples) {
                for (const std::uint64_t f : sample.frames) {
                    const int m = s_.ModuleAt(f);
                    if (m < 0)
                        continue;
                    const ModuleKind k = KindAt(m);
                    if (k == ModuleKind::kSystem || k == ModuleKind::kRuntime)
                        continue;  // the leaf frames under it decide
                    inGraphics += k == ModuleKind::kGraphics ? 1 : 0;
                    break;
                }
            }
            const double         graphicsShare = t.samples.empty() ? 0 : static_cast<double>(inGraphics) / static_cast<double>(t.samples.size());
            const ThreadSummary* driver = nullptr;
            for (const auto& ts : v_.threads) {
                if (ts.tid != main.tid && ts.running && ts.cpuPercent >= 50.0 && KindAt(ts.attributed) == ModuleKind::kGraphics &&
                    (!driver || ts.cpuPercent > driver->cpuPercent))
                    driver = &ts;
            }
            if (graphicsShare < 0.2 && !driver)
                return false;

            v_.kind = L"gpu_memory_full";
            v_.title = L"Video memory is full: the graphics driver is moving data";
            Evidence(Format(L"the main thread used only %.0f%% of a core and switched %.0f times a second: it was mostly waiting, "
                            L"not spinning in a loop",
                            main.cpuPercent, main.switchesPerSecond));
            if (graphicsShare >= 0.2)
                Evidence(Format(L"%.0f%% of the main thread's samples were inside the graphics driver or Direct3D", graphicsShare * 100));
            if (driver) {
                Evidence(Format(L"%s is busy in %s (%.0f%% CPU)", ThreadLabel(driver->tid).c_str(), ModuleLabel(driver->attributed).c_str(),
                                driver->cpuPercent));
                v_.path.push_back(driver->tid);
            }
            v_.summary = Format(L"The main thread is drawing the frame but mostly waits (%.0f%% CPU, %.0f switches a second), so it "
                                L"is not looping. Video memory was %s (%.1f of %.1f GB; the game used %.1f GB%s) and the graphics "
                                L"driver was busy. When video memory runs out, the driver keeps moving textures and shadow maps in "
                                L"and out of system memory, and frames take seconds or stall. No gameplay mod can be named from this.",
                                main.cpuPercent, main.switchesPerSecond, full ? L"full" : L"over its limit", Gb(card.dedicatedUsed),
                                Gb(card.dedicatedTotal), Gb(card.gameDedicated),
                                moved ? Format(L" and %.1f GB of its graphics data had been moved to system memory", Gb(card.gameShared)).c_str()
                                      : L"");
            v_.advice.push_back(s_.game == Game::kStarfield
                                    ? L"Lower the video memory load: smaller texture mods (2K instead of 4K), lower texture, shadow "
                                      L"and volumetric lighting quality, and close other programs that use the graphics card."
                                    : L"Lower the video memory load: smaller texture mods (2K instead of 4K), lower shadow map resolution "
                                      L"(iShadowMapResolution) and texture quality, and ENB quality; close other programs that use the graphics card.");
            v_.advice.push_back(L"If the game comes back after a while, it was this stall; if it happens in one place every time, "
                                L"that place needs more video memory than the card has.");
            v_.advice.push_back(L"Update (or roll back) the graphics driver.");
            return true;
        }

        bool IsCreationClubArchive(const std::wstring& lower)
        {
            // Official Creation Club archives: cc<3 author letters><sse|fo4><3 digits>...
            if (lower.size() < 11 || lower[0] != L'c' || lower[1] != L'c')
                return false;
            auto letter = [](wchar_t c) { return c >= L'a' && c <= L'z'; };
            auto digit = [](wchar_t c) { return c >= L'0' && c <= L'9'; };
            const bool gameTag = lower.compare(5, 3, L"sse") == 0 || lower.compare(5, 3, L"fo4") == 0;
            return letter(lower[2]) && letter(lower[3]) && letter(lower[4]) && gameTag &&
                   digit(lower[8]) && digit(lower[9]) && digit(lower[10]);
        }

        bool IsBaseGameArchive(Game game, const std::wstring& name)
        {
            const std::wstring lower = Lower(name);
            if (IsCreationClubArchive(lower))
                return true;
            if (game == Game::kStarfield) {
                return lower.starts_with(L"starfield - ") || lower.starts_with(L"shatteredspace - ") ||
                       lower.starts_with(L"sfbgs") || lower.starts_with(L"oldmars") ||
                       lower.starts_with(L"constellation") || lower.starts_with(L"blueprintships");
            }
            if (game == Game::kFallout4) {
                return lower.starts_with(L"fallout4 - ") || lower.starts_with(L"fallout4_vr - ") ||
                       lower.starts_with(L"dlcrobot - ") || lower.starts_with(L"dlcworkshop01 - ") ||
                       lower.starts_with(L"dlcworkshop02 - ") || lower.starts_with(L"dlcworkshop03 - ") ||
                       lower.starts_with(L"dlccoast - ") || lower.starts_with(L"dlcnukaworld - ") ||
                       lower.starts_with(L"dlcultrahighresolution - ");
            }
            return lower.starts_with(L"skyrim - ") || lower.starts_with(L"skyrim_vr - ") ||
                   lower == L"update.bsa" || lower == L"dawnguard.bsa" || lower == L"hearthfires.bsa" ||
                   lower == L"dragonborn.bsa" || lower == L"_resourcepack.bsa";
        }

        std::wstring ArchivePluginStem(const std::wstring& name)
        {
            const std::wstring lower = Lower(name);
            if (lower.size() <= 4 || (!lower.ends_with(L".bsa") && !lower.ends_with(L".ba2")))
                return {};
            std::wstring stem = name.substr(0, name.size() - 4);
            const std::wstring lowStem = lower.substr(0, lower.size() - 4);
            if (const std::size_t sep = lowStem.rfind(L" - "); sep != std::wstring::npos && sep > 0) {
                const std::wstring tail = lowStem.substr(sep + 3);
                if (tail == L"main" || tail == L"textures" || tail == L"meshes" || tail == L"sounds" ||
                    tail == L"voices" || tail == L"animations" || tail == L"misc" || tail == L"interface" ||
                    tail.starts_with(L"textures") || tail.starts_with(L"meshes") || tail.starts_with(L"voices"))
                    stem.resize(sep);
            }
            return stem;
        }

        // A busy thread unpacks a file from an archive that is shorter than its own contents list (checked on disk at
        // the capture): the game's archive reader does not stop at the end of the file, so it reads for ever and the game
        // waits for it. The archive was cut short (an incomplete download or extraction, a disk that ran full); no mod's
        // code is at fault, the file on disk is.
        void Analyzer::ArchiveCutShort()
        {
            if (v_.kind == L"not_frozen" || v_.kind == L"no_data")
                return;
            if (!v_.suspects.empty() && v_.suspects.front().confidence >= Confidence::kMedium)
                return;
            const FileRead* cut = nullptr;
            for (const auto& f : s_.fileReads) {
                if (f.archiveChecked && f.pastEnd > 0) {
                    cut = &f;
                    break;
                }
            }
            if (!cut)
                return;
            // The archive's file name, and the mod folder it sits in when the mod manager keeps one per mod
            const std::wstring shown = cut->realPath.empty() ? cut->stream : cut->realPath;
            const std::size_t  slash = shown.find_last_of(L"\\/");
            const std::wstring name = slash == std::wstring::npos ? shown : shown.substr(slash + 1);
            const std::wstring gameDir = [&] {
                const std::size_t sep = s_.exePath.find_last_of(L"\\/");
                return sep == std::wstring::npos ? std::wstring() : s_.exePath.substr(0, sep + 1);
            }();
            const std::wstring rawMod = ModNameFromPath(cut->realPath, cut->stream, gameDir);
            const std::wstring mod = EqualsI(rawMod, L"Overwrite") ? std::wstring() : rawMod;
            const bool         baseGame = IsBaseGameArchive(s_.game, name) && mod.empty();
            const std::wstring first = cut->firstPastEnd.empty() ? L"" : L" (" + cut->firstPastEnd + L" among them)";
            const bool         samePath = !cut->stream.empty() && EqualsI(cut->stream, cut->realPath);
            const std::wstring primaryPath = samePath ? cut->realPath : (cut->stream.empty() ? cut->realPath : cut->stream);
            const std::wstring onDisk = (cut->realPath.empty() || samePath) ? L"" : (L", on disk " + cut->realPath);

            v_.kind = L"archive_cut_short";
            v_.title = baseGame ? L"A game archive is cut short" : L"A mod archive is cut short";
            v_.confidence = Confidence::kHigh;
            v_.suspects.clear();
            if (std::find(v_.path.begin(), v_.path.end(), cut->threadId) == v_.path.end())
                v_.path.push_back(cut->threadId);
            Evidence(Format(L"%s reads %s%s: %u of the %u files in its contents list run past the end of the file (%.1f MB)%s",
                            ThreadLabel(cut->threadId).c_str(), primaryPath.c_str(), onDisk.c_str(), cut->pastEnd, cut->entries,
                            static_cast<double>(cut->fileSize) / 1048576.0, first.c_str()));
            if (const ThreadSummary* ts = Summary(cut->threadId))
                Evidence(Format(L"%s is %s (%.0f%% CPU): the game's archive reader keeps reading past the end of that file and never "
                                L"finishes",
                                ThreadLabel(ts->tid).c_str(), ts->running ? L"busy" : L"waiting", ts->cpuPercent));
            const std::wstring fromMod = mod.empty() ? L"" : L" (mod \"" + mod + L"\")";
            v_.summary = Format(L"The game is unpacking a file from %s%s, but that archive is shorter than its own contents list: %u of its "
                                L"%u files run past the end of the file%s. The game's archive reader does not stop at the end of the "
                                L"file, so it keeps reading for ever, and the game waits for it. The archive was cut short: an "
                                L"incomplete download or extraction, or a disk that ran full while installing.",
                                name.c_str(), fromMod.c_str(), cut->pastEnd, cut->entries, first.c_str());
            v_.advice.clear();
            if (!mod.empty()) {
                v_.advice.push_back(Format(L"Download the mod \"%s\" again: delete its downloaded file in the mod manager first, then "
                                           L"install it fresh. Reinstalling from the same download brings the same broken archive back.",
                                           mod.c_str()));
            } else if (baseGame) {
                v_.advice.push_back(Format(L"This is one of the game's own archives: run Steam's \"Verify integrity of game files\" "
                                           L"(or reinstall the game) to replace %s.",
                                           name.c_str()));
            } else {
                const std::wstring stem = ArchivePluginStem(name);
                const std::wstring pluginHint = stem.empty() ? L"" : L" (look for plugin " + stem + L".esp/.esm/.esl)";
                v_.advice.push_back(Format(L"Get %s again: find the mod that installs it%s in your mod manager, delete its old download "
                                           L"first, and download and install it fresh. Reinstalling from the same download brings the "
                                           L"same broken archive back.",
                                           name.c_str(), pluginHint.c_str()));
            }
        }

        // Shaders compiled on worker threads (Community Shaders, ENB) while the main thread waits for them: the helper
        // captures nothing while that goes on, so this only shows in a manual capture or an older one. The mod that asked
        // for the shaders waits for them; it is not stuck.
        bool Analyzer::ShaderCompileOnWorkers()
        {
            const auto compilerAt = [&](std::uint64_t frame, bool activeCpu) {
                const int m = s_.ModuleAt(frame);
                if (m < 0)
                    return false;
                const std::wstring& name = s_.modules[static_cast<std::size_t>(m)].name;
                if (ContainsI(name, L"d3dcompiler") || EqualsI(name, L"dxcompiler.dll") || EqualsI(name, L"dxil.dll"))
                    return true;
                // GPU driver shader compilers (Starfield D3D12 PSOs): require real CPU usage so idle driver threads never match.
                return activeCpu && s_.game == Game::kStarfield && IsShaderCompiler(name);
            };
            int           threads = 0;
            std::wstring  compiler;
            std::set<int> callers;
            for (const auto& t : s_.threads) {
                if (t.tid == s_.mainThreadId || t.samples.empty())
                    continue;
                const ThreadSummary* ts = Summary(t.tid);
                const bool           activeCpu = ts && ts->running && ts->cpuPercent >= 30.0;
                std::size_t          inCompiler = 0;
                for (const auto& sample : t.samples) {
                    const auto at = std::find_if(sample.frames.begin(), sample.frames.end(),
                                                 [&](std::uint64_t frame) { return compilerAt(frame, activeCpu); });
                    if (at == sample.frames.end())
                        continue;
                    ++inCompiler;
                    if (compiler.empty())
                        compiler = s_.modules[static_cast<std::size_t>(s_.ModuleAt(*at))].name;
                    for (auto below = at; below != sample.frames.end(); ++below) {
                        if (const int m = s_.ModuleAt(*below); Blameable(m)) {
                            callers.insert(m);
                            break;
                        }
                    }
                }
                if (inCompiler * 2 >= t.samples.size())
                    ++threads;
            }
            if (threads == 0)
                return false;
            std::wstring forWhom;
            for (const int m : callers)
                forWhom += (forWhom.empty() ? L", for " : L" and ") + ModuleLabel(m);
            v_.kind = L"shader_compile";
            v_.title = L"The game is still compiling shaders";
            Evidence(Format(L"%d thread(s) are compiling shaders in %s%s while the main thread waits", threads, compiler.c_str(),
                            forWhom.c_str()));
            if (s_.game == Game::kStarfield) {
                v_.summary = L"Starfield is compiling DirectX 12 shaders and pipeline state on worker threads, and the main thread waits for "
                             L"them. A first compile, or one after a GPU driver or game update, can take several minutes; it is usually a "
                             L"one-time wait once the cache is saved. Dump Diver writes no freeze report while shaders compile.";
                v_.advice.push_back(L"Let it finish once. If it gets stuck on every start, delete %localappdata%\\Starfield\\Pipeline.cache "
                                    L"and check that the folder can be written.");
            } else {
                v_.summary = L"The game, ENB or Community Shaders compiles shaders on worker threads, and the main thread waits for "
                             L"them. A first compile, or one after an update, can take many minutes; it is usually a one-time wait, "
                             L"as the shaders are kept for the next start. Dump Diver writes no freeze report while shaders compile.";
                v_.advice.push_back(L"Let it finish once. If it happens on every start, check that the shader cache folder of ENB or "
                                    L"Community Shaders can be written, and update them.");
            }
            return true;
        }

        // The game never reached its main loop and the thread that loads the plugins' records is still at work: the main
        // thread only pumps window messages behind the loading screen while it waits. The record that thread works on is
        // the lead (often a patch that no longer matches the mod it patches); a mod hooking that code is only on the path.
        void Analyzer::StartupDataLoad()
        {
            if (s_.reason != CaptureReason::kStartup)
                return;
            if (!v_.suspects.empty() && v_.suspects.front().confidence >= Confidence::kMedium)
                return;
            const ThreadSummary* loader = nullptr;
            for (const auto& ts : v_.threads) {
                if (ts.tid == s_.mainThreadId)
                    continue;
                const bool loads = std::any_of(ts.stack.begin(), ts.stack.end(),
                                               [&](std::uint64_t f) { return GameLabel(s_, f) == kDataLoader; });
                if (loads && (!loader || (ts.running && !loader->running)))
                    loader = &ts;
            }
            if (!loader)
                return;
            const ThreadSummary& ts = *loader;

            v_.kind = L"startup_data_load";
            v_.title = L"The game is stuck loading its data files";
            v_.confidence = Confidence::kLow;
            v_.suspects.clear();
            if (std::find(v_.path.begin(), v_.path.end(), ts.tid) == v_.path.end())
                v_.path.push_back(ts.tid);
            Evidence(Format(L"%s loads the game's data (the plugins' records): it is %s (%.0f%% CPU), mostly in %s", ThreadLabel(ts.tid).c_str(),
                            ts.running ? L"busy" : L"waiting", ts.cpuPercent, ModuleLabel(ts.attributed).c_str()));
            // A mod's own code at the top of that thread is a lead; one that only hooks the game's code below is on the path.
            if (Blameable(ts.attributed)) {
                AddSuspect(ts.attributed, Confidence::kMedium,
                           Format(L"the thread loading the game's data is %s in this DLL's code while the game never reached its main loop",
                                  ts.running ? L"busy" : L"waiting"));
            }
            std::set<int> hooks;
            for (const std::uint64_t f : ts.stack) {
                const int m = s_.ModuleAt(f);
                if (Blameable(m) && m != ts.attributed && hooks.insert(m).second)
                    Evidence(Format(L"%s is on the data loading thread's stack below the game's code: it hooks that code and is on "
                                    L"the call path only, not a cause by itself",
                                    ModuleLabel(m).c_str()));
            }

            AddRecords(ts.tid, 5, L"the data loading thread was working on it", true);
            std::wstring record;
            std::wstring lastFile;
            if (!v_.records.empty() && v_.records.front().form >= 0) {
                const FormInfo& f = s_.forms[static_cast<std::size_t>(v_.records.front().form)];
                record = f.className + Format(L" %08X", f.formId);
                if (!f.files.empty()) {
                    lastFile = f.files.back();
                    record += L" from " + f.files.front() + (f.files.size() > 1 ? L", last changed by " + lastFile : std::wstring());
                }
            }
            v_.summary = Format(L"The game never reached its main loop: the thread that loads the plugins' records is still %s%s, "
                                L"and the main thread only waits for it behind the loading screen. %s",
                                ts.running ? L"busy setting them up" : L"waiting while setting them up",
                                record.empty() ? L"" : (L", working on " + record).c_str(),
                                Blameable(ts.attributed)
                                    ? Format(L"It is running %s's code.", ModuleLabel(ts.attributed).c_str()).c_str()
                                    : (record.empty() ? L"No record it works on could be read."
                                                      : L"A record a mod changed is the likeliest cause: often a patch that does not match "
                                                        L"the version of the mod it patches, or a record pointing at forms that no longer exist."));
            v_.advice.clear();
            if (!lastFile.empty() && !Blameable(ts.attributed))
                v_.advice.push_back(Format(L"Disable %s (it last changed %s) and start the game. If it reaches the main menu, get the "
                                           L"version of it that matches the mods it patches, or check that record in xEdit for errors.",
                                           lastFile.c_str(), record.c_str()));
            v_.advice.push_back(L"A big load order can take a few minutes to load; when the game stays on the first loading screen "
                                L"far longer than that, the loading is stuck rather than slow.");
        }

        // A game bug: the function that adds a face morph's vertex deltas to a head mesh locks the mesh's vertex data,
        // then returns without unlocking it when the morph has more vertices than the mesh (a .tri file made for another
        // mesh). The lock counts the times its owner took it, so the job thread that ran the morph keeps it for good,
        // and the next thread that morphs or draws that face waits for ever. Seen as a thread waiting for a spin lock on
        // the heap while it adds a face morph or locks a mesh's vertex data (or a lock the capture found in a
        // BSDynamicTriShape), held by a game job thread that sits idle waiting for work.
        void Analyzer::FaceMorphLocks()
        {
            if (v_.kind == L"not_frozen" || v_.kind == L"no_data" || s_.game == Game::kFallout4)
                return;
            if (!v_.suspects.empty() && v_.suspects.front().confidence >= Confidence::kMedium)
                return;
            for (const auto& lock : s_.locks) {
                if (lock.readWrite || lock.inGameData || !lock.ownerAlive || lock.ownerTid == lock.waiterTid)
                    continue;
                const ThreadSummary* waiter = Summary(lock.waiterTid);
                const ThreadSummary* owner = Summary(lock.ownerTid);
                if (!waiter || !owner || !IdleJobThread(*owner))
                    continue;
                bool morphing = false;
                bool meshLock = false;
                for (const std::uint64_t f : waiter->stack) {
                    const std::wstring label = GameLabel(s_, f);
                    morphing |= label == kFaceMorph;
                    meshLock |= label == kMeshDataLock;
                }
                if (!morphing && !meshLock && lock.objectClass != L"BSDynamicTriShape")
                    continue;

                const std::wstring object =
                    lock.objectClass.empty() ? L"" : L", in " + lock.objectClass + (lock.objectName.empty() ? L"" : L" " + lock.objectName);
                const std::wstring mesh = lock.objectName.empty() ? L"" : L" " + lock.objectName;
                Evidence(Format(L"%s %s and waits for that mesh's lock at %s%s, held by %s (count %u)", ThreadLabel(waiter->tid).c_str(),
                                morphing ? L"adds a face morph to a head mesh" : L"locks a mesh's vertex data (to draw or change it)",
                                Sym(lock.lockAddress).c_str(), object.c_str(), ThreadLabel(owner->tid).c_str(), lock.count));
                Evidence(Format(L"%s is a game job thread waiting for work: it runs nothing that could release the lock, so the lock "
                                L"was left held%s",
                                ThreadLabel(owner->tid).c_str(),
                                lock.count > 1 ? Format(L" (taken %u times and never released)", lock.count).c_str() : L""));
                for (const std::uint32_t tid : { waiter->tid, owner->tid }) {
                    if (std::find(v_.path.begin(), v_.path.end(), tid) == v_.path.end())
                        v_.path.push_back(tid);
                }

                v_.kind = L"face_morph_lock";
                v_.title = L"A face morph left a head mesh locked";
                v_.summary = Format(L"%s waits for the lock on a head mesh%s that a game job thread took and never released. This is "
                                    L"a bug in the game: when it adds a facial expression morph (from a .tri file) that has more "
                                    L"vertices than the head mesh an NPC wears, it skips the morph but leaves the mesh locked, and "
                                    L"the next thread that animates or draws that face waits for ever. What sets it off is a head "
                                    L"part whose .tri morph file does not match its mesh, usually because one mod supplies the mesh "
                                    L"and another the .tri file.",
                                    waiter->tid == s_.mainThreadId ? L"The main thread" : L"A thread the game waits for", mesh.c_str());
                v_.advice.clear();
                if (!lock.objectName.empty())
                    v_.advice.push_back(Format(L"The locked mesh is%s, a head part: check which mods provide its mesh (.nif) and its "
                                               L"morphs (.tri files under meshes\\actors\\character). The mesh and its .tri files must "
                                               L"come from the same mod.",
                                               mesh.c_str()));
                else
                    v_.advice.push_back(L"Find the NPC whose head part (head, mouth or teeth, eyes, brows, hair or beard) has a .tri "
                                        L"morph file that does not match its mesh. The freeze comes when that NPC's face animates "
                                        L"nearby, so note who is close when it happens.");
                v_.advice.push_back(L"In the mod manager, check the conflicts of mods that replace heads, teeth, eyes, brows, hair or "
                                    L"beards, of expression morph mods and of NPC replacers: a head part's .nif and its .tri files must "
                                    L"come from the same mod.");
                return;
            }
        }

    Verdict Analyze(const Snapshot& snapshot) { return Analyzer(snapshot).Run(); }
}
