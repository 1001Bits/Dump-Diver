#pragma once

#include <cstdint>
#include <filesystem>

namespace dd::plugin
{
#if defined(DD_GAME_STARFIELD)
    // Loads Starfield Address Library v5 (versionlib-<ver>.bin) from pluginDir,
    // verifies BGSSaveLoadGame::SaveGame (AL 98376) and LoadGame (AL 98493) 16-byte prologues,
    // and initializes the native Gameplay Options reader (AL 47401 & AL 84977).
    void InitStarfieldRuntime(const std::filesystem::path& pluginDir, std::uint32_t runtimeVersion);

    // Called at SFSE kPostLoad (after all plugins finish SFSEPlugin_Load): installs the verified
    // BGSSaveLoadGame::SaveGame and LoadGame hooks, chaining cleanly if another plugin hooked first.
    void InstallStarfieldSaveLoadHooks();

    // Called at SFSE kPostDataLoad: resolves DumpDiverSF.esm Gameplay Option forms (if present)
    // and syncs their initial values into shared HelperSettings.
    void OnStarfieldDataLoaded();

    // Called from the main-thread heartbeat: syncs live Gameplay Option values into shared
    // HelperSettings whenever options change (no-op when DumpDiverSF.esm is absent).
    void PollStarfieldGameplayOptions(std::uint64_t nowQpc);

    // O(1) lookup in the loaded Starfield Address Library v5 database.
    // Returns 0 if the database is not loaded or the ID is missing.
    std::uintptr_t LookupStarfieldAddress(std::uint64_t addressLibId) noexcept;
#endif
}
