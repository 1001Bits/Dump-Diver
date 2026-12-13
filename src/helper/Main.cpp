// Dump Diver helper. Started by the game plugin with --pid; watches the heartbeat in shared
// memory and captures the game when it stops. Runs outside the game, so it keeps working when
// every game thread is stuck.

#include "helper/Analyze.h"
#include "helper/Capture.h"
#include "helper/Process.h"
#include "helper/Prompt.h"
#include "helper/Report.h"
#include "helper/SnapshotFile.h"
#include "helper/Util.h"

#include <shellapi.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <set>
#include <cstring>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace dd;
using namespace dd::helper;

namespace
{
    struct Args
    {
        std::uint32_t pid = 0;
        Game          game = Game::kUnknown;
        bool          captureNow = false;  // one manual capture, then exit
        std::wstring  replay;              // analyze a saved capture again, then exit
        std::wstring  out;                 // where the replayed reports go
        std::wstring  promptPreview;       // draw the freeze prompt into this PNG, then exit
        bool          crashPreview = false; // draw the crash prompt instead
        std::wstring  image;               // picture for the preview
    };

    Args ParseArgs()
    {
        Args    args;
        int     argc = 0;
        LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
        for (int i = 1; argv && i < argc; ++i) {
            const std::wstring arg = argv[i];
            if (arg == L"--pid" && i + 1 < argc)
                args.pid = static_cast<std::uint32_t>(wcstoul(argv[++i], nullptr, 10));
            else if (arg == L"--game" && i + 1 < argc) {
                const std::wstring game = argv[++i];
                args.game = EqualsI(game, L"skyrim")     ? Game::kSkyrim
                          : EqualsI(game, L"fallout4")   ? Game::kFallout4
                          : EqualsI(game, L"starfield")  ? Game::kStarfield
                                                         : Game::kUnknown;
            } else if (arg == L"--capture-now")
                args.captureNow = true;
            else if (arg == L"--replay" && i + 1 < argc)
                args.replay = argv[++i];
            else if (arg == L"--out" && i + 1 < argc)
                args.out = argv[++i];
            else if (arg == L"--prompt-preview" && i + 1 < argc)
                args.promptPreview = argv[++i];
            else if (arg == L"--image" && i + 1 < argc)
                args.image = argv[++i];
            else if (arg == L"--crash")
                args.crashPreview = true;
        }
        if (argv)
            LocalFree(argv);
        return args;
    }

    BOOL CALLBACK FindDialog(HWND hwnd, LPARAM param)
    {
        auto* pid = reinterpret_cast<DWORD*>(param);
        DWORD owner = 0;
        GetWindowThreadProcessId(hwnd, &owner);
        if (owner != *pid || !IsWindowVisible(hwnd))
            return TRUE;
        wchar_t className[16]{};
        GetClassNameW(hwnd, className, 16);
        if (wcscmp(className, L"#32770") != 0)
            return TRUE;
        *pid = 0;  // found
        return FALSE;
    }

    // How long loading screens took in recent sessions (seconds, oldest first), kept next to the reports so a
    // load order whose loading screens are always slow is not reported as endless before it has shown one.
    class LoadingHistory
    {
    public:
        static constexpr std::size_t kKept = 20;

        explicit LoadingHistory(fs::path file) :
            file_(std::move(file))
        {
            std::ifstream in(file_);
            double        seconds = 0;
            while (in >> seconds) {
                if (seconds > 0 && seconds < 24 * 3600)
                    seconds_.push_back(seconds);
            }
            if (seconds_.size() > kKept)
                seconds_.erase(seconds_.begin(), seconds_.end() - kKept);
        }

        void Add(double seconds)
        {
            seconds_.push_back(seconds);
            if (seconds_.size() > kKept)
                seconds_.erase(seconds_.begin());
            FILE* out = nullptr;
            if (_wfopen_s(&out, file_.c_str(), L"w") == 0 && out) {
                for (const double value : seconds_)
                    std::fprintf(out, "%.1f\n", value);
                std::fclose(out);
            }
        }

        // The 90th percentile, once there are a few loading screens to go by.
        double Typical() const
        {
            if (seconds_.size() < 3)
                return 0;
            std::vector<double> sorted = seconds_;
            std::sort(sorted.begin(), sorted.end());
            return sorted[std::min(sorted.size() - 1, static_cast<std::size_t>(0.9 * static_cast<double>(sorted.size())))];
        }
        std::size_t Count() const { return seconds_.size(); }

    private:
        fs::path            file_;
        std::vector<double> seconds_;
    };

    bool HasDialog(std::uint32_t pid)
    {
        DWORD value = pid;
        EnumWindows(&FindDialog, reinterpret_cast<LPARAM>(&value));
        return value == 0;
    }

    // Heartbeats that count as the game being back: a single one can be one slow frame of a game
    // that is still stuck.
    constexpr std::uint64_t kRecoveredBeats = 10;

    // A freeze, or a start that never reached the main loop: stuck until the game answers again.
    StillStuck UntilAnswering(const Header& shared, std::uint64_t countAtCapture)
    {
        return [&shared, countAtCapture] { return shared.heartbeatCount - countAtCapture < kRecoveredBeats; };
    }

    // An endless loading screen: the game keeps answering, so it is stuck while that screen is up.
    StillStuck WhileLoadingScreen(const Header& shared, std::uint64_t openQpc)
    {
        return [&shared, openQpc] { return shared.loadingOpenQpc == openQpc; };
    }

    // Offer to quit and open the report while the game is still stuck after the capture; the prompt
    // closes by itself once stillStuck says the game is back.
    void OfferReport(const Header& shared, std::uint32_t pid, const fs::path& report, StillStuck stillStuck)
    {
        if (!shared.settings.freezePrompt || report.empty() || !stillStuck())
            return;
        wchar_t self[MAX_PATH]{};
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        ShowFreezePrompt(pid, report, fs::path(self).parent_path() / L"DumpDiver.png", std::move(stillStuck));
    }

    const Header* MapShared(std::uint32_t pid, HANDLE process, HANDLE& mapping)
    {
        const std::wstring name = std::wstring(kMappingPrefix) + std::to_wstring(pid);
        for (int attempt = 0; attempt < 300; ++attempt) {
            mapping = OpenFileMappingW(FILE_MAP_READ, FALSE, name.c_str());
            if (mapping) {
                auto* view = static_cast<const Header*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, sizeof(Header)));
                if (view) {
                    for (int wait = 0; wait < 100 && view->magic != kMagic; ++wait)
                        Sleep(100);
                    if (view->magic == kMagic && view->version == kProtocolVersion && view->size == sizeof(Header))
                        return view;
                    UnmapViewOfFile(view);
                }
                CloseHandle(mapping);
                mapping = nullptr;
                return nullptr;
            }
            if (WaitForSingleObject(process, 100) == WAIT_OBJECT_0)
                return nullptr;
        }
        return nullptr;
    }
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int)
{
    const Args args = ParseArgs();
    if (!args.promptPreview.empty()) {
        // DumpDiverHelper --prompt-preview <out.png> [--image <picture.png>] [--crash]
        if (args.crashPreview)
            PreviewCrashPrompt(args.image, args.promptPreview,
                               args.game == Game::kStarfield   ? L"Starfield"
                               : args.game == Game::kFallout4  ? L"Fallout 4"
                                                               : L"Skyrim");
        else
            PreviewFreezePrompt(args.image, args.promptPreview);
        return 0;
    }
    if (!args.replay.empty()) {
        // DumpDiverHelper --replay <capture.ddsnap> [--out <folder>]: the reports this version writes for it.
        Snapshot snapshot;
        if (!LoadSnapshot(args.replay, snapshot))
            return 5;
        const fs::path source(args.replay);
        const fs::path dir = args.out.empty() ? source.parent_path() : fs::path(args.out);
        std::error_code ec;
        fs::create_directories(dir, ec);
        WriteReports(snapshot, Analyze(snapshot), dir / (source.stem().wstring() + L"_replay"));
        return 0;
    }
    if (!args.pid)
        return 2;

    Target target;
    target.pid = args.pid;
    target.process = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ | PROCESS_DUP_HANDLE | SYNCHRONIZE, FALSE, args.pid);
    if (!target.process)
        return 3;

    HANDLE mapping = nullptr;
    target.shared = MapShared(args.pid, target.process, mapping);
    if (!target.shared)
        return 4;
    const Header& shared = *target.shared;
    target.game = args.game != Game::kUnknown ? args.game : static_cast<Game>(shared.game);
    target.exePath = ProcessImagePath(target.process);

    const fs::path outputDir = shared.settings.outputDir;
    LogOpen(outputDir / L"DumpDiverHelper.log");
    Log(L"Dump Diver helper %s watching pid %u (%s)", Wide(DD_VERSION_STRING).c_str(), args.pid, target.exePath.c_str());
    Log(L"freeze after %u s without a heartbeat (%u s while loading, %u s at startup); loading screens over %u s are endless",
        shared.settings.freezeSeconds, shared.settings.loadingSeconds, shared.settings.startupSeconds,
        shared.settings.loadingScreenSeconds);
    Log(shared.loadingWatch ? L"the game reports its loading screens" : L"the game does not report loading screens (see the plugin log)");
    LoadingHistory history(outputDir / L"DumpDiver_LoadingScreens.txt");
    if (history.Typical() > 0)
        Log(L"loading screens took up to %.0f s in recent sessions (90th percentile of %zu)", history.Typical(), history.Count());

    if (args.captureNow) {
        target.window = FindGameWindow(args.pid);
        Capture(target, CaptureReason::kManual, shared.heartbeatCount);
        return 0;
    }

    constexpr int kHotkeyId = 1;
    if (shared.settings.hotkeyKey) {
        if (RegisterHotKey(nullptr, kHotkeyId, shared.settings.hotkeyModifiers | MOD_NOREPEAT, shared.settings.hotkeyKey))
            Log(L"manual capture key registered");
        else
            Log(L"manual capture key could not be registered (error %lu); another program may use it", GetLastError());
    }

    std::uint64_t lastCount = shared.heartbeatCount;
    std::uint64_t loadingCaptured = 0;  // the loading screen (by its open time) already captured
    bool          stallCaptured = false;
    bool          startupCaptured = false;
    bool          pausedLogged = false;
    std::uint32_t captureRequests = shared.captureRequests;
    std::uint64_t loadingSeen = 0;  // the open loading screen (by its open time), to time it when it closes
    const double  frequency = static_cast<double>(shared.qpcFrequency ? shared.qpcFrequency : 1);
    // A shader compile (the game, ENB, Community Shaders; on the main thread or on worker threads) stops the heartbeat
    // or keeps a loading screen up for as long as it takes, minutes on a first start: while any thread compiles,
    // nothing is captured, however long. Afterwards the usual limits count from the end of the compile.
    ShaderWatch shaderWatch;
    double      shaderChecked = 0, shaderSeen = 0;
    bool        shaderWaiting = false;
    auto        shaderHold = [&](double graceSeconds) {
        const double nowSeconds = static_cast<double>(Qpc()) / frequency;
        if (nowSeconds - shaderChecked >= 0.5) {
            shaderChecked = nowSeconds;
            if (const int threads = ThreadsCompilingShaders(target, shaderWatch); threads > 0) {
                if (!shaderWaiting)
                    Log(L"%d thread(s) compiling shaders (the game, ENB or Community Shaders): nothing is captured while that goes on",
                        threads);
                shaderWaiting = true;
                shaderSeen = nowSeconds;
            }
        }
        return shaderSeen > 0 && nowSeconds - shaderSeen < std::max(graceSeconds, 1.5);
    };
    // A quit runs the game's shutdown with no heartbeat: up to two minutes before a slow quit counts as a freeze.
    constexpr double kQuitSeconds = 120.0;
    double           quitSeen = 0, quitChecked = 0;
    bool             quitWaiting = false, quitOver = false;

    // Crashes the game hands over (plugin/CrashCapture.cpp, the WER module): the slot's ready event, and one done event
    // per slot that lets the crashing thread go on once the dump is written.
    HANDLE crashReady = nullptr;
    HANDLE crashDone[kCrashSlots]{};
    if (shared.crashWatch) {
        const std::wstring id = std::to_wstring(args.pid);
        crashReady = OpenEventW(SYNCHRONIZE, FALSE, (std::wstring(kCrashEventPrefix) + id).c_str());
        for (std::uint32_t i = 0; i < kCrashSlots; ++i)
            crashDone[i] = OpenEventW(EVENT_MODIFY_STATE, FALSE, (std::wstring(kCrashDonePrefix) + id + L"." + std::to_wstring(i)).c_str());
        Log(L"crash capture: %s (game error mode 0x%X%s)", crashReady && crashDone[kCrashSlots - 1] ? L"ready" : L"events missing",
            shared.errorMode, shared.errorMode & SEM_NOGPFAULTERRORBOX ? L": Windows Error Reporting is off for the game" : L"");
    }
    std::set<std::uint64_t> crashesSeen;  // slots handled, by their time stamp
    fs::path                crashReport;  // the crash report of this session, offered once the game has closed
    double                  crashSeen = 0;  // when the last crash was released, in seconds
    // A crash ends the game within seconds; a game still up a minute later hangs while handling it (another logger's
    // handler, the game's own): from then on the usual freeze capture shows where.
    constexpr double         kCrashEndSeconds = 60.0;
    std::vector<Module>      lastModules = EnumerateModules(target.process, target.exePath);
    double                   modulesRead = static_cast<double>(Qpc()) / frequency;
    // The first crash gets the report. Threads that crash at the same moment (each waits in its own slot) are let go
    // once it is written: the game ends with the first one anyway.
    auto handleCrashes = [&]() {
        std::uint32_t first = kCrashSlots;
        for (std::uint32_t i = 0; i < kCrashSlots; ++i) {
            const CrashSlot& live = shared.crashes[i];
            if (live.state == 2 && !crashesSeen.count(live.qpc) && crashDone[i] &&
                (first == kCrashSlots || live.qpc < shared.crashes[first].qpc))
                first = i;
        }
        if (first == kCrashSlots)
            return;
        CrashSlot slot;
        std::memcpy(&slot, &shared.crashes[first], sizeof(slot));
        crashesSeen.insert(slot.qpc);
        if (!target.window || !IsWindow(target.window))
            target.window = FindGameWindow(args.pid);
        const bool earlier = crashSeen > 0 && static_cast<double>(Qpc()) / frequency - crashSeen < kCrashEndSeconds;
        if (!earlier)
            crashReport = CaptureCrash(target, slot, crashDone[first]);
        else {
            Log(L"thread %u crashed too (code 0x%08X), after the crash already reported: let go", slot.threadId, slot.record.code);
            SetEvent(crashDone[first]);
        }
        crashSeen = static_cast<double>(Qpc()) / frequency;
        for (std::uint32_t i = 0; i < kCrashSlots; ++i) {
            const CrashSlot& live = shared.crashes[i];
            if (live.state == 2 && !crashesSeen.count(live.qpc) && crashDone[i]) {
                crashesSeen.insert(live.qpc);
                Log(L"thread %u crashed at the same time (code 0x%08X): let go", live.threadId, live.record.code);
                SetEvent(crashDone[i]);
            }
        }
    };

    for (;;) {
        HANDLE      handles[2] = { target.process, crashReady };
        const DWORD wait = MsgWaitForMultipleObjects(crashReady ? 2 : 1, handles, FALSE, 250, QS_ALLINPUT);
        if (wait == WAIT_OBJECT_0)
            break;  // the game exited
        if (crashReady)
            handleCrashes();  // on its event, and on every round in case one was missed
        if (crashSeen > 0 && static_cast<double>(Qpc()) / frequency - crashSeen < kCrashEndSeconds)
            continue;  // the game is ending after a crash: not a freeze
        if (static_cast<double>(Qpc()) / frequency - modulesRead > 120.0) {
            lastModules = EnumerateModules(target.process, target.exePath);  // for a report after the game is gone
            modulesRead = static_cast<double>(Qpc()) / frequency;
        }

        MSG message{};
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            if (message.message == WM_HOTKEY && message.wParam == kHotkeyId) {
                if (!target.window || !IsWindow(target.window))
                    target.window = FindGameWindow(args.pid);
                Capture(target, CaptureReason::kManual, shared.heartbeatCount);
            }
        }
        if (shared.captureRequests != captureRequests) {
            // "Write a report now" on the settings page
            captureRequests = shared.captureRequests;
            if (!target.window || !IsWindow(target.window))
                target.window = FindGameWindow(args.pid);
            Capture(target, CaptureReason::kManual, shared.heartbeatCount);
        }

        const std::uint64_t count = shared.heartbeatCount;

        // An endless loading screen: the game keeps running (the heartbeat is fresh), but the
        // loading screen has been up far longer than loading takes. The limit grows with the
        // longest loading screen seen this session.
        const std::uint64_t loadingOpen = shared.loadingOpenQpc;
        if (loadingSeen && loadingOpen != loadingSeen) {
            // The loading screen closed (one that was reported as endless never counts).
            if (loadingSeen != loadingCaptured)
                history.Add(static_cast<double>(Qpc() - loadingSeen) / frequency);
            loadingSeen = 0;
        }
        if (loadingOpen && !loadingSeen)
            loadingSeen = loadingOpen;
        if (loadingOpen && loadingOpen != loadingCaptured && shared.heartbeatQpc) {
            const std::uint64_t nowQpc = Qpc();
            const double        up = static_cast<double>(nowQpc - loadingOpen) / frequency;
            const double        heartbeatAge = static_cast<double>(nowQpc - shared.heartbeatQpc) / frequency;
            // The limit grows with the longest loading screen of this session and the usual ones of recent sessions.
            const double        longest = std::max(shared.loadingLongestMs / 1000.0, history.Typical());
            const double        grown = shared.settings.loadingScreenAdaptive ? std::min(900.0, 3.0 * longest) : 0.0;
            const double        limit = std::max<double>(shared.settings.loadingScreenSeconds, grown);
            if (up >= limit && heartbeatAge < shared.settings.freezeSeconds && !shaderHold(shared.settings.freezeSeconds)) {
                if (!target.window || !IsWindow(target.window))
                    target.window = FindGameWindow(args.pid);
                Log(L"the loading screen has been up for %.0f s (limit %.0f s)", up, limit);
                // the prompt comes up as soon as the report is written; the dump follows while it is up
                Capture(target, CaptureReason::kEndlessLoading, count, [&](const fs::path& report) {
                    OfferReport(shared, args.pid, report, WhileLoadingScreen(shared, loadingOpen));
                });
                loadingCaptured = loadingOpen;
            }
        }

        if (count != lastCount) {
            if (stallCaptured)
                Log(L"the game recovered");
            if (shaderWaiting)
                Log(L"the shader compile is done; the game runs again");
            shaderSeen = 0;
            shaderWaiting = false;
            quitSeen = 0;
            quitWaiting = quitOver = false;
            lastCount = count;
            stallCaptured = false;
            pausedLogged = false;
            continue;
        }
        if (stallCaptured)
            continue;

        const std::uint64_t now = Qpc();
        if (!shared.heartbeatQpc) {
            // Never reached the main loop.
            const double since = static_cast<double>(now - shared.startQpc) / frequency;
            if (!startupCaptured && since >= shared.settings.startupSeconds && !shaderHold(shared.settings.freezeSeconds)) {
                target.window = FindGameWindow(args.pid);
                Capture(target, CaptureReason::kStartup, count, [&](const fs::path& report) {
                    if (shared.heartbeatCount == count)  // not one answer during the capture either
                        OfferReport(shared, args.pid, report, UntilAnswering(shared, count));
                });
                startupCaptured = true;
            }
            continue;
        }

        const double   age = static_cast<double>(now - shared.heartbeatQpc) / frequency;
        const bool     loading = (shared.stateFlags & (kState_LoadingSave | kState_Saving)) != 0 || shared.loadingOpenQpc != 0;
        const unsigned threshold = loading ? shared.settings.loadingSeconds : shared.settings.freezeSeconds;
        if (age < threshold)
            continue;

        if (!target.window || !IsWindow(target.window))
            target.window = FindGameWindow(args.pid);
        if (!target.window)
            continue;  // no window: the game is closing or not up yet

        // A game in the background that still answers Windows is paused, not frozen, unless it
        // shows a dialog (an error message box keeps the window answering).
        const bool hung = IsHungAppWindow(target.window) != FALSE;
        DWORD      foregroundPid = 0;
        GetWindowThreadProcessId(GetForegroundWindow(), &foregroundPid);
        const bool foreground = foregroundPid == args.pid;
        if (!hung && !foreground && !HasDialog(args.pid)) {
            if (!pausedLogged)
                Log(L"no heartbeat for %.0f s, but the game is in the background and responding: treated as paused", age);
            pausedLogged = true;
            continue;
        }

        // One look at the main thread, twice a second at most, once the heartbeat is late: the game's own shutdown (a
        // quit) is not a freeze yet.
        const double nowSeconds = static_cast<double>(now) / frequency;
        if (nowSeconds - quitChecked >= 0.5) {
            quitChecked = nowSeconds;
            if (LookAtThread(target, shared.mainThreadId).quitting)
                quitSeen = nowSeconds;
        }
        if (!quitOver && quitSeen > 0 && nowSeconds - quitSeen <= 3.0) {
            if (age < kQuitSeconds) {
                if (!quitWaiting)
                    Log(L"no heartbeat for %.0f s, but the game is shutting down (quitting): waiting up to %.0f s", age, kQuitSeconds);
                quitWaiting = true;
                continue;
            }
            Log(L"still shutting down after %.0f s: treated as a freeze", age);
            quitOver = true;
        }
        // Shaders being compiled (any thread): no capture while that goes on, however long, and the freeze limit counts
        // again from the end of the compile.
        if (shaderHold(threshold))
            continue;

        Capture(target, CaptureReason::kFreeze, count, [&](const fs::path& report) {
            if (shared.heartbeatCount == count)  // not one answer during the capture either
                OfferReport(shared, args.pid, report, UntilAnswering(shared, count));
        });
        stallCaptured = true;
    }

    DWORD exitCode = 0;
    if (GetExitCodeProcess(target.process, &exitCode) && exitCode != STILL_ACTIVE)
        Log(L"the game exited (exit code 0x%08lX%s)", exitCode, exitCode == 0 ? L", a normal quit" : L"");
    else
        Log(L"the game exited");
    if (crashReady)
        handleCrashes();  // a slot made ready just before the end
    // Died with an error code, and nothing handed a crash over (a fast fail with Windows Error Reporting off, a crash
    // before the handlers were in place, the process killed): a report from the exit code and Windows' own record.
    if (crashesSeen.empty() && exitCode != STILL_ACTIVE && IsCrashExitCode(exitCode))
        crashReport = ReportGameEnded(target, exitCode, lastModules);
    if (shared.settings.crashPrompt && !crashReport.empty()) {
        wchar_t self[MAX_PATH]{};
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        AskToOpenCrashReport(crashReport,
                             target.game == Game::kFallout4  ? L"Fallout 4"
                           : target.game == Game::kStarfield ? L"Starfield"
                                                             : L"Skyrim",
                             fs::path(self).parent_path() / L"DumpDiver.png");
    }
    // The WER module is listed for the current user only while a game uses it.
    if (shared.werModule[0]) {
        const LONG removed = RegDeleteKeyValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\Windows Error Reporting\\RuntimeExceptionHelperModules",
                                                shared.werModule);
        Log(L"WER module %s for this user", removed == ERROR_SUCCESS ? L"no longer listed" : L"was not listed any more");
    }
    // A prompt still up opens the report of a game that was ended while frozen: let it finish first.
    WaitForFreezePrompt(5000);
    // The view stays mapped until the helper ends: a freeze prompt still closing reads it.
    CloseHandle(mapping);
    CloseHandle(target.process);
    return 0;
}
