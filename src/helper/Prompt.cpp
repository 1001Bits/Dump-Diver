#include "helper/Prompt.h"

#include "helper/Util.h"

#include <objbase.h>
#include <objidl.h>
#include <shellapi.h>

#include <algorithm>
#include <atomic>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace Gdiplus
{
    using std::max;
    using std::min;
}
#pragma warning(push)
#pragma warning(disable : 4458)
#include <gdiplus.h>
#pragma warning(pop)

namespace fs = std::filesystem;

namespace dd::helper
{
    namespace
    {
        std::atomic<bool> g_open{ false };  // one prompt at a time

        constexpr int      kQuit = 101;
        constexpr int      kWait = 102;
        constexpr int      kHotkey = 0x4444;  // Ctrl+Q, system-wide while the prompt is up
        constexpr UINT_PTR kRecoveryTimer = 1;
        constexpr UINT_PTR kFrontTimer = 2;  // keeps trying to get in front of the frozen game for a few seconds
        constexpr int      kFrontTries = 10;
        constexpr wchar_t kClass[] = L"DumpDiverFreezePrompt";
        constexpr wchar_t kQuestion[] = L"It looks like your game is frozen. Quit game and open freeze report?";
        // A frozen fullscreen game can keep the mouse and its hidden cursor, and can stay in front of this window, so
        // the keys are named too; Ctrl+Q works even while the game covers the prompt.
        constexpr wchar_t kKeys[] = L"Keys: Esc keeps waiting. Ctrl+Q quits the game and opens the report, even while the "
                                    L"game covers this window.";
        // The crash prompt: the same window once a crashed game has closed (nothing covers it any more).
        constexpr int      kOpen = 103;
        constexpr int      kClose = 104;
        constexpr UINT_PTR kCloseTimer = 3;  // the crash question goes away by itself after ten minutes
        constexpr wchar_t  kCrashKeys[] = L"Keys: Enter opens the report. Esc closes this window.";
        constexpr int      kArtResource = 101;  // RCDATA: the picture above the question (PromptArt.rc, Skyrim helper)

        enum class Kind
        {
            kFreeze,
            kCrash
        };

        struct State
        {
            Kind                            kind = Kind::kFreeze;
            std::wstring                    question = kQuestion;
            DWORD                           pid = 0;
            fs::path                        report;
            IStream*                        imageStream = nullptr;  // the built-in picture's bytes, alive while image is
            std::unique_ptr<Gdiplus::Image> image;
            int                             imageWidth = 0;
            int                             imageHeight = 0;
            HFONT                           font = nullptr;
            int                             dpi = 96;
            StillStuck                      stillStuck;
            bool                            reportOpened = false;
            HWND                            gameWindow = nullptr;  // the frozen game's largest visible window
            bool                            gameWasTopmost = false;  // its "always on top" was taken away (and is put back)
            int                             frontTries = 0;
        };

        bool InFront(HWND hwnd) { return GetForegroundWindow() == hwnd; }

        // A frozen fullscreen game keeps the foreground, and Windows does not let another program take it. Each step
        // here only asks Windows (nothing waits on the frozen game): the game window loses "always on top" (posted to
        // it, so it applies whenever it runs again), this window goes to the top of the always-on-top windows, and it
        // takes the foreground, for a moment sharing the frozen window's input queue if Windows refuses otherwise.
        void BringAboveGame(HWND hwnd, State& state)
        {
            const bool before = InFront(hwnd);
            HWND       game = state.gameWindow;
            if (game && IsWindow(game) && (GetWindowLongPtrW(game, GWL_EXSTYLE) & WS_EX_TOPMOST)) {
                SetWindowPos(game, HWND_NOTOPMOST, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS);
                state.gameWasTopmost = true;
            }
            SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
            const HWND  foreground = GetForegroundWindow();
            DWORD       owner = 0;
            const DWORD theirs = foreground ? GetWindowThreadProcessId(foreground, &owner) : 0;
            int         plain = -1;  // SetForegroundWindow's answer (-1: not needed)
            int         nudged = -1; // events SendInput took (-1: not tried)
            int         shared = -1; // AttachThreadInput's answer (-1: not tried)
            DWORD       sharedError = 0;
            if (!InFront(hwnd)) {
                plain = SetForegroundWindow(hwnd) ? 1 : 0;
                // Windows gives the foreground to the program that made the last input (a click on the frozen game
                // brought this window up in testing): a mouse "move" of zero pixels counts as input and moves nothing.
                if (!InFront(hwnd)) {
                    INPUT nudge{};
                    nudge.type = INPUT_MOUSE;
                    nudge.mi.dwFlags = MOUSEEVENTF_MOVE;
                    nudged = static_cast<int>(SendInput(1, &nudge, sizeof(nudge)));
                    SetForegroundWindow(hwnd);
                }
                const DWORD mine = GetCurrentThreadId();
                if (!InFront(hwnd) && theirs && theirs != mine) {
                    shared = AttachThreadInput(mine, theirs, TRUE) ? 1 : 0;
                    sharedError = shared ? 0 : GetLastError();
                    if (shared) {
                        BringWindowToTop(hwnd);
                        SetForegroundWindow(hwnd);
                        AttachThreadInput(mine, theirs, FALSE);
                    }
                }
            }
            ++state.frontTries;
            if (state.frontTries <= 2 || InFront(hwnd) != before)
                Log(L"prompt: try %d to get in front of the game: %s (foreground: %s window of pid %lu; game window %s; "
                    L"SetForegroundWindow %d; input nudge %d; shared input %d, error %lu)",
                    state.frontTries, InFront(hwnd) ? L"in front" : L"still behind",
                    foreground == state.gameWindow ? L"the game's" : foreground ? L"another" : L"no", owner,
                    state.gameWasTopmost ? L"was always on top" : L"not always on top", plain, nudged, shared, sharedError);
        }

        // The game is back: it gets its "always on top" again (posted, like the change).
        void RestoreGame(State& state)
        {
            if (state.gameWasTopmost && state.gameWindow && IsWindow(state.gameWindow))
                SetWindowPos(state.gameWindow, HWND_TOPMOST, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS);
            state.gameWasTopmost = false;
        }

        int Scale(const State& state, int value) { return MulDiv(value, state.dpi, 96); }

        void OpenReport(State& state)
        {
            std::error_code ec;
            if (state.reportOpened || state.report.empty() || !fs::is_regular_file(state.report, ec))
                return;
            state.reportOpened = true;
            // NOASYNC: the helper exits right after the game, and an app such as the Windows 11 Notepad starts through
            // an activation that would otherwise be dropped with it. The thread is set up for COM (see Run).
            SHELLEXECUTEINFOW info{ sizeof(info) };
            info.fMask = SEE_MASK_FLAG_NO_UI | SEE_MASK_NOASYNC;
            info.lpVerb = L"open";
            info.lpFile = state.report.c_str();
            info.nShow = SW_SHOWNORMAL;
            if (ShellExecuteExW(&info)) {
                Log(L"prompt: report opened");
                return;
            }
            const DWORD error = GetLastError();
            // No usable program for .txt: Notepad, then the folder with the report selected.
            std::wstring command = L"notepad.exe \"" + state.report.wstring() + L"\"";
            STARTUPINFOW        startup{ sizeof(startup) };
            PROCESS_INFORMATION process{};
            if (CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process)) {
                CloseHandle(process.hThread);
                CloseHandle(process.hProcess);
                Log(L"prompt: opening the report failed (error %lu); opened it in Notepad", error);
                return;
            }
            const std::wstring select = L"/select,\"" + state.report.wstring() + L"\"";
            ShellExecuteW(nullptr, L"open", L"explorer.exe", select.c_str(), nullptr, SW_SHOWNORMAL);
            Log(L"prompt: opening the report failed (error %lu); showed its folder", error);
        }

        // The report opens first: once the game is gone the helper exits, and this thread with it.
        void QuitAndOpen(State& state)
        {
            OpenReport(state);
            // The dump reads the game's memory: the game ends once it is written.
            if (DumpWriting()) {
                Log(L"prompt: waiting for the dump before ending the game");
                const ULONGLONG end = GetTickCount64() + 60000;
                while (DumpWriting() && GetTickCount64() < end)
                    Sleep(100);
            }
            if (HANDLE game = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, state.pid)) {
                TerminateProcess(game, 1);
                WaitForSingleObject(game, 5000);
                CloseHandle(game);
            }
        }

        LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
        {
            auto* state = reinterpret_cast<State*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
            switch (message) {
            case WM_CREATE: {
                state = static_cast<State*>(reinterpret_cast<CREATESTRUCTW*>(lParam)->lpCreateParams);
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(state));
                RECT client{};
                GetClientRect(hwnd, &client);
                const int margin = Scale(*state, 20);
                const int buttonHeight = Scale(*state, 32);
                const int buttonY = client.bottom - margin - buttonHeight;
                const int waitWidth = Scale(*state, 130);
                const int quitWidth = Scale(*state, 230);
                if (state->kind == Kind::kCrash) {
                    // The game is gone: opening the report is the default, as Yes was in the message box before.
                    HWND open = CreateWindowExW(0, L"BUTTON", L"Open crash report", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                                                client.right - margin - waitWidth - Scale(*state, 10) - quitWidth, buttonY, quitWidth,
                                                buttonHeight, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kOpen)), nullptr, nullptr);
                    HWND close = CreateWindowExW(0, L"BUTTON", L"Close", WS_CHILD | WS_VISIBLE | WS_TABSTOP, client.right - margin - waitWidth,
                                                 buttonY, waitWidth, buttonHeight, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kClose)),
                                                 nullptr, nullptr);
                    SendMessageW(open, WM_SETFONT, reinterpret_cast<WPARAM>(state->font), TRUE);
                    SendMessageW(close, WM_SETFONT, reinterpret_cast<WPARAM>(state->font), TRUE);
                    SetFocus(open);
                    return 0;
                }
                // Keep waiting is the default and has the focus: a key meant for the game (Enter, Space)
                // must never quit it.
                HWND quit = CreateWindowExW(0, L"BUTTON", L"Quit game and open report", WS_CHILD | WS_VISIBLE | WS_TABSTOP,
                                            client.right - margin - waitWidth - Scale(*state, 10) - quitWidth, buttonY, quitWidth,
                                            buttonHeight, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kQuit)), nullptr, nullptr);
                HWND wait = CreateWindowExW(0, L"BUTTON", L"Keep waiting", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                                            client.right - margin - waitWidth, buttonY, waitWidth, buttonHeight, hwnd,
                                            reinterpret_cast<HMENU>(static_cast<INT_PTR>(kWait)), nullptr, nullptr);
                SendMessageW(quit, WM_SETFONT, reinterpret_cast<WPARAM>(state->font), TRUE);
                SendMessageW(wait, WM_SETFONT, reinterpret_cast<WPARAM>(state->font), TRUE);
                SetFocus(wait);
                return 0;
            }
            case WM_COMMAND:
                if (state->kind == Kind::kCrash) {
                    if (LOWORD(wParam) == kOpen) {
                        Log(L"crash prompt: open chosen");
                        ShowWindow(hwnd, SW_HIDE);
                        OpenReport(*state);
                        DestroyWindow(hwnd);
                    } else if (LOWORD(wParam) == kClose || LOWORD(wParam) == IDCANCEL) {  // IDCANCEL: Esc
                        Log(L"crash prompt: not opened");
                        DestroyWindow(hwnd);
                    }
                    return 0;
                }
                if (LOWORD(wParam) == kQuit) {
                    Log(L"prompt: Quit chosen");
                    ShowWindow(hwnd, SW_HIDE);
                    QuitAndOpen(*state);
                    DestroyWindow(hwnd);
                } else if (LOWORD(wParam) == kWait || LOWORD(wParam) == IDCANCEL) {  // IDCANCEL: Esc
                    Log(L"prompt: Keep waiting chosen");
                    RestoreGame(*state);
                    DestroyWindow(hwnd);
                }
                return 0;
            case WM_HOTKEY:
                if (wParam == kHotkey)
                    PostMessageW(hwnd, WM_COMMAND, MAKEWPARAM(kQuit, BN_CLICKED), 0);
                return 0;
            case WM_TIMER:
                if (wParam == kCloseTimer) {
                    Log(L"crash prompt: closed by itself");
                    DestroyWindow(hwnd);
                    return 0;
                }
                // The game is back: the question no longer applies.
                if (wParam == kRecoveryTimer && state->stillStuck && !state->stillStuck()) {
                    RestoreGame(*state);
                    DestroyWindow(hwnd);
                } else if (wParam == kFrontTimer) {
                    if (InFront(hwnd) || state->frontTries >= kFrontTries) {
                        KillTimer(hwnd, kFrontTimer);
                        if (!InFront(hwnd))
                            Log(L"prompt: still behind the game after %d tries; Ctrl+Q still works", state->frontTries);
                    } else {
                        BringAboveGame(hwnd, *state);
                    }
                }
                return 0;
            case WM_PRINTCLIENT:
            case WM_PAINT: {
                PAINTSTRUCT paint{};
                HDC         dc = message == WM_PAINT ? BeginPaint(hwnd, &paint) : reinterpret_cast<HDC>(wParam);
                RECT        client{};
                GetClientRect(hwnd, &client);
                FillRect(dc, &client, GetSysColorBrush(COLOR_WINDOW));
                const int margin = Scale(*state, 20);
                int       y = margin;
                if (state->image) {
                    Gdiplus::Graphics graphics(dc);
                    graphics.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
                    const int x = (client.right - state->imageWidth) / 2;
                    graphics.DrawImage(state->image.get(), x, y, state->imageWidth, state->imageHeight);
                    y += state->imageHeight + Scale(*state, 14);
                }
                HGDIOBJ old = SelectObject(dc, state->font);
                SetBkMode(dc, TRANSPARENT);
                SetTextColor(dc, GetSysColor(COLOR_WINDOWTEXT));
                RECT text{ margin, y, client.right - margin, client.bottom - Scale(*state, 70) };
                const int used = DrawTextW(dc, state->question.c_str(), -1, &text, DT_CENTER | DT_WORDBREAK);
                SetTextColor(dc, GetSysColor(COLOR_GRAYTEXT));
                RECT keys{ margin, y + used + Scale(*state, 8), client.right - margin, client.bottom - Scale(*state, 60) };
                DrawTextW(dc, state->kind == Kind::kCrash ? kCrashKeys : kKeys, -1, &keys, DT_CENTER | DT_WORDBREAK);
                SelectObject(dc, old);
                if (message == WM_PAINT)
                    EndPaint(hwnd, &paint);
                return 0;
            }
            case WM_CLOSE:
                DestroyWindow(hwnd);
                return 0;
            case WM_DESTROY:
                UnregisterHotKey(hwnd, kHotkey);
                PostQuitMessage(0);
                return 0;
            default:
                return DefWindowProcW(hwnd, message, wParam, lParam);
            }
        }

        struct GameWindowSearch
        {
            DWORD pid = 0;
            HWND  best = nullptr;
            long  area = 0;
        };

        BOOL CALLBACK FindGameWindow(HWND hwnd, LPARAM param)
        {
            auto* search = reinterpret_cast<GameWindowSearch*>(param);
            DWORD owner = 0;
            GetWindowThreadProcessId(hwnd, &owner);
            RECT r{};
            if (owner == search->pid && IsWindowVisible(hwnd) && GetWindowRect(hwnd, &r)) {
                const long area = (r.right - r.left) * (r.bottom - r.top);
                if (area > search->area) {
                    search->best = hwnd;
                    search->area = area;
                }
            }
            return TRUE;
        }

        BOOL CALLBACK CollectMonitor(HMONITOR monitor, HDC, LPRECT, LPARAM param)
        {
            reinterpret_cast<std::vector<HMONITOR>*>(param)->push_back(monitor);
            return TRUE;
        }

        // Centred on a monitor the game does not cover (the primary one first), so a frozen fullscreen game cannot hide
        // it; on the game's own monitor when there is no other.
        POINT PromptPosition(DWORD pid, int width, int height, HWND& gameWindow)
        {
            GameWindowSearch search{ pid };
            if (pid)
                EnumWindows(&FindGameWindow, reinterpret_cast<LPARAM>(&search));
            gameWindow = search.best;
            const HMONITOR gameMonitor = search.best ? MonitorFromWindow(search.best, MONITOR_DEFAULTTONEAREST) : nullptr;
            std::vector<HMONITOR> monitors;
            EnumDisplayMonitors(nullptr, nullptr, &CollectMonitor, reinterpret_cast<LPARAM>(&monitors));
            HMONITOR chosen = nullptr;
            for (const HMONITOR m : monitors) {
                MONITORINFO info{ sizeof(info) };
                if (m == gameMonitor || !GetMonitorInfoW(m, &info))
                    continue;
                if (!chosen || (info.dwFlags & MONITORINFOF_PRIMARY))
                    chosen = m;
            }
            if (!chosen)
                chosen = gameMonitor ? gameMonitor : MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
            MONITORINFO info{ sizeof(info) };
            if (!GetMonitorInfoW(chosen, &info))
                return { (GetSystemMetrics(SM_CXSCREEN) - width) / 2, (GetSystemMetrics(SM_CYSCREEN) - height) / 2 };
            const RECT& area = info.rcWork;
            return { area.left + (area.right - area.left - width) / 2, area.top + (area.bottom - area.top - height) / 2 };
        }

        bool PngEncoder(CLSID& clsid)
        {
            UINT count = 0, size = 0;
            Gdiplus::GetImageEncodersSize(&count, &size);
            if (!size)
                return false;
            std::vector<std::uint8_t> buffer(size);
            auto* encoders = reinterpret_cast<Gdiplus::ImageCodecInfo*>(buffer.data());
            Gdiplus::GetImageEncoders(count, size, encoders);
            for (UINT i = 0; i < count; ++i) {
                if (wcscmp(encoders[i].MimeType, L"image/png") == 0) {
                    clsid = encoders[i].Clsid;
                    return true;
                }
            }
            return false;
        }

        // The window as it would look, drawn into a PNG without ever showing it.
        bool SavePreview(HWND hwnd, const fs::path& out)
        {
            RECT bounds{};
            GetWindowRect(hwnd, &bounds);
            const int width = bounds.right - bounds.left;
            const int height = bounds.bottom - bounds.top;
            HDC     screen = GetDC(nullptr);
            HDC     memory = CreateCompatibleDC(screen);
            HBITMAP bitmap = CreateCompatibleBitmap(screen, width, height);
            HGDIOBJ old = SelectObject(memory, bitmap);
            SendMessageW(hwnd, WM_PRINT, reinterpret_cast<WPARAM>(memory), PRF_NONCLIENT | PRF_CLIENT | PRF_CHILDREN | PRF_ERASEBKGND);
            SelectObject(memory, old);
            bool saved = false;
            CLSID png{};
            if (PngEncoder(png)) {
                Gdiplus::Bitmap image(bitmap, nullptr);
                saved = image.Save(out.c_str(), &png, nullptr) == Gdiplus::Ok;
            }
            DeleteObject(bitmap);
            DeleteDC(memory);
            ReleaseDC(nullptr, screen);
            return saved;
        }

        // The picture above the question: a PNG next to the helper when there is one, else the one built into the
        // helper (Skyrim: the chicken from the mod picture). The built-in picture reads from stream, which must stay
        // alive as long as the image.
        std::unique_ptr<Gdiplus::Image> LoadPicture(const fs::path& file, IStream*& stream)
        {
            std::error_code ec;
            if (!file.empty() && fs::is_regular_file(file, ec)) {
                auto picture = std::make_unique<Gdiplus::Image>(file.c_str());
                if (picture->GetLastStatus() == Gdiplus::Ok)
                    return picture;
            }
            const HMODULE self = GetModuleHandleW(nullptr);
            const HRSRC   resource = FindResourceW(self, MAKEINTRESOURCEW(kArtResource), MAKEINTRESOURCEW(10));  // RT_RCDATA
            const HGLOBAL loaded = resource ? LoadResource(self, resource) : nullptr;
            const void*   bytes = loaded ? LockResource(loaded) : nullptr;
            const DWORD   size = resource ? SizeofResource(self, resource) : 0;
            if (!bytes || !size)
                return nullptr;
            HGLOBAL copy = GlobalAlloc(GMEM_MOVEABLE, size);
            if (!copy)
                return nullptr;
            memcpy(GlobalLock(copy), bytes, size);
            GlobalUnlock(copy);
            if (FAILED(CreateStreamOnHGlobal(copy, TRUE, &stream))) {
                GlobalFree(copy);
                stream = nullptr;
                return nullptr;
            }
            auto picture = std::make_unique<Gdiplus::Image>(stream);
            if (picture->GetLastStatus() != Gdiplus::Ok)
                return nullptr;
            return picture;
        }

        // Returns true when the report was opened from the prompt (the crash prompt's answer).
        bool Run(Kind kind, DWORD pid, const fs::path& report, const fs::path& image, const fs::path& preview,
                 const StillStuck& stillStuck, const std::wstring& question = kQuestion)
        {
            SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_SYSTEM_AWARE);
            // Opening the report can go through COM (packaged apps such as the Windows 11 Notepad).
            const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
            Gdiplus::GdiplusStartupInput input;
            ULONG_PTR                    token = 0;
            const bool                   gdiplus = Gdiplus::GdiplusStartup(&token, &input, nullptr) == Gdiplus::Ok;
            bool                         opened = false;

            {
                State state;
                state.kind = kind;
                state.question = question;
                state.pid = pid;
                state.report = report;
                state.stillStuck = stillStuck;
                state.dpi = static_cast<int>(GetDpiForSystem());
                if (gdiplus) {
                    auto picture = LoadPicture(image, state.imageStream);
                    if (picture && picture->GetWidth() && picture->GetHeight()) {
                        // at most 170 x 110 (at 96 DPI), aspect kept: the built-in picture (299 x 183) is always drawn
                        // smaller than it is, so it stays sharp up to about 175% display scaling
                        const double fit = std::min({ 1.0, Scale(state, 170) / static_cast<double>(picture->GetWidth()),
                                                      Scale(state, 110) / static_cast<double>(picture->GetHeight()) });
                        state.imageWidth = static_cast<int>(picture->GetWidth() * fit);
                        state.imageHeight = static_cast<int>(picture->GetHeight() * fit);
                        state.image = std::move(picture);
                    }
                }
                state.font = CreateFontW(-Scale(state, 15), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                         CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");

                WNDCLASSEXW wc{ sizeof(wc) };
                wc.lpfnWndProc = &WindowProc;
                wc.hInstance = GetModuleHandleW(nullptr);
                wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
                wc.hIcon = LoadIconW(nullptr, IDI_WARNING);
                wc.lpszClassName = kClass;
                RegisterClassExW(&wc);

                const int width = Scale(state, 460);
                const int height = Scale(state, 215) + (state.image ? state.imageHeight + Scale(state, 14) : 0);
                RECT      frame{ 0, 0, width, height };
                const DWORD style = WS_CAPTION | WS_SYSMENU;
                AdjustWindowRectEx(&frame, style, FALSE, WS_EX_TOPMOST);
                const int outerWidth = frame.right - frame.left;
                const int outerHeight = frame.bottom - frame.top;
                const POINT at = PromptPosition(preview.empty() ? pid : 0, outerWidth, outerHeight, state.gameWindow);
                HWND hwnd = CreateWindowExW(WS_EX_TOPMOST, kClass, L"Dump Diver", style, at.x, at.y, outerWidth, outerHeight, nullptr, nullptr,
                                            wc.hInstance, &state);
                if (hwnd && !preview.empty()) {
                    SavePreview(hwnd, preview);
                    DestroyWindow(hwnd);
                    MSG message{};
                    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
                        TranslateMessage(&message);
                        DispatchMessageW(&message);
                    }
                } else if (hwnd && kind == Kind::kCrash) {
                    ShowWindow(hwnd, SW_SHOWNORMAL);
                    BringAboveGame(hwnd, state);
                    if (!InFront(hwnd))
                        SetTimer(hwnd, kFrontTimer, 1000, nullptr);
                    FLASHWINFO flash{ sizeof(flash), hwnd, FLASHW_ALL | FLASHW_TIMERNOFG, 0, 0 };
                    FlashWindowEx(&flash);
                    SetTimer(hwnd, kCloseTimer, 10 * 60 * 1000, nullptr);
                    MSG message{};
                    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
                        if (!IsDialogMessageW(hwnd, &message)) {
                            TranslateMessage(&message);
                            DispatchMessageW(&message);
                        }
                    }
                    opened = state.reportOpened;
                } else if (hwnd) {
                    ShowWindow(hwnd, SW_SHOWNORMAL);
                    BringAboveGame(hwnd, state);
                    if (!InFront(hwnd))
                        SetTimer(hwnd, kFrontTimer, 1000, nullptr);
                    // Windows keeps the frozen game in front, and this window may never get the keyboard: Ctrl+Q is
                    // registered system-wide for as long as the prompt is up.
                    RegisterHotKey(hwnd, kHotkey, MOD_CONTROL | MOD_NOREPEAT, 'Q');
                    // The game may have locked the cursor to its window: free it and put it on Keep waiting.
                    ClipCursor(nullptr);
                    if (HWND keep = GetDlgItem(hwnd, kWait)) {
                        RECT button{};
                        GetWindowRect(keep, &button);
                        SetCursorPos((button.left + button.right) / 2, (button.top + button.bottom) / 2);
                    }
                    FLASHWINFO flash{ sizeof(flash), hwnd, FLASHW_ALL | FLASHW_TIMERNOFG, 0, 0 };
                    FlashWindowEx(&flash);
                    if (state.stillStuck)
                        SetTimer(hwnd, kRecoveryTimer, 250, nullptr);

                    // The prompt goes away by itself when the game ends. A game that ends while the question is still
                    // up was frozen until then (often ended from Task Manager): its report opens, as Quit would have.
                    HANDLE game = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
                    for (bool running = true; running;) {
                        const DWORD wait = MsgWaitForMultipleObjects(game ? 1 : 0, &game, FALSE, INFINITE, QS_ALLINPUT);
                        if (game && wait == WAIT_OBJECT_0) {
                            if (IsWindow(hwnd)) {
                                // Ended from outside (Task Manager) or crashed: its report. A game that quit normally
                                // (exit code 0) was only slow to close: nothing opens.
                                DWORD code = 1;
                                GetExitCodeProcess(game, &code);
                                if (code != 0)
                                    OpenReport(state);
                                else
                                    Log(L"prompt: the game closed normally; the report is not opened");
                                DestroyWindow(hwnd);
                            }
                            CloseHandle(game);
                            game = nullptr;
                        }
                        MSG message{};
                        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
                            if (message.message == WM_QUIT) {
                                running = false;
                                break;
                            }
                            // Ctrl+Q: quit and open the report without the mouse (a deliberate pair, never a stray key).
                            if (message.message == WM_KEYDOWN && message.wParam == 'Q' && (GetKeyState(VK_CONTROL) & 0x8000)) {
                                PostMessageW(hwnd, WM_COMMAND, MAKEWPARAM(kQuit, BN_CLICKED), 0);
                                continue;
                            }
                            if (!IsDialogMessageW(hwnd, &message)) {
                                TranslateMessage(&message);
                                DispatchMessageW(&message);
                            }
                        }
                    }
                    if (game)
                        CloseHandle(game);
                }
                UnregisterClassW(kClass, wc.hInstance);
                if (state.font)
                    DeleteObject(state.font);
                state.image.reset();  // before its stream, and before GDI+ shuts down
                if (state.imageStream)
                    state.imageStream->Release();
            }
            if (gdiplus)
                Gdiplus::GdiplusShutdown(token);
            if (SUCCEEDED(com))
                CoUninitialize();
            return opened;
        }

        std::wstring CrashQuestion(const fs::path& report, const wchar_t* gameTitle)
        {
            return std::wstring(gameTitle) + L" crashed. Dump Diver wrote a crash report:\n" + report.filename().wstring() +
                   L"\nOpen it now?";
        }
    }

    void ShowFreezePrompt(DWORD pid, const fs::path& report, const fs::path& image, StillStuck stillStuck)
    {
        bool expected = false;
        if (!g_open.compare_exchange_strong(expected, true))
            return;  // one is already up
        std::thread([pid, report, image, stillStuck = std::move(stillStuck)] {
            Run(Kind::kFreeze, pid, report, image, fs::path(), stillStuck);
            g_open = false;
        }).detach();
    }

    void RunFreezePrompt(DWORD pid, const fs::path& report, const fs::path& image, const StillStuck& stillStuck)
    {
        Run(Kind::kFreeze, pid, report, image, fs::path(), stillStuck);
    }

    void WaitForFreezePrompt(DWORD milliseconds)
    {
        const ULONGLONG end = GetTickCount64() + milliseconds;
        while (g_open && GetTickCount64() < end)
            Sleep(50);
    }

    bool AskToOpenCrashReport(const fs::path& report, const wchar_t* gameTitle, const fs::path& image)
    {
        std::error_code ec;
        if (report.empty() || !fs::is_regular_file(report, ec))
            return false;
        return Run(Kind::kCrash, 0, report, image, fs::path(), nullptr, CrashQuestion(report, gameTitle));
    }

    void PreviewFreezePrompt(const fs::path& image, const fs::path& out)
    {
        Run(Kind::kFreeze, 0, fs::path(), image, out, nullptr);
    }

    void PreviewCrashPrompt(const fs::path& image, const fs::path& out, const wchar_t* gameTitle)
    {
        const std::wstring title = gameTitle && *gameTitle ? gameTitle : L"Skyrim";
        const std::wstring report = L"DumpDiver_" + title + L"_20261213_120000_Crash.txt";
        Run(Kind::kCrash, 0, fs::path(report), image, out, nullptr, CrashQuestion(report, title.c_str()));
    }
}
