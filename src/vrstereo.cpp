// vrstereo.cpp - stereo by depth reprojection (vrhook_st2): capture of the MAIN CAMERA's depth buffer per frame.
//
// The game renders ONE view per frame (the head centre, through the pose channel). To synthesise two eyes we need that
// frame's depth next to its colour.
// WHICH depth (vrhook_st2): the depth-stencil buffer bound while the draws that use the main camera's b2 block run
// (camtools.cpp counts them per command list, StNoteMainDepth). Under Azimuth that is #30, R32G8X24_TYPELESS 4xMSAA. The
// first build (vrhook_st) took "the newest full-res R32_FLOAT render target" (#33) instead: on the real game that texture
// is not device depth (values 0.13..0.99 everywhere, no far content).
// HOW: when the game's own barrier moves that buffer out of DEPTH_WRITE into a read state S (it is about to read it, so
// the scene is in it), we append IN THE GAME'S OWN COMMAND LIST: S -> RESOLVE_SOURCE, ResolveSubresourceRegion(MAX) into
// our single-sample texture, copy of the depth plane into a ring texture (R32_FLOAT), S restored (vrdepth.cpp). No
// pipeline state is touched. The texture never changes its state as far as the game can see.
// A game frame = everything between two depth CLEARS of that buffer; several captures inside one frame reuse one ring slot
// (the last one wins, GPU order).
// Pairing with the picture: every capture gets a SUBMISSION number when its list is executed. Each Signal on the render
// queue remembers how many captures were submitted before it (vrxr.cpp). The swap chain queue's Wait (the host's
// back-buffer copy depends on it) is matched to that Signal, so the window's picture and the newest capture before that
// Signal belong to the same game frame (GPU order, no guessing). Without cross-queue waits (single queue), the newest
// submitted capture before the Present is used (also GPU order).
// GATE: 9 rows of the captures are read back continuously; stereo only while they look like a depth buffer (vrdepth.h).
// Everything is off unless VR runs with stereo enabled or a depth dump is in progress (g_stArmed).
#include "capture.h"
#include "vrdepth.h"
#include <cmath>
#include <algorithm>

std::atomic<bool> g_stArmed{false};              // cheap gate of all hooks: VR stereo or a depth dump needs them
static std::atomic<bool> g_stVr{false}, g_stDump{false};
static const int kRingN = 4;

// ---------------------------------------------------------------- the main camera's depth buffer
static SRWLOCK g_mainLock = SRWLOCK_INIT;
struct Score { ResInfo* ri; uint32_t draws; };
static Score g_score[32]; static uint32_t g_scoreN = 0;       // this window
static ResInfo* g_cand = nullptr; static uint32_t g_candRun = 0;
static std::atomic<ResInfo*> g_active{nullptr};
static std::atomic<uint32_t> g_clearGen{0};                   // depth clears of the active buffer = game frames
static std::atomic<uint32_t> g_mainSeen{0};                   // windows with main-camera draws into some depth buffer
static std::string g_mainText;

struct DepthRing { ResInfo* src; UINT64 w; UINT h; ID3D12Resource* resolve; ID3D12Resource* tex[kRingN]; };
static std::atomic<DepthRing*> g_ring{nullptr};
static std::atomic<ResInfo*> g_badSrc{nullptr};               // unsupported source already reported

// pending captures (recorded into a list that is not executed yet)
struct Pend { void* list; uint32_t gen; };
static SRWLOCK g_pendLock = SRWLOCK_INIT;
static Pend g_pend[64]; static int g_pendN = 0;
// submitted captures: number -> game frame (ring slot = gen % kRingN)
static std::atomic<uint64_t> g_subN{0};
static uint32_t g_subGen[64]; static uint64_t g_subNum[64]; static uint32_t g_subGenMax = 0;
static std::atomic<uint64_t> g_recorded{0}, g_recFail{0}, g_skippedSub{0}, g_dropped{0};
static thread_local bool tl_inSt = false;
// plausibility gate state (g_probeLock)
static SRWLOCK g_probeLock = SRWLOCK_INIT;
static GateFilter g_gate; static double g_gateAt = -1e9;   // time of the newest sample

StSelf::StSelf() : prev(tl_inSt) { tl_inSt = true; }
StSelf::~StSelf() { tl_inSt = prev; }

static void Rearm() { g_stArmed = g_stVr.load() || g_stDump.load(); }

// CamOnECL (render thread, before submission): `draws` draws of a list ran with the main camera bound and `ds` as depth
void StNoteMainDepth(ResInfo* ds, uint32_t draws) {
    if (!ds || !draws) return;
    SrwX lk(&g_mainLock);
    for (uint32_t i = 0; i < g_scoreN; ++i) if (g_score[i].ri == ds) { g_score[i].draws += draws; return; }
    if (g_scoreN < 32) g_score[g_scoreN++] = {ds, draws};
}
static std::string ResText(ResInfo* r) {
    return r ? Fmt("#%d %llux%u %s ms%u", r->id, (unsigned long long)r->desc.Width, r->desc.Height, FmtName(r->desc.Format), r->desc.SampleDesc.Count) : std::string("none");
}
std::string StMainText() { SrwS lk(&g_mainLock); return g_mainText; }
ResInfo* StMainDepth() { return g_active.load(); }
// Present thread, once per window: the depth buffer with the most main-camera draws (>= 30% of the back buffer's area)
void StOnPresent(UINT64 bbW, UINT bbH) {
    SrwX lk(&g_mainLock);
    Score best = {nullptr, 0}; std::string all;
    for (uint32_t i = 0; i < g_scoreN; ++i) {
        const Score& s = g_score[i];
        all += Fmt("%s%s: %u", i ? ", " : "", ResText(s.ri).c_str(), s.draws);
        if ((double)s.ri->desc.Width * s.ri->desc.Height < 0.3 * (double)bbW * bbH || s.ri->desc.DepthOrArraySize != 1) continue;
        if (s.draws > best.draws) best = s;
    }
    g_scoreN = 0;
    if (!best.ri) return;   // a window without main-camera draws (render queue out of phase): nothing learned
    ++g_mainSeen;
    if (best.ri == g_active.load()) { g_cand = nullptr; g_candRun = 0; return; }
    if (best.ri != g_cand) { g_cand = best.ri; g_candRun = 0; }
    if (++g_candRun < 3) return;   // the same answer in 3 windows
    g_active = best.ri; g_cand = nullptr; g_candRun = 0;
    g_mainText = Fmt("%s (main-camera draws per depth buffer this window: %s)", ResText(best.ri).c_str(), all.c_str());
    Logf("VR stereo: MAIN CAMERA depth buffer = %s; back buffer %llux%u", g_mainText.c_str(), (unsigned long long)bbW, bbH);
}
// hotkey thread (VrPoll): our resolve texture and ring for the active source (old ones are kept: the GPU may still use them)
void StMaintain(ID3D12Device* dev) {
    ResInfo* act = g_active.load();
    DepthRing* r = g_ring.load();
    if (!dev || !act || !g_stVr.load() || (r && r->src == act) || g_badSrc.load() == act) return;
    const D3D12_RESOURCE_DESC& d = act->desc;
    if (!VrDepthIsR32(d.Format) || d.MipLevels != 1) { g_badSrc = act; Logf("VR stereo: main depth format %s not supported by the capture: MONO", FmtName(d.Format)); return; }
    DepthRing* n = new DepthRing(); n->src = act; n->w = d.Width; n->h = d.Height;
    D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC t = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, d.Width, d.Height, 1, 1, DXGI_FORMAT_R32_FLOAT, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE};
    HRESULT hr = S_OK;
    if (d.SampleDesc.Count > 1) { D3D12_RESOURCE_DESC rd = VrDepthResolveDesc(d); hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&n->resolve)); }
    for (int i = 0; SUCCEEDED(hr) && i < kRingN; ++i) hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &t, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&n->tex[i]));
    if (FAILED(hr)) {
        g_badSrc = act;
        Logf("VR stereo: depth ring for %s failed 0x%08lX: MONO", ResText(act).c_str(), hr);
        for (auto* x : n->tex) if (x) x->Release();
        if (n->resolve) n->resolve->Release();
        delete n; return;
    }
    g_ring = n;
    { SrwX lk(&g_probeLock); g_gate = GateFilter(); g_gateAt = -1e9; }   // a new source has to prove itself first
    Logf("VR stereo: depth ring %d x %llux%u R32_FLOAT%s for %s%s", kRingN, (unsigned long long)n->w, n->h, n->resolve ? " + 1 MSAA resolve target (ResolveSubresourceRegion MAX = nearest sample)" : "",
         ResText(act).c_str(), r ? " (previous ring kept: the GPU may still use it)" : "");
}

static bool AnyWrite(D3D12_RESOURCE_STATES s) {
    return (s & (D3D12_RESOURCE_STATE_RENDER_TARGET | D3D12_RESOURCE_STATE_UNORDERED_ACCESS | D3D12_RESOURCE_STATE_DEPTH_WRITE | D3D12_RESOURCE_STATE_STREAM_OUT |
                 D3D12_RESOURCE_STATE_COPY_DEST | D3D12_RESOURCE_STATE_RESOLVE_DEST)) != 0;
}
// game's recording thread, right after its ResourceBarrier call
void StOnBarrier(ID3D12GraphicsCommandList* cl, UINT n, const D3D12_RESOURCE_BARRIER* b) {
    if (tl_inSt || !b) return;
    if (g_stDump.load(std::memory_order_relaxed)) { StSelf self; DdOnBarrier(cl, n, b); }
    if (!g_stVr.load(std::memory_order_relaxed)) return;
    ResInfo* act = g_active.load(std::memory_order_relaxed);
    if (!act) return;
    for (UINT i = 0; i < n; ++i) {
        const D3D12_RESOURCE_BARRIER& x = b[i];
        if (x.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION || x.Transition.pResource != act->res || x.Flags == D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY) continue;
        if (!(x.Transition.StateBefore & D3D12_RESOURCE_STATE_DEPTH_WRITE) || AnyWrite(x.Transition.StateAfter)) continue;
        if (x.Transition.Subresource != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES && x.Transition.Subresource != 0) { g_skippedSub++; continue; }   // stencil plane only
        DepthRing* r = g_ring.load();
        if (!r || r->src != act) return;
        D3D12_RESOURCE_DESC now = x.Transition.pResource->GetDesc();   // the pointer could have been reused for another resource
        if (now.Width != act->desc.Width || now.Height != act->desc.Height || now.Format != act->desc.Format || now.SampleDesc.Count != act->desc.SampleDesc.Count) { g_recFail++; return; }
        uint32_t gen = g_clearGen.load();
        tl_inSt = true;
        bool ok = VrRecordDepthCapture(cl, x.Transition.pResource, x.Transition.StateAfter, act->desc, r->resolve, r->tex[gen % kRingN]);
        tl_inSt = false;
        if (!ok) { if (g_recFail++ == 0) Logf("VR stereo: this command list cannot capture %s (type %d)", ResText(act).c_str(), (int)cl->GetType()); return; }
        g_recorded++;
        SrwX lk(&g_pendLock);
        if (g_pendN < 64) g_pend[g_pendN++] = {cl, gen}; else g_dropped++;
        return;
    }
}
void StOnClearDepth(void* list, ResInfo* ri) {   // the game clears a depth buffer (depth plane)
    if (ri && g_stDump.load(std::memory_order_relaxed)) DdOnClear(list, ri);
    if (!ri || ri != g_active.load(std::memory_order_relaxed)) return;
    g_clearGen++;
    if (g_stDump.load(std::memory_order_relaxed)) DdOnMainClear(list);
}
void StOnReset(void* list) {   // a list reset without having been executed: its captures never happen
    SrwX lk(&g_pendLock);
    for (int i = 0; i < g_pendN;) if (g_pend[i].list == list) { g_pend[i] = g_pend[--g_pendN]; g_dropped++; } else ++i;
}
// before the real ExecuteCommandLists: captures in these lists get submission numbers (list order = GPU order)
void StOnECL(UINT n, ID3D12CommandList* const* lists) {
    if (!lists) return;
    SrwX lk(&g_pendLock);
    if (!g_pendN) return;
    for (UINT i = 0; i < n; ++i) {
        int w = 0;
        for (int k = 0; k < g_pendN; ++k) {   // keeps the recording order
            if (g_pend[k].list != lists[i]) { g_pend[w++] = g_pend[k]; continue; }
            uint64_t num = g_subN.load() + 1;
            g_subGen[num % 64] = g_pend[k].gen; g_subNum[num % 64] = num; g_subGenMax = g_pend[k].gen;
            g_subN = num;
        }
        g_pendN = w;
    }
}
uint64_t StCapturesSubmitted() { return g_subN.load(); }
uint32_t StCaptureGen(uint64_t num) { SrwS lk(&g_pendLock); return num && g_subNum[num % 64] == num ? g_subGen[num % 64] : 0xffffffffu; }
// the ring texture holding submitted capture number `num` (still valid: its slot is not about to be reused)
ID3D12Resource* StCapture(uint64_t num, UINT64* w, UINT* h) {
    DepthRing* r = g_ring.load();
    if (!num || !r || r->src != g_active.load()) return nullptr;
    SrwS lk(&g_pendLock);
    if (g_subNum[num % 64] != num) return nullptr;
    uint32_t gen = g_subGen[num % 64];
    if (g_subGenMax - gen > (uint32_t)(kRingN - 2)) return nullptr;   // already being overwritten
    if (w) *w = r->w; if (h) *h = r->h;
    return r->tex[gen % kRingN];
}
std::string StStatsText() {
    return Fmt("main depth %s; depth captures recorded %llu, submitted %llu, dropped (list reset/overflow) %llu, failed %llu, stencil-only barriers %llu, frames (depth clears) %u",
               ResText(g_active.load()).c_str(), (unsigned long long)g_recorded.load(), (unsigned long long)g_subN.load(), (unsigned long long)g_dropped.load(),
               (unsigned long long)g_recFail.load(), (unsigned long long)g_skippedSub.load(), g_clearGen.load());
}

// ---------------------------------------------------------------- depth probe + plausibility gate
// 9 rows of a capture are read back (our own list, on the queue the stereo copy uses) as often as they complete; the
// verdict (vrdepth.h) is therefore 1-3 frames old when it is used. The state only changes after 1 s of
// uninterrupted disagreement (GateFilter), or at once for a hard reason; a verdict older than 1 s counts as none.
static const int kRows = 9;
struct Probe { ID3D12CommandAllocator* al = nullptr; ID3D12GraphicsCommandList* cl = nullptr; ID3D12Fence* fe = nullptr; ID3D12Resource* rb = nullptr;
               UINT64 v = 0; bool busy = false; UINT64 w = 0; UINT h = 0; UINT rows[kRows] = {}; UINT64 pitch = 0; };
static Probe g_pr;
static std::string g_probeText, g_gateWhy = "no depth sample yet";
 static uint32_t g_gateFlips = 0;
static uint64_t g_gateGood = 0, g_gateBad = 0;
std::string StProbeText() { SrwS lk(&g_probeLock); return g_probeText.empty() ? std::string() : Fmt("gate %s (samples good %llu, bad %llu); ", g_gate.open ? "OPEN" : ("CLOSED: " + g_gateWhy).c_str(), (unsigned long long)g_gateGood, (unsigned long long)g_gateBad) + g_probeText; }
bool StGateOpen() { SrwS lk(&g_probeLock); return g_gate.open && NowSec() - g_gateAt < 1.0; }
void StResetGate() { SrwX lk(&g_probeLock); g_gate = GateFilter(); g_gateAt = -1e9; g_gateFlips = 0; g_gateGood = g_gateBad = 0; g_gateWhy = "no depth sample yet"; g_probeText.clear(); }
// Present thread, after the picture copy was queued on q (same queue: ordered after the host's wait)
void StProbeSubmit(ID3D12CommandQueue* q, ID3D12Resource* tex, UINT64 w, UINT h) {
    if (g_pr.busy || !tex) return;
    ID3D12Device* dev = nullptr;
    if (FAILED(q->GetDevice(IID_PPV_ARGS(&dev)))) return;
    if (!g_pr.cl) {
        bool ok = SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g_pr.al))) &&
                  SUCCEEDED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_pr.al, nullptr, IID_PPV_ARGS(&g_pr.cl))) &&
                  SUCCEEDED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_pr.fe)));
        if (ok) g_pr.cl->Close(); else { Logf("VR stereo: depth probe setup failed"); dev->Release(); return; }
    }
    if (!g_pr.rb || g_pr.w != w) {
        if (g_pr.rb) g_pr.rb->Release();
        g_pr.pitch = (w * 4 + 255) & ~255ull;
        D3D12_HEAP_PROPERTIES rh = {D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC bd = {D3D12_RESOURCE_DIMENSION_BUFFER, 0, g_pr.pitch * kRows, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        if (FAILED(dev->CreateCommittedResource(&rh, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&g_pr.rb)))) { g_pr.rb = nullptr; dev->Release(); return; }
    }
    dev->Release();
    g_pr.w = w; g_pr.h = h;
    for (int k = 0; k < kRows; ++k) g_pr.rows[k] = (UINT)((k + 0.5) * h / kRows);
    if (FAILED(g_pr.al->Reset()) || FAILED(g_pr.cl->Reset(g_pr.al, nullptr))) return;
    D3D12_RESOURCE_BARRIER b = {}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition.pResource = tex; b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON; b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    g_pr.cl->ResourceBarrier(1, &b);
    for (int k = 0; k < kRows; ++k) {
        D3D12_TEXTURE_COPY_LOCATION dst = {g_pr.rb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        dst.PlacedFootprint.Offset = g_pr.pitch * k; dst.PlacedFootprint.Footprint = {DXGI_FORMAT_R32_FLOAT, (UINT)w, 1, 1, (UINT)g_pr.pitch};
        D3D12_TEXTURE_COPY_LOCATION src = {tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}; src.SubresourceIndex = 0;
        D3D12_BOX box = {0, g_pr.rows[k], 0, (UINT)w, g_pr.rows[k] + 1, 1};
        g_pr.cl->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
    }
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    g_pr.cl->ResourceBarrier(1, &b);
    if (FAILED(g_pr.cl->Close())) return;
    ID3D12CommandList* l[] = {g_pr.cl};
    q->ExecuteCommandLists(1, l);
    q->Signal(g_pr.fe, ++g_pr.v);
    g_pr.busy = true;
}
// Present thread: analyse a finished probe (A, B: reversed-Z coefficients)
void StProbeHarvest(bool linear, double A, double B) {
    if (!g_pr.busy || g_pr.fe->GetCompletedValue() < g_pr.v) return;
    g_pr.busy = false;
    float* m = nullptr; D3D12_RANGE rr = {0, (SIZE_T)(g_pr.pitch * kRows)};
    if (FAILED(g_pr.rb->Map(0, &rr, (void**)&m)) || !m) return;
    DepthGate g; double pt[kRows][5];
    auto dist = [&](double v) { return linear ? v : (v - A > 1e-12 ? std::min(99999.0, B / (v - A)) : 99999.0); };
    for (int k = 0; k < kRows; ++k) {
        const float* r = (const float*)((const uint8_t*)m + g_pr.pitch * k);
        for (UINT64 x = 1; x < g_pr.w; x += 4) g.Add(r[x], linear, A, B);
        for (int j = 0; j < 5; ++j) pt[k][j] = dist(r[(size_t)((0.1 + 0.2 * j) * g_pr.w)]);
    }
    D3D12_RANGE nw = {0, 0}; g_pr.rb->Unmap(0, &nw);
    bool hard = false; const char* rej = g.Reject(&hard);
    std::string s = Fmt("values min %.6g max %.6g; nearer than %.2f m %.1f%%, beyond %.1f m %.1f%%, empty (sky) %.1f%%; z (m) at 10/30/50/70/90%% of the width:", g.mn, g.mx, kGateNearZ, g.Pct(g.nearN), kGateFarZ, g.Pct(g.farN), g.Pct(g.zeroN));
    for (int k : {1, 4, 6, 8}) s += Fmt(" y%u%% %.2f %.2f %.2f %.2f %.2f;", (unsigned)(100 * (k + 0.5) / kRows), pt[k][0], pt[k][1], pt[k][2], pt[k][3], pt[k][4]);
    bool flip = false, open = false; std::string why;
    {
        SrwX lk(&g_probeLock);
        g_probeText = s; g_gateAt = NowSec();
        if (rej) { ++g_gateBad; g_gateWhy = rej; } else ++g_gateGood;
        flip = g_gate.Update(g_gateAt, !rej, rej && hard);
        open = g_gate.open; why = g_gateWhy;
        if (flip && ++g_gateFlips > 40) flip = false;   // log cap
    }
    if (flip) Logf("VR stereo gate -> %s: %s", open ? "OPEN (depth plausible, stereo)" : ("CLOSED, MONO: " + why).c_str(), s.c_str());
}
void StArm(bool on) {
    if (on) { { SrwX lk(&g_pendLock); g_pendN = 0; } StResetGate(); }
    g_stVr = on; Rearm();
}
void StArmDump(bool on) { g_stDump = on; Rearm(); }
