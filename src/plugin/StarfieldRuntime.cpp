#include "plugin/StarfieldRuntime.h"

#if defined(DD_GAME_STARFIELD)

#include "GameplayOptionsReader.h"
#include "plugin/Log.h"
#include "plugin/Plugin.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <limits>
#include <vector>

namespace dd::plugin
{
    namespace
    {
        // --- Starfield Address Library v5 -----------------------------------------------------

        constexpr std::uint32_t kAlFormatV5 = 5;
        constexpr std::size_t   kAlHeaderSize = 96;
        constexpr std::size_t   kAlEntrySize = 4;

        std::vector<std::uint32_t> g_rvas;
        std::uintptr_t             g_moduleBase = 0;

        bool LoadAddressLibraryV5(const std::filesystem::path& path,
                                  std::uint32_t major, std::uint32_t minor,
                                  std::uint32_t build, std::uint32_t sub)
        {
            std::error_code ec;
            if (!std::filesystem::exists(path, ec) || ec)
                return false;
            const auto fileSize = std::filesystem::file_size(path, ec);
            if (ec || fileSize < kAlHeaderSize || fileSize > (64ull << 20))
                return false;

            std::ifstream file(path, std::ios::binary);
            if (!file)
                return false;
            std::vector<std::uint8_t> raw(static_cast<std::size_t>(fileSize));
            file.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(raw.size()));
            if (file.gcount() != static_cast<std::streamsize>(raw.size()))
                return false;

            auto readU32 = [&](std::size_t offset) -> std::uint32_t {
                std::uint32_t v = 0;
                std::memcpy(&v, raw.data() + offset, sizeof(v));
                return v;
            };

            const std::uint32_t format = readU32(0);
            const std::uint32_t v0 = readU32(4);
            const std::uint32_t v1 = readU32(8);
            const std::uint32_t v2 = readU32(12);
            const std::uint32_t v3 = readU32(16);
            const std::uint32_t ptrSize = readU32(84);
            const std::uint32_t count = readU32(92);

            if (format != kAlFormatV5) {
                DD_LOG_WARN("Address Library %ls: unsupported format %u (expected 5)", path.filename().c_str(), format);
                return false;
            }
            if (v0 != major || v1 != minor || v2 != build || v3 != sub) {
                DD_LOG_WARN("Address Library %ls: version mismatch (header %u.%u.%u.%u, runtime %u.%u.%u.%u)",
                            path.filename().c_str(), v0, v1, v2, v3, major, minor, build, sub);
                return false;
            }
            if (ptrSize != 8 || count == 0) {
                DD_LOG_WARN("Address Library %ls: invalid header (ptrSize=%u, count=%u)", path.filename().c_str(), ptrSize, count);
                return false;
            }
            const std::size_t needed = kAlHeaderSize + static_cast<std::size_t>(count) * kAlEntrySize;
            if (raw.size() < needed) {
                DD_LOG_WARN("Address Library %ls: truncated body", path.filename().c_str());
                return false;
            }

            g_rvas.resize(count);
            std::memcpy(g_rvas.data(), raw.data() + kAlHeaderSize, static_cast<std::size_t>(count) * kAlEntrySize);
            DD_LOG_INFO("Address Library v5 loaded: %ls (%u entries)", path.filename().c_str(), count);
            return true;
        }

        // Pure SEH read helper (no C++ objects with destructors).
        bool SafeReadBytes(std::uintptr_t addr, void* dst, std::size_t size) noexcept
        {
            if (addr < 0x10000u || !dst || size == 0)
                return false;
            __try {
                std::memcpy(dst, reinterpret_cast<const void*>(addr), size);
                return true;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        bool VerifyPrologue16(std::uintptr_t addr, const std::uint8_t (&expected)[16]) noexcept
        {
            std::uint8_t actual[16]{};
            if (!SafeReadBytes(addr, actual, sizeof(actual)))
                return false;
            return std::memcmp(actual, expected, sizeof(actual)) == 0;
        }

        // --- BGSSaveLoadGame::SaveGame & LoadGame hooks ---------------------------------------

        // Verified on Starfield 1.16.236 & 1.16.244 (matching Faster Saves Starfield).
        constexpr std::uint64_t kAlSaveGame = 98376;
        constexpr std::uint64_t kAlLoadGame = 98493;

        // mov [rsp+20h], r9 (5); mov [rsp+18h], r8 (5); mov [rsp+10h], rdx (5); 0x48...
        constexpr std::uint8_t kPrologueSaveGame[16] = {
            0x4C, 0x89, 0x4C, 0x24, 0x20, 0x4C, 0x89, 0x44,
            0x24, 0x18, 0x48, 0x89, 0x54, 0x24, 0x10, 0x48
        };

        // mov rax, rsp (3); mov [rax+10h], rdx (4); push rbp/rbx/rsi/rdi/r12/r13 (8); 0x41...
        constexpr std::uint8_t kPrologueLoadGame[16] = {
            0x48, 0x8B, 0xC4, 0x48, 0x89, 0x50, 0x10, 0x55,
            0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41
        };

        using SaveLoadFn = std::uintptr_t(__fastcall*)(void* a1, void* a2, void* a3, void* a4);

        std::uintptr_t   g_verifiedSaveGame = 0;
        std::uintptr_t   g_verifiedLoadGame = 0;
        SaveLoadFn       g_origSaveGame = nullptr;
        SaveLoadFn       g_origLoadGame = nullptr;
        std::atomic<int> g_saveDepth{ 0 };
        std::atomic<int> g_loadDepth{ 0 };

        struct SaveScope
        {
            SaveScope() noexcept
            {
                if (g_saveDepth.fetch_add(1, std::memory_order_acq_rel) == 0) {
                    SetState(kState_Saving, true);
                    PushEvent(EventType::kSaveGame);
                }
            }
            ~SaveScope() noexcept
            {
                if (g_saveDepth.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                    SetState(kState_Saving, false);
                    PushEvent(EventType::kPostSaveGame);
                }
            }
        };

        struct LoadScope
        {
            LoadScope() noexcept
            {
                if (g_loadDepth.fetch_add(1, std::memory_order_acq_rel) == 0) {
                    if (Header* shared = Shared())
                        shared->loadStartQpc = Qpc();
                    SetState(kState_LoadingSave, true);
                    PushEvent(EventType::kPreLoadGame);
                }
            }
            ~LoadScope() noexcept
            {
                if (g_loadDepth.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                    SetState(kState_LoadingSave, false);
                    PushEvent(EventType::kPostLoadGame, 1);
                }
            }
        };

        std::uintptr_t __fastcall DetourSaveGame(void* a1, void* a2, void* a3, void* a4)
        {
            SaveScope scope;
            return g_origSaveGame(a1, a2, a3, a4);
        }

        std::uintptr_t __fastcall DetourLoadGame(void* a1, void* a2, void* a3, void* a4)
        {
            LoadScope scope;
            return g_origLoadGame(a1, a2, a3, a4);
        }

        void WriteAbsJump(std::uint8_t* dst, std::uintptr_t target) noexcept
        {
            dst[0] = 0xFF;
            dst[1] = 0x25;
            dst[2] = 0x00;
            dst[3] = 0x00;
            dst[4] = 0x00;
            dst[5] = 0x00;
            std::memcpy(dst + 6, &target, sizeof(target));
        }

        bool FitsRel32(std::uintptr_t from, std::uintptr_t to) noexcept
        {
            const std::int64_t delta = static_cast<std::int64_t>(to) - static_cast<std::int64_t>(from + 5);
            return delta >= static_cast<std::int64_t>(INT32_MIN) && delta <= static_cast<std::int64_t>(INT32_MAX);
        }

        void* AllocNear(std::uintptr_t target, std::size_t size) noexcept
        {
            SYSTEM_INFO si{};
            GetSystemInfo(&si);
            const std::uintptr_t gran = si.dwAllocationGranularity ? si.dwAllocationGranularity : 0x10000u;
            const std::uintptr_t minAddr = reinterpret_cast<std::uintptr_t>(si.lpMinimumApplicationAddress);
            const std::uintptr_t maxAddr = reinterpret_cast<std::uintptr_t>(si.lpMaximumApplicationAddress);
            constexpr std::uintptr_t kWindow = 0x70000000u;  // 1.75 GB < 2 GB rel32 range

            const std::uintptr_t low = target > minAddr + kWindow ? target - kWindow : minAddr;
            const std::uintptr_t high = target + kWindow < maxAddr ? target + kWindow : maxAddr;

            auto tryDirection = [&](bool upward) -> void* {
                std::uintptr_t cursor = upward ? ((target + gran) & ~(gran - 1)) : (target & ~(gran - 1));
                for (int steps = 0; steps < 4096; ++steps) {
                    if (upward && cursor >= high)
                        break;
                    if (!upward && cursor <= low)
                        break;
                    MEMORY_BASIC_INFORMATION mbi{};
                    if (!VirtualQuery(reinterpret_cast<LPCVOID>(cursor), &mbi, sizeof(mbi)))
                        break;
                    if (mbi.State == MEM_FREE && mbi.RegionSize >= size) {
                        const std::uintptr_t base = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress);
                        const std::uintptr_t end = base + mbi.RegionSize;
                        std::uintptr_t cand = upward
                                                  ? ((base + gran - 1) & ~(gran - 1))
                                                  : ((end - size) & ~(gran - 1));
                        if (cand >= low && cand + size <= high && cand >= base && cand + size <= end &&
                            FitsRel32(target, cand)) {
                            if (void* mem = VirtualAlloc(reinterpret_cast<LPVOID>(cand), size, MEM_COMMIT | MEM_RESERVE,
                                                         PAGE_READWRITE)) {
                                return mem;
                            }
                        }
                    }
                    if (upward) {
                        const std::uintptr_t next = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
                        if (next <= cursor)
                            break;
                        cursor = (next + gran - 1) & ~(gran - 1);
                    } else {
                        const std::uintptr_t base = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress);
                        if (base <= gran || base <= low)
                            break;
                        cursor = (base - gran) & ~(gran - 1);
                    }
                }
                return nullptr;
            };

            if (void* p = tryDirection(true))
                return p;
            return tryDirection(false);
        }

        // Installs a safe inline hook on a function whose 16-byte prologue was verified at SFSEPlugin_Load.
        // If untouched, patches a 5-byte near jump (or 14-byte absolute fallback).
        // If another plugin (e.g. FasterSavesSF via Detours/MinHook) installed a 5-byte E9 jump during
        // SFSEPlugin_Load, chains cleanly in front of that detour so both plugins run.
        bool InstallVerifiedHook(const char* name, std::uintptr_t target,
                                 const std::uint8_t (&expectedPrologue)[16],
                                 std::size_t stealLenNear, std::size_t stealLenFar,
                                 void* detour, SaveLoadFn& origOut)
        {
            if (target == 0)
                return false;

            std::uint8_t current[16]{};
            if (!SafeReadBytes(target, current, sizeof(current))) {
                DD_LOG_WARN("%s: target 0x%llx unreadable; hook skipped", name, static_cast<unsigned long long>(target));
                return false;
            }

            const bool untouched = (std::memcmp(current, expectedPrologue, sizeof(current)) == 0);
            const bool chainedE9 = (!untouched && current[0] == 0xE9);

            if (!untouched && !chainedE9) {
                DD_LOG_WARN("%s: unexpected bytes at 0x%llx (first=0x%02X); hook skipped for safety",
                            name, static_cast<unsigned long long>(target), current[0]);
                return false;
            }

            if (chainedE9) {
                std::int32_t oldRel = 0;
                std::memcpy(&oldRel, current + 1, sizeof(oldRel));
                const std::uintptr_t existingTarget =
                    static_cast<std::uintptr_t>(static_cast<std::int64_t>(target + 5) + oldRel);

                auto* stub = static_cast<std::uint8_t*>(AllocNear(target, 64));
                if (!stub) {
                    DD_LOG_WARN("%s: cannot allocate near relay for chained hook; skipped", name);
                    return false;
                }
                WriteAbsJump(stub, reinterpret_cast<std::uintptr_t>(detour));
                DWORD oldStub = 0;
                VirtualProtect(stub, 64, PAGE_EXECUTE_READ, &oldStub);
                FlushInstructionCache(GetCurrentProcess(), stub, 64);

                origOut = reinterpret_cast<SaveLoadFn>(existingTarget);

                const auto newRel = static_cast<std::int32_t>(
                    static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(stub)) -
                    static_cast<std::int64_t>(target + 5));
                std::uint8_t patch[5]{};
                patch[0] = 0xE9;
                std::memcpy(patch + 1, &newRel, sizeof(newRel));

                DWORD oldProt = 0;
                if (!VirtualProtect(reinterpret_cast<LPVOID>(target), sizeof(patch), PAGE_EXECUTE_READWRITE, &oldProt)) {
                    origOut = nullptr;
                    DD_LOG_WARN("%s: VirtualProtect failed (error %lu)", name, GetLastError());
                    return false;
                }
                std::memcpy(reinterpret_cast<void*>(target), patch, sizeof(patch));
                VirtualProtect(reinterpret_cast<LPVOID>(target), sizeof(patch), oldProt, &oldProt);
                FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<LPCVOID>(target), sizeof(patch));

                DD_LOG_INFO("%s: hooked (chained ahead of existing E9 hook at exe+0x%llx)",
                            name, static_cast<unsigned long long>(target - g_moduleBase));
                return true;
            }

            // Untouched target: prefer a compact 5-byte near jump via a near relay; fall back to 14-byte abs jump.
            if (auto* stub = static_cast<std::uint8_t*>(AllocNear(target, 64))) {
                WriteAbsJump(stub, reinterpret_cast<std::uintptr_t>(detour));
                std::uint8_t* trampoline = stub + 16;
                std::memcpy(trampoline, current, stealLenNear);
                WriteAbsJump(trampoline + stealLenNear, target + stealLenNear);

                DWORD oldStub = 0;
                VirtualProtect(stub, 64, PAGE_EXECUTE_READ, &oldStub);
                FlushInstructionCache(GetCurrentProcess(), stub, 64);

                origOut = reinterpret_cast<SaveLoadFn>(trampoline);

                const auto rel = static_cast<std::int32_t>(
                    static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(stub)) -
                    static_cast<std::int64_t>(target + 5));
                std::uint8_t patch[16]{};
                std::memset(patch, 0x90, stealLenNear);
                patch[0] = 0xE9;
                std::memcpy(patch + 1, &rel, sizeof(rel));

                DWORD oldProt = 0;
                if (!VirtualProtect(reinterpret_cast<LPVOID>(target), stealLenNear, PAGE_EXECUTE_READWRITE, &oldProt)) {
                    origOut = nullptr;
                    DD_LOG_WARN("%s: VirtualProtect failed (error %lu)", name, GetLastError());
                    return false;
                }
                std::memcpy(reinterpret_cast<void*>(target), patch, stealLenNear);
                VirtualProtect(reinterpret_cast<LPVOID>(target), stealLenNear, oldProt, &oldProt);
                FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<LPCVOID>(target), stealLenNear);

                DD_LOG_INFO("%s: hooked at exe+0x%llx (5-byte near jump)",
                            name, static_cast<unsigned long long>(target - g_moduleBase));
                return true;
            }

            // Fallback: 14-byte absolute jump + NOP padding (stealLenFar == 15).
            auto* trampoline = static_cast<std::uint8_t*>(
                VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
            if (!trampoline) {
                DD_LOG_WARN("%s: VirtualAlloc failed for trampoline", name);
                return false;
            }
            std::memcpy(trampoline, current, stealLenFar);
            WriteAbsJump(trampoline + stealLenFar, target + stealLenFar);
            DWORD oldStub = 0;
            VirtualProtect(trampoline, 64, PAGE_EXECUTE_READ, &oldStub);
            FlushInstructionCache(GetCurrentProcess(), trampoline, 64);

            origOut = reinterpret_cast<SaveLoadFn>(trampoline);

            std::uint8_t patch[16]{};
            std::memset(patch, 0x90, stealLenFar);
            WriteAbsJump(patch, reinterpret_cast<std::uintptr_t>(detour));

            DWORD oldProt = 0;
            if (!VirtualProtect(reinterpret_cast<LPVOID>(target), stealLenFar, PAGE_EXECUTE_READWRITE, &oldProt)) {
                origOut = nullptr;
                DD_LOG_WARN("%s: VirtualProtect failed (error %lu)", name, GetLastError());
                return false;
            }
            std::memcpy(reinterpret_cast<void*>(target), patch, stealLenFar);
            VirtualProtect(reinterpret_cast<LPVOID>(target), stealLenFar, oldProt, &oldProt);
            FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<LPCVOID>(target), stealLenFar);

            DD_LOG_INFO("%s: hooked at exe+0x%llx (14-byte absolute jump)",
                        name, static_cast<unsigned long long>(target - g_moduleBase));
            return true;
        }

        // --- Native Starfield Gameplay Options (DumpDiverSF.esm) ------------------------------

        struct GpoBinding
        {
            const char*                    edid;
            const wchar_t*                 iniKey;
            bool                           isBool;
            std::uint32_t HelperSettings::*field;
            std::uint32_t                  minVal;
            std::uint32_t                  maxVal;
        };

        constexpr GpoBinding kGpoBindings[] = {
            { "DD_FreezeSeconds",         L"FreezeSeconds",         false, &HelperSettings::freezeSeconds,         3,  600  },
            { "DD_LoadingSeconds",        L"LoadingSeconds",        false, &HelperSettings::loadingSeconds,        10, 3600 },
            { "DD_LoadingScreenSeconds",  L"LoadingScreenSeconds",  false, &HelperSettings::loadingScreenSeconds,  1,  3600 },
            { "DD_LoadingScreenAdaptive", L"LoadingScreenAdaptive", true,  &HelperSettings::loadingScreenAdaptive, 0,  1    },
            { "DD_FreezePrompt",          L"FreezePrompt",          true,  &HelperSettings::freezePrompt,          0,  1    },
            { "DD_WriteDump",             L"WriteDump",             true,  &HelperSettings::writeDump,             0,  1    },
            { "DD_KeepRecoveredStalls",   L"KeepRecoveredStalls",   true,  &HelperSettings::keepRecovered,         0,  1    },
        };
        constexpr std::size_t kGpoCount = std::size(kGpoBindings);

        sf_gpo::Reader                  g_gpoReader;
        std::array<void*, kGpoCount>    g_gpoForms{};
        std::atomic<bool>               g_gpoActive{ false };
        std::uint64_t                   g_lastGpoSyncQpc = 0;

        void SyncGameplayOptions(bool initial) noexcept
        {
            Header* shared = Shared();
            if (!shared || !g_gpoActive.load(std::memory_order_acquire))
                return;

            for (std::size_t i = 0; i < kGpoCount; ++i) {
                void* opt = g_gpoForms[i];
                if (!opt)
                    continue;
                const GpoBinding& b = kGpoBindings[i];
                std::uint32_t     value = 0;
                if (b.isBool) {
                    bool bv = false;
                    if (!g_gpoReader.ReadBool(opt, bv))
                        continue;
                    value = bv ? 1u : 0u;
                } else {
                    float fv = 0.0f;
                    if (!g_gpoReader.ReadFloat(opt, fv) || !std::isfinite(fv))
                        continue;
                    const long rounded = std::lround(fv);
                    const std::uint32_t raw = rounded < 0 ? 0u : static_cast<std::uint32_t>(rounded);
                    value = std::clamp<std::uint32_t>(raw, b.minVal, b.maxVal);
                }
                auto& field = shared->settings.*b.field;
                if (value != field) {
                    DD_LOG_INFO("gameplay option %s (%ls): %u -> %u%s",
                                b.edid, b.iniKey, field, value, initial ? " (initial)" : "");
                    InterlockedExchange(reinterpret_cast<volatile LONG*>(&field), static_cast<LONG>(value));
                }
            }
        }
    }  // namespace

    std::uintptr_t LookupStarfieldAddress(std::uint64_t addressLibId) noexcept
    {
        if (g_moduleBase == 0 || addressLibId >= g_rvas.size())
            return 0;
        const std::uint32_t rva = g_rvas[static_cast<std::size_t>(addressLibId)];
        return rva ? (g_moduleBase + rva) : 0;
    }

    void InitStarfieldRuntime(const std::filesystem::path& pluginDir, std::uint32_t runtimeVersion)
    {
        g_moduleBase = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
        const std::uint32_t major = runtimeVersion >> 24;
        const std::uint32_t minor = (runtimeVersion >> 16) & 0xFFu;
        const std::uint32_t build = (runtimeVersion >> 4) & 0xFFFu;
        const std::uint32_t sub = runtimeVersion & 0xFu;

        wchar_t fname[64]{};
        swprintf_s(fname, L"versionlib-%u-%u-%u-%u.bin", major, minor, build, sub);
        bool loaded = LoadAddressLibraryV5(pluginDir / fname, major, minor, build, sub);
        if (!loaded && sub != 0) {
            swprintf_s(fname, L"versionlib-%u-%u-%u-0.bin", major, minor, build);
            loaded = LoadAddressLibraryV5(pluginDir / fname, major, minor, build, 0);
        }
        if (!loaded) {
            DD_LOG_WARN("Starfield Address Library v5 not found (%ls) — save/load hooks, UI loading check, and Gameplay Options inactive (DumpDiver.ini remains active)",
                        fname);
            return;
        }

        // Verify SaveGame & LoadGame 16-byte prologues NOW (before later plugins install Detours hooks),
        // deferring actual patching until kPostLoad so FasterSavesSF also passes its own prologue check.
        if (const std::uintptr_t addr = LookupStarfieldAddress(kAlSaveGame)) {
            if (VerifyPrologue16(addr, kPrologueSaveGame)) {
                g_verifiedSaveGame = addr;
                DD_LOG_INFO("BGSSaveLoadGame::SaveGame verified (AL %llu -> exe+0x%llx, 16-byte prologue OK)",
                            static_cast<unsigned long long>(kAlSaveGame),
                            static_cast<unsigned long long>(addr - g_moduleBase));
            } else {
                DD_LOG_WARN("BGSSaveLoadGame::SaveGame (AL %llu -> exe+0x%llx) prologue mismatch; hook disabled",
                            static_cast<unsigned long long>(kAlSaveGame),
                            static_cast<unsigned long long>(addr - g_moduleBase));
            }
        }

        if (const std::uintptr_t addr = LookupStarfieldAddress(kAlLoadGame)) {
            if (VerifyPrologue16(addr, kPrologueLoadGame)) {
                g_verifiedLoadGame = addr;
                DD_LOG_INFO("BGSSaveLoadGame::LoadGame verified (AL %llu -> exe+0x%llx, 16-byte prologue OK)",
                            static_cast<unsigned long long>(kAlLoadGame),
                            static_cast<unsigned long long>(addr - g_moduleBase));
            } else {
                DD_LOG_WARN("BGSSaveLoadGame::LoadGame (AL %llu -> exe+0x%llx) prologue mismatch; hook disabled",
                            static_cast<unsigned long long>(kAlLoadGame),
                            static_cast<unsigned long long>(addr - g_moduleBase));
            }
        }

        // Initialize native Gameplay Options reader (AL 47401 TESForm::LookupByID & AL 84977 GetValue).
        const std::uintptr_t lookupByIdAddr = LookupStarfieldAddress(sf_gpo::kAlLookupByID);
        const std::uintptr_t getValueAddr = LookupStarfieldAddress(sf_gpo::kAlGameplayOptionGetValue);
        if (g_gpoReader.Initialize(lookupByIdAddr, getValueAddr)) {
            DD_LOG_INFO("Gameplay Options reader ready (AL %llu -> exe+0x%llx, AL %llu -> exe+0x%llx)",
                        static_cast<unsigned long long>(sf_gpo::kAlLookupByID),
                        static_cast<unsigned long long>(lookupByIdAddr - g_moduleBase),
                        static_cast<unsigned long long>(sf_gpo::kAlGameplayOptionGetValue),
                        static_cast<unsigned long long>(getValueAddr ? getValueAddr - g_moduleBase : 0));
        } else {
            DD_LOG_WARN("Gameplay Options reader unavailable (AL %llu prologue mismatch or missing); using DumpDiver.ini",
                        static_cast<unsigned long long>(sf_gpo::kAlLookupByID));
        }
    }

    void InstallStarfieldSaveLoadHooks()
    {
        if (g_verifiedSaveGame) {
            InstallVerifiedHook("BGSSaveLoadGame::SaveGame", g_verifiedSaveGame, kPrologueSaveGame,
                                5, 15, reinterpret_cast<void*>(&DetourSaveGame), g_origSaveGame);
        }
        if (g_verifiedLoadGame) {
            InstallVerifiedHook("BGSSaveLoadGame::LoadGame", g_verifiedLoadGame, kPrologueLoadGame,
                                7, 15, reinterpret_cast<void*>(&DetourLoadGame), g_origLoadGame);
        }
    }

    void OnStarfieldDataLoaded()
    {
        if (!g_gpoReader.IsReady())
            return;

        std::uint32_t baseFormId = 0;
        if (!g_gpoReader.DiscoverModBase("Frozen after (seconds)", baseFormId)) {
            DD_LOG_INFO("DumpDiverSF.esm not loaded; using DumpDiver.ini for all settings");
            return;
        }

        std::size_t found = 0;
        for (std::size_t i = 0; i < kGpoCount; ++i) {
            void* opt = g_gpoReader.LookupOptionByIndex(baseFormId, static_cast<std::uint32_t>(i + 1));
            g_gpoForms[i] = opt;
            if (opt)
                ++found;
        }

        if (found == 0) {
            DD_LOG_WARN("DumpDiverSF.esm baseFormId=0x%08X discovered but 0/%zu Gameplay Options resolved; using DumpDiver.ini",
                        baseFormId, kGpoCount);
            return;
        }

        g_gpoActive.store(true, std::memory_order_release);
        DD_LOG_INFO("DumpDiverSF.esm detected (baseFormId=0x%08X): %zu/%zu Gameplay Options active (syncing live)",
                    baseFormId, found, kGpoCount);
        SyncGameplayOptions(true);
        g_lastGpoSyncQpc = Qpc();
    }

    void PollStarfieldGameplayOptions(std::uint64_t nowQpc)
    {
        if (!g_gpoActive.load(std::memory_order_acquire))
            return;
        const Header* shared = Shared();
        if (!shared || !shared->qpcFrequency)
            return;
        // Sync every 500 ms on the main thread.
        const std::uint64_t interval = shared->qpcFrequency / 2;
        if (g_lastGpoSyncQpc && nowQpc > g_lastGpoSyncQpc && (nowQpc - g_lastGpoSyncQpc) < interval)
            return;
        g_lastGpoSyncQpc = nowQpc;
        SyncGameplayOptions(false);
    }
}

#endif
