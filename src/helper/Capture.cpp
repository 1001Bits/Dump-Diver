#include "helper/Capture.h"

#include "helper/Analyze.h"
#include "helper/Archives.h"
#include "helper/GameLabels.h"
#include "helper/GameNames.h"
#include "helper/Process.h"
#include "helper/Prompt.h"
#include "helper/Records.h"
#include "helper/References.h"
#include "helper/Report.h"
#include "helper/SnapshotFile.h"
#include "helper/Stack.h"
#include "helper/Util.h"

#include <timeapi.h>
#include <tlhelp32.h>
#include <wct.h>
#include <winevt.h>
#include <dxgi.h>
#include <pdh.h>
#include <pdhmsg.h>

#pragma warning(push)
#pragma warning(disable : 4091)
#include <dbghelp.h>
#pragma warning(pop)

#include <algorithm>
#include <cstring>
#include <cwctype>
#include <map>
#include <set>
#include <unordered_map>

namespace fs = std::filesystem;

namespace dd::helper
{
    namespace
    {
        constexpr std::size_t kStackBytes = 0x1000;  // also searched for game records
        constexpr int         kMaxFrames = 64;

        // Names for the game's own frames in the text report, from the GameNames file for this build next to the helper
        // (loaded once per game). The symbols the analysis reads stay "SkyrimSE.exe+0x...".
        void NameGameCode(HANDLE process, Snapshot& snapshot)
        {
            static GameNames     names;
            static std::uint64_t loadedFor = 0;
            const Module*        exe = nullptr;
            for (const auto& m : snapshot.modules) {
                if (m.kind == ModuleKind::kGame) {
                    exe = &m;
                    break;
                }
            }
            if (!exe)
                return;
            if (loadedFor != exe->base) {
                loadedFor = exe->base;
                wchar_t self[MAX_PATH]{};
                GetModuleFileNameW(nullptr, self, MAX_PATH);
                names = GameNames();
                names.Load(fs::path(self).parent_path() / L"GameNames", process, exe->base);
            }
            if (!names.Loaded())
                return;
            for (const auto& [address, text] : snapshot.symbols) {
                if (!exe->Contains(address))
                    continue;
                std::wstring name = names.Name(static_cast<std::uint32_t>(address - exe->base));
                if (!name.empty())
                    snapshot.gameFunctions[address] = std::move(name);
            }
        }
        constexpr double      kTraceSeconds = 8;  // the search for what still points at an overwritten lock's object

        struct SampledThread
        {
            std::uint32_t tid = 0;
            HANDLE        handle = nullptr;
            std::size_t   index = 0;  // into snapshot.threads
            bool          parked = false;
        };

        const wchar_t* GameName(Game game)
        {
            return game == Game::kSkyrim    ? L"Skyrim"
                 : game == Game::kFallout4  ? L"Fallout4"
                 : game == Game::kStarfield ? L"Starfield"
                                            : L"Game";
        }

        const wchar_t* ReasonName(CaptureReason reason)
        {
            switch (reason) {
            case CaptureReason::kStartup:
                return L"Startup";
            case CaptureReason::kManual:
                return L"Manual";
            case CaptureReason::kEndlessLoading:
                return L"Loading";
            case CaptureReason::kCrash:
                return L"Crash";
            case CaptureReason::kGameEnded:
                return L"Ended";
            default:
                return L"Freeze";
            }
        }

        std::vector<WaitChain> CollectWaitChains(const Snapshot& snapshot)
        {
            std::vector<WaitChain> chains;
            HWCT session = OpenThreadWaitChainSession(0, nullptr);
            if (!session) {
                Log(L"wait chains unavailable (error %lu)", GetLastError());
                return chains;
            }
            for (const auto& thread : snapshot.threads) {
                WAITCHAIN_NODE_INFO nodes[WCT_MAX_NODE_COUNT]{};
                DWORD               count = WCT_MAX_NODE_COUNT;
                BOOL                cycle = FALSE;
                if (!GetThreadWaitChain(session, 0, WCTP_GETINFO_ALL_FLAGS, thread.tid, &count, nodes, &cycle))
                    continue;
                if (count < 2)
                    continue;
                WaitChain chain;
                chain.threadId = thread.tid;
                chain.cycle = cycle != FALSE;
                for (DWORD i = 0; i < count; ++i) {
                    WctNode node;
                    node.type = static_cast<WctObject>(nodes[i].ObjectType);
                    node.status = static_cast<std::uint32_t>(nodes[i].ObjectStatus);
                    if (nodes[i].ObjectType == WctThreadType) {
                        node.processId = nodes[i].ThreadObject.ProcessId;
                        node.threadId = nodes[i].ThreadObject.ThreadId;
                        node.waitTime = nodes[i].ThreadObject.WaitTime;
                        node.contextSwitches = nodes[i].ThreadObject.ContextSwitches;
                    } else {
                        node.objectName.assign(nodes[i].LockObject.ObjectName,
                                               wcsnlen(nodes[i].LockObject.ObjectName, WCT_OBJNAME_LENGTH));
                    }
                    chain.nodes.push_back(std::move(node));
                }
                chains.push_back(std::move(chain));
            }
            CloseThreadWaitChainSession(session);
            return chains;
        }

        // The same wait at both readings: the same threads and objects in the same order. (Context switches can't
        // tell: sampling suspends every thread, and each suspension counts as one.)
        bool SameWait(const WaitChain& a, const WaitChain& b)
        {
            if (a.cycle != b.cycle || a.nodes.size() != b.nodes.size())
                return false;
            for (std::size_t i = 0; i < a.nodes.size(); ++i) {
                const WctNode& x = a.nodes[i];
                const WctNode& y = b.nodes[i];
                if (x.type != y.type || x.threadId != y.threadId || x.objectName != y.objectName)
                    return false;
            }
            return true;
        }

        // Errors and warnings the graphics driver logged to the System event log since the game started (a driver
        // reset after a GPU timeout explains many freezes). Newest first, at most 8, within about a second.
        std::vector<GpuDriverEvent> CollectGpuDriverEvents(HANDLE process)
        {
            std::vector<GpuDriverEvent> out;
            FILETIME created{}, exited{}, kernel{}, user{};
            if (!GetProcessTimes(process, &created, &exited, &kernel, &user))
                return out;
            SYSTEMTIME start{};
            FileTimeToSystemTime(&created, &start);
            const std::wstring query = Format(
                L"*[System[Provider[@Name='nvlddmkm' or @Name='amdkmdag' or @Name='amdwddmg' or @Name='igfx' or "
                L"@Name='igfxn' or @Name='Display'] and (Level=1 or Level=2 or Level=3) and "
                L"TimeCreated[@SystemTime>='%04u-%02u-%02uT%02u:%02u:%02u.000Z']]]",
                start.wYear, start.wMonth, start.wDay, start.wHour, start.wMinute, start.wSecond);
            EVT_HANDLE results = EvtQuery(nullptr, L"System", query.c_str(), EvtQueryChannelPath | EvtQueryReverseDirection);
            if (!results)
                return out;
            LPCWSTR    paths[] = { L"Event/System/Provider/@Name", L"Event/System/EventID", L"Event/System/Level",
                                   L"Event/System/TimeCreated/@SystemTime" };
            EVT_HANDLE context = EvtCreateRenderContext(4, paths, EvtRenderContextValues);
            FILETIME   nowFile{};
            GetSystemTimeAsFileTime(&nowFile);
            const auto now = (static_cast<std::uint64_t>(nowFile.dwHighDateTime) << 32) | nowFile.dwLowDateTime;
            const ULONGLONG deadline = GetTickCount64() + 1500;
            std::map<std::wstring, EVT_HANDLE> publishers;
            EVT_HANDLE events[8]{};
            DWORD      returned = 0;
            while (context && out.size() < 8 && GetTickCount64() < deadline &&
                   EvtNext(results, 8, events, 500, 0, &returned)) {
                for (DWORD i = 0; i < returned; ++i) {
                    alignas(8) BYTE buffer[1024]{};
                    DWORD           used = 0, count = 0;
                    if (out.size() < 8 && EvtRender(context, events[i], EvtRenderEventValues, sizeof(buffer), buffer, &used, &count) &&
                        count == 4) {
                        const auto*    v = reinterpret_cast<const EVT_VARIANT*>(buffer);
                        GpuDriverEvent e;
                        e.provider = v[0].Type == EvtVarTypeString && v[0].StringVal ? v[0].StringVal : L"";
                        e.id = v[1].Type == EvtVarTypeUInt16 ? v[1].UInt16Val : 0;
                        e.level = v[2].Type == EvtVarTypeByte ? v[2].ByteVal : 0;
                        if (v[3].Type == EvtVarTypeFileTime) {
                            const std::uint64_t at = v[3].FileTimeVal;
                            e.secondsBefore = now > at ? static_cast<double>(now - at) / 1e7 : 0;
                            FILETIME   utc{ static_cast<DWORD>(at), static_cast<DWORD>(at >> 32) }, local{};
                            SYSTEMTIME st{};
                            FileTimeToLocalFileTime(&utc, &local);
                            FileTimeToSystemTime(&local, &st);
                            e.time = Format(L"%02u:%02u:%02u", st.wHour, st.wMinute, st.wSecond);
                        }
                        auto publisher = publishers.find(e.provider);
                        if (publisher == publishers.end())
                            publisher = publishers.emplace(e.provider, EvtOpenPublisherMetadata(nullptr, e.provider.c_str(), nullptr, 0, 0)).first;
                        wchar_t text[512]{};
                        DWORD   length = 0;
                        if (publisher->second &&
                            EvtFormatMessage(publisher->second, events[i], 0, 0, nullptr, EvtFormatMessageEvent, 512, text, &length)) {
                            e.message = text;
                            for (auto& c : e.message) {
                                if (c == L'\r' || c == L'\n' || c == L'\t')
                                    c = L' ';
                            }
                            if (e.message.size() > 300)
                                e.message.resize(300);
                        }
                        out.push_back(std::move(e));
                    }
                    EvtClose(events[i]);
                }
            }
            for (const auto& [name, handle] : publishers) {
                if (handle)
                    EvtClose(handle);
            }
            if (context)
                EvtClose(context);
            EvtClose(results);
            return out;
        }

        struct DialogSearch
        {
            DWORD                pid;
            std::vector<Dialog>* out;
        };

        BOOL CALLBACK ChildText(HWND hwnd, LPARAM param)
        {
            auto*   text = reinterpret_cast<std::wstring*>(param);
            wchar_t className[32]{};
            GetClassNameW(hwnd, className, 32);
            if (_wcsicmp(className, L"Static") != 0 && _wcsicmp(className, L"Edit") != 0)
                return TRUE;
            wchar_t   buffer[2048]{};
            DWORD_PTR length = 0;
            // The dialog's thread pumps messages, so WM_GETTEXT across processes answers.
            if (SendMessageTimeoutW(hwnd, WM_GETTEXT, 2048, reinterpret_cast<LPARAM>(buffer), SMTO_ABORTIFHUNG | SMTO_BLOCK,
                                    500, &length) &&
                length) {
                if (!text->empty())
                    *text += L" | ";
                *text += buffer;
            }
            return TRUE;
        }

        BOOL CALLBACK FindDialogs(HWND hwnd, LPARAM param)
        {
            auto* search = reinterpret_cast<DialogSearch*>(param);
            DWORD pid = 0;
            const DWORD tid = GetWindowThreadProcessId(hwnd, &pid);
            if (pid != search->pid)
                return TRUE;
            wchar_t className[64]{};
            GetClassNameW(hwnd, className, 64);
            if (wcscmp(className, L"#32770") != 0)
                return TRUE;
            Dialog dialog;
            dialog.threadId = tid;
            dialog.className = className;
            dialog.visible = IsWindowVisible(hwnd) != FALSE;
            wchar_t title[512]{};
            GetWindowTextW(hwnd, title, 512);
            dialog.title = title;
            EnumChildWindows(hwnd, &ChildText, reinterpret_cast<LPARAM>(&dialog.text));
            search->out->push_back(std::move(dialog));
            return TRUE;
        }

        void DescribeLockObjects(HANDLE process, Snapshot& snapshot);  // below, with the object namer
        void DescribeFileReads(HANDLE process, Snapshot& snapshot);

        // Finds locks held by other threads near threads that sleep in a retry loop inside the
        // game: the engine's BSSpinLock and BSReadWriteLock spin with Sleep, so Windows' wait
        // chains never see them.
        void ScanLocks(HANDLE process, Snapshot& snapshot)
        {
            int exeIndex = -1;
            for (std::size_t i = 0; i < snapshot.modules.size(); ++i) {
                if (snapshot.modules[i].kind == ModuleKind::kGame)
                    exeIndex = static_cast<int>(i);
            }
            if (exeIndex < 0)
                return;
            const Module&        exe = snapshot.modules[static_cast<std::size_t>(exeIndex)];
            std::vector<Section> data;
            for (const auto& section : ImageSections(process, exe.base)) {
                if (section.writable && !section.executable)
                    data.push_back(section);
            }
            std::set<std::uint32_t> tids;
            for (const auto& t : snapshot.threads)
                tids.insert(t.tid);

            std::set<std::pair<std::uint32_t, std::uint64_t>> found;
            for (const auto& t : snapshot.threads) {
                if (t.samples.empty())
                    continue;
                const Sample& last = t.samples.back();
                if (last.frames.empty())
                    continue;
                const auto sym = snapshot.symbols.find(last.frames[0]);
                const WaitKind wait = sym != snapshot.symbols.end() ? WaitKindOf(FunctionName(sym->second)) : WaitKind::kNone;
                // Skyrim/FO4 retry locks with Sleep; Starfield's Creation Engine 2 locks wait with WaitOnAddress (kAlert).
                if (wait != WaitKind::kSleep && !(snapshot.game == Game::kStarfield && wait == WaitKind::kAlert))
                    continue;
                // The first frame outside Windows must be the game: the game is the one retrying.
                std::size_t gameFrame = 0;
                bool        isGame = false;
                for (std::size_t i = 0; i < last.frames.size(); ++i) {
                    const int m = snapshot.ModuleAt(last.frames[i]);
                    if (m < 0 || IsInfrastructure(snapshot.modules[static_cast<std::size_t>(m)].kind))
                        continue;
                    isGame = m == exeIndex;
                    gameFrame = i;
                    break;
                }
                if (!isGame)
                    continue;

                // GPU query poll?
                const std::uint64_t returnAddress = last.frames[gameFrame];
                std::uint8_t        code[0x80]{};
                if (ReadMemory(process, returnAddress - sizeof(code), code, sizeof(code)))
                    snapshot.gpuPollSites[returnAddress] = LooksLikeGpuPoll(code, sizeof(code));

                // Values to test: non-volatile registers and the retrying function's own frame.
                std::vector<std::pair<std::uint64_t, std::wstring>> values = {
                    { t.registers.rbx, L"RBX" }, { t.registers.rbp, L"RBP" }, { t.registers.rsi, L"RSI" },
                    { t.registers.rdi, L"RDI" }, { t.registers.r12, L"R12" }, { t.registers.r13, L"R13" },
                    { t.registers.r14, L"R14" }, { t.registers.r15, L"R15" },
                };
                std::size_t limit = t.stackTop.size();
                if (gameFrame + 1 < last.frames.size()) {
                    for (std::size_t off = 0; off + 8 <= t.stackTop.size(); off += 8) {
                        std::uint64_t value = 0;
                        memcpy(&value, t.stackTop.data() + off, 8);
                        if (value == last.frames[gameFrame + 1]) {
                            // up to the return address, plus the 0x20-byte home area above it where
                            // the function may have spilled its parameters (the lock pointer)
                            limit = std::min(off + 8 + 0x20, t.stackTop.size());
                            break;
                        }
                    }
                }
                for (std::size_t off = 0; off + 8 <= limit; off += 8) {
                    std::uint64_t value = 0;
                    memcpy(&value, t.stackTop.data() + off, 8);
                    values.emplace_back(value, Format(L"RSP+%#zx", off));
                }

                for (const auto& [value, where] : values) {
                    if (value < 0x10000 || (value & 3))
                        continue;
                    bool inData = false;
                    for (const auto& section : data) {
                        if (value >= section.start && value + 8 <= section.end)
                            inData = true;
                    }
                    if (!inData) {
                        MEMORY_BASIC_INFORMATION info{};
                        if (!VirtualQueryEx(process, reinterpret_cast<LPCVOID>(value), &info, sizeof(info)) ||
                            info.State != MEM_COMMIT || info.Type != MEM_PRIVATE ||
                            (info.Protect & (PAGE_READWRITE | PAGE_GUARD)) != PAGE_READWRITE)
                            continue;
                    }
                    std::uint64_t raw = 0;
                    if (!ReadMemory(process, value, &raw, sizeof(raw)))
                        continue;
                    std::uint32_t owner = 0, count = 0;
                    bool          readWrite = false;
                    bool          readHeld = false;
                    std::vector<std::uint32_t> holders;
                    if (DecodeLockFor(snapshot.game, raw, owner, count, readWrite)) {
                        if (owner == t.tid)
                            continue;
                    } else {
                        // A BSReadWriteLock held for reading: no writer, a small reader count, and no owner to read.
                        // {0, small number} is common in memory, so only a lock in the game's own data counts, and
                        // only when another thread holds its address in a register: the likely holder.
                        const auto low = static_cast<std::uint32_t>(raw);
                        const auto high = static_cast<std::uint32_t>(raw >> 32);
                        const std::uint32_t readers = snapshot.game == Game::kStarfield
                                                          ? ((high & 0xFFC00000u) == 0 ? (high & 0xFFFu) : 0u)
                                                          : high;
                        if (!inData || low != 0 || readers == 0 || readers > 0xFFFFu ||
                            (snapshot.game == Game::kStarfield && readers > 0x400u))
                            continue;
                        for (const auto& other : snapshot.threads) {
                            if (other.tid == t.tid || other.samples.empty())
                                continue;
                            const Registers& r = other.registers;
                            for (const std::uint64_t reg : { r.rbx, r.rbp, r.rsi, r.rdi, r.r12, r.r13, r.r14, r.r15, r.rax,
                                                             r.rcx, r.rdx, r.r8, r.r9, r.r10, r.r11 }) {
                                if (reg == value) {
                                    holders.push_back(other.tid);
                                    break;
                                }
                            }
                        }
                        if (holders.empty())
                            continue;
                        owner = holders.front();
                        count = readers;
                        readWrite = true;
                        readHeld = true;
                    }
                    // An owner that no longer exists only counts for a lock in the game's own data,
                    // where these locks guard global tables; on the heap it is too likely to be noise.
                    // Thread ids stay far below a million; a larger "owner" with a 0x7FFx count is the two halves
                    // of a pointer.
                    const bool alive = tids.count(owner) != 0;
                    if (!alive && (!inData || owner >= 0x100000))
                        continue;
                    if (!found.insert({ t.tid, value }).second)
                        continue;
                    LockHit hit;
                    hit.waiterTid = t.tid;
                    hit.lockAddress = value;
                    hit.ownerTid = owner;
                    hit.count = count;
                    hit.readWrite = readWrite;
                    hit.inGameData = inData;
                    hit.foundIn = where;
                    hit.ownerAlive = alive;
                    hit.broken = readWrite && count == 0;
                    hit.readHeld = readHeld;
                    hit.likelyHolders = std::move(holders);
                    snapshot.locks.push_back(hit);
                }
            }
        }

        // Threads inside the game's read/write lock wait in most samples (Skyrim, Fallout 4 & Starfield; asleep or in
        // WaitOnAddress): one more walk gives the register holding the lock pointer in that function (RDI on Skyrim and
        // Fallout 4; RBX in LockRead and R14 in LockWrite on Starfield), which is then read and judged.
        void FindLockWaits(HANDLE process, Snapshot& snapshot, const std::vector<SampledThread>& threads, StackWalker& walker)
        {
            if (snapshot.game != Game::kSkyrim && snapshot.game != Game::kFallout4 && snapshot.game != Game::kStarfield)
                return;
            const Module* exe = nullptr;
            for (const auto& m : snapshot.modules) {
                if (m.kind == ModuleKind::kGame && m.base && ContainsI(m.name, L".exe"))
                    exe = &m;
            }
            if (!exe)
                return;
            std::set<std::uint32_t> tids;
            for (const auto& t : snapshot.threads)
                tids.insert(t.tid);
            for (const auto& st : threads) {
                const ThreadData& t = snapshot.threads[st.index];
                if (t.samples.empty() || !st.handle)
                    continue;
                std::size_t  inWait = 0;
                GameFunction wait;
                for (const auto& sample : t.samples) {
                    for (const std::uint64_t address : sample.frames) {
                        if (!exe->Contains(address))
                            continue;  // Windows' sleep or WaitOnAddress below it
                        GameFunction f;
                        if (GameFunctionAt(snapshot.game, snapshot.runtimeVersion, static_cast<std::uint32_t>(address - exe->base), f) &&
                            (f.label == std::wstring_view(kReadLockWait) || f.label == std::wstring_view(kWriteLockWait))) {
                            ++inWait;
                            wait = f;
                        }
                        break;  // the first game frame only
                    }
                }
                if (inWait * 10 < t.samples.size() * 6)
                    continue;
                const bool forWrite = wait.label == std::wstring_view(kWriteLockWait);
                Registers  frameRegs{};
                if (!walker.RegistersAtFrame(st.handle, exe->base + wait.start, exe->base + wait.start + wait.size, frameRegs))
                    continue;
                const std::uint64_t lock = snapshot.game == Game::kStarfield ? (forWrite ? frameRegs.r14 : frameRegs.rbx) : frameRegs.rdi;
                if (!lock)
                    continue;
                LockWait w;
                w.threadId = t.tid;
                w.lockAddress = lock;
                w.forWrite = forWrite;
                w.share = static_cast<double>(inWait) / static_cast<double>(t.samples.size());
                w.readable = ReadMemory(process, lock, &w.raw, sizeof(w.raw));
                w.valid = w.readable && LooksLikeReadWriteLockFor(snapshot.game, w.raw);
                Log(L"thread %u waits to take a game lock for %s at %llx: %s (%08x %08x)", t.tid, w.forWrite ? L"writing" : L"reading",
                    static_cast<unsigned long long>(lock), !w.readable ? L"unreadable" : w.valid ? L"a lock" : L"not a lock",
                    static_cast<unsigned>(w.raw), static_cast<unsigned>(w.raw >> 32));
                // Not a lock: what still points at the object it sits in (once per lock, however many threads wait on it).
                if (w.readable && !w.valid) {
                    const LockWait* traced = nullptr;
                    for (const auto& other : snapshot.lockWaits)
                        traced = other.lockAddress == lock && !other.valid ? &other : traced;
                    if (traced) {
                        const LockWait copy = *traced;
                        w.objectAddress = copy.objectAddress; w.objectType = copy.objectType; w.references = copy.references;
                        w.moduleReferences = copy.moduleReferences; w.heapReferences = copy.heapReferences;
                        w.stackReferences = copy.stackReferences; w.formerType = copy.formerType;
                        w.formerTypeVotes = copy.formerTypeVotes; w.scannedBytes = copy.scannedBytes;
                        w.scanMilliseconds = copy.scanMilliseconds; w.scanComplete = copy.scanComplete;
                    } else {
                        std::vector<StackRange> stacks;
                        for (const auto& other : threads) {
                            StackRange range;
                            if (other.handle && ThreadStack(process, other.handle, range.low, range.high)) {
                                range.threadId = other.tid;
                                stacks.push_back(range);
                            }
                        }
                        TraceOverwrittenLock(process, snapshot.modules, stacks, w, kTraceSeconds);
                    }
                }
                // A real lock held for writing by another thread: the usual lock owner analysis.
                std::uint32_t writer = 0, writeCount = 0;
                bool          isRw = false;
                if (w.valid && DecodeLockFor(snapshot.game, w.raw, writer, writeCount, isRw) && isRw && writer != t.tid) {
                    bool known = false;
                    for (const auto& hit : snapshot.locks)
                        known |= hit.waiterTid == t.tid && hit.lockAddress == lock;
                    if (!known) {
                        LockHit hit;
                        hit.waiterTid = t.tid;
                        hit.lockAddress = lock;
                        hit.ownerTid = writer;
                        hit.count = writeCount;
                        hit.readWrite = true;
                        hit.foundIn = L"the lock it waits for";
                        hit.ownerAlive = tids.count(writer) != 0;
                        snapshot.locks.push_back(hit);
                    }
                }
                snapshot.lockWaits.push_back(w);
            }
        }

        void CopyShared(const Header& shared, Snapshot& snapshot)
        {
            const std::uint32_t slots = shared.taskSlotCount;
            for (std::uint32_t i = 0; i < std::min(slots, kTaskSlots); ++i) {
                const TaskSlot& slot = shared.tasks[i];
                for (int attempt = 0; attempt < 4; ++attempt) {
                    const std::uint32_t before = slot.sequence;
                    TaskInFlight        task;
                    task.threadId = slot.threadId;
                    task.startQpc = slot.startQpc;
                    task.runAddress = slot.runAddress;
                    task.callerAddress = slot.callerAddress;
                    task.queuedQpc = slot.queuedQpc;
                    task.kind = slot.kind;
                    if ((before & 1) == 0 && before == slot.sequence) {
                        if (task.startQpc)
                            snapshot.tasks.push_back(task);
                        break;
                    }
                    Sleep(0);
                }
            }
            snapshot.lockWatch = shared.lockWatch;
            const std::uint32_t records = std::min(static_cast<std::uint32_t>(shared.lockRecordCount), kLockRecords);
            for (std::uint32_t i = 0; i < records; ++i) {
                const LockRecord& r = shared.lockRecords[i];
                const auto        kind = static_cast<LockRecordKind>(r.kind);
                if (kind == LockRecordKind::kNone)
                    continue;  // still being written
                LockRecordInfo info;
                info.qpc = r.qpc;
                info.lockAddress = r.lockAddress;
                info.code = r.code;
                info.threadId = r.threadId;
                info.kind = kind;
                info.lockWord = r.lockWord;
                info.messageType = r.messageType;
                snapshot.lockRecords.push_back(info);
            }
            const std::uint64_t total = shared.eventIndex;
            const std::uint64_t first = total > kEventCount ? total - kEventCount : 0;
            for (std::uint64_t i = first; i < total; ++i) {
                const Event& e = shared.events[i % kEventCount];
                snapshot.events.push_back({ e.qpc, static_cast<EventType>(e.type), e.threadId, e.a });
            }
            const std::uint64_t exTotal = shared.exceptionIndex;
            const std::uint64_t exFirst = exTotal > kExceptionCount ? exTotal - kExceptionCount : 0;
            for (std::uint64_t i = exFirst; i < exTotal; ++i) {
                const ExceptionBreadcrumb& b = shared.exceptions[i % kExceptionCount];
                if (b.code && b.qpc)
                    snapshot.recentExceptions.push_back({ b.qpc, b.threadId, b.code, b.address, b.param0, b.param1 });
            }
        }

        bool LooksLikePointer(std::uint64_t value)
        {
            return value >= 0x10000 && value < 0x7FFFFFFF0000ull && (value & 7) == 0;
        }

        // Counts, per value, the samples it appeared in (registers or the top of the stack) and
        // the nearest stack offset it was seen at.
        void CountValues(const ThreadData& data, std::unordered_map<std::uint64_t, ValueStat>& counts)
        {
            std::vector<std::pair<std::uint64_t, std::uint32_t>> seen;
            const Registers& r = data.registers;
            for (const std::uint64_t value : { r.rax, r.rbx, r.rcx, r.rdx, r.rsi, r.rdi, r.rbp, r.r8, r.r9, r.r10, r.r11,
                                               r.r12, r.r13, r.r14, r.r15 }) {
                if (LooksLikePointer(value))
                    seen.emplace_back(value, 0);
            }
            for (std::size_t off = 0; off + 8 <= data.stackTop.size(); off += 8) {
                std::uint64_t value = 0;
                memcpy(&value, data.stackTop.data() + off, 8);
                if (LooksLikePointer(value))
                    seen.emplace_back(value, static_cast<std::uint32_t>(off + 8));
            }
            std::sort(seen.begin(), seen.end());
            for (std::size_t i = 0; i < seen.size(); ++i) {
                if (i && seen[i].first == seen[i - 1].first)
                    continue;  // once per sample; the first has the smallest offset
                ValueStat& stat = counts[seen[i].first];
                ++stat.samples;
                stat.offset = std::min(stat.offset, seen[i].second);
            }
        }

        // Finds the game records each relevant thread was working on.
        void ResolveRecords(HANDLE process, Snapshot& snapshot, std::vector<std::unordered_map<std::uint64_t, ValueStat>>& values)
        {
            const Module* exe = nullptr;
            for (const auto& m : snapshot.modules) {
                if (m.kind == ModuleKind::kGame)
                    exe = &m;
            }
            if (!exe || snapshot.game == Game::kUnknown)
                return;
            FormResolver        resolver(process, *exe, snapshot.game);
            const std::uint64_t start = Qpc();
            const double        window = snapshot.sampleSeconds > 0 ? snapshot.sampleSeconds : 1;

            for (std::size_t i = 0; i < snapshot.threads.size() && i < values.size(); ++i) {
                ThreadData& t = snapshot.threads[i];
                const int   startModule = snapshot.ModuleAt(t.startAddress);
                const bool  gameThread = startModule >= 0 && snapshot.modules[static_cast<std::size_t>(startModule)].kind == ModuleKind::kGame;
                const bool  busy = static_cast<double>(t.cpuTime100ns) / (window * 1e7) >= 0.1;
                const bool  task = std::any_of(snapshot.tasks.begin(), snapshot.tasks.end(),
                                               [&](const TaskInFlight& x) { return x.threadId == t.tid; });
                if (!(t.isMain || gameThread || busy || task))
                    continue;

                std::vector<std::pair<std::uint64_t, ValueStat>> candidates(values[i].begin(), values[i].end());
                std::sort(candidates.begin(), candidates.end(), [](const auto& a, const auto& b) {
                    return a.second.samples != b.second.samples ? a.second.samples > b.second.samples : a.second.offset < b.second.offset;
                });
                if (candidates.size() > 800)
                    candidates.resize(800);
                for (const auto& [value, stat] : candidates) {
                    const int form = resolver.Resolve(value, snapshot);
                    if (form >= 0)
                        t.forms.push_back({ form, stat.samples, stat.offset });
                }
                std::stable_sort(t.forms.begin(), t.forms.end(), [](const FormRef& a, const FormRef& b) {
                    return a.samples != b.samples ? a.samples > b.samples : a.offset < b.offset;
                });
                if (t.forms.size() > 12)
                    t.forms.resize(12);
                if (static_cast<double>(Qpc() - start) / static_cast<double>(snapshot.qpcFrequency) > 4.0)
                    break;  // time budget
            }
            values.clear();
        }

        // The argument of each job no thread took, as a game record when it is one.
        void ResolveJobRecords(HANDLE process, Snapshot& snapshot, std::vector<JobListWait>& lists)
        {
            const Module* exe = nullptr;
            for (const auto& m : snapshot.modules) {
                if (m.kind == ModuleKind::kGame)
                    exe = &m;
            }
            if (!exe || snapshot.game == Game::kUnknown || lists.empty())
                return;
            FormResolver resolver(process, *exe, snapshot.game);
            for (auto& list : lists) {
                for (auto& job : list.notHandedOut)
                    job.form = job.argument ? resolver.Resolve(job.argument, snapshot) : -1;
            }
        }

        // The threads whose OS thread block a small dump keeps: the main thread, every thread the verdict or the
        // wait chains point at, busy threads and lock owners. Every thread's stack is in the dump.
        std::set<std::uint32_t> DumpThreads(const Snapshot& snapshot, const Verdict& verdict)
        {
            std::set<std::uint32_t> keep(verdict.path.begin(), verdict.path.end());
            for (const auto& thread : snapshot.threads) {
                if (thread.isMain || thread.ranHeartbeat)
                    keep.insert(thread.tid);
            }
            std::set<int> suspects;
            for (const auto& suspect : verdict.suspects)
                suspects.insert(suspect.module);
            for (const auto& thread : verdict.threads) {
                if (thread.running || thread.cpuPercent >= 1.0 || suspects.count(thread.attributed) || suspects.count(thread.nearestPlugin))
                    keep.insert(thread.tid);
            }
            for (const auto& record : verdict.records)
                keep.insert(record.threadId);
            for (const auto& chain : snapshot.chains) {
                if (!keep.count(chain.threadId))
                    continue;
                for (const auto& node : chain.nodes) {
                    if (node.threadId)
                        keep.insert(node.threadId);
                }
            }
            for (const auto& lock : snapshot.locks) {
                keep.insert(lock.waiterTid);
                keep.insert(lock.ownerTid);
            }
            for (const auto& record : snapshot.lockRecords)
                keep.insert(record.threadId);
            for (const auto& dialog : snapshot.dialogs)
                keep.insert(dialog.threadId);
            keep.erase(0);
            return keep;
        }

        // The OS data of every thread and of the process (MiniDumpWithProcessThreadData) is most of a
        // small dump's size, so the dump adds only the thread blocks (TEBs) of the threads that matter.
        struct DumpExtras
        {
            const std::set<std::uint32_t>*                    keep = nullptr;
            std::vector<std::pair<std::uint64_t, std::uint32_t>> ranges;
            std::size_t                                       next = 0;
            std::set<std::uint64_t>                           dataModules;  // bases whose data sections go in
        };

        // Heap memory the stuck threads work on, for the dump: the objects their registers and the top of their stacks
        // point at, and the objects those point at in turn, plus the locks they wait for and the job lists they wait
        // on. A debugger can then follow the stuck code's data (an actor, its AI, its path, the lock in it). Up to
        // `budget` bytes, in blocks of 1 KB.
        std::vector<std::pair<std::uint64_t, std::uint32_t>> ObjectRanges(HANDLE process, const Snapshot& snapshot,
                                                                         const std::set<std::uint32_t>& keep, std::size_t budget)
        {
            constexpr std::uint64_t kBlock = 0x400;
            std::set<std::uint64_t> blocks;  // block-aligned starts
            std::map<std::uint64_t, bool> heap;  // 64 KB region -> private read/write memory
            const auto isHeap = [&](std::uint64_t value) {
                if (value < 0x10000 || value >= 0x7FFFFFFF0000ull || (value & 7) || snapshot.ModuleAt(value) >= 0)
                    return false;
                const std::uint64_t region = value & ~0xFFFFull;
                if (const auto it = heap.find(region); it != heap.end())
                    return it->second;
                MEMORY_BASIC_INFORMATION info{};
                const bool ok = VirtualQueryEx(process, reinterpret_cast<LPCVOID>(value), &info, sizeof(info)) &&
                                info.State == MEM_COMMIT && info.Type == MEM_PRIVATE &&
                                (info.Protect & (PAGE_READWRITE | PAGE_GUARD)) == PAGE_READWRITE;
                heap[region] = ok;
                return ok;
            };
            std::vector<std::uint64_t> next;
            const auto add = [&](std::uint64_t value) {
                if (blocks.size() * kBlock >= budget || !isHeap(value))
                    return;
                // the block the pointer is in, and the next one when the object may run into it
                for (const std::uint64_t at : { value & ~(kBlock - 1), (value + 0x200) & ~(kBlock - 1) }) {
                    if (isHeap(at) && blocks.insert(at).second)
                        next.push_back(at);
                }
            };
            for (const auto& t : snapshot.threads) {
                if (!keep.count(t.tid))
                    continue;
                const Registers& r = t.registers;
                for (const std::uint64_t value : { r.rax, r.rbx, r.rcx, r.rdx, r.rsi, r.rdi, r.rbp, r.r8, r.r9, r.r10, r.r11, r.r12,
                                                   r.r13, r.r14, r.r15 })
                    add(value);
                for (std::size_t at = 0; at + 8 <= t.stackTop.size() && at < 0x1000; at += 8) {
                    std::uint64_t value = 0;
                    std::memcpy(&value, t.stackTop.data() + at, 8);
                    add(value);
                }
            }
            for (const auto& w : snapshot.lockWaits) {
                add(w.lockAddress);
                add(w.objectAddress);
                for (const auto& r : w.references)
                    add(r.address);  // the memory still pointing at an overwritten lock's object
            }
            for (const auto& list : snapshot.jobLists)
                add(list.address);
            // one more level: the objects the first ones point at
            std::vector<std::uint64_t> level = std::move(next);
            next.clear();
            std::vector<std::uint64_t> words(kBlock / 8);
            for (const std::uint64_t start : level) {
                if (!ReadMemory(process, start, words.data(), kBlock))
                    continue;
                for (const std::uint64_t value : words)
                    add(value);
            }
            std::vector<std::pair<std::uint64_t, std::uint32_t>> out;
            for (const std::uint64_t start : blocks) {
                if (!out.empty() && out.back().first + out.back().second == start)
                    out.back().second += static_cast<std::uint32_t>(kBlock);
                else
                    out.emplace_back(start, static_cast<std::uint32_t>(kBlock));
            }
            for (const auto& list : snapshot.jobLists) {  // the job entries themselves
                std::uint64_t entries = 0;
                if (ReadMemory(process, list.address, &entries, 8) && entries && list.count && list.count <= 65536)
                    out.emplace_back(entries, list.count * 16u);
            }
            return out;
        }

        BOOL CALLBACK DumpCallback(PVOID param, const PMINIDUMP_CALLBACK_INPUT input, PMINIDUMP_CALLBACK_OUTPUT output)
        {
            if (!input || !output)
                return TRUE;
            auto* extras = static_cast<DumpExtras*>(param);
            if (input->CallbackType == ThreadCallback && extras->keep->count(input->Thread.ThreadId)) {
                struct
                {
                    LONG          exitStatus;
                    std::uint64_t teb;
                    std::uint64_t clientId[2];
                    std::uint64_t affinity;
                    LONG          priority;
                    LONG          basePriority;
                } basic{};
                using QueryFn = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
                static const auto query =
                    reinterpret_cast<QueryFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationThread"));
                if (query && query(input->Thread.ThreadHandle, 0, &basic, sizeof(basic), nullptr) >= 0 && basic.teb)
                    extras->ranges.emplace_back(basic.teb, 0x2000u);
            }
            else if (input->CallbackType == ModuleCallback) {
                // Data sections (global variables) only of the game and mod DLLs: Windows' and the drivers' are large
                // and say nothing about a mod.
                if (!extras->dataModules.count(input->Module.BaseOfImage))
                    output->ModuleWriteFlags &= ~ModuleWriteDataSeg;
            }
            else if (input->CallbackType == ReadMemoryFailureCallback) {
                output->Status = S_OK;  // memory freed since it was listed: leave it out, keep writing
            }
            else if (input->CallbackType == MemoryCallback && extras->next < extras->ranges.size()) {
                output->MemoryBase = extras->ranges[extras->next].first;
                output->MemorySize = extras->ranges[extras->next].second;
                ++extras->next;
            }
            return TRUE;
        }

        bool WriteDump(HANDLE process, std::uint32_t pid, const fs::path& file, bool full, const std::wstring& comment,
                       const std::set<std::uint32_t>& keepThreads, const Snapshot& snapshot,
                       const MINIDUMP_EXCEPTION_INFORMATION* exception = nullptr)
        {
            HANDLE handle = CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (handle == INVALID_HANDLE_VALUE) {
                Log(L"could not create %s (error %lu)", file.c_str(), GetLastError());
                return false;
            }
            const auto type = static_cast<MINIDUMP_TYPE>(
                full ? (MiniDumpWithFullMemory | MiniDumpWithHandleData | MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules |
                        MiniDumpWithFullMemoryInfo | MiniDumpWithProcessThreadData)
                     : (MiniDumpWithIndirectlyReferencedMemory | MiniDumpWithDataSegs | MiniDumpWithHandleData |
                        MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules | MiniDumpWithFullMemoryInfo));
            MINIDUMP_USER_STREAM stream{};
            stream.Type = CommentStreamW;
            stream.BufferSize = static_cast<ULONG>((comment.size() + 1) * sizeof(wchar_t));
            stream.Buffer = const_cast<wchar_t*>(comment.c_str());
            MINIDUMP_USER_STREAM_INFORMATION streams{ 1, &stream };
            DumpExtras extras{ &keepThreads };
            if (!full) {
                extras.ranges = ObjectRanges(process, snapshot, keepThreads, 32u << 20);
                for (const auto& m : snapshot.modules) {
                    if (m.kind == ModuleKind::kGame || m.kind == ModuleKind::kPlugin)
                        extras.dataModules.insert(m.base);
                }
            }
            MINIDUMP_CALLBACK_INFORMATION callback{ DumpCallback, &extras };
            const BOOL ok = MiniDumpWriteDump(process, pid, handle, type, const_cast<MINIDUMP_EXCEPTION_INFORMATION*>(exception), &streams,
                                              full ? nullptr : &callback);
            const DWORD error = GetLastError();
            CloseHandle(handle);
            if (!ok) {
                Log(L"MiniDumpWriteDump failed (error %lu)", error);
                std::error_code ec;
                fs::remove(file, ec);
            }
            return ok != FALSE;
        }

        void Retain(const fs::path& dir, std::uint32_t maxReports)
        {
            struct Entry
            {
                fs::path        stem;
                fs::file_time_type time;
            };
            std::vector<Entry> reports;
            std::error_code    ec;
            for (const auto& item : fs::directory_iterator(dir, ec)) {
                const fs::path& path = item.path();
                if (path.extension() != L".txt" || !StartsWithI(path.filename().wstring(), L"DumpDiver_"))
                    continue;
                reports.push_back({ path.parent_path() / path.stem(), item.last_write_time(ec) });
            }
            std::sort(reports.begin(), reports.end(), [](const Entry& a, const Entry& b) { return a.time > b.time; });
            // dumps are the large part: only the newest reports keep one
            constexpr std::size_t kMaxDumps = 5;
            for (std::size_t i = kMaxDumps; i < reports.size() && i < maxReports; ++i) {
                fs::path file = reports[i].stem;
                file += L".dmp";
                fs::remove(file, ec);
            }
            for (std::size_t i = maxReports; i < reports.size(); ++i) {
                for (const wchar_t* extension : { L".txt", L".json", L".dmp", L".ddsnap" }) {
                    fs::path file = reports[i].stem;
                    file += extension;
                    fs::remove(file, ec);
                }
            }
        }
    }

    bool LooksLikeGpuPoll(const std::uint8_t* code, std::size_t size)
    {
        const auto disp0xE8 = [&](std::size_t at) {
            return at + 4 <= size && code[at] == 0xE8 && code[at + 1] == 0x00 && code[at + 2] == 0x00 && code[at + 3] == 0x00;
        };
        for (std::size_t i = 0; i + 6 <= size; ++i) {
            // call qword ptr [reg+0E8h]: FF /2, mod=10, a register base (not 100 = SIB).
            if (code[i] == 0xFF && (code[i + 1] & 0xF8) == 0x90 && code[i + 1] != 0x94 && disp0xE8(i + 2))
                return true;
            // mov reg, qword ptr [reg+0E8h] (REX.W 8B, mod=10) followed by call reg (FF D0-D7).
            if ((code[i] & 0xF8) == 0x48 && i + 7 <= size && code[i + 1] == 0x8B && (code[i + 2] & 0xC0) == 0x80 &&
                (code[i + 2] & 0x07) != 0x04 && disp0xE8(i + 3)) {
                const std::uint8_t reg = (code[i + 2] >> 3) & 0x07;
                const bool         extended = (code[i] & 0x04) != 0;  // REX.R
                for (std::size_t j = i + 7; j + 2 <= size && j < i + 16; ++j) {
                    const bool plain = !extended && code[j] == 0xFF && code[j + 1] == (0xD0 | reg);
                    const bool rex = extended && code[j] == 0x41 && j + 3 <= size && code[j + 1] == 0xFF &&
                                     code[j + 2] == (0xD0 | reg);
                    if (plain || rex)
                        return true;
                }
            }
        }
        return false;
    }

    namespace
    {
        // The BSJobs job list layout (Skyrim 1.5.97 to 1.7.104, from JobList::Process and the job list wait):
        // +0x00 entries {code, argument} of 16 bytes, +0x10 job count, +0x18 pending counters (one per stage),
        // +0x28 stage count, +0x90 jobs handed out, +0xA0 generation, +0xD0 flags (0x8 started: closing entry added).
        constexpr std::size_t kJobListBytes = 0xD8;  // through the flags at +0xD0
        constexpr std::uint32_t kMaxJobs = 65536;

        struct JobListHeader
        {
            std::uint64_t entries = 0;
            std::uint32_t count = 0;
            std::uint64_t counters = 0;
            std::uint32_t stages = 0;
            std::uint32_t handedOut = 0;
            std::int64_t  pending = 0;
            std::uint64_t generation = 0;
            std::uint32_t flags = 0;
        };

        bool ReadJobListHeader(HANDLE process, std::uint64_t address, JobListHeader& h)
        {
            if (!address || (address & 7))
                return false;
            std::uint8_t raw[kJobListBytes];
            if (!ReadMemory(process, address, raw, sizeof(raw)))
                return false;
            std::memcpy(&h.entries, raw + 0x00, 8);
            std::memcpy(&h.count, raw + 0x10, 4);
            std::memcpy(&h.counters, raw + 0x18, 8);
            std::memcpy(&h.stages, raw + 0x28, 4);
            std::memcpy(&h.handedOut, raw + 0x90, 4);
            std::memcpy(&h.generation, raw + 0xA0, 8);
            std::memcpy(&h.flags, raw + 0xD0, 4);
            if (!h.entries || (h.entries & 7) || !h.counters || (h.counters & 7) || h.count == 0 || h.count > kMaxJobs ||
                h.handedOut > h.count || h.stages == 0 || h.stages > 64)
                return false;
            return ReadMemory(process, h.counters + (h.stages - 1) * 8ull, &h.pending, 8) && h.pending >= 1 &&
                   h.pending <= static_cast<std::int64_t>(h.count);
        }
    }

    std::vector<JobListWait> FindJobLists(HANDLE process, const Snapshot& snapshot)
    {
        std::vector<JobListWait> out;
        std::set<std::uint64_t>  tried;
        const auto inModule = [&](std::uint64_t address) { return snapshot.ModuleAt(address) >= 0; };
        for (const auto& t : snapshot.threads) {
            const Registers& r = t.registers;
            for (const std::uint64_t value : { r.rbx, r.rsi, r.rdi, r.rbp, r.r12, r.r13, r.r14, r.r15, r.rcx, r.rdx, r.r8, r.r9,
                                               r.r10, r.r11, r.rax }) {
                if (!value || inModule(value) || !tried.insert(value).second)
                    continue;  // a job list lives on the heap
                JobListHeader h;
                if (!ReadJobListHeader(process, value, h))
                    continue;
                // Every entry runs code in a loaded module, except the stage markers, which share one argument in the
                // game's data. Up to 512 entries are checked; nearly all must fit.
                const std::uint32_t checked = std::min<std::uint32_t>(h.count, 512);
                std::vector<std::uint64_t> entries(checked * 2ull);
                if (!ReadMemory(process, h.entries, entries.data(), entries.size() * 8))
                    continue;
                std::uint32_t fits = 0;
                for (std::uint32_t i = 0; i < checked; ++i) {
                    const std::uint64_t code = entries[i * 2], arg = entries[i * 2 + 1];
                    const int           m = snapshot.ModuleAt(code);
                    if ((m >= 0 && code) || (snapshot.ModuleAt(arg) >= 0 &&
                                             snapshot.modules[static_cast<std::size_t>(snapshot.ModuleAt(arg))].kind == ModuleKind::kGame))
                        ++fits;
                }
                if (fits * 10 < checked * 9)
                    continue;
                JobListWait wait;
                wait.threadId = t.tid;
                wait.address = value;
                wait.count = h.count;
                wait.handedOut = h.handedOut;
                wait.stages = h.stages;
                wait.pending = h.pending;
                wait.generation = h.generation;
                // The start step appends one closing entry (flag 0x8; lists flagged 0x10 keep theirs from run to run):
                // a marker, not a job.
                wait.closed = (h.flags & 0x8) != 0;
                const std::uint32_t jobs = wait.closed && h.count > 0 ? h.count - 1 : h.count;
                for (std::uint32_t i = 0; i < checked && i < jobs && wait.jobCodes.size() < 8; ++i) {
                    const std::uint64_t code = entries[i * 2], arg = entries[i * 2 + 1];
                    const int           am = snapshot.ModuleAt(arg);
                    if (snapshot.ModuleAt(code) < 0 || (am >= 0 && snapshot.modules[static_cast<std::size_t>(am)].kind == ModuleKind::kGame))
                        continue;  // a stage marker (its argument is in the game's data)
                    if (std::find(wait.jobCodes.begin(), wait.jobCodes.end(), code) == wait.jobCodes.end())
                        wait.jobCodes.push_back(code);
                }
                for (std::uint32_t i = h.handedOut; i < jobs && wait.notHandedOut.size() < 16; ++i) {
                    std::uint64_t entry[2]{};
                    if (!ReadMemory(process, h.entries + i * 16ull, entry, sizeof(entry)))
                        break;
                    wait.notHandedOut.push_back({ entry[0], entry[1], -1 });
                }
                out.push_back(std::move(wait));
            }
        }
        return out;
    }

    void ConfirmJobLists(HANDLE process, std::vector<JobListWait>& lists)
    {
        for (auto& list : lists) {
            JobListHeader h;
            list.confirmed = ReadJobListHeader(process, list.address, h) && h.count == list.count &&
                             h.handedOut == list.handedOut && h.pending == list.pending && h.generation == list.generation;
        }
    }

    std::vector<VideoMemory> CollectVideoMemory(std::uint32_t processId)
    {
        std::vector<VideoMemory> out;
        // Per card, keyed by its adapter id ("luid_0x..._0x...", lower case): the game's use and everyone's.
        struct Use
        {
            std::uint64_t gameDedicated = 0;
            std::uint64_t gameShared = 0;
            std::uint64_t dedicatedUsed = 0;
        };
        std::map<std::wstring, Use> use;
        const auto luidOf = [](std::wstring name) -> std::wstring {
            for (auto& c : name)
                c = static_cast<wchar_t>(towlower(c));
            const std::size_t at = name.find(L"luid_");
            if (at == std::wstring::npos)
                return {};
            const std::size_t end = name.find(L"_phys", at);
            return name.substr(at, end == std::wstring::npos ? std::wstring::npos : end - at);
        };

        PDH_HQUERY query = nullptr;
        if (PdhOpenQueryW(nullptr, 0, &query) != ERROR_SUCCESS)
            return out;
        const wchar_t* const paths[3] = { L"\\GPU Process Memory(*)\\Dedicated Usage", L"\\GPU Process Memory(*)\\Shared Usage",
                                          L"\\GPU Adapter Memory(*)\\Dedicated Usage" };
        PDH_HCOUNTER counters[3]{};
        bool         added = true;
        for (int i = 0; i < 3; ++i)
            added = added && PdhAddEnglishCounterW(query, paths[i], 0, &counters[i]) == ERROR_SUCCESS;
        if (added && PdhCollectQueryData(query) == ERROR_SUCCESS) {
            const std::wstring game = Format(L"pid_%u_", processId);
            for (int i = 0; i < 3; ++i) {
                DWORD bytes = 0;
                DWORD count = 0;
                if (PdhGetRawCounterArrayW(counters[i], &bytes, &count, nullptr) != static_cast<PDH_STATUS>(PDH_MORE_DATA) || !bytes)
                    continue;
                std::vector<std::uint8_t> buffer(bytes);
                auto* items = reinterpret_cast<PDH_RAW_COUNTER_ITEM_W*>(buffer.data());
                if (PdhGetRawCounterArrayW(counters[i], &bytes, &count, items) != ERROR_SUCCESS)
                    continue;
                for (DWORD k = 0; k < count; ++k) {
                    const std::wstring name = items[k].szName ? items[k].szName : L"";
                    if (i < 2 && !StartsWithI(name, game))
                        continue;
                    const std::wstring luid = luidOf(name);
                    if (luid.empty())
                        continue;
                    const auto value = static_cast<std::uint64_t>(std::max<LONGLONG>(items[k].RawValue.FirstValue, 0));
                    Use&       u = use[luid];
                    (i == 0 ? u.gameDedicated : i == 1 ? u.gameShared : u.dedicatedUsed) += value;
                }
            }
        }
        PdhCloseQuery(query);
        if (use.empty())
            return out;

        IDXGIFactory1* factory = nullptr;
        if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))) || !factory)
            return out;
        IDXGIAdapter1* adapter = nullptr;
        for (UINT n = 0; factory->EnumAdapters1(n, &adapter) != DXGI_ERROR_NOT_FOUND; ++n) {
            DXGI_ADAPTER_DESC1 desc{};
            if (adapter && SUCCEEDED(adapter->GetDesc1(&desc)) && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
                const std::wstring luid =
                    Format(L"luid_0x%08x_0x%08x", static_cast<unsigned>(desc.AdapterLuid.HighPart), desc.AdapterLuid.LowPart);
                const auto found = use.find(luid);
                if (found != use.end() && (found->second.gameDedicated || found->second.gameShared) &&
                    std::none_of(out.begin(), out.end(), [&](const VideoMemory& m) { return m.adapter == desc.Description; })) {
                    VideoMemory m;
                    m.adapter = desc.Description;
                    m.dedicatedTotal = desc.DedicatedVideoMemory;
                    m.dedicatedUsed = found->second.dedicatedUsed;
                    m.gameDedicated = found->second.gameDedicated;
                    m.gameShared = found->second.gameShared;
                    out.push_back(std::move(m));
                }
            }
            if (adapter)
                adapter->Release();
            adapter = nullptr;
        }
        factory->Release();
        std::sort(out.begin(), out.end(), [](const VideoMemory& a, const VideoMemory& b) { return a.gameDedicated > b.gameDedicated; });
        return out;
    }

    bool ThreadInModule(const Target& target, std::uint32_t tid, std::wstring_view part)
    {
        const std::vector<Module> modules = EnumerateModules(target.process, target.exePath);
        HANDLE                    thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, tid);
        if (!thread)
            return false;
        bool found = false;
        {
            StackWalker walker;
            Sample      sample;
            if (walker.Init(target.process, modules, L"") && walker.Sample(thread, sample, nullptr, nullptr, 0, 64)) {
                for (const std::uint64_t address : sample.frames) {
                    for (const auto& m : modules) {
                        if (m.Contains(address)) {
                            found |= ContainsI(m.name, part);
                            break;
                        }
                    }
                }
            }
        }
        CloseHandle(thread);
        return found;
    }

    ThreadLook LookAtThread(const Target& target, std::uint32_t tid)
    {
        ThreadLook                look;
        const std::vector<Module> modules = EnumerateModules(target.process, target.exePath);
        HANDLE                    thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, tid);
        if (!thread)
            return look;
        {
            StackWalker walker;
            Sample      sample;
            const std::uint32_t runtime = target.shared ? target.shared->runtimeVersion : 0;
            if (walker.Init(target.process, modules, L"") && walker.Sample(thread, sample, nullptr, nullptr, 0, 64)) {
                for (const std::uint64_t address : sample.frames) {
                    for (const auto& m : modules) {
                        if (!m.Contains(address))
                            continue;
                        look.shaderCompile |= IsShaderCompiler(m.name);
                        if (m.kind == ModuleKind::kGame) {
                            const wchar_t* label = GameLabelAt(target.game, runtime, static_cast<std::uint32_t>(address - m.base));
                            look.quitting |= label && wcsncmp(label, L"quitting", 8) == 0;
                        }
                        break;
                    }
                }
            }
        }
        CloseHandle(thread);
        return look;
    }

    int ThreadsCompilingShaders(const Target& target, ShaderWatch& watch)
    {
        const std::vector<Module> modules = EnumerateModules(target.process, target.exePath);
        if (std::none_of(modules.begin(), modules.end(), [](const Module& m) { return IsShaderCompiler(m.name); }))
            return 0;
        HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snapshot == INVALID_HANDLE_VALUE)
            return 0;
        const DWORD pid = GetProcessId(target.process);
        const bool  first = watch.cpu.empty();
        StackWalker walker;
        const bool  canWalk = walker.Init(target.process, modules, L"");
        std::unordered_map<std::uint32_t, std::uint64_t> now;
        int         compiling = 0;
        THREADENTRY32 entry{};
        entry.dwSize = sizeof(entry);
        for (BOOL more = Thread32First(snapshot, &entry); more; more = Thread32Next(snapshot, &entry)) {
            if (entry.th32OwnerProcessID != pid)
                continue;
            HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, entry.th32ThreadID);
            if (!thread)
                continue;
            FILETIME created{}, exited{}, kernel{}, user{};
            std::uint64_t cpu = 0;
            if (GetThreadTimes(thread, &created, &exited, &kernel, &user))
                cpu = (static_cast<std::uint64_t>(kernel.dwHighDateTime) << 32 | kernel.dwLowDateTime) +
                      (static_cast<std::uint64_t>(user.dwHighDateTime) << 32 | user.dwLowDateTime);
            now[entry.th32ThreadID] = cpu;
            // 20 ms of CPU since the last look (twice a second): a compiler thread uses most of a core
            const auto before = watch.cpu.find(entry.th32ThreadID);
            const bool busy = before == watch.cpu.end() ? first : cpu - before->second >= 200000;
            Sample sample;
            if (busy && canWalk && walker.Sample(thread, sample, nullptr, nullptr, 0, 64)) {
                const bool inCompiler = std::any_of(sample.frames.begin(), sample.frames.end(), [&](std::uint64_t address) {
                    for (const auto& m : modules) {
                        if (m.Contains(address))
                            return IsShaderCompiler(m.name);
                    }
                    return false;
                });
                compiling += inCompiler ? 1 : 0;
            }
            CloseHandle(thread);
        }
        CloseHandle(snapshot);
        watch.cpu = std::move(now);
        return compiling;
    }

    fs::path Capture(Target& target, CaptureReason reason, std::uint64_t heartbeatCountAtStart,
                     const std::function<void(const fs::path&)>& reportWritten)
    {
        const Header& shared = *target.shared;
        Snapshot      snapshot;
        snapshot.game = target.game;
        snapshot.reason = reason;
        snapshot.processId = target.pid;
        snapshot.exePath = target.exePath;
        snapshot.qpcFrequency = shared.qpcFrequency ? shared.qpcFrequency : 1;
        snapshot.captureQpc = Qpc();
        snapshot.heartbeatQpc = shared.heartbeatQpc;
        snapshot.heartbeatThreadId = shared.heartbeatThreadId;
        snapshot.heartbeatAgeSeconds = snapshot.Seconds(snapshot.heartbeatQpc, snapshot.captureQpc);
        snapshot.stateFlags = shared.stateFlags;
        snapshot.loadStartQpc = shared.loadStartQpc;
        snapshot.runtimeVersion = shared.runtimeVersion;
        snapshot.taskTracking = shared.taskTracking != 0;
        snapshot.loadingWatch = shared.loadingWatch != 0;
        snapshot.loadingScreenSeconds = snapshot.Seconds(shared.loadingOpenQpc, snapshot.captureQpc);
        snapshot.mainThreadId = shared.mainThreadId;
        if (target.window && IsWindow(target.window)) {
            snapshot.windowHung = IsHungAppWindow(target.window) != FALSE;
            snapshot.windowForeground = GetForegroundWindow() == target.window;
            DWORD pid = 0;
            if (const DWORD tid = GetWindowThreadProcessId(target.window, &pid); tid && pid == target.pid)
                snapshot.mainThreadId = tid;
        }
        SYSTEMTIME now{};
        GetLocalTime(&now);
        snapshot.timeText = Format(L"%04u-%02u-%02u %02u:%02u:%02u", now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute,
                                   now.wSecond);
        Log(L"capture (%s): no heartbeat for %.1f s", ReasonName(reason), snapshot.heartbeatAgeSeconds);

        snapshot.modules = EnumerateModules(target.process, target.exePath);

        // Threads and their CPU counters at the start of the window.
        std::unordered_map<std::uint32_t, SystemThread> before;
        for (const auto& t : QuerySystemThreads(target.pid))
            before[t.tid] = t;
        std::vector<SampledThread> threads;
        std::vector<std::unordered_map<std::uint64_t, ValueStat>> values;
        for (const auto& [tid, info] : before) {
            HANDLE handle = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, tid);
            if (!handle)
                continue;
            ThreadData data;
            data.tid = tid;
            data.name = ThreadName(handle);
            data.startAddress = ThreadStartAddress(handle);
            data.isMain = tid == snapshot.mainThreadId;
            data.ranHeartbeat = tid == snapshot.heartbeatThreadId;
            threads.push_back({ tid, handle, snapshot.threads.size(), false });
            snapshot.threads.push_back(std::move(data));
        }
        values.resize(snapshot.threads.size());
        std::sort(threads.begin(), threads.end(), [&](const SampledThread& a, const SampledThread& b) {
            return snapshot.threads[a.index].isMain > snapshot.threads[b.index].isMain;
        });

        std::wstring searchPath;
        {
            std::set<std::wstring> dirs;
            for (const auto& m : snapshot.modules) {
                if (m.kind == ModuleKind::kPlugin || m.kind == ModuleKind::kGraphicsInjector || m.kind == ModuleKind::kSelf)
                    dirs.insert(fs::path(m.realPath).parent_path().wstring());
            }
            for (const auto& dir : dirs)
                searchPath += dir + L";";
        }
        StackWalker walker;
        walker.Init(target.process, snapshot.modules, searchPath);

        // Windows wait chains are read before and after the window, so a wait that only passed by is told apart.
        const std::vector<WaitChain> firstChains = CollectWaitChains(snapshot);

        // Sample every thread for the configured window. Threads that sit in the same wait are
        // sampled less often after the first rounds.
        const HelperSettings& settings = shared.settings;
        const std::uint32_t   hz = std::max<std::uint32_t>(settings.sampleHz, 1);
        const std::uint32_t   rounds = std::max<std::uint32_t>(settings.sampleMilliseconds * hz / 1000, 4);
        const double          interval = 1000.0 / hz;
        timeBeginPeriod(1);
        // CPU counters again right at the start of the window: setting up (thread names, symbols, the first wait
        // chains) can take seconds on a big load order, and counting it would make a thread look several times busier
        // than it was during the window (a 277% thread in a player report).
        for (const auto& t : QuerySystemThreads(target.pid))
            before[t.tid] = t;
        const std::uint64_t windowStart = Qpc();
        for (std::uint32_t round = 0; round < rounds; ++round) {
            const std::uint64_t roundStart = Qpc();
            for (auto& thread : threads) {
                if (thread.parked && round % 8 != 0)
                    continue;
                ThreadData& data = snapshot.threads[thread.index];
                Sample      sample;
                if (!walker.Sample(thread.handle, sample, &data.registers, &data.stackTop, kStackBytes, kMaxFrames))
                    continue;
                data.samples.push_back(std::move(sample));
                CountValues(data, values[thread.index]);
                if (round == 3 && data.samples.size() >= 4 && !data.isMain) {
                    const auto& s = data.samples;
                    thread.parked = std::all_of(s.begin(), s.end(), [&](const Sample& x) { return x.frames == s.front().frames; });
                }
            }
            const double spent = static_cast<double>(Qpc() - roundStart) * 1000.0 / static_cast<double>(snapshot.qpcFrequency);
            if (spent < interval)
                Sleep(static_cast<DWORD>(interval - spent));
        }
        const std::uint64_t windowEnd = Qpc();
        {
            std::size_t samples = 0;
            for (const auto& t : snapshot.threads)
                samples += t.samples.size();
            Log(L"sampled %zu threads, %zu stacks in %.2f s", snapshot.threads.size(), samples,
                static_cast<double>(windowEnd - windowStart) / static_cast<double>(snapshot.qpcFrequency));
        }
        timeEndPeriod(1);
        snapshot.sampleSeconds = static_cast<double>(windowEnd - windowStart) / static_cast<double>(snapshot.qpcFrequency);
        // Game job lists the threads wait for (Skyrim's BSJobs layout), read now and again at the end to see that nothing moved.
        std::vector<JobListWait> jobLists = snapshot.game == Game::kSkyrim ? FindJobLists(target.process, snapshot) : std::vector<JobListWait>{};
        FindLockWaits(target.process, snapshot, threads, walker);

        for (const auto& t : QuerySystemThreads(target.pid)) {
            const auto it = before.find(t.tid);
            if (it == before.end())
                continue;
            for (auto& data : snapshot.threads) {
                if (data.tid != t.tid)
                    continue;
                data.cpuTime100ns = t.cpuTime100ns >= it->second.cpuTime100ns ? t.cpuTime100ns - it->second.cpuTime100ns : 0;
                data.contextSwitches = t.contextSwitches >= it->second.contextSwitches
                                           ? t.contextSwitches - it->second.contextSwitches
                                           : 0;
                data.state = t.state;
                data.waitReason = t.waitReason;
            }
        }

        // Busy threads get a quick burst of extra samples: a DLL looping around game functions returns to
        // its own code only briefly, and those moments are what show the loop is the DLL's.
        for (auto& thread : threads) {
            ThreadData& data = snapshot.threads[thread.index];
            if (snapshot.sampleSeconds <= 0 || static_cast<double>(data.cpuTime100ns) / (snapshot.sampleSeconds * 1e7) < 0.3)
                continue;
            for (int i = 0; i < 200; ++i) {
                Sample sample;
                if (!walker.Sample(thread.handle, sample, &data.registers, &data.stackTop, kStackBytes, kMaxFrames))
                    break;
                data.samples.push_back(std::move(sample));
                CountValues(data, values[thread.index]);
            }
        }

        snapshot.chains = CollectWaitChains(snapshot);
        for (auto& chain : snapshot.chains) {
            const auto earlier = std::find_if(firstChains.begin(), firstChains.end(),
                                              [&](const WaitChain& c) { return c.threadId == chain.threadId; });
            chain.confirmed = earlier != firstChains.end() && SameWait(*earlier, chain) ? 1 : 2;
        }
        snapshot.gpuEvents = CollectGpuDriverEvents(target.process);
        snapshot.videoMemory = CollectVideoMemory(target.pid);
        DialogSearch dialogSearch{ target.pid, &snapshot.dialogs };
        EnumWindows(&FindDialogs, reinterpret_cast<LPARAM>(&dialogSearch));

        CopyShared(shared, snapshot);
        // Names for every frame seen, and for the running tasks.
        for (const auto& t : snapshot.threads) {
            for (const auto& s : t.samples) {
                for (const std::uint64_t address : s.frames) {
                    if (!snapshot.symbols.count(address))
                        snapshot.symbols[address] = walker.Symbolize(address, snapshot.modules);
                }
            }
        }
        for (const auto& task : snapshot.tasks) {
            for (const std::uint64_t address : { task.runAddress, task.callerAddress }) {
                if (address && !snapshot.symbols.count(address))
                    snapshot.symbols[address] = walker.Symbolize(address, snapshot.modules);
            }
        }
        ScanLocks(target.process, snapshot);
        for (const auto& e : snapshot.recentExceptions) {
            if (e.address && !snapshot.symbols.count(e.address))
                snapshot.symbols[e.address] = walker.Symbolize(e.address, snapshot.modules);
        }
        DescribeLockObjects(target.process, snapshot);
        const std::uint64_t filesStart = Qpc();
        DescribeFileReads(target.process, snapshot);
        Log(L"%zu file(s) being read found in %.2f s", snapshot.fileReads.size(),
            static_cast<double>(Qpc() - filesStart) / static_cast<double>(snapshot.qpcFrequency));
        for (auto& record : snapshot.lockRecords) {
            ReadMemory(target.process, record.lockAddress, &record.current, sizeof(record.current));
            if (!snapshot.symbols.count(record.code))
                snapshot.symbols[record.code] = walker.Symbolize(record.code, snapshot.modules);
        }
        const std::uint64_t recordsStart = Qpc();
        ResolveRecords(target.process, snapshot, values);
        ConfirmJobLists(target.process, jobLists);
        ResolveJobRecords(target.process, snapshot, jobLists);
        snapshot.jobLists = std::move(jobLists);
        for (const auto& list : snapshot.jobLists) {
            Log(L"thread %u waits for a game job list: %u jobs, %u handed out, %lld unfinished%s", list.threadId, list.count,
                list.handedOut, static_cast<long long>(list.pending), list.confirmed ? L" (unchanged)" : L"");
            for (const auto& job : list.notHandedOut) {
                if (job.function && !snapshot.symbols.count(job.function))
                    snapshot.symbols[job.function] = walker.Symbolize(job.function, snapshot.modules);
            }
        }
        NameGameCode(target.process, snapshot);
        Log(L"%zu game records found in %.2f s; %zu engine locks held by other threads", snapshot.forms.size(),
            static_cast<double>(Qpc() - recordsStart) / static_cast<double>(snapshot.qpcFrequency), snapshot.locks.size());
        snapshot.recovered = (reason == CaptureReason::kFreeze || reason == CaptureReason::kStartup) &&
                             shared.heartbeatCount != heartbeatCountAtStart;

        const Verdict verdict = Analyze(snapshot);

        const fs::path dir = settings.outputDir;
        std::error_code ec;
        fs::create_directories(dir, ec);
        const fs::path stem = dir / Format(L"DumpDiver_%s_%04u%02u%02u_%02u%02u%02u_%s", GameName(target.game), now.wYear,
                                           now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond, ReasonName(reason));
        const std::wstring summary = WriteReports(snapshot, verdict, stem);
        fs::path           raw = stem;
        raw += L".ddsnap";
        if (!SaveSnapshot(snapshot, raw))
            Log(L"could not write %s", raw.c_str());
        fs::path           report = stem;
        report += L".txt";
        Log(L"report: %s", report.c_str());
        Log(L"verdict: %s", summary.c_str());
        if (reportWritten)
            reportWritten(report);

        if (settings.writeDump && (!snapshot.recovered || settings.keepRecovered)) {
            fs::path dump = stem;
            dump += L".dmp";
            const std::set<std::uint32_t> keep = DumpThreads(snapshot, verdict);
            Log(L"writing the dump (thread blocks of %zu threads)", keep.size());
            MarkDumpWriting(true);
            const bool dumped = WriteDump(target.process, target.pid, dump, settings.fullMemoryDump != 0, summary, keep, snapshot);
            MarkDumpWriting(false);
            if (dumped) {
                std::error_code sizeError;
                Log(L"dump: %s (%.1f MB, thread blocks of %zu threads)", dump.c_str(),
                    static_cast<double>(fs::file_size(dump, sizeError)) / (1024.0 * 1024.0), keep.size());
            }
        }

        for (auto& thread : threads)
            CloseHandle(thread.handle);
        Retain(dir, settings.maxReports);
        return report;
    }

    namespace
    {
        const wchar_t* SourceName(std::uint32_t source)
        {
            switch (static_cast<CrashSource>(source)) {
            case CrashSource::kVectored: return L"the first vectored handler";
            case CrashSource::kUnhandled: return L"the unhandled-exception filter";
            case CrashSource::kAbort: return L"the C runtime's abort handler";
            case CrashSource::kPureCall: return L"the C runtime's pure-call handler";
            case CrashSource::kInvalidParameter: return L"the C runtime's invalid-parameter handler";
            case CrashSource::kWer: return L"Windows Error Reporting (Dump Diver's WER module)";
            default: return L"an unknown handler";
            }
        }

        HANDLE g_dumpMutex = nullptr;  // this helper's claim on "one minidump per crash" (Local\CrashCapture.<pid>)

        // One minidump per crash. Buffout 4 Redux follows the same rule (whoever writes first creates
        // Local\CrashCapture.<pid>). Tullius CTD Logger (SkyrimDiag.dll) is not left to: it writes no dump for an abort, a
        // pure virtual call, an invalid parameter or a fast fail, and its dump of an exception can fail (lab, Tullius
        // 0.2.78: a stack overflow, MiniDumpWriteDump access denied), so this helper writes its own next to Tullius's.
        // Returns who else writes it, or nothing when this helper does.
        std::wstring OtherDumpOwner(std::uint32_t pid)
        {
            if (g_dumpMutex)
                return {};
            HANDLE mutex = CreateMutexW(nullptr, FALSE, (std::wstring(kCrashCaptureMutexPrefix) + std::to_wstring(pid)).c_str());
            if (mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
                CloseHandle(mutex);
                return L"another crash tool (it holds Local\\CrashCapture." + std::to_wstring(pid) + L")";
            }
            g_dumpMutex = mutex;  // held until the helper ends
            return {};
        }

        void BeginSnapshot(const Target& target, CaptureReason reason, Snapshot& snapshot, SYSTEMTIME& now)
        {
            const Header& shared = *target.shared;
            snapshot.game = target.game;
            snapshot.reason = reason;
            snapshot.processId = target.pid;
            snapshot.exePath = target.exePath;
            snapshot.qpcFrequency = shared.qpcFrequency ? shared.qpcFrequency : 1;
            snapshot.captureQpc = Qpc();
            snapshot.heartbeatQpc = shared.heartbeatQpc;
            snapshot.heartbeatThreadId = shared.heartbeatThreadId;
            snapshot.heartbeatAgeSeconds = snapshot.Seconds(snapshot.heartbeatQpc, snapshot.captureQpc);
            snapshot.stateFlags = shared.stateFlags;
            snapshot.loadStartQpc = shared.loadStartQpc;
            snapshot.runtimeVersion = shared.runtimeVersion;
            snapshot.taskTracking = shared.taskTracking != 0;
            snapshot.loadingWatch = shared.loadingWatch != 0;
            snapshot.mainThreadId = shared.mainThreadId;
            snapshot.crash.crashWatch = shared.crashWatch;
            snapshot.crash.errorMode = shared.errorMode;
            GetLocalTime(&now);
            snapshot.timeText = Format(L"%04u-%02u-%02u %02u:%02u:%02u", now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute,
                                       now.wSecond);
        }

        fs::path ReportStem(const Target& target, const SYSTEMTIME& now, CaptureReason reason)
        {
            const fs::path dir = target.shared->settings.outputDir;
            std::error_code ec;
            fs::create_directories(dir, ec);
            const fs::path stem = dir / Format(L"DumpDiver_%s_%04u%02u%02u_%02u%02u%02u_%s", GameName(target.game), now.wYear, now.wMonth,
                                               now.wDay, now.wHour, now.wMinute, now.wSecond, ReasonName(reason));
            // a second report in the same second never replaces the first
            for (int n = 2; n < 100; ++n) {
                fs::path text = stem.wstring() + (n == 2 ? L"" : L"-" + std::to_wstring(n - 1)) + L".txt";
                if (!fs::exists(text, ec))
                    return n == 2 ? stem : fs::path(stem.wstring() + L"-" + std::to_wstring(n - 1));
            }
            return stem;
        }

        fs::path FinishReport(const Target& target, Snapshot& snapshot, const fs::path& stem)
        {
            const Verdict verdict = Analyze(snapshot);
            for (const auto& suspect : verdict.suspects) {
                if (suspect.module >= 0 && static_cast<std::size_t>(suspect.module) < snapshot.modules.size()) {
                    Module& m = snapshot.modules[static_cast<std::size_t>(suspect.module)];
                    if (m.sha256.empty() && !m.realPath.empty())
                        m.sha256 = FileSha256(m.realPath);
                }
            }
            const std::wstring summary = WriteReports(snapshot, verdict, stem);
            fs::path           raw = stem;
            raw += L".ddsnap";
            if (!SaveSnapshot(snapshot, raw))
                Log(L"could not write %s", raw.c_str());
            fs::path report = stem;
            report += L".txt";
            Log(L"report: %s", report.c_str());
            Log(L"verdict: %s", summary.c_str());
            Retain(target.shared->settings.outputDir, target.shared->settings.maxReports);
            return report;
        }

        // The <Data> values of an event's XML, in order (with or without Name attributes).
        std::vector<std::wstring> EventData(const std::wstring& xml)
        {
            std::vector<std::wstring> values;
            for (std::size_t at = xml.find(L"<Data"); at != std::wstring::npos; at = xml.find(L"<Data", at + 5)) {
                const std::size_t close = xml.find(L'>', at);
                if (close == std::wstring::npos)
                    break;
                if (xml[close - 1] == L'/') {
                    values.emplace_back();
                    continue;
                }
                const std::size_t end = xml.find(L"</Data>", close);
                if (end == std::wstring::npos)
                    break;
                values.push_back(xml.substr(close + 1, end - close - 1));
            }
            return values;
        }

        // Windows' record of the crash (Application log, "Application Error", Event 1000) for this process: the faulting
        // module, its version, the offset and the code. WER writes it after the game has gone, so this waits a little.
        bool FindApplicationError(std::uint32_t pid, CrashInfo& crash)
        {
            for (int attempt = 0; attempt < 10; ++attempt) {
                EVT_HANDLE query = EvtQuery(nullptr, L"Application", L"*[System[Provider[@Name='Application Error'] and (EventID=1000)]]",
                                            EvtQueryChannelPath | EvtQueryReverseDirection);
                if (!query)
                    return false;
                EVT_HANDLE events[16]{};
                DWORD      returned = 0;
                bool       found = false;
                if (EvtNext(query, 16, events, 2000, 0, &returned)) {
                    for (DWORD i = 0; i < returned; ++i) {
                        DWORD used = 0, count = 0;
                        EvtRender(nullptr, events[i], EvtRenderEventXml, 0, nullptr, &used, &count);
                        std::wstring xml(used / sizeof(wchar_t) + 1, L'\0');
                        if (!found && EvtRender(nullptr, events[i], EvtRenderEventXml, static_cast<DWORD>(xml.size() * sizeof(wchar_t)),
                                                xml.data(), &used, &count)) {
                            // AppName, AppVersion, AppTimeStamp, ModuleName, ModuleVersion, ModuleTimeStamp, ExceptionCode,
                            // FaultingOffset, ProcessId (hex), ...
                            const auto data = EventData(xml);
                            if (data.size() >= 9 && std::wcstoul(data[8].c_str(), nullptr, 16) == pid) {
                                crash.eventFound = true;
                                crash.faultModule = data[3];
                                crash.faultModuleVersion = data[4];
                                crash.eventCode = static_cast<std::uint32_t>(std::wcstoul(data[6].c_str(), nullptr, 16));
                                crash.faultOffset = std::wcstoull(data[7].c_str(), nullptr, 16);
                                found = true;
                            }
                        }
                        EvtClose(events[i]);
                    }
                }
                EvtClose(query);
                if (found)
                    return true;
                Sleep(1000);
            }
            return false;
        }

        // Names objects in the game's memory by their RTTI (in the game or any mod): the class, and the object's own name
        // where the class has one: a behavior graph node, a scene graph object, a game record's form ID and display name.
        class ObjectNamer
        {
        public:
            ObjectNamer(HANDLE process, const Snapshot& snapshot) : process_(process), snapshot_(snapshot), layout_(LayoutFor(snapshot.game)) {}

            // The class of the object an address points at (its first 8 bytes are a vtable RTTI names), or nullptr.
            const RttiReader::ClassInfo* ClassOf(std::uint64_t address)
            {
                const std::uint64_t vtable = address >= 0x10000 && (address & 7) == 0 ? Pointer(address) : 0;
                const int           m = vtable ? snapshot_.ModuleAt(vtable) : -1;
                if (m < 0)
                    return nullptr;
                const Module& module = snapshot_.modules[static_cast<std::size_t>(m)];
                auto          reader = readers_.find(module.base);
                if (reader == readers_.end())
                    reader = readers_.try_emplace(module.base, process_, module.base, module.base + module.size).first;
                const auto& info = reader->second.Classify(vtable);
                return info.valid ? &info : nullptr;
            }

            std::wstring NameOf(std::uint64_t address, const RttiReader::ClassInfo& info)
            {
                const std::uint64_t object = address - static_cast<std::uint64_t>(static_cast<std::int64_t>(info.offset));
                if (info.isHavokNode)
                    return Quoted(Text(Pointer(object + 0x38) & ~1ull));  // hkStringPtr: the low bit is a flag
                if (info.isNamedNode)
                    return Quoted(FixedString(Pointer(object + 0x10)));  // BSFixedString
                if (info.name.ends_with(L"LooseFileStream"))
                    return LooseFilePath(object);
                if (!info.isForm)
                    return {};
                std::uint32_t formId = 0;
                ReadMemory(process_, object + layout_.formId, &formId, 4);
                std::wstring name = FullName(object, info);
                // A reference has no name of its own: its base object's
                if (name.empty() && info.isReference && layout_.refBase) {
                    const std::uint64_t base = Pointer(object + layout_.refBase);
                    if (const auto* baseInfo = ClassOf(base); baseInfo && baseInfo->isForm)
                        name = FullName(base - static_cast<std::uint64_t>(static_cast<std::int64_t>(baseInfo->offset)), *baseInfo);
                }
                return Format(L"[0x%08X]", formId) + (name.empty() ? L"" : L" " + Quoted(name));
            }

        private:
            std::uint64_t Pointer(std::uint64_t at)
            {
                std::uint64_t value = 0;
                return ReadMemory(process_, at, &value, 8) ? value : 0;
            }

            // A short C string; empty when it is not readable text.
            std::wstring Text(std::uint64_t at)
            {
                if (at < 0x10000)
                    return {};
                char text[129]{};
                std::size_t read = 0;
                for (const std::size_t size : { 128, 64, 32, 16 }) {  // a string near the end of a page is shorter
                    if (ReadMemory(process_, at, text, size)) {
                        read = size;
                        break;
                    }
                }
                std::size_t length = 0;
                while (length < read && text[length]) {
                    if (static_cast<unsigned char>(text[length]) < 0x20)
                        return {};
                    ++length;
                }
                return length == 0 || length == read ? std::wstring() : Wide(std::string_view(text, length));
            }

            // A BSFixedString: direct C string on Skyrim/Fallout 4; on Starfield it points to a BSStringPool::Entry
            // whose leaf holds the C string at +0x18 (when bit 1 of flags at +0x14 is set, follow _right at +0x08).
            std::wstring FixedString(std::uint64_t at)
            {
                if (at < 0x10000)
                    return {};
                if (snapshot_.game != Game::kStarfield)
                    return Text(at);
                std::uint64_t entry = at;
                for (int hop = 0; hop < 8; ++hop) {
                    std::uint8_t header[0x18]{};
                    if (!ReadMemory(process_, entry, header, sizeof(header)))
                        return {};
                    if ((header[0x14] & 2) == 0)
                        return Text(entry + 0x18);
                    std::uint64_t right = 0;
                    std::memcpy(&right, header + 0x08, 8);
                    if (right < 0x10000 || right == entry)
                        return {};
                    entry = right;
                }
                return {};
            }

            // The file a BSResource::LooseFileStream reads: its prefix, folder and file name (BSFixedStrings). Skyrim 1.5.97
            // and VR put the Stream base first (the names at +0x10), 1.6 and later LooseFileStreamBase (at +0x08),
            // and Starfield puts LooseFileStreamBase at +0x18 (names at +0x18/+0x20/+0x28, HANDLE at +0x38).
            std::wstring LooseFilePath(std::uint64_t object) { return Quoted(LoosePath(object)); }

        public:
            std::wstring LoosePath(std::uint64_t object)
            {
                if (snapshot_.game != Game::kSkyrim && snapshot_.game != Game::kFallout4 && snapshot_.game != Game::kStarfield)
                    return {};
                std::wstring path;
                for (std::uint64_t i = 0; i < 3; ++i) {
                    const std::wstring part = FixedString(Pointer(object + LooseNamesAt() + i * 8));
                    if (part.empty())
                        continue;
                    if (!path.empty() && path.back() != L'\\' && path.back() != L'/')
                        path += L'\\';
                    path += part;
                }
                return path;
            }

            // The Windows handle of the file a LooseFileStream reads: its BSSystemFile follows the three names, and
            // keeps its handle 8 bytes in (the game's ReadFile wrapper reads it there).
            std::uint64_t LooseHandle(std::uint64_t object)
            {
                return (snapshot_.game == Game::kSkyrim || snapshot_.game == Game::kFallout4 ||
                        snapshot_.game == Game::kStarfield)
                           ? Pointer(object + LooseNamesAt() + 0x20)
                           : 0;
            }

        private:
            std::uint64_t LooseNamesAt() const
            {
                if (snapshot_.game == Game::kStarfield)
                    return 0x18;
                if (snapshot_.game == Game::kFallout4)
                    return snapshot_.runtimeVersion >= PackVersion(1, 10, 980) ? 0x08 : 0x10;
                return snapshot_.runtimeVersion >= PackVersion(1, 6, 0) ? 0x08 : 0x10;
            }

            // TESFullName: a vtable, then the name (BSFixedString)
            std::wstring FullName(std::uint64_t object, const RttiReader::ClassInfo& info)
            {
                return info.fullName >= 0 ? FixedString(Pointer(object + static_cast<std::uint32_t>(info.fullName) + 8)) : std::wstring();
            }

            static std::wstring Quoted(const std::wstring& text) { return text.empty() ? text : L"\"" + text + L"\""; }

            HANDLE                                        process_;
            const Snapshot&                               snapshot_;
            GameLayout                                    layout_;
            std::unordered_map<std::uint64_t, RttiReader> readers_;  // by module base
        };

        // The object a spin lock on the heap is a member of, where that lock is a known member: a mesh's vertex data
        // lock (BSDynamicTriShape at +0x168, Skyrim VR +0x1A8). Its class and name: a head mesh is named after its head
        // part, so a lock the game left held while adding a face morph names the head part to look at.
        void DescribeLockObjects(HANDLE process, Snapshot& snapshot)
        {
            if (snapshot.game != Game::kSkyrim)
                return;
            struct Member
            {
                const wchar_t* className;
                std::uint32_t  offset;
            };
            static constexpr Member kMembers[] = { { L"BSDynamicTriShape", 0x168 }, { L"BSDynamicTriShape", 0x1A8 } };
            ObjectNamer namer(process, snapshot);
            for (auto& lock : snapshot.locks) {
                if (lock.readWrite || lock.inGameData)
                    continue;
                for (const Member& member : kMembers) {
                    const std::uint64_t object = lock.lockAddress - member.offset;
                    const auto*         info = namer.ClassOf(object);
                    if (!info || info->offset != 0 || info->name != member.className)
                        continue;
                    lock.objectClass = info->name;
                    lock.objectName = namer.NameOf(object, *info);
                    break;
                }
            }
        }

        // The files busy threads read at the capture: a BSResource::LooseFileStream in a register or on the stack of a
        // thread that used most of a core, or that unpacks an archived file. Its handle, borrowed from the game, gives the
        // file on disk (the mod manager's folder for a mod's file) and its size; a .bsa's contents list is then checked
        // against that size, since the game reads for ever past the end of an archive cut short.
        void DescribeFileReads(HANDLE process, Snapshot& snapshot)
        {
            if (snapshot.game != Game::kSkyrim && snapshot.game != Game::kFallout4 && snapshot.game != Game::kStarfield)
                return;
            constexpr std::size_t kMaxReads = 8;
            ObjectNamer           namer(process, snapshot);
            const std::wstring    gameDir = snapshot.exePath.empty() ? std::wstring() : fs::path(snapshot.exePath).parent_path().wstring() + L"\\";
            const int             exe = [&] {
                for (std::size_t i = 0; i < snapshot.modules.size(); ++i) {
                    if (snapshot.modules[i].kind == ModuleKind::kGame)
                        return static_cast<int>(i);
                }
                return -1;
            }();
            for (const auto& t : snapshot.threads) {
                if (snapshot.fileReads.size() >= kMaxReads)
                    break;
                const double cpu = snapshot.sampleSeconds > 0 ? t.cpuTime100ns / 1e7 / snapshot.sampleSeconds : 0;
                bool         unpacking = false;
                std::size_t  inRead = 0;  // samples caught inside a file read
                for (const auto& sample : t.samples) {
                    if (!sample.frames.empty()) {
                        const auto symbol = snapshot.symbols.find(sample.frames.front());
                        if (symbol != snapshot.symbols.end() && (symbol->second.find(L"!NtReadFile") != std::wstring::npos ||
                                                                 symbol->second.find(L"!ZwReadFile") != std::wstring::npos))
                            ++inRead;
                    }
                    for (const std::uint64_t f : sample.frames) {
                        if (exe < 0 || !snapshot.modules[static_cast<std::size_t>(exe)].Contains(f))
                            continue;
                        const wchar_t* label = GameLabelAt(snapshot.game, snapshot.runtimeVersion,
                                                           static_cast<std::uint32_t>(f - snapshot.modules[static_cast<std::size_t>(exe)].base));
                        unpacking |= label && std::wcscmp(label, kArchiveRefill) == 0;
                    }
                }
                // A thread that reads files nearly all the time: busy (its share of a core drops on a loaded PC), or
                // caught reading in most samples (on builds without the game's labels too)
                const bool reading = !t.samples.empty() && inRead * 2 >= t.samples.size();
                if (cpu < 0.5 && !unpacking && !reading)
                    continue;
                std::vector<std::uint64_t> values = { t.registers.rax, t.registers.rbx, t.registers.rcx, t.registers.rdx,
                                                      t.registers.rsi, t.registers.rdi, t.registers.rbp, t.registers.r8,
                                                      t.registers.r9,  t.registers.r10, t.registers.r11, t.registers.r12,
                                                      t.registers.r13, t.registers.r14, t.registers.r15 };
                for (std::size_t at = 0; at + 8 <= t.stackTop.size(); at += 8) {
                    std::uint64_t value = 0;
                    std::memcpy(&value, t.stackTop.data() + at, 8);
                    values.push_back(value);
                }
                std::set<std::uint64_t> seen;
                for (const std::uint64_t value : values) {
                    if (value < 0x10000 || (value & 7) || snapshot.ModuleAt(value) >= 0)
                        continue;
                    const auto* info = namer.ClassOf(value);
                    if (!info || !info->name.ends_with(L"LooseFileStream"))
                        continue;
                    const std::uint64_t object = value - static_cast<std::uint64_t>(static_cast<std::int64_t>(info->offset));
                    if (!seen.insert(object).second || snapshot.fileReads.size() >= kMaxReads)
                        continue;
                    FileRead read;
                    read.threadId = t.tid;
                    read.stream = namer.LoosePath(object);
                    HANDLE borrowed = nullptr;
                    const auto handle = reinterpret_cast<HANDLE>(namer.LooseHandle(object));
                    if (handle && DuplicateHandle(process, handle, GetCurrentProcess(), &borrowed, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
                        wchar_t path[1024]{};
                        const DWORD n = GetFinalPathNameByHandleW(borrowed, path, 1024, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
                        if (n > 0 && n < 1024)
                            read.realPath = std::wcsncmp(path, L"\\\\?\\", 4) == 0 ? path + 4 : path;
                        LARGE_INTEGER size{};
                        if (GetFileSizeEx(borrowed, &size))
                            read.fileSize = static_cast<std::uint64_t>(size.QuadPart);
                        CloseHandle(borrowed);
                    }
                    if (!read.realPath.empty() && !gameDir.empty() && StartsWithI(read.realPath, gameDir)) {
                        const std::wstring staged = ResolveHardlinkOutside(read.realPath, gameDir);
                        if (!staged.empty())
                            read.realPath = staged;
                    }
                    // A .bsa or .ba2: its contents list against its size, through a handle of our own (the game's keeps its position)
                    const bool archive = read.realPath.size() > 4 &&
                                         (_wcsicmp(read.realPath.c_str() + read.realPath.size() - 4, L".bsa") == 0 ||
                                          _wcsicmp(read.realPath.c_str() + read.realPath.size() - 4, L".ba2") == 0);
                    if (archive && read.fileSize) {
                        HANDLE own = CreateFileW(read.realPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                                 nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
                        if (own != INVALID_HANDLE_VALUE) {
                            const BsaCheck check = CheckBsa(own, read.fileSize);
                            read.archiveChecked = check.valid;
                            read.entries = check.entries;
                            read.pastEnd = check.pastEnd;
                            read.firstPastEnd = check.firstPastEnd;
                            CloseHandle(own);
                        }
                    }
                    if (!read.stream.empty() || !read.realPath.empty())
                        snapshot.fileReads.push_back(std::move(read));
                }
            }
        }

        // What the crashing thread's registers and stack point at, read while that thread still waits, so a report can
        // show a mesh where a material belongs, or a behavior node by name.
        void DescribeCrashObjects(HANDLE process, Snapshot& snapshot)
        {
            const ThreadData* thread = snapshot.Thread(snapshot.crash.threadId);
            if (!thread || thread->samples.empty())
                return;
            ObjectNamer      namer(process, snapshot);
            const Registers& r = thread->registers;
            const std::pair<const wchar_t*, std::uint64_t> values[] = {
                { L"RAX", r.rax }, { L"RBX", r.rbx }, { L"RCX", r.rcx }, { L"RDX", r.rdx }, { L"RSI", r.rsi },
                { L"RDI", r.rdi }, { L"RBP", r.rbp }, { L"R8", r.r8 }, { L"R9", r.r9 }, { L"R10", r.r10 },
                { L"R11", r.r11 }, { L"R12", r.r12 }, { L"R13", r.r13 }, { L"R14", r.r14 }, { L"R15", r.r15 },
            };
            for (const auto& [name, value] : values) {
                RegisterValue described;
                described.name = name;
                described.value = value;
                std::uint8_t byte = 0;
                described.readable = value >= 0x10000 && ReadMemory(process, value, &byte, 1);
                if (const auto* info = namer.ClassOf(value)) {
                    described.className = info->name;
                    described.classOffset = info->offset;
                    described.objectName = namer.NameOf(value, *info);
                }
                snapshot.crash.registers.push_back(std::move(described));
            }

            // Objects on the heap the stack points at (addresses inside a module are code, vtables or globals)
            constexpr std::size_t   kMaxStackObjects = 40;
            std::set<std::uint64_t> seen;
            for (std::size_t offset = 0; offset + 8 <= thread->stackTop.size() && snapshot.crash.stackObjects.size() < kMaxStackObjects;
                 offset += 8) {
                std::uint64_t value = 0;
                std::memcpy(&value, thread->stackTop.data() + offset, 8);
                if (value < 0x10000 || (value & 7) || snapshot.ModuleAt(value) >= 0 || seen.count(value))
                    continue;
                const auto* info = namer.ClassOf(value);
                if (!info)
                    continue;
                seen.insert(value);
                snapshot.crash.stackObjects.push_back(
                    { static_cast<std::uint32_t>(offset), value, info->name, info->offset, namer.NameOf(value, *info) });
            }
        }
    }

    std::filesystem::path CaptureCrash(Target& target, const CrashSlot& slot, HANDLE done)
    {
        const Header& shared = *target.shared;
        Snapshot      snapshot;
        SYSTEMTIME    now{};
        BeginSnapshot(target, CaptureReason::kCrash, snapshot, now);
        CrashInfo& crash = snapshot.crash;
        crash.source = slot.source;
        crash.threadId = slot.threadId;
        crash.code = slot.record.code;
        crash.address = slot.record.address;
        crash.parameters.assign(slot.record.parameters, slot.record.parameters + std::min<std::uint32_t>(slot.record.parameterCount, 15));
        // The crashing instruction, so the report can tell which register an access violation's address came from
        for (const std::size_t size : { 16, 8, 4 }) {  // shorter at the end of a page
            std::uint8_t code[16]{};
            if (ReadMemory(target.process, crash.address, code, size)) {
                crash.instruction.assign(code, code + size);
                break;
            }
        }
        Log(L"crash: code 0x%08X at %llx on thread %u, handed over by %s", crash.code, static_cast<unsigned long long>(crash.address),
            crash.threadId, SourceName(crash.source));

        snapshot.modules = EnumerateModules(target.process, target.exePath);
        std::wstring searchPath;
        {
            std::set<std::wstring> dirs;
            for (const auto& m : snapshot.modules) {
                if (m.kind == ModuleKind::kPlugin || m.kind == ModuleKind::kGraphicsInjector || m.kind == ModuleKind::kSelf)
                    dirs.insert(fs::path(m.realPath).parent_path().wstring());
            }
            for (const auto& dir : dirs)
                searchPath += dir + L";";
        }
        StackWalker walker;
        walker.Init(target.process, snapshot.modules, searchPath);

        // The crashing thread from the registers of the crash; every other thread once, as it is now.
        CONTEXT context{};
        std::memcpy(&context, slot.context, sizeof(CONTEXT));
        std::vector<std::unordered_map<std::uint64_t, ValueStat>> values;
        std::vector<HANDLE>                                       handles;
        for (const auto& info : QuerySystemThreads(target.pid)) {
            HANDLE handle = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, info.tid);
            if (!handle)
                continue;
            handles.push_back(handle);
            ThreadData data;
            data.tid = info.tid;
            data.name = ThreadName(handle);
            data.startAddress = ThreadStartAddress(handle);
            data.isMain = info.tid == snapshot.mainThreadId;
            data.ranHeartbeat = info.tid == snapshot.heartbeatThreadId;
            data.state = info.state;
            data.waitReason = info.waitReason;
            Sample sample;
            const bool ok = info.tid == crash.threadId
                                ? walker.Walk(handle, context, sample, &data.registers, &data.stackTop, kStackBytes, kMaxFrames)
                                : walker.Sample(handle, sample, &data.registers, &data.stackTop, kStackBytes, kMaxFrames);
            if (ok)
                data.samples.push_back(std::move(sample));
            snapshot.threads.push_back(std::move(data));
            values.emplace_back();
            CountValues(snapshot.threads.back(), values.back());
        }
        CopyShared(shared, snapshot);
        for (const auto& t : snapshot.threads) {
            for (const auto& s : t.samples) {
                for (const std::uint64_t address : s.frames) {
                    if (!snapshot.symbols.count(address))
                        snapshot.symbols[address] = walker.Symbolize(address, snapshot.modules);
                }
            }
        }
        if (!snapshot.symbols.count(crash.address))
            snapshot.symbols[crash.address] = walker.Symbolize(crash.address, snapshot.modules);
        for (const auto& e : snapshot.recentExceptions) {
            if (e.address && !snapshot.symbols.count(e.address))
                snapshot.symbols[e.address] = walker.Symbolize(e.address, snapshot.modules);
        }
        DescribeCrashObjects(target.process, snapshot);
        NameGameCode(target.process, snapshot);

        // The dump, with the crash as its exception, while the crashing thread still waits.
        const fs::path stem = ReportStem(target, now, CaptureReason::kCrash);
        crash.dumpOwner = OtherDumpOwner(target.pid);
        crash.dumpSkipped = !crash.dumpOwner.empty();
        if (crash.dumpSkipped)
            Log(L"crash: %s writes the minidump of this crash; Dump Diver writes only its report", crash.dumpOwner.c_str());
        else if (shared.settings.writeDump) {
            EXCEPTION_RECORD record{};
            record.ExceptionCode = slot.record.code;
            record.ExceptionFlags = slot.record.flags;
            record.ExceptionAddress = reinterpret_cast<void*>(slot.record.address);
            record.NumberParameters = std::min<std::uint32_t>(slot.record.parameterCount, EXCEPTION_MAXIMUM_PARAMETERS);
            for (DWORD k = 0; k < record.NumberParameters; ++k)
                record.ExceptionInformation[k] = static_cast<ULONG_PTR>(slot.record.parameters[k]);
            EXCEPTION_POINTERS             pointers{ &record, &context };
            MINIDUMP_EXCEPTION_INFORMATION exception{ crash.threadId, &pointers, FALSE };
            fs::path                       dump = stem;
            dump += L".dmp";
            const std::set<std::uint32_t> keep{ crash.threadId, snapshot.mainThreadId };
            MarkDumpWriting(true);
            const std::uint64_t started = Qpc();
            const bool dumped = WriteDump(target.process, target.pid, dump, shared.settings.fullMemoryDump != 0,
                                          Format(L"Dump Diver crash: 0x%08X", crash.code), keep, snapshot, &exception);
            MarkDumpWriting(false);
            if (dumped) {
                std::error_code sizeError;
                Log(L"dump: %s (%.1f MB in %.1f s)", dump.c_str(), static_cast<double>(fs::file_size(dump, sizeError)) / (1024.0 * 1024.0),
                    static_cast<double>(Qpc() - started) / static_cast<double>(snapshot.qpcFrequency));
            }
        }
        // The game records the crashing code was working on (read while the game still exists).
        ResolveRecords(target.process, snapshot, values);
        snapshot.videoMemory = CollectVideoMemory(target.pid);
        SetEvent(done);  // the crashing thread goes on: to the game's end, and any crash logger's own report
        snapshot.gpuEvents = CollectGpuDriverEvents(target.process);
        for (HANDLE h : handles)
            CloseHandle(h);
        return FinishReport(target, snapshot, stem);
    }

    bool IsCrashExitCode(std::uint32_t exitCode)
    {
        // NTSTATUS errors (an access violation, a fast fail, heap corruption) and the C runtime's abort. Not the console's
        // Ctrl+C (0xC000013A), and not 1 (Task Manager, or Dump Diver's own freeze prompt ending a frozen game).
        return ((exitCode & 0xC0000000u) == 0xC0000000u && exitCode != 0xC000013Au) || exitCode == 0x40000015u || exitCode == 3u;
    }

    std::filesystem::path ReportGameEnded(Target& target, std::uint32_t exitCode, const std::vector<Module>& modules)
    {
        Snapshot   snapshot;
        SYSTEMTIME now{};
        BeginSnapshot(target, CaptureReason::kGameEnded, snapshot, now);
        snapshot.modules = modules;
        snapshot.crash.exitCode = exitCode;
        Log(L"the game ended with 0x%08X and handed no crash over: looking for Windows' record of it", exitCode);
        if (FindApplicationError(target.pid, snapshot.crash))
            Log(L"Windows' record: %s %s+0x%llx, code 0x%08X", snapshot.crash.faultModule.c_str(), snapshot.crash.faultModuleVersion.c_str(),
                static_cast<unsigned long long>(snapshot.crash.faultOffset), snapshot.crash.eventCode);
        else
            Log(L"Windows has no record of it (Application log, Event 1000)");
        wchar_t local[MAX_PATH]{};
        if (GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH)) {
            const fs::path dump = fs::path(local) / L"CrashDumps" / (fs::path(target.exePath).filename().wstring() + L"." + std::to_wstring(target.pid) + L".dmp");
            std::error_code ec;
            if (fs::exists(dump, ec))
                snapshot.crash.localDump = dump.wstring();
        }
        return FinishReport(target, snapshot, ReportStem(target, now, CaptureReason::kGameEnded));
    }
}
