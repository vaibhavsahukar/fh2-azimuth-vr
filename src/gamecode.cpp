// gamecode.cpp - Phase 5: the game's code image inside Azimuth.
//   * image identity: PE headers of the image mapped at 0x140000000 (SizeOfImage, TimeDateStamp, CheckSum, sections)
//     and an FNV-1a hash of .text; logged at startup (if mapped yet) and at the first Phase-5 hotkey use.
//   * .pdata (exception directory) parsed from memory: real function boundaries (chains followed to the primary entry).
//   * SAFE-BY-RVA: every RVA we touch has an expected byte signature; nothing is hooked or written if it differs.
//   * F6: read-only code dump of the three camera writers and their callers -> logs\code-<ts>.txt (hex + decode).
// Nothing in this file writes to game memory in Stage A.
#include "modstatus.h"
#include "capture.h"
#include "../third_party/minhook/src/hde/hde64.h"
#include <algorithm>
#include <cmath>

extern std::wstring g_logsDir;

static const uintptr_t kImageBase = 0x140000000ull;

static bool GcRead(void* dst, const void* src, size_t n) {
    __try { memcpy(dst, src, n); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// ================================================================ image identity + .pdata
struct GcSection { char name[9]; uint32_t rva, vsize, chars; };
struct GcImage {
    bool mapped = false, headers = false;
    std::string region, why;
    uint32_t sizeOfImage = 0, timeDate = 0, checkSum = 0, entry = 0, sizeOfCode = 0; uint64_t prefBase = 0; uint16_t machine = 0;
    std::vector<GcSection> sec;
    uint32_t pdataRva = 0, pdataSize = 0;
    std::vector<RUNTIME_FUNCTION> pdata; bool pdataOk = false; std::string pdataWhy;
    uint32_t textRva = 0, textSize = 0; uint64_t textHash = 0; uint64_t textHashed = 0; uint32_t textUnreadable = 0;
};
static SRWLOCK g_gcLock = SRWLOCK_INIT;
static GcImage* g_img = nullptr;     // parsed once (when the image is first seen with headers), then kept

static std::string RegionAt(uintptr_t a) {
    MEMORY_BASIC_INFORMATION mi = {};
    if (!VirtualQuery((void*)a, &mi, sizeof(mi))) return "VirtualQuery failed";
    const char* type = mi.Type == MEM_IMAGE ? "IMAGE" : mi.Type == MEM_MAPPED ? "MAPPED" : mi.Type == MEM_PRIVATE ? "PRIVATE" : "?";
    const char* st = mi.State == MEM_COMMIT ? "COMMIT" : mi.State == MEM_RESERVE ? "RESERVE" : "FREE";
    return Fmt("%s %s base=%p size=0x%zx alloc_base=%p protect=0x%lx", type, st, mi.BaseAddress, (size_t)mi.RegionSize, mi.AllocationBase, mi.Protect);
}

static GcImage* ParseImage() {
    GcImage* g = new GcImage();
    g->region = RegionAt(kImageBase);
    IMAGE_DOS_HEADER dos;
    if (!GcRead(&dos, (void*)kImageBase, sizeof(dos))) { g->why = "nothing readable at 0x140000000"; return g; }
    g->mapped = true;
    if (dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew <= 0 || dos.e_lfanew > 4096) { g->why = Fmt("no MZ header at 0x140000000 (first word 0x%04x)", dos.e_magic); return g; }
    IMAGE_NT_HEADERS64 nt;
    if (!GcRead(&nt, (void*)(kImageBase + dos.e_lfanew), sizeof(nt))) { g->why = "NT headers unreadable"; return g; }
    if (nt.Signature != IMAGE_NT_SIGNATURE || nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) { g->why = Fmt("not a PE32+ header (sig 0x%08lx magic 0x%04x)", nt.Signature, nt.OptionalHeader.Magic); return g; }
    g->headers = true;
    g->machine = nt.FileHeader.Machine; g->timeDate = nt.FileHeader.TimeDateStamp;
    g->sizeOfImage = nt.OptionalHeader.SizeOfImage; g->checkSum = nt.OptionalHeader.CheckSum; g->entry = nt.OptionalHeader.AddressOfEntryPoint;
    g->sizeOfCode = nt.OptionalHeader.SizeOfCode; g->prefBase = nt.OptionalHeader.ImageBase;
    int nsec = std::min<int>(nt.FileHeader.NumberOfSections, 96);
    uintptr_t secAt = kImageBase + dos.e_lfanew + offsetof(IMAGE_NT_HEADERS64, OptionalHeader) + nt.FileHeader.SizeOfOptionalHeader;
    for (int i = 0; i < nsec; ++i) {
        IMAGE_SECTION_HEADER sh;
        if (!GcRead(&sh, (void*)(secAt + i * sizeof(sh)), sizeof(sh))) break;
        GcSection s{}; memcpy(s.name, sh.Name, 8); s.name[8] = 0; s.rva = sh.VirtualAddress; s.vsize = sh.Misc.VirtualSize; s.chars = sh.Characteristics;
        g->sec.push_back(s);
        if (!g->textSize && strcmp(s.name, ".text") == 0) { g->textRva = s.rva; g->textSize = s.vsize; }
    }
    if (!g->textSize) for (auto& s : g->sec) if (s.chars & IMAGE_SCN_MEM_EXECUTE) { g->textRva = s.rva; g->textSize = s.vsize; break; }
    // .text hash (FNV-1a 64) in 64 KB guarded chunks
    uint64_t h = 1469598103934665603ull;
    std::vector<uint8_t> buf(65536);
    for (uint32_t o = 0; o < g->textSize; o += 65536) {
        uint32_t n = std::min<uint32_t>(65536, g->textSize - o);
        if (!GcRead(buf.data(), (void*)(kImageBase + g->textRva + o), n)) { g->textUnreadable++; continue; }
        for (uint32_t i = 0; i < n; ++i) { h ^= buf[i]; h *= 1099511628211ull; }
        g->textHashed += n;
    }
    g->textHash = h;
    // .pdata
    if (IMAGE_DIRECTORY_ENTRY_EXCEPTION < nt.OptionalHeader.NumberOfRvaAndSizes) {
        g->pdataRva = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION].VirtualAddress;
        g->pdataSize = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION].Size;
    }
    if (!g->pdataRva || !g->pdataSize) g->pdataWhy = "no exception directory in the header";
    else if ((uint64_t)g->pdataRva + g->pdataSize > g->sizeOfImage || g->pdataSize % sizeof(RUNTIME_FUNCTION) || g->pdataSize > (64u << 20)) g->pdataWhy = "exception directory size/position invalid";
    else {
        g->pdata.resize(g->pdataSize / sizeof(RUNTIME_FUNCTION));
        if (!GcRead(g->pdata.data(), (void*)(kImageBase + g->pdataRva), g->pdataSize)) { g->pdata.clear(); g->pdataWhy = "exception directory unreadable"; }
        else {
            size_t bad = 0, unsorted = 0;
            for (size_t i = 0; i < g->pdata.size(); ++i) {
                auto& r = g->pdata[i];
                if (!(r.BeginAddress < r.EndAddress && r.EndAddress <= g->sizeOfImage && r.UnwindData < g->sizeOfImage)) bad++;
                if (i && r.BeginAddress < g->pdata[i - 1].EndAddress) unsorted++;
            }
            g->pdataOk = bad == 0 && unsorted == 0;
            g->pdataWhy = Fmt("%zu entries, %zu invalid, %zu out of order", g->pdata.size(), bad, unsorted);
        }
    }
    return g;
}

static std::string ImageReport(const GcImage& g) {
    std::string s = Fmt("game image at 0x140000000: %s\n", g.region.c_str());
    if (!g.headers) return s + "  no usable PE header: " + g.why + "\n";
    s += Fmt("  PE32+ machine 0x%04x  TimeDateStamp 0x%08lx  CheckSum 0x%08lx  SizeOfImage 0x%lx  SizeOfCode 0x%lx  EntryPoint RVA 0x%lx  header ImageBase 0x%llx\n",
             g.machine, (unsigned long)g.timeDate, (unsigned long)g.checkSum, (unsigned long)g.sizeOfImage, (unsigned long)g.sizeOfCode, (unsigned long)g.entry, (unsigned long long)g.prefBase);
    for (auto& x : g.sec) s += Fmt("  section %-8s RVA 0x%08lx size 0x%08lx chars 0x%08lx  (now: %s)\n", x.name, (unsigned long)x.rva, (unsigned long)x.vsize, (unsigned long)x.chars, RegionAt(kImageBase + x.rva).c_str());
    s += Fmt("  .text RVA 0x%lx size 0x%lx: FNV-1a64 0x%016llx over %llu bytes (%lu unreadable 64 KB chunks)\n", (unsigned long)g.textRva, (unsigned long)g.textSize,
             (unsigned long long)g.textHash, (unsigned long long)g.textHashed, (unsigned long)g.textUnreadable);
    s += Fmt("  .pdata RVA 0x%lx size 0x%lx: %s -> %s\n", (unsigned long)g.pdataRva, (unsigned long)g.pdataSize, g.pdataWhy.c_str(), g.pdataOk ? "VALID" : "NOT usable");
    return s;
}

// parse the image once; later calls reuse it (the hash must be taken before any hook changes .text)
static const GcImage* GetImage() {
    SrwX lk(&g_gcLock);
    if (g_img && g_img->headers) return g_img;
    GcImage* n = ParseImage();
    if (g_img) delete g_img;
    g_img = n;
    return g_img;
}

static volatile LONG g_identityLogged = 0;
void GameImageLog(const char* why) {
    Guard([&] {
        const GcImage* g = GetImage();
        if (!g->mapped && strcmp(why, "startup") == 0) { Logf("game image identity (%s): nothing mapped at 0x140000000 yet (expected under Azimuth before the title starts)", why); return; }
        if (strcmp(why, "startup") != 0 && InterlockedExchange(&g_identityLogged, 1)) return;   // once at the first hotkey use
        Logf("game image identity (%s):\n%s", why, ImageReport(*g).c_str());
    });
}

// .pdata lookup: entry containing rva, and the primary entry after following chained unwind info
struct GcFunc {
    bool found = false; RUNTIME_FUNCTION entry = {}, primary = {}; int chainDepth = 0;
    uint8_t ver = 0, flags = 0, prolog = 0, ncodes = 0, frameReg = 0, frameOff = 0;
    std::string text;
};
static bool LookupPdata(const GcImage& g, uint32_t rva, GcFunc& f) {
    f = GcFunc();
    if (!g.pdataOk || g.pdata.empty()) { f.text = "no valid .pdata"; return false; }
    auto it = std::upper_bound(g.pdata.begin(), g.pdata.end(), rva, [](uint32_t v, const RUNTIME_FUNCTION& r) { return v < r.BeginAddress; });
    if (it == g.pdata.begin() || !(rva < (it - 1)->EndAddress)) { f.text = Fmt("RVA 0x%lx is in no .pdata entry (a leaf function without unwind data, or not a function start region)", (unsigned long)rva); return false; }
    f.found = true; f.entry = *(it - 1); f.primary = f.entry;
    for (int depth = 0; depth < 8; ++depth) {
        uint8_t hdr[4];
        if (!GcRead(hdr, (void*)(kImageBase + f.primary.UnwindData), 4)) { f.text = "unwind info unreadable"; break; }
        if (depth == 0) { f.ver = hdr[0] & 7; f.flags = hdr[0] >> 3; f.prolog = hdr[1]; f.ncodes = hdr[2]; f.frameReg = hdr[3] & 15; f.frameOff = hdr[3] >> 4; }
        if (!((hdr[0] >> 3) & UNW_FLAG_CHAININFO)) break;
        uint32_t chainAt = f.primary.UnwindData + 4 + ((hdr[2] + 1) & ~1) * 2;
        RUNTIME_FUNCTION parent;
        if (!GcRead(&parent, (void*)(kImageBase + chainAt), sizeof(parent))) break;
        f.primary = parent; f.chainDepth++;
    }
    std::string flg;
    if (f.flags & UNW_FLAG_EHANDLER) flg += " EHANDLER"; if (f.flags & UNW_FLAG_UHANDLER) flg += " UHANDLER"; if (f.flags & UNW_FLAG_CHAININFO) flg += " CHAININFO";
    f.text = Fmt(".pdata entry [0x%lx, 0x%lx) unwind @0x%lx: version %u flags%s prolog %u bytes, %u unwind codes, frame reg %u off %u",
                 (unsigned long)f.entry.BeginAddress, (unsigned long)f.entry.EndAddress, (unsigned long)f.entry.UnwindData, f.ver, flg.empty() ? " none" : flg.c_str(), f.prolog, f.ncodes, f.frameReg, f.frameOff);
    if (f.chainDepth) f.text += Fmt("; chained %d level(s) to the primary entry [0x%lx, 0x%lx)", f.chainDepth, (unsigned long)f.primary.BeginAddress, (unsigned long)f.primary.EndAddress);
    return true;
}

// ================================================================ known RVAs (Anthem_1.0.0.64, from F8 on the real game)
// sig = bytes expected at sigRva (verified in logs\writers-20261219-020010.txt). start = known function start or 0
// (= take it from .pdata). writeRva = the writing instruction. All three writers run on one game thread.
// body = the whole function as decoded from the real game's F6 dump (code-20261219-023439.txt), checked at the start.
// The game's code is not stored here: each check is a length and an FNV-1a hash of the bytes expected at that address.
constexpr uint64_t FnvOf(const uint8_t* p, int n) { uint64_t h = 1469598103934665603ull; for (int i = 0; i < n; ++i) { h ^= p[i]; h *= 1099511628211ull; } return h; }
struct GcTarget {
    const char* name; uint32_t sigRva; uint64_t sigHash; int sigLen; bool padBefore; uint32_t writeRva; uint32_t ripAfter; uint32_t knownStart; uint32_t callerRet;
    uint32_t bodyRva; int bodyLen; uint64_t bodyHash;
};
static constexpr GcTarget kTargets[5] = {
    {"camera matrix copy (rows +0xE0..+0x110; the float position write)", 0x134C0C3, 0xe4ff797c77f5034full, 16, false, 0x134C0CB, 0x134C0D3, 0, 0x1351916, 0x134C0A0, 52, 0x55b040a2de4a1392ull},
    {"double position copy (mov [rcx+0x130],rax)", 0x134E88A, 0x3a7e900070b9e50dull, 16, false, 0x134E893, 0x134E89A, 0x134E890, 0x1329358, 0x134E890, 44, 0x49dcc74de682bb28ull},
    {"fov setter (vmovss [rcx+0x194],xmm1)", 0x134CED8, 0x7d615241ecdfd97dull, 16, true, 0x134CEE0, 0x134CEE8, 0x134CEE0, 0x1080430, 0x134CEE0, 16, 0x6b074cd2a5af1292ull},
    {"float position copy 2 (vmovaps [rcx+0x120],xmm0)", 0x134E948, 0x9268b51bbef11a7full, 16, true, 0x134E954, 0x134E95C, 0x134E950, 0, 0x134E950, 13, 0x73260b2c3b8d8385ull},
    {"aspect setter (vmovss [rcx+0x190],xmm1)", 0x134B9E8, 0xc983f4bfb737434aull, 16, true, 0x134B9F0, 0x134B9F8, 0x134B9F0, 0, 0x134B9F0, 16, 0x178cfdd5fca9239eull},
};
static bool CheckBody(const GcTarget& t, std::string& detail) {
    uint8_t cur[64] = {};
    if (!GcRead(cur, (void*)(kImageBase + t.bodyRva), t.bodyLen)) { detail = Fmt("function body at RVA 0x%lx unreadable", (unsigned long)t.bodyRva); return false; }
    if (FnvOf(cur, t.bodyLen) != t.bodyHash) {
        std::string got; for (int i = 0; i < t.bodyLen; ++i) got += Fmt("%02x ", cur[i]);
        detail = Fmt("function body at RVA 0x%lx DIFFERS from the known one (found %s)", (unsigned long)t.bodyRva, got.c_str());
        return false;
    }
    detail = Fmt("whole %d-byte function body at RVA 0x%lx MATCHES", t.bodyLen, (unsigned long)t.bodyRva);
    return true;
}
// a decoded instruction that changes control flow (or cannot be decoded)
static bool IsFlow(const uint8_t* p, int* len) {
    hde64s hs; *len = (int)hde64_disasm(p, &hs);
    if ((hs.flags & F_ERROR) || *len <= 0) return true;
    uint8_t o = hs.opcode;
    if (o == 0xc3 || o == 0xc2 || o == 0xcb || o == 0xca || o == 0xcc || o == 0xcd || o == 0xe8 || o == 0xe9 || o == 0xeb || (o >= 0x70 && o <= 0x7f) || (o >= 0xe0 && o <= 0xe3)) return true;
    if (o == 0x0f && hs.opcode2 >= 0x80 && hs.opcode2 <= 0x8f) return true;
    if (o == 0xff && hs.modrm_reg >= 2 && hs.modrm_reg <= 5) return true;
    return false;
}
// Phase 6 rule: start s is proven if the byte before s is int3 padding, every instruction from s to the write decodes as
// straight-line code (no branch/call/ret) and lands exactly on the write, and from the write on straight-line code
// reaches a ret followed by int3 padding.
static uint32_t ProveLeafStart(uint32_t writeRva, std::string& how) {
    uint8_t b[768];
    uintptr_t base = kImageBase + writeRva - 256;
    if (!GcRead(b, (void*)base, sizeof(b))) { how = "code window unreadable"; return 0; }
    int w = 256;
    int s = -1;
    for (int i = w; i >= 1; --i) if (b[i - 1] == 0xcc && b[i] != 0xcc) { s = i; break; }
    if (s < 0) { how = "no int3 padding within 256 bytes before the write"; return 0; }
    int ip = s, len = 0, n = 0;
    while (ip < w) { if (IsFlow(b + ip, &len)) { how = Fmt("instruction at RVA 0x%lx between the padding and the write is a branch/call/ret or undecodable", (unsigned long)(writeRva - 256 + ip)); return 0; } ip += len; ++n; }
    if (ip != w) { how = "decoding from the padding does not land on the write instruction"; return 0; }
    while (ip < 700) {
        if (b[ip] == 0xc3) {
            if (b[ip + 1] != 0xcc) { how = "the ret is not followed by int3 padding"; return 0; }
            how = Fmt("proven: int3 padding before RVA 0x%lx, %d straight-line instructions to the write, ret at RVA 0x%lx followed by padding",
                      (unsigned long)(writeRva - 256 + s), n, (unsigned long)(writeRva - 256 + ip));
            return writeRva - 256 + s;
        }
        if (IsFlow(b + ip, &len)) { how = Fmt("branch/call before the ret at RVA 0x%lx", (unsigned long)(writeRva - 256 + ip)); return 0; }
        ip += len;
    }
    how = "no ret within the window";
    return 0;
}

static bool CheckSig(const GcTarget& t, std::string& detail) {
    uint8_t cur[16] = {};
    if (!GcRead(cur, (void*)(kImageBase + t.sigRva), t.sigLen)) { detail = Fmt("RVA 0x%lx unreadable", (unsigned long)t.sigRva); return false; }
    std::string got; const bool ok = FnvOf(cur, t.sigLen) == t.sigHash;
    for (int i = 0; i < t.sigLen; ++i) got += Fmt("%02x ", cur[i]);
    detail = ok ? Fmt("signature at RVA 0x%lx MATCHES (%s)", (unsigned long)t.sigRva, got.c_str())
                : Fmt("signature at RVA 0x%lx DIFFERS: found %s", (unsigned long)t.sigRva, got.c_str());
    return ok;
}

// Function start for a target: (1) .pdata primary entry, (2) the known start if its signature includes the bytes in front of
// it (int3 padding or the previous function's ret) and .pdata does not contradict it, else (3) none.
// 'how' explains the decision; returns 0 if no trustworthy start.
static uint32_t FunctionStart(const GcImage& g, const GcTarget& t, std::string& how) {
    GcFunc f;
    bool inPdata = LookupPdata(g, t.writeRva, f);
    if (inPdata) {
        if (t.knownStart && f.primary.BeginAddress != t.knownStart) {
            how = Fmt("CONFLICT: .pdata says the function starts at 0x%lx but the signature says 0x%lx; refusing", (unsigned long)f.primary.BeginAddress, (unsigned long)t.knownStart);
            return 0;
        }
        how = Fmt("from .pdata: %s", f.text.c_str());
        return f.primary.BeginAddress;
    }
    std::string leaf;
    uint32_t ls = ProveLeafStart(t.writeRva, leaf);
    if (ls && (!t.knownStart || ls == t.knownStart)) {
        how = Fmt("no .pdata entry (leaf function); start %s", leaf.c_str());
        return ls;
    }
    if (t.knownStart) {
        how = Fmt("no .pdata entry (%s); start 0x%lx is proven by the signature (the bytes before it are %s, and the write is the first instruction)",
                  f.text.c_str(), (unsigned long)t.knownStart, t.padBefore ? "int3 padding" : "the previous function's ret");
        return t.knownStart;
    }
    how = Fmt("no .pdata entry (%s) and no proven start (%s); refusing to guess a function boundary", f.text.c_str(), leaf.c_str());
    return 0;
}

// ================================================================ small x64 decoder for the dump (HDE64 for lengths)
static const char* kR64[16] = {"rax","rcx","rdx","rbx","rsp","rbp","rsi","rdi","r8","r9","r10","r11","r12","r13","r14","r15"};
static const char* kR32[16] = {"eax","ecx","edx","ebx","esp","ebp","esi","edi","r8d","r9d","r10d","r11d","r12d","r13d","r14d","r15d"};
static const char* kR16[16] = {"ax","cx","dx","bx","sp","bp","si","di","r8w","r9w","r10w","r11w","r12w","r13w","r14w","r15w"};
static const char* kR8[16] = {"al","cl","dl","bl","spl","bpl","sil","dil","r8b","r9b","r10b","r11b","r12b","r13b","r14b","r15b"};
static const char* kCC[16] = {"o","no","b","ae","e","ne","be","a","s","ns","p","np","l","ge","le","g"};

struct Dec { int len; std::string text; bool ok; };
static std::string Reg(int r, int size) { return size == 8 ? kR64[r & 15] : size == 4 ? kR32[r & 15] : size == 2 ? kR16[r & 15] : kR8[r & 15]; }

static Dec Decode(const uint8_t* p, uintptr_t ip) {
    hde64s hs; Dec d{};
    d.len = (int)hde64_disasm(p, &hs);
    if ((hs.flags & F_ERROR) || d.len <= 0) { d.len = d.len > 0 ? d.len : 1; d.text = "(undecodable)"; return d; }
    d.ok = true;
    // VEX fields (hde64 reports the escape in opcode and the real opcode in opcode2)
    bool vex = hs.opcode == 0xc4 || hs.opcode == 0xc5;
    int R = hs.rex_r, X = hs.rex_x, B = hs.rex_b, W = hs.rex_w, vvvv = 0, L = 0, pp = 0, map = 1;
    if (vex) {
        int i = 0; while (p[i] != 0xc4 && p[i] != 0xc5 && i < 4) ++i;
        if (p[i] == 0xc5) { R = !(p[i + 1] >> 7); vvvv = (~p[i + 1] >> 3) & 15; L = (p[i + 1] >> 2) & 1; pp = p[i + 1] & 3; X = 0; B = 0; W = 0; }
        else { R = !(p[i + 1] >> 7); X = !((p[i + 1] >> 6) & 1); B = !((p[i + 1] >> 5) & 1); map = p[i + 1] & 31; W = p[i + 2] >> 7; vvvv = (~p[i + 2] >> 3) & 15; L = (p[i + 2] >> 2) & 1; pp = p[i + 2] & 3; }
    }
    int disp = (hs.flags & F_DISP8) ? (int8_t)hs.disp.disp8 : (hs.flags & F_DISP32) ? (int32_t)hs.disp.disp32 : 0;
    auto mem = [&](int size, bool xmm) -> std::string {   // r/m operand
        if (hs.modrm_mod == 3) return xmm ? Fmt("%smm%d", L ? "y" : "x", hs.modrm_rm | (B << 3)) : Reg(hs.modrm_rm | (B << 3), size);
        std::string s;
        if (hs.modrm_mod == 0 && hs.modrm_rm == 5) return Fmt("[rip%+d = 0x%llx]", disp, (unsigned long long)(ip + d.len + disp));
        if (hs.modrm_rm == 4) {
            int base = hs.sib_base | (B << 3), idx = hs.sib_index | (X << 3);
            if (!(hs.modrm_mod == 0 && (hs.sib_base & 7) == 5)) s = kR64[base];
            if (idx != 4) s += Fmt("%s%s*%d", s.empty() ? "" : "+", kR64[idx], 1 << hs.sib_scale);
        } else s = kR64[hs.modrm_rm | (B << 3)];
        if (disp || s.empty()) s += Fmt("%s0x%x", disp < 0 ? "-" : (s.empty() ? "" : "+"), disp < 0 ? -disp : disp);
        return "[" + s + "]";
    };
    int osz = W ? 8 : hs.p_66 ? 2 : 4;
    int reg = hs.modrm_reg | (R << 3);
    uint8_t op = hs.opcode;
    auto rel = [&](int64_t r) { return Fmt("0x%llx", (unsigned long long)(ip + d.len + r)); };
    if (vex && map == 1) {
        uint8_t o = hs.opcode2;
        const char* sfx[4] = {"ps", "pd", "ss", "sd"};
        std::string x = Fmt("%smm%d", L ? "y" : "x", reg), v = Fmt("%smm%d", L ? "y" : "x", vvvv);
        switch (o) {
        case 0x10: d.text = Fmt("v%s%s %s, %s", pp >= 2 ? "mov" : "movu", sfx[pp], x.c_str(), (pp >= 2 && hs.modrm_mod == 3) ? (v + ", " + mem(0, true)).c_str() : mem(0, true).c_str()); return d;
        case 0x11: d.text = Fmt("v%s%s %s, %s", pp >= 2 ? "mov" : "movu", sfx[pp], mem(0, true).c_str(), x.c_str()); return d;
        case 0x28: d.text = Fmt("vmova%s %s, %s", sfx[pp & 1], x.c_str(), mem(0, true).c_str()); return d;
        case 0x29: d.text = Fmt("vmova%s %s, %s", sfx[pp & 1], mem(0, true).c_str(), x.c_str()); return d;
        case 0x6f: d.text = Fmt("vmovdq%s %s, %s", pp == 1 ? "a" : "u", x.c_str(), mem(0, true).c_str()); return d;
        case 0x7f: d.text = Fmt("vmovdq%s %s, %s", pp == 1 ? "a" : "u", mem(0, true).c_str(), x.c_str()); return d;
        case 0x2e: case 0x2f: d.text = Fmt("v%scomi%s %s, %s", o == 0x2e ? "u" : "", sfx[pp & 1 ? 3 : 2], x.c_str(), mem(0, true).c_str()); return d;
        case 0x51: case 0x54: case 0x55: case 0x56: case 0x57: case 0x58: case 0x59: case 0x5c: case 0x5d: case 0x5e: case 0x5f: case 0x14: case 0x15: case 0xc6: {
            const char* n = o == 0x51 ? "sqrt" : o == 0x54 ? "and" : o == 0x55 ? "andn" : o == 0x56 ? "or" : o == 0x57 ? "xor" : o == 0x58 ? "add" : o == 0x59 ? "mul" :
                            o == 0x5c ? "sub" : o == 0x5d ? "min" : o == 0x5e ? "div" : o == 0x5f ? "max" : o == 0x14 ? "unpckl" : o == 0x15 ? "unpckh" : "shuf";
            d.text = Fmt("v%s%s %s, %s, %s%s", n, sfx[pp], x.c_str(), v.c_str(), mem(0, true).c_str(), o == 0xc6 ? Fmt(", 0x%x", hs.imm.imm8).c_str() : ""); return d;
        }
        case 0x5a: d.text = Fmt("vcvt%s2%s %s, %s, %s", sfx[pp], pp == 2 ? "sd" : pp == 3 ? "ss" : pp == 0 ? "pd" : "ps", x.c_str(), v.c_str(), mem(0, true).c_str()); return d;
        case 0x77: d.text = L ? "vzeroall" : "vzeroupper"; return d;
        default: d.text = Fmt("(VEX 0F %02x pp%d L%d)", o, pp, L); return d;
        }
    }
    if (vex) { d.text = Fmt("(VEX map %d op %02x)", map, hs.opcode2); return d; }
    if (op == 0x0f) {
        uint8_t o = hs.opcode2;
        const char* sfx = hs.p_rep == 0xf3 ? "ss" : hs.p_rep == 0xf2 ? "sd" : hs.p_66 ? "pd" : "ps";
        std::string x = Fmt("xmm%d", reg);
        if (o >= 0x80 && o <= 0x8f) { d.text =Fmt("j%s %s", kCC[o & 15], rel((int32_t)hs.imm.imm32).c_str()); return d; }
        if (o >= 0x40 && o <= 0x4f) { d.text = Fmt("cmov%s %s, %s", kCC[o & 15], Reg(reg, osz).c_str(), mem(osz, false).c_str()); return d; }
        if (o >= 0x90 && o <= 0x9f) { d.text = Fmt("set%s %s", kCC[o & 15], mem(1, false).c_str()); return d; }
        switch (o) {
        case 0x1f: d.text = "nop (multi-byte)"; return d;
        case 0x10: d.text = Fmt("mov%s%s %s, %s", (hs.p_rep ? "" : "u"), sfx, x.c_str(), mem(0, true).c_str()); return d;
        case 0x11: d.text = Fmt("mov%s%s %s, %s", (hs.p_rep ? "" : "u"), sfx, mem(0, true).c_str(), x.c_str()); return d;
        case 0x28: d.text = Fmt("mova%s %s, %s", hs.p_66 ? "pd" : "ps", x.c_str(), mem(0, true).c_str()); return d;
        case 0x29: d.text = Fmt("mova%s %s, %s", hs.p_66 ? "pd" : "ps", mem(0, true).c_str(), x.c_str()); return d;
        case 0x57: d.text = Fmt("xor%s %s, %s", sfx, x.c_str(), mem(0, true).c_str()); return d;
        case 0x58: case 0x59: case 0x5c: case 0x5e: d.text = Fmt("%s%s %s, %s", o == 0x58 ? "add" : o == 0x59 ? "mul" : o == 0x5c ? "sub" : "div", sfx, x.c_str(), mem(0, true).c_str()); return d;
        case 0xb6: case 0xb7: d.text = Fmt("movzx %s, %s", Reg(reg, osz).c_str(), mem(o == 0xb6 ? 1 : 2, false).c_str()); return d;
        case 0xbe: case 0xbf: d.text = Fmt("movsx %s, %s", Reg(reg, osz).c_str(), mem(o == 0xbe ? 1 : 2, false).c_str()); return d;
        case 0xaf: d.text = Fmt("imul %s, %s", Reg(reg, osz).c_str(), mem(osz, false).c_str()); return d;
        default: d.text = Fmt("(0F %02x)", o); return d;
        }
    }
    if (op >= 0x50 && op <= 0x57) { d.text = Fmt("push %s", kR64[(op & 7) | (B << 3)]); return d; }
    if (op >= 0x58 && op <= 0x5f) { d.text = Fmt("pop %s", kR64[(op & 7) | (B << 3)]); return d; }
    if (op >= 0x70 && op <= 0x7f) { d.text = Fmt("j%s %s", kCC[op & 15], rel((int8_t)hs.imm.imm8).c_str()); return d; }
    if (op >= 0xb8 && op <= 0xbf) { d.text = W ? Fmt("mov %s, 0x%llx", kR64[(op & 7) | (B << 3)], (unsigned long long)hs.imm.imm64) : Fmt("mov %s, 0x%x", kR32[(op & 7) | (B << 3)], hs.imm.imm32); return d; }
    if (op < 0x40 && (op & 7) < 4) {
        static const char* alu[8] = {"add", "or", "adc", "sbb", "and", "sub", "xor", "cmp"};
        int sz = (op & 1) ? osz : 1;
        d.text = (op & 2) ? Fmt("%s %s, %s", alu[op >> 3], Reg(reg, sz).c_str(), mem(sz, false).c_str()) : Fmt("%s %s, %s", alu[op >> 3], mem(sz, false).c_str(), Reg(reg, sz).c_str());
        return d;
    }
    switch (op) {
    case 0xc3: d.text = "ret"; return d;
    case 0xc2: d.text = Fmt("ret 0x%x", hs.imm.imm16); return d;
    case 0xcc: d.text = "int3"; return d;
    case 0x90: d.text = "nop"; return d;
    case 0xe8: d.text = Fmt("call %s", rel((int32_t)hs.imm.imm32).c_str()); return d;
    case 0xe9: d.text = Fmt("jmp %s", rel((int32_t)hs.imm.imm32).c_str()); return d;
    case 0xeb: d.text = Fmt("jmp %s", rel((int8_t)hs.imm.imm8).c_str()); return d;
    case 0x88: case 0x89: { int sz = op == 0x88 ? 1 : osz; d.text = Fmt("mov %s, %s", mem(sz, false).c_str(), Reg(reg, sz).c_str()); return d; }
    case 0x8a: case 0x8b: { int sz = op == 0x8a ? 1 : osz; d.text = Fmt("mov %s, %s", Reg(reg, sz).c_str(), mem(sz, false).c_str()); return d; }
    case 0x8d: d.text = Fmt("lea %s, %s", Reg(reg, osz).c_str(), mem(osz, false).c_str()); return d;
    case 0x63: d.text = Fmt("movsxd %s, %s", Reg(reg, 8).c_str(), mem(4, false).c_str()); return d;
    case 0x84: case 0x85: { int sz = op == 0x84 ? 1 : osz; d.text = Fmt("test %s, %s", mem(sz, false).c_str(), Reg(reg, sz).c_str()); return d; }
    case 0x87: d.text = Fmt("xchg %s, %s", mem(osz, false).c_str(), Reg(reg, osz).c_str()); return d;
    case 0xc6: d.text = Fmt("mov %s, 0x%x", mem(1, false).c_str(), hs.imm.imm8); return d;
    case 0xc7: d.text = Fmt("mov %s, 0x%x", mem(osz, false).c_str(), hs.imm.imm32); return d;
    case 0x80: case 0x81: case 0x83: {
        static const char* alu[8] = {"add", "or", "adc", "sbb", "and", "sub", "xor", "cmp"};
        int sz = op == 0x80 ? 1 : osz; long long im = op == 0x81 ? (int32_t)hs.imm.imm32 : (int8_t)hs.imm.imm8;
        d.text = Fmt("%s %s, %lld", alu[hs.modrm_reg], mem(sz, false).c_str(), im); return d;
    }
    case 0xff: {
        static const char* g5[8] = {"inc", "dec", "call", "callf", "jmp", "jmpf", "push", "?"};
        d.text = Fmt("%s %s", g5[hs.modrm_reg], mem(hs.modrm_reg >= 2 && hs.modrm_reg <= 6 ? 8 : osz, false).c_str()); return d;
    }
    case 0xf6: case 0xf7: {
        static const char* g3[8] = {"test", "test", "not", "neg", "mul", "imul", "div", "idiv"};
        d.text = Fmt("%s %s", g3[hs.modrm_reg], mem(op == 0xf6 ? 1 : osz, false).c_str()); return d;
    }
    case 0xc1: case 0xd1: case 0xd3: case 0xc0: {
        static const char* g2[8] = {"rol", "ror", "rcl", "rcr", "shl", "shr", "sal", "sar"};
        d.text = Fmt("%s %s, %s", g2[hs.modrm_reg], mem(op == 0xc0 ? 1 : osz, false).c_str(), op == 0xd3 ? "cl" : op == 0xd1 ? "1" : Fmt("%u", hs.imm.imm8).c_str()); return d;
    }
    case 0x68: d.text = Fmt("push 0x%x", hs.imm.imm32); return d;
    case 0x6a: d.text = Fmt("push %d", (int8_t)hs.imm.imm8); return d;
    case 0xa8: d.text = Fmt("test al, 0x%x", hs.imm.imm8); return d;
    case 0xa9: d.text = Fmt("test %s, 0x%x", W ? "rax" : "eax", hs.imm.imm32); return d;
    case 0x3d: case 0x05: case 0x2d: case 0x25: case 0x0d: case 0x35:
        d.text = Fmt("%s %s, 0x%x", op == 0x3d ? "cmp" : op == 0x05 ? "add" : op == 0x2d ? "sub" : op == 0x25 ? "and" : op == 0x0d ? "or" : "xor", W ? "rax" : "eax", hs.imm.imm32); return d;
    }
    d.text = Fmt("(opcode %02x)", op);
    return d;
}

// Linear decode of [from, to) for the dump. If 'start' (a known instruction boundary <= from) is given, decoding begins
// there so instruction boundaries are right; otherwise it tries start offsets 0..15 and keeps the one that lands exactly on
// 'mustHit' (a known instruction boundary inside the window).
static std::string Listing(uintptr_t from, uintptr_t to, uintptr_t start, uintptr_t mustHit, const char* markA, uintptr_t markAddr) {
    std::string out;
    uintptr_t s = start;
    const char* how = "decoded from the function start";
    if (s && s > from && s < to) { mustHit = s; s = 0; }   // the function starts inside the window: align on it
    if (!s || s > from || from - s > 65536) {
        s = 0; how = "alignment chosen by trial decoding so that it lands exactly on a known boundary (the function start if it is in the window, else the write / return address)";
        for (uintptr_t c = from; c < from + 16 && !s; ++c) {
            uintptr_t ip = c; uint8_t b[16];
            while (ip < mustHit) { if (!GcRead(b, (void*)ip, 16)) break; ip += Decode(b, ip).len; }
            if (ip == mustHit) s = c;
        }
        if (!s) { s = from; how = "NO alignment found; decoding from the window start (boundaries may be wrong until it resyncs)"; }
    }
    out += Fmt("    (%s)\n", how);
    uintptr_t ip = s;
    while (ip < to) {
        uint8_t b[16];
        if (!GcRead(b, (void*)ip, 16)) { out += Fmt("    %p  (unreadable)\n", (void*)ip); break; }
        Dec d = Decode(b, ip);
        if (ip >= from) {
            std::string hx; for (int i = 0; i < d.len && i < 15; ++i) hx += Fmt("%02x ", b[i]);
            out += Fmt("    %s%p  RVA 0x%07llx  %-36s %s%s\n", ip == markAddr ? "=>" : "  ", (void*)ip, (unsigned long long)(ip - kImageBase), hx.c_str(), d.text.c_str(),
                       ip == markAddr ? Fmt("   <== %s", markA).c_str() : "");
        }
        ip += d.len;
    }
    return out;
}
static std::string HexWindow(uintptr_t from, uintptr_t to) {
    std::string out;
    for (uintptr_t a = from; a < to; a += 16) {
        uint8_t b[16];
        if (!GcRead(b, (void*)a, 16)) { out += Fmt("    %p  (unreadable)\n", (void*)a); continue; }
        std::string hx; for (int i = 0; i < 16; ++i) hx += Fmt("%02x%s", b[i], i == 7 ? "  " : " ");
        out += Fmt("    %p  RVA 0x%07llx  %s\n", (void*)a, (unsigned long long)(a - kImageBase), hx.c_str());
    }
    return out;
}

// ================================================================ F6: code dump (read only)
static volatile LONG g_dumpBusy = 0;
static DWORD WINAPI CodeDumpThread(void*) {
    Guard([] {
        double t0 = NowSec();
        const GcImage* g = GetImage();
        std::string r = "# vrhook F6 code dump (read only; nothing is written to the game)\n";
        r += ImageReport(*g) + "\n";
        if (!g->mapped) r += "Nothing is mapped at 0x140000000: no game code to dump.\n";
        else {
            for (const GcTarget& t : kTargets) {
                r += Fmt("## %s\n", t.name);
                std::string sig; bool ok = CheckSig(t, sig);
                r += "  " + sig + "\n";
                std::string how; uint32_t st = g->headers ? FunctionStart(*g, t, how) : (t.knownStart ? t.knownStart : 0);
                if (!g->headers) how = t.knownStart ? "no PE header, so no .pdata; using the start proven by the signature" : "no PE header, so no .pdata; no proven start";
                r += Fmt("  function start: %s -> %s\n", how.c_str(), st ? Fmt("RVA 0x%lx", (unsigned long)st).c_str() : "NONE");
                if (!ok) r += "  (signature differs: this is not the expected build or the code changed; hooks would refuse)\n";
                uintptr_t rip = kImageBase + t.ripAfter, w = kImageBase + t.writeRva;
                r += Fmt("  writer: write instruction at RVA 0x%lx, RIP after it 0x%lx. 512 bytes around the RIP:\n", (unsigned long)t.writeRva, (unsigned long)t.ripAfter);
                r += HexWindow(rip - 256, rip + 256);
                r += "  decode:\n" + Listing(rip - 256, rip + 256, st ? kImageBase + st : 0, w, "the write F8 saw", w);
                if (!t.callerRet) { r += "\n"; continue; }
                uintptr_t cr = kImageBase + t.callerRet;
                GcFunc cf; bool cin = g->headers && LookupPdata(*g, t.callerRet - 1, cf);
                r += Fmt("  caller return address RVA 0x%lx (heuristic frame from F8): %s\n", (unsigned long)t.callerRet, cin ? cf.text.c_str() : (g->headers ? cf.text.c_str() : "no .pdata"));
                r += HexWindow(cr - 128, cr + 128);
                r += "  decode:\n" + Listing(cr - 128, cr + 128, cin ? kImageBase + cf.primary.BeginAddress : 0, cr, "return address (instruction after the call)", cr);
                r += "\n";
            }
        }
        SYSTEMTIME tm; GetLocalTime(&tm);
        wchar_t name[96]; swprintf_s(name, L"\\code-%04u%02u%02u-%02u%02u%02u.txt", tm.wYear, tm.wMonth, tm.wDay, tm.wHour, tm.wMinute, tm.wSecond);
        std::wstring path = g_logsDir + name;
        HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) { DWORD wr; WriteFile(h, r.data(), (DWORD)r.size(), &wr, nullptr); CloseHandle(h); }
        Logf("F6: code dump written: %ls (%.2f s)", path.c_str(), NowSec() - t0);
    });
    InterlockedExchange(&g_dumpBusy, 0);
    return 0;
}

void GameCodeDump(const char* why) {
    GameImageLog("first Phase-5 hotkey");
    if (InterlockedCompareExchange(&g_dumpBusy, 1, 0) != 0) { Logf("F6 (%s) ignored: a code dump is in progress", why); return; }
    Logf("F6 code dump requested by %s (read only)", why);
    HANDLE t = CreateThread(nullptr, 0, CodeDumpThread, nullptr, 0, nullptr);
    if (t) CloseHandle(t); else InterlockedExchange(&g_dumpBusy, 0);
}

// ================================================================ hooks: F7 fov, F3 decoupled fov (setter side), F5 pose, F4 all off
// Everything is OFF by default and only installed on a key press. Before installing: 16-byte window signature, whole
// function body, function start (.pdata, padding + straight-line decode, or proven by the signature). Nothing is
// installed if any check fails. Off = MinHook detour disabled (original bytes back, re-verified) and every field that
// still holds our value restored. Trampolines are never freed. Every mode reverts to OFF by itself after 40 s.
#include "../third_party/minhook/include/MinHook.h"

void GameCycleF3Off(const char* why);
void GameCycleView(const char* why);
static void SetFollow(bool on, uintptr_t anchor, const char* key);
static void ViewAllOffIfUnused(const char* why);
void GameTogglePoseChannel(const char* why);
const char* GameViewModeName();
extern "C" {
void* g_vrFovTramp = nullptr;
void* g_vrPostTramp[4] = {nullptr, nullptr, nullptr, nullptr};
void VrFovStub();
void* g_vrAspTramp = nullptr;
void VrAspStub();
float VrAspFilter(void* obj, float aspect, uintptr_t ret);
void VrPostEntry0();
void VrPostEntry1();
void VrPostEntry2();
void VrPostEntry3();
float VrFovFilter(void* obj, float fov, uintptr_t ret);
uintptr_t VrPostEnter(int which, uintptr_t rcx, uintptr_t ret);
uintptr_t VrPostLeave(int which);
}
static const double kAutoRevertSec = 40.0;
enum { H_MATRIX = 0, H_DOUBLE = 1, H_FLOAT4 = 2, H_VIEW = 3, H_FOV = 4 };
static const char* kHookName[5] = {"matrix copy", "double copy", "float4 copy", "view writer", "fov setter"};
static const int kPoseTarget[3] = {0, 1, 3};   // kTargets index per post hook

// distinct (hook, caller return address, rcx, input fov) records, filled lock-free on the game thread
struct CallRec { volatile LONG used; int which; uintptr_t ret, rcx; float fovIn; volatile LONG count; };
static const int kMaxRec = 96;
static CallRec g_rec[kMaxRec];
static volatile LONG g_recOn = 0, g_recDropped = 0;
static void Record(int which, uintptr_t ret, uintptr_t rcx, float fovIn) {
    if (!g_recOn) return;
    for (int i = 0; i < kMaxRec; ++i) {
        CallRec& r = g_rec[i];
        if (r.used == 2 && r.which == which && r.ret == ret && r.rcx == rcx && (which != H_FOV || r.fovIn == fovIn)) { InterlockedIncrement(&r.count); return; }
        if (r.used == 0 && InterlockedCompareExchange(&r.used, 1, 0) == 0) {
            r.which = which; r.ret = ret; r.rcx = rcx; r.fovIn = fovIn; r.count = 1;
            InterlockedExchange(&r.used, 2);
            return;
        }
    }
    InterlockedIncrement(&g_recDropped);
}

// ---- shared state (written by the hotkey/render threads, read by the game thread)
static std::atomic<int> g_fovMode{0};            // F7: 0 off, 1 = 70, 2 = 90
static std::atomic<int> g_f3Mode{0};             // F3: 0 off, 1 = 50, 2 = 90, 3 = 120
static std::atomic<float> g_fovTarget{0};        // value the setter gets for the main object while F7 or F3 is on
static std::atomic<uintptr_t> g_fovBase{0};      // camera object base (anchor - 0x110); 0 = pass everything through
static std::atomic<float> g_fovGameIn{0};        // last fov the game itself passed for the main object
static std::atomic<int> g_poseMode{0};           // F5: 0 off, 1 = +1 m, 2 = -1 m, 3 = yaw +15, 4 = yaw -15
static std::atomic<uintptr_t> g_poseBase{0};     // 0 = pass through
static std::atomic<uintptr_t> g_mainBase{0};     // camera object base for labelling
static volatile LONG g_fovCalls = 0, g_fovOverrides = 0;
struct PoseStats { volatile LONG calls, applied, otherObj, stillOurs, badRows, writeFail, notNeeded; };
static PoseStats g_ps[4];
static std::atomic<bool> g_chanOn{false};          // Phase 8: pose channel mode
static double g_offW[3] = {}; static volatile bool g_followOn = false;   // world offset of the eye for the position copies
static std::atomic<int> g_viewMode{0};           // F2: 0 off, 1 yaw +15, 2 yaw -15, 3 pitch +10, 4 pitch -10
static std::atomic<uintptr_t> g_viewBase{0};
static float g_gameV[16], g_outV[16]; static volatile bool g_haveV = false;
static double g_viewGameF[3], g_viewOutF[3], g_viewGameP[3], g_viewOutP[3], g_viewGameR[3], g_viewOutR[3];
// vrhook_st4: the main camera object is recognised by the CODE that writes it, not by a memory scan: in all traces since
// 2026-12-19 (several object addresses) the call returning to RVA 0x132947E wrote the view of the main camera object and of
// no other one. While the pose channel is on, every such call (re)points our bases at its rcx - no F10, no F8b.
static const uint32_t kMainViewRet = 0x132947E;
static std::atomic<uint32_t> g_adoptN{0}; static std::atomic<uintptr_t> g_adopted{0}; static std::atomic<int64_t> g_viewAppliedQpc{0}, g_viewSeenQpc{0};
static std::atomic<uint32_t> g_badViewN{0}, g_rowsTurnedN{0};
std::string GameViewText() { return Fmt("view writer: applied %ld, refused (bad rows) %ld, with turned object rows (refused before st5) %u", g_ps[3].applied, g_ps[3].badRows, g_rowsTurnedN.load()); }
static uint32_t g_viewHookStart = 0; static bool g_viewHooked = false;
static std::vector<std::pair<uint32_t, void*>> g_viewCreated;   // (start RVA, trampoline) hooks created so far
// game thread: what the game wrote (game*) and what we wrote on top (out*); restore puts game* back if out* is still there
static float g_gameM[16], g_outM[16]; static double g_gameD[4], g_outD[4]; static float g_gameQ[4], g_outQ[4];
static volatile bool g_haveM = false, g_haveD = false, g_haveQ = false;
static bool g_aspCreated = false;
static bool g_fovHooked = false, g_fovCreated = false, g_poseHooked = false, g_poseCreated[3] = {};
static uint32_t g_poseStart[3] = {};
static double g_changeAt = -1; static bool g_reported = true; static std::string g_changeWhat;
static double g_onAt[4] = {};                    // F7, F5, F3, F2 last press time (auto revert)
static uint32_t g_hkBad = 0; static std::atomic<bool> g_autoOff{false};
struct Follow { uint32_t frames = 0, followed = 0; };
static Follow g_fol[4];                          // F7, F5, F3, F2
static uint32_t g_noMain[4] = {}; static std::string g_lastRejects;
static double g_lastB2Fov = 0, g_lastB2Pos[3] = {}, g_lastB2Fwd[3] = {};
static double g_lastStateLog = 0;

static const char* kPoseName[5] = {"OFF", "+1 m (right)", "-1 m (left)", "yaw +15 deg", "yaw -15 deg"};
static const float kF3Fov[4] = {0, 50, 90, 120};
bool GameHooksActive() { return g_fovMode.load() != 0 || g_poseMode.load() != 0 || g_f3Mode.load() != 0 || g_viewMode.load() != 0 || g_chanOn.load(); }
bool GameChanOn() { return g_chanOn.load(); }
bool GameChanLive() {   // the head pose really reached a game view within the last 0.4 s (false in menus/loading: no game camera)
    LARGE_INTEGER t, f; QueryPerformanceCounter(&t); QueryPerformanceFrequency(&f);
    int64_t a = g_viewAppliedQpc.load(std::memory_order_relaxed);
    return g_chanOn.load() && a && t.QuadPart - a < f.QuadPart * 2 / 5;
}      // Phase 9
int GameF3Mode() { return g_f3Mode.load(); }       // Phase 9: 0 off, 1 = 50, 2 = 90, 3 = 120
bool GamePoseOn() { return g_poseMode.load() != 0; }
bool GameF3On() { return g_f3Mode.load() != 0; }

// ---- vrhook_st6: the whole projection of the camera object, not only its fov (docs\vr.md phase 13)
// The object keeps fov at +0x194 and aspect at +0x190; the fov setter and the aspect setter (RVA 0x134B9F0, same class, three vtable slots
// further) both only store and mark the projection dirty (+0x270); RVA 0x13348B0 builds all its projection matrices from both fields.
// So the aspect is stored right before the game's own fov store. Restored as soon as it is not wanted any more.
static std::atomic<float> g_natFov{0}, g_natAsp{0}, g_aspGame{0};
static uintptr_t g_aspObj = 0; static float g_aspOut = 0;   // the object that holds our aspect (game thread; g_fovBase changes on the same thread)
static std::atomic<uint32_t> g_aspWrites{0}, g_aspPutBack{0};
std::atomic<uint64_t> g_natMatch{0}, g_natOther{0};
void GameSetWideProj(float fovDeg, float aspect) {
    bool ok = fovDeg > 20 && fovDeg < 150 && aspect > 0.3f && aspect < 4;
    g_natAsp = ok ? aspect : 0; g_natFov = ok ? fovDeg : 0;
}
double GameRenderAspect() { return g_aspGame.load(std::memory_order_relaxed); }
static std::atomic<uint32_t> g_aspKept{0}; static std::atomic<bool> g_aspHooked{false};
NatStats GameNatStats() { return {g_aspWrites.load(), g_aspPutBack.load(), g_aspKept.load(), g_aspHooked.load(), g_natMatch.load(), g_natOther.load()}; }
static void AspectRestore() {   // only where our exact value still is
    if (!g_aspObj) return;
    float cur = 0; uintptr_t o = g_aspObj; g_aspObj = 0;
    if (GcRead(&cur, (void*)(o + 0x190), 4) && cur == g_aspOut) { __try { *(float*)(o + 0x190) = g_aspGame.load(); } __except (EXCEPTION_EXECUTE_HANDLER) {} }
}
static void AspectApply(uintptr_t o, float want) {
    float cur = 0;
    if (g_aspObj && g_aspObj != o) AspectRestore();   // another camera object is the main one now
    if (!GcRead(&cur, (void*)(o + 0x190), 4)) return;
    if (g_aspObj == o && cur == want) return;
    if (!(g_aspGame.load() > 0 && (cur == g_aspOut || cur == want))) {   // the game's own value (not ours, which a copied camera object may carry along)
        if (!(cur > 0.3f && cur < 4)) return;
        if (g_aspObj == o) g_aspPutBack++;
        g_aspGame = cur;
    }
    *(float*)(o + 0x190) = want; g_aspObj = o; g_aspOut = want; g_aspWrites++;
}
bool GameWideProj(double* xs, double* ys) {
    double f = g_natFov.load(), a = g_natAsp.load();
    if (!(f > 0 && a > 0) || !g_aspObj || VrFlat() || !g_f3Mode.load()) return false;
    *ys = 1 / std::tan(f * 3.14159265358979 / 360); *xs = *ys / a;
    return true;
}
// vrhook_st7: the game sets the aspect of its main camera again after every fov call (a queued command like the fov, same thread), so the value
// stored by VrFovFilter never reached the projection. The aspect setter is the only place in the camera class (constructors aside) that writes
// +0x190: its argument is replaced for the main object, and the game's own value is remembered (render target aspect, restore).
extern "C" float VrAspFilter(void* obj, float aspect, uintptr_t) {
    DWORD le = GetLastError();
    float out = aspect;
    __try {
        uintptr_t b = g_fovBase.load(std::memory_order_relaxed);
        if (b && (uintptr_t)obj == b && aspect > 0.3f && aspect < 4) {
            float want = g_natAsp.load(std::memory_order_relaxed);
            bool ours = g_aspGame.load() > 0 && g_aspOut > 0 && (aspect == g_aspOut || aspect == want);   // our own value read back from a camera object
            if (!ours) g_aspGame = aspect;
            if (want > 0 && g_natFov.load(std::memory_order_relaxed) > 0 && g_f3Mode.load(std::memory_order_relaxed) == 3 && !VrFlat()) {
                if (g_aspObj && g_aspObj != b) AspectRestore();
                g_aspObj = b; g_aspOut = want; out = want; g_aspKept++;
            } else {
                if (g_aspObj == b) g_aspObj = 0;   // the game's value is stored now: nothing left to restore
                if (ours) out = g_aspGame.load();
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { out = aspect; InterlockedIncrement(&g_faults); }
    SetLastError(le);
    return out;
}
extern "C" float VrFovFilter(void* obj, float fov, uintptr_t ret) {
    DWORD le = GetLastError();
    float out = fov;
    __try {
        InterlockedIncrement(&g_fovCalls);
        Record(H_FOV, ret, (uintptr_t)obj, fov);
        uintptr_t b = g_fovBase.load(std::memory_order_relaxed);
        if (b && (uintptr_t)obj == b && fov > 1 && fov < 179) {
            g_fovGameIn.store(fov, std::memory_order_relaxed);
            if (g_fovMode.load(std::memory_order_relaxed) || (g_f3Mode.load(std::memory_order_relaxed) && !VrFlat())) {   // flat screen: the game's own fov
                out = g_fovTarget.load(std::memory_order_relaxed);
                float nf = g_natFov.load(std::memory_order_relaxed);
                if (nf > 0 && g_f3Mode.load(std::memory_order_relaxed) == 3) { out = nf; AspectApply(b, g_natAsp.load(std::memory_order_relaxed)); } else AspectRestore();
                InterlockedIncrement(&g_fovOverrides);
            } else AspectRestore();
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { out = fov; InterlockedIncrement(&g_faults); }
    SetLastError(le);
    return out;
}

// per-thread return-address stacks from a fixed pool (no allocation on the game thread)
struct RetStack { uintptr_t ret[32]; uintptr_t rcx[32]; int n; };
static RetStack g_pool[512];
static volatile LONG g_poolUsed = 0;
static DWORD g_tls = TLS_OUT_OF_INDEXES;
extern "C" uintptr_t VrPostEnter(int which, uintptr_t rcx, uintptr_t ret) {
    DWORD le = GetLastError();
    uintptr_t intercept = 0;
    __try {
        which = which < 0 || which > 3 ? 0 : which;
        InterlockedIncrement(&g_ps[which].calls);
        Record(which, ret, rcx, 0);
        if (kMod && which == H_VIEW && ret == kImageBase + kMainViewRet) { LARGE_INTEGER t; QueryPerformanceCounter(&t); g_viewSeenQpc.store(t.QuadPart, std::memory_order_relaxed); }
        bool on = which == H_VIEW ? (g_viewMode.load(std::memory_order_relaxed) != 0 || g_chanOn.load(std::memory_order_relaxed)) : (g_poseMode.load(std::memory_order_relaxed) != 0 || g_followOn);
        if (g_tls != TLS_OUT_OF_INDEXES && on) {
            RetStack* s = (RetStack*)TlsGetValue(g_tls);
            if (!s) {
                LONG i = InterlockedIncrement(&g_poolUsed) - 1;
                if (i < 512) { s = &g_pool[i]; s->n = 0; TlsSetValue(g_tls, s); }
            }
            if (s && s->n < 32) { s->ret[s->n] = ret; s->rcx[s->n] = rcx; s->n++; intercept = 1; }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { intercept = 0; InterlockedIncrement(&g_faults); }
    SetLastError(le);
    return intercept;
}
static bool Orthonormal(const float* r0, const float* r1, const float* r2) {
    const float* r[3] = {r0, r1, r2};
    for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) {
        double d = (double)r[i][0] * r[j][0] + (double)r[i][1] * r[j][1] + (double)r[i][2] * r[j][2];
        if (!(std::fabs(d - (i == j ? 1 : 0)) <= 0.02)) return false;
    }
    return true;
}
// runs on the game thread right after the hooked copy returned; rcx = the object the game wrote into
static void ApplyPose(int which, uintptr_t rcx) {
    uintptr_t base = g_poseBase.load(std::memory_order_relaxed);
    int m = g_poseMode.load(std::memory_order_relaxed);
    bool fol = !m && g_followOn;   // Phase 8: move the position copies with the head translation applied to the view
    if (!base || (!m && !fol)) return;
    if (rcx != base) { InterlockedIncrement(&g_ps[which].otherObj); return; }
    double d = m == 1 ? 1.0 : m == 2 ? -1.0 : 0.0;
    double offW[3] = {g_offW[0], g_offW[1], g_offW[2]};
    if (fol && offW[0] == 0 && offW[1] == 0 && offW[2] == 0) { InterlockedIncrement(&g_ps[which].notNeeded); return; }
    double a = m == 3 ? 15.0 : m == 4 ? -15.0 : 0.0;
    float M[16];
    if (which == H_MATRIX) {
        if (!GcRead(M, (void*)(base + 0xE0), 64)) { InterlockedIncrement(&g_ps[which].writeFail); return; }
        if (g_haveM && memcmp(M, g_outM, 64) == 0) { InterlockedIncrement(&g_ps[which].stillOurs); return; }   // never stack
        if (!Orthonormal(M, M + 4, M + 8)) { InterlockedIncrement(&g_ps[which].badRows); return; }
        float o[16]; memcpy(o, M, 64);
        if (d != 0) for (int k = 0; k < 3; ++k) o[12 + k] = (float)(M[12 + k] + d * M[k]);
        if (fol) for (int k = 0; k < 3; ++k) o[12 + k] = (float)(M[12 + k] + offW[k]);
        if (a != 0) {
            double c = std::cos(a * 3.14159265358979 / 180), s = std::sin(a * 3.14159265358979 / 180);
            for (int k = 0; k < 3; ++k) { o[k] = (float)(M[k] * c - M[8 + k] * s); o[8 + k] = (float)(M[8 + k] * c + M[k] * s); }
        }
        __try { memcpy((void*)(base + 0xE0), o, 64); } __except (EXCEPTION_EXECUTE_HANDLER) { InterlockedIncrement(&g_ps[which].writeFail); return; }
        memcpy(g_gameM, M, 64); memcpy(g_outM, o, 64); g_haveM = true;
        InterlockedIncrement(&g_ps[which].applied);
        return;
    }
    if (d == 0 && !fol) { InterlockedIncrement(&g_ps[which].notNeeded); return; }   // yaw modes do not touch the position copies
    if (!GcRead(M, (void*)(base + 0xE0), 48) || !Orthonormal(M, M + 4, M + 8)) { InterlockedIncrement(&g_ps[which].badRows); return; }
    if (which == H_DOUBLE) {
        double cur[4];
        if (!GcRead(cur, (void*)(base + 0x130), 32)) { InterlockedIncrement(&g_ps[which].writeFail); return; }
        if (g_haveD && memcmp(cur, g_outD, 32) == 0) { InterlockedIncrement(&g_ps[which].stillOurs); return; }
        double o[4]; memcpy(o, cur, 32);
        for (int k = 0; k < 3; ++k) o[k] = cur[k] + (fol ? offW[k] : d * M[k]);
        __try { memcpy((void*)(base + 0x130), o, 24); } __except (EXCEPTION_EXECUTE_HANDLER) { InterlockedIncrement(&g_ps[which].writeFail); return; }
        memcpy(g_gameD, cur, 32); memcpy(g_outD, o, 32); g_haveD = true;
    } else {
        float cur[4];
        if (!GcRead(cur, (void*)(base + 0x120), 16)) { InterlockedIncrement(&g_ps[which].writeFail); return; }
        if (g_haveQ && memcmp(cur, g_outQ, 16) == 0) { InterlockedIncrement(&g_ps[which].stillOurs); return; }
        float o[4]; memcpy(o, cur, 16);
        for (int k = 0; k < 3; ++k) o[k] = (float)(cur[k] + (fol ? offW[k] : d * M[k]));
        __try { memcpy((void*)(base + 0x120), o, 12); } __except (EXCEPTION_EXECUTE_HANDLER) { InterlockedIncrement(&g_ps[which].writeFail); return; }
        memcpy(g_gameQ, cur, 16); memcpy(g_outQ, o, 16); g_haveQ = true;
    }
    InterlockedIncrement(&g_ps[which].applied);
}
// ---- Phase 8: head-pose delta applied to the camera object's view matrix (base+0x20), after the game's view writer.
// Decoded convention (real game, F8b/F2): base+0x20..+0x5F = world->view in D3D row-vector form (v_view = v_world * V):
// rows 0..2 = (r.x u.x f.x 0), (r.y u.y f.y 0), (r.z u.z f.z 0); row 3 at +0x50 = (-p.r, -p.u, -p.f, 1); left-handed,
// +z forward. (Real data: +0x50 x = 10210.9 for a camera ~10216 m from the origin; F2 yaw/pitch followed in b2.)
// The other storage (axes in rows, translation in column 3) is still detected and handled, but was not seen.
struct Delta { double q[4]; double t[3]; };            // q = (x, y, z, w), camera-local LH; t = metres right/up/forward
static void QuatMul(const double a[4], const double b[4], double r[4]) {
    r[3] = a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2];
    r[0] = a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1];
    r[1] = a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0];
    r[2] = a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3];
}
static void QuatAxis(int axis, double deg, double q[4]) { double h = deg * 3.14159265358979 / 360; q[0] = q[1] = q[2] = 0; q[axis] = std::sin(h); q[3] = std::cos(h); }
// yaw right (+deg about +y), pitch up (+deg = -angle about +x), roll (+deg about +z: right axis toward up); order roll, pitch, yaw
static void QuatEuler(double yaw, double pitch, double roll, double q[4]) {
    double qy[4], qx[4], qz[4], t[4];
    QuatAxis(1, yaw, qy); QuatAxis(0, -pitch, qx); QuatAxis(2, roll, qz);
    QuatMul(qy, qx, t); QuatMul(t, qz, q);
}
static void QuatToMat(const double q[4], double D[3][3]) {
    double x = q[0], y = q[1], z = q[2], w = q[3];
    D[0][0] = 1 - 2 * (y * y + z * z); D[0][1] = 2 * (x * y - z * w);     D[0][2] = 2 * (x * z + y * w);
    D[1][0] = 2 * (x * y + z * w);     D[1][1] = 1 - 2 * (x * x + z * z); D[1][2] = 2 * (y * z - x * w);
    D[2][0] = 2 * (x * z - y * w);     D[2][1] = 2 * (y * z + x * w);     D[2][2] = 1 - 2 * (x * x + y * y);
}
struct TestPose { const char* name; double yaw, pitch, roll, t[3]; };
static const TestPose kTest[10] = {
    {"OFF", 0, 0, 0, {0, 0, 0}}, {"yaw +15 deg", 15, 0, 0, {0, 0, 0}}, {"yaw -15 deg", -15, 0, 0, {0, 0, 0}},
    {"pitch +10 deg (up)", 0, 10, 0, {0, 0, 0}}, {"pitch -10 deg (down)", 0, -10, 0, {0, 0, 0}},
    {"+0.3 m right", 0, 0, 0, {0.3, 0, 0}}, {"+0.3 m up", 0, 0, 0, {0, 0.3, 0}}, {"+0.3 m forward", 0, 0, 0, {0, 0, 0.3}},
    {"roll +10 deg", 0, 0, 10, {0, 0, 0}}, {"combined yaw +10, pitch +5, +0.3 m right", 10, 5, 0, {0.3, 0, 0}}};
// pose channel (shared memory written by an external process)
#include "vrpose.h"
static HANDLE g_poseMap = nullptr; static VrPoseBlock* g_poseBlk = nullptr;
static Delta g_lastGood = {{0, 0, 0, 1}, {0, 0, 0}};
static uint32_t g_lastSeq = 0; static double g_lastSeqT = 0;
static volatile LONG g_chanReads = 0, g_chanTorn = 0, g_chanRejected = 0, g_chanFresh = 0;
static VrPoseBlock g_lastBlk = {};   // last good copy (eye data for the per-eye b2 rewrite)
static SRWLOCK g_blkLock = SRWLOCK_INIT;
void GamePoseChannelInit() {
    wchar_t n[64]; swprintf_s(n, L"Local\\vrhook_pose_%lu", GetCurrentProcessId());
    g_poseMap = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, 4096, n);
    if (g_poseMap) g_poseBlk = (VrPoseBlock*)MapViewOfFile(g_poseMap, FILE_MAP_ALL_ACCESS, 0, 0, 4096);
    if (g_poseBlk) { g_poseBlk->magic = VRPOSE_MAGIC; g_poseBlk->version = VRPOSE_VERSION; }
    Logf("pose channel: shared memory %ls %s (read only while the pose-channel mode is on)", n, g_poseBlk ? "created" : "NOT created");
}
VrPoseBlock* GamePoseBlock() { return g_poseBlk; }   // Phase 9: the in-process writer (vrxr.cpp) uses the same block
static uint32_t g_appliedSeq = 0; static double g_appliedK = 0;   // seq and fade factor of the delta ChannelDelta returned last
static bool ReadBlock(VrPoseBlock& out) {
    if (!g_poseBlk) return false;
    uint32_t b1 = g_poseBlk->seqBegin;
    if (b1 & 1) return false;
    MemoryBarrier();
    memcpy(&out, (const void*)g_poseBlk, sizeof(out));
    MemoryBarrier();
    uint32_t e = g_poseBlk->seqEnd, b2 = g_poseBlk->seqBegin;
    return b1 == e && b1 == b2;
}
bool GameGetEyeData(VrPoseBlock& out) {   // fresh tear-free copy if possible, else the last good one (per-eye b2 rewrite)
    VrPoseBlock b;
    if (ReadBlock(b) && (b.flags & VRPOSE_EYE_VALID)) { SrwX lk(&g_blkLock); g_lastBlk = b; out = b; return true; }
    SrwS lk(&g_blkLock);
    if (!(g_lastBlk.flags & VRPOSE_EYE_VALID)) return false;
    out = g_lastBlk; return true;
}
static void ChannelDelta(Delta& out) {
    InterlockedIncrement(&g_chanReads);
    VrPoseBlock b;
    double now = NowSec();
    if (ReadBlock(b)) {
        if (b.seqEnd != g_lastSeq) {
            g_lastSeq = b.seqEnd; g_lastSeqT = now;
            double q[4] = {b.headQuat[0], b.headQuat[1], b.headQuat[2], b.headQuat[3]};
            double n = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
            bool ok = std::isfinite(n) && n > 0.5 && n < 1.5;
            for (int k = 0; k < 3; ++k) ok = ok && std::isfinite(b.headPos[k]) && std::fabs(b.headPos[k]) < 2.0;   // sanity: within 2 m
            if (ok && (b.flags & VRPOSE_ENABLE)) {
                for (int k = 0; k < 4; ++k) g_lastGood.q[k] = q[k] / n;
                for (int k = 0; k < 3; ++k) g_lastGood.t[k] = b.headPos[k];
                InterlockedIncrement(&g_chanFresh);
                SrwX lk(&g_blkLock); g_lastBlk = b;
            } else if (!(b.flags & VRPOSE_ENABLE)) g_lastSeqT = -1e9;   // writer says disabled: fade out now
            else InterlockedIncrement(&g_chanRejected);
        }
    } else InterlockedIncrement(&g_chanTorn);   // torn or being written: keep the last good pose
    double age = now - g_lastSeqT, k = age <= 0.1 ? 1.0 : std::max(0.0, 1.0 - (age - 0.1) / 0.5);   // stale > 100 ms: back to identity within 0.5 s
    // slerp(identity, lastGood, k)
    double w = g_lastGood.q[3], sgn = w < 0 ? -1 : 1, qq[4];
    for (int i = 0; i < 4; ++i) qq[i] = g_lastGood.q[i] * sgn;
    double ang = std::acos(std::min(1.0, qq[3])), sa = std::sin(ang);
    if (sa < 1e-6) { out.q[0] = out.q[1] = out.q[2] = 0; out.q[3] = 1; }
    else { double f = std::sin(k * ang) / sa; for (int i = 0; i < 3; ++i) out.q[i] = qq[i] * f; out.q[3] = std::cos(k * ang); }
    for (int i = 0; i < 3; ++i) out.t[i] = g_lastGood.t[i] * k;
    g_appliedSeq = g_lastSeq; g_appliedK = k;
}
void VrNoteApplied(uint32_t seq, bool full, const double fwd[3], const double right[3], const double pos[3], int eye);   // vrxr.cpp
// alternate-eye stereo (vrhook_st4, vr.ini stereo=alt): the game camera itself stands in the left / right eye in turn
static std::atomic<float> g_altX[2] = {}; static std::atomic<bool> g_altOn{false}; static std::atomic<uint32_t> g_altSeen[2] = {};
static int g_altEye = 0; static double g_altT = 0; static uint32_t g_altCalls[2] = {};
void GameSetAltEye(bool on, double xl, double xr) { g_altX[0] = (float)xl; g_altX[1] = (float)xr; g_altOn = on; }
bool GameAltEye() { return g_altOn.load(); }
// The position copies of this tick were written BEFORE the view (order on the game: double, float4, matrix, view) with the
// previous view's offset. In alternate-eye mode that is the OTHER eye: bring fields that still hold our value up to date.
static void RefreshPositionCopies() {
    uintptr_t b = g_poseBase.load(std::memory_order_relaxed);
    if (!b || !g_followOn) return;
    float cm[16], cq[4]; double cd[4];
    __try {
        if (g_haveM && GcRead(cm, (void*)(b + 0xE0), 64) && !memcmp(cm, g_outM, 64)) { for (int k = 0; k < 3; ++k) g_outM[12 + k] = (float)(g_gameM[12 + k] + g_offW[k]); memcpy((void*)(b + 0x110), g_outM + 12, 12); }
        if (g_haveD && GcRead(cd, (void*)(b + 0x130), 32) && !memcmp(cd, g_outD, 32)) { for (int k = 0; k < 3; ++k) g_outD[k] = g_gameD[k] + g_offW[k]; memcpy((void*)(b + 0x130), g_outD, 24); }
        if (g_haveQ && GcRead(cq, (void*)(b + 0x120), 16) && !memcmp(cq, g_outQ, 16)) { for (int k = 0; k < 3; ++k) g_outQ[k] = (float)(g_gameQ[k] + g_offW[k]); memcpy((void*)(b + 0x120), g_outQ, 12); }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}
static bool CurrentDelta(Delta& d) {
    if (g_chanOn.load(std::memory_order_relaxed)) { ChannelDelta(d); return true; }
    int m = g_viewMode.load(std::memory_order_relaxed);
    if (m <= 0 || m >= 10) return false;
    QuatEuler(kTest[m].yaw, kTest[m].pitch, kTest[m].roll, d.q);
    for (int k = 0; k < 3; ++k) d.t[k] = kTest[m].t[k];
    return true;
}
static uint32_t g_convA = 0, g_convB = 0;
// game thread, right after the main camera's view was written: follow the object wherever it is now
static void AdoptMainCamera(uintptr_t rcx) {
    if (g_viewBase.load(std::memory_order_relaxed) == rcx) return;
    float V[16], fov = 0, asp = 0;   // accept only the camera object's type: a rigid view matrix and plausible fov/aspect fields
    if (!GcRead(V, (void*)(rcx + 0x20), 64) || !GcRead(&fov, (void*)(rcx + 0x194), 4) || !GcRead(&asp, (void*)(rcx + 0x190), 4)) return;
    float r0[3] = {V[0], V[4], V[8]}, r1[3] = {V[1], V[5], V[9]}, r2[3] = {V[2], V[6], V[10]};
    if (!Orthonormal(r0, r1, r2) || !(fov >= 5 && fov <= 170) || !(asp > 0.2f && asp < 10.f)) return;
    g_haveV = false; g_haveM = g_haveD = g_haveQ = false;   // values saved from the old object are never written into the new one
    g_offW[0] = g_offW[1] = g_offW[2] = 0;
    g_viewBase = rcx; g_mainBase = rcx;
    if (g_followOn) g_poseBase = rcx;
    if (g_fovBase.load(std::memory_order_relaxed)) g_fovBase = rcx;
    g_adopted = rcx; g_adoptN++;
}
static void ApplyView() {
    uintptr_t base = g_viewBase.load(std::memory_order_relaxed);
    Delta dl;
    if (!base || !CurrentDelta(dl)) return;
    PoseStats& st = g_ps[H_VIEW];
    float V[16], R[3];
    if (!GcRead(V, (void*)(base + 0x20), 64) || !GcRead(R, (void*)(base + 0xE0), 12)) { InterlockedIncrement(&st.writeFail); return; }
    if (g_haveV && memcmp(V, g_outV, 64) == 0) { InterlockedIncrement(&st.stillOurs); return; }   // never stack
    double rA = (double)V[0] * R[0] + (double)V[4] * R[1] + (double)V[8] * R[2], rB = (double)V[0] * R[0] + (double)V[1] * R[1] + (double)V[2] * R[2];
    // Which storage: decided by the matrix itself (the translation sits in row 3 = A, or in column 3 = B). The object's rows at
    // +0xE0 may only break a tie: on the game they can carry OUR head rotation of the last tick, so comparing with them refused
    // every second view as soon as the head was turned more than 8 deg (acos 0.99) -> the game's own view in half of the frames.
    auto zero3 = [&](int a, int b, int c) { return std::fabs(V[a]) < 1e-5f && std::fabs(V[b]) < 1e-5f && std::fabs(V[c]) < 1e-5f; };
    bool wOne = std::fabs(V[15] - 1) < 1e-5f, sA = wOne && zero3(3, 7, 11), sB = wOne && zero3(12, 13, 14);
    bool A = sA != sB ? sA : rA > 0.99, B = sA != sB ? sB : !A && rB > 0.99;
    if (!A && !B) { InterlockedIncrement(&st.badRows); g_badViewN++; return; }
    if (rA < 0.99 && rB < 0.99) g_rowsTurnedN++;   // the old check would have refused this one
    if (A) g_convA++; else g_convB++;
    auto at = [&](int axis, int k) -> double { return A ? V[k * 4 + axis] : V[axis * 4 + k]; };
    double ax[3][3], t[3], p[3];
    for (int a = 0; a < 3; ++a) for (int k = 0; k < 3; ++k) ax[a][k] = at(a, k);
    for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) {
        double d = ax[i][0] * ax[j][0] + ax[i][1] * ax[j][1] + ax[i][2] * ax[j][2];
        if (!(std::fabs(d - (i == j ? 1 : 0)) <= 0.02)) { InterlockedIncrement(&st.badRows); return; }
    }
    for (int a = 0; a < 3; ++a) t[a] = A ? V[12 + a] : V[a * 4 + 3];
    for (int k = 0; k < 3; ++k) p[k] = -(t[0] * ax[0][k] + t[1] * ax[1][k] + t[2] * ax[2][k]);
    if (g_chanOn.load(std::memory_order_relaxed) && VrFlat()) {   // st6: menu on the flat screen: the game keeps its own view (the camera is alive, though)
        if (g_offW[0] != 0 || g_offW[1] != 0 || g_offW[2] != 0) { g_offW[0] = g_offW[1] = g_offW[2] = 0; RefreshPositionCopies(); }
        g_haveV = false;
        LARGE_INTEGER tq; QueryPerformanceCounter(&tq); g_viewAppliedQpc.store(tq.QuadPart, std::memory_order_relaxed);
        return;
    }
    double D[3][3]; QuatToMat(dl.q, D);
    double n[3][3], np[3];
    for (int a = 0; a < 3; ++a) for (int k = 0; k < 3; ++k) n[a][k] = D[0][a] * ax[0][k] + D[1][a] * ax[1][k] + D[2][a] * ax[2][k];
    for (int k = 0; k < 3; ++k) np[k] = p[k] + dl.t[0] * ax[0][k] + dl.t[1] * ax[1][k] + dl.t[2] * ax[2][k];
    int eye = -1;
    if (g_altOn.load(std::memory_order_relaxed) && g_chanOn.load(std::memory_order_relaxed)) {
        double nowT = NowSec();
        if (nowT - g_altT > 0.004) g_altEye ^= 1;   // a second write within 4 ms belongs to the same game frame
        g_altT = nowT; eye = g_altEye; g_altCalls[eye]++;
        double ex = g_altX[eye].load(std::memory_order_relaxed);
        for (int k = 0; k < 3; ++k) np[k] += ex * n[0][k];
    }
    float o[16]; memcpy(o, V, 64);
    for (int a = 0; a < 3; ++a) {
        double ta = -(np[0] * n[a][0] + np[1] * n[a][1] + np[2] * n[a][2]);
        for (int k = 0; k < 3; ++k) { if (A) o[k * 4 + a] = (float)n[a][k]; else o[a * 4 + k] = (float)n[a][k]; }
        if (A) o[12 + a] = (float)ta; else o[a * 4 + 3] = (float)ta;
    }
    __try { memcpy((void*)(base + 0x20), o, 64); } __except (EXCEPTION_EXECUTE_HANDLER) { InterlockedIncrement(&st.writeFail); return; }
    memcpy(g_gameV, V, 64); memcpy(g_outV, o, 64);
    for (int k = 0; k < 3; ++k) { g_viewGameF[k] = ax[2][k]; g_viewOutF[k] = n[2][k]; g_offW[k] = np[k] - p[k]; g_viewGameP[k] = p[k]; g_viewOutP[k] = np[k]; g_viewGameR[k] = ax[0][k]; g_viewOutR[k] = n[0][k]; }
    g_haveV = true;
    if (eye >= 0) RefreshPositionCopies();
    InterlockedIncrement(&st.applied);
    { LARGE_INTEGER tq; QueryPerformanceCounter(&tq); g_viewAppliedQpc.store(tq.QuadPart, std::memory_order_relaxed); }
    if (g_chanOn.load(std::memory_order_relaxed)) VrNoteApplied(g_appliedSeq, g_appliedK >= 0.999, n[2], n[0], np, eye);   // Phase 9: tag of this view
}extern "C" uintptr_t VrPostLeave(int which) {
    DWORD le = GetLastError();
    RetStack* s = (RetStack*)TlsGetValue(g_tls);   // never null here: VrPostEnter pushed before redirecting
    s->n--;
    uintptr_t ret = s->ret[s->n], rcx = s->rcx[s->n];
    __try { if (which == H_VIEW) {
            if (ret == kImageBase + kMainViewRet && g_chanOn.load(std::memory_order_relaxed)) AdoptMainCamera(rcx);
            if (rcx == g_viewBase.load(std::memory_order_relaxed)) ApplyView();
        } else ApplyPose(which < 0 || which > 2 ? 0 : which, rcx); } __except (EXCEPTION_EXECUTE_HANDLER) { InterlockedIncrement(&g_faults); }
    SetLastError(le);
    return ret;
}

// ---- install / remove (hotkey thread only)
static bool InstallChecked(const GcTarget& t, uint32_t start, void* detour, void** tramp, bool* created, std::string& why) {
    std::string sig, body;
    if (!CheckSig(t, sig)) { why = sig; return false; }
    if (start != t.bodyRva) { why = Fmt("function start 0x%lx is not the expected 0x%lx", (unsigned long)start, (unsigned long)t.bodyRva); return false; }
    if (!CheckBody(t, body)) { why = body; return false; }
    uint8_t* target = (uint8_t*)(kImageBase + start);
    if (!*created) {
        MH_STATUS st = MH_CreateHook(target, detour, tramp);
        if (st != MH_OK) { why = Fmt("MH_CreateHook at RVA 0x%lx failed: %s", (unsigned long)start, MH_StatusToString(st)); return false; }
        *created = true;
    }
    if (!CheckSig(t, sig) || !CheckBody(t, body)) { why = "code changed while installing: " + sig + "; " + body; return false; }   // re-check right before patching
    MH_STATUS st = MH_EnableHook(target);
    if (st != MH_OK) { why = Fmt("MH_EnableHook at RVA 0x%lx failed: %s", (unsigned long)start, MH_StatusToString(st)); return false; }
    uint8_t now[5] = {}; GcRead(now, target, 5);
    why = Fmt("hook installed at RVA 0x%lx (%s; %s); first bytes now %02x %02x %02x %02x %02x", (unsigned long)start, sig.c_str(), body.c_str(), now[0], now[1], now[2], now[3], now[4]);
    return true;
}
static void Uninstall(const GcTarget& t, uint32_t start, const char* name) {
    MH_STATUS st = MH_DisableHook((void*)(kImageBase + start));
    std::string sig, body; bool ok = CheckSig(t, sig) && CheckBody(t, body);
    Logf("%s: hook at RVA 0x%lx disabled (%s); original bytes back: %s", name, (unsigned long)start, MH_StatusToString(st), ok ? "yes, signature and body match again" : (sig + " " + body).c_str());
}
static void StartWindow(const std::string& what) {
    for (auto& r : g_rec) { r.used = 0; r.count = 0; }
    g_recDropped = 0; InterlockedExchange(&g_recOn, 1);
    g_fovCalls = g_fovOverrides = 0; memset((void*)g_ps, 0, sizeof(g_ps));
    g_changeAt = NowSec(); g_reported = false; g_changeWhat = what;
    for (auto& f : g_fol) f = Follow();
    for (auto& x : g_noMain) x = 0;
}
static void ReportWindow() {
    uintptr_t base = g_mainBase.load();
    InterlockedExchange(&g_recOn, 0);
    double dur = NowSec() - g_changeAt;
    std::string s = Fmt("%s: calls in the %.1f s after the change: fov setter %ld (overridden %ld)", g_changeWhat.c_str(), dur, g_fovCalls, g_fovOverrides);
    for (int i = 0; i < 4; ++i)
        s += Fmt("; %s %ld (applied %ld, other objects %ld, still ours %ld, not needed %ld, bad rows %ld, write failures %ld)", kHookName[i], g_ps[i].calls,
                 g_ps[i].applied, g_ps[i].otherObj, g_ps[i].stillOurs, g_ps[i].notNeeded, g_ps[i].badRows, g_ps[i].writeFail);
    s += "; distinct callers (hook, return address, rcx):\n";
    int n = 0;
    for (auto& r : g_rec) if (r.used == 2) {
        ++n;
        std::string fv = r.which == H_FOV ? Fmt(" input fov %.3f", r.fovIn) : "";
        s += Fmt("      %-11s ret %s  rcx %p%s%s  x%ld (%.1f/s)\n", kHookName[r.which], ModuleOf((void*)r.ret).c_str(), (void*)r.rcx,
                 base && r.rcx == base ? " (= the main camera object)" : " (another object)", fv.c_str(), r.count, r.count / std::max(0.1, dur));
    }
    if (!n) s += "      (no calls recorded)\n";
    if (g_recDropped) s += Fmt("      %ld calls not recorded (table full)\n", g_recDropped);
    LogBlock(Fmt("+%9.3f %5lu  ", NowSec(), GetCurrentThreadId()) + s);
    g_reported = true;
}

static bool PrepareCommon(const char* key, uintptr_t* anchor) {
    GameImageLog(key);
    const GcImage* g = GetImage();
    if (!g->mapped) { Logf("%s ignored: nothing mapped at 0x140000000 (no game code)", key); return false; }
    if (!CamGetAnchor(anchor)) { Logf("%s ignored: no camera object yet - press F10 first (with the car stopped)", key); return false; }
    std::string why;
    if (!CamValidateAnchor(*anchor, why)) {
        Logf("%s refused: the camera object from the last F10 scan no longer validates (%s); starting an F10 re-scan - press %s again in ~10 s", key, why.c_str(), key);
        CamTriggerScan("re-find before a test mode");
        return false;
    }
    g_mainBase = *anchor - 0x110;
    if (g_tls == TLS_OUT_OF_INDEXES) g_tls = TlsAlloc();
    g_trackBinds = true;   // judged from the main-view b2 block every frame
    return true;
}
static bool EnsureFovHook(const char* key, uintptr_t anchor) {
    if (g_fovHooked) { g_fovBase = anchor - 0x110; return true; }
    const GcTarget& t = kTargets[2];
    const GcImage* g = GetImage();
    std::string how; uint32_t start = g->headers ? FunctionStart(*g, t, how) : t.knownStart;
    if (start != t.knownStart) { Logf("%s refused: function start check failed (%s)", key, how.c_str()); return false; }
    std::string res;
    if (!InstallChecked(t, start, (void*)&VrFovStub, &g_vrFovTramp, &g_fovCreated, res)) { Logf("%s refused, nothing installed: %s", key, res.c_str()); return false; }
    g_fovHooked = true;
    g_fovBase = anchor - 0x110;
    Logf("%s: fov setter %s; function start: %s", key, res.c_str(), how.c_str());
    const GcTarget& a = kTargets[4];   // without it everything still works like vrhook_st6 (constants rewritten; the camera object keeps the game's aspect)
    uint32_t as = g->headers ? FunctionStart(*g, a, how) : a.knownStart;
    if (as != a.knownStart) Logf("%s: aspect setter refused: function start check failed (%s)", key, how.c_str());
    else if (!InstallChecked(a, as, (void*)&VrAspStub, &g_vrAspTramp, &g_aspCreated, res)) Logf("%s: aspect setter refused, not hooked: %s", key, res.c_str());
    else { g_aspHooked = true; Logf("%s: aspect setter %s; function start: %s", key, res.c_str(), how.c_str()); }
    return true;
}
static void ReleaseFovHookIfUnused() {
    if (g_fovMode.load() || g_f3Mode.load()) return;
    g_fovBase = 0;
    if (g_fovHooked) Sleep(2);   // a game thread may just be inside the filter
    AspectRestore();
    if (g_aspHooked) { Uninstall(kTargets[4], kTargets[4].knownStart, "aspect setter"); g_aspHooked = false; }
    if (g_fovHooked) { Uninstall(kTargets[2], kTargets[2].knownStart, "fov setter"); g_fovHooked = false; }
}

void GameCycleFov(const char* why) {
    Guard([&] {
        if (g_light) { Logf("F7 (%s) ignored: light mode", why); return; }
        int prev = g_fovMode.load(), m = (prev + 1) % 3;
        if (!g_reported) ReportWindow();
        if (m == 0) {
            g_fovMode = 0;
            ReleaseFovHookIfUnused();
            Logf("F7 mode -> OFF (by %s). The game writes its own fov again on its next call.", why);
            return;
        }
        if (!prev) {
            uintptr_t anchor = 0;
            if (!PrepareCommon("F7", &anchor)) return;
            if (g_f3Mode.load()) GameCycleF3Off("F7 turned on (both use the fov setter)");
            if (CamF12Mode()) CamF12Off("F7 turned on (F12 fov writes would fight the setter)");
            if (!EnsureFovHook("F7", anchor)) return;
        }
        g_fovTarget = m == 1 ? 70.0f : 90.0f;
        g_fovMode = m; g_onAt[0] = NowSec(); g_trackBinds = true;
        StartWindow(m == 1 ? "F7 fov 70" : "F7 fov 90");
        Logf("F7 mode -> fov %.0f (by %s) for the camera object base %p only; other objects pass through unchanged; turns itself off after %.0f s",
             g_fovTarget.load(), why, (void*)g_fovBase.load(), kAutoRevertSec);
    });
}

// ---- F3: decoupled fov. The setter gets the wide fov (so the game culls wide); camtools rewrites the main b2 copies'
// projection back to the game's own fov (so the picture stays the same). Cycle 50 -> 90 -> 120 -> off.
void GameCycleF3Off(const char* why) {
    if (!g_f3Mode.load()) return;
    g_f3Mode = 0;
    CamSetDecoupledFov(false, 0);
    g_countDraws = false;
    ReleaseFovHookIfUnused();
    Logf("F3 mode -> OFF (%s)", why);
}
void GameCycleF3(const char* why) {
    Guard([&] {
        if (g_light) { Logf("F3 (%s) ignored: light mode", why); return; }
        int prev = g_f3Mode.load(), m = (prev + 1) % 4;
        if (!g_reported) ReportWindow();
        if (m == 0) { GameCycleF3Off(Fmt("by %s", why).c_str()); return; }
        float orig = 50;
        if (!prev) {
            uintptr_t anchor = 0;
            if (!PrepareCommon("F3", &anchor)) return;
            if (g_fovMode.load()) { g_fovMode = 0; Logf("F3: F7 switched off (both use the fov setter)"); }
            if (CamShiftMode()) CamShiftOff("F3 turned on (both rewrite the main b2 copies)");
            if (CamF12Mode()) CamF12Off("F3 turned on");
            float f = 0;
            if (!GcRead(&f, (void*)(anchor + 132), 4) || !(f > 5 && f < 170)) { Logf("F3 refused: the object's fov field is unreadable or implausible (%g)", f); return; }
            orig = f;
            if (!EnsureFovHook("F3", anchor)) return;
            g_fovGameIn = orig;
            CamSetDecoupledFov(true, orig);
            g_countDraws = true;
        } else orig = g_fovGameIn.load();
        g_fovTarget = kF3Fov[m];
        g_f3Mode = m; g_onAt[2] = NowSec(); g_trackBinds = true;
        StartWindow(Fmt("F3 game fov %.0f, picture kept at %.1f", kF3Fov[m], orig));
        Logf("F3 mode -> the game's camera fov %.0f (culling) while the main b2 copies are rewritten to the game's own fov %.1f (picture) (by %s); %s",
             kF3Fov[m], orig, why, VrSuppressAutoRevert() ? "stays on while VR runs" : "off after 40 s");
    });
}

static void PoseRestore(const char* why) {   // put back the game's values where ours are still in place
    uintptr_t b = g_poseBase.load(); int restored = 0;
    if (!b) { g_haveM = g_haveD = g_haveQ = false; return; }
    float cm[16]; double cd[4]; float cq[4];
    if (g_haveM && GcRead(cm, (void*)(b + 0xE0), 64) && memcmp(cm, g_outM, 64) == 0) { __try { memcpy((void*)(b + 0xE0), g_gameM, 64); restored++; } __except (EXCEPTION_EXECUTE_HANDLER) {} }
    if (g_haveD && GcRead(cd, (void*)(b + 0x130), 32) && memcmp(cd, g_outD, 32) == 0) { __try { memcpy((void*)(b + 0x130), g_gameD, 24); restored++; } __except (EXCEPTION_EXECUTE_HANDLER) {} }
    if (g_haveQ && GcRead(cq, (void*)(b + 0x120), 16) && memcmp(cq, g_outQ, 16) == 0) { __try { memcpy((void*)(b + 0x120), g_gameQ, 12); restored++; } __except (EXCEPTION_EXECUTE_HANDLER) {} }
    g_haveM = g_haveD = g_haveQ = false;
    Logf("F5 restore (%s): %d field group(s) (matrix rows / double position / float4 position) still held our value and were put back", why, restored);
}
static void PoseUninstallAll() {
    for (int i = 0; i < 3; ++i) if (g_poseStart[i]) { Uninstall(kTargets[kPoseTarget[i]], g_poseStart[i], Fmt("F5 %s", kHookName[i]).c_str()); g_poseStart[i] = 0; }
    g_poseHooked = false;
}
static bool InstallPoseHooks(uintptr_t anchor, const char* key) {   // the three position/matrix copy hooks (F5, and F1/pose channel for translation)
    if (g_poseHooked) { g_poseBase = anchor ? anchor - 0x110 : 0; return true; }
    const GcImage* g = GetImage();
    std::string how[3]; uint32_t start[3];
    for (int i = 0; i < 3; ++i) {
        const GcTarget& t = kTargets[kPoseTarget[i]];
        start[i] = g->headers ? FunctionStart(*g, t, how[i]) : 0;
        if (!g->headers) how[i] = "no PE header";
        if (!start[i]) { Logf("%s refused, nothing installed: %s: no trustworthy function start (%s)", key, t.name, how[i].c_str()); return false; }
    }
    void* det[3] = {(void*)&VrPostEntry0, (void*)&VrPostEntry1, (void*)&VrPostEntry2};
    g_poseBase = anchor ? anchor - 0x110 : 0; g_haveM = g_haveD = g_haveQ = false;
    for (int i = 0; i < 3; ++i) {
        std::string res;
        if (!InstallChecked(kTargets[kPoseTarget[i]], start[i], det[i], &g_vrPostTramp[i], &g_poseCreated[i], res)) {
            Logf("%s refused: %s: %s; rolling back", key, kTargets[kPoseTarget[i]].name, res.c_str());
            PoseUninstallAll(); g_poseBase = 0;
            return false;
        }
        g_poseStart[i] = start[i];
        Logf("F5: %s %s; start: %s", kHookName[i], res.c_str(), how[i].c_str());
    }
    g_poseHooked = true;
    return true;
}

void GameCyclePose(const char* why) {
    Guard([&] {
        if (g_light) { Logf("F5 (%s) ignored: light mode", why); return; }
        int prev = g_poseMode.load(), m = (prev + 1) % 5;
        if (!g_reported) ReportWindow();
        if (m == 0) {
            g_poseMode = 0;
            if (g_poseHooked && !g_followOn) PoseUninstallAll();
            PoseRestore("switched off");
            g_poseBase = 0;
            Logf("F5 mode -> OFF (by %s)", why);
            return;
        }
        if (!prev) {
            uintptr_t anchor = 0;
            if (!PrepareCommon("F5", &anchor)) return;
            if (CamShiftMode()) CamShiftOff("F5 turned on (F11 would shift the picture a second time)");
            if (CamF12Mode()) CamF12Off("F5 turned on");
            if (!InstallPoseHooks(anchor, "F5")) return;
        } else PoseRestore("changing mode");
        g_poseMode = m; g_onAt[1] = NowSec(); g_trackBinds = true;
        StartWindow(Fmt("F5 pose %s", kPoseName[m]));
        Logf("F5 mode -> %s (by %s), applied after every matrix/double/float4 copy into the main camera object (base %p) only; off after %.0f s",
             kPoseName[m], why, (void*)g_poseBase.load(), kAutoRevertSec);
    });
}

// ---- F4 all off, auto revert, mode states
std::string GameModeStates() {
    return Fmt("F1/F2/pose %s (view hook %s, position follow %s), F7 %s, F3 %s, F5 %s, fov hook %s, pose hooks %s", GameViewModeName(), g_viewHooked ? "INSTALLED" : "not installed", g_followOn ? "ON" : "off", g_fovMode.load() ? (g_fovMode.load() == 1 ? "fov 70" : "fov 90") : "off",
               g_f3Mode.load() ? Fmt("game fov %.0f", kF3Fov[g_f3Mode.load()]).c_str() : "off", kPoseName[g_poseMode.load()],
               g_fovHooked ? "INSTALLED" : "not installed", g_poseHooked ? "INSTALLED" : "not installed");
}
void GameAllOff(const char* why) {
    Guard([&] {
        Logf("F4 ALL OFF (%s): before: %s; %s; %s", why, GameModeStates().c_str(), CamModeStates().c_str(), VrStateText().c_str());
        VrRequestStop(why);   // Phase 9: the OpenXR session (if any) is torn down by its own thread
        if (g_fovMode.load()) { g_fovMode = 2; GameCycleFov(why); }
        if (g_f3Mode.load()) GameCycleF3Off(why);
        if (g_poseMode.load()) { g_poseMode = 4; GameCyclePose(why); }
        if (g_viewMode.load()) { g_viewMode = 0; SetFollow(false, 0, "F4"); ViewAllOffIfUnused(why); Logf("F1/F2 test pose -> OFF (%s)", why); }
        if (g_chanOn.load()) GameTogglePoseChannel(why);
        if (CamShiftMode()) CamShiftOff(why);
        if (CamF12Mode()) CamF12Off(why);
        if (CamEyeOn()) CamToggleEye(why);
        Logf("F4 ALL OFF done: %s; %s", GameModeStates().c_str(), CamModeStates().c_str());
    });
}
void GameLogModeStates(const char* where) {
    bool any = GameHooksActive() || CamShiftMode() || CamF12Mode() || CamEyeOn();
    Logf("mode states (%s): %s; %s%s", where, GameModeStates().c_str(), CamModeStates().c_str(), any ? "  ** WARNING: a test mode is still ON **" : "");
}

// render thread, once per Present while tracking (g_camLock held by the caller: do not call Cam* functions here)
void GameHooksOnFrame(const MainView* mv, uintptr_t anchor, bool objOk, const char* why, uint32_t frame, const char* missing) {
    (void)frame;
    Guard([&] {
        int fm = g_fovMode.load(), pm = g_poseMode.load(), f3 = g_f3Mode.load(), vm = g_viewMode.load() || g_chanOn.load();
        if (!fm && !pm && !f3 && !vm) return;
        if (!objOk) {
            if (g_chanOn.load()) {   // pose channel: nothing is written into an invalid object (ApplyView checks every call); wait and carry on by itself
                if (++g_hkBad == 3) Logf("pose channel: the camera object is not a valid camera at the moment (%s): the game's own view is left alone, tracking resumes by itself", why);
                return;
            }
            if (++g_hkBad >= 3 && !g_autoOff.load()) {
                g_fovBase = 0; g_poseBase = 0; g_aspObj = 0;   // stubs pass everything through from now on
                g_autoOff = true;
                Logf("F7/F3/F5: the camera object no longer validates (%s); overrides stopped, everything will be switched off", why);
            }
            return;
        }
        if (g_chanOn.load() && g_hkBad >= 3) Logf("pose channel: the camera object is valid again after %u frames, head tracking resumed", g_hkBad);
        g_hkBad = 0;
        if (anchor && !(g_chanOn.load() && g_adopted.load())) {   // follow a re-found object
            g_mainBase = anchor - 0x110;
            if ((fm || f3) && g_fovBase.load() && g_fovBase.load() != anchor - 0x110) { g_fovBase = anchor - 0x110; Logf("F7/F3: camera object moved; now %p", (void*)(anchor - 0x110)); }
            if (pm && g_poseBase.load() && g_poseBase.load() != anchor - 0x110) { g_poseBase = anchor - 0x110; g_haveM = g_haveD = g_haveQ = false; Logf("F5: camera object moved; now %p", (void*)(anchor - 0x110)); }
            if (vm && g_viewBase.load() && g_viewBase.load() != anchor - 0x110) { g_viewBase = anchor - 0x110; g_haveV = false; Logf("F2: camera object moved; now %p", (void*)(anchor - 0x110)); }
        }
        if (!mv) {   // the camera object's own view was not among the valid b2 blocks this frame
            int on[4] = {fm, pm, f3, vm};
            for (int i = 0; i < 4; ++i) if (on[i]) { g_fol[i].frames++; g_noMain[i]++; }
            if (missing) g_lastRejects = missing;
        }
        if (vm && mv) {
            g_fol[3].frames++;
            if (g_haveV) {
                double dO = 0, dG = 0;
                double pO = 0, pG = 0, rO = 0, rG = 0;
                for (int k = 0; k < 3; ++k) {
                    dO += mv->fwd[k] * g_viewOutF[k]; dG += mv->fwd[k] * g_viewGameF[k]; rO += mv->right[k] * g_viewOutR[k]; rG += mv->right[k] * g_viewGameR[k];
                    pO += (mv->pos[k] - g_viewOutP[k]) * (mv->pos[k] - g_viewOutP[k]); pG += (mv->pos[k] - g_viewGameP[k]) * (mv->pos[k] - g_viewGameP[k]);
                }
                bool rot = dG < 0.99995 || rG < 0.99995, mov = std::sqrt(pG) > 0.05;   // what this pose changes (the channel may be near identity)
                bool okRot = dO > 0.9995 && rO > 0.9995, okPos = std::sqrt(pO) < 0.02;
                if (okRot && okPos && (rot || mov || g_chanOn.load())) g_fol[3].followed++;
            }
        }
        if (mv) {
        g_lastB2Fov = mv->fov; for (int k = 0; k < 3; ++k) { g_lastB2Pos[k] = mv->pos[k]; g_lastB2Fwd[k] = mv->fwd[k]; }
        if (fm) { g_fol[0].frames++; if (std::fabs(mv->fov - g_fovTarget.load()) < 0.05) g_fol[0].followed++; }
        if (f3) { g_fol[2].frames++; if (std::fabs(mv->fov - (g_natFov.load() > 0 ? g_natFov.load() : g_fovTarget.load())) < 0.05) g_fol[2].followed++; }   // game-side b2 (before our rewrite)
        if (pm) {
            g_fol[1].frames++;
            bool fol = false;
            if (pm <= 2 && (g_haveD || g_haveM)) {
                double ours[3], game[3];
                for (int k = 0; k < 3; ++k) { ours[k] = g_haveD ? g_outD[k] : g_outM[12 + k]; game[k] = g_haveD ? g_gameD[k] : g_gameM[12 + k]; }
                double dO = 0, dG = 0;
                for (int k = 0; k < 3; ++k) { dO += (mv->pos[k] - ours[k]) * (mv->pos[k] - ours[k]); dG += (mv->pos[k] - game[k]) * (mv->pos[k] - game[k]); }
                fol = std::sqrt(dO) < 0.1 && std::sqrt(dG) > 0.5;
            } else if (pm >= 3 && g_haveM) {
                double dO = 0, dG = 0;
                for (int k = 0; k < 3; ++k) { dO += mv->fwd[k] * g_outM[8 + k]; dG += mv->fwd[k] * g_gameM[8 + k]; }
                fol = dO > 0.9995 && dG < 0.995;
            }
            if (fol) g_fol[1].followed++;
        }
        }   // if (mv)
        const char* nm[4] = {"F7", "F5", "F3", "F1/F2/pose"};
        for (int i = 0; i < 4; ++i) {
            uint32_t n = g_fol[i].frames;
            if (!(n == 30 || n == 90 || (n > 90 && n % 300 == 0))) continue;
            bool ok = g_fol[i].followed * 2 >= n;
            if (i == 2)
                Logf("F3 (%s), %u frames: the game's own b2 (before our rewrite) has fov %.3f = the wide value in %u of %u frames (the game set up the wide camera); "
                     "see 'F3 b2 rewrite' lines for the picture side", g_changeWhat.c_str(), n, g_lastB2Fov, g_fol[i].followed, n);
            else
                Logf("%s (%s), %u frames: %s (main-view b2 fov %.3f, pos %.3f %.3f %.3f, forward %.4f %.4f %.4f; followed in %u of %u frames)", nm[i], g_changeWhat.c_str(), n,
                     ok ? "RESULT: the render FOLLOWED" : "RESULT: NO EFFECT on the render", g_lastB2Fov, g_lastB2Pos[0], g_lastB2Pos[1], g_lastB2Pos[2],
                     g_lastB2Fwd[0], g_lastB2Fwd[1], g_lastB2Fwd[2], g_fol[i].followed, n);
            if (g_noMain[i]) Logf("%s: in %u of these %u frames the camera object's own view (its fov/aspect/position) was NOT among the valid b2 blocks; last layout rejects: %s",
                                  nm[i], g_noMain[i], n, g_lastRejects.c_str());
        }
        if (!g_reported && NowSec() - g_changeAt >= 5.0) ReportWindow();
    });
}

// hotkey thread, every ~15 ms: automatic switch-off (object invalid or 40 s timeout) and a state line every 10 s
void GameHooksPoll() {
    double now = NowSec();
    if (g_chanOn.load()) {   // the D3D side (main view selection) uses the same object
        static uint32_t seen = 0; static double liveLog = 0; static bool wasLive = false;
        uintptr_t a = g_adopted.load(); uint32_t n = g_adoptN.load();
        bool isNew = CamAdoptObject(a ? a + 0x110 : 0);
        if (n != seen || (isNew && a)) { seen = n; Logf("pose channel: main camera object = %p (taken from the game's own call, return RVA 0x%lx; change #%u, no scan needed)", (void*)a, (unsigned long)kMainViewRet, n); }
        bool live = GameChanLive();
        if (live != wasLive && now - liveLog > 1) { wasLive = live; liveLog = now; Logf("pose channel: head tracking %s", live ? "LIVE" : "waiting: the game writes no main camera now (menu, loading, pause?)"); }
    }
    if (g_autoOff.load()) {
        g_autoOff = false; g_hkBad = 0;
        GameAllOff("automatic: camera object invalid");
        CamTriggerScan("automatic re-find after the camera object stopped validating");
    }
    if (VrSuppressAutoRevert()) for (double& t : g_onAt) t = now;   // Phase 9: a real VR session holds its modes (F4 / vr off still work)
    if (g_fovMode.load() && now - g_onAt[0] > kAutoRevertSec) { Logf("F7: auto-revert after %.0f s", kAutoRevertSec); g_fovMode = 2; GameCycleFov("auto-revert"); }
    if (g_poseMode.load() && now - g_onAt[1] > kAutoRevertSec) { Logf("F5: auto-revert after %.0f s", kAutoRevertSec); g_poseMode = 4; GameCyclePose("auto-revert"); }
    if (g_f3Mode.load() && now - g_onAt[2] > kAutoRevertSec) GameCycleF3Off("auto-revert after 40 s");
    if ((g_viewMode.load() || g_chanOn.load()) && now - g_onAt[3] > kAutoRevertSec) {
        Logf("F1/F2/pose channel: auto-revert after %.0f s", kAutoRevertSec);
        if (g_chanOn.load()) GameTogglePoseChannel("auto-revert");
        if (g_viewMode.load()) { g_viewMode = 0; SetFollow(false, 0, "auto-revert"); ViewAllOffIfUnused("auto-revert"); }
    }
    CamAutoRevert(kAutoRevertSec);
    bool any = GameHooksActive() || CamShiftMode() || CamF12Mode() || CamEyeOn();
    if (any && now - g_lastStateLog > 10) { g_lastStateLog = now; GameLogModeStates("periodic, every 10 s while a mode is on"); }
    if (!any) g_lastStateLog = 0;
}

// ================================================================ Phase 7: F8b writer description and F2 (view matrix hook)
struct ViewCand { uint32_t start, end, writeRva; std::vector<uint8_t> body; double rate; std::string how; };
static SRWLOCK g_candLock = SRWLOCK_INIT;
static std::vector<ViewCand>* g_viewCands = new std::vector<ViewCand>();
void GameClearViewCandidates() { SrwX lk(&g_candLock); g_viewCands->clear(); }

struct DecI { uint32_t rva; int len; std::string text; };
// linear decode [from, target); true if it lands exactly on target
static bool LinearTo(uint32_t from, uint32_t target, std::vector<DecI>& out) {
    out.clear();
    uint32_t ip = from;
    while (ip < target && out.size() < 20000) {
        uint8_t b[16];
        if (!GcRead(b, (void*)(kImageBase + ip), 16)) return false;
        Dec d = Decode(b, kImageBase + ip);
        out.push_back({ip, d.len, d.text});
        ip += d.len;
    }
    return ip == target;
}
static bool IsArith(const std::string& t) {
    static const char* k[] = {"vmul", "vadd", "vsub", "vdiv", "vsqrt", "vshuf", "vunpck", "vxor", "vfma", "vdp", "vcvt", "(VEX map 2", "mulss", "mulps", "addss", "addps",
                              "subss", "subps", "divss", "sqrt", "shufps", "unpck", "xorps", "dpps"};
    for (auto* p : k) if (t.compare(0, strlen(p), p) == 0) return true;
    return false;
}
std::string GameDescribeWriter(uintptr_t rip, bool viewSlot, double rate) {
    std::string s;
    Guard([&] {
        const GcImage* g = GetImage();
        if (!g->headers || rip <= kImageBase || rip >= kImageBase + g->sizeOfImage) { s = "    writer is outside the game image (not hookable by our rules)\n"; return; }
        uint32_t ripRva = (uint32_t)(rip - kImageBase), start = 0, end = 0, writeRva = 0;
        std::string how;
        std::vector<DecI> ins;
        GcFunc f;
        if (LookupPdata(*g, ripRva - 1, f) && ripRva - f.primary.BeginAddress < 65536 && LinearTo(f.primary.BeginAddress, ripRva, ins) && !ins.empty()) {
            start = f.primary.BeginAddress; end = f.primary.EndAddress; writeRva = ins.back().rva; how = "from .pdata: " + f.text;
        } else {
            for (int k = 1; k <= 15 && !start; ++k) {   // leaf: which instruction ends exactly at RIP, and is its start proven?
                uint8_t b[16];
                if (!GcRead(b, (void*)(rip - k), 16) || Decode(b, rip - k).len != k) continue;
                std::string lh; uint32_t st = ProveLeafStart(ripRva - k, lh);
                if (st && LinearTo(st, ripRva, ins) && !ins.empty() && ins.back().rva == ripRva - k) { start = st; writeRva = ripRva - k; how = "leaf, " + lh; }
            }
            if (start) {   // end = after the first ret
                std::vector<DecI> tail; uint32_t ip = ripRva;
                for (int n = 0; n < 2000; ++n) { uint8_t b[16]; if (!GcRead(b, (void*)(kImageBase + ip), 16)) break; Dec d = Decode(b, kImageBase + ip); ip += d.len; if (b[0] == 0xc3) { end = ip; break; } }
            }
        }
        if (!start) { s = Fmt("    owning function: start NOT proven (no .pdata entry and the leaf rule fails) - not hookable; RIP RVA 0x%lx\n", (unsigned long)ripRva); return; }
        // classify the whole function (or the part up to the write if it is long)
        std::vector<DecI> all; uint32_t stop = end && end - start <= 8192 ? end : ripRva;
        LinearTo(start, stop, all);
        int ar = 0, mv = 0, calls = 0;
        for (auto& x : all) { if (IsArith(x.text)) ar++; else if (x.text.compare(0, 4, "vmov") == 0 || x.text.compare(0, 3, "mov") == 0) mv++; if (x.text.compare(0, 4, "call") == 0) calls++; }
        std::string wtext = ins.empty() ? "?" : ins.back().text, src = "?";
        size_t cpos = wtext.rfind(", ");
        if (cpos != std::string::npos) {
            std::string reg = wtext.substr(cpos + 2);
            for (size_t i = ins.size() - 1; i-- > 0;) {
                const std::string& t = ins[i].text;
                size_t sp = t.find(' ');
                if (sp != std::string::npos && t.compare(sp + 1, reg.size() + 1, reg + ",") == 0) { src = Fmt("RVA 0x%lx: %s", (unsigned long)ins[i].rva, t.c_str()); break; }
            }
        }
        s = Fmt("    owning function RVA 0x%lx..0x%lx (%s)\n    write instruction RVA 0x%lx: %s; the stored register was last set by %s\n"
                "    %s: %d arithmetic, %d moves, %d calls in %zu instructions\n",
                (unsigned long)start, (unsigned long)end, how.c_str(), (unsigned long)writeRva, wtext.c_str(), src.c_str(),
                ar >= 3 ? "ARITHMETIC (computes the value)" : "plain copy", ar, mv, calls, all.size());
        if (viewSlot && end > start && end - start <= 8192) {
            ViewCand c{start, end, writeRva, std::vector<uint8_t>(end - start), rate, how};
            if (GcRead(c.body.data(), (void*)(kImageBase + start), c.body.size())) {
                SrwX lk(&g_candLock);
                bool dup = false; for (auto& o : *g_viewCands) if (o.start == start) { dup = true; o.rate = std::max(o.rate, rate); }
                if (!dup) g_viewCands->push_back(std::move(c));
                s += "    -> F2 candidate (writes the camera object's view matrix); its whole body was recorded as the signature\n";
            }
        }
    });
    return s;
}

static void ViewRestore(const char* why) {
    uintptr_t b = g_viewBase.load(); int restored = 0;
    float cur[16];
    if (b && g_haveV && GcRead(cur, (void*)(b + 0x20), 64) && memcmp(cur, g_outV, 64) == 0) { __try { memcpy((void*)(b + 0x20), g_gameV, 64); restored = 1; } __except (EXCEPTION_EXECUTE_HANDLER) {} }
    g_haveV = false;
    Logf("view restore (%s): view matrix %s", why, restored ? "still held our value and was put back" : "had been rewritten by the game already");
}
// the known view writer by its code (39 bytes of vmovaps [rdx+n] -> [rcx+0x20+n], one 7-byte instruction, ret, int3 padding before)
static const uint32_t kViewRva = 0x1350D20;
static bool KnownViewWriter(uint8_t body[47]) {
    static constexpr uint64_t kVHash = 0x423b7c82c896d553ull;
    uint8_t b[4 + 47] = {};
    if (!GcRead(b, (void*)(kImageBase + kViewRva - 4), sizeof(b)) || FnvOf(b + 4, 39) != kVHash || b[4 + 46] != 0xc3 || b[0] != 0xcc || b[1] != 0xcc || b[2] != 0xcc || b[3] != 0xcc) return false;
    if (Decode(b + 4 + 39, kImageBase + kViewRva + 39).len != 7) return false;
    memcpy(body, b + 4, 47); return true;
}
static bool EnsureViewHook(const char* key, uintptr_t anchor) {
    if (g_viewHooked) { g_viewBase = anchor ? anchor - 0x110 : 0; return true; }
    ViewCand c;
    {
        SrwS lk(&g_candLock);
        uint8_t b[47] = {};
        const uint32_t rva = kViewRva;
        bool known = KnownViewWriter(b);
        if (known) {
            c.start = rva; c.end = rva + 47; c.writeRva = rva + 4; c.rate = 0; c.how = "known code, checked byte by byte"; c.body.assign(b, b + 47);
        } else if (g_viewCands->empty()) { Logf("%s refused: the view writer at RVA 0x%lx does not have the known code and no F8b result exists - run F8b (with the car stopped)", key, (unsigned long)rva); return false; }
        else c = *std::max_element(g_viewCands->begin(), g_viewCands->end(), [](const ViewCand& a, const ViewCand& b) { return a.rate < b.rate; });
    }
    std::vector<uint8_t> now(c.body.size());
    uint8_t* target = (uint8_t*)(kImageBase + c.start);
    if (!GcRead(now.data(), target, now.size()) || now != c.body) { Logf("%s refused: the view writer at RVA 0x%lx changed since F8b recorded it", key, (unsigned long)c.start); return false; }
    void* tramp = nullptr;
    for (auto& x : g_viewCreated) if (x.first == c.start) tramp = x.second;
    if (!tramp) {
        MH_STATUS st = MH_CreateHook(target, (void*)&VrPostEntry3, &tramp);
        if (st != MH_OK) { Logf("%s refused: MH_CreateHook at RVA 0x%lx failed: %s", key, (unsigned long)c.start, MH_StatusToString(st)); return false; }
        g_viewCreated.push_back({c.start, tramp});
    }
    g_vrPostTramp[3] = tramp;
    if (!GcRead(now.data(), target, now.size()) || now != c.body) { Logf("%s refused: code changed while installing", key); return false; }
    g_viewBase = anchor ? anchor - 0x110 : 0; g_haveV = false;
    MH_STATUS st = MH_EnableHook(target);
    if (st != MH_OK) { Logf("%s refused: MH_EnableHook failed: %s", key, MH_StatusToString(st)); g_viewBase = 0; return false; }
    g_viewHookStart = c.start; g_viewHooked = true;
    Logf("%s: view writer hook installed at RVA 0x%lx (whole %zu-byte body matches the F8b record; start %s; write at RVA 0x%lx, %.1f writes/s)",
         key, (unsigned long)c.start, c.body.size(), c.how.c_str(), (unsigned long)c.writeRva, c.rate);
    return true;
}
static void ViewAllOffIfUnused(const char* why) {   // remove the view hook and the follow hooks when nothing uses them
    if (g_viewMode.load() || g_chanOn.load()) return;
    if (g_viewHooked) {
        MH_STATUS st = MH_DisableHook((void*)(kImageBase + g_viewHookStart));
        Logf("view writer hook at RVA 0x%lx disabled (%s)", (unsigned long)g_viewHookStart, MH_StatusToString(st));
        g_viewHooked = false;
    }
    ViewRestore(why);
    g_viewBase = 0;
    if (g_followOn) {
        g_followOn = false;
        PoseRestore(why);
        if (!g_poseMode.load() && g_poseHooked) PoseUninstallAll();
        if (!g_poseMode.load()) g_poseBase = 0;
    }
    CamSetB3Follow(false);
    g_offW[0] = g_offW[1] = g_offW[2] = 0;
}
// ---- packaged mod: is the right game there, and is its main camera drawing? (hotkey thread; the hook only looks while VR is off)
int GameModProbe() {   // 0 nothing there yet, 1 another build, 2 the known build but its code is not (yet) as expected, 3 ready
    IMAGE_DOS_HEADER dos; IMAGE_NT_HEADERS64 nt; uint8_t b[47];
    if (!GcRead(&dos, (void*)kImageBase, sizeof(dos)) || dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew <= 0 || dos.e_lfanew > 4096) return 0;
    if (!GcRead(&nt, (void*)(kImageBase + dos.e_lfanew), sizeof(nt)) || nt.Signature != IMAGE_NT_SIGNATURE) return 0;
    if (nt.FileHeader.TimeDateStamp != kGameTimeStamp) return 1;
    std::string why;
    if (!KnownViewWriter(b)) return 2;
    for (const GcTarget& t : kTargets) if (!g_viewHooked && !g_fovHooked && !g_poseHooked && (!CheckSig(t, why) || !CheckBody(t, why))) return 2;
    return 3;
}
bool GameViewWatch(bool on) {
    if (on) return g_viewHooked || EnsureViewHook("automatic start", 0);
    if (g_viewHooked) ViewAllOffIfUnused("automatic start off");
    return true;
}
double GameMainViewAge() {   // seconds since the game wrote the view of its main camera
    LARGE_INTEGER t, f; QueryPerformanceCounter(&t); QueryPerformanceFrequency(&f);
    int64_t a = g_viewSeenQpc.load(std::memory_order_relaxed);
    return a ? (double)(t.QuadPart - a) / (double)f.QuadPart : 1e9;
}
// start/stop translation following (position copies + b3 check) for modes with a head translation
static void SetFollow(bool on, uintptr_t anchor, const char* key) {
    if (on && !g_followOn) {
        if (!InstallPoseHooks(anchor, key)) { Logf("%s: position copies cannot follow (hooks refused); only the view will move, b2 position fields will disagree", key); return; }
        g_followOn = true; CamSetB3Follow(true);
    } else if (!on && g_followOn) { g_followOn = false; PoseRestore("translation off"); g_offW[0] = g_offW[1] = g_offW[2] = 0; CamSetB3Follow(false); }
}
// F2: test rotations (modes 1..4); F1: test translations / roll / combined (modes 5..9). One shared view hook.
static void CycleViewTest(const char* key, const char* why, int first, int last) {
    Guard([&] {
        if (g_light) { Logf("%s (%s) ignored: light mode", key, why); return; }
        int prev = g_viewMode.load();
        bool mine = prev >= first && prev <= last;
        int m = !mine ? first : (prev == last ? 0 : prev + 1);
        if (!g_reported) ReportWindow();
        if (m == 0) {
            g_viewMode = 0;
            SetFollow(false, 0, key);
            ViewAllOffIfUnused(Fmt("%s off", key).c_str());
            Logf("%s mode -> OFF (by %s)", key, why);
            return;
        }
        uintptr_t anchor = 0;
        if (!prev) {
            if (g_chanOn.load()) { Logf("%s refused: the pose channel is on (Shift+F1 or F4 first)", key); return; }
            if (!PrepareCommon(key, &anchor)) return;
            if (g_poseMode.load()) { g_poseMode = 4; GameCyclePose(Fmt("%s turned on (F5 also changes the camera)", key).c_str()); }
            if (CamShiftMode()) CamShiftOff(Fmt("%s turned on", key).c_str());
            if (CamF12Mode()) CamF12Off(Fmt("%s turned on", key).c_str());
            if (!EnsureViewHook(key, anchor)) return;
        } else { ViewRestore("changing mode"); CamGetAnchor(&anchor); }
        const TestPose& tp = kTest[m];
        bool translates = tp.t[0] != 0 || tp.t[1] != 0 || tp.t[2] != 0;
        SetFollow(translates, anchor, key);
        g_viewMode = m; g_onAt[3] = NowSec(); g_trackBinds = true;
        StartWindow(Fmt("%s view %s", key, tp.name));
        Logf("%s mode -> %s (by %s): applied to the camera object's view matrix (base %p + 0x20) after every call of the view writer%s; off after %.0f s",
             key, tp.name, why, (void*)g_viewBase.load(), translates ? ", position copies (+0x110/+0x120/+0x130) moved by the same world offset" : "", kAutoRevertSec);
    });
}
void GameCycleView(const char* why) { CycleViewTest("F2", why, 1, 4); }
void GameCycleViewT(const char* why) { CycleViewTest("F1", why, 5, 9); }
const char* GameViewModeName() { int m = g_viewMode.load(); return g_chanOn.load() ? "pose channel" : (m >= 0 && m < 10 ? kTest[m].name : "?"); }

// Shift+F1: pose channel on/off (external head pose from Local\vrhook_pose_<pid>)
void GameTogglePoseChannel(const char* why) {
    Guard([&] {
        if (g_light) { Logf("pose channel (%s) ignored: light mode", why); return; }
        if (!g_reported) ReportWindow();
        if (g_chanOn.load()) {
            g_chanOn = false;
            SetFollow(false, 0, "pose channel");
            ViewAllOffIfUnused("pose channel off");
            Logf("pose channel -> OFF (by %s); reads %ld, fresh poses %ld, torn reads %ld, rejected %ld", why, g_chanReads, g_chanFresh, g_chanTorn, g_chanRejected);
            return;
        }
        if (!g_poseBlk) { Logf("pose channel refused: shared memory was not created"); return; }
        if (g_viewMode.load()) { g_viewMode = 0; SetFollow(false, 0, "pose channel"); ViewRestore("pose channel takes over"); }
        uintptr_t anchor = 0;
        GameImageLog("pose channel");
        if (!GetImage()->mapped) { Logf("pose channel ignored: nothing mapped at 0x140000000 (no game code)"); return; }
        std::string vwhy;
        if (CamGetAnchor(&anchor) && !CamValidateAnchor(anchor, vwhy)) anchor = 0;   // an old scan result is only a head start
        g_mainBase = anchor ? anchor - 0x110 : 0;
        if (g_tls == TLS_OUT_OF_INDEXES) g_tls = TlsAlloc();
        g_adopted = 0; g_viewAppliedQpc = 0; g_hkBad = 0;
        if (g_poseMode.load()) { g_poseMode = 4; GameCyclePose("pose channel turned on"); }
        if (CamShiftMode()) CamShiftOff("pose channel turned on");
        if (CamF12Mode()) CamF12Off("pose channel turned on");
        if (!EnsureViewHook("pose channel", anchor)) return;
        SetFollow(true, anchor, "pose channel");
        g_lastSeq = 0; g_lastSeqT = -1e9; g_lastGood = {{0, 0, 0, 1}, {0, 0, 0}};
        g_chanReads = g_chanTorn = g_chanRejected = g_chanFresh = 0;
        g_chanOn = true; g_onAt[3] = NowSec(); g_trackBinds = true;
        StartWindow("pose channel");
        Logf("pose channel -> ON (by %s): head pose from the shared block is applied to the view after every call of the view writer; stale > 100 ms fades to identity in 0.5 s; off after %.0f s",
             why, kAutoRevertSec);
    });
}