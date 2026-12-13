// DDTestCrtCulprit.dll: crashes through the shared C runtime (ucrtbase.dll), the way plugins built against it and the
// game itself do, for the crash scenarios of the C runtime's error handlers. Built with the DLL runtime on purpose;
// DDTestCulprit.dll links the runtime statically like the rest of this project, and its abort() never reaches them.

#include <windows.h>

#include <cstdlib>
#include <cstring>

namespace
{
    struct PureBase
    {
        PureBase() { CallPure(); }
        virtual ~PureBase() = default;
        __declspec(noinline) void CallPure() { Pure(); }  // in the base's constructor: the pure function itself runs
        virtual void Pure() = 0;
    };
    struct PureDerived : PureBase
    {
        void Pure() override {}
    };
}

extern "C" __declspec(dllexport) __declspec(noinline) void CrtCulprit_Abort() { abort(); }

extern "C" __declspec(dllexport) __declspec(noinline) void CrtCulprit_PureCall() { PureDerived object; }

extern "C" __declspec(dllexport) __declspec(noinline) void CrtCulprit_InvalidParameter()
{
    char        buffer[4]{};
    const char* none = nullptr;
    strcpy_s(buffer, sizeof(buffer), none);
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH)
        DisableThreadLibraryCalls(module);
    return TRUE;
}
