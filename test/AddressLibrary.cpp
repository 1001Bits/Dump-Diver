#include "AddressLibrary.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace dd::plugin
{
    namespace
    {
        class Reader
        {
        public:
            explicit Reader(std::vector<std::uint8_t> data) : data_(std::move(data)) {}

            template <class T> bool Get(T& value)
            {
                if (at_ + sizeof(T) > data_.size())
                    return false;
                std::memcpy(&value, data_.data() + at_, sizeof(T));
                at_ += sizeof(T);
                return true;
            }

            bool Skip(std::size_t bytes)
            {
                if (at_ + bytes > data_.size())
                    return false;
                at_ += bytes;
                return true;
            }

            std::size_t Left() const { return data_.size() - at_; }

        private:
            std::vector<std::uint8_t> data_;
            std::size_t               at_ = 0;
        };

        // The compressed formats (1 and 2): each entry is a type byte, then the id and the offset coded against the
        // previous entry. Reads until the id turns up.
        std::uint32_t FindCompressed(Reader& r, std::uint64_t wanted)
        {
            std::uint32_t nameLength = 0, pointerSize = 0, count = 0;
            if (!r.Get(nameLength) || !r.Skip(nameLength) || !r.Get(pointerSize) || pointerSize != 8 || !r.Get(count))
                return 0;
            std::uint64_t previousId = 0, previousOffset = 0;
            for (std::uint32_t i = 0; i < count; ++i) {
                std::uint8_t type = 0;
                if (!r.Get(type))
                    return 0;
                const std::uint8_t low = type & 0xF, high = type >> 4;
                std::uint64_t      id = 0;
                std::uint8_t       b = 0;
                std::uint16_t      w = 0;
                std::uint32_t      d = 0;
                std::uint64_t      q = 0;
                switch (low) {
                case 0: if (!r.Get(q)) return 0; id = q; break;
                case 1: id = previousId + 1; break;
                case 2: if (!r.Get(b)) return 0; id = previousId + b; break;
                case 3: if (!r.Get(b)) return 0; id = previousId - b; break;
                case 4: if (!r.Get(w)) return 0; id = previousId + w; break;
                case 5: if (!r.Get(w)) return 0; id = previousId - w; break;
                case 6: if (!r.Get(w)) return 0; id = w; break;
                case 7: if (!r.Get(d)) return 0; id = d; break;
                default: return 0;
                }
                const std::uint64_t base = (high & 8) ? previousOffset / pointerSize : previousOffset;
                std::uint64_t       offset = 0;
                switch (high & 7) {
                case 0: if (!r.Get(q)) return 0; offset = q; break;
                case 1: offset = base + 1; break;
                case 2: if (!r.Get(b)) return 0; offset = base + b; break;
                case 3: if (!r.Get(b)) return 0; offset = base - b; break;
                case 4: if (!r.Get(w)) return 0; offset = base + w; break;
                case 5: if (!r.Get(w)) return 0; offset = base - w; break;
                case 6: if (!r.Get(w)) return 0; offset = w; break;
                case 7: if (!r.Get(d)) return 0; offset = d; break;
                }
                if (high & 8)
                    offset *= pointerSize;
                if (id == wanted)
                    return offset <= 0xFFFFFFFFull ? static_cast<std::uint32_t>(offset) : 0;
                previousId = id;
                previousOffset = offset;
            }
            return 0;
        }

        // Format 5 (1.7 and later): a 64-byte label, the pointer size, then one 32-bit offset per id.
        std::uint32_t FindFlat(Reader& r, std::uint64_t wanted)
        {
            std::uint64_t pointerSize = 0;
            std::uint32_t count = 0;
            if (!r.Skip(64) || !r.Get(pointerSize) || pointerSize != 8 || !r.Get(count) || wanted >= count ||
                r.Left() != static_cast<std::size_t>(count) * 4 || !r.Skip(static_cast<std::size_t>(wanted) * 4))
                return 0;
            std::uint32_t offset = 0;
            return r.Get(offset) ? offset : 0;
        }
    }

    std::uint32_t AddressLibraryOffset(const std::filesystem::path& pluginDir, std::uint32_t runtime, std::uint64_t seId,
                                       std::uint64_t aeId, std::string& why)
    {
        const std::uint32_t major = runtime >> 24, minor = (runtime >> 16) & 0xFF, build = (runtime >> 4) & 0xFFF;
        const bool          ae = major > 1 || minor >= 6;
        wchar_t             name[64];
        swprintf_s(name, ae ? L"versionlib-%u-%u-%u-0.bin" : L"version-%u-%u-%u-0.bin", major, minor, build);
        const std::filesystem::path file = pluginDir / name;

        std::vector<std::uint8_t> data;
        FILE*                     f = nullptr;
        if (_wfopen_s(&f, file.c_str(), L"rb") != 0 || !f) {
            why = "the Address Library file " + file.filename().string() + " is not installed";
            return 0;
        }
        std::fseek(f, 0, SEEK_END);
        const long size = std::ftell(f);
        std::fseek(f, 0, SEEK_SET);
        if (size > 0 && size < 64 * 1024 * 1024) {
            data.resize(static_cast<std::size_t>(size));
            if (std::fread(data.data(), 1, data.size(), f) != data.size())
                data.clear();
        }
        std::fclose(f);

        Reader        r(std::move(data));
        std::uint32_t format = 0, version[4]{};
        if (!r.Get(format) || !r.Get(version[0]) || !r.Get(version[1]) || !r.Get(version[2]) || !r.Get(version[3])) {
            why = "the Address Library file " + file.filename().string() + " cannot be read";
            return 0;
        }
        if (version[0] != major || version[1] != minor || version[2] != build) {
            why = "the Address Library file " + file.filename().string() + " is for another game version";
            return 0;
        }
        const std::uint64_t id = ae ? aeId : seId;
        std::uint32_t       offset = 0;
        if (format == 1 || format == 2)
            offset = FindCompressed(r, id);
        else if (format == 5)
            offset = FindFlat(r, id);
        else {
            why = "the Address Library file " + file.filename().string() + " has a format this version does not read";
            return 0;
        }
        if (!offset)
            why = "the Address Library has no entry " + std::to_string(id);
        return offset;
    }
}
