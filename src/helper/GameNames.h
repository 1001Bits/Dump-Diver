#pragma once

#include <windows.h>

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace dd::helper
{
    // Names of the game executable's functions, for the reports only (the analysis keeps "SkyrimSE.exe+0x..."). Each
    // .ddnames file in the GameNames folder next to the helper holds the names of one build, stamped with that build's
    // PE timestamp, so names are only ever shown for the build they belong to (the image size is kept for reference).
    //
    // File: "DDGN", version 1, stamp, image size, count, raw size, packed size, 0 (eight 32-bit fields), then the packed
    // (XPRESS Huffman, RtlCompressBuffer) table: count x (start, size, name offset), sorted by start, then the names,
    // each ending in a zero byte.
    class GameNames
    {
    public:
        // Loads the file for the executable mapped at exeBase in the process; false when no file matches its build.
        bool Load(const std::filesystem::path& folder, HANDLE process, std::uint64_t exeBase);

        // "Class::Function+0x12" for an offset into the executable, or empty when no named function holds it.
        std::wstring Name(std::uint32_t rva) const;

        bool Loaded() const { return !starts_.empty(); }

    private:
        std::vector<std::uint32_t> starts_;
        std::vector<std::uint32_t> sizes_;
        std::vector<std::uint32_t> nameOffsets_;
        std::string                names_;
    };
}
