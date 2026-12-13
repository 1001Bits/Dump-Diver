#include "plugin/LoadingScreen.h"

#include "plugin/Log.h"
#include "plugin/Plugin.h"
#if defined(DD_GAME_STARFIELD)
#include "plugin/StarfieldRuntime.h"
#endif

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <vector>

namespace dd::plugin
{
    namespace
    {
#if defined(DD_GAME_SKYRIM)
        constexpr std::size_t kAdvanceSlot = 5;  // IMenu::AdvanceMovie(float, std::uint32_t)
#elif defined(DD_GAME_STARFIELD)
        constexpr std::size_t kAdvanceSlot = 7;         // LoadingMenu::Func7 (IMenu::Unk07 tick/update, AL 114068)
        constexpr std::size_t kProcessMessageSlot = 8;  // LoadingMenu::Func8 (IMenu::ProcessMessage, AL 114070)
#else
        constexpr std::size_t kAdvanceSlot = 4;  // IMenu::AdvanceMovie(float, std::uint64_t)
#endif
        constexpr std::size_t kDestructorSlot = 0;
        constexpr double      kClosedAfterSeconds = 1.5;


        struct ImageSection
        {
            const std::uint8_t* start = nullptr;
            std::size_t         size = 0;
            bool                writable = false;
            bool                executable = false;
        };

        std::vector<ImageSection> Sections(const std::uint8_t* base)
        {
            std::vector<ImageSection> out;
            const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
            if (dos->e_magic != IMAGE_DOS_SIGNATURE)
                return out;
            const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
            if (nt->Signature != IMAGE_NT_SIGNATURE)
                return out;
            const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);
            for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section) {
                ImageSection s;
                s.start = base + section->VirtualAddress;
                s.size = section->Misc.VirtualSize;
                s.writable = (section->Characteristics & IMAGE_SCN_MEM_WRITE) != 0;
                s.executable = (section->Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0;
                if (s.size)
                    out.push_back(s);
            }
            return out;
        }

        bool InExecutable(const std::vector<ImageSection>& sections, const void* address)
        {
            const auto* p = static_cast<const std::uint8_t*>(address);
            return std::any_of(sections.begin(), sections.end(),
                               [&](const ImageSection& s) { return s.executable && p >= s.start && p < s.start + s.size; });
        }

        double Seconds(std::uint64_t ticks)
        {
            const Header* shared = Shared();
            return shared && shared->qpcFrequency ? static_cast<double>(ticks) / static_cast<double>(shared->qpcFrequency) : 0;
        }

        void Close(std::uint64_t end)
        {
            Header* shared = Shared();
            if (!shared)
                return;
            const std::uint64_t open = shared->loadingOpenQpc;
            if (!open)
                return;
            if (InterlockedCompareExchange64(reinterpret_cast<volatile LONG64*>(&shared->loadingOpenQpc), 0,
                                             static_cast<LONG64>(open)) != static_cast<LONG64>(open))
                return;
            const auto ms = static_cast<std::uint32_t>(Seconds(end > open ? end - open : 0) * 1000.0);
            shared->loadingLastMs = ms;
            if (ms > shared->loadingLongestMs)
                shared->loadingLongestMs = ms;
            PushEvent(EventType::kLoadingScreenClosed, ms);
            DD_LOG_INFO("loading screen closed after %u ms", ms);
        }

        void OnAdvance()
        {
            if (Header* shared = Shared()) {
                const std::uint64_t now = Qpc();
                shared->loadingAdvanceQpc = now;
                if (!shared->loadingOpenQpc &&
                    InterlockedCompareExchange64(reinterpret_cast<volatile LONG64*>(&shared->loadingOpenQpc),
                                                 static_cast<LONG64>(now), 0) == 0) {
                    shared->loadingCount = shared->loadingCount + 1;
                    PushEvent(EventType::kLoadingScreenOpened);
                    DD_LOG_INFO("loading screen opened");
                }
            }
        }

        void OnDestroyed() { Close(Qpc()); }

#if defined(DD_GAME_STARFIELD)
        // Starfield 1.16.236 & 1.16.244 verified Address Library v5 IDs.
        constexpr std::uint64_t kAlUISingleton = 937580;
        constexpr std::uint64_t kAlUIIsMenuOpen = 130475;
        constexpr std::uint64_t kAlLoadingMenuName = 130402;        // "LoadingMenu"
        constexpr std::uint64_t kAlLoadingNewLocName = 130403;      // "LoadingMenuNewLocation"
        constexpr std::uint64_t kAlMenuOpenCloseSourceVtable = 475437;  // UI + 0x20 BSTEventSource<MenuOpenCloseEvent>
        constexpr std::uint64_t kAlRegisterSink = 123821;           // BSTEventSource::RegisterSink
        constexpr std::uintptr_t kUiMenuEventSourceOffset = 0x20;

        using IsMenuOpenFn = bool(__fastcall*)(void* ui, const void* menuName);
        using GetMenuNameFn = const void*(__fastcall*)();
        using RegisterSinkFn = void(__fastcall*)(void* source, void* sink);

        struct StringPoolEntryView
        {
            const StringPoolEntryView* left;
            union
            {
                std::uint32_t              length;
                const StringPoolEntryView* right;
            };
            volatile std::uint32_t refCount;
            std::uint8_t           flags;
            std::uint8_t           padding[3];
        };
        static_assert(sizeof(StringPoolEntryView) == 0x18);

        struct ResolvedMenuName
        {
            const void* obj = nullptr;
            const void* rawEntry = nullptr;
            const void* leafEntry = nullptr;

            bool Matches(const void* ptr) const noexcept
            {
                return ptr != nullptr && (ptr == rawEntry || ptr == leafEntry || ptr == obj);
            }
        };

        struct MenuOpenCloseEventView
        {
            const void*  menuNameEntry;  // +0x00: BSFixedString (BSStringPool::Entry*)
            std::uint8_t opening;        // +0x08: 1 = opening, 0 = closing
        };

        bool               g_sfWatchEnabled = false;
        std::atomic<bool>  g_sfUiInitAttempted{ false };
        std::atomic<bool>  g_sfUiReady{ false };
        std::uintptr_t     g_sfUiSingletonPtr = 0;
        IsMenuOpenFn       g_sfIsMenuOpen = nullptr;
        ResolvedMenuName   g_sfLoadingMenu{};
        ResolvedMenuName   g_sfLoadingNewLoc{};

        bool ResolveVerifiedMenuName(std::uint64_t alId, const char* expectedName, ResolvedMenuName& out) noexcept
        {
            out = {};
            const std::uintptr_t getterAddr = LookupStarfieldAddress(alId);
            if (!getterAddr)
                return false;
            auto getName = reinterpret_cast<GetMenuNameFn>(getterAddr);
            const void* candidate = nullptr;
            __try {
                candidate = getName();
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
            if (!candidate)
                return false;

            const char* actual = nullptr;
            std::size_t actualLen = 0;
            const void* rawEntry = nullptr;
            const void* leafEntry = nullptr;
            __try {
                auto entry = *reinterpret_cast<const StringPoolEntryView* const*>(candidate);
                rawEntry = entry;
                for (int links = 0; entry && (entry->flags & (1u << 1)) != 0; ++links) {
                    if (links >= 16)
                        return false;
                    entry = entry->right;
                }
                if (!entry)
                    return false;
                leafEntry = entry;
                actualLen = entry->length;
                actual = reinterpret_cast<const char*>(entry + 1);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }

            const std::size_t expectedLen = std::strlen(expectedName);
            if (actualLen != expectedLen)
                return false;
            bool match = false;
            __try {
                match = (actual[expectedLen] == '\0' && std::memcmp(actual, expectedName, expectedLen) == 0);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
            if (!match)
                return false;

            out.obj = candidate;
            out.rawEntry = rawEntry;
            out.leafEntry = leafEntry;
            return true;
        }

        bool QueryOneMenuSEH(void* ui, const void* menuName, bool& open) noexcept
        {
            open = false;
            if (!ui || !menuName || !g_sfIsMenuOpen)
                return false;
            __try {
                open = g_sfIsMenuOpen(ui, menuName);
                return true;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        void* ReadUiSingletonSEH() noexcept
        {
            if (!g_sfUiSingletonPtr)
                return nullptr;
            __try {
                return *reinterpret_cast<void* const*>(g_sfUiSingletonPtr);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return nullptr;
            }
        }

        bool QueryStarfieldLoadingOpen(bool& isOpen) noexcept
        {
            isOpen = false;
            if (!g_sfUiReady.load(std::memory_order_acquire))
                return false;
            void* ui = ReadUiSingletonSEH();
            if (!ui)
                return false;
            bool openMain = false;
            if (!QueryOneMenuSEH(ui, g_sfLoadingMenu.obj, openMain))
                return false;
            if (openMain) {
                isOpen = true;
                return true;
            }
            if (g_sfLoadingNewLoc.obj) {
                bool openNewLoc = false;
                if (QueryOneMenuSEH(ui, g_sfLoadingNewLoc.obj, openNewLoc) && openNewLoc) {
                    isOpen = true;
                    return true;
                }
            }
            return true;
        }

        bool ReadMenuEventSEH(const MenuOpenCloseEventView* ev, const void*& nameEntry, std::uint8_t& opening) noexcept
        {
            if (!ev)
                return false;
            __try {
                nameEntry = ev->menuNameEntry;
                opening = ev->opening;
                return opening <= 1;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        void HandleMenuOpenCloseEvent(const MenuOpenCloseEventView* ev) noexcept
        {
            const void*  nameEntry = nullptr;
            std::uint8_t opening = 0;
            if (!ReadMenuEventSEH(ev, nameEntry, opening))
                return;
            if (!g_sfLoadingMenu.Matches(nameEntry) && !g_sfLoadingNewLoc.Matches(nameEntry))
                return;
            if (opening) {
                OnAdvance();
            } else {
                bool stillOpen = false;
                if (!QueryStarfieldLoadingOpen(stillOpen) || !stillOpen)
                    Close(Qpc());
            }
        }

        class LoadingMenuEventSink final
        {
        public:
            virtual ~LoadingMenuEventSink() = default;
            virtual std::uint32_t ProcessEvent(const MenuOpenCloseEventView* ev, void*)
            {
                HandleMenuOpenCloseEvent(ev);
                return 0;  // BSEventNotifyControl::kContinue
            }
        };

        LoadingMenuEventSink g_sfLoadingEventSink;
        std::atomic<bool>    g_sfEventSinkRegistered{ false };

        bool RegisterMenuEventSinkSEH(void* ui, std::uintptr_t expectedSourceVtable, RegisterSinkFn registerSink) noexcept
        {
            if (!ui || !expectedSourceVtable || !registerSink)
                return false;
            __try {
                auto* source = reinterpret_cast<std::uint8_t*>(ui) + kUiMenuEventSourceOffset;
                const auto vtable = *reinterpret_cast<const std::uintptr_t*>(source);
                if (vtable != expectedSourceVtable)
                    return false;
                registerSink(source, &g_sfLoadingEventSink);
                return true;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }
#endif

        // A thunk that calls notify() with every argument register saved, restores them and jumps
        // to the original function. It works for any signature and leaves no frame behind, so a
        // wrong vtable slot could only give a wrong signal, never break the call.
        void* MakeNotifyThunk(void (*notify)(), void* original)
        {
            std::uint8_t code[] = {
                0x51,                                      // push rcx
                0x52,                                      // push rdx
                0x41, 0x50,                                // push r8
                0x41, 0x51,                                // push r9
                0x48, 0x83, 0xEC, 0x68,                    // sub rsp, 68h (shadow space + xmm0-3; keeps 16-byte alignment)
                0xF3, 0x0F, 0x7F, 0x44, 0x24, 0x20,        // movdqu [rsp+20h], xmm0
                0xF3, 0x0F, 0x7F, 0x4C, 0x24, 0x30,        // movdqu [rsp+30h], xmm1
                0xF3, 0x0F, 0x7F, 0x54, 0x24, 0x40,        // movdqu [rsp+40h], xmm2
                0xF3, 0x0F, 0x7F, 0x5C, 0x24, 0x50,        // movdqu [rsp+50h], xmm3
                0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,        // mov rax, notify
                0xFF, 0xD0,                                // call rax
                0xF3, 0x0F, 0x6F, 0x44, 0x24, 0x20,        // movdqu xmm0, [rsp+20h]
                0xF3, 0x0F, 0x6F, 0x4C, 0x24, 0x30,        // movdqu xmm1, [rsp+30h]
                0xF3, 0x0F, 0x6F, 0x54, 0x24, 0x40,        // movdqu xmm2, [rsp+40h]
                0xF3, 0x0F, 0x6F, 0x5C, 0x24, 0x50,        // movdqu xmm3, [rsp+50h]
                0x48, 0x83, 0xC4, 0x68,                    // add rsp, 68h
                0x41, 0x59,                                // pop r9
                0x41, 0x58,                                // pop r8
                0x5A,                                      // pop rdx
                0x59,                                      // pop rcx
                0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,        // mov rax, original
                0xFF, 0xE0,                                // jmp rax
            };
            const auto notifyAddress = reinterpret_cast<std::uint64_t>(notify);
            const auto originalAddress = reinterpret_cast<std::uint64_t>(original);
            std::memcpy(code + 36, &notifyAddress, 8);
            static_assert(sizeof(code) == 92, "the immediates below are at fixed offsets");
            std::memcpy(code + 82, &originalAddress, 8);
            void* page = VirtualAlloc(nullptr, sizeof(code), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
            if (!page)
                return nullptr;
            std::memcpy(page, code, sizeof(code));
            DWORD old = 0;
            VirtualProtect(page, sizeof(code), PAGE_EXECUTE_READ, &old);
            FlushInstructionCache(GetCurrentProcess(), page, sizeof(code));
            return page;
        }
    }

    VtableSearch FindVtable(const std::uint8_t* base, const char* mangledName)
    {
        VtableSearch result;
        const auto   sections = Sections(base);
        const std::size_t nameLength = std::strlen(mangledName) + 1;  // with the terminating zero

        for (const auto& data : sections) {
            if (!data.writable || data.executable)
                continue;  // type descriptors live in writable data
            const std::uint8_t* end = data.start + data.size;
            for (const std::uint8_t* p = data.start + 0x10; p + nameLength <= end; ++p) {
                p = static_cast<const std::uint8_t*>(std::memchr(p, mangledName[0], static_cast<std::size_t>(end - p)));
                if (!p || p + nameLength > end)
                    break;
                if (std::memcmp(p, mangledName, nameLength) != 0)
                    continue;
                ++result.typeDescriptors;
                const auto descriptorRva = static_cast<std::int32_t>((p - 0x10) - base);

                for (const auto& rdata : sections) {
                    if (rdata.writable || rdata.executable)
                        continue;
                    const std::uint8_t* first = rdata.start;
                    const std::uint8_t* last = rdata.start + rdata.size;
                    for (const std::uint8_t* q = first; q + 24 <= last; q += 4) {
                        std::int32_t locator[6];
                        std::memcpy(locator, q, sizeof(locator));
                        // signature 1 (x64), offset 0 (primary vtable), type descriptor, self RVA
                        if (locator[0] != 1 || locator[1] != 0 || locator[3] != descriptorRva ||
                            locator[5] != static_cast<std::int32_t>(q - base))
                            continue;
                        ++result.locators;
                        const auto locatorAddress = reinterpret_cast<std::uint64_t>(q);
                        for (const auto& vdata : sections) {
                            if (vdata.writable || vdata.executable)
                                continue;
                            for (const std::uint8_t* v = vdata.start; v + 16 <= vdata.start + vdata.size; v += 8) {
                                std::uint64_t value = 0;
                                std::memcpy(&value, v, 8);
                                if (value == locatorAddress) {
                                    void** candidate = const_cast<void**>(reinterpret_cast<void* const*>(v + 8));
#if defined(DD_GAME_STARFIELD)
                                    // LoadingMenu has multiple-inheritance sub-vtables (BSInputEventUser, BSTEventSink).
                                    // locator[1] == 0 selects offset 0 (primary IMenu vtable); also verify slot 0 (dtor),
                                    // slot 7 (Func7), and slot 8 (ProcessMessage) are executable code pointers.
                                    if (v + 8 + sizeof(void*) * (kProcessMessageSlot + 1) > vdata.start + vdata.size ||
                                        !InExecutable(sections, candidate[kDestructorSlot]) ||
                                        !InExecutable(sections, candidate[kAdvanceSlot]) ||
                                        !InExecutable(sections, candidate[kProcessMessageSlot]))
                                        continue;
#endif
                                    result.vtable = candidate;
                                    return result;
                                }
                            }
                        }
                    }
                }
            }
        }
        return result;
    }

    bool InstallLoadingScreenWatch()
    {
#if defined(DD_GAME_STARFIELD)
        g_sfWatchEnabled = true;
#endif
        const auto* base = reinterpret_cast<const std::uint8_t*>(GetModuleHandleW(nullptr));
        const auto  start = Qpc();
        const auto  search = FindVtable(base, ".?AVLoadingMenu@@");
        const auto  ms = Seconds(Qpc() - start) * 1000.0;
        if (!search.vtable) {
            DD_LOG_WARN("loading screens cannot be watched: LoadingMenu not found (%d type descriptor(s), %d locator(s), %.0f ms)",
                        search.typeDescriptors, search.locators, ms);
            return false;
        }
        void** vtable = search.vtable;
        const auto sections = Sections(base);
        if (!InExecutable(sections, vtable[kAdvanceSlot]) || !InExecutable(sections, vtable[kDestructorSlot])) {
            DD_LOG_WARN("loading screens cannot be watched: LoadingMenu's vtable does not look as expected");
            return false;
        }

        DWORD old = 0;
        if (!VirtualProtect(vtable, sizeof(void*) * (kAdvanceSlot + 1), PAGE_READWRITE, &old)) {
            DD_LOG_WARN("loading screens cannot be watched: cannot write LoadingMenu's vtable (error %lu)", GetLastError());
            return false;
        }
        void* advanceThunk = MakeNotifyThunk(&OnAdvance, vtable[kAdvanceSlot]);
        void* destructorThunk = MakeNotifyThunk(&OnDestroyed, vtable[kDestructorSlot]);
        if (!advanceThunk || !destructorThunk) {
            VirtualProtect(vtable, sizeof(void*) * (kAdvanceSlot + 1), old, &old);
            DD_LOG_WARN("loading screens cannot be watched: no memory for the hooks");
            return false;
        }
        vtable[kAdvanceSlot] = advanceThunk;
        vtable[kDestructorSlot] = destructorThunk;
        VirtualProtect(vtable, sizeof(void*) * (kAdvanceSlot + 1), old, &old);

        if (Header* shared = Shared())
            shared->loadingWatch = 1;
        DD_LOG_INFO("watching loading screens (LoadingMenu vtable at exe+0x%llx, found in %.0f ms)",
                    static_cast<unsigned long long>(reinterpret_cast<const std::uint8_t*>(vtable) - base), ms);
        return true;
    }

#if defined(DD_GAME_STARFIELD)
    void InitStarfieldLoadingUi()
    {
        if (!g_sfWatchEnabled || g_sfUiReady.load(std::memory_order_acquire))
            return;

        const std::uintptr_t uiPtr = LookupStarfieldAddress(kAlUISingleton);
        const std::uintptr_t isOpenAddr = LookupStarfieldAddress(kAlUIIsMenuOpen);
        if (!uiPtr || !isOpenAddr) {
            g_sfUiInitAttempted.store(true, std::memory_order_release);
            return;
        }

        const auto* base = reinterpret_cast<const std::uint8_t*>(GetModuleHandleW(nullptr));
        const auto  sections = Sections(base);
        if (!InExecutable(sections, reinterpret_cast<const void*>(isOpenAddr))) {
            g_sfUiInitAttempted.store(true, std::memory_order_release);
            return;
        }

        ResolvedMenuName loadingMenu{};
        if (!ResolveVerifiedMenuName(kAlLoadingMenuName, "LoadingMenu", loadingMenu)) {
            g_sfUiInitAttempted.store(true, std::memory_order_release);
            DD_LOG_WARN("loading screen UI check: LoadingMenu name getter (AL %llu) failed verification",
                        static_cast<unsigned long long>(kAlLoadingMenuName));
            return;
        }

        ResolvedMenuName loadingNewLoc{};
        ResolveVerifiedMenuName(kAlLoadingNewLocName, "LoadingMenuNewLocation", loadingNewLoc);

        g_sfUiSingletonPtr = uiPtr;
        g_sfIsMenuOpen = reinterpret_cast<IsMenuOpenFn>(isOpenAddr);
        g_sfLoadingMenu = loadingMenu;
        g_sfLoadingNewLoc = loadingNewLoc;

        void* ui = ReadUiSingletonSEH();
        if (!ui) {
            // UI singleton not created yet; CheckLoadingScreenClosed will retry once it exists.
            return;
        }

        g_sfUiInitAttempted.store(true, std::memory_order_release);
        g_sfUiReady.store(true, std::memory_order_release);
        if (Header* shared = Shared())
            shared->loadingWatch = 1;

        // Also register a MenuOpenCloseEvent sink on UI+0x20 (verified against vtable AL 475437).
        bool sinkOk = false;
        if (!g_sfEventSinkRegistered.load(std::memory_order_acquire)) {
            const std::uintptr_t sourceVtable = LookupStarfieldAddress(kAlMenuOpenCloseSourceVtable);
            const std::uintptr_t regAddr = LookupStarfieldAddress(kAlRegisterSink);
            if (sourceVtable && regAddr && InExecutable(sections, reinterpret_cast<const void*>(regAddr))) {
                sinkOk = RegisterMenuEventSinkSEH(ui, sourceVtable, reinterpret_cast<RegisterSinkFn>(regAddr));
                if (sinkOk)
                    g_sfEventSinkRegistered.store(true, std::memory_order_release);
            }
        }

        DD_LOG_INFO("watching Starfield LoadingMenu via UI::IsMenuOpen%s%s",
                    g_sfLoadingNewLoc.obj ? " (+LoadingMenuNewLocation)" : "",
                    sinkOk ? " and UI+0x20 MenuOpenCloseEvent" : "");
    }
#endif

    void CheckLoadingScreenClosed(std::uint64_t now)
    {
        const Header* shared = Shared();
        if (!shared)
            return;
#if defined(DD_GAME_STARFIELD)
        if (g_sfWatchEnabled && !g_sfUiReady.load(std::memory_order_acquire) &&
            !g_sfUiInitAttempted.load(std::memory_order_acquire) && (shared->stateFlags & kState_DataLoaded) != 0) {
            InitStarfieldLoadingUi();
        }
        if (g_sfUiReady.load(std::memory_order_acquire)) {
            bool isOpen = false;
            if (QueryStarfieldLoadingOpen(isOpen)) {
                if (isOpen)
                    OnAdvance();
                else if (shared->loadingOpenQpc)
                    Close(now);
                return;
            }
        }
#endif
        if (!shared->loadingOpenQpc)
            return;
        const std::uint64_t advance = shared->loadingAdvanceQpc;
        if (now > advance && Seconds(now - advance) > kClosedAfterSeconds)
            Close(advance);
    }
}
