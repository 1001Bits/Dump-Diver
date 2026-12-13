#pragma once

#include "helper/Snapshot.h"

#include <windows.h>

#include <cstdint>
#include <vector>

namespace dd::helper
{
    struct StackRange
    {
        std::uint64_t low = 0, high = 0;
        std::uint32_t threadId = 0;
    };

    // For a lock whose memory holds no lock: names the object it sits in (the RTTI of the vtables before it), then looks for
    // whatever else still points at that object. First through the DLLs' own global variables and the std containers they
    // hold, then in all of the game's writable memory until the time budget runs out. A DLL that kept the address after
    // the game freed the object and reused the memory still has it there. Fills the wait's object and reference fields.
    void TraceOverwrittenLock(HANDLE process, const std::vector<Module>& modules, const std::vector<StackRange>& stacks,
                              LockWait& wait, double budgetSeconds);
}
