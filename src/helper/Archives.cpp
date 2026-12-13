// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "helper/Archives.h"

#include <cstring>
#include <vector>

namespace dd::helper
{
    namespace
    {
        bool ReadAt(HANDLE file, std::uint64_t offset, void* out, std::uint32_t bytes)
        {
            OVERLAPPED at{};
            at.Offset = static_cast<DWORD>(offset);
            at.OffsetHigh = static_cast<DWORD>(offset >> 32);
            DWORD read = 0;
            return ReadFile(file, out, bytes, &read, &at) && read == bytes;
        }

        struct Header
        {
            char          magic[4];
            std::uint32_t version;
            std::uint32_t folderRecordOffset;
            std::uint32_t archiveFlags;
            std::uint32_t folderCount;
            std::uint32_t fileCount;
            std::uint32_t totalFolderNameLength;
            std::uint32_t totalFileNameLength;
            std::uint16_t fileFlags;
            std::uint16_t padding;
        };
        static_assert(sizeof(Header) == 36);

        constexpr std::uint32_t kFolderNames = 0x1;
        constexpr std::uint32_t kFileNames = 0x2;
        constexpr std::uint32_t kSizeMask = 0x3FFFFFFF;  // the top bits flag compression and other states
        constexpr std::uint64_t kMaxList = 64ull << 20;  // a sane contents list is far smaller
        constexpr std::uint32_t kBa2Sentinel = 0xBAADF00Du;
        constexpr std::uint32_t kMaxBa2Files = 500000;

        struct Ba2Header
        {
            char          magic[4];
            std::uint32_t version;
            char          type[4];
            std::uint32_t fileCount;
            std::uint64_t nameTableOffset;
        };
        static_assert(sizeof(Ba2Header) == 24);

        // Reads the length-prefixed filename at index `target` from a BA2 name table, if the table fits in the file.
        std::wstring ReadBa2Name(HANDLE file, std::uint64_t size, std::uint64_t nameTableOffset, std::uint32_t target)
        {
            if (!nameTableOffset || nameTableOffset >= size)
                return {};
            const std::uint64_t available = size - nameTableOffset;
            const std::uint64_t bytes = available < kMaxList ? available : kMaxList;
            std::vector<std::uint8_t> table(static_cast<std::size_t>(bytes));
            if (table.empty() || !ReadAt(file, nameTableOffset, table.data(), static_cast<std::uint32_t>(table.size())))
                return {};
            std::size_t at = 0;
            for (std::uint32_t i = 0; i <= target; ++i) {
                if (at + 2 > table.size())
                    return {};
                std::uint16_t length = 0;
                std::memcpy(&length, table.data() + at, 2);
                at += 2;
                if (at + length > table.size())
                    return {};
                if (i == target) {
                    const auto* text = reinterpret_cast<const char*>(table.data() + at);
                    return std::wstring(text, text + length);
                }
                at += length;
            }
            return {};
        }

        // BTDX (.ba2) archives: Fallout 4 (v1, v7, v8) and Starfield (v2, v3), GNRL and DX10.
        BsaCheck CheckBa2(HANDLE file, std::uint64_t size)
        {
            BsaCheck  check;
            Ba2Header h{};
            if (size < sizeof(h) || !ReadAt(file, 0, &h, sizeof(h)) || std::memcmp(h.magic, "BTDX", 4) != 0)
                return check;
            std::uint64_t headerSize = 0;
            if (h.version == 1 || h.version == 7 || h.version == 8)
                headerSize = 24;
            else if (h.version == 2)
                headerSize = 32;  // Starfield: 8 extra header bytes (unk18, unk1C)
            else if (h.version == 3)
                headerSize = 36;  // Starfield v3: 12 extra header bytes (unk18, unk1C, compressionMethod)
            else
                return check;
            const bool general = std::memcmp(h.type, "GNRL", 4) == 0;
            const bool texture = std::memcmp(h.type, "DX10", 4) == 0;
            if ((!general && !texture) || h.fileCount > kMaxBa2Files || size < headerSize)
                return check;

            std::uint32_t first = h.fileCount;
            if (general) {
                const std::uint64_t tableBytes = 36ull * h.fileCount;
                if (tableBytes > kMaxList || headerSize + tableBytes > size)
                    return check;
                std::vector<std::uint8_t> table(static_cast<std::size_t>(tableBytes));
                if (!table.empty() && !ReadAt(file, headerSize, table.data(), static_cast<std::uint32_t>(table.size())))
                    return check;
                for (std::uint32_t i = 0; i < h.fileCount; ++i) {
                    const std::uint8_t* rec = table.data() + static_cast<std::size_t>(i) * 36;
                    std::uint64_t       offset = 0;
                    std::uint32_t       packed = 0, unpacked = 0, align = 0;
                    std::memcpy(&offset, rec + 16, 8);
                    std::memcpy(&packed, rec + 24, 4);
                    std::memcpy(&unpacked, rec + 28, 4);
                    std::memcpy(&align, rec + 32, 4);
                    if (align != kBa2Sentinel)
                        return check;
                    const std::uint64_t stored = packed ? packed : unpacked;
                    if (offset > size || stored > size - offset) {
                        if (check.pastEnd++ == 0)
                            first = i;
                    }
                }
            } else {
                // DX10: each entry is a 24-byte texture header followed by numChunks 24-byte chunk headers.
                std::uint64_t cursor = headerSize;
                std::uint64_t metaRead = 0;
                std::vector<std::uint8_t> chunkBuf;
                for (std::uint32_t i = 0; i < h.fileCount; ++i) {
                    if (cursor + 24 > size || metaRead + 24 > kMaxList)
                        return check;
                    std::uint8_t tex[24]{};
                    if (!ReadAt(file, cursor, tex, sizeof(tex)))
                        return check;
                    cursor += 24;
                    metaRead += 24;
                    const std::uint8_t  numChunks = tex[13];
                    const std::uint64_t chunksBytes = 24ull * numChunks;
                    if (cursor + chunksBytes > size || metaRead + chunksBytes > kMaxList)
                        return check;
                    chunkBuf.resize(static_cast<std::size_t>(chunksBytes));
                    if (!chunkBuf.empty() && !ReadAt(file, cursor, chunkBuf.data(), static_cast<std::uint32_t>(chunkBuf.size())))
                        return check;
                    cursor += chunksBytes;
                    metaRead += chunksBytes;
                    bool filePastEnd = false;
                    for (std::uint8_t c = 0; c < numChunks; ++c) {
                        const std::uint8_t* rec = chunkBuf.data() + static_cast<std::size_t>(c) * 24;
                        std::uint64_t       offset = 0;
                        std::uint32_t       packed = 0, unpacked = 0, align = 0;
                        std::memcpy(&offset, rec + 0, 8);
                        std::memcpy(&packed, rec + 8, 4);
                        std::memcpy(&unpacked, rec + 12, 4);
                        std::memcpy(&align, rec + 20, 4);
                        if (align != kBa2Sentinel)
                            return check;
                        const std::uint64_t stored = packed ? packed : unpacked;
                        if (!filePastEnd && (offset > size || stored > size - offset)) {
                            filePastEnd = true;
                            if (check.pastEnd++ == 0)
                                first = i;
                        }
                    }
                }
            }

            check.valid = true;
            check.entries = h.fileCount;
            if (first < h.fileCount)
                check.firstPastEnd = ReadBa2Name(file, size, h.nameTableOffset, first);
            return check;
        }
    }

    BsaCheck CheckBsa(HANDLE file, std::uint64_t size)
    {
        char magic[4]{};
        if (size >= 4 && ReadAt(file, 0, magic, 4) && std::memcmp(magic, "BTDX", 4) == 0)
            return CheckBa2(file, size);
        BsaCheck check;
        Header   h{};
        if (size < sizeof(h) || !ReadAt(file, 0, &h, sizeof(h)) || std::memcmp(h.magic, "BSA\0", 4) != 0 ||
            (h.version != 104 && h.version != 105) || h.folderRecordOffset != sizeof(h))
            return check;
        const std::uint64_t folderRecord = h.version == 105 ? 24 : 16;
        const std::uint64_t listBytes = folderRecord * h.folderCount + h.totalFolderNameLength + h.folderCount +
                                        16ull * h.fileCount + h.totalFileNameLength;
        if (listBytes > kMaxList || sizeof(h) + listBytes > size)
            return check;
        std::vector<std::uint8_t> list(static_cast<std::size_t>(listBytes));
        if (!list.empty() && !ReadAt(file, sizeof(h), list.data(), static_cast<std::uint32_t>(list.size())))
            return check;

        // Folder records give each folder's file count; then, per folder, its name (when kept) and its file records;
        // then every file name in the same order (when kept).
        std::size_t                at = 0;
        std::vector<std::uint32_t> counts(h.folderCount);
        for (auto& count : counts) {
            std::memcpy(&count, list.data() + at + 8, 4);
            at += static_cast<std::size_t>(folderRecord);
        }
        struct Entry
        {
            std::uint32_t folder;
            std::uint32_t size;
            std::uint32_t offset;
        };
        std::vector<Entry>        entries;
        std::vector<std::wstring> folders(h.folderCount);
        entries.reserve(h.fileCount);
        for (std::uint32_t f = 0; f < h.folderCount; ++f) {
            if (h.archiveFlags & kFolderNames) {
                if (at >= list.size())
                    return check;
                const std::size_t length = list[at];  // with its terminating zero
                if (at + 1 + length > list.size())
                    return check;
                const auto* text = reinterpret_cast<const char*>(list.data() + at + 1);
                folders[f].assign(text, text + (length ? length - 1 : 0));
                at += 1 + length;
            }
            for (std::uint32_t i = 0; i < counts[f]; ++i) {
                if (at + 16 > list.size() || entries.size() >= h.fileCount)
                    return check;
                Entry e{ f, 0, 0 };
                std::memcpy(&e.size, list.data() + at + 8, 4);
                std::memcpy(&e.offset, list.data() + at + 12, 4);
                entries.push_back(e);
                at += 16;
            }
        }
        check.valid = true;
        check.entries = static_cast<std::uint32_t>(entries.size());
        std::size_t first = entries.size();
        for (std::size_t i = 0; i < entries.size(); ++i) {
            if (static_cast<std::uint64_t>(entries[i].offset) + (entries[i].size & kSizeMask) > size) {
                if (check.pastEnd++ == 0)
                    first = i;
            }
        }
        if (first < entries.size()) {
            std::wstring name;
            if (h.archiveFlags & kFileNames) {  // the names follow the records, in the same order
                std::size_t n = at;
                for (std::size_t i = 0; i < first && n < list.size(); ++i)
                    n += strnlen(reinterpret_cast<const char*>(list.data() + n), list.size() - n) + 1;
                if (n < list.size()) {
                    const auto* text = reinterpret_cast<const char*>(list.data() + n);
                    name.assign(text, text + strnlen(text, list.size() - n));
                }
            }
            const std::wstring& folder = folders[entries[first].folder];
            check.firstPastEnd = folder.empty() ? name : name.empty() ? folder : folder + L"\\" + name;
        }
        return check;
    }
}
