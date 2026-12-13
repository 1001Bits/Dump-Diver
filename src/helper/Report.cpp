#include "helper/Report.h"

#include "helper/GameLabels.h"
#include "helper/Process.h"
#include "helper/Util.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <sstream>
#include <vector>

namespace fs = std::filesystem;

namespace dd::helper
{
    namespace
    {
        const wchar_t* GameTitle(Game game)
        {
            return game == Game::kSkyrim    ? L"Skyrim"
                 : game == Game::kFallout4  ? L"Fallout 4"
                 : game == Game::kStarfield ? L"Starfield"
                                            : L"unknown game";
        }

        const wchar_t* ReasonText(CaptureReason reason)
        {
            switch (reason) {
            case CaptureReason::kStartup:
                return L"the game never reached its main loop";
            case CaptureReason::kManual:
                return L"manual capture";
            case CaptureReason::kEndlessLoading:
                return L"endless loading screen";
            case CaptureReason::kCrash:
                return L"crash";
            case CaptureReason::kGameEnded:
                return L"the game ended with an error";
            default:
                return L"freeze";
            }
        }

        const wchar_t* EventName(EventType type)
        {
            switch (type) {
            case EventType::kPluginLoaded:
                return L"Dump Diver loaded";
            case EventType::kHelperStarted:
                return L"helper started";
            case EventType::kPostLoad:
                return L"all plugins loaded";
            case EventType::kInputLoaded:
                return L"input loaded";
            case EventType::kDataLoaded:
                return L"game data loaded";
            case EventType::kNewGame:
                return L"new game";
            case EventType::kPreLoadGame:
                return L"loading a save";
            case EventType::kPostLoadGame:
                return L"save loaded";
            case EventType::kSaveGame:
                return L"saving";
            case EventType::kPostSaveGame:
                return L"saved";
            case EventType::kDeleteGame:
                return L"save deleted";
            case EventType::kFirstHeartbeat:
                return L"main loop running";
            case EventType::kLoadingScreenOpened:
                return L"loading screen opened";
            case EventType::kLoadingScreenClosed:
                return L"loading screen closed";
            default:
                return L"?";
            }
        }

        std::wstring ModuleLabel(const Snapshot& s, int module)
        {
            if (module < 0)
                return L"unknown code";
            const Module& m = s.modules[static_cast<std::size_t>(module)];
            std::wstring  label = m.name;
            if (!m.modName.empty())
                label += L" [" + m.modName + L"]";
            return label;
        }

        std::wstring Sym(const Snapshot& s, std::uint64_t address)
        {
            const auto it = s.symbols.find(address);
            return it != s.symbols.end() ? it->second : Hex(address);
        }

        // For people: the game's own frames with their function name, "SkyrimSE.exe!TESWaterSystem::AddWater+0x697".
        std::wstring TextSym(const Snapshot& s, std::uint64_t address)
        {
            const auto named = s.gameFunctions.find(address);
            const int  m = named != s.gameFunctions.end() ? s.ModuleAt(address) : -1;
            return m >= 0 ? s.modules[static_cast<std::size_t>(m)].name + L"!" + named->second : Sym(s, address);
        }

        // What a register held at the crash, in a few words: the class of the object it points at, the module it
        // points into, or why it is no pointer.
        // A class and the object's own name: hkbManualSelectorGenerator "MT_Idle_MSG", TESObjectREFR [0x00109910] "Salmon"
        std::wstring ObjectText(const std::wstring& className, std::int32_t classOffset, const std::wstring& objectName)
        {
            std::wstring text = className;
            if (!objectName.empty())
                text += L" " + objectName;
            if (classOffset)
                text += Format(L" (a part at +0x%x of its object)", classOffset);
            return text;
        }

        std::wstring RegisterText(const Snapshot& s, const RegisterValue& r)
        {
            if (!r.className.empty())
                return ObjectText(r.className, r.classOffset, r.objectName);
            if (const int m = s.ModuleAt(r.value); m >= 0) {
                const Module& module = s.modules[static_cast<std::size_t>(m)];
                return Format(L"%s+0x%llx", module.name.c_str(), static_cast<unsigned long long>(r.value - module.base));
            }
            if (r.value == 0)
                return L"0";
            if (r.value < 0x10000)
                return L"a small number, not a pointer";
            return r.readable ? L"readable memory, no known object" : L"not readable memory";
        }

        // The memory operand of an x64 instruction: base + index * scale + displacement (registers numbered as in the
        // encoding: 0 RAX, 1 RCX, 2 RDX, 3 RBX, 4 RSP, 5 RBP, 6 RSI, 7 RDI, 8-15 R8-R15; -1 none).
        struct MemoryOperand
        {
            int           base = -1;
            int           index = -1;
            int           scale = 1;
            std::int64_t  displacement = 0;
        };

        // Decodes the memory operand of the instruction in code, for the forms an access violation comes from: one- and
        // two-byte opcodes with a ModRM byte, 0F 38 / 0F 3A, VEX, and the string instructions. False for anything else
        // (RIP-relative, FS/GS, EVEX, no memory operand), and then the report falls back to the registers' values.
        bool DecodeMemoryOperand(const std::vector<std::uint8_t>& code, bool write, MemoryOperand& out)
        {
            std::size_t i = 0;
            const auto  more = [&](std::size_t n) { return i + n <= code.size(); };
            int         rexX = 0;
            int         rexB = 0;
            // legacy prefixes (FS/GS: thread data, not a pointer of the code's own)
            while (more(1)) {
                const std::uint8_t p = code[i];
                if (p == 0x64 || p == 0x65)
                    return false;
                if (p == 0x66 || p == 0x67 || p == 0xF0 || p == 0xF2 || p == 0xF3 || p == 0x2E || p == 0x36 || p == 0x3E || p == 0x26) {
                    ++i;
                    continue;
                }
                break;
            }
            bool modrm = false;
            if (more(1) && (code[i] & 0xF0) == 0x40) {  // REX
                rexX = (code[i] >> 1) & 1;
                rexB = code[i] & 1;
                ++i;
            }
            if (!more(1))
                return false;
            std::uint8_t op = code[i++];
            if (op == 0xC4 || op == 0xC5) {  // VEX: always a ModRM byte after the opcode
                if (op == 0xC4) {
                    if (!more(2))
                        return false;
                    rexX = ((code[i] >> 6) & 1) ^ 1;
                    rexB = ((code[i] >> 5) & 1) ^ 1;
                    i += 2;
                } else {
                    if (!more(1))
                        return false;
                    i += 1;
                }
                if (!more(1))
                    return false;
                ++i;  // the opcode
                modrm = true;
            } else if (op == 0x62) {
                return false;  // EVEX: compressed displacements
            } else if (op == 0x0F) {
                if (!more(1))
                    return false;
                const std::uint8_t op2 = code[i++];
                if (op2 == 0x38 || op2 == 0x3A) {
                    if (!more(1))
                        return false;
                    ++i;
                    modrm = true;
                } else {
                    static const std::uint8_t kNoModrm[] = { 0x05, 0x06, 0x07, 0x08, 0x09, 0x0B, 0x0E, 0x30, 0x31, 0x32, 0x33,
                                                             0x34, 0x35, 0x37, 0x77, 0xA0, 0xA1, 0xA2, 0xA8, 0xA9, 0xAA };
                    modrm = std::find(std::begin(kNoModrm), std::end(kNoModrm), op2) == std::end(kNoModrm) && !(op2 >= 0x80 && op2 <= 0x8F) &&
                            !(op2 >= 0xC8 && op2 <= 0xCF);
                }
            } else if (op >= 0xA4 && op <= 0xAF && op != 0xA8 && op != 0xA9) {
                // string instructions: reads from [RSI], writes to [RDI]; SCAS reads [RDI]
                const bool scas = op == 0xAE || op == 0xAF;
                const bool stos = op == 0xAA || op == 0xAB;
                out.base = scas || stos || (write && op <= 0xA7) ? 7 : 6;
                return true;
            } else {
                const std::uint8_t low = op & 0x07;
                modrm = (op < 0x40 && low <= 3) || op == 0x63 || op == 0x69 || op == 0x6B || (op >= 0x80 && op <= 0x8F) || op == 0xC0 ||
                        op == 0xC1 || op == 0xC6 || op == 0xC7 || (op >= 0xD0 && op <= 0xD3) || (op >= 0xD8 && op <= 0xDF) || op == 0xF6 ||
                        op == 0xF7 || op == 0xFE || op == 0xFF;
            }
            if (!modrm || !more(1))
                return false;
            const std::uint8_t m = code[i++];
            const int          mod = m >> 6;
            const int          rm = m & 7;
            if (mod == 3)
                return false;  // a register operand
            bool noBase = false;
            if (rm == 4) {  // SIB
                if (!more(1))
                    return false;
                const std::uint8_t sib = code[i++];
                const int          index = ((sib >> 3) & 7) | (rexX << 3);
                if (index != 4) {
                    out.index = index;
                    out.scale = 1 << (sib >> 6);
                }
                if ((sib & 7) == 5 && mod == 0)
                    noBase = true;
                else
                    out.base = (sib & 7) | (rexB << 3);
            } else if (rm == 5 && mod == 0) {
                return false;  // RIP-relative: needs the instruction's length
            } else {
                out.base = rm | (rexB << 3);
            }
            if (mod == 1) {
                if (!more(1))
                    return false;
                out.displacement = static_cast<std::int8_t>(code[i]);
            } else if (mod == 2 || noBase) {
                if (!more(4))
                    return false;
                std::int32_t d = 0;
                std::memcpy(&d, code.data() + i, 4);
                out.displacement = d;
            }
            return true;
        }

        std::uint64_t RegisterByNumber(const Registers& r, int number)
        {
            const std::uint64_t values[16] = { r.rax, r.rcx, r.rdx, r.rbx, r.rsp, r.rbp, r.rsi, r.rdi,
                                               r.r8, r.r9, r.r10, r.r11, r.r12, r.r13, r.r14, r.r15 };
            return number >= 0 && number < 16 ? values[number] : 0;
        }

        const wchar_t* RegisterName(int number)
        {
            static const wchar_t* const names[16] = { L"RAX", L"RCX", L"RDX", L"RBX", L"RSP", L"RBP", L"RSI", L"RDI",
                                                       L"R8",  L"R9",  L"R10", L"R11", L"R12", L"R13", L"R14", L"R15" };
            return number >= 0 && number < 16 ? names[number] : L"?";
        }

        // Where an access violation's address came from, from the crashing instruction itself when it decodes and its
        // operand gives exactly that address with the captured registers: " = RAX + 0x8", " = RCX + RDX*8 + 0x20",
        // " = RCX + 0x10, and RCX is 0 (a null pointer)", " = the fixed address 0x10 in the instruction".
        std::wstring AccessFromInstruction(const Snapshot& s, const CrashInfo& c, std::uint64_t accessed)
        {
            const ThreadData* thread = s.Thread(c.threadId);
            MemoryOperand     operand;
            if (!thread || c.instruction.empty() || c.parameters.empty() || !DecodeMemoryOperand(c.instruction, c.parameters[0] == 1, operand))
                return {};
            const Registers&    r = thread->registers;
            const std::uint64_t base = operand.base >= 0 ? RegisterByNumber(r, operand.base) : 0;
            const std::uint64_t index = operand.index >= 0 ? RegisterByNumber(r, operand.index) * static_cast<std::uint64_t>(operand.scale) : 0;
            if (base + index + static_cast<std::uint64_t>(operand.displacement) != accessed)
                return {};  // not what the operand gives with these registers (a stale capture): say nothing
            const auto displacement = [&]() {
                if (operand.displacement == 0)
                    return std::wstring();
                return operand.displacement < 0 ? Format(L" - 0x%llx", static_cast<unsigned long long>(-operand.displacement))
                                                : Format(L" + 0x%llx", static_cast<unsigned long long>(operand.displacement));
            };
            if (operand.base < 0 && operand.index < 0)
                return Format(L" = the fixed address %s in the instruction%s", Hex(accessed).c_str(),
                              accessed < 0x10000 ? L" (a null pointer plus a field offset)" : L"");
            std::wstring text = L" = ";
            if (operand.base >= 0)
                text += RegisterName(operand.base);
            if (operand.index >= 0)
                text += (operand.base >= 0 ? L" + " : L"") + std::wstring(RegisterName(operand.index)) +
                        (operand.scale > 1 ? Format(L"*%d", operand.scale) : std::wstring());
            text += displacement();
            if (operand.base >= 0 && base == 0)
                text += Format(L", and %s is 0 (a null pointer)", RegisterName(operand.base));
            else if (operand.base >= 0 && base < 0x10000)
                text += Format(L", and %s holds 0x%llx, which is not a pointer", RegisterName(operand.base), static_cast<unsigned long long>(base));
            return text;
        }

        // Where an access violation's address came from: from the instruction when it decodes, else " = RAX + 0x8" for the
        // register it lies just above (a field of what that register points at), every register holding that value when
        // several do, or a null pointer.
        std::wstring AccessBase(const Snapshot& s, const CrashInfo& c, std::uint64_t accessed)
        {
            if (std::wstring decoded = AccessFromInstruction(s, c, accessed); !decoded.empty())
                return decoded;
            // Only a pointer can be the base: a register holding a small number (a count, an index) next to a low address
            // is a coincidence, and such an address is a null pointer plus a field offset.
            if (accessed < 0x10000)
                return Format(L" = a null pointer + 0x%llx", static_cast<unsigned long long>(accessed));
            const RegisterValue* best = nullptr;
            for (const auto& r : c.registers) {
                if (r.value >= 0x10000 && accessed >= r.value && accessed - r.value < 0x1000 && (!best || r.value > best->value))
                    best = &r;
            }
            if (!best)
                return {};
            const auto offset = static_cast<unsigned long long>(accessed - best->value);
            if (best->value == 0)
                return Format(L" = a null pointer + 0x%llx", offset);
            std::wstring names;
            for (const auto& r : c.registers) {
                if (r.value == best->value)
                    names += (names.empty() ? L"" : L"/") + r.name;
            }
            return Format(L" = %s + 0x%llx", names.c_str(), offset);
        }

        std::wstring VersionText(std::uint32_t packed)
        {
            if (!packed)
                return L"?";
            return Format(L"%u.%u.%u", packed >> 24, (packed >> 16) & 0xFF, (packed >> 4) & 0xFFF);
        }

        std::wstring FormText(const Snapshot& s, int index)
        {
            if (index < 0 || static_cast<std::size_t>(index) >= s.forms.size())
                return L"?";
            const FormInfo& f = s.forms[static_cast<std::size_t>(index)];
            std::wstring    text = f.className + Format(L" %08X", f.formId);
            if (!f.files.empty()) {
                text += L" from " + f.files.front();
                if (f.files.size() > 1)
                    text += L", last changed by " + f.files.back();
            } else if ((f.formId >> 24) == 0xFF) {
                text += L" (created during play)";
            }
            return text;
        }

        void Stack(std::wostringstream& out, const Snapshot& s, const std::vector<std::uint64_t>& frames, std::size_t max,
                   const wchar_t* indent)
        {
            for (std::size_t i = 0; i < frames.size() && i < max; ++i)
            {
                const std::wstring label = GameLabel(s, frames[i]);
                out << indent << Format(L"#%02zu ", i) << TextSym(s, frames[i]) << (label.empty() ? L"" : L"  [" + label + L"]") << L"\n";
            }
            if (frames.size() > max)
                out << indent << L"... " << (frames.size() - max) << L" more\n";
        }

        void ThreadBlock(std::wostringstream& out, const Snapshot& s, const ThreadSummary& ts, std::size_t frames)
        {
            const ThreadData* t = s.Thread(ts.tid);
            out << L"  Thread " << ts.tid;
            if (t && !t->name.empty())
                out << L" \"" << t->name << L"\"";
            if (ts.tid == s.mainThreadId)
                out << L" (main thread)";
            out << L"\n";
            out << L"    started by " << ModuleLabel(s, ts.startModule) << Format(L", CPU %.0f%%, %.0f switches/s, ", ts.cpuPercent, ts.switchesPerSecond);
            if (ts.running)
                out << L"running";
            else
                out << L"waiting (" << WaitKindName(ts.wait) << L", " << ts.waitFunction << L")";
            out << Format(L", %zu samples\n", t ? t->samples.size() : 0);
            out << L"    mostly in " << ModuleLabel(s, ts.attributed) << Format(L" (%.0f%% of samples)\n", ts.attributedShare * 100);
            // Where the samples landed (the module of each sample's innermost frame), when one module does not explain them
            if (t && !t->samples.empty() && ts.attributedShare < 0.9) {
                std::map<int, std::size_t> leaves;
                for (const auto& sample : t->samples)
                    ++leaves[sample.frames.empty() ? -1 : s.ModuleAt(sample.frames.front())];
                std::vector<std::pair<std::size_t, int>> sorted;
                for (const auto& [module, count] : leaves)
                    sorted.push_back({ count, module });
                std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
                std::wstring list;
                for (std::size_t i = 0; i < sorted.size() && i < 6; ++i) {
                    const double share = sorted[i].first * 100.0 / static_cast<double>(t->samples.size());
                    if (share < 3.0)
                        break;
                    const int m = sorted[i].second;
                    list += (list.empty() ? L"" : L", ") +
                            (m >= 0 ? s.modules[static_cast<std::size_t>(m)].name : std::wstring(L"unknown code")) + Format(L" %.0f%%", share);
                }
                if (!list.empty())
                    out << L"    samples by innermost module: " << list << L"\n";
            }
            if (t && !t->forms.empty()) {
                out << L"    records it was working on:\n";
                const double count = static_cast<double>(std::max<std::size_t>(t->samples.size(), 1));
                for (std::size_t i = 0; i < t->forms.size() && i < 6; ++i) {
                    const FormRef& ref = t->forms[i];
                    const std::wstring where = ref.offset ? Format(L"stack +%#x", ref.offset) : std::wstring(L"register");
                    out << L"      " << FormText(s, ref.form)
                        << Format(L"  (%.0f%% of samples, %s)\n", ref.samples * 100.0 / count, where.c_str());
                }
            }
            Stack(out, s, ts.stack, frames, L"      ");
        }

        // --- JSON -------------------------------------------------------------------------

        std::string Escape(std::wstring_view text)
        {
            std::string out;
            for (const char c : Utf8(text)) {
                switch (c) {
                case '"':
                    out += "\\\"";
                    break;
                case '\\':
                    out += "\\\\";
                    break;
                case '\n':
                    out += "\\n";
                    break;
                case '\r':
                    out += "\\r";
                    break;
                case '\t':
                    out += "\\t";
                    break;
                default:
                    if (static_cast<unsigned char>(c) < 0x20) {
                        char buffer[8];
                        snprintf(buffer, sizeof(buffer), "\\u%04x", c);
                        out += buffer;
                    } else {
                        out += c;
                    }
                }
            }
            return out;
        }

        std::string Q(std::wstring_view text) { return "\"" + Escape(text) + "\""; }
    }

    std::wstring ReportText(const Snapshot& s, const Verdict& v)
    {
        std::wostringstream out;
        const bool crash = s.reason == CaptureReason::kCrash || s.reason == CaptureReason::kGameEnded;
        out << L"Dump Diver " << Wide(DD_VERSION_STRING) << L" - " << GameTitle(s.game) << (crash ? L" crash report\n" : L" freeze report\n");
        out << L"Captured " << s.timeText << L" (" << ReasonText(s.reason) << L")";
        if (!crash && s.heartbeatQpc && s.heartbeatAgeSeconds >= 1.0)
            out << Format(L", no heartbeat for %.1f s", s.heartbeatAgeSeconds);
        out << L"\n";
        out << L"Game: " << s.exePath << L", runtime " << VersionText(s.runtimeVersion) << L"\n\n";

        out << L"VERDICT: " << v.title << L"   [confidence: " << ConfidenceName(v.confidence) << L"]\n";
        out << v.summary << L"\n\n";

        if (s.reason == CaptureReason::kCrash) {
            const CrashInfo& c = s.crash;
            out << L"Crash\n";
            out << Format(L"  exception 0x%08X at %s on thread %u\n", c.code, TextSym(s, c.address).c_str(), c.threadId);
            if (!c.parameters.empty()) {
                out << L"  parameters:";
                for (const std::uint64_t value : c.parameters)
                    out << Format(L" %llx", static_cast<unsigned long long>(value));
                out << L"\n";
            }
            if (c.code == 0xC0000005 && c.parameters.size() >= 2) {
                const wchar_t* how = c.parameters[0] == 1 ? L"writing to" : c.parameters[0] == 8 ? L"running code at" : L"reading";
                out << Format(L"  %s %s", how, Hex(c.parameters[1]).c_str()) << AccessBase(s, c, c.parameters[1]) << L"\n";
            }
            out << L"\n";
            if (!c.registers.empty()) {
                out << L"Registers at the crash (what they point at)\n";
                for (const auto& r : c.registers)
                    out << Format(L"  %-3s %016llX  %s\n", r.name.c_str(), static_cast<unsigned long long>(r.value), RegisterText(s, r).c_str());
                out << L"\n";
            }
            if (!c.stackObjects.empty()) {
                out << L"Objects on the crashing thread's stack (nearest first)\n";
                for (const auto& o : c.stackObjects)
                    out << Format(L"  RSP+%-5X %s\n", o.offset, ObjectText(o.className, o.classOffset, o.objectName).c_str());
                out << L"\n";
            }
        } else if (s.reason == CaptureReason::kGameEnded) {
            const CrashInfo& c = s.crash;
            out << L"How the game ended\n";
            out << Format(L"  exit code 0x%08X\n", c.exitCode);
            if (c.eventFound)
                out << Format(L"  Windows' record: %s %s+0x%llx, code 0x%08X\n", c.faultModule.c_str(), c.faultModuleVersion.c_str(),
                              static_cast<unsigned long long>(c.faultOffset), c.eventCode);
            if (!c.localDump.empty())
                out << L"  Windows' dump: " << c.localDump << L"\n";
            out << L"\n";
        }

        out << L"Suspects\n";
        if (v.suspects.empty())
            out << L"  No mod can be named from this capture.\n";
        for (std::size_t i = 0; i < v.suspects.size(); ++i) {
            const Suspect& suspect = v.suspects[i];
            const Module&  m = s.modules[static_cast<std::size_t>(suspect.module)];
            out << L"  " << (i + 1) << L". " << m.name;
            if (!m.modName.empty())
                out << L"  (mod: " << m.modName << L")";
            out << L"  - " << ConfidenceName(suspect.confidence) << L"\n";
            for (const auto& reason : suspect.reasons)
                out << L"     - " << reason << L"\n";
        }
        out << L"\n";

        if (!v.records.empty()) {
            out << L"Records involved (plugin records the stuck code was working on)\n";
            for (std::size_t i = 0; i < v.records.size(); ++i) {
                const RecordLead& lead = v.records[i];
                const FormInfo&   f = s.forms[static_cast<std::size_t>(lead.form)];
                out << L"  " << (i + 1) << L". " << FormText(s, lead.form) << L"  - " << ConfidenceName(lead.confidence) << L"\n";
                if (f.baseForm >= 0)
                    out << L"     base object: " << FormText(s, f.baseForm) << L"\n";
                if (f.cell >= 0)
                    out << L"     cell: " << FormText(s, f.cell) << L"\n";
                if (f.files.size() > 2) {
                    out << L"     in:";
                    for (const auto& file : f.files)
                        out << L" " << file;
                    out << L"\n";
                }
                out << L"     - " << lead.why << L"\n";
            }
            out << L"\n";
        }

        if (!v.advice.empty()) {
            out << L"What to try\n";
            for (const auto& advice : v.advice)
                out << L"  - " << advice << L"\n";
            out << L"\n";
        }

        out << L"Evidence\n";
        for (const auto& line : v.evidence)
            out << L"  - " << line << L"\n";
        out << L"\n";
        const wchar_t* what = crash ? L"crash" : L"freeze";
        out << Format(L"Confidence: High = the evidence ties the %s to that DLL directly. Medium = a strong link, but\n"
                      L"confirm it by disabling the mod. Low = a lead only. A %s is only proven when it stops with the\n"
                      L"mod disabled.\n\n",
                      what, what);

        auto summaryOf = [&](std::uint32_t tid) -> const ThreadSummary* {
            for (const auto& ts : v.threads) {
                if (ts.tid == tid)
                    return &ts;
            }
            return nullptr;
        };

        out << L"Threads involved\n";
        std::set<std::uint32_t> shown;
        for (const std::uint32_t tid : v.path) {
            if (!shown.insert(tid).second)
                continue;
            if (const ThreadSummary* ts = summaryOf(tid))
                ThreadBlock(out, s, *ts, 24);
        }
        out << L"\n";

        std::vector<const ThreadSummary*> busy;
        for (const auto& ts : v.threads) {
            if (ts.running && !shown.count(ts.tid))
                busy.push_back(&ts);
        }
        std::sort(busy.begin(), busy.end(), [](auto* a, auto* b) { return a->cpuPercent > b->cpuPercent; });
        if (!busy.empty()) {
            out << L"Other busy threads\n";
            for (const ThreadSummary* ts : busy)
                ThreadBlock(out, s, *ts, 12);
            out << L"\n";
        }

        if (!s.tasks.empty()) {
            out << L"Tasks still running (queued through "
                << (s.game == Game::kFallout4 ? L"F4SE" : s.game == Game::kStarfield ? L"SFSE" : L"SKSE") << L")\n";
            for (const auto& task : s.tasks) {
                const bool permanentSfse = task.kind == 2 || (s.game == Game::kStarfield && task.kind == 1);
                if (permanentSfse) {
                    out << Format(L"  thread %u: %s (SFSE permanent task), registered by %s, running for %.1f s\n",
                                  task.threadId, Sym(s, task.runAddress).c_str(), Sym(s, task.callerAddress).c_str(),
                                  s.Seconds(task.startQpc, s.captureQpc));
                } else {
                    out << Format(L"  thread %u: %s, queued by %s, running for %.1f s\n", task.threadId,
                                  Sym(s, task.runAddress).c_str(), Sym(s, task.callerAddress).c_str(),
                                  s.Seconds(task.startQpc, s.captureQpc));
                }
            }
            out << L"\n";
        }

        if (!s.locks.empty()) {
            out << L"Engine locks held by other threads\n";
            for (const auto& lock : s.locks) {
                const std::wstring in = lock.objectClass.empty()
                                            ? std::wstring()
                                            : L", in " + lock.objectClass + (lock.objectName.empty() ? L"" : L" " + lock.objectName);
                out << Format(L"  thread %u waits for %s lock %s (%s) held by thread %u, count %u%s%s%s%s\n", lock.waiterTid,
                              lock.readWrite ? L"read/write" : L"spin", Sym(s, lock.lockAddress).c_str(), lock.foundIn.c_str(),
                              lock.ownerTid, lock.count, lock.inGameData ? L"" : L" (heap; less certain)", in.c_str(),
                              lock.ownerAlive ? L"" : L", owner thread has exited", lock.broken ? L", broken state" : L"");
            }
            out << L"\n";
        }

        if (!s.fileReads.empty()) {
            out << L"Files being read\n";
            for (const auto& f : s.fileReads) {
                const bool         samePath = !f.stream.empty() && EqualsI(f.stream, f.realPath);
                const std::wstring primary =
                    samePath ? f.realPath : (f.stream.empty() ? (f.realPath.empty() ? L"(a file)" : f.realPath) : f.stream);
                out << Format(L"  thread %u reads %s", f.threadId, primary.c_str());
                if (!f.realPath.empty() && !samePath)
                    out << Format(L" (on disk: %s, %.1f MB)", f.realPath.c_str(), static_cast<double>(f.fileSize) / 1048576.0);
                else if (f.fileSize)
                    out << Format(L" (%.1f MB)", static_cast<double>(f.fileSize) / 1048576.0);
                out << L"\n";
                if (f.archiveChecked && f.pastEnd)
                    out << Format(L"    the archive is cut short: %u of its %u files run past the end of the file%s\n", f.pastEnd, f.entries,
                                  f.firstPastEnd.empty() ? L"" : (L" (the first: " + f.firstPastEnd + L")").c_str());
                else if (f.archiveChecked)
                    out << Format(L"    its contents list fits the file (%u files)\n", f.entries);
            }
            out << L"\n";
        }

        if (!s.lockRecords.empty()) {
            out << L"Engine locks left held (seen by the game plugin)\n";
            for (const auto& r : s.lockRecords) {
                const bool handler = r.kind == LockRecordKind::kLeftByHandler;
                out << Format(L"  %s: thread %u, lock %s (then %08x, now %016llx), %s %s\n",
                              handler ? L"after a message handler" : L"at thread exit", r.threadId,
                              Sym(s, r.lockAddress).c_str(), r.lockWord, static_cast<unsigned long long>(r.current),
                              handler ? L"handler" : L"thread start", Sym(s, r.code).c_str());
            }
            out << L"\n";
        }

        if (!s.chains.empty()) {
            out << L"Windows wait chains\n";
            for (const auto& chain : s.chains) {
                out << L"  " << chain.threadId << (chain.cycle ? L" (CYCLE)" : L"") << L":";
                for (std::size_t i = 1; i < chain.nodes.size(); ++i) {
                    const auto& node = chain.nodes[i];
                    if (node.type == WctObject::kThread)
                        out << L" -> thread " << node.threadId << (node.processId != s.processId ? L" (other process)" : L"");
                    else
                        out << L" -> " << static_cast<int>(node.type) << (node.objectName.empty() ? L"" : L" " + node.objectName);
                }
                out << L"\n";
            }
            out << L"\n";
        }

        if (!s.dialogs.empty()) {
            out << L"Dialog windows\n";
            for (const auto& d : s.dialogs)
                out << L"  thread " << d.threadId << (d.visible ? L"" : L" (hidden)") << L": \"" << d.title << L"\" " << d.text << L"\n";
            out << L"\n";
        }

        if (!s.recentExceptions.empty()) {
            out << L"Recent exceptions (seconds before the capture)\n";
            for (const auto& e : s.recentExceptions) {
                const wchar_t* kind = e.code == 0xC0000005u ? L"access violation"
                                    : e.code == 0xE06D7363u ? L"C++ exception"
                                    : e.code == 0xC00000FDu ? L"stack overflow"
                                    : e.code == 0xC0000374u ? L"heap corruption"
                                                            : L"exception";
                out << Format(L"  %9.1f  thread %u  0x%08X (%s) at %s", s.Seconds(e.qpc, s.captureQpc), e.threadId,
                              e.code, kind, Sym(s, e.address).c_str());
                if (e.code == 0xC0000005u)
                    out << Format(L" (%s %s)", e.param0 == 1 ? L"writing" : e.param0 == 8 ? L"executing" : L"reading",
                                  Hex(e.param1).c_str());
                out << L"\n";
            }
            out << L"\n";
        }

        if (!s.events.empty()) {
            out << L"Recent events (seconds before the capture)\n";
            const std::size_t start = s.events.size() > 30 ? s.events.size() - 30 : 0;
            for (std::size_t i = start; i < s.events.size(); ++i) {
                const auto& e = s.events[i];
                out << Format(L"  %9.1f  %s\n", s.Seconds(e.qpc, s.captureQpc), EventName(e.type));
            }
            out << L"\n";
        }

        out << L"All threads\n";
        out << L"     tid  cpu%  sw/s  state    mostly in                          started by\n";
        for (const auto& ts : v.threads) {
            const std::wstring state = ts.running ? L"running" : WaitKindName(ts.wait);
            out << Format(L"  %6u  %4.0f  %4.0f  %-7.7s  %-34.34s %s\n", ts.tid, ts.cpuPercent, ts.switchesPerSecond, state.c_str(),
                          ModuleLabel(s, ts.attributed).c_str(), ModuleLabel(s, ts.startModule).c_str());
        }
        out << L"\n";

        out << L"Modules\n";
        for (const auto& m : s.modules) {
            out << Format(L"  %-40.40s %-17S %-14s %s", m.name.c_str(), KindName(m.kind), m.version.c_str(), Hex(m.base).c_str());
            if (!m.modName.empty())
                out << L"  mod: " << m.modName;
            if (!m.pdbId.empty())
                out << L"  pdb: " << m.pdbId;
            if (!m.sha256.empty())
                out << L"  sha256: " << m.sha256;
            out << L"\n";
        }
        return out.str();
    }

    std::string ReportJson(const Snapshot& s, const Verdict& v)
    {
        std::ostringstream out;
        out << "{\n";
        out << "  \"tool\": \"Dump Diver\",\n  \"version\": \"" << DD_VERSION_STRING << "\",\n";
        out << "  \"game\": " << Q(GameTitle(s.game)) << ",\n";
        out << "  \"runtime\": " << Q(VersionText(s.runtimeVersion)) << ",\n";
        out << "  \"captured\": " << Q(s.timeText) << ",\n";
        out << "  \"reason\": " << Q(ReasonText(s.reason)) << ",\n";
        out << "  \"heartbeat_age_seconds\": " << s.heartbeatAgeSeconds << ",\n";
        out << "  \"loading_screen_seconds\": " << s.loadingScreenSeconds << ",\n";
        out << "  \"recovered\": " << (s.recovered ? "true" : "false") << ",\n";
        out << "  \"video_memory\": [";
        for (std::size_t i = 0; i < s.videoMemory.size(); ++i) {
            const VideoMemory& m = s.videoMemory[i];
            out << (i ? "," : "") << "\n    {\"adapter\": " << Q(m.adapter) << ", \"dedicated_total\": " << m.dedicatedTotal
                << ", \"dedicated_used\": " << m.dedicatedUsed << ", \"game_dedicated\": " << m.gameDedicated
                << ", \"game_shared\": " << m.gameShared << "}";
        }
        out << (s.videoMemory.empty() ? "],\n" : "\n  ],\n");
        out << "  \"job_lists\": [";
        for (std::size_t i = 0; i < s.jobLists.size(); ++i) {
            const JobListWait& j = s.jobLists[i];
            out << (i ? "," : "") << "\n    {\"thread\": " << j.threadId << ", \"jobs\": " << j.count << ", \"handed_out\": " << j.handedOut
                << ", \"unfinished\": " << j.pending << ", \"unchanged\": " << (j.confirmed ? "true" : "false") << ", \"not_handed_out\": [";
            for (std::size_t k = 0; k < j.notHandedOut.size(); ++k) {
                const JobEntry& e = j.notHandedOut[k];
                const auto      sym = s.symbols.find(e.function);
                out << (k ? ", " : "") << "{\"code\": " << Q(sym != s.symbols.end() ? sym->second : std::wstring()) << ", \"form\": "
                    << (e.form >= 0 ? static_cast<long long>(s.forms[static_cast<std::size_t>(e.form)].formId) : -1) << "}";
            }
            out << "]}";
        }
        out << (s.jobLists.empty() ? "],\n" : "\n  ],\n");
        if (s.reason == CaptureReason::kCrash || s.reason == CaptureReason::kGameEnded) {
            const CrashInfo& c = s.crash;
            out << "  \"crash\": {\"source\": " << c.source << ", \"thread\": " << c.threadId << ", \"code\": " << Q(Hex(c.code))
                << ", \"address\": " << Q(Hex(c.address)) << ", \"where\": " << Q(Sym(s, c.address)) << ", \"parameters\": [";
            for (std::size_t k = 0; k < c.parameters.size(); ++k)
                out << (k ? ", " : "") << Q(Hex(c.parameters[k]));
            out << "], \"crash_watch\": " << c.crashWatch << ", \"error_mode\": " << c.errorMode << ", \"dump_skipped\": "
                << (c.dumpSkipped ? "true" : "false") << ", \"dump_owner\": " << Q(c.dumpOwner) << ", \"exit_code\": " << Q(Hex(c.exitCode))
                << ", \"event_found\": " << (c.eventFound ? "true" : "false") << ", \"fault_module\": " << Q(c.faultModule)
                << ", \"fault_module_version\": " << Q(c.faultModuleVersion) << ", \"fault_offset\": " << Q(Hex(c.faultOffset))
                << ", \"event_code\": " << Q(Hex(c.eventCode)) << ", \"local_dump\": " << Q(c.localDump) << ", \"registers\": [";
            for (std::size_t k = 0; k < c.registers.size(); ++k) {
                const RegisterValue& r = c.registers[k];
                out << (k ? ", " : "") << "{\"name\": " << Q(r.name) << ", \"value\": " << Q(Hex(r.value)) << ", \"points_at\": "
                    << Q(RegisterText(s, r)) << ", \"class\": " << Q(r.className) << ", \"object\": " << Q(r.objectName) << "}";
            }
            out << "], \"stack_objects\": [";
            for (std::size_t k = 0; k < c.stackObjects.size(); ++k) {
                const StackObject& o = c.stackObjects[k];
                out << (k ? ", " : "") << "{\"offset\": " << o.offset << ", \"address\": " << Q(Hex(o.address)) << ", \"class\": "
                    << Q(o.className) << ", \"object\": " << Q(o.objectName) << "}";
            }
            out << "]},\n";
        }
        out << "  \"lock_waits\": [";
        for (std::size_t i = 0; i < s.lockWaits.size(); ++i) {
            const LockWait& w = s.lockWaits[i];
            out << (i ? "," : "") << "\n    {\"thread\": " << w.threadId << ", \"lock\": " << Q(Hex(w.lockAddress)) << ", \"for_write\": "
                << (w.forWrite ? "true" : "false") << ", \"share\": " << w.share << ", \"readable\": " << (w.readable ? "true" : "false")
                << ", \"valid\": " << (w.valid ? "true" : "false") << ", \"raw\": " << Q(Hex(w.raw));
            if (!w.valid && (w.objectAddress || w.scannedBytes || !w.references.empty())) {
                out << ", \"object\": " << Q(Hex(w.objectAddress)) << ", \"object_class\": " << Q(w.objectType)
                    << ", \"former_class\": " << Q(w.formerType) << ", \"former_votes\": " << w.formerTypeVotes
                    << ", \"module_references\": " << w.moduleReferences << ", \"heap_references\": " << w.heapReferences
                    << ", \"stack_references\": " << w.stackReferences << ", \"searched_mb\": " << (w.scannedBytes >> 20)
                    << ", \"search_ms\": " << w.scanMilliseconds << ", \"search_complete\": " << (w.scanComplete ? "true" : "false")
                    << ", \"references\": [";
                for (std::size_t k = 0; k < w.references.size(); ++k) {
                    const LockReference& r = w.references[k];
                    const char* place = r.place == RefPlace::kModule ? "module" : r.place == RefPlace::kStack ? "stack" : "heap";
                    out << (k ? ", " : "") << "{\"at\": " << Q(Hex(r.address)) << ", \"points_to\": " << Q(Hex(r.target))
                        << ", \"place\": " << Q(Wide(place));
                    if (r.place == RefPlace::kStack)
                        out << ", \"thread\": " << r.threadId;
                    if (r.place == RefPlace::kModule)
                        out << ", \"module\": " << Q(r.module) << ", \"offset\": " << Q(Hex(r.moduleOffset)) << ", \"how\": " << Q(r.how);
                    if (!r.heldAmong.empty())
                        out << ", \"among\": " << Q(r.heldAmong) << ", \"among_count\": " << r.heldAmongCount;
                    out << "}";
                }
                out << "]";
            }
            out << "}";
        }
        out << (s.lockWaits.empty() ? "],\n" : "\n  ],\n");
        out << "  \"verdict\": {\n";
        out << "    \"kind\": " << Q(v.kind) << ",\n";
        out << "    \"title\": " << Q(v.title) << ",\n";
        out << "    \"summary\": " << Q(v.summary) << ",\n";
        out << "    \"confidence\": " << Q(ConfidenceName(v.confidence)) << ",\n";
        out << "    \"suspects\": [";
        for (std::size_t i = 0; i < v.suspects.size(); ++i) {
            const auto&   suspect = v.suspects[i];
            const Module& m = s.modules[static_cast<std::size_t>(suspect.module)];
            out << (i ? "," : "") << "\n      {\"module\": " << Q(m.name) << ", \"mod\": " << Q(m.modName)
                << ", \"path\": " << Q(m.realPath) << ", \"confidence\": " << Q(ConfidenceName(suspect.confidence))
                << ", \"reasons\": [";
            for (std::size_t r = 0; r < suspect.reasons.size(); ++r)
                out << (r ? ", " : "") << Q(suspect.reasons[r]);
            out << "]}";
        }
        out << "\n    ],\n    \"records\": [";
        auto formJson = [&](int index) {
            std::ostringstream f;
            if (index < 0) {
                f << "null";
                return f.str();
            }
            const FormInfo& form = s.forms[static_cast<std::size_t>(index)];
            f << "{\"class\": " << Q(form.className) << ", \"form_id\": " << Q(Format(L"%08X", form.formId)) << ", \"plugins\": [";
            for (std::size_t i = 0; i < form.files.size(); ++i)
                f << (i ? ", " : "") << Q(form.files[i]);
            f << "]}";
            return f.str();
        };
        for (std::size_t i = 0; i < v.records.size(); ++i) {
            const RecordLead& lead = v.records[i];
            const FormInfo&   form = s.forms[static_cast<std::size_t>(lead.form)];
            out << (i ? "," : "") << "\n      {\"record\": " << formJson(lead.form) << ", \"base\": " << formJson(form.baseForm)
                << ", \"cell\": " << formJson(form.cell) << ", \"confidence\": " << Q(ConfidenceName(lead.confidence))
                << ", \"thread\": " << lead.threadId << ", \"why\": " << Q(lead.why) << "}";
        }
        out << "\n    ],\n    \"evidence\": [";
        for (std::size_t i = 0; i < v.evidence.size(); ++i)
            out << (i ? "," : "") << "\n      " << Q(v.evidence[i]);
        out << "\n    ],\n    \"path\": [";
        for (std::size_t i = 0; i < v.path.size(); ++i)
            out << (i ? ", " : "") << v.path[i];
        out << "]\n  },\n";
        out << "  \"main_thread\": " << s.mainThreadId << ",\n";
        out << "  \"threads\": [";
        for (std::size_t i = 0; i < v.threads.size(); ++i) {
            const auto& ts = v.threads[i];
            out << (i ? "," : "") << "\n    {\"tid\": " << ts.tid << ", \"cpu_percent\": " << ts.cpuPercent
                << ", \"running\": " << (ts.running ? "true" : "false") << ", \"polling\": " << (ts.polling ? "true" : "false")
                << ", \"waiting_share\": " << ts.waitingShare << ", \"wait\": " << Q(ts.waitFunction)
                << ", \"mostly_in\": " << Q(ts.attributed >= 0 ? s.modules[static_cast<std::size_t>(ts.attributed)].name : L"")
                << ", \"started_by\": " << Q(ts.startModule >= 0 ? s.modules[static_cast<std::size_t>(ts.startModule)].name : L"")
                << ", \"stack\": [";
            for (std::size_t f = 0; f < ts.stack.size() && f < 32; ++f)
                out << (f ? ", " : "") << Q(Sym(s, ts.stack[f]));
            out << "]}";
        }
        out << "\n  ],\n  \"recent_exceptions\": [";
        for (std::size_t i = 0; i < s.recentExceptions.size(); ++i) {
            const auto& e = s.recentExceptions[i];
            out << (i ? "," : "") << "\n    {\"seconds_before\": " << s.Seconds(e.qpc, s.captureQpc)
                << ", \"thread\": " << e.threadId << ", \"code\": " << Q(Hex(e.code))
                << ", \"address\": " << Q(Hex(e.address)) << ", \"where\": " << Q(Sym(s, e.address)) << "}";
        }
        out << (s.recentExceptions.empty() ? "],\n  \"modules\": [" : "\n  ],\n  \"modules\": [");
        for (std::size_t i = 0; i < s.modules.size(); ++i) {
            const auto& m = s.modules[i];
            out << (i ? "," : "") << "\n    {\"name\": " << Q(m.name) << ", \"kind\": \"" << KindName(m.kind)
                << "\", \"mod\": " << Q(m.modName) << ", \"version\": " << Q(m.version) << ", \"path\": " << Q(m.realPath);
            if (!m.pdbId.empty())
                out << ", \"pdb\": " << Q(m.pdbId);
            if (!m.sha256.empty())
                out << ", \"sha256\": " << Q(m.sha256);
            out << "}";
        }
        out << "\n  ]\n}\n";
        return out.str();
    }

    std::wstring WriteReports(const Snapshot& snapshot, const Verdict& verdict, const fs::path& stem)
    {
        const std::wstring text = ReportText(snapshot, verdict);
        const std::string  json = ReportJson(snapshot, verdict);

        fs::path txt = stem;
        txt += L".txt";
        if (FILE* f = _wfsopen(txt.c_str(), L"wb", _SH_DENYWR)) {
            const std::string utf8 = Utf8(text);
            fwrite("\xEF\xBB\xBF", 1, 3, f);
            fwrite(utf8.data(), 1, utf8.size(), f);
            fclose(f);
        }
        fs::path js = stem;
        js += L".json";
        if (FILE* f = _wfsopen(js.c_str(), L"wb", _SH_DENYWR)) {
            fwrite(json.data(), 1, json.size(), f);
            fclose(f);
        }

        std::wstring line = verdict.title + L" [" + ConfidenceName(verdict.confidence) + L"]";
        if (!verdict.suspects.empty())
            line += L": " + ModuleLabel(snapshot, verdict.suspects.front().module);
        return line;
    }
}
