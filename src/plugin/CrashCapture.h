#pragma once

#include "common/Protocol.h"

#include <windows.h>

#include <cstdint>
#include <filesystem>

namespace dd::plugin
{
    // Hands crashes to the helper, which writes the dump from outside the game while the crashing thread waits (bounded):
    //  - a first vectored handler, only for heap corruption and stack overflows (no later handler ever sees the first);
    //  - ntdll's unhandled-exception filter, which runs for every exception no handler took, before the top-level filter
    //    of any crash logger, and then hands the exception on unchanged (Crash Logger still writes its log);
    //  - the C runtime's abort, pure-call and invalid-parameter handlers, where nothing else has installed one;
    //  - Dump Diver's WER module, registered for this process: Windows runs it in WerFault.exe for fast fails, for which
    //    no handler in the game ever runs.
    // Returns the CrashWatch bits installed. The events it creates are named after this process (Protocol.h).
    std::uint32_t InstallCrashCapture(Header* shared, const std::filesystem::path& helperDir, std::uint32_t holdMs, bool wer);

    // The helper's process: a crashing thread stops waiting when it is gone.
    void SetCrashHelper(HANDLE process);

    // Once all plugins are loaded: the C runtime handlers for runtimes that were loaded after this plugin.
    void RefreshCrashCapture();
}
