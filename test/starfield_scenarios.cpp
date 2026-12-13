// Live end-to-end Starfield scenarios: runs DumpDiverStarfieldTestHost.exe with the REAL
// DumpDiverStarfield.dll, DumpDiverHelperStarfield.exe, and DumpDiverWerStarfield.dll on a private
// desktop, reproduces each Starfield crash/freeze, and verifies Dump Diver's report and JSON verdict.
//
//   dd_starfield_scenarios <DumpDiverStarfieldTestHost.exe> <DumpDiverStarfield.dll>
//                          <DumpDiverHelperStarfield.exe> <DDTestCulprit.dll> <DDTestDecoy.dll> [scenario]
//
// Set DD_SF_SAVE_CORPUS=<dir> to copy produced .ddsnap captures into <dir> as standin-<scenario>.ddsnap.

#include <windows.h>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace
{
    struct Expectation
    {
        const wchar_t* scenario;
        const char*    kind;
        const char*    suspect;
        const char*    minConfidence;
        const char*    record = nullptr;
        bool           noReport = false;
        const char*    json = nullptr;
        const char*    json2 = nullptr;
        const wchar_t* loggerDll = nullptr;    // if set, copy DDTestCrashLogger.dll under this filename
        const wchar_t* loggerMarker = nullptr; // marker file in out/ the companion crash logger must write
    };

    const Expectation kScenarios[] = {
        // SFSE permanent task running game loop: task tracking must name DDTestCulprit.dll and mark SFSE permanent task
        { L"sf-permanent-task-spin", "main_thread_loop_in_game", "DDTestCulprit.dll", "Medium", nullptr, false,
          "\"game\": \"Starfield\"", "SFSE permanent task" },
        // Starfield Creation Engine 2 BSReadWriteLock (0x00400000 + WaitOnAddress) held by plugin worker
        { L"sf-ce2-rwlock-wait", "engine_lock_wait", "DDTestCulprit.dll", "Medium", nullptr, false, "\"game\": \"Starfield\"" },
        // Starfield Creation Engine 2 BSSpinLock (0x00010000 + WaitOnAddress) held by plugin worker
        { L"sf-ce2-spinlock-wait", "engine_lock_wait", "DDTestCulprit.dll", "Medium", nullptr, false, "\"game\": \"Starfield\"" },
        // Starfield Creation Engine 2 BSReadWriteLock left held by SFSE kPostDataLoad listener after startup thread exits
        { L"sf-ce2-lock-left-held", "lock_left_held", "DDTestCulprit.dll", "High", nullptr, false, "\"game\": \"Starfield\"" },
        // Starfield v2 BTDX GNRL .ba2 archive cut short, read through Starfield BSResource::LooseFileStream (+0x18/+0x38)
        { L"sf-ba2-cut-short", "archive_cut_short", nullptr, nullptr, nullptr, false, "DDTestCutSF.ba2", "textures\\\\test\\\\b.dds" },
        // Normal Starfield LoadingMenu (vtable slot 7): must be watched and produce no false freeze report
        { L"sf-loading-normal", nullptr, nullptr, nullptr, nullptr, true },
        // Starfield engine loop on TESObjectREFR/TESNPC/TESObjectCELL (0x18/0x28/0x2E/0x98/0xB0)
        { L"sf-engine-loop-record", "main_thread_loop_in_game", nullptr, nullptr, "DDTestStarfield.esm", false,
          "\"game\": \"Starfield\"" },
        // Hidden message box behind Starfield
        { L"sf-hidden-dialog", "hidden_dialog", "DDTestCulprit.dll", "High" },
        // Windows WCT deadlock on Starfield
        { L"sf-deadlock", "deadlock", "DDTestCulprit.dll", "High" },
        // Starfield crash: access violation in plugin (also verifies live PDB GUID/age + suspect SHA-256 + exception journal)
        { L"sf-crash-av-plugin", "crash", "DDTestCulprit.dll", "Medium", nullptr, false, "\"pdb\": \"", "\"sha256\": \"" },
        // Starfield crash-logger coexistence: Trainwreck.dll installed via SetUnhandledExceptionFilter must still fire!
        { L"sf-crash-with-trainwreck", "crash", "DDTestCulprit.dll", "Medium", nullptr, false,
          "Trainwreck.dll is loaded too and writes its own crash log after this report", nullptr,
          L"Trainwreck.dll", L"trainwreck_log.txt" },
        // Starfield crash: null/invalid function pointer jump (RIP=0) called from plugin
        { L"sf-crash-null-call", "crash", "DDTestCulprit.dll", "Low", nullptr, false,
          "invalid function pointer called from DDTestCulprit.dll" },
        // Starfield crash: game crash with Starfield TESObjectREFR + TESFullName BSStringPool::Entry ("Vasco") in registers
        { L"sf-crash-form-fullname", "crash", nullptr, nullptr, nullptr, false, "[0x0A000801]", "Vasco" },
        // Starfield crash: heap corruption in plugin (Low lead)
        { L"sf-crash-heap", "crash", "DDTestCulprit.dll", "Low" },
        // Starfield crash: stack overflow in plugin
        { L"sf-crash-stack", "crash", "DDTestCulprit.dll", "Medium" },
        // Starfield crash: shared CRT abort
        { L"sf-crash-abort", "crash", "DDTestCrtCulprit.dll", "Medium" },
        // Starfield crash: __fastfail caught live by DumpDiverWerStarfield.dll
        { L"sf-crash-fastfail", "crash", "DDTestCulprit.dll", "Medium" },
    };

    int Rank(const std::string& confidence)
    {
        return confidence == "High" ? 3 : confidence == "Medium" ? 2 : confidence == "Low" ? 1 : 0;
    }

    std::string ValueAfter(const std::string& json, const std::string& key, std::size_t from = 0)
    {
        const std::size_t at = json.find("\"" + key + "\": \"", from);
        if (at == std::string::npos)
            return {};
        const std::size_t start = at + key.size() + 5;
        const std::size_t end = json.find('"', start);
        return json.substr(start, end - start);
    }

    std::string ReadFile(const fs::path& file)
    {
        std::ifstream      in(file, std::ios::binary);
        std::ostringstream text;
        text << in.rdbuf();
        return text.str();
    }

    fs::path WaitForReport(const fs::path& dir, std::chrono::seconds timeout)
    {
        const auto end = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < end) {
            std::error_code ec;
            for (const auto& item : fs::directory_iterator(dir, ec)) {
                if (item.path().extension() == L".json")
                    return item.path();
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }
        return {};
    }

    bool RunScenario(const Expectation& e, const fs::path& host, const fs::path& plugin, const fs::path& helper,
                     const fs::path& culprit, const fs::path& decoy, const wchar_t* desktop, const fs::path& saveCorpus)
    {
        wchar_t tempBuffer[MAX_PATH]{};
        GetTempPathW(MAX_PATH, tempBuffer);
        const fs::path root = fs::path(tempBuffer) / L"DumpDiverStarfieldScenarios" / e.scenario;
        std::error_code ec;
        fs::remove_all(root, ec);
        const fs::path plugins = root / L"Data" / L"SFSE" / L"Plugins";
        fs::create_directories(plugins / L"DumpDiver");
        fs::create_directories(root / L"out");
        fs::create_directories(root / L"logs" / L"Logs");
        fs::copy_file(host, root / L"DumpDiverStarfieldTestHost.exe");
        fs::copy_file(plugin, plugins / L"DumpDiver.dll");
        fs::copy_file(helper, plugins / L"DumpDiver" / L"DumpDiverHelper.exe");
        std::error_code werError;
        fs::copy_file(fs::path(helper).parent_path() / L"DumpDiverWer.dll", plugins / L"DumpDiver" / L"DumpDiverWer.dll", werError);
        fs::copy_file(culprit, plugins / L"DDTestCulprit.dll");
        std::error_code pdbError;
        fs::copy_file(fs::path(culprit).replace_extension(L".pdb"), plugins / L"DDTestCulprit.pdb", pdbError);
        fs::copy_file(decoy, plugins / L"DDTestDecoy.dll");
        std::error_code crtError;
        fs::copy_file(fs::path(culprit).parent_path() / L"DDTestCrtCulprit.dll", plugins / L"DDTestCrtCulprit.dll", crtError);
        if (e.loggerDll) {
            std::error_code logError;
            fs::copy_file(fs::path(culprit).parent_path() / L"DDTestCrashLogger.dll", plugins / e.loggerDll, logError);
        }
        {
            std::wofstream ini(plugins / L"DumpDiver.ini");
            ini << L"[General]\nOutputDir=" << (root / L"out").wstring() << L"\n"
                << L"[Freeze]\nFreezeSeconds=3\nLoadingScreenSeconds=4\nSampleMilliseconds=1500\nSampleHz=40\n"
                << L"WriteDump=0\nManualHotkey=none\n"
                << L"[Crash]\nCrashPrompt=0\n";
        }

        SetEnvironmentVariableW(L"DUMPDIVER_LOGDIR", (root / L"logs").c_str());
        std::wstring        command = L"\"" + (root / L"DumpDiverStarfieldTestHost.exe").wstring() + L"\" " + e.scenario;
        STARTUPINFOW        startup{ sizeof(startup) };
        startup.lpDesktop = const_cast<wchar_t*>(desktop);
        PROCESS_INFORMATION process{};
        if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, root.c_str(),
                            &startup, &process)) {
            wprintf(L"[%s] FAIL: cannot start the Starfield host (error %lu)\n", e.scenario, GetLastError());
            return false;
        }

        const fs::path report = WaitForReport(root / L"out", std::chrono::seconds(e.noReport ? 14 : 45));
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        TerminateProcess(process.hProcess, 0);
        WaitForSingleObject(process.hProcess, 5000);
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);

        if (e.noReport) {
            const std::string log = ReadFile(root / L"logs" / L"Logs" / L"DumpDiver.log");
            const bool        watched = log.find("watching loading screens") != std::string::npos;
            const bool        ok = report.empty() && watched;
            wprintf(L"[%s] %s: %s, loading screens %s\n", e.scenario, ok ? L"pass" : L"FAIL",
                    report.empty() ? L"no report" : L"unexpected report", watched ? L"watched" : L"NOT watched");
            return ok;
        }
        if (report.empty()) {
            wprintf(L"[%s] FAIL: no report (see %s)\n", e.scenario, root.c_str());
            return false;
        }

        const std::string json = ReadFile(report);
        const std::string kind = ValueAfter(json, "kind");
        const std::size_t suspects = json.find("\"suspects\": [");
        const std::size_t suspectsEnd = json.find("\n    ],", suspects);
        const std::string suspectBlock =
            suspects == std::string::npos ? std::string() : json.substr(suspects, suspectsEnd - suspects);
        const std::string first = ValueAfter(suspectBlock, "module");
        const std::string confidence = ValueAfter(suspectBlock, "confidence");
        const std::size_t records = json.find("\"records\": [");
        const std::string recordBlock =
            records == std::string::npos ? std::string() : json.substr(records, json.find("\n    ],", records) - records);

        bool ok = kind == e.kind;
        if (e.suspect)
            ok = ok && first == e.suspect && Rank(confidence) >= Rank(e.minConfidence);
        else
            ok = ok && first.empty();
        if (e.record)
            ok = ok && recordBlock.find(e.record) != std::string::npos;
        if (suspectBlock.find("DDTestDecoy") != std::string::npos)
            ok = false;
        const bool jsonOk = !e.json || json.find(e.json) != std::string::npos;
        const bool json2Ok = !e.json2 || json.find(e.json2) != std::string::npos;
        bool       loggerOk = true;
        if (e.loggerMarker) {
            const std::string markerText = ReadFile(root / L"out" / e.loggerMarker);
            loggerOk = markerText.find("CRASH_LOGGER_FIRED") != std::string::npos;
        }
        ok = ok && jsonOk && json2Ok && loggerOk;

        wprintf(L"[%s] %s: kind=%S suspect=%S (%S)%S\n", e.scenario, ok ? L"pass" : L"FAIL", kind.c_str(),
                first.empty() ? "none" : first.c_str(), confidence.c_str(),
                e.record ? (recordBlock.find(e.record) != std::string::npos ? " record found" : " RECORD MISSING") : "");
        if (!jsonOk)
            wprintf(L"    the report lacks %S\n", e.json);
        if (!json2Ok)
            wprintf(L"    the report lacks %S\n", e.json2);
        if (!loggerOk)
            wprintf(L"    companion crash logger did NOT write %s\n", e.loggerMarker);
        if (!ok)
            wprintf(L"    report: %s\n", report.c_str());

        if (ok && !saveCorpus.empty()) {
            fs::path snap = report;
            snap.replace_extension(L".ddsnap");
            if (fs::exists(snap, ec)) {
                fs::create_directories(saveCorpus, ec);
                fs::copy_file(snap, saveCorpus / (std::wstring(L"standin-") + e.scenario + L".ddsnap"),
                              fs::copy_options::overwrite_existing, ec);
            }
        }
        if (ok)
            fs::remove_all(root, ec);
        return ok;
    }
}

int wmain(int argc, wchar_t** argv)
{
    if (argc < 6) {
        fwprintf(stderr, L"usage: dd_starfield_scenarios <host> <plugin> <helper> <culprit> <decoy> [scenario]\n");
        return 2;
    }
    const wchar_t* only = argc > 6 ? argv[6] : nullptr;
    fs::path       saveCorpus;
    wchar_t        corpusBuf[MAX_PATH]{};
    if (GetEnvironmentVariableW(L"DD_SF_SAVE_CORPUS", corpusBuf, MAX_PATH) > 0)
        saveCorpus = corpusBuf;

    const wchar_t* desktopName = L"DumpDiverStarfieldTests";
    HDESK          desktop = CreateDesktopW(desktopName, nullptr, nullptr, 0, GENERIC_ALL, nullptr);
    if (!desktop) {
        fwprintf(stderr, L"cannot create the Starfield test desktop (error %lu)\n", GetLastError());
        return 3;
    }

    int failed = 0;
    for (const auto& e : kScenarios) {
        if (only && wcscmp(only, e.scenario) != 0)
            continue;
        if (!RunScenario(e, argv[1], argv[2], argv[3], argv[4], argv[5], desktopName, saveCorpus))
            ++failed;
    }
    CloseDesktop(desktop);
    wprintf(L"%d Starfield scenario(s) failed\n", failed);
    return failed ? 1 : 0;
}
