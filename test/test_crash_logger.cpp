// DDTestCrashLogger.dll: stand-in crash logger (copied as Buffout4.dll on Fallout 4 or Trainwreck.dll on Starfield
// during coexistence tests). Installs a real SetUnhandledExceptionFilter handler and writes a marker log file when
// invoked, proving Dump Diver passes crashes through so existing crash loggers still write their own logs.

#include <windows.h>

#include <cstdio>
#include <cstring>
#include <cwchar>

namespace
{
    wchar_t                       g_marker[MAX_PATH]{};
    LPTOP_LEVEL_EXCEPTION_FILTER  g_previous = nullptr;

    LONG WINAPI OnUnhandled(EXCEPTION_POINTERS* info)
    {
        if (g_marker[0]) {
            HANDLE f = CreateFileW(g_marker, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                                   FILE_ATTRIBUTE_NORMAL, nullptr);
            if (f != INVALID_HANDLE_VALUE) {
                char line[128]{};
                const DWORD code = info && info->ExceptionRecord ? info->ExceptionRecord->ExceptionCode : 0;
                const int n = std::snprintf(line, sizeof(line), "CRASH_LOGGER_FIRED code=0x%08lX\n", code);
                if (n > 0) {
                    DWORD written = 0;
                    WriteFile(f, line, static_cast<DWORD>(n), &written, nullptr);
                }
                CloseHandle(f);
            }
        }
        return g_previous ? g_previous(info) : EXCEPTION_CONTINUE_SEARCH;
    }
}

extern "C" __declspec(dllexport) void TestLogger_Install(const wchar_t* markerPath)
{
    if (markerPath)
        wcsncpy_s(g_marker, markerPath, _TRUNCATE);
    g_previous = SetUnhandledExceptionFilter(&OnUnhandled);
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH)
        DisableThreadLibraryCalls(module);
    return TRUE;
}
