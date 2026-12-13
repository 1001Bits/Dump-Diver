#pragma once

#include "helper/Snapshot.h"

#include <windows.h>

#include <string>
#include <vector>

namespace dd::helper
{
    struct SystemThread
    {
        std::uint32_t tid = 0;
        std::uint64_t cpuTime100ns = 0;
        std::uint32_t contextSwitches = 0;
        std::uint32_t state = 0;
        std::uint32_t waitReason = 0;
    };

    struct Section
    {
        std::uint64_t start = 0;
        std::uint64_t end = 0;
        bool          writable = false;
        bool          executable = false;
    };

    std::vector<Module>       EnumerateModules(HANDLE process, const std::wstring& exePath);
    std::vector<SystemThread> QuerySystemThreads(std::uint32_t pid);
    std::vector<Section>      ImageSections(HANDLE process, std::uint64_t base);
    std::uint64_t             ThreadStartAddress(HANDLE thread);
    bool                      ThreadStack(HANDLE process, HANDLE thread, std::uint64_t& low, std::uint64_t& high);  // committed part
    std::wstring              ThreadName(HANDLE thread);
    std::wstring              ProcessImagePath(HANDLE process);
    HWND                      FindGameWindow(std::uint32_t pid);
    bool        ReadMemory(HANDLE process, std::uint64_t address, void* out, std::size_t size);
    std::wstring ReadModulePdbId(HANDLE process, std::uint64_t base, std::uint64_t size);
    std::wstring FileSha256(const std::wstring& path);

    // Mod Organizer keeps each mod in <instance>\mods\<name>, and Vortex hardlinks files from its staging folder into
    // the game folder. Returns <name>, "Overwrite", or "".
    std::wstring ModNameFromPath(const std::wstring& realPath, const std::wstring& gamePath = {},
                                 const std::wstring& gameDir = {});
    // For a file inside gameDir (e.g. Vortex hardlink deployment), looks up an NTFS hardlink outside gameDir.
    std::wstring ResolveHardlinkOutside(const std::wstring& path, const std::wstring& gameDir);
    ModuleKind   ClassifyModule(const Module& module, const std::wstring& gameDir, std::uint64_t exeBase);

    bool        IsInfrastructure(ModuleKind kind);  // never the culprit and skipped when attributing
    bool        IsBlameable(ModuleKind kind);
    bool        IsTestHarness(const std::wstring& name);
    bool        IsRuntimeRecordPatcher(const std::wstring& name);
    bool        CanChangeNpcFaces(const std::wstring& name);
    bool        IsShaderCompiler(const std::wstring& moduleName);
    bool        LooksLikeReadWriteLock(std::uint64_t raw);
    bool        LooksLikeReadWriteLockFor(Game game, std::uint64_t raw);
    bool        DecodeLock(std::uint64_t raw, std::uint32_t& owner, std::uint32_t& count, bool& readWrite);
    bool        DecodeLockFor(Game game, std::uint64_t raw, std::uint32_t& owner, std::uint32_t& count, bool& readWrite);
    const char* KindName(ModuleKind kind);
}
