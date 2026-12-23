// camtools.cpp - Phase 3 interactive tools
//   F10: find the main-view constant block (layout from docs/camera-findings.md), then scan the process's readable
//        memory for the camera position / axes / FOV values and rank clusters  -> logs\camscan-<ts>.txt
//   F11: eye-shift test. Cycles off -> +0.5 m -> -0.5 m -> off along the camera right vector by rewriting every
//        strictly-validated main-view b2 copy and the camera position in b3 copies (CPU-mapped upload memory) right
//        before ExecuteCommandLists; restores what it changed when switched off.
#include "capture.h"
#include "vrpose.h"
#include "vrviewblock.h"
#include <unordered_map>
#include <map>
#include <deque>
#include <algorithm>
#include <cmath>

std::atomic<bool> g_trackBinds{false};
extern std::wstring g_logsDir;

static bool SafeRead(void* dst, const void* src, size_t n) {
    __try { memcpy(dst, src, n); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
static bool SafeWrite(void* dst, const void* src, size_t n) {
    __try { memcpy(dst, src, n); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// ================================================================ view block (b2) layout
// floats (memory order, column-vector matrices stored row by row):
//  [0..15] View  [16..31] ViewProj  [32..35] camera pos (w = 1)  [64..79] camera-relative ViewProj
//  [80..83] and [84..87] camera pos copies.  b3: [156..159] truncated camera origin (w = 1), [236..238] camera pos, [239] uint 1
static void ShiftViewBlock(float* f, const ViewBlock& v, double d) {
    // camera moves by d along its right vector: t'.x = t.x - d; VP col3 -= d * P[:,0]; pos copies += d * right
    f[3] = (float)(v.V[0][3] - d);
    for (int i = 0; i < 4; ++i) f[16 + i * 4 + 3] = (float)(v.VP[i][3] - d * v.P[i][0]);
    for (int base : {32, 80, 84}) for (int k = 0; k < 3; ++k) f[base + k] = (float)(v.pos[k] + d * v.right[k]);
}
static bool ParseB3(const uint8_t* p, double pos[3]) {
    float o[4], c[3]; uint32_t one;
    memcpy(o, p + 624, 16); memcpy(c, p + 944, 12); memcpy(&one, p + 956, 4);
    if (one != 1 || o[3] != 1.0f) return false;
    for (int k = 0; k < 3; ++k) { if (!std::isfinite(c[k]) || (float)std::trunc(c[k]) != o[k]) return false; pos[k] = c[k]; }
    return true;
}

// ================================================================ shared state
static SRWLOCK g_camLock = SRWLOCK_INIT;
enum { KIND_NONE = 0, KIND_B2, KIND_B3, KIND_LIGHT, KIND_INV };
struct FrameEntry { int kind; uint32_t binds; uint8_t* cpu; ViewBlock vb; double b3pos[3]; bool patched;
                    bool ours; int proj; uint32_t eclId; VrViewId id; };   // vrhook_st5: ours = memory still holds our rewrite (vb = the original); proj 0 the game's, 1 wide, 2 rewrite failed
static std::unordered_map<uint64_t, FrameEntry>* g_frameVas = new std::unordered_map<uint64_t, FrameEntry>();
struct ProjKey { double xs, ys; };
static bool g_haveMain = false;
static ProjKey g_main = {};
static ViewBlock g_lastMain = {};
static bool g_haveLastMain = false;
static std::atomic<int> g_shiftMode{0};   // 0 off, 1 +0.5 m, 2 -0.5 m
static std::atomic<int> g_f12Mode{0};     // F12 write test mode (see below)
static double g_shiftOnAt = 0, g_f12OnAt = 0;   // last press (auto revert)
static uint32_t g_shiftFrames = 0;
struct FrameStats { uint32_t b2Main = 0, b2MainAlready = 0, b2Other = 0, b2Reject = 0, b3 = 0, b3Already = 0, b3Far = 0, writeFail = 0; std::map<std::string, uint32_t> rejects; };
static FrameStats g_fs;
static std::vector<uint32_t> g_recentCounts;

// patch store: originals and patched bytes live in one VirtualAlloc arena (skipped by the F10 scan)
static uint8_t* g_arena = nullptr; static size_t g_arenaUsed = 0; static const size_t kArena = 16u << 20;
struct PatchRec { uint8_t* cpu; uint32_t len; uint8_t* orig; uint8_t* patched; uint32_t stamp; };
static std::unordered_map<uint64_t, PatchRec>* g_patches = new std::unordered_map<uint64_t, PatchRec>();
// vrhook_st5: the arena is recycled. Up to st4 nothing was ever given back, and on the game (2026-12-21) the b2 rewrite failed for
// the first ~25 s of wide mode after 5 minutes of b3 patches. Records not used for 240 frames whose memory the game has
// rewritten go to a free list, a few per frame.
static uint32_t g_patchFrame = 0, g_patchEvicted = 0;
static std::vector<uint8_t*>* g_freeB2 = new std::vector<uint8_t*>(); static std::vector<uint8_t*>* g_freeB3 = new std::vector<uint8_t*>();
static std::deque<std::pair<uint64_t, uint32_t>>* g_patchAge = new std::deque<std::pair<uint64_t, uint32_t>>();

static bool IsMainProj(const ViewBlock& v) {
    return g_haveMain && Near(v.xs, g_main.xs, 1e-4 * g_main.xs) && Near(v.ys, g_main.ys, 1e-4 * g_main.ys);
}
static std::atomic<bool> g_f3On{false}, g_eyeOn{false};
static double g_f3Ys0 = 0, g_f3Orig = 0;
// st6: same place and direction but another fov = another camera on purpose (up to st5 it could get the wide projection too)
static bool KnownFov(const ViewBlock& v) {
    double nx, ny; const double y = v.ys, t = 1e-3 * y;
    return (g_haveMain && Near(y, g_main.ys, t)) || (GameWideProj(&nx, &ny) && Near(y, ny, t)) || Near(y, 0.57735, t) || (g_f3Ys0 > 0 && Near(y, g_f3Ys0, t));   // 0.57735: 120 deg
}
// st7: a camera object the game has just switched to still has the game's own aspect for a frame while the last one had ours
static bool GameAspect(const ViewBlock& v) { double a = g_eyeOn.load() ? GameRenderAspect() : 0; return a > 0 && Near(v.aspect, a, 2e-3 * a); }
// Phase 6: a main-view copy is also recognised by the camera itself (same position and forward as last frame's main view,
// same aspect), so the first frame after a fov change is no longer skipped as "other projection" (real-game log).
static bool IsMainView(const ViewBlock& v) {
    if (IsMainProj(v)) return true;
    if (g_eyeOn.load() && !KnownFov(v)) return false;
    if (!g_haveLastMain || (!Near(v.aspect, g_lastMain.aspect, 1e-3 * g_lastMain.aspect) && !GameAspect(v))) return false;
    double dp = 0, df = 0;
    for (int k = 0; k < 3; ++k) { dp += (v.pos[k] - g_lastMain.pos[k]) * (v.pos[k] - g_lastMain.pos[k]); df += v.fwd[k] * g_lastMain.fwd[k]; }
    return std::sqrt(dp) < 0.05 && df > 0.9999;
}
// F3 (decoupled fov): rewrite the main b2 copies' projection rows to the game's own fov
struct F3Stats { uint32_t patched = 0, already = 0, failed = 0, alreadyOrig = 0; double afterFov = 0; };
static F3Stats g_f3s;
static uint32_t g_f3Frames = 0, g_f3Ok = 0; static double g_f3DrawSum = 0; static uint32_t g_f3DrawFrames = 0; static std::string g_f3Rts;
// Phase 8: b3 camera positions follow the translated eye; per-eye b2/b3 rewrite from the pose block
static std::atomic<bool> g_b3Follow{false};
struct EyeStats { uint32_t b2 = 0, b2Already = 0, b2Fail = 0, b3Self = 0, b3Patched = 0, b3Far = 0; double fov = 0, xo = 0; };
static std::string g_eyeFailWhy; static uint64_t g_eyeFailN = 0, g_b3FailN = 0;
static void EyeFail(const std::string& why);
static ViewBlock g_subMain = {}; static bool g_haveSubMain = false;   // the main view submitted last (any window)
static uint32_t g_eclId = 0;
static EyeStats g_es; static uint32_t g_eyeFrames = 0, g_b3Frames = 0;
static bool g_eyeHave = false; static VrPoseBlock g_eyeBlk = {};
static double g_eyeOnAt = 0;
static bool ClassifyVa(uint64_t va, FrameEntry& e) {
    e = {}; e.kind = KIND_NONE;
    uint64_t avail = 0;
    uint8_t* cpu = CapCpuForVa(va, &avail);
    if (!cpu) return false;
    e.cpu = cpu;
    if (avail >= kB2Bytes) {
        float q[2];
        if (SafeRead(&q[0], cpu + 60, 4) && SafeRead(&q[1], cpu + 140, 4) && q[0] == 1.0f && q[1] == 1.0f) {
            float f[100];
            if (SafeRead(f, cpu, kB2Bytes)) {
                const char* why;
                auto pt = g_patches->find(va);   // still our rewrite of an earlier window (a frame split by the Present, or a constant the game did not write again)
                if (pt != g_patches->end() && pt->second.len == kB2Bytes && !memcmp(pt->second.patched, f, kB2Bytes)) { memcpy(f, pt->second.orig, kB2Bytes); e.ours = true; }
                if (ParseViewBlock(f, e.vb, &why)) { e.kind = KIND_B2; return true; }
                g_fs.b2Reject++; g_fs.rejects[why]++;
            }
        }
    }
    if (avail >= kB3Bytes) {
        uint8_t b[kB3Bytes];
        uint32_t one = 0;
        if (SafeRead(&one, cpu + 956, 4) && one == 1 && SafeRead(b, cpu, kB3Bytes) && ParseB3(b, e.b3pos)) { e.kind = KIND_B3; return true; }
    }
    float l[48];   // st7
    if (avail >= sizeof(l) && SafeRead(&l[14], cpu + 56, 8)) {
        LightBlock lb; InvBlock ib;
        if (l[15] == 1.0f && SafeRead(l, cpu, sizeof(l)) && ParseLightBlock(l, lb)) e.kind = KIND_LIGHT;
        else if (l[14] == 1.0f && SafeRead(l, cpu, sizeof(l)) && ParseInvBlock(l, ib)) e.kind = KIND_INV;
    }
    return true;
}

static void FreePatch(const PatchRec& r) { (r.len == kB2Bytes ? g_freeB2 : g_freeB3)->push_back(r.orig); }
static const char* g_storeWhy = "";
static bool StorePatch(uint64_t va, uint8_t* cpu, const void* orig, const void* patched, uint32_t len) {   // len: kB2Bytes or 16
    auto it = g_patches->find(va);
    if (it != g_patches->end() && it->second.len != len) { FreePatch(it->second); g_patches->erase(it); it = g_patches->end(); }   // the address holds another kind of block now
    if (it == g_patches->end()) {
        auto& fl = *(len == kB2Bytes ? g_freeB2 : g_freeB3);
        uint8_t* mem = nullptr;
        if (!fl.empty()) { mem = fl.back(); fl.pop_back(); }
        else {
            if (!g_arena) g_arena = (uint8_t*)VirtualAlloc(nullptr, kArena, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
            if (!g_arena || g_arenaUsed + 2 * len > kArena) { g_storeWhy = "patch store full"; return false; }
            mem = g_arena + g_arenaUsed; g_arenaUsed += 2 * len;
        }
        it = g_patches->emplace(va, PatchRec{cpu, len, mem, mem + len, 0}).first;
        g_patchAge->push_back({va, g_patchFrame});
    }
    PatchRec& r = it->second;
    r.cpu = cpu; r.stamp = g_patchFrame;
    memcpy(r.orig, orig, len); memcpy(r.patched, patched, len);
    if (!SafeWrite(cpu, patched, len)) { g_storeWhy = "memory not writable"; return false; }
    return true;
}
static void EvictPatches() {   // once per Present, g_camLock held
    ++g_patchFrame;
    for (int i = 0; i < 96 && !g_patchAge->empty(); ++i) {
        auto a = g_patchAge->front();
        if (g_patchFrame - a.second < 240) break;
        g_patchAge->pop_front();
        auto it = g_patches->find(a.first);
        if (it == g_patches->end()) continue;
        PatchRec& r = it->second; uint8_t cur[16];
        if (g_patchFrame - r.stamp < 240) { g_patchAge->push_back({a.first, r.stamp}); continue; }
        // the patched bytes differ from the original somewhere in the first 16 bytes only for b3; b2: compare a ViewProj row
        uint32_t off = r.len == kB2Bytes ? 64 : 0;
        if (SafeRead(cur, r.cpu + off, 16) && !memcmp(cur, r.patched + off, 16)) { r.stamp = g_patchFrame; g_patchAge->push_back({a.first, g_patchFrame}); continue; }   // still ours: must stay restorable
        FreePatch(r); g_patches->erase(it); ++g_patchEvicted;
    }
}
static bool AlreadyPatched(uint64_t va, const uint8_t* cur, uint32_t len) {
    auto it = g_patches->find(va);
    return it != g_patches->end() && it->second.len == len && memcmp(it->second.patched, cur, len) == 0;
}
static void RestoreAll(const char* why) {
    uint32_t restored = 0, overwritten = 0;
    for (auto& e : *g_patches) {
        std::vector<uint8_t> cur(e.second.len);
        if (SafeRead(cur.data(), e.second.cpu, e.second.len) && memcmp(cur.data(), e.second.patched, e.second.len) == 0) {
            SafeWrite(e.second.cpu, e.second.orig, e.second.len); restored++;
        } else overwritten++;
    }
    Logf("eye-shift: %s -> restored %u patched ranges that were still ours, %u had already been rewritten by the game", why, restored, overwritten);
    g_patches->clear(); g_arenaUsed = 0; g_freeB2->clear(); g_freeB3->clear(); g_patchAge->clear();
}

static void EyeFail(const std::string& why) {
    g_es.b2Fail++; ++g_eyeFailN; g_eyeFailWhy = why;
    static double last = -10; double now = NowSec();
    if (now - last > 2) { last = now; Logf("eye rewrite: a main b2 copy was NOT rewritten: %s (total %llu); patch store %zu KB used, %zu records", why.c_str(), (unsigned long long)g_eyeFailN, g_arenaUsed >> 10, g_patches->size()); }
}
// a b2 block of the main camera: its projection/place says so, or it is exactly a view the head tracking wrote
static bool IsMainEntry(const FrameEntry& e) {
    if (e.kind != KIND_B2) return false;
    if (IsMainView(e.vb)) return true;
    if (!e.id.matched) return false;
    double nx, ny;
    if (!KnownFov(e.vb)) return false;
    return GameAspect(e.vb) || (g_haveMain && Near(e.vb.aspect, g_main.ys / g_main.xs, 2e-3 * e.vb.aspect)) || (GameWideProj(&nx, &ny) && Near(e.vb.aspect, ny / nx, 2e-3 * e.vb.aspect));
}
struct VaCache { uint64_t va; uint32_t gen; FrameEntry* e; };   // thousands of binds per frame, a few hundred addresses
static VaCache g_vaCache[4096]; static uint32_t g_vaGen = 1;
static FrameEntry& EntryFor(uint64_t va) {
    VaCache& c = g_vaCache[(va >> 8) & 4095];
    if (c.va == va && c.gen == g_vaGen) return *c.e;
    auto it = g_frameVas->find(va);
    if (it == g_frameVas->end()) {
        FrameEntry e; ClassifyVa(va, e);
        if (e.kind == KIND_B2) { e.id = VrMatchView(e.vb.fwd, e.vb.right, e.vb.vpos); if (e.ours) e.proj = 1; }
        it = g_frameVas->emplace(va, e).first;
    }
    c = {va, g_vaGen, &it->second};   // map nodes do not move
    return it->second;
}
static double ShiftMeters() { int m = g_shiftMode.load(); return m == 1 ? 0.5 : m == 2 ? -0.5 : 0.0; }

static std::vector<VrSubView> g_subViews;
// st7: the two other places with the main camera's projection (vrviewblock.h). With nativeproj sticking they already are right (counted "same"); if not, the
// projection is written here. A different view cannot be repaired and is only counted.
static LightStats g_ls = {};
LightStats CamLightStats() { SrwX lk(&g_camLock); return g_ls; }
static bool Patch16(uint64_t va, uint8_t* cpu, const float* was, const float* now) {
    if (!memcmp(was, now, 16)) return true;
    return StorePatch(va, cpu, was, now, 16);
}
static void LightFix(uint64_t va, FrameEntry& e, const ViewBlock& mv, const float t[4]) {
    float f[48]; if (!SafeRead(f, e.cpu, sizeof(f))) return;
    const bool sym = Near(t[0], t[1], 1e-3) && Near(t[2], t[3], 1e-3); const double xs = 2.0 / (t[0] + t[1]), ys = 2.0 / (t[2] + t[3]);
    if (e.kind == KIND_LIGHT) {
        LightBlock b; if (!ParseLightBlock(f, b)) return;
        double dp = 0, df = 0; for (int k = 0; k < 3; ++k) { dp += (b.pos[k] - mv.vpos[k]) * (b.pos[k] - mv.vpos[k]); df += b.fwd[k] * mv.fwd[k]; }
        dp = std::sqrt(dp); if (dp > 0.5 || df < 0.5) return;   // the mirror looks back, probes are square
        if (Near(b.xs, b.ys, 1e-3)) return;
        if (dp > 0.03 || df < 0.99999) { g_ls.view++; static double last = -10; double now = NowSec();
            if (now - last > 5) { last = now; Logf("light block: its view is %.3f m / %.3f deg away from the picture's (%llu so far)", dp, std::acos(std::min(1.0, df)) * 57.29578, (unsigned long long)g_ls.view); } }
        if (Near(b.xs, xs, 2e-3 * xs) && Near(b.ys, ys, 2e-3 * ys)) { if (g_patches->count(va + 64)) { float c[4]; memcpy(c, f + 16, 16); if (AlreadyPatched(va + 64, (uint8_t*)c, 16)) return; } g_ls.same++; return; }
        g_ls.proj++; if (!sym) return;
        float n[48]; memcpy(n, f, sizeof(f)); LightRewrite(n, b, xs, ys);
        bool ok = true; for (int r = 4; r < 12; ++r) ok = Patch16(va + r * 16, e.cpu + r * 16, f + r * 4, n + r * 4) && ok;
        (ok ? g_ls.fixed : g_ls.failed)++;
    } else {
        InvBlock b; if (!ParseInvBlock(f, b) || b.w < 1000) return;   // the mirror's target is 480 wide
        if (Near(b.tx * xs, 1, 2e-3) && Near(b.ty * ys, 1, 2e-3)) { if (!AlreadyPatched(va, (uint8_t*)f, 16)) g_ls.invSame++; return; }
        g_ls.invOther++; if (!sym) return;
        float n[8]; memcpy(n, f, 32); n[0] = (float)(1 / xs); n[5] = (float)(1 / ys);
        if (Patch16(va, e.cpu, f, n) & Patch16(va + 16, e.cpu + 16, f + 4, n + 4)) g_ls.invFixed++; else g_ls.failed++;
    }
}
// ================================================================ ECL hook (before the real submission)
uint32_t CamOnECL(UINT n, ID3D12CommandList* const* lists) {
    uint32_t nB2 = 0;
    bool eyeOn = g_eyeOn.load();
    VrPoseBlock eb = {};
    const bool flat = VrFlat();   // st6: menus are shown on a flat screen: the game draws its own picture, nothing is rewritten
    bool eyeData = eyeOn && !flat && GameGetEyeData(eb);   // outside the lock (it takes its own)
    SrwX lk(&g_camLock);
    double d = ShiftMeters();
    int eyeIdx = 0; float eOff[3] = {0, 0, 0}, eTan[4] = {0, 0, 0, 0};
    if (eyeData) {
        eyeIdx = eb.eye == 2 ? 1 : 0;
        for (int k = 0; k < 3; ++k) eOff[k] = eb.eye == 0 ? 0.0f : eb.eyeOffset[eyeIdx][k];
        // eye 0 (VR wide): one frustum that contains both eyes, the same for every frame; the eye's offset is already in the
        // game's own camera (alternate eyes) or nowhere (mono), so nothing is moved here
        for (int k = 0; k < 4; ++k) eTan[k] = eb.eye == 0 ? eb.fovTan[0][k] > eb.fovTan[1][k] ? eb.fovTan[0][k] : eb.fovTan[1][k] : eb.fovTan[eyeIdx][k];
        g_eyeHave = true; g_eyeBlk = eb;
    }
    if (eyeData && eb.eye == 0) VrWideTangents(eTan);   // VR: canted views included
    const uint32_t ecl = ++g_eclId;
    static std::vector<FrameEntry*> mains; mains.clear();   // main camera copies bound in this submission (g_camLock held)
    // b3 follows the camera of the frame being submitted (with alternate eyes the last window's camera is the OTHER eye)
    bool follow = g_b3Follow.load() || eyeData;
    if (follow || g_trackBinds.load()) {
        for (UINT i = 0; i < n && lists; ++i) {
            const std::vector<std::pair<uint32_t, uint64_t>>* b = nullptr;
            if (!lists[i] || !GetListBinds(lists[i], &b) || !b) continue;
            uint64_t prev = 0;
            for (auto& pr : *b) {
                if (pr.second == prev) continue;
                prev = pr.second;
                FrameEntry& e = EntryFor(pr.second);
                if (e.kind != KIND_B2 || e.eclId == ecl || !IsMainEntry(e)) continue;
                e.eclId = ecl;
                if (mains.empty() || e.id.matched) { g_subMain = e.vb; g_haveSubMain = true; }
                mains.push_back(&e);
            }
        }
    }
    const ViewBlock& bv = g_haveSubMain ? g_subMain : g_lastMain;
    bool b3Follow = follow && (g_haveSubMain || g_haveLastMain);
    double b3Target[3];
    for (int k = 0; k < 3; ++k) b3Target[k] = bv.pos[k] + eOff[0] * bv.right[k] + eOff[1] * bv.up[k] + eOff[2] * bv.fwd[k];
    for (UINT i = 0; i < n && lists; ++i) {
        const std::vector<std::pair<uint32_t, uint64_t>>* b = nullptr;
        if (!lists[i] || !GetListBinds(lists[i], &b) || !b) continue;
        const std::vector<DsSeg>* segs = nullptr;   // vrhook_st2: which depth buffer do the main camera's draws use?
        if (g_stArmed.load(std::memory_order_relaxed)) GetListDsSegs(lists[i], &segs);
        size_t si = 0; uint32_t bi = 0; std::vector<char> segFlag(segs ? segs->size() : 0);
        for (auto& pr : *b) {
            uint64_t va = pr.second; uint32_t bindIdx = bi++;
            FrameEntry& e = EntryFor(va);
            e.binds++;
            if (e.kind == KIND_B2) ++nB2;
            if (e.kind == KIND_B2 && !segFlag.empty()) {
                while (si + 1 < segs->size() && (*segs)[si + 1].bindStart <= bindIdx) ++si;
                if ((*segs)[si].bindStart <= bindIdx) segFlag[si] = IsMainView(e.vb) && g_haveMain && Near(e.vb.ys, g_main.ys, 0.15 * g_main.ys) ? 1 : (segFlag[si] == 1 ? 1 : 2);
            }
            if (eyeData && !e.patched && e.kind == KIND_B2) {   // Phase 8: per-eye rewrite (takes precedence over the F3 rewrite)
                e.patched = true;
                if (!IsMainEntry(e)) continue;
                e.proj = 2;
                bool native = Near(e.vb.xs * (eTan[0] + eTan[1]), 2, 4e-3) && Near(e.vb.ys * (eTan[2] + eTan[3]), 2, 4e-3) && Near(eTan[0], eTan[1], 1e-3) && Near(eTan[2], eTan[3], 1e-3);   // st6: the game itself rendered this frustum
                (native ? g_natMatch : g_natOther)++; if (native) e.proj = 1;
                uint8_t cur[kB2Bytes];
                if (!SafeRead(cur, e.cpu, kB2Bytes)) { EyeFail("unreadable"); continue; }
                if (AlreadyPatched(va, cur, kB2Bytes)) { g_es.b2Already++; e.proj = 1; continue; }
                float f[100]; memcpy(f, cur, kB2Bytes);
                ViewBlock v; const char* why;
                if (!ParseViewBlock(f, v, &why)) { EyeFail(std::string("before: ") + why); continue; }
                if (!EyeRewriteB2(f, v, eOff, eTan)) { EyeFail("eye tangents out of range"); continue; }
                ViewBlock chk;
                if (!ParseViewBlock(f, chk, &why)) { EyeFail(std::string("after: ") + why); continue; }
                if (StorePatch(va, e.cpu, cur, f, kB2Bytes)) { g_es.b2++; g_es.fov = chk.fov; g_es.xo = chk.P[0][2]; e.proj = 1; } else EyeFail(g_storeWhy);
                continue;
            }
            if (e.kind == KIND_LIGHT || e.kind == KIND_INV) { if (eyeData && eb.eye == 0 && g_haveSubMain && !e.patched) { e.patched = true; LightFix(va, e, g_subMain, eTan); } continue; }
            if (b3Follow && !e.patched && e.kind == KIND_B3) {   // Phase 8: b3 camera position on the (translated / eye) position
                e.patched = true;
                uint8_t cur[16];
                if (!SafeRead(cur, e.cpu + 944, 16)) continue;
                if (AlreadyPatched(va + 944, cur, 16)) { g_es.b3Self++; continue; }
                float c[3]; memcpy(c, cur, 12);
                double dd = 0, dg = 0;
                for (int k = 0; k < 3; ++k) { dd += (c[k] - b3Target[k]) * (c[k] - b3Target[k]); dg += (c[k] - bv.pos[k]) * (c[k] - bv.pos[k]); }
                if (std::sqrt(dd) <= 0.005) { g_es.b3Self++; continue; }
                if (std::sqrt(dd) > 2.0 && std::sqrt(dg) > 2.0) { g_es.b3Far++; continue; }
                uint8_t np[16]; memcpy(np, cur, 16);
                float nc[3]; for (int k = 0; k < 3; ++k) nc[k] = (float)b3Target[k];
                memcpy(np, nc, 12);
                if (StorePatch(va + 944, e.cpu + 944, cur, np, 16)) g_es.b3Patched++; else ++g_b3FailN;
                continue;
            }
            if (g_f3On.load() && !flat && !e.patched && e.kind == KIND_B2) {   // F3: projection back to the game's own fov
                e.patched = true;
                if (!IsMainView(e.vb)) continue;
                if (Near(e.vb.ys, g_f3Ys0, 1e-4 * g_f3Ys0)) { g_f3s.alreadyOrig++; g_f3s.afterFov = e.vb.fov; continue; }   // game fov = original: nothing to do
                uint8_t cur[kB2Bytes];
                if (!SafeRead(cur, e.cpu, kB2Bytes)) { g_f3s.failed++; continue; }
                if (AlreadyPatched(va, cur, kB2Bytes)) { g_f3s.already++; continue; }
                float f[100]; memcpy(f, cur, kB2Bytes);
                ViewBlock v; const char* why;
                if (!ParseViewBlock(f, v, &why)) { g_f3s.failed++; continue; }
                double sy = g_f3Ys0 / v.ys, ra = GameRenderAspect(), nx, ny, sx = GameWideProj(&nx, &ny) && ra > 0 ? g_f3Ys0 / ra / v.xs : sy;   // st6: the object's aspect may be ours
                for (int r = 0; r < 2; ++r) for (int j = 0; j < 4; ++j) { double sc = r ? sy : sx; f[16 + r * 4 + j] = (float)(f[16 + r * 4 + j] * sc); f[64 + r * 4 + j] = (float)(f[64 + r * 4 + j] * sc); }
                ViewBlock chk;
                if (!ParseViewBlock(f, chk, &why) || !Near(chk.ys, g_f3Ys0, 1e-3 * g_f3Ys0)) { g_f3s.failed++; continue; }
                if (StorePatch(va, e.cpu, cur, f, kB2Bytes)) { g_f3s.patched++; g_f3s.afterFov = chk.fov; } else g_f3s.failed++;
                continue;
            }
            if (d == 0 || e.patched || e.kind == KIND_NONE) continue;
            if (e.kind == KIND_B2) {
                if (!IsMainView(e.vb)) { g_fs.b2Other++; e.patched = true; continue; }
                uint8_t cur[kB2Bytes];
                if (!SafeRead(cur, e.cpu, kB2Bytes)) { g_fs.writeFail++; e.patched = true; continue; }
                if (AlreadyPatched(va, cur, kB2Bytes)) { g_fs.b2MainAlready++; e.patched = true; continue; }
                float f[100]; memcpy(f, cur, kB2Bytes);
                ViewBlock v; const char* why;
                if (!ParseViewBlock(f, v, &why)) { g_fs.b2Reject++; g_fs.rejects[std::string("at patch time: ") + why]++; e.patched = true; continue; }
                ShiftViewBlock(f, v, d);
                ViewBlock chk;
                if (!ParseViewBlock(f, chk, &why)) { g_fs.b2Reject++; g_fs.rejects[std::string("after shift: ") + why]++; e.patched = true; continue; }
                if (StorePatch(va, e.cpu, cur, f, kB2Bytes)) { g_fs.b2Main++; g_lastMain = v; g_haveLastMain = true; } else g_fs.writeFail++;
                e.patched = true;
            } else if (e.kind == KIND_B3) {
                e.patched = true;
                if (!g_haveLastMain) { g_fs.b3Far++; continue; }
                uint8_t cur[16];
                if (!SafeRead(cur, e.cpu + 944, 16)) { g_fs.writeFail++; continue; }
                if (AlreadyPatched(va + 944, cur, 16)) { g_fs.b3Already++; continue; }
                float c[3]; memcpy(c, cur, 12);
                double dist = 0;
                for (int k = 0; k < 3; ++k) dist += (c[k] - g_lastMain.pos[k]) * (c[k] - g_lastMain.pos[k]);
                if (std::sqrt(dist) > 2.0) { g_fs.b3Far++; continue; }   // not the main camera position
                uint8_t np[16]; memcpy(np, cur, 16);
                float nc[3]; for (int k = 0; k < 3; ++k) nc[k] = (float)(c[k] + d * g_lastMain.right[k]);
                memcpy(np, nc, 12);
                if (StorePatch(va + 944, e.cpu + 944, cur, np, 16)) g_fs.b3++; else g_fs.writeFail++;
            }
        }
        char carry = 0;   // a target change without a new b2 bind keeps the camera of the segment before
        for (size_t k = 0; k < segFlag.size(); ++k) { if (segFlag[k]) carry = segFlag[k]; if (carry == 1) StNoteMainDepth((*segs)[k].ds, (*segs)[k].draws); }
    }
    if (!mains.empty()) {   // vrhook_st5: which camera (head pose, eye) and projection the frame being submitted has
        std::vector<VrSubView>& sv = g_subViews; sv.clear();
        for (FrameEntry* e : mains) {
            VrSubView v = {}; v.id = e->id; v.proj = e->proj; v.xs = e->vb.xs; v.ys = e->vb.ys;
            for (int k = 0; k < 4; ++k) v.tan[k] = eTan[k];
            for (int k = 0; k < 3; ++k) { v.fwd[k] = e->vb.fwd[k]; v.pos[k] = e->vb.vpos[k]; }
            sv.push_back(v);
        }
        VrNoteSubmitted(sv.data(), (int)sv.size());
    }
    return nB2;
}

// ================================================================ F10: memory scan
enum { SCAN_IDLE, SCAN_ARMED, SCAN_COLLECT, SCAN_RUNNING };
static std::atomic<int> g_scanState{SCAN_IDLE};
static uint32_t g_scanCollectFrames = 0;
struct PrevAnchor { uintptr_t addr; int kind; };
static std::vector<PrevAnchor>* g_prevAnchors = new std::vector<PrevAnchor>();
static ViewBlock g_prevScanCam = {}; static bool g_havePrevScan = false;
static DWORD WINAPI ScanThread(void* p);

// best cluster of the last F10 scan: the candidate camera object for F12/F8/F7/F5
// Fixed layout of FH2's camera object (verified on the game: camscan-20261219-014428/-014543/-015959 and the F8
// writers, which address it as [rcx+0x110] etc.). Offsets are relative to the anchor = float position = base + 0x110.
static const int kOffRight = -48, kOffUp = -32, kOffFwd = -16, kOffPosD = 32, kOffNear = 80, kOffFar = 84, kOffAspect = 128, kOffFov = 132;
static const int kBaseToAnchor = 0x110;
struct ObjHit { int kind; int off; };
struct CamObject { bool valid = false; uintptr_t anchor = 0; std::vector<ObjHit> hits; double fov = 0, aspect = 0; };
static CamObject g_obj;
static std::vector<uintptr_t>* g_extOrient = new std::vector<uintptr_t>();   // forward rows of orientation copies OUTSIDE the object (F8b)
bool CamGetExtOrient(std::vector<uintptr_t>& out) { SrwS lk(&g_camLock); out = *g_extOrient; return !out.empty(); }
bool CamGetObject(uintptr_t* posAddr, uintptr_t* posDAddr, uintptr_t* fovAddr) {
    SrwS lk(&g_camLock);
    if (!g_obj.valid) return false;
    *posAddr = g_obj.anchor; *posDAddr = g_obj.anchor + kOffPosD; *fovAddr = g_obj.anchor + kOffFov;
    return true;
}
bool CamAdoptObject(uintptr_t anchor) {   // vrhook_st4: the object found through the game's own call (no scan). true if it changed
    if (!anchor) return false;
    SrwX lk(&g_camLock);
    if (g_obj.valid && g_obj.anchor == anchor) return false;
    CamObject o; o.valid = true; o.anchor = anchor;
    float f = 0; if (SafeRead(&f, (void*)(anchor + kOffFov), 4)) o.fov = f; if (SafeRead(&f, (void*)(anchor + kOffAspect), 4)) o.aspect = f;
    g_obj = o;
    return true;
}
bool CamGetAnchor(uintptr_t* anchor) {
    SrwS lk(&g_camLock);
    if (!g_obj.valid) return false;
    *anchor = g_obj.anchor;
    return true;
}

// Checks the camera-object layout at the FIXED offsets around a candidate anchor (never by searching for rows).
// refFov/refAspect (optional) must match the fov/aspect fields; nearPos (optional) must be within 5 m of the position;
// checkDouble compares the double position (+32) with the float one (+0) within 1 m.
static bool CheckLayoutAt(uintptr_t anchor, const double* refFov, const double* refAspect, const double* nearPos, bool checkDouble,
                          std::string& why, double rightOut[3] = nullptr) {
    float rows[3][3], p[3], fov = 0, aspect = 0, nz = 0, fz = 0; double pd[3];
    if (!SafeRead(rows[0], (void*)(anchor + kOffRight), 12) || !SafeRead(rows[1], (void*)(anchor + kOffUp), 12) ||
        !SafeRead(rows[2], (void*)(anchor + kOffFwd), 12) || !SafeRead(p, (void*)anchor, 12) || !SafeRead(&fov, (void*)(anchor + kOffFov), 4) ||
        !SafeRead(&aspect, (void*)(anchor + kOffAspect), 4) || !SafeRead(&nz, (void*)(anchor + kOffNear), 4) ||
        !SafeRead(&fz, (void*)(anchor + kOffFar), 4)) { why = "unreadable"; return false; }
    for (int i = 0; i < 3; ++i) for (int k = 0; k < 3; ++k) if (!std::isfinite(rows[i][k])) { why = "non-finite rows"; return false; }
    for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) {
        double d = rows[i][0] * rows[j][0] + rows[i][1] * rows[j][1] + rows[i][2] * rows[j][2];
        if (!Near(d, i == j ? 1 : 0, 0.02)) {
            why = Fmt("rows at -48/-32/-16 not orthonormal (row%d.row%d = %.4f; right (%.4f %.4f %.4f) up (%.4f %.4f %.4f) fwd (%.4f %.4f %.4f))", i, j, d,
                      rows[0][0], rows[0][1], rows[0][2], rows[1][0], rows[1][1], rows[1][2], rows[2][0], rows[2][1], rows[2][2]);
            return false;
        }
    }
    double det = rows[0][0] * (rows[1][1] * rows[2][2] - rows[1][2] * rows[2][1]) - rows[0][1] * (rows[1][0] * rows[2][2] - rows[1][2] * rows[2][0]) +
                 rows[0][2] * (rows[1][0] * rows[2][1] - rows[1][1] * rows[2][0]);
    if (std::fabs(std::fabs(det) - 1) > 0.05) { why = Fmt("rows determinant %.3f", det); return false; }
    if (!(fov >= 5 && fov <= 170)) { why = Fmt("fov field (+132) = %g out of 5..170", fov); return false; }
    if (!(aspect > 0.2f && aspect < 10.f)) { why = Fmt("aspect field (+128) = %g implausible", aspect); return false; }
    if (!(nz > 0 && fz > nz)) { why = Fmt("near/far fields (+80/+84) = %g/%g implausible", nz, fz); return false; }
    if (refFov && !Near(fov, *refFov, 0.5)) { why = Fmt("fov field %.3f != rendered %.3f", fov, *refFov); return false; }
    if (refAspect && !Near(aspect, *refAspect, 2e-3 * *refAspect)) { why = Fmt("aspect field %.5f != rendered %.5f", aspect, *refAspect); return false; }
    if (nearPos) {
        double d = std::sqrt((p[0] - nearPos[0]) * (p[0] - nearPos[0]) + (p[1] - nearPos[1]) * (p[1] - nearPos[1]) + (p[2] - nearPos[2]) * (p[2] - nearPos[2]));
        if (!(d <= 5.0)) { why = Fmt("position is %.2f m from the rendered camera", d); return false; }
    }
    if (checkDouble) {
        if (!SafeRead(pd, (void*)(anchor + kOffPosD), 24)) { why = "double position unreadable"; return false; }
        for (int k = 0; k < 3; ++k) if (!(std::fabs(pd[k] - p[k]) <= 1.0)) { why = Fmt("double position (+32) differs from float position by %.3f on axis %d", pd[k] - p[k], k); return false; }
    }
    if (rightOut) for (int k = 0; k < 3; ++k) rightOut[k] = rows[0][k];
    why = "ok";
    return true;
}

// hex + float dump of [a-before, a+after) into the trace log
static void LogHexAround(uintptr_t a, int before, int after, const char* title) {
    std::string s = Fmt("%s: %d bytes around %p (offsets relative to it; 4 floats per line)\n", title, before + after, (void*)a);
    for (int o = -before; o < after; o += 16) {
        uint8_t b[16];
        if (!SafeRead(b, (void*)(a + o), 16)) { s += Fmt("      %+5d  (unreadable)\n", o); continue; }
        std::string hx; for (int i = 0; i < 16; ++i) hx += Fmt("%02x ", b[i]);
        float f[4]; memcpy(f, b, 16);
        s += Fmt("      %+5d  %s | %12.5g %12.5g %12.5g %12.5g\n", o, hx.c_str(), f[0], f[1], f[2], f[3]);
    }
    LogBlock(s);
}

void CamTriggerScan(const char* why) {
    if (g_quiet) return;   // packaged mod: no memory scans
    if (g_light) { Logf("camera scan (%s) ignored: light mode", why); return; }
    int exp = SCAN_IDLE;
    if (!g_scanState.compare_exchange_strong(exp, SCAN_ARMED)) { Logf("camera scan (%s) ignored: a scan is in progress", why); return; }
    g_trackBinds = true;
    Logf("camera scan armed by %s: collecting main-view constant blocks for 3 Present windows", why);
}

void CamCycleShift(const char* why) {
    if (g_light) { Logf("eye-shift (%s) ignored: light mode", why); return; }
    if (g_shiftMode.load() == 0 && (GamePoseOn() || GameF3On())) { Logf("eye-shift (%s) refused: F5 or F3 is on and would be applied twice; press F4 first", why); return; }
    SrwX lk(&g_camLock);
    int prev = g_shiftMode.load();
    int m = (prev + 1) % 3;
    g_shiftOnAt = NowSec();
    if (prev != 0) RestoreAll(m == 0 ? "switched off" : "changing direction");   // never stack shifts
    g_shiftMode = m;
    g_shiftFrames = 0; g_recentCounts.clear();
    if (m != 0) {
        g_trackBinds = true;
        if (prev == 0) g_haveMain = false;   // first frame after enabling only learns the main projection
    } else if (g_scanState.load() == SCAN_IDLE && !g_f12Mode.load() && !GameHooksActive() && !g_eyeOn.load()) {
        g_trackBinds = false;
    }
    Logf("eye-shift mode -> %s (by %s). The first frame after enabling only learns the main projection.", m == 0 ? "OFF" : m == 1 ? "+0.5 m (right)" : "-0.5 m (left)", why);
}

static void F12Frame(const ViewBlock* b2, uint32_t frame);   // F12 write test (below)
static void F12AfterScan(bool found);                        // resumes F12 after an automatic re-find (below)
// main view of the window so far (g_camLock held): with a camera object, the b2 projection that matches the OBJECT (its fov,
// aspect and position), else the b2 projection bound most often
static const FrameEntry* SelectMainLocked(uint32_t* bindsOut, size_t* nProjOut, std::string* missingOut) {
    // main projection = the b2 projection bound most often this frame
    std::map<std::pair<long long, long long>, std::pair<uint32_t, const FrameEntry*>> byProj;
    for (auto& e : *g_frameVas) if (e.second.kind == KIND_B2) {
        auto key = std::make_pair((long long)std::llround(e.second.vb.xs * 1e5), (long long)std::llround(e.second.vb.ys * 1e5));
        auto& slot = byProj[key]; slot.first += e.second.binds; if (!slot.second) slot.second = &e.second;
    }
    const FrameEntry* best = nullptr; uint32_t bestBinds = 0;
    std::string missing;
    // Phase 7: with a camera object, the main view is the b2 projection that matches the OBJECT (its fov, aspect and
    // position), not simply the most-bound one (the 90-deg probe was picked when the main copies were rejected).
    float of = 0, oa = 0; double op[3] = {};
    bool useObj = g_obj.valid && SafeRead(&of, (void*)(g_obj.anchor + kOffFov), 4) && SafeRead(&oa, (void*)(g_obj.anchor + kOffAspect), 4) &&
                  SafeRead(op, (void*)(g_obj.anchor + kOffPosD), 24) && of > 5 && of < 170 && oa > 0.2f;
    if (useObj) {
        std::map<std::pair<long long, long long>, std::pair<uint32_t, const FrameEntry*>> objProj;
        for (auto& e : *g_frameVas) if (e.second.kind == KIND_B2) {
            const ViewBlock& v = e.second.vb;
            double d = std::sqrt((v.pos[0] - op[0]) * (v.pos[0] - op[0]) + (v.pos[1] - op[1]) * (v.pos[1] - op[1]) + (v.pos[2] - op[2]) * (v.pos[2] - op[2]));
            if (!Near(v.fov, of, 0.05) || !Near(v.aspect, oa, 2e-3 * oa) || d > 3.0) continue;
            auto key = std::make_pair((long long)std::llround(v.xs * 1e5), (long long)std::llround(v.ys * 1e5));
            auto& slot = objProj[key]; slot.first += e.second.binds; if (!slot.second) slot.second = &e.second;
        }
        for (auto& p : objProj) if (p.second.first > bestBinds) { bestBinds = p.second.first; best = p.second.second; }
        if (!best) {
            std::vector<std::pair<uint32_t, std::string>> rj; for (auto& r : g_fs.rejects) rj.push_back({r.second, r.first});
            std::sort(rj.rbegin(), rj.rend());
            missing = Fmt("no valid b2 block with fov %.2f, aspect %.4f within 3 m of the object; %u b2 rejects:", of, oa, g_fs.b2Reject);
            for (size_t i = 0; i < rj.size() && i < 3; ++i) missing += Fmt(" [%s]=%u", rj[i].second.c_str(), rj[i].first);
        }
    } else
        for (auto& p : byProj) if (p.second.first > bestBinds) { bestBinds = p.second.first; best = p.second.second; }
    if (bindsOut) *bindsOut = bestBinds;
    if (nProjOut) *nProjOut = byProj.size();
    if (missingOut) *missingOut = missing;
    return best;
}
bool CamPeekMainView(double fwd[3], double right[3], double pos[3], double* xs, double* ys) {
    if (!g_trackBinds.load()) return false;
    SrwX lk(&g_camLock);
    const FrameEntry* b = SelectMainLocked(nullptr, nullptr, nullptr);
    if (!b) return false;
    for (int k = 0; k < 3; ++k) { fwd[k] = b->vb.fwd[k]; right[k] = b->vb.right[k]; pos[k] = b->vb.pos[k]; }
    *xs = b->vb.xs; *ys = b->vb.ys;
    return true;
}
void CamOnPresent(uint32_t frame) {
    if (!g_trackBinds.load()) return;
    SrwX lk(&g_camLock);
    uint32_t bestBinds = 0; size_t nProj = 0; std::string missing;
    const FrameEntry* best = SelectMainLocked(&bestBinds, &nProj, &missing);
    if (best) {
        if (!g_haveMain || !IsMainProj(best->vb))
            Logf("main view projection: fov %.3f aspect %.5f near %.4g far %.6g %s (%u binds this frame; %zu distinct b2 projections)",
                 best->vb.fov, best->vb.aspect, best->vb.nearZ, best->vb.farZ, best->vb.reversed ? "reversed-Z" : "standard-Z", bestBinds, nProj);
        g_main = {best->vb.xs, best->vb.ys}; g_haveMain = true;
        g_lastMain = best->vb; g_haveLastMain = true;
    }
    if (best) VrNoteMainView(frame, best->vb.fwd, best->vb.right, best->vb.pos, best->vb.xs, best->vb.ys);   // Phase 9: frame tag
    else VrNoteMainView(frame, nullptr, nullptr, nullptr, 0, 0);
    // F11 statistics
    if (g_shiftMode.load()) {
        ++g_shiftFrames;
        uint32_t cnt = g_fs.b2Main + g_fs.b2MainAlready;
        bool incomplete = false;
        if (g_recentCounts.size() >= 5) {
            std::vector<uint32_t> s = g_recentCounts; std::sort(s.begin(), s.end());
            uint32_t med = s[s.size() / 2];
            incomplete = cnt < (med + 1) / 2;
        }
        g_recentCounts.push_back(cnt); if (g_recentCounts.size() > 30) g_recentCounts.erase(g_recentCounts.begin());
        if (g_shiftFrames <= 10 || g_shiftFrames % 60 == 0 || incomplete) {
            std::string rj; for (auto& r : g_fs.rejects) rj += Fmt(" [%s]=%u", r.first.c_str(), r.second);
            Logf("eye-shift %+.1f m frame %u: main b2 copies patched %u (already ours %u), other-projection b2 skipped %u, layout rejects %u%s, "
                 "b3 camera pos patched %u (already %u, not-main %u), write failures %u%s",
                 ShiftMeters(), frame, g_fs.b2Main, g_fs.b2MainAlready, g_fs.b2Other, g_fs.b2Reject, rj.c_str(), g_fs.b3, g_fs.b3Already, g_fs.b3Far,
                 g_fs.writeFail, incomplete ? "  ** INCOMPLETE: fewer main copies than the recent median **" : "");
        }
    }
    // F10 collection
    int ss = g_scanState.load();
    if (ss == SCAN_ARMED) { g_scanState = SCAN_COLLECT; g_scanCollectFrames = 0; }
    else if (ss == SCAN_COLLECT && ++g_scanCollectFrames >= 3) {
        if (best) {
            ViewBlock* v = new ViewBlock(best->vb);
            g_scanState = SCAN_RUNNING;
            HANDLE t = CreateThread(nullptr, 0, ScanThread, v, 0, nullptr);
            if (t) CloseHandle(t); else { delete v; g_scanState = SCAN_IDLE; }
        } else {
            Logf("camera scan: no main-view b2 block found in 3 windows; scan not started");
            g_scanState = SCAN_IDLE;
        }
        if (!g_shiftMode.load() && !g_f12Mode.load() && !GameHooksActive() && !g_eyeOn.load()) g_trackBinds = false;
    }
    if (g_f12Mode.load()) F12Frame(best ? &best->vb : nullptr, frame);
    if (g_eyeOn.load() || g_b3Follow.load()) {
        uint32_t fr = g_eyeOn.load() ? ++g_eyeFrames : ++g_b3Frames;
        if (fr == 30 || fr == 90 || (fr > 90 && fr % 300 == 0)) {
            int ei = g_eyeBlk.eye == 2 ? 1 : 0;
            std::string eyeTxt = g_eyeOn.load() ? Fmt(", eye %u, offset %.3f %.3f %.3f, tangents L%.3f R%.3f U%.3f D%.3f -> b2 fov %.3f, x-offset term %.4f", g_eyeBlk.eye,
                                                      g_eyeBlk.eyeOffset[ei][0], g_eyeBlk.eyeOffset[ei][1], g_eyeBlk.eyeOffset[ei][2], g_eyeBlk.fovTan[ei][0], g_eyeBlk.fovTan[ei][1],
                                                      g_eyeBlk.fovTan[ei][2], g_eyeBlk.fovTan[ei][3], g_es.fov, g_es.xo) : std::string();
            Logf("%s, %u frames: main b2 copies rewritten %u (already ours %u, failed %u)%s%s; b3 camera positions: already at the eye %u, patched %u, not main %u%s",
                 g_eyeOn.load() ? "eye rewrite" : "b3 follow", fr, g_es.b2, g_es.b2Already, g_es.b2Fail, g_eyeFailN ? Fmt(" [failed in total %llu, last reason: %s]", (unsigned long long)g_eyeFailN, g_eyeFailWhy.c_str()).c_str() : "", eyeTxt.c_str(), g_es.b3Self, g_es.b3Patched, g_es.b3Far,
                 (g_eyeOn.load() && !g_eyeHave) ? "  ** no eye data in the pose block (VRPOSE_EYE_VALID not set) **" : "");
        }
        g_es = EyeStats();
    }
    if (g_f3On.load()) {
        uint32_t md = 0; std::string rts; DrawCountsTake(rts, &md);
        g_f3Frames++; g_f3DrawSum += md; g_f3DrawFrames++; g_f3Rts = rts;
        if (g_f3s.patched + g_f3s.already + g_f3s.alreadyOrig > 0 && Near(g_f3s.afterFov, g_f3Orig, 0.05)) g_f3Ok++;
        if (g_f3Frames == 30 || g_f3Frames == 90 || (g_f3Frames > 90 && g_f3Frames % 300 == 0))
            Logf("F3 b2 rewrite, %u frames: main b2 copies rewritten this frame %u (already ours %u, already at the original fov %u, failed %u), their fov after the rewrite %.3f (wanted %.3f) -> %s in %u of %u frames; "
                 "main-pass draws per frame (avg over %u frames) %.1f; top render targets this frame: %s",
                 g_f3Frames, g_f3s.patched, g_f3s.already, g_f3s.alreadyOrig, g_f3s.failed, g_f3s.afterFov, g_f3Orig, g_f3Ok * 2 >= g_f3Frames ? "picture kept at the original fov (FOLLOWED)" : "NOT kept",
                 g_f3Ok, g_f3Frames, g_f3DrawFrames, g_f3DrawFrames ? g_f3DrawSum / g_f3DrawFrames : 0.0, rts.c_str());
        g_f3s = F3Stats();
    }
    if (GameHooksActive()) {   // F7/F5: per-frame object validation (fixed offsets) and render-follow check
        MainView mv{};
        if (best) { mv.fov = best->vb.fov; mv.aspect = best->vb.aspect; for (int k = 0; k < 3; ++k) { mv.pos[k] = best->vb.pos[k]; mv.right[k] = best->vb.right[k]; mv.fwd[k] = best->vb.fwd[k]; } }
        std::string why = "no camera object";
        bool ok = g_obj.valid && CheckLayoutAt(g_obj.anchor, nullptr, nullptr, nullptr, false, why);
        GameHooksOnFrame(best ? &mv : nullptr, g_obj.valid ? g_obj.anchor : 0, ok, why.c_str(), frame, missing.empty() ? nullptr : missing.c_str());
    }
    g_frameVas->clear(); ++g_vaGen;
    EvictPatches();
    g_fs = FrameStats();
}

// ---------------------------------------------------------------- scan
enum Feat { F_POSF, F_POSD, F_FWD, F_UP, F_RIGHT, F_FOVDEG, F_FOVRAD, F_TANH, F_COT, F_XS, F_ASPECT, F_NEAR, F_FAR, F_COUNT };
static const char* kFeat[F_COUNT] = {"pos(float3)", "pos(double3)", "forward", "up", "right", "fov_deg", "fov_rad", "tan(fov/2)", "1/tan(fov/2)", "xs", "aspect", "near", "far"};
struct Targets { double pos[3], fwd[3], up[3], right[3], s[F_COUNT]; };
struct Anchor { uintptr_t addr; int kind; };
struct Hit { int kind; int off; double v[3]; };

static const double kPosTol = 1.0;
static int Mask3(const float* p, const double t[3], double tol) {
    return std::fabs(p[0] - t[0]) < tol && std::fabs(p[1] - t[1]) < tol && std::fabs(p[2] - t[2]) < tol;
}
static bool Meaningful(double a, double b, double c) { return std::fabs(a) > 1.0 || std::fabs(b) > 1.0 || std::fabs(c) > 1.0; }
static bool ScalarMatch(double v, double t) { return std::fabs(v - t) <= 2e-5 * std::max(1.0, std::fabs(t)); }

// evaluate all features in [base, base+len), offsets relative to 'anchor'
static void Features(const uint8_t* buf, size_t len, uintptr_t base, uintptr_t anchor, const Targets& T, std::vector<Hit>& out) {
    for (size_t o = 0; o + 12 <= len; o += 4) {
        const float* f = (const float*)(buf + o);
        int off = (int)((base + o) - anchor);
        if (Mask3(f, T.pos, kPosTol) && Meaningful(f[0], f[1], f[2])) out.push_back({F_POSF, off, {f[0], f[1], f[2]}});
        if (Mask3(f, T.fwd, 0.03)) out.push_back({F_FWD, off, {f[0], f[1], f[2]}});
        if (Mask3(f, T.up, 0.03)) out.push_back({F_UP, off, {f[0], f[1], f[2]}});
        if (Mask3(f, T.right, 0.03)) out.push_back({F_RIGHT, off, {f[0], f[1], f[2]}});
        for (int k = F_FOVDEG; k < F_COUNT; ++k) if (ScalarMatch(f[0], T.s[k])) out.push_back({k, off, {f[0], 0, 0}});
        if (((base + o) & 7) == 0 && o + 24 <= len) {
            const double* d = (const double*)(buf + o);
            if (std::fabs(d[0] - T.pos[0]) < kPosTol && std::fabs(d[1] - T.pos[1]) < kPosTol && std::fabs(d[2] - T.pos[2]) < kPosTol && Meaningful(d[0], d[1], d[2]))
                out.push_back({F_POSD, off, {d[0], d[1], d[2]}});
        }
    }
}

// raw region scan for anchors (guarded per chunk)
static size_t ScanChunk(const uint8_t* p, size_t n, uintptr_t base, const Targets& T, std::vector<Anchor>& out, size_t cap) {
    __try {
        const float* f = (const float*)p;
        size_t cnt = n / 4;
        const float px = (float)T.pos[0], tol = (float)kPosTol;
        const float lo = 0.3f, hi = 2.7f;
        for (size_t i = 0; i + 2 < cnt; ++i) {
            float v = f[i];
            if (std::fabs(v - px) < tol) {
                if (std::fabs(f[i + 1] - (float)T.pos[1]) < tol && std::fabs(f[i + 2] - (float)T.pos[2]) < tol && Meaningful(v, f[i + 1], f[i + 2]) && out.size() < cap)
                    out.push_back({base + i * 4, F_POSF});
            } else if (v > lo && v < hi) {
                for (int k = F_FOVRAD; k <= F_ASPECT; ++k)
                    if (std::fabs(v - T.s[k]) <= 2e-5 * T.s[k] && out.size() < cap) { out.push_back({base + i * 4, k}); break; }
            } else if (std::fabs(v - T.s[F_FAR]) <= 2e-5 * T.s[F_FAR] && out.size() < cap) out.push_back({base + i * 4, F_FAR});
            if ((i & 1) == 0 && ((base + i * 4) & 7) == 0 && i + 5 < cnt) {
                double d0; memcpy(&d0, f + i, 8);
                if (std::fabs(d0 - T.pos[0]) < kPosTol) {
                    double d1, d2; memcpy(&d1, f + i + 2, 8); memcpy(&d2, f + i + 4, 8);
                    if (std::fabs(d1 - T.pos[1]) < kPosTol && std::fabs(d2 - T.pos[2]) < kPosTol && Meaningful(d0, d1, d2) && out.size() < cap) out.push_back({base + i * 4, F_POSD});
                }
            }
        }
        return n;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}

static std::string RegionStr(uintptr_t a) {
    MEMORY_BASIC_INFORMATION mi = {};
    if (!VirtualQuery((void*)a, &mi, sizeof(mi))) return "?";
    const char* type = mi.Type == MEM_IMAGE ? "IMAGE" : mi.Type == MEM_MAPPED ? "MAPPED" : mi.Type == MEM_PRIVATE ? "PRIVATE" : "?";
    std::string s = Fmt("%s region base=%p size=%zu KB alloc_base=%p protect=0x%lx", type, mi.BaseAddress, (size_t)(mi.RegionSize >> 10), mi.AllocationBase, mi.Protect);
    if (mi.Type == MEM_IMAGE) s += " module " + ModuleOf((void*)a);
    else s += Fmt(" (+0x%llx from allocation base)", (unsigned long long)(a - (uintptr_t)mi.AllocationBase));
    return s;
}

static DWORD WINAPI ScanThread(void* param) {
    ViewBlock vb = *(ViewBlock*)param; delete (ViewBlock*)param;
    Guard([&] {
        double t0 = NowSec();
        Targets T = {};
        for (int k = 0; k < 3; ++k) { T.pos[k] = vb.pos[k]; T.fwd[k] = vb.fwd[k]; T.up[k] = vb.up[k]; T.right[k] = vb.right[k]; }
        T.s[F_FOVDEG] = vb.fov; T.s[F_FOVRAD] = vb.fov / 57.29577951308232; T.s[F_TANH] = 1 / vb.ys; T.s[F_COT] = vb.ys;
        T.s[F_XS] = vb.xs; T.s[F_ASPECT] = vb.aspect; T.s[F_NEAR] = vb.nearZ; T.s[F_FAR] = vb.farZ;
        // re-read the previous scan's position addresses immediately (the camera may move while this scan runs)
        std::string prevSection;
        std::vector<uintptr_t> prevAddrs;
        if (g_havePrevScan) {
            prevSection = "## addresses from the previous F10 scan, re-read at the start of this scan\n";
            for (auto& pa : *g_prevAnchors) {
                float f[3]; double d[3]; bool ok; double v[3];
                if (pa.kind == F_POSD) { ok = SafeRead(d, (void*)pa.addr, 24); v[0] = d[0]; v[1] = d[1]; v[2] = d[2]; }
                else { ok = SafeRead(f, (void*)pa.addr, 12); v[0] = f[0]; v[1] = f[1]; v[2] = f[2]; }
                double dn = ok ? std::sqrt((v[0] - vb.pos[0]) * (v[0] - vb.pos[0]) + (v[1] - vb.pos[1]) * (v[1] - vb.pos[1]) + (v[2] - vb.pos[2]) * (v[2] - vb.pos[2])) : -1;
                double dp = ok ? std::sqrt((v[0] - g_prevScanCam.pos[0]) * (v[0] - g_prevScanCam.pos[0]) + (v[1] - g_prevScanCam.pos[1]) * (v[1] - g_prevScanCam.pos[1]) + (v[2] - g_prevScanCam.pos[2]) * (v[2] - g_prevScanCam.pos[2])) : -1;
                prevSection += Fmt("  %p %-12s now (%.3f, %.3f, %.3f): %.3f m from the new reference camera, %.3f m from the previous one -> %s%%s\n", (void*)pa.addr, kFeat[pa.kind],
                         v[0], v[1], v[2], dn, dp, !ok ? "unreadable" : dn < kPosTol ? "TRACKS THE CAMERA (stable address)" : dp < 0.01 ? "stale copy" : "other");
                prevAddrs.push_back(pa.addr);
            }
        }
        std::vector<std::pair<uintptr_t, size_t>> skip;
        CapMappedRanges(skip);
        if (g_arena) skip.push_back({(uintptr_t)g_arena, kArena});
        {   // vrhook's own image (holds copies of the reference camera) and this thread's stack
            HMODULE me = nullptr;
            if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)&ScanThread, &me) && me) {
                auto nt = (const IMAGE_NT_HEADERS*)((const uint8_t*)me + ((const IMAGE_DOS_HEADER*)me)->e_lfanew);
                skip.push_back({(uintptr_t)me, (size_t)nt->OptionalHeader.SizeOfImage});
            }
            ULONG_PTR lo = 0, hi = 0; GetCurrentThreadStackLimits(&lo, &hi);
            skip.push_back({(uintptr_t)lo, (size_t)(hi - lo)});
        }
        std::vector<Anchor> anchors;
        uint64_t scanned = 0, skippedUpload = 0, skippedProt = 0, faults = 0; size_t regions = 0;
        SYSTEM_INFO si; GetSystemInfo(&si);
        uintptr_t a = (uintptr_t)si.lpMinimumApplicationAddress, end = (uintptr_t)si.lpMaximumApplicationAddress;
        const size_t kCap = 400000; const double kBudget = 25.0;
        bool budgetHit = false;
        while (a < end) {
            MEMORY_BASIC_INFORMATION mi;
            if (!VirtualQuery((void*)a, &mi, sizeof(mi))) break;
            uintptr_t rb = (uintptr_t)mi.BaseAddress; size_t rs = mi.RegionSize;
            a = rb + rs;
            if (mi.State != MEM_COMMIT) continue;
            DWORD pr = mi.Protect & 0xff;
            bool readable = pr == PAGE_READONLY || pr == PAGE_READWRITE || pr == PAGE_WRITECOPY || pr == PAGE_EXECUTE_READ || pr == PAGE_EXECUTE_READWRITE || pr == PAGE_EXECUTE_WRITECOPY;
            if (!readable || (mi.Protect & (PAGE_GUARD | PAGE_NOCACHE | PAGE_WRITECOMBINE))) { skippedProt += rs; continue; }
            bool isUpload = false;
            for (auto& r : skip) if (r.first < rb + rs && rb < r.first + r.second) { isUpload = true; break; }
            if (isUpload) { skippedUpload += rs; continue; }   // (also covers vrhook's image, stack and patch arena)
            ++regions;
            for (size_t o = 0; o < rs; o += (1u << 20)) {
                size_t n = std::min<size_t>(1u << 20, rs - o);
                size_t got = ScanChunk((const uint8_t*)(rb + o), n, rb + o, T, anchors, kCap);
                if (!got) faults++;
                scanned += n;
            }
            if (NowSec() - t0 > kBudget) { budgetHit = true; break; }
        }
        double tScan = NowSec() - t0;
        // cluster anchors (within 512 bytes) and score by distinct features in the window
        std::sort(anchors.begin(), anchors.end(), [](const Anchor& x, const Anchor& y) { return x.addr < y.addr; });
        struct Cluster { uintptr_t lo, hi, anchor; int score; std::vector<Hit> hits; bool hasPos; };
        std::vector<Cluster> cl;
        for (size_t i = 0; i < anchors.size();) {
            size_t j = i; uintptr_t hi = anchors[i].addr;
            while (j + 1 < anchors.size() && anchors[j + 1].addr - hi <= 512) { ++j; hi = anchors[j].addr; }
            uintptr_t anchor = anchors[i].addr;
            for (size_t k = i; k <= j; ++k) if (anchors[k].kind == F_POSF || anchors[k].kind == F_POSD) { anchor = anchors[k].addr; break; }
            Cluster c{anchors[i].addr, hi, anchor, 0, {}, false};
            uintptr_t wlo = c.lo >= 512 ? c.lo - 512 : 0, whi = c.hi + 524;
            std::vector<uint8_t> w(whi - wlo);
            if (SafeRead(w.data(), (void*)wlo, w.size())) Features(w.data(), w.size(), wlo, anchor, T, c.hits);
            bool seen[F_COUNT] = {};
            for (auto& h : c.hits) seen[h.kind] = true;
            for (int k = 0; k < F_COUNT; ++k) c.score += seen[k];
            c.hasPos = seen[F_POSF] || seen[F_POSD];
            if (c.score >= 2) cl.push_back(std::move(c));
            i = j + 1;
        }
        std::sort(cl.begin(), cl.end(), [](const Cluster& x, const Cluster& y) { return x.score != y.score ? x.score > y.score : x.hasPos > y.hasPos; });
        if (cl.size() > 40) cl.resize(40);
        // choose the camera object: the best-ranked cluster that has a float position whose FIXED-offset layout matches
        // (rows at -48/-32/-16 orthonormal, fov/aspect/near/far at +132/+128/+80/+84 equal to the rendered ones,
        // double position at +32). The anchor is that float position; the object base is anchor - 0x110.
        std::vector<std::string> layoutNote(cl.size());
        std::string legacyNote;
        CamObject chosenObj;
        {
            CamObject o;
            for (size_t ci = 0; ci < cl.size(); ++ci) {   // every cluster gets a layout note; the first PASS is chosen
                for (auto& h : cl[ci].hits) {
                    if (h.kind != F_POSF) continue;
                    uintptr_t ca = cl[ci].anchor + h.off;
                    std::string why;
                    double refFov = vb.fov, refAsp = vb.aspect;
                    bool ok = CheckLayoutAt(ca, &refFov, &refAsp, vb.pos, true, why);
                    layoutNote[ci] += Fmt("     layout at fixed offsets around pos %+d (%p): %s\n", h.off, (void*)ca, ok ? "PASS" : ("fail: " + why).c_str());
                    if (ok && !o.valid) {
                        o.valid = true; o.anchor = ca; o.fov = vb.fov; o.aspect = vb.aspect;
                        for (auto& hh : cl[ci].hits) o.hits.push_back({hh.kind, (int)(cl[ci].anchor + hh.off - ca)});
                        // diagnostic: what the OLD F12 row choice (last right/up/forward hit before the anchor) would have read
                        int oR = INT_MIN, oU = INT_MIN, oF = INT_MIN;
                        for (auto& x : o.hits) {
                            if (x.off < 0 && x.kind == F_RIGHT && x.off > oR) oR = x.off;
                            if (x.off < 0 && x.kind == F_UP && x.off > oU) oU = x.off;
                            if (x.off < 0 && x.kind == F_FWD && x.off > oF) oF = x.off;
                        }
                        if (oR != INT_MIN && oU != INT_MIN && oF != INT_MIN) {
                            float rows[3][3]; bool orth = SafeRead(rows[0], (void*)(ca + oR), 12) && SafeRead(rows[1], (void*)(ca + oU), 12) && SafeRead(rows[2], (void*)(ca + oF), 12);
                            double worst = 0;
                            for (int i = 0; orth && i < 3; ++i) for (int j = 0; j < 3; ++j) {
                                double d = rows[i][0] * rows[j][0] + rows[i][1] * rows[j][1] + rows[i][2] * rows[j][2];
                                worst = std::max(worst, std::fabs(d - (i == j ? 1 : 0)));
                            }
                            legacyNote = Fmt("legacy F12 row choice (last hit of each kind before the anchor): right@%d up@%d forward@%d -> %s (worst dot-product error %.4f); "
                                             "fixed offsets -48/-32/-16 -> orthonormal", oR, oU, oF, worst <= 0.02 ? "orthonormal" : "NOT orthonormal (this is the old F12 failure)", worst);
                        } else legacyNote = "legacy F12 row choice: not all of right/up/forward found before the anchor (old F12 would have refused)";
                    }
                }
            }
            chosenObj = o;
            std::vector<uintptr_t> ext;   // first forward row of each other cluster, best clusters first (max 3)
            for (auto& c : cl) {
                if (ext.size() >= 3) break;
                if (o.valid && o.anchor + 600 >= c.lo && o.anchor <= c.hi + 600) continue;
                for (auto& h : c.hits) if (h.kind == F_FWD) { ext.push_back(c.anchor + h.off); break; }
            }
            SrwX lk(&g_camLock);
            g_obj = o;
            *g_extOrient = ext;
            if (o.valid) {
                Logf("camera scan: camera object anchor (float position) %p, base %p (%s); fixed-offset layout PASS", (void*)o.anchor, (void*)(o.anchor - kBaseToAnchor), RegionStr(o.anchor).c_str());
                Logf("camera scan: %s", legacyNote.c_str());
            } else Logf("camera scan: no cluster has the camera-object layout at the fixed offsets; F12/F8/F7/F5 have no object until the next scan");
            F12AfterScan(o.valid);
        }
        // sample the position features of the top clusters ~30 times (one per ~16 ms) to see what is rewritten
        struct Sample { uintptr_t addr; int kind; float first[3]; int changes; float last[3]; double lastD[3]; };
        std::vector<Sample> smp;
        for (auto& c : cl) for (auto& h : c.hits) if ((h.kind == F_POSF || h.kind == F_POSD || h.kind == F_FWD) && smp.size() < 120) {
            Sample s{}; s.addr = c.anchor + h.off; s.kind = h.kind; smp.push_back(s);
        }
        auto readS = [](Sample& s, float out[3], double outD[3]) -> bool {
            if (s.kind == F_POSD) return SafeRead(outD, (void*)s.addr, 24);
            return SafeRead(out, (void*)s.addr, 12);
        };
        std::vector<std::vector<double>> prevVal(smp.size(), std::vector<double>(3, NAN));
        for (int it = 0; it < 30; ++it) {
            for (size_t k = 0; k < smp.size(); ++k) {
                float f[3] = {}; double d[3] = {};
                if (!readS(smp[k], f, d)) continue;
                double v[3] = {smp[k].kind == F_POSD ? d[0] : f[0], smp[k].kind == F_POSD ? d[1] : f[1], smp[k].kind == F_POSD ? d[2] : f[2]};
                if (it > 0 && (v[0] != prevVal[k][0] || v[1] != prevVal[k][1] || v[2] != prevVal[k][2])) smp[k].changes++;
                for (int q = 0; q < 3; ++q) prevVal[k][q] = v[q];
            }
            Sleep(16);
        }
        // write report
        SYSTEMTIME st; GetLocalTime(&st);
        wchar_t name[96]; swprintf_s(name, L"\\camscan-%04u%02u%02u-%02u%02u%02u.txt", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        std::string r = Fmt("# vrhook camera memory scan\nreference main-view b2 block: camera pos (%.4f, %.4f, %.4f) fwd (%.4f, %.4f, %.4f) up (%.4f, %.4f, %.4f) right (%.4f, %.4f, %.4f)\n"
                            "  fov %.4f deg (%.6f rad) aspect %.6f xs %.6f ys %.6f near %.6g far %.6g %s\n",
                            vb.pos[0], vb.pos[1], vb.pos[2], vb.fwd[0], vb.fwd[1], vb.fwd[2], vb.up[0], vb.up[1], vb.up[2], vb.right[0], vb.right[1], vb.right[2],
                            vb.fov, T.s[F_FOVRAD], vb.aspect, vb.xs, vb.ys, vb.nearZ, vb.farZ, vb.reversed ? "reversed-Z" : "standard-Z");
        r += Fmt("scanned %.1f MB in %zu readable committed regions in %.2f s%s; skipped %.1f MB of mapped upload buffers and %.1f MB of non-readable/guard/nocache/write-combine pages; chunk faults %llu; anchors %zu%s\n",
                 scanned / 1048576.0, regions, tScan, budgetHit ? " (TIME BUDGET HIT: scan incomplete)" : "", skippedUpload / 1048576.0, skippedProt / 1048576.0,
                 faults, anchors.size(), anchors.size() >= kCap ? " (anchor cap hit)" : "");
        r += "tolerances: position +-1.0 m per axis (the reference is a few frames old; press F10 while stopped), position triples with all |v|<=1 ignored, axes +-0.03, scalars 2e-5 relative.\n"
             "The scan reads memory while the game runs; addresses inside vrhook's own allocations other than its patch arena are not excluded.\n\n";
        if (!prevSection.empty()) {
            // mark previous addresses that again sit inside a reported cluster with a position feature
            std::string out; size_t pos = 0; size_t idx = 0;
            while (true) {
                size_t q = prevSection.find("%s", pos);
                if (q == std::string::npos) { out += prevSection.substr(pos); break; }
                out += prevSection.substr(pos, q - pos);
                bool inNew = false;
                if (idx < prevAddrs.size())
                    for (auto& c : cl) for (auto& h : c.hits) if ((h.kind == F_POSF || h.kind == F_POSD) && c.anchor + h.off == prevAddrs[idx]) inNew = true;
                out += inNew ? "; also a position hit in this scan's clusters" : "";
                pos = q + 2; ++idx;
            }
            r += out + "\n";
        }
        r += chosenObj.valid ? Fmt("camera object chosen by the fixed-offset layout check: anchor %p, base %p\n%s\n\n", (void*)chosenObj.anchor, (void*)(chosenObj.anchor - kBaseToAnchor), legacyNote.c_str())
                         : std::string("no cluster passed the fixed-offset camera-object layout check\n\n");
        r += Fmt("## top %zu clusters (score = number of distinct camera features within +-512 bytes)\n", cl.size());
        g_prevAnchors->clear();
        for (size_t i = 0; i < cl.size(); ++i) {
            auto& c = cl[i];
            r += Fmt("\n[%zu] score %d anchor %p  %s\n", i + 1, c.score, (void*)c.anchor, RegionStr(c.anchor).c_str());
            r += layoutNote[i];
            if (chosenObj.valid && chosenObj.anchor + 600 >= c.lo && chosenObj.anchor <= c.hi + 600) r += Fmt("     ==> CHOSEN camera object: anchor %p, base %p\n", (void*)chosenObj.anchor, (void*)(chosenObj.anchor - kBaseToAnchor));
            std::sort(c.hits.begin(), c.hits.end(), [](const Hit& x, const Hit& y) { return x.off < y.off; });
            int shown = 0;
            for (auto& h : c.hits) {
                if (shown++ > 24) { r += "     ...\n"; break; }
                if (h.kind <= F_RIGHT) r += Fmt("     %+6d %-13s (%.4f, %.4f, %.4f)\n", h.off, kFeat[h.kind], h.v[0], h.v[1], h.v[2]);
                else r += Fmt("     %+6d %-13s %.6g\n", h.off, kFeat[h.kind], h.v[0]);
            }
            for (auto& s : smp) if (s.addr >= c.anchor - 600 && s.addr <= c.anchor + 600)
                r += Fmt("     sample %p %-12s changed in %d of 29 intervals (~16 ms apart)\n", (void*)s.addr, kFeat[s.kind], s.changes);
            for (auto& h : c.hits) if ((h.kind == F_POSF || h.kind == F_POSD) && g_prevAnchors->size() < 200) g_prevAnchors->push_back({c.anchor + h.off, h.kind});
        }
        g_prevScanCam = vb; g_havePrevScan = true;
        std::wstring path = g_logsDir + name;
        HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) { DWORD w; WriteFile(h, r.data(), (DWORD)r.size(), &w, nullptr); CloseHandle(h); }
        Logf("camera scan written: %ls (%.1f MB scanned in %.2f s, %zu anchors, %zu clusters reported, total incl. 30-sample check %.2f s)",
             path.c_str(), scanned / 1048576.0, tScan, anchors.size(), cl.size(), NowSec() - t0);
    });
    g_scanState = SCAN_IDLE;
    return 0;
}

// ================================================================ F12: write test on the camera object from the last F10 scan
// Modes (each F12 press advances): OFF -> FOV 70 -> FOV 90 -> POSITION +1 m (fov restored) -> OFF.
// Stage 1 (first 30 frames of a mode) writes only the primary field (fov_deg, or the float position at the anchor);
// stage 2 also writes the derived/duplicate fields (1/tan(fov/2) and xs entries, or every position copy).
// Every frame it reads back what it wrote last frame (game overwrite counter) and compares the main-view b2 block.
enum { F12_OFF, F12_FOV70, F12_FOV90, F12_POS, F12_COUNT };
static const char* kF12Name[F12_COUNT] = {"OFF", "FOV 70", "FOV 90", "POSITION +1 m along the object's right vector"};
struct WriteSlot { uintptr_t addr; int kind; int bytes; double written[3]; double orig[3]; bool active; uint32_t overwritten; uint32_t writes; };
struct F12State {
    uint32_t frames = 0;
    std::vector<WriteSlot> slots;
    uint32_t b2Followed = 0, b2Frames = 0, derivedSelf = 0;
    double right[3] = {};
    double b2LastFov = 0, b2LastPos[3] = {};
};
static F12State g_f12;

static bool ReadSlot(const WriteSlot& w, double v[3]) {
    if (w.kind == F_POSD) { double d[3]; if (!SafeRead(d, (void*)w.addr, 24)) return false; for (int k = 0; k < 3; ++k) v[k] = d[k]; return true; }
    float f[3] = {};
    if (!SafeRead(f, (void*)w.addr, w.bytes)) return false;
    for (int k = 0; k < 3; ++k) v[k] = k * 4 < w.bytes ? f[k] : 0;
    return true;
}
static bool WriteSlotVal(WriteSlot& w, const double v[3]) {
    bool ok;
    if (w.kind == F_POSD) ok = SafeWrite((void*)w.addr, v, 24);
    else { float f[3] = {(float)v[0], (float)v[1], (float)v[2]}; ok = SafeWrite((void*)w.addr, f, w.bytes); }
    if (ok) { for (int k = 0; k < 3; ++k) w.written[k] = w.kind == F_POSD ? v[k] : (double)(float)v[k]; w.writes++; }
    return ok;
}
static bool SameVal(const WriteSlot& w, const double a[3], const double b[3]) {
    int n = w.bytes >= 12 ? 3 : 1;
    for (int k = 0; k < n; ++k) if (a[k] != b[k]) return false;
    return true;
}
// check that the object still looks like the camera object found by F10. Rows are read at the FIXED offsets
// -48/-32/-16 (the old code took "the last hit of each kind before the anchor", which picked a false 'up' at -20 on
// the real game). Up to 3 immediate re-reads absorb a torn read; F12Frame additionally tolerates 2 bad frames.
static bool ValidateObject(const ViewBlock* b2, std::string& why) {
    for (int attempt = 0; attempt < 3; ++attempt) {
        double right[3];
        if (CheckLayoutAt(g_obj.anchor, nullptr, nullptr, b2 ? b2->pos : nullptr, false, why, right)) {
            for (int k = 0; k < 3; ++k) g_f12.right[k] = right[k];
            return true;
        }
    }
    return false;
}
static int g_f12BadFrames = 0, g_f12Refinds = 0, g_f12Pending = 0;
static void F12Restore(const char* why) {
    uint32_t restored = 0, notOurs = 0;
    for (auto& w : g_f12.slots) {
        if (!w.writes) continue;
        double cur[3];
        if (!ReadSlot(w, cur)) continue;
        if (SameVal(w, cur, w.written)) {
            double back[3];
            if (w.kind == F_POSF || w.kind == F_POSD) for (int k = 0; k < 3; ++k) back[k] = cur[k] - g_f12.right[k];   // position: remove our +1 m
            else for (int k = 0; k < 3; ++k) back[k] = w.orig[k];
            WriteSlot tmp = w; WriteSlotVal(tmp, back); restored++;
        } else notOurs++;
    }
    Logf("F12 restore (%s): %u fields restored, %u had been rewritten by the game since our last write", why, restored, notOurs);
    g_f12.slots.clear();
}
static void F12AddSlots(int mode) {
    g_f12 = F12State();
    {   // the primary fields always come from the fixed layout: fov_deg at +132, float position at +0
        WriteSlot w{}; w.addr = g_obj.anchor + (mode == F12_POS ? 0 : kOffFov); w.kind = mode == F12_POS ? F_POSF : F_FOVDEG;
        w.bytes = mode == F12_POS ? 12 : 4; w.active = true;
        if (ReadSlot(w, w.orig)) g_f12.slots.push_back(w);
    }
    for (auto& h : g_obj.hits) {
        WriteSlot w{}; w.addr = g_obj.anchor + h.off; w.kind = h.kind;
        if (mode == F12_POS && (h.kind == F_POSF || h.kind == F_POSD)) { w.bytes = h.kind == F_POSD ? 24 : 12; w.active = h.off == 0; }
        else if (mode != F12_POS && h.kind == F_FOVDEG) { w.bytes = 4; w.active = true; }
        else if (mode != F12_POS && (h.kind == F_COT || h.kind == F_XS || h.kind == F_TANH)) { w.bytes = 4; w.active = false; }
        else continue;
        bool dup = false; for (auto& o : g_f12.slots) if (o.addr == w.addr) dup = true;
        if (dup) continue;
        if (!ReadSlot(w, w.orig)) continue;
        g_f12.slots.push_back(w);
    }
}
void CamCycleF12(const char* why) {
    if (g_light) { Logf("F12 (%s) ignored: light mode", why); return; }
    SrwX lk(&g_camLock);
    int prev = g_f12Mode.load();
    g_f12Refinds = 0; g_f12BadFrames = 0;
    if (g_f12Pending) {
        Logf("F12 (%s): automatic re-find of the camera object cancelled; F12 stays OFF", why);
        g_f12Pending = F12_OFF;
        return;
    }
    if (prev == F12_OFF && !g_obj.valid) { Logf("F12 (%s) ignored: no camera object yet - press F10 first (with the car stopped)", why); return; }
    if (prev != F12_OFF) F12Restore("mode change");
    int m = (prev + 1) % F12_COUNT;
    g_f12Mode = m; g_f12OnAt = NowSec();
    if (m != F12_OFF) {
        F12AddSlots(m);
        g_trackBinds = true;
        std::string fl;
        for (auto& w : g_f12.slots) fl += Fmt(" %s@%+d%s", kFeat[w.kind], (int)(w.addr - g_obj.anchor), w.active ? "(stage1)" : "(stage2)");
        Logf("F12 mode -> %s (by %s) on object %p; fields:%s", kF12Name[m], why, (void*)g_obj.anchor, fl.c_str());
    } else {
        if (!g_shiftMode.load() && g_scanState.load() == SCAN_IDLE && !GameHooksActive() && !g_eyeOn.load()) g_trackBinds = false;
        Logf("F12 mode -> OFF (by %s)", why);
    }
}
// called by the scan thread with g_camLock held, right after g_obj was replaced
static void F12AfterScan(bool found) {
    if (!g_f12Pending) return;
    int m = g_f12Pending; g_f12Pending = F12_OFF;
    if (!found) { Logf("F12: automatic re-find found no camera object; F12 stays OFF (press F10 with the car stopped, then F12)"); return; }
    F12AddSlots(m);
    g_f12Mode = m; g_f12BadFrames = 0;
    g_trackBinds = true;
    Logf("F12: re-found the camera object at %p; resuming mode %s", (void*)g_obj.anchor, kF12Name[m]);
}
static void F12Frame(const ViewBlock* b2, uint32_t frame) {
    (void)frame;
    int m = g_f12Mode.load();
    std::string why;
    if (!ValidateObject(b2, why)) {
        if (++g_f12BadFrames < 3) {   // skip writing this frame; maybe a torn read or a one-frame glitch
            Logf("F12: object %p failed validation this frame (%s); not writing, re-checking next frame (%d of 3)", (void*)g_obj.anchor, why.c_str(), g_f12BadFrames);
            return;
        }
        Logf("F12: object %p no longer matches after 3 frames x 3 reads (%s); writing stopped, nothing restored (the memory may no longer be the camera)",
             (void*)g_obj.anchor, why.c_str());
        LogHexAround(g_obj.anchor, 256, 256, "F12 mismatch dump");
        g_f12.slots.clear(); g_f12Mode = F12_OFF; g_obj.valid = false; g_f12BadFrames = 0;
        if (g_f12Refinds < 3) {
            ++g_f12Refinds; g_f12Pending = m;
            Logf("F12: re-finding the camera object: starting an F10 scan automatically (attempt %d of 3); F12 resumes in mode %s if it finds it", g_f12Refinds, kF12Name[m]);
            CamTriggerScan("F12 automatic re-find");
        } else Logf("F12: gave up after 3 automatic re-finds; press F10, then F12, to try again");
        return;
    }
    g_f12BadFrames = 0;
    uint32_t f = g_f12.frames++;
    if (f == 30) for (auto& w : g_f12.slots) w.active = true;   // stage 2: derived / duplicate fields too
    double target = m == F12_FOV70 ? 70 : m == F12_FOV90 ? 90 : 50;
    double ys = 1 / std::tan(target * 3.14159265358979 / 360);
    for (auto& w : g_f12.slots) {
        double cur[3];
        if (!ReadSlot(w, cur)) continue;
        if (w.writes && !SameVal(w, cur, w.written)) w.overwritten++;
        if (!w.active) {   // stage 1: watch whether the game recomputes the derived field by itself
            if (w.kind == F_COT && Near(cur[0], ys, 1e-4 * ys) && m != F12_POS) g_f12.derivedSelf++;
            continue;
        }
        double v[3] = {cur[0], cur[1], cur[2]};
        if (m == F12_POS) {
            if (w.writes && SameVal(w, cur, w.written)) continue;   // still ours: do not add again
            for (int k = 0; k < 3; ++k) v[k] = cur[k] + g_f12.right[k];
        } else if (w.kind == F_FOVDEG) v[0] = target;
        else if (w.kind == F_COT) v[0] = ys;
        else if (w.kind == F_TANH) v[0] = 1 / ys;
        else if (w.kind == F_XS) v[0] = ys / std::max(0.01, g_obj.aspect);
        WriteSlotVal(w, v);
    }
    // did the render follow?
    if (b2) {
        g_f12.b2Frames++;
        g_f12.b2LastFov = b2->fov;
        for (int k = 0; k < 3; ++k) g_f12.b2LastPos[k] = b2->pos[k];
        if (m != F12_POS) { if (Near(b2->fov, target, 0.05)) g_f12.b2Followed++; }
        else {
            for (auto& w : g_f12.slots) if (w.kind == F_POSF && w.addr == g_obj.anchor && w.writes) {
                double d = std::sqrt((b2->pos[0] - w.written[0]) * (b2->pos[0] - w.written[0]) + (b2->pos[1] - w.written[1]) * (b2->pos[1] - w.written[1]) + (b2->pos[2] - w.written[2]) * (b2->pos[2] - w.written[2]));
                if (d < 0.25) g_f12.b2Followed++;
            }
        }
    }
    if (f == 29 || f == 59 || (f > 59 && f % 120 == 0)) {
        std::string per;
        for (auto& w : g_f12.slots) if (w.writes)
            per += Fmt(" %s@%+d: %u writes, game overwrote %u;", kFeat[w.kind], (int)(w.addr - g_obj.anchor), w.writes, w.overwritten);
        const char* stage = f < 30 ? "stage 1 (primary field only)" : "stage 2 (primary + derived/duplicate fields)";
        bool followed = g_f12.b2Frames && g_f12.b2Followed * 2 >= g_f12.b2Frames;
        Logf("F12 %s %s, frames %u: %s rendered main view %s (b2 fov %.3f, b2 pos %.2f %.2f %.2f) in %u of %u frames.%s%s",
             kF12Name[m], stage, f + 1, followed ? "RESULT: the render FOLLOWED -" : "RESULT: NO EFFECT on the render -",
             m == F12_POS ? "position matched our write" : "fov matched the target", g_f12.b2LastFov, g_f12.b2LastPos[0], g_f12.b2LastPos[1], g_f12.b2LastPos[2],
             g_f12.b2Followed, g_f12.b2Frames, per.c_str(),
             (m != F12_POS && f < 30) ? Fmt(" Derived 1/tan(fov/2) fields matched the new fov without us in %u reads.", g_f12.derivedSelf).c_str() : "");
        g_f12.b2Followed = g_f12.b2Frames = 0; g_f12.derivedSelf = 0;
        for (auto& w : g_f12.slots) { w.overwritten = 0; w.writes = w.writes ? 1 : 0; }
    }
}

// ================================================================ Phase 6: control for F4 (all off), auto revert, F3
int CamShiftMode() { return g_shiftMode.load(); }
int CamF12Mode() { return g_f12Mode.load() || g_f12Pending; }
void CamShiftOff(const char* why) { if (g_shiftMode.load()) { g_shiftMode = 2; CamCycleShift(why); } }
void CamF12Off(const char* why) {
    if (g_f12Pending && !g_f12Mode.load()) { CamCycleF12(why); return; }   // cancels a pending re-find
    if (g_f12Mode.load()) { g_f12Mode = F12_POS; CamCycleF12(why); }
}
void CamAutoRevert(double limitSec) {
    double now = NowSec();
    if (VrSuppressAutoRevert()) { g_shiftOnAt = g_f12OnAt = g_eyeOnAt = now; return; }   // Phase 9: VR session holds its modes
    if (g_shiftMode.load() && now - g_shiftOnAt > limitSec) CamShiftOff("auto-revert after 40 s");
    if (g_f12Mode.load() && now - g_f12OnAt > limitSec) CamF12Off("auto-revert after 40 s");
    if (g_eyeOn.load() && now - g_eyeOnAt > limitSec) CamToggleEye("auto-revert after 40 s");
}
std::string CamModeStates() {
    int s = g_shiftMode.load(), f = g_f12Mode.load();
    return Fmt("eye rewrite %s, b3 follow %s, F11 %s, F12 %s%s, F3 b2 rewrite %s", g_eyeOn.load() ? "ON" : "off", g_b3Follow.load() ? "ON" : "off", s == 0 ? "off" : s == 1 ? "+0.5 m" : "-0.5 m", kF12Name[f], g_f12Pending ? " (re-find pending)" : "", g_f3On.load() ? "ON" : "off");
}
void CamSetDecoupledFov(bool on, double origFov) {
    SrwX lk(&g_camLock);
    if (on) {
        g_f3Orig = origFov; g_f3Ys0 = 1 / std::tan(origFov * 3.14159265358979 / 360);
        g_f3s = F3Stats(); g_f3Frames = g_f3Ok = 0; g_f3DrawSum = 0; g_f3DrawFrames = 0;
        g_trackBinds = true;
        g_f3On = true;
        Logf("F3 b2 rewrite ON: main b2 copies will get the projection of fov %.3f (ys %.6f)", origFov, g_f3Ys0);
    } else if (g_f3On.load()) {
        g_f3On = false;
        RestoreAll("F3 switched off");
        Logf("F3 b2 rewrite OFF");
    }
}
void CamReleaseBinds() {   // depth dump finished: bind tracking off unless something else uses it
    if (!g_shiftMode.load() && !g_f12Mode.load() && g_scanState.load() == SCAN_IDLE && !GameHooksActive() && !g_eyeOn.load() && !g_b3Follow.load()) g_trackBinds = false;
}
void CamSetB3Follow(bool on) { g_b3Follow = on; g_b3Frames = 0; if (on) g_trackBinds = true; Logf("b3 camera positions: follow the translated eye %s", on ? "ON (patched at submit time if the game did not move them itself)" : "OFF"); }
void CamToggleEye(const char* why) {
    if (g_light) { Logf("eye rewrite (%s) ignored: light mode", why); return; }
    bool on = !g_eyeOn.load();
    if (on && g_shiftMode.load()) CamShiftOff("eye rewrite turned on (both rewrite the main b2 copies)");
    SrwX lk(&g_camLock);
    if (!on) { g_eyeOn = false; RestoreAll("eye rewrite off"); Logf("eye rewrite -> OFF (by %s)", why); return; }
    g_es = EyeStats(); g_eyeFrames = 0; g_eyeHave = false; g_eyeOn = true; g_trackBinds = true; g_eyeOnAt = NowSec();
    Logf("eye rewrite -> ON (by %s): every main b2 copy gets the eye offset and the asymmetric projection from the pose block (needs VRPOSE_EYE_VALID); "
         "b3 camera positions follow; F3 keeps the wide culling if it is on; %s", why, VrSuppressAutoRevert() ? "stays on while VR runs" : "off after 40 s");
}
bool CamValidateAnchor(uintptr_t anchor, std::string& why) { return CheckLayoutAt(anchor, nullptr, nullptr, nullptr, false, why); }bool CamEyeOn() { return g_eyeOn.load(); }
