// xex_string_xrefs — static, read-only xref finder for Xbox 360 XEX images.
//
// Reuses the project's own loader (Image::ParseImage) and PowerPC Big-Endian
// disassembler (ppc::Disassemble / ppc::gBigEndianDisassembler) from
// third_party/XenonRecomp/XenonUtils. No external dependencies.
//
// What it does
//   1. loads default.xex through Image::ParseImage;
//   2. locates target strings in the data sections (exact + tail-merged suffix);
//   3. finds pointer slots in data that hold those string addresses;
//   4. sweeps .text function by function (ranges from .pdata) with a
//      conservative per-register constant tracker (lis/addis, addi, ori/oris,
//      mr, lwz from .rdata, D-form loads/stores) and records every place where
//      a string / pointer-slot / pointer-table address is materialised;
//   5. classifies each reference as CONFIRMED / PROBABLE / INCONCLUSIVE;
//   6. writes xrefs_possession.txt and xrefs_possession.json.
//
// Extra modes (for manual follow-up analysis):
//   --dump 0xADDR [N]     annotated disassembly of the function at ADDR (or N instrs)
//   --refs 0xLO 0xHI      every constant/access that lands in [LO,HI)
//   --callers 0xADDR      direct callers (bl) of a function, with argument setup
//
// Nothing here touches the runtime, JNI, Kotlin, XInput or the controller mapping.

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#include <disasm.h>
#include <image.h>

namespace
{

// ---------------------------------------------------------------- utilities

inline bool isPr(uint8_t c) { return (c >= 0x20 && c < 0x7F) || c == '\t' || c == '\n' || c == '\r'; }

inline uint32_t be32(const uint8_t* p)
{
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

std::string hex8(uint32_t v)
{
    char b[16];
    snprintf(b, sizeof b, "0x%08X", v);
    return b;
}

std::string jesc(const std::string& s)
{
    std::string o = "\"";
    for (unsigned char c : s)
    {
        switch (c)
        {
        case '"': o += "\""; break;
        case '\\': o += "\\"; break;
        case '\n': o += "\n"; break;
        case '\t': o += "\\t"; break;
        default:
            if (c < 0x20 || c > 0x7E)
            {
                char b[8];
                snprintf(b, sizeof b, "\\u%04x", c);
                o += b;
            }
            else
                o += char(c);
        }
    }
    return o + "\"";
}

struct Mem
{
    const Image* img{};

    const Section* find(uint32_t va) const
    {
        for (const auto& s : img->sections)
            if (va >= s.base && va < s.base + s.size)
                return &s;
        return nullptr;
    }
    const uint8_t* ptr(uint32_t va, uint32_t need = 4) const
    {
        const Section* s = find(va);
        if (!s || uint64_t(va) + need > uint64_t(s->base) + s->size)
            return nullptr;
        return s->data + (va - s->base);
    }
    bool r32(uint32_t va, uint32_t& v) const
    {
        const uint8_t* p = ptr(va, 4);
        if (!p)
            return false;
        v = be32(p);
        return true;
    }
    // Printable NUL-terminated string starting exactly at va (len >= minLen).
    bool cstr(uint32_t va, std::string& out, size_t minLen = 2, size_t maxLen = 200) const
    {
        const Section* s = find(va);
        if (!s)
            return false;
        const uint8_t* p = s->data + (va - s->base);
        const uint8_t* e = s->data + s->size;
        size_t n = 0;
        while (p + n < e && n < maxLen && isPr(p[n]))
            ++n;
        if (n < minLen || p + n >= e || p[n] != 0)
            return false;
        out.assign(reinterpret_cast<const char*>(p), n);
        return true;
    }
};

std::string dis(const Mem& m, uint32_t va)
{
    const uint8_t* p = m.ptr(va, 4);
    if (!p)
        return "<unmapped>";
    ppc_insn in{};
    ppc::Disassemble(p, va, in);
    std::string s = in.opcode ? in.opcode->name : "?";
    if (in.op_str[0])
    {
        s += ' ';
        s += in.op_str;
    }
    // Some builds print the mnemonic inside op_str as well; keep output compact.
    return s;
}

// ------------------------------------------------------------- data model

struct StrTarget
{
    std::string name;
    bool primary;
    uint32_t expected; // address given by the analyst (0 = none)
};

struct StrOcc
{
    int tgt;
    uint32_t addr;
    bool suffix;          // tail of a longer string (compiler tail-merge)
    bool prefix = false;  // start of a longer printf-style format string (name followed by a space)
    std::string section;
    std::string fullStr;  // full string that contains it
    bool matchesExpected;
};

struct Slot // aligned 32-bit word in data that equals a string address
{
    uint32_t addr;
    int occ;
    std::string section;
    bool readOnly;
    int table = -1;
};

struct Table // run of struct entries (stride bytes) whose first word points to a string
{
    uint32_t start;
    uint32_t stride;
    uint32_t count;
    uint32_t end() const { return start + stride * count; }
};

struct Seg
{
    uint32_t start, end;
    bool pdata;
};

enum Kind
{
    K_StringStart,
    K_StringSuffix,
    K_StringInterior,
    K_SlotAddr,
    K_SlotLoad,
    K_SlotStore,
    K_TableBase,
    K_TableInside,
    K_StringByteAccess
};
const char* kindName[] = {"string_start",   "string_suffix_tail", "string_interior", "slot_address_taken", "slot_load",
                          "slot_store",     "table_base",         "table_inside",    "string_byte_access"};

enum Conf
{
    C_Confirmed,
    C_Probable,
    C_Inconclusive
};
const char* confName[] = {"CONFIRMADO", "PROVAVEL", "INCONCLUSIVO"};
const char* confNameEn[] = {"confirmed", "probable", "inconclusive"};

struct CallEv
{
    uint32_t site;
    uint32_t callee; // 0 = indirect
    int argReg;
    uint32_t calleeCallers;
};

struct Hit
{
    uint32_t site;   // instruction that completes the address / performs the access
    uint32_t origin; // first instruction of the lis/addis chain
    uint32_t value;  // address that was materialised / effective address
    int occ = -1;
    int slot = -1;
    int table = -1;
    Kind kind;
    Conf conf;
    std::string pattern;
    int reg = -1;
    uint32_t fStart = 0, fEnd = 0;
    bool fPdata = false;
    bool crossed = false;
    int dist = 0;
    std::string note;
    std::vector<CallEv> calls;
};

// ------------------------------------------------------ register tracker

struct RegState
{
    bool valid = false;
    uint32_t val = 0;
    uint32_t origin = 0;
    bool crossed = false;
    char hiOp = 0; // 'L' lis, 'A' addis(base reg), 'I' li, 'w' loaded from .rdata
    char loOp = 0; // 'a' addi, 'o' ori, 'O' oris, 'w' lwz-from-rdata, 'x' several
    int hit = -1;
};

struct Ev
{
    uint32_t pc = 0, w = 0;
    bool label = false;
    bool constProduced = false;
    int reg = -1;
    uint32_t val = 0;
    RegState st;
    bool isLi = false;
    bool loadedFromRdata = false;
    uint32_t loadEa = 0;
    bool mem = false, store = false;
    uint32_t ea = 0;
    int size = 0;
    int baseReg = -1;
    RegState base;
    bool isCall = false, indirectCall = false;
    uint32_t callee = 0;
    bool addisUnknownBase = false;
};

struct Tracker
{
    RegState r[32];
    const std::set<uint32_t>* labels = nullptr;
    const Mem* mem = nullptr;
    uint32_t rdataLo = 0, rdataHi = 0;

    void clearAll()
    {
        for (auto& s : r)
            s = RegState();
    }
    void clearVolatile()
    {
        r[0] = RegState();
        for (int i = 3; i <= 12; i++)
            r[i] = RegState();
    }
    void kill(int x) { r[x] = RegState(); }

    void invalidateDest(uint32_t w)
    {
        uint32_t op = w >> 26;
        int rt = (w >> 21) & 31, ra = (w >> 16) & 31;
        switch (op)
        {
        case 7: case 8: case 12: case 13:
        case 32: case 34: case 40: case 42:
            kill(rt);
            break;
        case 33: case 35: case 41: case 43:
            kill(rt);
            kill(ra);
            break;
        case 37: case 39: case 45: case 49: case 51: case 53: case 55:
            kill(ra);
            break;
        case 46:
            for (int x = rt; x < 32; x++)
                kill(x);
            break;
        case 20: case 21: case 23: case 24: case 25: case 26: case 27: case 28: case 29: case 30:
            kill(ra);
            break;
        case 58:
            kill(rt);
            if ((w & 3) == 1)
                kill(ra);
            break;
        case 62:
            if ((w & 3) == 1)
                kill(ra);
            break;
        case 36: case 38: case 44: case 47: case 48: case 50: case 52: case 54:
        case 59: case 63: case 4: case 10: case 11: case 2: case 3:
            break;
        case 31:
        {
            uint32_t xo = (w >> 1) & 0x3FF;
            switch (xo)
            {
            case 0: case 32: case 4: case 68: case 54: case 86: case 246: case 278: case 982: case 1014:
            case 598: case 854: case 150: case 214: case 149: case 151: case 215: case 407: case 663:
            case 727: case 983: case 231: case 487: case 135: case 167: case 199: case 647: case 711:
            case 467: case 144: case 146: case 512:
                break;
            case 183: case 247: case 439: case 181: case 695: case 759:
                kill(ra);
                break;
            default:
                kill(rt);
                kill(ra);
            }
            break;
        }
        default:
            kill(rt);
            kill(ra);
        }
    }

    Ev step(uint32_t pc, uint32_t w)
    {
        Ev e;
        e.pc = pc;
        e.w = w;
        if (labels && labels->count(pc))
        {
            e.label = true;
            for (auto& s : r)
                if (s.valid)
                    s.crossed = true;
        }
        const uint32_t op = w >> 26;
        const int rt = (w >> 21) & 31, ra = (w >> 16) & 31, rb = (w >> 11) & 31;
        const int32_t imm = int16_t(w & 0xFFFF);

        auto setConst = [&](int reg, uint32_t val, char hi, char lo, uint32_t origin, bool crossed)
        {
            RegState s;
            s.valid = true;
            s.val = val;
            s.origin = origin;
            s.crossed = crossed;
            s.hiOp = hi;
            s.loOp = lo;
            r[reg] = s;
            e.constProduced = true;
            e.reg = reg;
            e.val = val;
            e.st = s;
        };

        switch (op)
        {
        case 15: // addis / lis
            if (ra == 0)
                setConst(rt, uint32_t(imm) << 16, 'L', 0, pc, false);
            else if (r[ra].valid)
            {
                RegState b = r[ra];
                setConst(rt, b.val + (uint32_t(imm) << 16), 'A', 0, b.origin, b.crossed);
            }
            else
            {
                kill(rt);
                e.addisUnknownBase = true;
            }
            break;
        case 14: // addi / li
            if (ra == 0)
            {
                setConst(rt, uint32_t(imm), 'I', 0, pc, false);
                e.isLi = true;
            }
            else if (r[ra].valid)
            {
                RegState b = r[ra];
                setConst(rt, b.val + uint32_t(imm), b.hiOp, b.loOp ? 'x' : 'a', b.origin, b.crossed);
            }
            else
                kill(rt);
            break;
        case 24: // ori
            if (w == 0x60000000)
                break;
            if (r[rt].valid)
            {
                RegState b = r[rt];
                setConst(ra, b.val | (w & 0xFFFF), b.hiOp, b.loOp ? 'x' : 'o', b.origin, b.crossed);
            }
            else
                kill(ra);
            break;
        case 25: // oris
            if (r[rt].valid)
            {
                RegState b = r[rt];
                setConst(ra, b.val | ((w & 0xFFFF) << 16), b.hiOp, b.loOp ? 'x' : 'O', b.origin, b.crossed);
            }
            else
                kill(ra);
            break;
        case 31:
            if (((w >> 1) & 0x3FF) == 444) // or / mr
            {
                if (rt == rb && r[rt].valid)
                    r[ra] = r[rt];
                else
                    kill(ra);
            }
            else
                invalidateDest(w);
            break;
        case 32: case 34: case 40: case 42: case 36: case 38: case 44:
        case 33: case 35: case 41: case 43: case 37: case 39: case 45:
        case 48: case 49: case 50: case 51: case 52: case 53: case 54: case 55:
        case 58: case 62:
        {
            bool isStore = (op == 36 || op == 38 || op == 44 || op == 37 || op == 39 || op == 45 || op == 52 ||
                            op == 53 || op == 54 || op == 55 || op == 62);
            int size = 4;
            if (op == 34 || op == 38 || op == 35 || op == 39)
                size = 1;
            else if (op == 40 || op == 42 || op == 44 || op == 41 || op == 43 || op == 45)
                size = 2;
            else if (op == 50 || op == 51 || op == 54 || op == 55 || op == 58 || op == 62)
                size = 8;
            int32_t d = (op == 58 || op == 62) ? int32_t(int16_t(w & 0xFFFC)) : imm;
            if (ra != 0 && r[ra].valid)
            {
                e.mem = true;
                e.store = isStore;
                e.size = size;
                e.baseReg = ra;
                e.base = r[ra];
                e.ea = r[ra].val + uint32_t(d);
                uint32_t v;
                if (op == 32 && e.ea >= rdataLo && e.ea + 4 <= rdataHi && mem->r32(e.ea, v))
                {
                    // static, read-only data: the loaded value is known
                    RegState b = r[ra];
                    setConst(rt, v, b.hiOp, 'w', b.origin, b.crossed);
                    e.loadedFromRdata = true;
                    e.loadEa = e.ea;
                    break;
                }
            }
            invalidateDest(w);
            break;
        }
        case 18: // b / bl
        {
            bool lk = w & 1, aa = w & 2;
            uint32_t tgt = aa ? 0 : pc + uint32_t(int32_t((w & 0x03FFFFFC) << 6) >> 6);
            if (lk)
            {
                e.isCall = true;
                e.callee = tgt;
                clearVolatile();
            }
            else
                clearAll();
            break;
        }
        case 16: // bc
            if (w & 1)
            {
                e.isCall = true;
                e.indirectCall = true;
                clearVolatile();
            }
            break;
        case 19:
        {
            uint32_t xo = (w >> 1) & 0x3FF;
            int bo = (w >> 21) & 31;
            if (xo == 16 || xo == 528)
            {
                bool always = (bo & 0x14) == 0x14;
                if (w & 1)
                {
                    e.isCall = true;
                    e.indirectCall = true;
                    clearVolatile();
                }
                else if (always)
                    clearAll();
            }
            break;
        }
        case 17:
            clearVolatile();
            break;
        default:
            invalidateDest(w);
        }
        return e;
    }
};

// ------------------------------------------------------------------ main

struct Ctx
{
    Image image;
    Mem mem;
    const Section *text = nullptr, *rdata = nullptr, *data = nullptr, *pdata = nullptr;
    std::vector<Seg> segs;

    const Seg* segOf(uint32_t a) const
    {
        auto it = std::upper_bound(segs.begin(), segs.end(), a, [](uint32_t v, const Seg& s) { return v < s.start; });
        if (it == segs.begin())
            return nullptr;
        --it;
        return (a >= it->start && a < it->end) ? &*it : nullptr;
    }
};

std::vector<uint8_t> loadFile(const char* path)
{
    std::ifstream f(path, std::ios::binary);
    if (!f)
        return {};
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

std::set<uint32_t> labelsFor(const Ctx& c, const Seg& s)
{
    std::set<uint32_t> L;
    const uint8_t* p = c.mem.ptr(s.start, s.end - s.start);
    if (!p)
        return L;
    for (uint32_t a = s.start; a < s.end; a += 4)
    {
        uint32_t w = be32(p + (a - s.start));
        uint32_t op = w >> 26;
        if (op == 18 && !(w & 2))
        {
            uint32_t t = a + uint32_t(int32_t((w & 0x03FFFFFC) << 6) >> 6);
            if (t >= s.start && t < s.end)
                L.insert(t);
        }
        else if (op == 16 && !(w & 2))
        {
            uint32_t t = a + uint32_t(int32_t(int16_t(w & 0xFFFC)));
            if (t >= s.start && t < s.end)
                L.insert(t);
        }
    }
    return L;
}

void buildSegs(Ctx& c, size_t& pdataEntries, size_t& pdataValid)
{
    uint32_t tb = c.text->base, te = c.text->base + c.text->size;
    struct F { uint32_t b, e; };
    std::vector<F> fs;
    pdataEntries = pdataValid = 0;
    if (c.pdata)
    {
        pdataEntries = c.pdata->size / 8;
        for (size_t i = 0; i < pdataEntries; i++)
        {
            uint32_t b = be32(c.pdata->data + i * 8);
            uint32_t w2 = be32(c.pdata->data + i * 8 + 4);
            uint32_t len = ((w2 >> 8) & 0x3FFFFF) * 4;
            if (b >= tb && len && b + len <= te && (b & 3) == 0)
            {
                fs.push_back({b, b + len});
                pdataValid++;
            }
        }
    }
    std::sort(fs.begin(), fs.end(), [](const F& a, const F& b) { return a.b < b.b; });
    uint32_t cur = tb;
    for (auto& f : fs)
    {
        if (f.b < cur)
            continue;
        if (f.b > cur)
            c.segs.push_back({cur, f.b, false});
        c.segs.push_back({f.b, f.e, true});
        cur = f.e;
    }
    if (cur < te)
        c.segs.push_back({cur, te, false});
}

} // namespace

// ---------------------------------------------------------------- program

int main(int argc, char** argv)
{
    if (argc < 3)
    {
        fprintf(stderr,
                "usage: %s <default.xex> <out_dir> [--dump 0xADDR [N]] [--refs 0xLO 0xHI] [--callers 0xADDR]\n",
                argv[0]);
        return 2;
    }
    const std::string outDir = argv[2];
    std::string mode;
    uint32_t mA = 0, mB = 0, mN = 0, mStride = 0, mCount = 0, mImm = 0;
    for (int i = 3; i < argc; i++)
    {
        std::string a = argv[i];
        if (a == "--dump" && i + 1 < argc)
        {
            mode = "dump";
            mA = strtoul(argv[++i], nullptr, 0);
            if (i + 1 < argc && argv[i + 1][0] != '-')
                mN = strtoul(argv[++i], nullptr, 0);
        }
        else if (a == "--refs" && i + 2 < argc)
        {
            mode = "refs";
            mA = strtoul(argv[++i], nullptr, 0);
            mB = strtoul(argv[++i], nullptr, 0);
        }
        else if (a == "--ptrrefs" && i + 1 < argc)
        {
            mode = "ptrrefs";
            mA = strtoul(argv[++i], nullptr, 0);
        }
        else if (a == "--callers" && i + 1 < argc)
        {
            mode = "callers";
            mA = strtoul(argv[++i], nullptr, 0);
        }
        else if (a == "--table" && i + 3 < argc)
        {
            mode = "table";
            mA = strtoul(argv[++i], nullptr, 0);
            mStride = strtoul(argv[++i], nullptr, 0);
            mCount = strtoul(argv[++i], nullptr, 0);
        }
        else if (a == "--imm" && i + 1 < argc)
        {
            mode = "imm";
            mImm = strtoul(argv[++i], nullptr, 0);
        }
    }

    auto file = loadFile(argv[1]);
    if (file.empty())
    {
        fprintf(stderr, "cannot read %s\n", argv[1]);
        return 1;
    }

    Ctx c;
    c.image = Image::ParseImage(file.data(), file.size());
    if (!c.image.data)
    {
        fprintf(stderr, "Image::ParseImage failed (XEX not loaded)\n");
        return 1;
    }
    c.mem.img = &c.image;
    c.text = c.image.Find(".text");
    c.rdata = c.image.Find(".rdata");
    c.data = c.image.Find(".data");
    c.pdata = c.image.Find(".pdata");
    if (!c.text || !c.rdata)
    {
        fprintf(stderr, ".text/.rdata not found\n");
        return 1;
    }

    size_t pdEntries = 0, pdValid = 0;
    buildSegs(c, pdEntries, pdValid);

    const uint32_t tb = c.text->base, te = c.text->base + c.text->size;
    const uint32_t rdLo = c.rdata->base, rdHi = c.rdata->base + c.rdata->size;
    const uint32_t IMG_LO = uint32_t(c.image.base), IMG_HI = uint32_t(c.image.base) + c.image.size;

    fprintf(stderr, "image base=%s size=%u entry=%s sections=%zu pdata=%zu/%zu valid\n", hex8(IMG_LO).c_str(), c.image.size,
            hex8(uint32_t(c.image.entry_point)).c_str(), c.image.sections.size(), pdValid, pdEntries);

    // ------------------------------------------------------------ call counts
    std::unordered_map<uint32_t, uint32_t> calleeCount;
    {
        const uint8_t* p = c.text->data;
        for (uint32_t a = tb; a < te; a += 4)
        {
            uint32_t w = be32(p + (a - tb));
            if ((w >> 26) == 18 && (w & 1) && !(w & 2))
                calleeCount[a + uint32_t(int32_t((w & 0x03FFFFFC) << 6) >> 6)]++;
        }
    }
    auto callers = [&](uint32_t f) -> uint32_t
    {
        auto it = calleeCount.find(f);
        return it == calleeCount.end() ? 0 : it->second;
    };

    // ---------------------------------------------------------------- modes
    auto annotateConst = [&](uint32_t v) -> std::string
    {
        std::string s;
        if (v >= IMG_LO && v < IMG_HI && c.mem.cstr(v, s, 3))
            return "  ; " + hex8(v) + " \"" + (s.size() > 70 ? s.substr(0, 70) + "..." : s) + "\"";
        if (v >= IMG_LO && v < IMG_HI)
            return "  ; " + hex8(v);
        return "";
    };

    if (mode == "dump")
    {
        const Seg* s = c.segOf(mA);
        uint32_t from = mA, to;
        if (mN)
            to = mA + mN * 4;
        else
            to = s ? s->end : mA + 0x200;
        if (s && s->start != mA)
            fprintf(stdout, "; NOTE: %s is inside function [%s,%s)\n", hex8(mA).c_str(), hex8(s->start).c_str(), hex8(s->end).c_str());
        std::set<uint32_t> L;
        if (s)
            L = labelsFor(c, *s);
        Tracker t;
        t.mem = &c.mem;
        t.labels = &L;
        t.rdataLo = rdLo;
        t.rdataHi = rdHi;
        uint32_t startA = (s && s->start < from) ? s->start : from; // warm up tracker from function start
        for (uint32_t a = startA; a < to; a += 4)
        {
            uint32_t w = be32(c.mem.ptr(a));
            Ev e = t.step(a, w);
            if (a < from)
                continue;
            std::string line = dis(c.mem, a);
            std::string note;
            if (e.constProduced && !e.isLi)
                note = annotateConst(e.val);
            if (e.mem && !e.constProduced)
                note = "  ; ea=" + hex8(e.ea) + (e.store ? " (store)" : " (load)") + annotateConst(e.ea).substr(0, 0);
            if (e.mem && e.constProduced)
                note += "  ; load [" + hex8(e.ea) + "]";
            if (e.isCall && !e.indirectCall)
                note = "  ; call sub_" + hex8(e.callee).substr(2) + " (" + std::to_string(callers(e.callee)) + " callers)";
            printf("%s%s  %08X  %-34s%s\n", e.label ? "L" : " ", hex8(a).c_str(), w, line.c_str(), note.c_str());
        }
        return 0;
    }
    if (mode == "callers")
    {
        for (uint32_t a = tb; a < te; a += 4)
        {
            uint32_t w = be32(c.text->data + (a - tb));
            if ((w >> 26) == 18 && (w & 1) && !(w & 2) && a + uint32_t(int32_t((w & 0x03FFFFFC) << 6) >> 6) == mA)
            {
                const Seg* s = c.segOf(a);
                printf("caller %s in sub_%s\n", hex8(a).c_str(), s ? hex8(s->start).substr(2).c_str() : "?");
                for (uint32_t b = a - 40; b <= a + 4; b += 4)
                    printf("   %s%s  %s\n", b == a ? ">" : " ", hex8(b).c_str(), dis(c.mem, b).c_str());
            }
        }
        return 0;
    }
    if (mode == "imm")
    {
        const uint32_t dFormOps[] = {7, 8, 10, 11, 12, 13, 14, 15, 24, 25, 28, 29,
                                     32, 33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45,
                                     48, 49, 50, 51, 52, 53, 54, 55, 58, 62};
        for (const Seg& s : c.segs)
        {
            const uint8_t* p = c.mem.ptr(s.start, s.end - s.start);
            for (uint32_t a = s.start; a < s.end; a += 4)
            {
                const uint32_t w = be32(p + (a - s.start));
                const uint32_t op = w >> 26;
                if ((w & 0xFFFF) != (mImm & 0xFFFF) ||
                    std::find(std::begin(dFormOps), std::end(dFormOps), op) == std::end(dFormOps))
                    continue;
                printf("sub_%s  %s  %08X  %s\n", hex8(s.start).substr(2).c_str(),
                       hex8(a).c_str(), w, dis(c.mem, a).c_str());
            }
        }
        return 0;
    }

    if (mode == "table")
    {
        if (!mStride || !mCount || mCount > 10000)
        {
            fprintf(stderr, "invalid table stride/count\n");
            return 2;
        }
        for (uint32_t i = 0; i < mCount; ++i)
        {
            const uint32_t entry = mA + i * mStride;
            printf("[%03u] %s", i, hex8(entry).c_str());
            bool mapped = false;
            for (uint32_t off = 0; off + 4 <= mStride; off += 4)
            {
                uint32_t value = 0;
                if (!c.mem.r32(entry + off, value))
                    continue;
                mapped = true;
                printf("  w%u=%s", off / 4, hex8(value).c_str());
                std::string name;
                if (c.mem.cstr(value, name, 2))
                    printf("(\"%s\")", name.c_str());
                if (value >= c.text->base && value < c.text->base + c.text->size)
                    printf("[code]");
            }
            if (!mapped)
                printf("  <unmapped>");
            printf("\n");
        }
        return 0;
    }

    if (mode == "ptrrefs")
    {
        const uint32_t target = mA;
        size_t hits = 0;
        for (const auto& s : c.image.sections)
        {
            if ((s.name != ".rdata" && s.name != ".data") || !s.data)
                continue;
            for (uint32_t off = 0; off + 4 <= s.size; off += 4)
            {
                if (be32(s.data + off) == target)
                {
                    printf("%s  section=%s  -> %s\\n",
                           hex8(static_cast<uint32_t>(s.base + off)).c_str(), s.name.c_str(), hex8(target).c_str());
                    ++hits;
                }
            }
        }
        printf("total pointer hits: %zu\\n", hits);
        return 0;
    }

    if (mode == "refs")
    {
        std::map<uint32_t, std::vector<std::string>> byFunc;
        for (const Seg& s : c.segs)
        {
            auto L = labelsFor(c, s);
            Tracker t;
            t.mem = &c.mem;
            t.labels = &L;
            t.rdataLo = rdLo;
            t.rdataHi = rdHi;
            const uint8_t* p = c.mem.ptr(s.start, s.end - s.start);
            for (uint32_t a = s.start; a < s.end; a += 4)
            {
                Ev e = t.step(a, be32(p + (a - s.start)));
                char b[200];
                if (e.mem && e.ea >= mA && e.ea < mB)
                {
                    snprintf(b, sizeof b, "%s  %s  ea=%s %s%d", hex8(a).c_str(), dis(c.mem, a).c_str(), hex8(e.ea).c_str(),
                             e.store ? "store" : "load", e.size * 8);
                }
                else if (e.constProduced && !e.isLi && e.val >= mA && e.val < mB && !e.mem)
                    snprintf(b, sizeof b, "%s  %s  addr-taken %s", hex8(a).c_str(), dis(c.mem, a).c_str(), hex8(e.val).c_str());
                else
                    continue;
                byFunc[s.start].push_back(b);
            }
        }
        for (auto& kv : byFunc)
        {
            printf("sub_%s (%zu refs)\n", hex8(kv.first).substr(2).c_str(), kv.second.size());
            for (auto& l : kv.second)
                printf("    %s\n", l.c_str());
        }
        return 0;
    }

    // ---------------------------------------------------------- 1) strings
    std::vector<StrTarget> tg = {
        {"BallControl::ReceivePlayerAction", true, 0x8201A224},
        {"BALL_STATE", true, 0x8201A264},
        {"CONTROL_TEAM", true, 0x8202F64C},
        {"CURSOR_PLAYER", true, 0x8202FE90},
        {"PLAYER_LAST_TOOK_BALL", true, 0x8202B4A8},
        {"PLAYER_LAST_TOUCH", true, 0x8202B4C0},
        {"LooseBall", false, 0},
        {"LooseBallVariousData", false, 0},
        {"LOOSEBALL_ATTACK", false, 0},
        {"LOOSEBALL_GK", false, 0},
        {"POSSESSION", false, 0},
        {"possession_home", false, 0},
        {"possession_away", false, 0},

        // Replay / post-goal demo path. References identify candidate
        // functions; they do not by themselves prove state-transition logic.
        {"PAD_COMMAND_KIND_INTERACTIVE_GOALDEMO", true, 0x82057D74},
        {"PAD_COMMAND_KIND_ONLINE_SKIPREPLAY", true, 0x82057F94},
        {"PAD_COMMAND_KIND_DEMO_SKIP", true, 0x82058634},
        {"PAD_ID_START", true, 0x82058E18},
        {"REPLAY_MOMENT", true, 0x82058E48},
        {"REPLAY_CUT", true, 0x82058E58},
        {"REPLAY_STATUS", true, 0x82058E78},
        {"FIX_DEMO_CUT", true, 0x82058E98},
        {"FIX_DEMO_SCENE", true, 0x82058EA8},
        {"FIX_DEMO_STATUS", true, 0x82058EB8},
        {"MATCH_PHASE", true, 0x8205914C},
        {"MATCH_STATUS", true, 0x82059158},
        {"RECORD_REPLAY", true, 0x82016544},
        {"CreateObjectReplaySkipSetting", true, 0x8206A1F4},
        {"Match/MatchReplaySkipSetting", true, 0x8206A214},
        {"OptionReplaySkip::CreateObject", true, 0x8206B22C},
        {"Option/SysSettings/MenuReplaySkip", true, 0x8206B24C},
        {"MainGameListenerStart", true, 0x82016710},
        {"MatchEndListener", true, 0x8201AD38},
        {"ProcessMatchReplay::CreateTaskUnit", true, 0x821ACCA8},
        {"Match/ReplayDirectInit", true, 0x821ACA74},
        {"Match/MatchReplay", true, 0x821ACCCC},
        {"Match/MatchDirectReplay", true, 0x821ACD4C},
        {"CheckDemoActionMoment", true, 0x8221705C},
        {"CheckPlayingHighlight", true, 0x82217074},
        {"CheckReplayPlayback", true, 0x8221708C},
        {"CheckPadInput", true, 0x82215EA0},
        {"XInput", true, 0x822756A4},
        {"controller_available", true, 0x82249B24},
        {"valid_controller", true, 0x8229A64C},
        {"REPLAY_END", true, 0x82213A98},
        {"match_replay_finish", true, 0x821BF858},
        {"match_replay", true, 0x821BFCEC},
        {"scene_goalDemo", true, 0x823123C0},
        {"STATE_REPLAY", true, 0x82300108},
        {"replay_skip", true, 0x820C9AA8},
        {"**GOALDEMO**%d:", true, 0x82022F28},
        {"XamInputGetKeystrokeEx", false, 0},
        {"XInputGetState", false, 0},
        {"XamInputGetState", false, 0},
        {"XInputGetKeystroke", false, 0},
        {"PadCommand", false, 0},
        {"PadInput", false, 0},
        {"PAD_COMMAND", false, 0},
        {"PAD_ID", false, 0},
    };
    const char* keywords[] = {"possess", "looseball", "loose_ball", "ball_state", "control_team", "cursor_player",
                              "last_took", "last_touch", "receiveplayeraction", "ballcontrol", "ballstate",
                              "replay", "skipreplay", "demo_skip", "goaldemo", "matchreplayskip",
                              "replay_status", "replay_moment", "replay_cut", "pad_command_kind",
                              "pad_command", "pad_id", "padinput", "pad_input", "padcommand",
                              "xinput", "keystroke", "controller", "listener", "game_mode", "gamemode", "demoplayback"};

    struct KwStr { uint32_t addr; std::string sec, text; };
    std::vector<KwStr> kwStrings;
    std::vector<StrOcc> occs;
    size_t totalStrings = 0;
    std::vector<const Section*> dataSecs;
    for (const auto& s : c.image.sections)
        if (s.name == ".rdata" || s.name == ".data")
            dataSecs.push_back(&s);

    for (const Section* s : dataSecs)
    {
        const uint8_t* p = s->data;
        uint32_t n = s->size;
        uint32_t i = 0;
        while (i < n)
        {
            if (!isPr(p[i]))
            {
                i++;
                continue;
            }
            uint32_t j = i;
            while (j < n && isPr(p[j]))
                j++;
            if (j < n && p[j] == 0 && j - i >= 3)
            {
                totalStrings++;
                std::string str(reinterpret_cast<const char*>(p + i), j - i);
                uint32_t va = s->base + i;
                std::string low = str;
                for (auto& ch : low)
                    ch = char(tolower((unsigned char)ch));
                for (const char* k : keywords)
                    if (low.find(k) != std::string::npos)
                    {
                        kwStrings.push_back({va, s->name, str});
                        break;
                    }
                for (size_t t = 0; t < tg.size(); t++)
                {
                    const std::string& nm = tg[t].name;
                    if (str == nm)
                        occs.push_back({int(t), va, false, false, s->name, str, tg[t].expected == va});
                    else if (str.size() > nm.size() && str.compare(0, nm.size(), nm) == 0 && str[nm.size()] == ' ')
                        occs.push_back({int(t), va, false, true, s->name, str, tg[t].expected == va});
                    else if (str.size() > nm.size() && str.compare(str.size() - nm.size(), nm.size(), nm) == 0)
                    {
                        uint32_t a2 = va + uint32_t(str.size() - nm.size());
                        occs.push_back({int(t), a2, true, false, s->name, str, tg[t].expected == a2});
                    }
                }
            }
            i = j + 1;
        }
    }

    std::unordered_map<uint32_t, int> occByAddr;
    for (size_t i = 0; i < occs.size(); i++)
        occByAddr[occs[i].addr] = int(i);
    struct Range { uint32_t a, e; int occ; };
    std::vector<Range> interior;
    for (size_t i = 0; i < occs.size(); i++)
        interior.push_back({occs[i].addr, occs[i].addr + uint32_t(occs[i].prefix ? occs[i].fullStr.size() : tg[occs[i].tgt].name.size()) + 1, int(i)});
    std::sort(interior.begin(), interior.end(), [](const Range& x, const Range& y) { return x.a < y.a; });

    // ----------------------------------------------------- 2) pointer slots
    std::vector<Slot> slots;
    std::unordered_map<uint32_t, int> slotByAddr;
    for (const Section* s : dataSecs)
        for (uint32_t off = 0; off + 4 <= s->size; off += 4)
        {
            uint32_t v = be32(s->data + off);
            if (v < IMG_LO || v >= IMG_HI)
                continue;
            auto it = occByAddr.find(v);
            if (it != occByAddr.end())
            {
                slotByAddr[uint32_t(s->base + off)] = int(slots.size());
                slots.push_back({uint32_t(s->base + off), it->second, s->name, s->name == ".rdata"});
            }
        }

    // table inference: entries of `stride` bytes whose first word points to a printable string
    std::vector<Table> tables;
    auto isStrPtrAt = [&](uint32_t a) -> bool
    {
        uint32_t v;
        std::string tmp;
        return c.mem.r32(a, v) && v >= IMG_LO && v < IMG_HI && c.mem.cstr(v, tmp, 2);
    };
    const uint32_t strides[] = {4, 8, 12, 16, 20, 24, 28, 32, 48, 64};
    for (auto& sl : slots)
    {
        uint32_t bestStride = 0, bestStart = 0, bestCount = 0;
        for (uint32_t st : strides)
        {
            uint32_t f = 0, b = 0;
            while (f < 4096 && isStrPtrAt(sl.addr + (f + 1) * st))
                f++;
            while (b < 4096 && sl.addr >= (b + 1) * st + IMG_LO && isStrPtrAt(sl.addr - (b + 1) * st))
                b++;
            uint32_t total = 1 + f + b;
            if (total > bestCount)
            {
                bestCount = total;
                bestStride = st;
                bestStart = sl.addr - b * st;
            }
        }
        if (bestCount >= 3)
        {
            int idx = -1;
            for (size_t i = 0; i < tables.size(); i++)
                if (tables[i].start == bestStart && tables[i].stride == bestStride)
                    idx = int(i);
            if (idx < 0)
            {
                idx = int(tables.size());
                tables.push_back({bestStart, bestStride, bestCount});
            }
            sl.table = idx;
        }
    }

    // ---------------------------------------------------- classification
    auto addrNote = [&](uint32_t v) { return annotateConst(v); };
    (void)addrNote;

    std::vector<Hit> hits;
    size_t addisUnknown = 0;

    auto matchValue = [&](uint32_t v, bool isAccess, bool isStore, int size, bool loadFromSlot,
                          std::vector<std::pair<Kind, int>>& out)
    {
        // out: (kind, index) — index is occ / slot / table depending on kind
        auto oi = occByAddr.find(v);
        if (oi != occByAddr.end())
        {
            if (isAccess)
                out.push_back({K_StringByteAccess, oi->second});
            else
                out.push_back({occs[oi->second].suffix ? K_StringSuffix : K_StringStart, oi->second});
            return;
        }
        auto si = slotByAddr.find(v);
        if (si != slotByAddr.end())
        {
            if (!isAccess)
                out.push_back({K_SlotAddr, si->second});
            else if (isStore)
                out.push_back({K_SlotStore, si->second});
            else if (loadFromSlot && size == 4)
                out.push_back({K_SlotLoad, si->second});
            else
                out.push_back({K_SlotAddr, si->second});
            return;
        }
        for (size_t i = 0; i < tables.size(); i++)
            if (v >= tables[i].start && v < tables[i].end())
            {
                out.push_back({v == tables[i].start ? K_TableBase : K_TableInside, int(i)});
                return;
            }
        auto it = std::upper_bound(interior.begin(), interior.end(), v, [](uint32_t x, const Range& r) { return x < r.a; });
        if (it != interior.begin())
        {
            --it;
            if (v > it->a && v < it->e)
                out.push_back({K_StringInterior, it->occ});
        }
    };

    for (const Seg& s : c.segs)
    {
        auto L = labelsFor(c, s);
        Tracker t;
        t.mem = &c.mem;
        t.labels = &L;
        t.rdataLo = rdLo;
        t.rdataHi = rdHi;
        const uint8_t* p = c.mem.ptr(s.start, s.end - s.start);
        for (uint32_t a = s.start; a < s.end; a += 4)
        {
            uint32_t w = be32(p + (a - s.start));
            uint32_t op = w >> 26;
            // snapshot call arguments before the tracker clears volatile registers
            bool callWord = (op == 18 && (w & 1)) || (op == 16 && (w & 1)) || (op == 19 && (w & 1) && (((w >> 1) & 0x3FF) == 16 || ((w >> 1) & 0x3FF) == 528));
            if (callWord)
            {
                uint32_t callee = (op == 18 && !(w & 2)) ? a + uint32_t(int32_t((w & 0x03FFFFFC) << 6) >> 6) : 0;
                for (int rr = 3; rr <= 10; rr++)
                {
                    int h = t.r[rr].hit;
                    if (h >= 0 && hits[h].calls.size() < 4)
                        hits[h].calls.push_back({a, callee, rr, callee ? callers(callee) : 0});
                }
            }
            Ev e = t.step(a, w);
            if (e.addisUnknownBase)
                addisUnknown++;

            std::vector<std::pair<Kind, int>> ms;
            bool fromMem = false;
            uint32_t value = 0;
            RegState src;
            std::string patt;
            if (e.mem)
            {
                fromMem = true;
                value = e.ea;
                src = e.base;
                bool slotLoad = e.loadedFromRdata;
                matchValue(e.ea, true, e.store, e.size, slotLoad, ms);
                static const char* names[] = {"", "lbz", "lhz", "", "lwz", "", "", "", "ld"};
                patt = std::string(src.hiOp == 'A' ? "addis" : "lis") + (src.loOp ? "+addi/ori" : "") + "+" +
                       (e.store ? "st" : "ld") + std::to_string(e.size * 8);
                (void)names;
            }
            else if (e.constProduced && !e.isLi && e.val >= IMG_LO && e.val < IMG_HI)
            {
                value = e.val;
                src = e.st;
                matchValue(e.val, false, false, 4, false, ms);
                std::string hi = src.hiOp == 'A' ? "addis" : "lis";
                std::string lo = src.loOp == 'a' ? "addi" : src.loOp == 'o' ? "ori" : src.loOp == 'O' ? "oris" : src.loOp == 'x' ? "multi" : "";
                patt = hi + (lo.empty() ? "" : "+" + lo);
            }
            if (ms.empty())
                continue;

            for (auto& m : ms)
            {
                Hit h;
                h.site = a;
                h.origin = src.origin ? src.origin : a;
                h.value = value;
                h.kind = m.first;
                h.pattern = patt;
                h.reg = fromMem ? e.baseReg : e.reg;
                h.fStart = s.start;
                h.fEnd = s.end;
                h.fPdata = s.pdata;
                h.crossed = src.crossed;
                h.dist = int((a - h.origin) / 4);
                if (m.first == K_StringStart || m.first == K_StringSuffix || m.first == K_StringInterior || m.first == K_StringByteAccess)
                {
                    h.occ = m.second;
                }
                else if (m.first == K_SlotAddr || m.first == K_SlotLoad || m.first == K_SlotStore)
                {
                    h.slot = m.second;
                    h.occ = slots[m.second].occ;
                }
                else
                {
                    h.table = m.second;
                }
                bool clean = !h.crossed && h.dist <= 16 && s.pdata;
                switch (h.kind)
                {
                case K_StringStart:
                    h.conf = clean ? C_Confirmed : C_Probable;
                    if (!clean)
                        h.note = h.crossed ? "constant chain crosses a branch-target label" : (h.dist > 16 ? "hi/lo halves are >16 instructions apart" : "code outside .pdata range");
                    break;
                case K_StringSuffix:
                    h.conf = C_Probable;
                    h.note = "address is the tail of a longer string (compiler string merging)";
                    break;
                case K_StringInterior:
                    h.conf = C_Probable;
                    h.note = "address points inside the string, not at its start";
                    break;
                case K_StringByteAccess:
                    h.conf = C_Probable;
                    h.note = "reads/writes the characters of the string, not a pointer to it";
                    break;
                case K_SlotLoad:
                    h.conf = (clean && slots[h.slot].readOnly) ? C_Confirmed : C_Probable;
                    h.note = "indirect: pointer loaded from a read-only slot that holds the string address";
                    break;
                case K_SlotAddr:
                    h.conf = C_Probable;
                    h.note = "address of a pointer slot holding the string was taken; consumer not resolved";
                    break;
                case K_SlotStore:
                    h.conf = C_Probable;
                    h.note = "store into a slot that initially holds the string address";
                    break;
                case K_TableBase:
                    h.conf = C_Probable;
                    h.note = "address of the pointer/struct table (index is dynamic)";
                    break;
                case K_TableInside:
                    h.conf = C_Inconclusive;
                    h.note = "address lies inside a table that contains a target string; entry not identified";
                    break;
                }
                int idx = int(hits.size());
                hits.push_back(h);
                // let call-argument tracking follow strings / loaded string pointers
                if (!fromMem && e.constProduced && e.reg >= 0 && (h.kind == K_StringStart || h.kind == K_StringSuffix || h.kind == K_StringInterior))
                    t.r[e.reg].hit = idx;
                if (fromMem && e.loadedFromRdata && h.kind == K_SlotLoad)
                    t.r[e.reg].hit = idx;
            }
        }
    }

    // ------------------------------------------------ callers of containing funcs
    std::set<uint32_t> interesting;
    for (auto& h : hits)
        if (h.conf != C_Inconclusive && h.occ >= 0 && tg[occs[h.occ].tgt].primary)
            interesting.insert(h.fStart);
    std::map<uint32_t, std::vector<uint32_t>> fnCallers;
    for (uint32_t a = tb; a < te; a += 4)
    {
        uint32_t w = be32(c.text->data + (a - tb));
        if ((w >> 26) == 18 && (w & 1) && !(w & 2))
        {
            uint32_t t2 = a + uint32_t(int32_t((w & 0x03FFFFFC) << 6) >> 6);
            if (interesting.count(t2))
                fnCallers[t2].push_back(a);
        }
    }
    std::map<uint32_t, std::vector<uint32_t>> fnDataRefs;
    for (const Section* s : dataSecs)
        for (uint32_t off = 0; off + 4 <= s->size; off += 4)
        {
            uint32_t v = be32(s->data + off);
            if (interesting.count(v))
                fnDataRefs[v].push_back(s->base + off);
        }

    // ------------------------------------------------------------ reports
    std::sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) { return a.site < b.site; });

    std::ostringstream T, J;
    auto secOf = [&](uint32_t a) { auto* s = c.mem.find(a); return s ? s->name : std::string("?"); };

    T << "PES 2018 (Xbox 360) - static string xrefs for replay and ball-state analysis\n";
    T << "=====================================================================\n";
    T << "Tool: tools/xex_string_xrefs.cpp (Image::ParseImage + ppc::Disassemble). Read-only static analysis.\n\n";
    T << "Image: base=" << hex8(IMG_LO) << " size=" << c.image.size << " entry=" << hex8(uint32_t(c.image.entry_point)) << "\n";
    T << "Sections:\n";
    for (auto& s : c.image.sections)
        T << "  " << s.name << "  va=" << hex8(uint32_t(s.base)) << " size=0x" << std::hex << s.size << std::dec << (s.flags & SectionFlags_Code ? " [code]" : "") << "\n";
    T << ".pdata entries: " << pdEntries << " (valid function ranges: " << pdValid << "), code segments swept: " << c.segs.size() << "\n";
    T << "Printable C strings in .rdata/.data: " << totalStrings << "\n\n";

    T << "Legend\n"
      << "  CONFIRMADO   : exact address materialised in a register by a complete hi/lo chain inside one basic block\n"
      << "                 (no label crossed, <=16 instructions between halves, inside a .pdata function), or a pointer\n"
      << "                 loaded from a read-only slot that holds the string address.\n"
      << "  PROVAVEL     : address matches but the chain crosses a label, points into/at the tail of a string, is only the\n"
      << "                 slot/table that holds it, or reads its characters.\n"
      << "  INCONCLUSIVO : address lies inside a table containing a target string, or a data pointer has no code consumer found.\n"
      << "  A confirmed xref proves that the instruction builds the pointer. It does NOT prove what the program does with it.\n\n";

    // strings
    T << "== 1. Target strings located (validation against the analyst-supplied addresses) ==\n";
    for (size_t t = 0; t < tg.size(); t++)
    {
        bool any = false;
        for (auto& o : occs)
            if (o.tgt == int(t))
            {
                any = true;
                T << "  " << (tg[t].primary ? "[primary]   " : "[secondary] ") << tg[t].name << " @ " << hex8(o.addr) << " (" << o.section << ")"
                  << (o.suffix ? " SUFFIX-OF \"" + o.fullStr + "\"" : "") << (o.prefix ? " PREFIX-OF-FORMAT-STRING \"" + o.fullStr + "\"" : "")
                  << (tg[t].expected ? (o.matchesExpected ? "  == expected" : "  != expected " + hex8(tg[t].expected)) : "") << "\n";
            }
        if (!any)
            T << "  " << (tg[t].primary ? "[primary]   " : "[secondary] ") << tg[t].name << " : NOT FOUND as a NUL-terminated ASCII string\n";
    }
    T << "\n== 2. Every string containing a replay/skip/goal/ball-control keyword ==\n";
    for (auto& k : kwStrings)
        T << "  " << hex8(k.addr) << " (" << k.sec << ")  \"" << (k.text.size() > 120 ? k.text.substr(0, 120) + "..." : k.text) << "\"\n";

    T << "\n== 3. Data pointers to target strings (slots) and neighbouring table entries ==\n";
    if (slots.empty())
        T << "  (none: no aligned 32-bit word in .rdata/.data equals a target string address)\n";
    for (auto& sl : slots)
    {
        T << "  slot " << hex8(sl.addr) << " (" << sl.section << ") -> " << tg[occs[sl.occ].tgt].name << " @ " << hex8(occs[sl.occ].addr);
        if (sl.table >= 0)
            T << "   table " << hex8(tables[sl.table].start) << " stride=" << tables[sl.table].stride << " entries=" << tables[sl.table].count;
        T << "\n";
        for (int k = -6; k <= 6; k++)
        {
            uint32_t a = sl.addr + uint32_t(int32_t(k * 4)), v;
            if (!c.mem.r32(a, v))
                continue;
            std::string s2;
            T << "      " << (k == 0 ? ">" : " ") << hex8(a) << "  " << hex8(v);
            if (v >= IMG_LO && v < IMG_HI && c.mem.cstr(v, s2, 2))
                T << "  \"" << (s2.size() > 60 ? s2.substr(0, 60) + "..." : s2) << "\"";
            else if (v >= tb && v < te)
                T << "  -> code sub_" << hex8(v).substr(2);
            T << "\n";
        }
    }

    // hits
    T << "\n== 4. Code references ==\n";
    size_t nConf = 0, nProb = 0, nInc = 0;
    for (auto& h : hits)
        (h.conf == C_Confirmed ? nConf : h.conf == C_Probable ? nProb : nInc)++;
    T << "  total=" << hits.size() << "  confirmed=" << nConf << "  probable=" << nProb << "  inconclusive=" << nInc << "\n\n";

    int n = 0;
    for (auto& h : hits)
    {
        n++;
        const StrOcc& o = occs[h.occ >= 0 ? h.occ : 0];
        std::string tname = h.occ >= 0 ? tg[o.tgt].name : "(table " + hex8(tables[h.table].start) + ")";
        T << "[#" << n << "] " << confName[h.conf] << "  " << tname << "  kind=" << kindName[h.kind] << "\n";
        T << "  instruction : " << hex8(h.site) << "  " << dis(c.mem, h.site) << "\n";
        T << "  referenced  : " << hex8(h.value) << (h.occ >= 0 ? " (string @ " + hex8(o.addr) + (o.prefix ? ", full text: \"" + o.fullStr + "\"" : "") + ")" : "") << (h.slot >= 0 ? " via slot " + hex8(slots[h.slot].addr) : "") << "\n";
        T << "  register    : r" << h.reg << "   pattern: " << h.pattern << "   chain origin: " << hex8(h.origin) << "   hi->lo distance: " << h.dist << " instr"
          << (h.crossed ? "   [crosses label]" : "") << "\n";
        T << "  function    : sub_" << hex8(h.fStart).substr(2) << " [" << hex8(h.fStart) << "," << hex8(h.fEnd) << ")" << (h.fPdata ? " (.pdata)" : " (no .pdata entry)") << "\n";
        if (!h.note.empty())
            T << "  note        : " << h.note << "\n";
        for (auto& ce : h.calls)
        {
            T << "  call        : " << hex8(ce.site) << " ";
            if (ce.callee)
                T << "bl sub_" << hex8(ce.callee).substr(2) << " (callee has " << ce.calleeCallers << " direct callers)";
            else
                T << "indirect call";
            T << "  string pointer is in r" << ce.argReg << " at the call\n";
        }
        T << "  context:\n";
        for (int k = -8; k <= 8; k++)
        {
            uint32_t a = h.site + uint32_t(int32_t(k * 4));
            T << "     " << (k == 0 ? ">>" : "  ") << hex8(a) << "  " << dis(c.mem, a) << "\n";
        }
        T << "\n";
    }

    T << "== 5. Direct callers of functions that reference primary strings ==\n";
    for (uint32_t f : interesting)
    {
        T << "  sub_" << hex8(f).substr(2) << ": " << fnCallers[f].size() << " direct bl caller(s), " << fnDataRefs[f].size() << " data pointer(s)\n";
        int shown = 0;
        for (uint32_t cs : fnCallers[f])
        {
            if (shown++ >= 12)
            {
                T << "     ... (" << fnCallers[f].size() - 12 << " more in JSON)\n";
                break;
            }
            const Seg* sg = c.segOf(cs);
            T << "     caller " << hex8(cs) << " in sub_" << (sg ? hex8(sg->start).substr(2) : "?") << "\n";
            for (int k = -6; k <= 0; k++)
                T << "        " << (k == 0 ? ">" : " ") << hex8(cs + uint32_t(int32_t(k * 4))) << "  " << dis(c.mem, cs + uint32_t(int32_t(k * 4))) << "\n";
        }
        for (uint32_t d : fnDataRefs[f])
            T << "     data pointer to this function at " << hex8(d) << " (" << secOf(d) << ")  [vtable / callback table candidate]\n";
    }

    T << "\n== 6. Unresolved ==\n";
    for (size_t t = 0; t < tg.size(); t++)
    {
        bool found = false, ref = false;
        for (size_t i = 0; i < occs.size(); i++)
            if (occs[i].tgt == int(t))
            {
                found = true;
                for (auto& h : hits)
                    if (h.occ == int(i) && h.conf != C_Inconclusive)
                        ref = true;
            }
        if (!found)
            T << "  " << tg[t].name << ": string not present in the image\n";
        else if (!ref)
            T << "  " << tg[t].name << ": string present, but no confirmed/probable code or slot reference was found\n";
    }
    for (auto& sl : slots)
    {
        bool consumed = false;
        for (auto& h : hits)
            if (h.slot == int(&sl - &slots[0]))
                consumed = true;
        if (!consumed)
            T << "  slot " << hex8(sl.addr) << " (" << tg[occs[sl.occ].tgt].name << "): data pointer exists, no direct code reference to the slot address (accessed through its table or computed index)\n";
    }
    T << "  addis with unknown base register (not trackable): " << addisUnknown << " instructions across .text\n";

    T << "\n== 7. Limitations of this analysis ==\n"
      << "  - Register tracking is intra-function, straight-line with labels from direct branches only. Jump-table (bctr)\n"
      << "    targets are not recovered; the 16-instruction hi/lo distance limit bounds the risk of a false CONFIRMADO.\n"
      << "  - Only constants built from lis/addis + addi/ori/oris, mr, and lwz from .rdata are followed. Addresses computed\n"
      << "    with add/shift/index registers, or loaded from writable memory, are not resolved.\n"
      << "  - Strings are searched as ASCII only (no UTF-16). Targets that exist only as wide strings are reported as not found.\n"
      << "  - Function boundaries come from .pdata; code outside it is swept as anonymous gap segments.\n"
      << "  - Kernel/import thunks are not resolved by name, so printf/log callees are identified only by caller counts.\n"
      << "  - Static analysis never shows runtime values: field meaning (e.g. whether a name is a team index) needs reads/writes\n"
      << "    of the data it names, which this report does not infer.\n";

    // ------------------------------------------------------------- JSON
    J << "{\n";
    J << "  \"tool\": \"tools/xex_string_xrefs.cpp\",\n";
    J << "  \"image\": {\"base\": " << jesc(hex8(IMG_LO)) << ", \"size\": " << c.image.size << ", \"entry\": " << jesc(hex8(uint32_t(c.image.entry_point))) << "},\n";
    J << "  \"pdata\": {\"entries\": " << pdEntries << ", \"valid\": " << pdValid << ", \"segments\": " << c.segs.size() << "},\n";
    J << "  \"sections\": [";
    {
        bool f = true;
        for (auto& s : c.image.sections)
        {
            J << (f ? "" : ", ") << "{\"name\": " << jesc(s.name) << ", \"va\": " << jesc(hex8(uint32_t(s.base))) << ", \"size\": " << s.size << ", \"code\": " << ((s.flags & SectionFlags_Code) ? "true" : "false") << "}";
            f = false;
        }
    }
    J << "],\n  \"strings\": [\n";
    for (size_t i = 0; i < occs.size(); i++)
    {
        auto& o = occs[i];
        J << "    {\"name\": " << jesc(tg[o.tgt].name) << ", \"primary\": " << (tg[o.tgt].primary ? "true" : "false") << ", \"address\": " << jesc(hex8(o.addr))
          << ", \"section\": " << jesc(o.section) << ", \"suffix_of_longer_string\": " << (o.suffix ? "true" : "false") << ", \"prefix_of_format_string\": " << (o.prefix ? "true" : "false") << ", \"full_string\": " << jesc(o.fullStr)
          << ", \"expected\": " << (tg[o.tgt].expected ? jesc(hex8(tg[o.tgt].expected)) : "null") << ", \"matches_expected\": " << (o.matchesExpected ? "true" : "false") << "}" << (i + 1 < occs.size() ? "," : "") << "\n";
    }
    J << "  ],\n  \"not_found\": [";
    {
        bool f = true;
        for (size_t t = 0; t < tg.size(); t++)
        {
            bool found = false;
            for (auto& o : occs)
                if (o.tgt == int(t))
                    found = true;
            if (!found)
            {
                J << (f ? "" : ", ") << jesc(tg[t].name);
                f = false;
            }
        }
    }
    J << "],\n  \"keyword_strings\": [\n";
    for (size_t i = 0; i < kwStrings.size(); i++)
        J << "    {\"address\": " << jesc(hex8(kwStrings[i].addr)) << ", \"section\": " << jesc(kwStrings[i].sec) << ", \"text\": " << jesc(kwStrings[i].text) << "}" << (i + 1 < kwStrings.size() ? "," : "") << "\n";
    J << "  ],\n  \"data_slots\": [\n";
    for (size_t i = 0; i < slots.size(); i++)
    {
        auto& sl = slots[i];
        J << "    {\"slot\": " << jesc(hex8(sl.addr)) << ", \"section\": " << jesc(sl.section) << ", \"string\": " << jesc(tg[occs[sl.occ].tgt].name) << ", \"string_address\": " << jesc(hex8(occs[sl.occ].addr));
        if (sl.table >= 0)
            J << ", \"table\": {\"start\": " << jesc(hex8(tables[sl.table].start)) << ", \"stride\": " << tables[sl.table].stride << ", \"entries\": " << tables[sl.table].count << "}";
        J << ", \"neighbourhood\": [";
        bool f = true;
        for (int k = -6; k <= 6; k++)
        {
            uint32_t a = sl.addr + uint32_t(int32_t(k * 4)), v;
            if (!c.mem.r32(a, v))
                continue;
            std::string s2;
            J << (f ? "" : ", ") << "{\"address\": " << jesc(hex8(a)) << ", \"value\": " << jesc(hex8(v));
            if (v >= IMG_LO && v < IMG_HI && c.mem.cstr(v, s2, 2))
                J << ", \"string\": " << jesc(s2);
            else if (v >= tb && v < te)
                J << ", \"code\": " << jesc("sub_" + hex8(v).substr(2));
            J << "}";
            f = false;
        }
        J << "]}" << (i + 1 < slots.size() ? "," : "") << "\n";
    }
    J << "  ],\n  \"summary\": {\"total\": " << hits.size() << ", \"confirmed\": " << nConf << ", \"probable\": " << nProb << ", \"inconclusive\": " << nInc << ", \"addis_unknown_base\": " << addisUnknown << "},\n";
    J << "  \"references\": [\n";
    for (size_t i = 0; i < hits.size(); i++)
    {
        auto& h = hits[i];
        J << "    {\"confidence\": " << jesc(confNameEn[h.conf]) << ", \"kind\": " << jesc(kindName[h.kind]) << ", \"string\": " << (h.occ >= 0 ? jesc(tg[occs[h.occ].tgt].name) : "null")
          << ", \"string_address\": " << (h.occ >= 0 ? jesc(hex8(occs[h.occ].addr)) : "null") << ", \"referenced_address\": " << jesc(hex8(h.value))
          << ", \"instruction_address\": " << jesc(hex8(h.site)) << ", \"instruction\": " << jesc(dis(c.mem, h.site)) << ", \"register\": " << jesc("r" + std::to_string(h.reg))
          << ", \"pattern\": " << jesc(h.pattern) << ", \"chain_origin\": " << jesc(hex8(h.origin)) << ", \"function\": " << jesc("sub_" + hex8(h.fStart).substr(2))
          << ", \"function_range\": [" << jesc(hex8(h.fStart)) << ", " << jesc(hex8(h.fEnd)) << "], \"function_from_pdata\": " << (h.fPdata ? "true" : "false")
          << ", \"crosses_label\": " << (h.crossed ? "true" : "false") << ", \"note\": " << jesc(h.note) << ", \"calls\": [";
        for (size_t k = 0; k < h.calls.size(); k++)
            J << (k ? ", " : "") << "{\"site\": " << jesc(hex8(h.calls[k].site)) << ", \"callee\": " << (h.calls[k].callee ? jesc("sub_" + hex8(h.calls[k].callee).substr(2)) : "null")
              << ", \"callee_direct_callers\": " << h.calls[k].calleeCallers << ", \"arg_register\": " << jesc("r" + std::to_string(h.calls[k].argReg)) << "}";
        J << "], \"context\": [";
        for (int k = -8; k <= 8; k++)
        {
            uint32_t a = h.site + uint32_t(int32_t(k * 4));
            J << (k == -8 ? "" : ", ") << "{\"address\": " << jesc(hex8(a)) << ", \"insn\": " << jesc(dis(c.mem, a)) << ", \"is_site\": " << (k == 0 ? "true" : "false") << "}";
        }
        J << "]}" << (i + 1 < hits.size() ? "," : "") << "\n";
    }
    J << "  ],\n  \"function_callers\": [\n";
    {
        size_t i = 0;
        for (uint32_t f : interesting)
        {
            J << "    {\"function\": " << jesc("sub_" + hex8(f).substr(2)) << ", \"direct_callers\": [";
            size_t k = 0;
            for (uint32_t cs : fnCallers[f])
            {
                if (k >= 500)
                    break;
                const Seg* sg = c.segOf(cs);
                J << (k ? ", " : "") << "{\"site\": " << jesc(hex8(cs)) << ", \"in_function\": " << jesc(sg ? "sub_" + hex8(sg->start).substr(2) : "?") << ", \"setup\": [";
                for (int q = -6; q <= 0; q++)
                    J << (q == -6 ? "" : ", ") << jesc(hex8(cs + uint32_t(int32_t(q * 4))) + "  " + dis(c.mem, cs + uint32_t(int32_t(q * 4))));
                J << "]}";
                k++;
            }
            J << "], \"data_pointers\": [";
            k = 0;
            for (uint32_t d : fnDataRefs[f])
                J << (k++ ? ", " : "") << jesc(hex8(d));
            J << "]}" << (++i < interesting.size() ? "," : "") << "\n";
        }
    }
    J << "  ]\n}\n";

    std::string tp = outDir + "/xrefs_possession.txt", jp = outDir + "/xrefs_possession.json";
    std::ofstream(tp) << T.str();
    std::ofstream(jp) << J.str();
    printf("%s\n", T.str().substr(0, 0).c_str());
    fprintf(stderr, "wrote %s and %s\nreferences: total=%zu confirmed=%zu probable=%zu inconclusive=%zu\n", tp.c_str(), jp.c_str(), hits.size(), nConf, nProb, nInc);
    return 0;
}

// START replay investigation: expanded event-return and indirect-handler tracing.
