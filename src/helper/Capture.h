#pragma once

#include "common/Protocol.h"
#include "helper/Snapshot.h"

#include <windows.h>

#include <filesystem>
#include <functional>
#include <string>
#include <unordered_map>

namespace dd::helper
{
    struct Target
    {
        HANDLE        process = nullptr;
        std::uint32_t pid = 0;
        const Header* shared = nullptr;
        Game          game = Game::kUnknown;
        std::wstring  exePath;
        HWND          window = nullptr;
    };

    // Samples the game, analyses it and writes the report (and dump). Returns the report path. reportWritten runs
    // once the report files exist and before the dump is written, so a prompt can come up without waiting for it.
    std::filesystem::path Capture(Target& target, CaptureReason reason, std::uint64_t heartbeatCountAtStart,
                                  const std::function<void(const std::filesystem::path&)>& reportWritten = {});

    // The game handed a crash over (its handlers or the WER module): writes the dump with the crash's exception and
    // registers while the crashing thread waits, reads what the crashing code worked on, sets done (the game goes on to
    // its end and any crash logger's report), then writes the report. Returns the report path.
    std::filesystem::path CaptureCrash(Target& target, const CrashSlot& slot, HANDLE done);
    // Exit codes that mean the game died (NTSTATUS errors, the C runtime's abort), not that it was closed.
    bool IsCrashExitCode(std::uint32_t exitCode);
    // The game ended with such a code and handed no crash over: a report from the exit code and Windows' own record of
    // the crash (Event 1000). modules: the game's modules as last seen (it is gone now).
    std::filesystem::path ReportGameEnded(Target& target, std::uint32_t exitCode, const std::vector<Module>& modules);

    // One quick look at a thread's stack: is code from a module whose name contains `part` on it?
    bool ThreadInModule(const Target& target, std::uint32_t tid, std::wstring_view part);

    // One quick look at the main thread before a freeze is called: compiling shaders, or in the game's own shutdown
    // code (a quit that takes a while)?
    struct ThreadLook
    {
        bool shaderCompile = false;
        bool quitting = false;
    };
    ThreadLook LookAtThread(const Target& target, std::uint32_t tid);

    // How many of the game's threads are compiling shaders right now: their stack is inside a shader compiler
    // (d3dcompiler_*.dll, dxcompiler.dll), on the main thread or on worker threads, as Community Shaders, ENB and the
    // game compile. Only threads that used CPU since the last look are walked (all of them on the first look).
    struct ShaderWatch
    {
        std::unordered_map<std::uint32_t, std::uint64_t> cpu;  // each thread's CPU time at the last look (100 ns)
    };
    int ThreadsCompilingShaders(const Target& target, ShaderWatch& watch);
    bool IsShaderCompiler(const std::wstring& moduleName);

    // Code shape of a GPU query poll: a call through vtable slot 0xE8
    // (ID3D11DeviceContext::GetData) shortly before the return address.
    bool LooksLikeGpuPoll(const std::uint8_t* code, std::size_t size);

    // Game job lists (BSJobs) the threads' registers point at that still have unfinished jobs: each candidate must
    // match the job list layout in memory (count, handed-out index, stages, pending counters, entries pointing into
    // loaded code), or it is ignored. Reads memory only.
    std::vector<JobListWait> FindJobLists(HANDLE process, const Snapshot& snapshot);

    // Reads the lists again: confirmed when nothing moved (the same jobs handed out and pending).
    void ConfirmJobLists(HANDLE process, std::vector<JobListWait>& lists);

    // Video memory the process uses on each graphics card, with the card's size and everyone's use, from Windows'
    // GPU memory performance counters (Windows 10 1709 and later; empty where they are missing). Reads counters
    // only: nothing in the process is touched.
    std::vector<VideoMemory> CollectVideoMemory(std::uint32_t processId);

    // Whether 8 bytes make sense as a BSReadWriteLock {writer thread id, count word}: free, held for reading by a few
    // readers, or held for writing by a thread with a small count. Memory a lock no longer lives in (freed and reused)
    // fails this; the game's lock wait can never succeed on it.
    bool LooksLikeReadWriteLock(std::uint64_t raw);
    bool LooksLikeReadWriteLockFor(Game game, std::uint64_t raw);

    // Reads {owner thread, count} as a BSSpinLock, or a write-held BSReadWriteLock.
    bool DecodeLock(std::uint64_t raw, std::uint32_t& owner, std::uint32_t& count, bool& readWrite);
    bool DecodeLockFor(Game game, std::uint64_t raw, std::uint32_t& owner, std::uint32_t& count, bool& readWrite);
}
