#pragma once

// Plain-language labels for game functions that show up in freeze stacks ("main loop: draw the frame"), per game
// version. The table (GameLabels.inc) is generated from the frames seen in real captures; most of the game is not in
// it, and an unknown address simply gets no label.

#include "helper/Snapshot.h"

#include <cstdint>
#include <string>

namespace dd::helper
{
    // The label of the game function at this address, or an empty text.
    std::wstring GameLabel(const Snapshot& snapshot, std::uint64_t address);

    // The same by game, runtime (as the script extender packs it) and address relative to the game's image.
    const wchar_t* GameLabelAt(Game game, std::uint32_t runtime, std::uint32_t rva);

    // The labelled function around an address: its start and size (relative to the image) and its label.
    struct GameFunction
    {
        std::uint32_t  start = 0;
        std::uint32_t  size = 0;
        const wchar_t* label = nullptr;
    };
    bool GameFunctionAt(Game game, std::uint32_t runtime, std::uint32_t rva, GameFunction& out);

    // Labels the capture acts on.
    inline constexpr wchar_t kReadLockWait[] = L"wait to take a game read/write lock for reading";
    inline constexpr wchar_t kWriteLockWait[] = L"wait to take a game read/write lock for writing";
    inline constexpr wchar_t kJobRunner[] = L"run jobs from a game job list";
    inline constexpr wchar_t kJobThread[] = L"game job thread";
    inline constexpr wchar_t kDataLoader[] = L"load the game's data (plugins' records)";
    // Unpacks a compressed archived file, reading more of the archive as it goes; it does not stop at the end of the
    // archive file, so an archive cut short keeps it reading for ever.
    inline constexpr wchar_t kArchiveRefill[] = L"unpack a compressed file from an archive";
    // Adds a face morph's vertex deltas to a head mesh; returns without unlocking the mesh when the morph has more
    // vertices than the mesh (a game bug).
    inline constexpr wchar_t kFaceMorph[] = L"add a face morph to a head mesh";
    inline constexpr wchar_t kMeshDataLock[] = L"lock a mesh's vertex data";
}
