#include "helper/GameNames.h"

#include "helper/Process.h"
#include "helper/Util.h"

#include <algorithm>
#include <cstring>
#include <fstream>

namespace dd::helper
{
    namespace
    {
        constexpr std::uint32_t kMagic = 0x4E474444;  // "DDGN"
        constexpr std::uint32_t kVersion = 1;
        constexpr USHORT        kXpressHuffman = 4;   // COMPRESSION_FORMAT_XPRESS_HUFF

        struct Header
        {
            std::uint32_t magic, version, stamp, imageSize, count, rawSize, packedSize, reserved;
        };

        // ntdll's decompressor (present since Windows 8), looked up rather than linked.
        bool Unpack(const std::vector<std::uint8_t>& packed, std::vector<std::uint8_t>& raw)
        {
            using WorkspaceSizeFn = LONG(WINAPI*)(USHORT, PULONG, PULONG);
            using DecompressFn = LONG(WINAPI*)(USHORT, PUCHAR, ULONG, PUCHAR, ULONG, PULONG, PVOID);
            const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
            const auto    workspaceSize = reinterpret_cast<WorkspaceSizeFn>(GetProcAddress(ntdll, "RtlGetCompressionWorkSpaceSize"));
            const auto    decompress = reinterpret_cast<DecompressFn>(GetProcAddress(ntdll, "RtlDecompressBufferEx"));
            ULONG         bufferWorkspace = 0;
            ULONG         fragmentWorkspace = 0;
            if (!workspaceSize || !decompress || workspaceSize(kXpressHuffman, &bufferWorkspace, &fragmentWorkspace) < 0)
                return false;
            std::vector<std::uint8_t> workspace(std::max<ULONG>(fragmentWorkspace, 1));
            ULONG                     final = 0;
            return decompress(kXpressHuffman, raw.data(), static_cast<ULONG>(raw.size()), const_cast<PUCHAR>(packed.data()),
                              static_cast<ULONG>(packed.size()), &final, workspace.data()) >= 0 &&
                   final == raw.size();
        }
    }

    bool GameNames::Load(const std::filesystem::path& folder, HANDLE process, std::uint64_t exeBase)
    {
        // The build that runs: the timestamp in its PE header in memory. The image size is not compared: an executable
        // with Steam's DRM section removed is smaller but keeps the timestamp and every function where it was.
        std::uint32_t peOffset = 0;
        std::uint32_t stamp = 0;
        std::uint32_t imageSize = 0;
        if (!ReadMemory(process, exeBase + 0x3C, &peOffset, 4) || !ReadMemory(process, exeBase + peOffset + 8, &stamp, 4))
            return false;
        ReadMemory(process, exeBase + peOffset + 0x18 + 0x38, &imageSize, 4);

        std::error_code ec;
        for (const auto& entry : std::filesystem::directory_iterator(folder, ec)) {
            if (entry.path().extension() != L".ddnames")
                continue;
            std::ifstream file(entry.path(), std::ios::binary);
            Header        header{};
            if (!file.read(reinterpret_cast<char*>(&header), sizeof(header)) || header.magic != kMagic || header.version != kVersion ||
                header.stamp != stamp || header.count == 0 || header.rawSize > (64u << 20) ||
                header.packedSize > (64u << 20) || static_cast<std::uint64_t>(header.count) * 12 > header.rawSize)
                continue;
            std::vector<std::uint8_t> packed(header.packedSize);
            std::vector<std::uint8_t> raw(header.rawSize);
            if (!file.read(reinterpret_cast<char*>(packed.data()), static_cast<std::streamsize>(packed.size())) || !Unpack(packed, raw)) {
                Log(L"function names: %s does not unpack", entry.path().filename().c_str());
                continue;
            }
            const std::size_t table = static_cast<std::size_t>(header.count) * 12;
            starts_.resize(header.count);
            sizes_.resize(header.count);
            nameOffsets_.resize(header.count);
            for (std::uint32_t i = 0; i < header.count; ++i) {
                std::memcpy(&starts_[i], raw.data() + i * 12, 4);
                std::memcpy(&sizes_[i], raw.data() + i * 12 + 4, 4);
                std::memcpy(&nameOffsets_[i], raw.data() + i * 12 + 8, 4);
            }
            names_.assign(reinterpret_cast<const char*>(raw.data() + table), raw.size() - table);
            Log(L"function names: %u for this build from %s", header.count, entry.path().filename().c_str());
            return true;
        }
        Log(L"function names: none for this build (timestamp %08X, image size %X)", stamp, imageSize);
        return false;
    }

    std::wstring GameNames::Name(std::uint32_t rva) const
    {
        const auto next = std::upper_bound(starts_.begin(), starts_.end(), rva);
        if (next == starts_.begin())
            return {};
        const std::size_t i = static_cast<std::size_t>(next - starts_.begin()) - 1;
        if (rva - starts_[i] >= sizes_[i] || nameOffsets_[i] >= names_.size())
            return {};
        const char* name = names_.c_str() + nameOffsets_[i];
        return Wide(name) + Format(L"+0x%x", rva - starts_[i]);
    }
}
