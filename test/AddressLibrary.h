#pragma once

#include <cstdint>
#include <filesystem>
#include <string>

namespace dd::plugin
{
    // The offset in the game executable of a function, from the Address Library file the player has installed in
    // Data/SKSE/Plugins (version-1-5-97-0.bin for 1.5.97, versionlib-<version>-0.bin for 1.6 and later; formats 1, 2
    // and 5 are read). seId is looked up for 1.5.x, aeId for 1.6 and later. Returns 0 and sets why when there is none.
    std::uint32_t AddressLibraryOffset(const std::filesystem::path& pluginDir, std::uint32_t runtime, std::uint64_t seId,
                                       std::uint64_t aeId, std::string& why);
}
