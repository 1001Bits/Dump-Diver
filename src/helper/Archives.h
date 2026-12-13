// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once

// Reads a Bethesda archive's (.bsa or .ba2) contents list from disk and checks it against the file's real size: an
// archive cut short (an incomplete download or extraction, a disk that ran full) lists files whose data runs past its
// end. The game's archive reader does not check for the end of the file, so unpacking such a file reads for ever.

#include <windows.h>

#include <cstdint>
#include <string>

namespace dd::helper
{
    struct BsaCheck
    {
        bool          valid = false;  // a contents list could be read (BSA v104/105 or BA2 BTDX v1/2/3/7/8)
        std::uint32_t entries = 0;
        std::uint32_t pastEnd = 0;    // entries whose data runs past the end of the file
        std::wstring  firstPastEnd;   // "folder\file" of the first of them, when the archive keeps names
    };

    // file: opened for reading; size: its size in bytes. Reads only the header and the contents list.
    // Supports both BSA ("BSA\0" v104/105) and BA2 ("BTDX" v1/2/3/7/8, GNRL and DX10).
    BsaCheck CheckBsa(HANDLE file, std::uint64_t size);
}
