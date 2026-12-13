#pragma once
// Starfield Native Gameplay Options (BGSGameplayOption / GPOF) live reader.
// Verified on Starfield 1.16.236 & 1.16.244 via Starfield Address Library v5:
//   AL 47401: TESForm::LookupByID(uint32_t formID) -> TESForm*
//   AL 84977: BGSGameplayOption::GetValue(void* vm, uint32_t stackID, void* opt) -> float
// Note: Starfield strips EDID from GPOF forms at runtime (BGSGameplayOption::GetFormEditorID
// returns ""), so options are discovered via TESForm::LookupByID across Light-Master (0xFE???801)
// and Full-Master (0x??000801) slots and verified by NNAM (BSFixedString @ +0x58).
// Zero CommonLibSF or Papyrus dependencies; gracefully falls back to INI when the optional .esm is absent.

#include <Windows.h>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace sf_gpo {

constexpr std::uint64_t kAlLookupByID             = 47401;
constexpr std::uint64_t kAlGameplayOptionGetValue = 84977;

// First 12 bytes of TESForm::LookupByID (before RIP-relative displacement at +0x0E)
constexpr std::uint8_t kPrologueLookupByID[12] = {
    0x89, 0x4C, 0x24, 0x08, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x33, 0xDB, 0x48
};

constexpr std::uint8_t kPrologueGetValue[16] = {
    0x48, 0x83, 0xEC, 0x28, 0x49, 0x0F, 0xBE, 0x40,
    0x7C, 0x48, 0x83, 0xC0, 0x01, 0x74, 0x3B, 0x48
};

class Reader {
public:
    using LookupByIDFn = void*(__fastcall*)(std::uint32_t formID);
    using GetValueFn   = float(__fastcall*)(void* vm, std::uint32_t stackID, void* opt);

    bool Initialize(std::uintptr_t lookupByIdAddr, std::uintptr_t getValueAddr) noexcept {
        if (!ValidatePrologue(lookupByIdAddr, kPrologueLookupByID, sizeof(kPrologueLookupByID))) {
            return false;
        }
        if (getValueAddr != 0 && ValidatePrologue(getValueAddr, kPrologueGetValue, sizeof(kPrologueGetValue))) {
            getValue_ = reinterpret_cast<GetValueFn>(getValueAddr);
        } else {
            getValue_ = nullptr;  // Fallback to verified +0x7C/+0x68/+0x74 SEH read
        }
        lookupById_ = reinterpret_cast<LookupByIDFn>(lookupByIdAddr);
        ready_ = true;
        return true;
    }

    [[nodiscard]] bool IsReady() const noexcept { return ready_; }

    // Finds the runtime FormID base (0xFE???800 for Small Masters, 0x??000800 for Full Masters)
    // of a mod's Gameplay Options .esm by matching option #1's exact NNAM display name.
    [[nodiscard]] bool DiscoverModBase(const char* firstOptionDisplayName,
                                       std::uint32_t& outBaseFormId) const noexcept {
        outBaseFormId = 0;
        if (!ready_ || !lookupById_ || !firstOptionDisplayName || !*firstOptionDisplayName) {
            return false;
        }
        const std::size_t expectedLen = std::strlen(firstOptionDisplayName);

        // 1) Scan Light / Small Master slots (TES4 0x00000101 -> 0xFE000000 | (L << 12) | 0x800)
        for (std::uint32_t l = 0; l < 4096u; ++l) {
            const std::uint32_t base = 0xFE000800u | (l << 12);
            if (MatchesFirstOption(base, firstOptionDisplayName, expectedLen)) {
                outBaseFormId = base;
                return true;
            }
        }
        // 2) Scan Full Master slots (0x01..0xFD -> (M << 24) | 0x00000800)
        for (std::uint32_t m = 1u; m < 0xFEu; ++m) {
            const std::uint32_t base = (m << 24) | 0x00000800u;
            if (MatchesFirstOption(base, firstOptionDisplayName, expectedLen)) {
                outBaseFormId = base;
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] void* LookupOptionByIndex(std::uint32_t baseFormId,
                                            std::uint32_t index1Based) const noexcept {
        if (!ready_ || !lookupById_ || baseFormId == 0 || index1Based == 0) return nullptr;
        const std::uint32_t fid = baseFormId + index1Based;
        void* opt = LookupByIdSEH(lookupById_, fid);
        if (!opt || !ValidateOptionBasicSEH(opt, fid)) return nullptr;
        return opt;
    }

    [[nodiscard]] bool ReadFloat(void* opt, float& outVal) const noexcept {
        if (!opt) return false;
        if (getValue_) {
            float v = 0.0f;
            if (CallGetValueSEH(getValue_, opt, v) && std::isfinite(v)) {
                outVal = v;
                return true;
            }
            return false;
        }
        return ReadDirectSEH(opt, outVal);
    }

    [[nodiscard]] bool ReadBool(void* opt, bool& outVal) const noexcept {
        float f = 0.0f;
        if (!ReadFloat(opt, f)) return false;
        outVal = (f >= 0.5f);
        return true;
    }

private:
    static bool ValidatePrologue(std::uintptr_t addr, const std::uint8_t* expected, std::size_t len) noexcept {
        if (addr < 0x10000u || len > 32) return false;
        std::uint8_t actual[32]{};
        __try {
            std::memcpy(actual, reinterpret_cast<const void*>(addr), len);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
        return std::memcmp(actual, expected, len) == 0;
    }

    static void* LookupByIdSEH(LookupByIDFn fn, std::uint32_t formId) noexcept {
        __try {
            return fn(formId);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return nullptr;
        }
    }

    static bool ValidateOptionBasicSEH(void* opt, std::uint32_t expectedFormId) noexcept {
        __try {
            const auto base = reinterpret_cast<std::uintptr_t>(opt);
            if (base < 0x10000u) return false;
            const auto fid = *reinterpret_cast<const std::uint32_t*>(base + 0x28);
            if (fid != expectedFormId) return false;
            const auto type = *reinterpret_cast<const std::int8_t*>(base + 0x7C);
            return (type == 0 || type == 1);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // Walks BSStringPool::Entry (size 0x18; _right @ +0x08 when _flags @ +0x14 has bit 1 kExternal,
    // else _length @ +0x08 and UTF-8 bytes @ +0x18) at BGSGameplayOption::NNAM (+0x58).
    static bool MatchNnamSEH(void* opt, std::uint32_t expectedFormId,
                             const char* expectedName, std::size_t expectedLen) noexcept {
        __try {
            const auto base = reinterpret_cast<std::uintptr_t>(opt);
            if (base < 0x10000u) return false;
            if (*reinterpret_cast<const std::uint32_t*>(base + 0x28) != expectedFormId) return false;
            const auto type = *reinterpret_cast<const std::int8_t*>(base + 0x7C);
            if (type != 0 && type != 1) return false;

            auto entry = *reinterpret_cast<const std::uintptr_t*>(base + 0x58);
            for (int hops = 0; hops < 8 && entry >= 0x10000u; ++hops) {
                const auto flags = *reinterpret_cast<const std::uint8_t*>(entry + 0x14);
                if ((flags & 0x02u) == 0) {
                    const auto len = *reinterpret_cast<const std::uint32_t*>(entry + 0x08);
                    if (len != expectedLen) return false;
                    const char* str = reinterpret_cast<const char*>(entry + 0x18);
                    return _strnicmp(str, expectedName, expectedLen) == 0 && str[expectedLen] == '\0';
                }
                entry = *reinterpret_cast<const std::uintptr_t*>(entry + 0x08);
            }
            return false;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool MatchesFirstOption(std::uint32_t baseFormId, const char* expectedName,
                            std::size_t expectedLen) const noexcept {
        void* opt1 = LookupByIdSEH(lookupById_, baseFormId + 1u);
        if (!opt1) return false;
        if (!MatchNnamSEH(opt1, baseFormId + 1u, expectedName, expectedLen)) return false;
        // Confirm our GPOG group form also exists at baseFormId (0x800)
        return LookupByIdSEH(lookupById_, baseFormId) != nullptr;
    }

    static bool CallGetValueSEH(GetValueFn fn, void* opt, float& out) noexcept {
        __try {
            const auto base = reinterpret_cast<std::uintptr_t>(opt);
            const std::int8_t type = *reinterpret_cast<const std::int8_t*>(base + 0x7C);
            if (type != 0 && type != 1) return false;
            out = fn(nullptr, 0u, opt);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static bool ReadDirectSEH(void* opt, float& out) noexcept {
        __try {
            const auto base = reinterpret_cast<std::uintptr_t>(opt);
            const std::int8_t type = *reinterpret_cast<const std::int8_t*>(base + 0x7C);
            if (type == 0) {
                const std::uint8_t b = *reinterpret_cast<const std::uint8_t*>(base + 0x68);
                out = b ? 1.0f : 0.0f;
                return true;
            }
            if (type == 1) {
                const float f = *reinterpret_cast<const float*>(base + 0x74);
                if (!std::isfinite(f)) return false;
                out = f;
                return true;
            }
            return false;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    LookupByIDFn lookupById_ = nullptr;
    GetValueFn   getValue_   = nullptr;
    bool         ready_      = false;
};

}  // namespace sf_gpo
