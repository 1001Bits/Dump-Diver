#pragma once

// After a freeze report is written: "It looks like your game is frozen. Quit game and open freeze
// report?" A window of its own, on its own thread, so it never holds up a capture. It goes away by
// itself once the game is back or has exited (then it opens the report), and only its button or
// Ctrl+Q quits the game. It shows on a monitor the game does not cover when there is one.

#include <windows.h>

#include <filesystem>
#include <functional>

namespace dd::helper
{
    // True while the game still looks stuck; asked a few times a second while the prompt is up.
    using StillStuck = std::function<bool()>;

    // image: a picture shown above the question (a PNG next to the helper); without that file, the picture built into
    // the helper (Skyrim) or none.
    void ShowFreezePrompt(DWORD pid, const std::filesystem::path& report, const std::filesystem::path& image, StillStuck stillStuck);

    // The same on the calling thread; returns once the prompt has closed.
    void RunFreezePrompt(DWORD pid, const std::filesystem::path& report, const std::filesystem::path& image,
                         const StillStuck& stillStuck);

    // Gives an open prompt time to finish (it opens the report when the game was ended while it was up).
    void WaitForFreezePrompt(DWORD milliseconds);

    // Once a crashed game has closed: "<game> crashed. Dump Diver wrote a crash report. Open it now?" The freeze prompt's
    // window with the same picture, on the calling thread (the game is gone, nothing covers it); Open crash report is the
    // default, and it closes by itself after ten minutes. Returns true when the report was opened.
    bool AskToOpenCrashReport(const std::filesystem::path& report, const wchar_t* gameTitle, const std::filesystem::path& image);

    // Draw the prompts into a PNG without showing them (to check the layout and the picture). Without an image file
    // the picture built into the helper is used, as in the real prompts.
    void PreviewFreezePrompt(const std::filesystem::path& image, const std::filesystem::path& out);
    void PreviewCrashPrompt(const std::filesystem::path& image, const std::filesystem::path& out,
                            const wchar_t* gameTitle = L"Skyrim");
}
