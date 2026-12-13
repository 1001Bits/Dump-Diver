#include "helper/GameLabels.h"

#include <algorithm>
#include <vector>

namespace dd::helper
{
    namespace
    {
        struct Label
        {
            std::uint32_t  start;
            std::uint32_t  size;
            const wchar_t* text;
        };

        struct Version
        {
            Game               game;
            std::uint32_t      runtime;
            std::vector<Label> labels;  // sorted by start
        };

        const std::vector<Version>& Versions()
        {
            static const std::vector<Version> versions = {
#include "helper/GameLabels.inc"
            };
            return versions;
        }
    }

    bool GameFunctionAt(Game game, std::uint32_t runtime, std::uint32_t rva, GameFunction& out)
    {
        for (const Version& v : Versions()) {
            if (v.game != game || (v.runtime & ~0xFu) != (runtime & ~0xFu))
                continue;
            auto it = std::upper_bound(v.labels.begin(), v.labels.end(), rva,
                                       [](std::uint32_t value, const Label& l) { return value < l.start; });
            if (it == v.labels.begin())
                return false;
            --it;
            if (rva >= it->start + it->size)
                return false;
            out = { it->start, it->size, it->text };
            return true;
        }
        return false;
    }

    const wchar_t* GameLabelAt(Game game, std::uint32_t runtime, std::uint32_t rva)
    {
        GameFunction f;
        return GameFunctionAt(game, runtime, rva, f) ? f.label : nullptr;
    }

    std::wstring GameLabel(const Snapshot& snapshot, std::uint64_t address)
    {
        const int m = snapshot.ModuleAt(address);
        if (m < 0 || snapshot.modules[static_cast<std::size_t>(m)].kind != ModuleKind::kGame)
            return {};
        const Module& exe = snapshot.modules[static_cast<std::size_t>(m)];
        const wchar_t* text = GameLabelAt(snapshot.game, snapshot.runtimeVersion, static_cast<std::uint32_t>(address - exe.base));
        return text ? text : L"";
    }
}
