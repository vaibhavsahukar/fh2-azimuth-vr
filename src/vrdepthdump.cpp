// vrdepthdump.cpp - event Local\vrhook_depthdump_<pid>: which texture is the main camera's depth? (VR may be OFF)
// 1. LEARN: camtools counts which depth buffer the main-camera (b2) draws use (>= 10 windows).
// 2. RECORD one whole game frame (from one depth clear of that buffer to the next): every barrier that moves a candidate
//    (R32_FLOAT / R16_FLOAT / depth formats at the full, half or quarter size of the main depth) out of a write state is
//    followed by a copy into our readback buffer, in the game's own list (barriers + copies/resolve only). A depth buffer
//    that stays in DEPTH_WRITE is copied when its pass ends (next SetRenderTargets). The command stream of that frame is
//    written as text (targets, draws, dispatches, clears, copies, barriers on large targets).
// 3. The back buffer of the next Present, statistics, pictures and half-size raw floats -> logs\depthdump-<time>-*.
#include "capture.h"
#include "vrdepth.h"
#include <cmath>
#include <algorithm>

extern std::wstring g_logsDir;
extern std::atomic<bool> g_trackBinds;
void CamReleaseBinds();   // camtools.cpp: bind tracking off if nothing else needs it

enum { DD_IDLE, DD_LEARN, DD_ARMED, DD_REC, DD_CLOSING, DD_BACKBUF, DD_WRITE };
static std::atomic<int> g_dd{DD_IDLE};
static SRWLOCK g_ddLock = SRWLOCK_INIT;
struct Reg { ResInfo* ri; int state; };   // state: last StateAfter of the depth/colour plane seen while a dump is active (-1 unknown)
static SRWLOCK g_regLock = SRWLOCK_INIT;
static Reg g_reg[256]; static uint32_t g_regN = 0;
static const int kShots = 4;              // 0..2: after a write -> read barrier (the third one keeps the LAST), 3: at the end of a pass
struct Shot { ID3D12Resource* rb = nullptr; int hits = 0; std::string where; };
struct Cand { ResInfo* ri; bool depthFmt; ID3D12Resource *resolve = nullptr, *r32 = nullptr; D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp; UINT64 bytes = 0; Shot s[kShots]; int n = 0; };
static std::vector<Cand*> g_cands;
static std::string g_stream; static uint32_t g_lines = 0;
static ID3D12Fence *g_feGame = nullptr, *g_feBb = nullptr;
static void* g_closeList = nullptr; static double g_t0 = 0; static uint32_t g_learn0 = 0, g_presents = 0; static bool g_bindsWereOn = false;
static ResInfo* g_main = nullptr; static ResInfo* g_lastDs = nullptr;
static ID3D12Resource* g_bbRb = nullptr; static D3D12_PLACED_SUBRESOURCE_FOOTPRINT g_bbFp; static D3D12_RESOURCE_DESC g_bbDesc;
static ID3D12CommandAllocator* g_bbAl = nullptr; static ID3D12GraphicsCommandList* g_bbCl = nullptr;

bool DdActive() { return g_dd.load(std::memory_order_relaxed) != DD_IDLE; }
bool DdRecording() { return g_dd.load(std::memory_order_relaxed) == DD_REC; }
static std::string RT(ResInfo* r) {
    return r ? Fmt("#%d %llux%u %s ms%u%s", r->id, (unsigned long long)r->desc.Width, r->desc.Height, FmtName(r->desc.Format), r->desc.SampleDesc.Count,
                   (r->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) ? " DS" : (r->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) ? " RT|UAV" : " RT") : std::string("?");
}
void DdNoteResource(ResInfo* ri) {
    if (!ri || ri->desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || ri->desc.DepthOrArraySize != 1 || ri->desc.Width < 320 || ri->desc.Height < 180) return;
    SrwX lk(&g_regLock);
    for (uint32_t i = 0; i < g_regN; ++i) if (g_reg[i].ri == ri || g_reg[i].ri->res == ri->res) { g_reg[i] = {ri, -1}; return; }
    if (g_regN < 256) g_reg[g_regN++] = {ri, -1};
    else { int o = 0; for (int i = 1; i < 256; ++i) if (g_reg[i].ri->id < g_reg[o].ri->id) o = i; g_reg[o] = {ri, -1}; }
}
static Reg* FindReg(void* res) { for (uint32_t i = 0; i < g_regN; ++i) if (g_reg[i].ri->res == res) return &g_reg[i]; return nullptr; }   // g_regLock held
static void Line(const std::string& s) { if (++g_lines <= 30000) { g_stream += s; g_stream += "\r\n"; } }   // g_ddLock held
void DdOnEvent(void* list, const char* t) { SrwX lk(&g_ddLock); Line(Fmt("  L%p %s", list, t)); }

static std::string StateStr(UINT s) {
    if (!s) return "COMMON/PRESENT";
    static const struct { UINT b; const char* n; } k[] = {{0x4, "RENDER_TARGET"}, {0x8, "UAV"}, {0x10, "DEPTH_WRITE"}, {0x20, "DEPTH_READ"}, {0x40, "NON_PIXEL_SRV"}, {0x80, "PIXEL_SRV"},
        {0x400, "COPY_DEST"}, {0x800, "COPY_SOURCE"}, {0x1000, "RESOLVE_DEST"}, {0x2000, "RESOLVE_SOURCE"}};
    std::string r; UINT left = s;
    for (auto& x : k) if (s & x.b) { r += (r.empty() ? "" : "|") + std::string(x.n); left &= ~x.b; }
    if (left) r += Fmt("%s0x%X", r.empty() ? "" : "|", left);
    return r;
}
static bool IsWrite(UINT s) { return (s & (0x4 | 0x8 | 0x10 | 0x400 | 0x1000)) != 0; }
// copies candidate c (its plane 0 is in state st) into shot k; the caller holds g_ddLock
static void TakeShot(ID3D12GraphicsCommandList* cl, Cand* c, D3D12_RESOURCE_STATES st, int k, const std::string& where) {
    ID3D12Resource* src = (ID3D12Resource*)c->ri->res;
    D3D12_RESOURCE_DESC now = src->GetDesc();
    if (now.Width != c->ri->desc.Width || now.Height != c->ri->desc.Height || now.Format != c->ri->desc.Format || now.SampleDesc.Count != c->ri->desc.SampleDesc.Count) return;   // pointer reused
    if (cl->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) return;
    StSelf self;   // our own barriers are not the game's
    ID3D12Resource* from = src;
    if (c->r32) { if (!VrRecordDepthCapture(cl, src, st, c->ri->desc, c->resolve, c->r32)) return; from = c->r32; st = D3D12_RESOURCE_STATE_COMMON; }
    D3D12_RESOURCE_BARRIER b = {}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition.pResource = from; b.Transition.Subresource = 0;
    b.Transition.StateBefore = st; b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    bool mv = !(st & D3D12_RESOURCE_STATE_COPY_SOURCE);
    if (mv) cl->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION d = {c->s[k].rb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}, s = {from, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    d.PlacedFootprint = c->fp; s.SubresourceIndex = 0;
    cl->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
    if (mv) { std::swap(b.Transition.StateBefore, b.Transition.StateAfter); cl->ResourceBarrier(1, &b); }
    c->s[k].hits++; c->s[k].where = where;
    Line(Fmt("  L%p >>> SNAPSHOT %s shot %d (%s)", (void*)cl, RT(c->ri).c_str(), k, where.c_str()));
}
void DdOnBarrier(ID3D12GraphicsCommandList* cl, UINT n, const D3D12_RESOURCE_BARRIER* b) {
    if (!DdActive()) return;
    for (UINT i = 0; i < n; ++i) {
        const D3D12_RESOURCE_BARRIER& x = b[i];
        if (x.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV) {
            if (DdRecording() && x.UAV.pResource) { ResInfo* r = nullptr; { SrwS lk(&g_regLock); if (Reg* g = FindReg(x.UAV.pResource)) r = g->ri; } if (r) DdOnEvent(cl, Fmt("UAV barrier %s", RT(r).c_str()).c_str()); }
            continue;
        }
        if (x.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION || x.Flags == D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY) continue;
        ResInfo* ri = nullptr;
        bool plane0 = x.Transition.Subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES || x.Transition.Subresource == 0;
        { SrwX lk(&g_regLock); if (Reg* g = FindReg(x.Transition.pResource)) { ri = g->ri; if (plane0) g->state = (int)x.Transition.StateAfter; } }
        if (!ri || !DdRecording()) continue;
        SrwX lk(&g_ddLock);
        std::string t = Fmt("barrier %s: %s -> %s%s", RT(ri).c_str(), StateStr(x.Transition.StateBefore).c_str(), StateStr(x.Transition.StateAfter).c_str(), plane0 ? "" : " (stencil plane)");
        Line(Fmt("  L%p ", (void*)cl) + t);
        if (!plane0 || !IsWrite(x.Transition.StateBefore) || IsWrite(x.Transition.StateAfter)) continue;
        // a later barrier in the same call could move it again: only the last one of this resource counts
        bool again = false; for (UINT j = i + 1; j < n; ++j) if (b[j].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION && b[j].Transition.pResource == x.Transition.pResource && b[j].Transition.Subresource != 1) again = true;
        if (again) continue;
        for (Cand* c : g_cands) if (c->ri == ri) { TakeShot(cl, c, x.Transition.StateAfter, std::min(c->n, 2), t); c->n++; break; }
    }
}
// after the game's OMSetRenderTargets (cl = nullptr inside a render pass: nothing may be recorded there)
void DdOnTargets(ID3D12GraphicsCommandList* cl, const char* text, ResInfo* ds, uint32_t drawsBefore) {
    if (!DdRecording()) return;
    SrwX lk(&g_ddLock);
    Line(Fmt("  L%p   (%u draws with the previous targets)", (void*)cl, drawsBefore)); Line(Fmt("  L%p ", (void*)cl) + text);
    ResInfo* prev = g_lastDs; g_lastDs = ds;
    if (!cl || !prev || prev == ds || !drawsBefore) return;
    int st = -1; { SrwS rl(&g_regLock); if (Reg* g = FindReg(prev->res)) st = g->state; }
    if (st < 0 || !(st & D3D12_RESOURCE_STATE_DEPTH_WRITE)) return;
    for (Cand* c : g_cands) if (c->ri == prev) { TakeShot(cl, c, (D3D12_RESOURCE_STATES)st, 3, Fmt("end of a pass with %u draws, still in %s", drawsBefore, StateStr(st).c_str())); break; }
}
void DdOnClear(void* list, ResInfo* ri) {
    { SrwX lk(&g_regLock); if (Reg* g = FindReg(ri->res)) g->state = D3D12_RESOURCE_STATE_DEPTH_WRITE; }
    if (DdRecording()) DdOnEvent(list, Fmt("ClearDepth %s", RT(ri).c_str()).c_str());
}
void DdOnMainClear(void* list) {
    int s = g_dd.load();
    if (s == DD_ARMED) { { SrwX lk(&g_ddLock); g_lastDs = nullptr; Line(Fmt("  L%p === depth clear of the main depth buffer: frame begins", list)); } g_dd = DD_REC; }
    else if (s == DD_REC) { { SrwX lk(&g_ddLock); Line(Fmt("  L%p === next depth clear of the main depth buffer: frame ends", list)); g_closeList = list; } g_dd = DD_CLOSING; }
}
void DdAfterECL(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* l) {
    int s = g_dd.load();
    if (s == DD_REC) { for (UINT i = 0; i < n && l; ++i) DdOnEvent((void*)l[i], Fmt("=== executed on %s", QueueLabel(q).c_str()).c_str()); }
    if (s != DD_CLOSING || !l) return;
    for (UINT i = 0; i < n; ++i) if ((void*)l[i] == g_closeList) { q->Signal(g_feGame, 1); g_dd = DD_BACKBUF; return; }
}
void DdOnPresentPre(ID3D12CommandQueue* q, ID3D12Resource* bb) {
    ++g_presents;
    if (g_dd.load() == DD_REC) { SrwX lk(&g_ddLock); Line("=== Present"); }
    if (g_dd.load() != DD_BACKBUF) return;
    ID3D12Device* dev = nullptr;
    if (FAILED(q->GetDevice(IID_PPV_ARGS(&dev)))) return;
    g_bbDesc = bb->GetDesc(); UINT64 tot = 0; dev->GetCopyableFootprints(&g_bbDesc, 0, 1, 0, &g_bbFp, nullptr, nullptr, &tot);
    D3D12_HEAP_PROPERTIES rh = {D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC bd = {D3D12_RESOURCE_DIMENSION_BUFFER, 0, tot, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    bool ok = SUCCEEDED(dev->CreateCommittedResource(&rh, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&g_bbRb))) &&
              SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g_bbAl))) &&
              SUCCEEDED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_bbAl, nullptr, IID_PPV_ARGS(&g_bbCl)));
    if (ok) {
        D3D12_RESOURCE_BARRIER b = {}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition.pResource = bb; b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT; b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        g_bbCl->ResourceBarrier(1, &b);
        D3D12_TEXTURE_COPY_LOCATION d = {g_bbRb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}, s = {bb, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}; d.PlacedFootprint = g_bbFp; s.SubresourceIndex = 0;
        g_bbCl->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter); g_bbCl->ResourceBarrier(1, &b);
        if (SUCCEEDED(g_bbCl->Close())) { ID3D12CommandList* l[] = {g_bbCl}; q->ExecuteCommandLists(1, l); q->Signal(g_feBb, 1); g_dd = DD_WRITE; }
    }
    dev->Release();
}

// ---------------------------------------------------------------- hotkey thread
void DdTrigger(const char* why) {
    if (g_light) { Logf("depth dump (%s) ignored: light mode", why); return; }
    int e = DD_IDLE;
    if (!g_dd.compare_exchange_strong(e, DD_LEARN)) { Logf("depth dump (%s) ignored: one is in progress (state %d)", why, e); return; }
    { SrwX lk(&g_ddLock); g_stream.clear(); g_lines = 0; g_closeList = nullptr; }
    { SrwX lk(&g_regLock); for (uint32_t i = 0; i < g_regN; ++i) g_reg[i].state = -1; }
    g_t0 = NowSec(); g_learn0 = g_presents; g_bindsWereOn = g_trackBinds.exchange(true);
    StArmDump(true);
    Logf("depth dump (%s): learning which depth buffer the main camera's draws use", why);
}
static void Finish(bool release) {
    StArmDump(false);
    if (!g_bindsWereOn) CamReleaseBinds();
    std::vector<Cand*> old; { SrwX lk(&g_ddLock); old.swap(g_cands); }
    if (release) {
        auto rel = [](auto*& p) { if (p) { p->Release(); p = nullptr; } };
        for (Cand* c : old) { rel(c->resolve); rel(c->r32); for (auto& s : c->s) rel(s.rb); delete c; }
        rel(g_feGame); rel(g_feBb); rel(g_bbRb); rel(g_bbCl); rel(g_bbAl);
    } else { g_feGame = g_feBb = nullptr; g_bbRb = nullptr; g_bbCl = nullptr; g_bbAl = nullptr; }   // leaked on purpose: the GPU may still use them
    g_dd = DD_IDLE;
}
static bool Prepare(ID3D12Device* dev) {
    if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_feGame))) || FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_feBb)))) return false;
    std::vector<ResInfo*> v;
    { SrwS lk(&g_regLock); for (uint32_t i = 0; i < g_regN; ++i) v.push_back(g_reg[i].ri); }
    std::sort(v.begin(), v.end(), [](ResInfo* a, ResInfo* b) { return a->desc.Width != b->desc.Width ? a->desc.Width > b->desc.Width : a->id > b->id; });
    std::vector<Cand*> cs; double mb = 0;
    D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT}, rh = {D3D12_HEAP_TYPE_READBACK};
    for (ResInfo* r : v) {
        const D3D12_RESOURCE_DESC& d = r->desc; const D3D12_RESOURCE_DESC& m = g_main->desc;
        bool size = false; for (UINT k : {1u, 2u, 4u}) if (std::llabs((long long)d.Width - (long long)(m.Width / k)) <= 1 && std::abs((int)d.Height - (int)(m.Height / k)) <= 1) size = true;
        bool dep = VrDepthIsR32(d.Format);
        bool fmt = dep || (d.SampleDesc.Count == 1 && (d.Format == DXGI_FORMAT_R32_FLOAT || d.Format == DXGI_FORMAT_R16_FLOAT || d.Format == DXGI_FORMAT_R16_TYPELESS || d.Format == DXGI_FORMAT_R16_UNORM || d.Format == DXGI_FORMAT_D16_UNORM));
        if (!size || !fmt || d.MipLevels != 1 || (cs.size() >= 16 && r != g_main)) continue;
        if (dep && !(d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) && d.SampleDesc.Count > 1) continue;
        Cand* c = new Cand(); c->ri = r; c->depthFmt = (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
        D3D12_RESOURCE_DESC t = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, d.Width, d.Height, 1, 1, DXGI_FORMAT_R32_FLOAT, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE};
        HRESULT hr = S_OK;
        if (dep) {
            hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &t, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&c->r32));
            if (SUCCEEDED(hr) && d.SampleDesc.Count > 1) { D3D12_RESOURCE_DESC rd = VrDepthResolveDesc(d); hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&c->resolve)); }
        }
        dev->GetCopyableFootprints(dep ? &t : &d, 0, 1, 0, &c->fp, nullptr, nullptr, &c->bytes);
        D3D12_RESOURCE_DESC bd = {D3D12_RESOURCE_DIMENSION_BUFFER, 0, c->bytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        for (int k = 0; SUCCEEDED(hr) && k < (c->depthFmt ? 4 : 3); ++k) { hr = dev->CreateCommittedResource(&rh, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&c->s[k].rb)); mb += c->bytes / 1048576.0; }
        if (FAILED(hr)) { Logf("depth dump: buffers for %s failed 0x%08lX (skipped)", RT(r).c_str(), hr); if (c->resolve) c->resolve->Release(); if (c->r32) c->r32->Release(); for (auto& s : c->s) if (s.rb) s.rb->Release(); delete c; continue; }
        cs.push_back(c);
    }
    std::string names; for (Cand* c : cs) names += (names.empty() ? "" : ", ") + RT(c->ri);
    Logf("depth dump: main camera depth %s; %zu candidates (%.0f MB readback): %s", StMainText().c_str(), cs.size(), mb, names.c_str());
    SrwX lk(&g_ddLock); g_cands.swap(cs);
    return true;
}
static float Half(uint16_t h) {
    uint32_t e = (h >> 10) & 31, m = h & 1023; float v = e == 0 ? std::ldexp((float)m, -24) : e == 31 ? 65504.f : std::ldexp((float)(m | 1024), (int)e - 25);
    return (h & 0x8000) ? -v : v;
}
struct Img { UINT w = 0, h = 0; std::vector<float> v; float At(double u, double t) const { return v[(size_t)std::min<UINT>(h - 1, (UINT)(t * h)) * w + std::min<UINT>(w - 1, (UINT)(u * w))]; } };
static bool Load(Cand* c, int k, Img& o) {
    uint8_t* m = nullptr; D3D12_RANGE rr = {0, (SIZE_T)c->bytes};
    if (FAILED(c->s[k].rb->Map(0, &rr, (void**)&m)) || !m) return false;
    o.w = (UINT)c->ri->desc.Width; o.h = c->ri->desc.Height; o.v.resize((size_t)o.w * o.h);
    DXGI_FORMAT f = c->ri->desc.Format; bool r32 = c->r32 || f == DXGI_FORMAT_R32_FLOAT;
    for (UINT y = 0; y < o.h; ++y) {
        const uint8_t* s = m + c->fp.Offset + (size_t)y * c->fp.Footprint.RowPitch;
        if (r32) memcpy(&o.v[(size_t)y * o.w], s, o.w * 4);
        else for (UINT x = 0; x < o.w; ++x) { uint16_t q; memcpy(&q, s + x * 2, 2); o.v[(size_t)y * o.w + x] = f == DXGI_FORMAT_R16_FLOAT ? Half(q) : q / 65535.0f; }
    }
    D3D12_RANGE nw = {0, 0}; c->s[k].rb->Unmap(0, &nw);
    return true;
}
static bool WriteAll(const std::wstring& p, const void* d, size_t n) {
    HANDLE f = CreateFileW(p.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr); if (f == INVALID_HANDLE_VALUE) return false;
    DWORD wr = 0; bool ok = WriteFile(f, d, (DWORD)n, &wr, nullptr) != 0; CloseHandle(f); return ok;
}
static const double kA = -0.1 / (50000 - 0.1), kB = 0.1 * 50000 / (50000 - 0.1);   // the game's reversed-Z projection (b2)
static double Dist(double v) { return v - kA > 1e-12 ? kB / (v - kA) : 1e9; }
// left panel: distance as reversed-Z depth (white 0.1 m .. black 1000 m, log; blue = empty/sky; red = nearer than 0.15 m); right: raw values p1..p99
static void Picture(const std::wstring& p, const Img& im, double lo, double hi) {
    UINT st = std::max(1u, im.w / 1280), pw = im.w / st, ph = im.h / st, row = (2 * pw * 3 + 3) & ~3u;
    std::vector<uint8_t> f(54 + (size_t)row * ph);
    BITMAPFILEHEADER fh = {}; BITMAPINFOHEADER ih = {};
    fh.bfType = 0x4D42; fh.bfOffBits = 54; fh.bfSize = (DWORD)f.size(); ih.biSize = sizeof(ih); ih.biWidth = 2 * pw; ih.biHeight = ph; ih.biPlanes = 1; ih.biBitCount = 24;
    memcpy(f.data(), &fh, 14); memcpy(f.data() + 14, &ih, 40);
    for (UINT y = 0; y < ph; ++y) for (UINT x = 0; x < pw; ++x) {
        float v = im.v[(size_t)(y * st) * im.w + x * st];
        uint8_t* a = &f[54 + (size_t)(ph - 1 - y) * row + x * 3], *b = a + pw * 3;
        double z = std::isfinite(v) ? Dist(v) : 1e9;
        double g = std::min(1.0, std::max(0.0, 1 - std::log10(std::max(z, 0.1) / 0.1) / 4));
        uint8_t c = (uint8_t)(g * 255);
        if (z > 40000) { a[0] = 160; a[1] = 40; a[2] = 0; } else if (z < 0.15) { a[0] = 0; a[1] = 0; a[2] = 255; } else a[0] = a[1] = a[2] = c;
        double q = std::isfinite(v) && hi > lo ? std::min(1.0, std::max(0.0, (v - lo) / (hi - lo))) : 0;
        b[0] = b[1] = b[2] = (uint8_t)(q * 255);
    }
    WriteAll(p, f.data(), f.size());
}
static void WriteOut() {
    SYSTEMTIME t; GetLocalTime(&t);
    wchar_t ts[64]; swprintf_s(ts, L"\\depthdump-%04u%02u%02u-%02u%02u%02u", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    std::wstring base = g_logsDir + ts;
    std::string o = Fmt("vrhook depth dump\r\nmain camera depth (draws with the main b2): %s\r\nreversed-Z near 0.1 far 50000 assumed for all distances. Pictures: left = distance (white 0.1 m .. black 1 km, blue = empty/sky, red < 0.15 m), right = raw values (1%%..99%%).\r\n"
                        ".f32 files: raw floats, every 2nd texel and row of full-size textures (every texel of smaller ones), size in the name\r\n", StMainText().c_str());
    if (g_bbRb) {
        uint8_t* m = nullptr; D3D12_RANGE rr = {0, (SIZE_T)(g_bbFp.Offset + (UINT64)g_bbFp.Footprint.RowPitch * g_bbDesc.Height)};
        if (SUCCEEDED(g_bbRb->Map(0, &rr, (void**)&m)) && m) { std::string e = VrWriteBmp(base + L"-backbuffer.bmp", m, g_bbFp, g_bbDesc.Format, (UINT)g_bbDesc.Width, g_bbDesc.Height); D3D12_RANGE nw = {0, 0}; g_bbRb->Unmap(0, &nw);
            o += Fmt("back buffer of the next Present: %llux%u %s %s\r\n", (unsigned long long)g_bbDesc.Width, g_bbDesc.Height, FmtName(g_bbDesc.Format), e.empty() ? "written" : e.c_str()); }
    }
    Img ref; std::string refName = "none";
    for (Cand* c : g_cands) if (c->ri == g_main) for (int k = 0; k < kShots && ref.v.empty(); ++k) if (c->s[k].hits) { Load(c, k, ref); refName = Fmt("#%d shot %d", c->ri->id, k); }
    for (Cand* c : g_cands) {
        o += Fmt("\r\n%s%s: %d write->read barriers\r\n", RT(c->ri).c_str(), c->ri == g_main ? "  <== MAIN CAMERA DEPTH" : "", c->n);
        bool any = false;
        for (int k = 0; k < kShots; ++k) {
            if (!c->s[k].hits) continue;
            any = true;
            Img im; if (!Load(c, k, im)) { o += "  map failed\r\n"; continue; }
            DepthGate g; std::vector<float> sv; uint64_t ones = 0, same = 0, lin = 0, inv = 0, cmp = 0;
            for (UINT y = 1; y < im.h; y += 3) for (UINT x = 1; x < im.w; x += 3) {
                float v = im.v[(size_t)y * im.w + x]; g.Add(v, false, kA, kB); if (std::isfinite(v)) sv.push_back(v); if (v == 1) ++ones;
                if (!ref.v.empty()) { double r = ref.At((x + 0.5) / im.w, (y + 0.5) / im.h); ++cmp; double tol = 1e-5 + 0.02 * r;
                    if (std::fabs(v - r) <= tol) ++same; if (std::fabs(1 - v - r) <= tol) ++inv; double z = Dist(r); if (z < 1e6 && std::fabs(v - z) <= 0.02 * z) ++lin; }
            }
            std::sort(sv.begin(), sv.end());
            auto pc = [&](double q) { return sv.empty() ? 0.0 : (double)sv[std::min(sv.size() - 1, (size_t)(q * sv.size()))]; };
            const char* rej = g.Reject();
            o += Fmt("  shot %d (%s; %d time(s), last kept)\r\n    values min %.6g p1 %.6g p10 %.6g p25 %.6g p50 %.6g p75 %.6g p90 %.6g p99 %.6g max %.6g; zero %.1f%%, exactly 1 %.1f%%, non-finite %llu\r\n", k, c->s[k].where.c_str(), c->s[k].hits,
                     g.mn, pc(.01), pc(.1), pc(.25), pc(.5), pc(.75), pc(.9), pc(.99), g.mx, g.Pct(g.zeroN), 100.0 * ones / std::max<uint64_t>(1, g.n), (unsigned long long)g.bad);
            o += Fmt("    as reversed-Z: nearer than 0.15 m %.1f%%, 0.15 m..1 km %.1f%%, beyond 1.5 m %.1f%% -> gate: %s\r\n", g.Pct(g.nearN), g.Pct(g.midN), g.Pct(g.farN), rej ? rej : "PLAUSIBLE");
            if (cmp) o += Fmt("    against %s (main camera depth): equal within 2%% %.1f%%, = 1 - depth %.1f%%, = linear z in metres %.1f%% of the texels\r\n", refName.c_str(), 100.0 * same / cmp, 100.0 * inv / cmp, 100.0 * lin / cmp);
            o += "    distance (m) if reversed-Z | raw value, at u 10/30/50/70/90%:\r\n";
            for (double y : {0.1, 0.3, 0.45, 0.5, 0.6, 0.75, 0.9}) {
                std::string a, b; for (double x : {0.1, 0.3, 0.5, 0.7, 0.9}) { double v = im.At(x, y), z = Dist(v); a += z > 40000 ? "      far" : Fmt(" %8.2f", z); b += Fmt(" %9.5f", v); }
                o += Fmt("      v %3.0f%%:%s |%s\r\n", y * 100, a.c_str(), b.c_str());
            }
            wchar_t sfx[96]; swprintf_s(sfx, L"-id%d-shot%d", c->ri->id, k); std::wstring nm = base + sfx;
            Picture(nm + L".bmp", im, pc(.01), pc(.99));
            UINT st = im.w > g_main->desc.Width / 2 + 1 ? 2 : 1, rw = (im.w + st - 1) / st, rhh = (im.h + st - 1) / st; std::vector<float> raw; raw.reserve((size_t)rw * rhh);
            for (UINT y = 0; y < im.h; y += st) for (UINT x = 0; x < im.w; x += st) raw.push_back(im.v[(size_t)y * im.w + x]);
            swprintf_s(sfx, L"-%ux%u.f32", rw, rhh); WriteAll(nm + sfx, raw.data(), raw.size() * 4);
        }
        if (!any) o += "  NOT WRITTEN in this frame (no write -> read barrier, no pass end in DEPTH_WRITE): see the stream file\r\n";
    }
    WriteAll(base + L"-info.txt", o.data(), o.size());
    { SrwX lk(&g_ddLock); WriteAll(base + L"-stream.txt", g_stream.data(), g_stream.size()); }
    Logf("depth dump written: %ls-info.txt, -stream.txt, -backbuffer.bmp, -id*.bmp/.f32", base.c_str());
}
void DdPoll(ID3D12Device* dev) {
    int s = g_dd.load();
    if (s == DD_IDLE) return;
    if (s == DD_LEARN) {
        g_trackBinds = true;   // a finishing F10 scan may have switched it off
        g_main = StMainDepth();
        if (g_main && g_presents - g_learn0 >= 10) { if (dev && Prepare(dev)) { g_t0 = NowSec(); g_dd = DD_ARMED; } else { Logf("depth dump: setup failed"); Finish(false); } }
        else if (NowSec() - g_t0 > 15) { Logf("depth dump: ABORTED - no depth buffer with main-camera (b2) draws found in 15 s (%u Presents): is the game in free roam?", g_presents - g_learn0); Finish(true); }
        return;
    }
    if (s == DD_WRITE && g_feGame->GetCompletedValue() >= 1 && g_feBb->GetCompletedValue() >= 1) { WriteOut(); Finish(true); return; }
    if (NowSec() - g_t0 > 15) { Logf("depth dump: ABORTED in state %d after 15 s (2 armed = the main depth is never cleared, 3 recording, 4 closing, 5 back buffer, 6 GPU); objects leaked on purpose", s); Finish(false); }
}
