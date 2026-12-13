#pragma once

// The parts of the SKSE64 / F4SE / SFSE plugin interface this plugin uses, declared by hand so the
// plugin needs no CommonLib and loads on every runtime of all three games.

#include <cstddef>
#include <cstdint>

namespace xse
{
    using PluginHandle = std::uint32_t;

#if defined(DD_GAME_STARFIELD)
    // SFSEInterface (CommonLibSF SFSE/Interfaces.h): no editorVersion/isEditor fields;
    // interfaceVersion is at +0x08 followed by 4 bytes of padding before QueryInterface at +0x10.
    struct Interface
    {
        std::uint32_t xseVersion;
        std::uint32_t runtimeVersion;
        std::uint32_t interfaceVersion;
        void* (*QueryInterface)(std::uint32_t id);
        PluginHandle (*GetPluginHandle)();
        const void* (*GetPluginInfo)(const char* name);
    };
#else
    // Same prefix in SKSE64, SKSEVR, F4SE and F4SEVR.
    struct Interface
    {
        std::uint32_t xseVersion;
        std::uint32_t runtimeVersion;
        std::uint32_t editorVersion;
        std::uint32_t isEditor;
        void* (*QueryInterface)(std::uint32_t id);
        PluginHandle (*GetPluginHandle)();
    };
#endif

    struct Message
    {
        const char*   sender;
        std::uint32_t type;
        std::uint32_t dataLen;
        void*         data;
    };

    using EventCallback = void (*)(Message*);

    struct MessagingInterface
    {
        std::uint32_t interfaceVersion;
        bool (*RegisterListener)(PluginHandle listener, const char* sender, EventCallback handler);
    };

    struct TaskInterface
    {
        std::uint32_t interfaceVersion;
        void (*AddTask)(void* task);
        void (*AddUITask)(void* task);  // SFSE: AddPermanentTask
    };

    struct PluginInfo
    {
        std::uint32_t infoVersion;
        const char*   name;
        std::uint32_t version;
    };

    // SKSE runs a task with Run() and then calls Dispose().
    class SkseTask
    {
    public:
        virtual void Run() = 0;
        virtual void Dispose() = 0;
    };

    // F4SE runs a task with Run() and then deletes it through the virtual destructor.
    class F4seTask
    {
    public:
        virtual ~F4seTask() = default;
        virtual void Run() = 0;
    };

    // SFSE (ITaskDelegate) runs a task with Run() and then calls Destroy().
    class SfseTask
    {
    public:
        virtual void Run() = 0;
        virtual void Destroy() = 0;
    };

    namespace skse
    {
        inline constexpr std::uint32_t kInterface_Task = 4;
        inline constexpr std::uint32_t kInterface_Messaging = 5;

        enum : std::uint32_t
        {
            kPostLoad = 0,
            kPostPostLoad,
            kPreLoadGame,
            kPostLoadGame,
            kSaveGame,
            kDeleteGame,
            kInputLoaded,
            kNewGame,
            kDataLoaded,
        };
    }

    namespace f4se
    {
        inline constexpr std::uint32_t kInterface_Messaging = 1;
        inline constexpr std::uint32_t kInterface_Task = 5;

        enum : std::uint32_t
        {
            kPostLoad = 0,
            kPostPostLoad,
            kPreLoadGame,
            kPostLoadGame,
            kPreSaveGame,
            kPostSaveGame,
            kDeleteGame,
            kInputLoaded,
            kNewGame,
            kGameLoaded,
            kGameDataReady,
        };
    }

    namespace sfse
    {
        inline constexpr std::uint32_t kInterface_Messaging = 1;
        inline constexpr std::uint32_t kInterface_Trampoline = 2;
        inline constexpr std::uint32_t kInterface_Menu = 3;
        inline constexpr std::uint32_t kInterface_Task = 4;

        enum : std::uint32_t
        {
            kPostLoad = 0,
            kPostPostLoad,
            kPostDataLoad,
            kPostPostDataLoad,
        };
    }

#if defined(DD_GAME_SKYRIM)
    using Task = SkseTask;
    inline constexpr std::uint32_t kTaskRunSlot = 0;  // vtable index of Run
    inline constexpr std::uint32_t kInterface_Task = skse::kInterface_Task;
    inline constexpr std::uint32_t kInterface_Messaging = skse::kInterface_Messaging;
    inline constexpr const char*   kLoaderName = "SKSE";
#elif defined(DD_GAME_FALLOUT4)
    using Task = F4seTask;
    inline constexpr std::uint32_t kTaskRunSlot = 1;  // slot 0 is the deleting destructor
    inline constexpr std::uint32_t kInterface_Task = f4se::kInterface_Task;
    inline constexpr std::uint32_t kInterface_Messaging = f4se::kInterface_Messaging;
    inline constexpr const char*   kLoaderName = "F4SE";
#elif defined(DD_GAME_STARFIELD)
    using Task = SfseTask;
    inline constexpr std::uint32_t kTaskRunSlot = 0;  // vtable index of Run (slot 1 is Destroy)
    inline constexpr std::uint32_t kInterface_Task = sfse::kInterface_Task;
    inline constexpr std::uint32_t kInterface_Messaging = sfse::kInterface_Messaging;
    inline constexpr const char*   kLoaderName = "SFSE";
#else
#    error "Define DD_GAME_SKYRIM, DD_GAME_FALLOUT4 or DD_GAME_STARFIELD"
#endif

#if defined(DD_GAME_STARFIELD)
    static_assert(offsetof(Interface, interfaceVersion) == 0x08);
    static_assert(offsetof(Interface, QueryInterface) == 0x10);
    static_assert(offsetof(Interface, GetPluginHandle) == 0x18);
    static_assert(offsetof(Interface, GetPluginInfo) == 0x20);
#else
    static_assert(offsetof(Interface, editorVersion) == 0x08);
    static_assert(offsetof(Interface, isEditor) == 0x0C);
    static_assert(offsetof(Interface, QueryInterface) == 0x10);
    static_assert(offsetof(Interface, GetPluginHandle) == 0x18);
#endif
    static_assert(offsetof(Message, type) == 0x08 && offsetof(Message, data) == 0x10);
    static_assert(offsetof(MessagingInterface, RegisterListener) == 0x08);
    static_assert(offsetof(TaskInterface, AddTask) == 0x08 && offsetof(TaskInterface, AddUITask) == 0x10);
    static_assert(offsetof(PluginInfo, name) == 0x08 && offsetof(PluginInfo, version) == 0x10);
}
