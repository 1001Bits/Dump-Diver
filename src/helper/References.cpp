#include "helper/References.h"

#include "helper/Process.h"
#include "helper/Records.h"
#include "helper/Util.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <map>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace dd::helper
{
    namespace
    {
        constexpr std::uint64_t kBack = 0x400;             // how far before the lock the start of its object may lie
        constexpr std::uint64_t kAfter = 0x200;            // pointers stored this far after the lock are the object's own
        constexpr std::size_t   kKeepModule = 16, kKeepHeap = 24, kKeepStack = 8;  // references stored in the capture
        constexpr std::size_t   kClassifyHeap = 64;        // heap references whose neighbours are looked at
        constexpr std::size_t   kChunk = 1u << 20;         // memory read per call during the scan
        constexpr std::uint64_t kSectionCap = 64ull << 20; // bytes of one DLL section searched
        constexpr std::uint64_t kVectorCap = 4ull << 20;   // bytes of one std::vector's elements searched
        constexpr std::uint32_t kNodeCap = 200000;         // nodes of one std::set / std::map / std::list walked
        constexpr std::size_t   kBlock = 0x200;            // bytes of a plain structure a global points at
        constexpr int           kSide = 12;                // words read either side of a reference to name its neighbours

        using Clock = std::chrono::steady_clock;

        bool UserPointer(std::uint64_t v) { return v >= 0x10000 && v < 0x7FFFFFFF0000ull && (v & 7) == 0; }

        // RTTI class names of vtables in any loaded module.
        class Classes
        {
        public:
            Classes(HANDLE process, const std::vector<Module>& modules) : process_(process)
            {
                for (const auto& m : modules) {
                    if (m.base && m.size)
                        ranges_.push_back(&m);
                }
                std::sort(ranges_.begin(), ranges_.end(), [](const Module* a, const Module* b) { return a->base < b->base; });
            }

            const Module* ModuleOf(std::uint64_t address) const
            {
                auto it = std::upper_bound(ranges_.begin(), ranges_.end(), address,
                                           [](std::uint64_t a, const Module* m) { return a < m->base; });
                if (it == ranges_.begin())
                    return nullptr;
                --it;
                return (*it)->Contains(address) ? *it : nullptr;
            }

            const RttiReader::ClassInfo* OfVtable(std::uint64_t vtable)
            {
                const Module* m = ModuleOf(vtable);
                if (!m)
                    return nullptr;
                auto it = readers_.find(m->base);
                if (it == readers_.end())
                    it = readers_.try_emplace(m->base, process_, m->base, m->base + m->size).first;
                const auto& info = it->second.Classify(vtable);
                return info.valid ? &info : nullptr;
            }

            // The class of the object an address points at (its first 8 bytes are a vtable RTTI names), or nullptr.
            const RttiReader::ClassInfo* OfObject(std::uint64_t address)
            {
                if (!UserPointer(address))
                    return nullptr;
                const auto known = objects_.find(address);
                if (known != objects_.end())
                    return known->second;
                std::uint64_t vtable = 0;
                const RttiReader::ClassInfo* info = ReadMemory(process_, address, &vtable, 8) ? OfVtable(vtable) : nullptr;
                objects_[address] = info;
                return info;
            }

        private:
            HANDLE                                                          process_;
            std::vector<const Module*>                                      ranges_;
            std::unordered_map<std::uint64_t, RttiReader>                   readers_;
            std::unordered_map<std::uint64_t, const RttiReader::ClassInfo*> objects_;
        };

        // The object the lock sits in. Every vtable RTTI names in the kBack bytes before the lock gives the start of its
        // whole object (a base class's vtable records how far into the object it sits). The start most of them agree on
        // wins, the nearest one on a tie: the object's own base class vtables outvote a member that has a vtable, and an
        // unrelated object before it lies farther away.
        void FindObject(HANDLE process, Classes& classes, LockWait& w)
        {
            const std::uint64_t lock = w.lockAddress & ~7ull;
            const std::uint64_t from = lock - kBack;
            std::vector<std::uint64_t> words(kBack / 8);
            const bool whole = ReadMemory(process, from, words.data(), kBack);
            struct Candidate
            {
                std::uint64_t start;
                std::wstring  name;
                int           votes;
            };
            std::vector<Candidate> found;
            for (std::size_t i = words.size(); i-- > 0;) {
                std::uint64_t v = words[i];
                if (!whole && !ReadMemory(process, from + i * 8, &v, 8))
                    break;  // the start of the readable memory
                const auto* info = classes.OfVtable(v);
                if (!info)
                    continue;
                const std::uint64_t start = from + i * 8 - static_cast<std::uint64_t>(static_cast<std::int64_t>(info->offset));
                if (start > lock)
                    continue;
                auto it = std::find_if(found.begin(), found.end(), [&](const Candidate& c) { return c.start == start; });
                if (it == found.end())
                    found.push_back({ start, info->name, 1 });
                else
                    ++it->votes;
            }
            const Candidate* best = nullptr;
            for (const auto& c : found) {
                if (!best || c.votes > best->votes || (c.votes == best->votes && c.start > best->start))
                    best = &c;
            }
            if (best) {
                w.objectAddress = best->start;
                w.objectType = best->name;
            }
        }

        class Search
        {
        public:
            Search(HANDLE process, const std::vector<Module>& modules, const std::vector<StackRange>& stacks, LockWait& w) :
                process_(process),
                modules_(modules),
                stacks_(stacks),
                w_(w),
                classes_(process, modules)
            {}

            void Run(double budgetSeconds)
            {
                const auto start = Clock::now();
                FindObject(process_, classes_, w_);
                const std::uint64_t lock = w_.lockAddress & ~7ull;
                // A pointer to the object or into it, up to the lock: without a named object, the lock and just before it.
                lo_ = w_.objectAddress ? w_.objectAddress : lock - 0x100;
                hi_ = lock + 8;
                skipLo_ = lo_;
                skipHi_ = lock + kAfter;
                const auto budget = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(budgetSeconds));
                deadline_ = start + budget / 2;  // the DLLs' globals first, at most half the time
                SearchModules();
                deadline_ = start + budget;
                w_.scanComplete = SearchMemory();
                Former();
                w_.scanMilliseconds = static_cast<std::uint32_t>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count());
            }

        private:
            bool Hits(std::uint64_t v) const { return v - lo_ < hi_ - lo_; }
            bool TimeLeft() const { return Clock::now() < deadline_; }

            // The class most entries next to a reference point at, reading kSide words either side at strides of one to
            // four words (an array of pointers, or of structures that start with one). The stride whose entries agree best
            // wins, then the one with more of them: the entries of one field of an array of pairs all have one class, the
            // words in between another. Empty below two of the same class.
            std::pair<std::wstring, std::uint32_t> HeldAmong(std::uint64_t at)
            {
                std::uint64_t       words[2 * kSide + 1]{};
                const std::uint64_t from = at - kSide * 8;
                if (!ReadMemory(process_, from, words, sizeof(words))) {
                    for (int i = 0; i < 2 * kSide + 1; ++i) {
                        if (!ReadMemory(process_, from + static_cast<std::uint64_t>(i) * 8, &words[i], 8))
                            words[i] = 0;
                    }
                }
                std::wstring  best;
                std::uint32_t bestCount = 0;
                double        bestShare = 0;
                for (int stride = 1; stride <= 4; ++stride) {
                    std::map<std::wstring, std::uint32_t> counts;
                    std::uint32_t                         classified = 0;
                    for (int k = 1; k * stride <= kSide; ++k) {
                        for (const int side : { -1, 1 }) {
                            const std::uint64_t v = words[kSide + side * k * stride];
                            if (!v || Hits(v))
                                continue;
                            if (const auto* c = classes_.OfObject(v)) {
                                ++counts[c->name];
                                ++classified;
                            }
                        }
                    }
                    for (const auto& [name, n] : counts) {
                        const double share = static_cast<double>(n) / static_cast<double>(classified);
                        if (n >= 2 && (share > bestShare || (share == bestShare && n > bestCount))) {
                            best = name;
                            bestCount = n;
                            bestShare = share;
                        }
                    }
                }
                return { best, bestCount };
            }

            void Add(LockReference r)
            {
                if (r.address >= skipLo_ && r.address < skipHi_)
                    return;  // the object's own memory
                if (!seen_.insert(r.address).second)
                    return;
                std::size_t keep = 0;
                switch (r.place) {
                case RefPlace::kModule: ++w_.moduleReferences; keep = kKeepModule; break;
                case RefPlace::kHeap: ++w_.heapReferences; keep = kKeepHeap; break;
                case RefPlace::kStack: ++w_.stackReferences; keep = kKeepStack; break;
                }
                const auto stored = std::count_if(w_.references.begin(), w_.references.end(),
                                                  [&](const LockReference& x) { return x.place == r.place; });
                if (r.place != RefPlace::kStack && !r.heldAmong.empty())
                    ++votes_[r.heldAmong];
                if (static_cast<std::size_t>(stored) < keep)
                    w_.references.push_back(std::move(r));
            }

            void AddModule(const Module& m, std::uint64_t global, std::uint64_t at, std::uint64_t value, const wchar_t* how,
                           std::pair<std::wstring, std::uint32_t> among)
            {
                LockReference r;
                r.address = at;
                r.target = value;
                r.place = RefPlace::kModule;
                r.module = m.name;
                r.moduleOffset = global - m.base;
                r.how = how;
                r.heldAmong = std::move(among.first);
                r.heldAmongCount = among.second;
                Add(std::move(r));
            }

            // {first, last, end} of a std::vector: its elements.
            bool Vector(const Module& m, std::uint64_t global, std::uint64_t first, std::uint64_t last, std::uint64_t end)
            {
                if (!(first < last && last <= end && end - first <= (64ull << 20) && ((last - first) & 7) == 0 && UserPointer(last)))
                    return false;
                const std::uint64_t        bytes = std::min(last - first, kVectorCap);
                std::vector<std::uint64_t> words(static_cast<std::size_t>(bytes / 8));
                if (!ReadMemory(process_, first, words.data(), static_cast<std::size_t>(bytes)))
                    return false;
                for (std::size_t i = 0; i < words.size(); ++i) {
                    if (Hits(words[i]))
                        AddModule(m, global, first + i * 8, words[i], L"a std::vector", HeldAmong(first + i * 8));
                }
                return true;
            }

            // The head node of an MSVC std::set / std::map ({head, size} in the container): left, parent (the root), right,
            // colour, then "is nil" set only on the head. Each node keeps its key (and value) from +0x20.
            bool Tree(const Module& m, std::uint64_t global, std::uint64_t head, std::uint64_t size)
            {
                std::uint8_t h[0x1A]{};
                if (size == 0 || size > kNodeCap || !ReadMemory(process_, head, h, sizeof(h)) || h[0x18] != 1 || h[0x19] != 1)
                    return false;  // the head is black and nil
                std::uint64_t root = 0;
                std::memcpy(&root, h + 8, 8);
                std::vector<std::uint64_t>                       pending{ root };
                std::unordered_set<std::uint64_t>                visited;
                std::map<std::wstring, std::uint32_t>            keys;
                std::vector<std::pair<std::uint64_t, std::uint64_t>> hits;
                std::uint32_t                                    walked = 0, sampled = 0;
                while (!pending.empty() && walked <= size && walked < kNodeCap) {
                    const std::uint64_t node = pending.back();
                    pending.pop_back();
                    if (node == head || !UserPointer(node) || !visited.insert(node).second)
                        continue;
                    std::uint8_t bytes[0x60]{};
                    if (!ReadMemory(process_, node, bytes, sizeof(bytes)) || bytes[0x18] > 1 || bytes[0x19] != 0)
                        continue;
                    ++walked;
                    for (std::size_t off = 0x20; off < sizeof(bytes); off += 8) {
                        std::uint64_t v = 0;
                        std::memcpy(&v, bytes + off, 8);
                        if (Hits(v))
                            hits.emplace_back(node + off, v);
                    }
                    if (sampled < 64) {
                        std::uint64_t key = 0;
                        std::memcpy(&key, bytes + 0x20, 8);
                        if (!Hits(key)) {
                            if (const auto* c = classes_.OfObject(key))
                                ++keys[c->name];
                            ++sampled;
                        }
                    }
                    std::uint64_t left = 0, right = 0;
                    std::memcpy(&left, bytes, 8);
                    std::memcpy(&right, bytes + 0x10, 8);
                    pending.push_back(left);
                    pending.push_back(right);
                    if ((walked & 1023) == 0 && !TimeLeft())
                        break;
                }
                AddContainerHits(m, global, hits, keys, L"a std::set or std::map");
                return true;
            }

            // The head node of an MSVC std::list, also inside std::unordered_map / std::unordered_set ({head, size}): next,
            // previous, then the value from +0x10.
            bool List(const Module& m, std::uint64_t global, std::uint64_t head, std::uint64_t size)
            {
                std::uint64_t links[2]{};
                if (size == 0 || size > kNodeCap || !ReadMemory(process_, head, links, sizeof(links)) || !UserPointer(links[0]) ||
                    !UserPointer(links[1]) || links[0] == head)
                    return false;
                std::uint64_t back = 0, forward = 0;
                if (!ReadMemory(process_, links[0] + 8, &back, 8) || back != head || !ReadMemory(process_, links[1], &forward, 8) ||
                    forward != head)
                    return false;
                std::map<std::wstring, std::uint32_t>                keys;
                std::vector<std::pair<std::uint64_t, std::uint64_t>> hits;
                std::uint64_t                                        node = links[0];
                for (std::uint32_t walked = 0; node != head && walked < size && walked < kNodeCap; ++walked) {
                    std::uint64_t words[10]{};
                    if (!ReadMemory(process_, node, words, sizeof(words)))
                        break;
                    for (int i = 2; i < 10; ++i) {
                        if (Hits(words[i]))
                            hits.emplace_back(node + static_cast<std::uint64_t>(i) * 8, words[i]);
                    }
                    if (walked < 64 && !Hits(words[2])) {
                        if (const auto* c = classes_.OfObject(words[2]))
                            ++keys[c->name];
                    }
                    node = words[0];
                    if ((walked & 1023) == 1023 && !TimeLeft())
                        break;
                }
                AddContainerHits(m, global, hits, keys, L"a std::list or std::unordered_map");
                return true;
            }

            void AddContainerHits(const Module& m, std::uint64_t global, const std::vector<std::pair<std::uint64_t, std::uint64_t>>& hits,
                                  const std::map<std::wstring, std::uint32_t>& keys, const wchar_t* how)
            {
                std::pair<std::wstring, std::uint32_t> among;
                for (const auto& [name, n] : keys) {
                    if (n >= 2 && n > among.second)
                        among = { name, n };
                }
                for (const auto& [at, value] : hits)
                    AddModule(m, global, at, value, how, among);
            }

            void SearchModules()
            {
                for (const auto& m : modules_) {
                    if (!m.base || !IsBlameable(m.kind))
                        continue;
                    for (const auto& section : ImageSections(process_, m.base)) {
                        if (!section.writable || section.end <= section.start)
                            continue;
                        if (!TimeLeft())
                            return;
                        const std::uint64_t        bytes = std::min(section.end - section.start, kSectionCap) & ~7ull;
                        std::vector<std::uint64_t> words(static_cast<std::size_t>(bytes / 8));
                        if (!ReadMemory(process_, section.start, words.data(), static_cast<std::size_t>(bytes))) {
                            for (std::uint64_t page = 0; page < bytes; page += 0x1000) {
                                const std::uint64_t n = std::min<std::uint64_t>(0x1000, bytes - page);
                                if (!ReadMemory(process_, section.start + page, words.data() + page / 8, static_cast<std::size_t>(n)))
                                    std::fill_n(words.data() + page / 8, n / 8, 0);
                            }
                        }
                        for (std::size_t i = 0; i < words.size(); ++i) {
                            const std::uint64_t v = words[i];
                            const std::uint64_t global = section.start + i * 8;
                            if (Hits(v)) {
                                AddModule(m, global, global, v, L"a pointer", HeldAmong(global));
                                continue;
                            }
                            if (!UserPointer(v) || classes_.ModuleOf(v))
                                continue;
                            const std::uint64_t next = i + 1 < words.size() ? words[i + 1] : 0;
                            const std::uint64_t after = i + 2 < words.size() ? words[i + 2] : 0;
                            if (Vector(m, global, v, next, after) || Tree(m, global, v, next) || List(m, global, v, next))
                                continue;
                            std::uint64_t block[kBlock / 8]{};
                            if (ReadMemory(process_, v, block, sizeof(block))) {
                                for (std::size_t k = 0; k < kBlock / 8; ++k) {
                                    if (Hits(block[k]))
                                        AddModule(m, global, v + k * 8, block[k], L"a structure it points to", HeldAmong(v + k * 8));
                                }
                            }
                            if (!TimeLeft())
                                return;
                        }
                    }
                }
            }

            // Every committed, writable page of the game that is not a file mapping: heaps, stacks and the modules' globals.
            bool SearchMemory()
            {
                std::vector<std::uint64_t> words(kChunk / 8);
                MEMORY_BASIC_INFORMATION   info{};
                constexpr DWORD            kWritable = PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
                for (std::uint64_t at = 0x10000; at < 0x7FFFFFFF0000ull;) {
                    if (!VirtualQueryEx(process_, reinterpret_cast<LPCVOID>(at), &info, sizeof(info)))
                        return true;
                    const auto base = reinterpret_cast<std::uint64_t>(info.BaseAddress);
                    const auto size = static_cast<std::uint64_t>(info.RegionSize);
                    at = base + size;
                    if (info.State != MEM_COMMIT || (info.Protect & (PAGE_GUARD | PAGE_NOACCESS)) || !(info.Protect & kWritable) ||
                        info.Type == MEM_MAPPED)
                        continue;
                    for (std::uint64_t offset = 0; offset < size; offset += kChunk) {
                        if (!TimeLeft())
                            return false;
                        const std::uint64_t n = std::min<std::uint64_t>(kChunk, size - offset);
                        if (!ReadMemory(process_, base + offset, words.data(), static_cast<std::size_t>(n)))
                            continue;
                        w_.scannedBytes += n;
                        const std::size_t count = static_cast<std::size_t>(n / 8);
                        for (std::size_t i = 0; i < count; ++i) {
                            if (Hits(words[i]))
                                Found(base + offset + i * 8, words[i]);
                        }
                    }
                }
                return true;
            }

            void Found(std::uint64_t at, std::uint64_t value)
            {
                if ((at >= skipLo_ && at < skipHi_) || seen_.count(at))
                    return;
                LockReference r;
                r.address = at;
                r.target = value;
                for (const auto& s : stacks_) {
                    if (at >= s.low && at < s.high) {
                        r.place = RefPlace::kStack;
                        r.threadId = s.threadId;
                        Add(std::move(r));
                        return;
                    }
                }
                if (const Module* m = classes_.ModuleOf(at)) {
                    r.place = RefPlace::kModule;
                    r.module = m->name;
                    r.moduleOffset = at - m->base;
                    r.how = L"a pointer";
                } else {
                    r.place = RefPlace::kHeap;
                }
                if (r.place == RefPlace::kModule || classified_++ < kClassifyHeap) {
                    auto among = HeldAmong(at);
                    r.heldAmong = std::move(among.first);
                    r.heldAmongCount = among.second;
                }
                Add(std::move(r));
            }

            // The class the memory held before: what most references are stored among, when that is not the class it
            // holds now (an array of pointers to objects of the same class is just the game's own list of them).
            void Former()
            {
                std::uint32_t best = 0;
                for (const auto& [name, n] : votes_) {
                    if (name != w_.objectType && n > best) {
                        w_.formerType = name;
                        best = n;
                    }
                }
                w_.formerTypeVotes = best;
            }

            HANDLE                                 process_;
            const std::vector<Module>&             modules_;
            const std::vector<StackRange>&         stacks_;
            LockWait&                              w_;
            Classes                                classes_;
            std::uint64_t                          lo_ = 0, hi_ = 0, skipLo_ = 0, skipHi_ = 0;
            Clock::time_point                      deadline_{};
            std::unordered_set<std::uint64_t>      seen_;
            std::map<std::wstring, std::uint32_t>  votes_;
            std::size_t                            classified_ = 0;
        };
    }

    void TraceOverwrittenLock(HANDLE process, const std::vector<Module>& modules, const std::vector<StackRange>& stacks,
                              LockWait& wait, double budgetSeconds)
    {
        Search(process, modules, stacks, wait).Run(budgetSeconds);
        Log(L"overwritten lock at %llx: inside %s at %llx; still pointed at from %u places in DLL memory, %u in the heap, "
            L"%u on stacks; former class %s (%u); %llu MB searched in %u ms%s",
            static_cast<unsigned long long>(wait.lockAddress), wait.objectType.empty() ? L"no named object" : wait.objectType.c_str(),
            static_cast<unsigned long long>(wait.objectAddress), wait.moduleReferences, wait.heapReferences, wait.stackReferences,
            wait.formerType.empty() ? L"unknown" : wait.formerType.c_str(), wait.formerTypeVotes,
            static_cast<unsigned long long>(wait.scannedBytes >> 20), wait.scanMilliseconds,
            wait.scanComplete ? L"" : L" (stopped at the time limit)");
        for (const auto& r : wait.references) {
            if (r.place == RefPlace::kModule)
                Log(L"  %s+0x%llx keeps %llx in %s at %llx%s%s", r.module.c_str(), static_cast<unsigned long long>(r.moduleOffset),
                    static_cast<unsigned long long>(r.target), r.how.c_str(), static_cast<unsigned long long>(r.address),
                    r.heldAmong.empty() ? L"" : L", among pointers to ", r.heldAmong.c_str());
        }
    }
}
