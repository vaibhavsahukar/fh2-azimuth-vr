// hooks_d3d12.cpp - passive D3D12 device / queue / command-list tracing
#include "capture.h"
#include <unordered_map>
#include <algorithm>
#include <map>
#include <cmath>
#include <intrin.h>

static thread_local void* tl_ra = nullptr;   // caller of the current Create* call
// is a return address inside the host .exe image (vs. dxgi.dll / D3D12Core.dll internals)?
static bool IsHostCaller(void* ra) {
    static uintptr_t lo = 0, hi = 0;
    if (!lo) {
        HMODULE m = GetModuleHandleW(nullptr);
        auto dos = (const IMAGE_DOS_HEADER*)m;
        auto nt = (const IMAGE_NT_HEADERS*)((const char*)m + dos->e_lfanew);
        hi = (uintptr_t)m + nt->OptionalHeader.SizeOfImage; lo = (uintptr_t)m;
    }
    return (uintptr_t)ra >= lo && (uintptr_t)ra < hi;
}
static std::atomic<uint64_t> g_resetsHost{0}, g_eclHost{0};
static std::string Caller() { return tl_ra ? ModuleOf(tl_ra) : std::string("?"); }

// ================================================================ counters
enum { C_DRAW, C_DRAWIDX, C_DISPATCH, C_EI, C_BUNDLE, C_RB_CALLS, C_RB_N, C_EB_CALLS, C_EB_GROUPS, C_EB_N,
       C_COPYRES, C_COPYTEX, C_COPYBUF, C_RESOLVE, C_CLEAR_RT, C_CLEAR_DS, C_OM, C_RP, C_VP, C_SC, C_PSO,
       C_ROOTSIG, C_RC1, C_RCN, C_CBV, NC };
static const char* kCName[NC] = {"draw","drawIdx","dispatch","execIndirect","bundle","resBarrierCalls","resBarriers",
    "barrierCalls","barrierGroups","barriers","copyRes","copyTex","copyBuf","resolve","clearRT","clearDS","OMSetRT",
    "beginRP","setViewports","setScissors","setPSO","setGfxRootSig","root32bit1","root32bitN","rootCBV"};

static std::atomic<uint64_t> g_tot[NC];
static std::atomic<uint64_t> g_eclCalls{0}, g_listsExec{0}, g_resets{0}, g_signals{0}, g_waits{0};
static std::atomic<uint64_t> g_listsCreated{0}, g_allocsCreated{0}, g_gfxPso{0}, g_streamPso{0}, g_computePso{0},
    g_rootSigs{0}, g_fences{0}, g_descHeaps{0}, g_heaps{0}, g_rtvCreated{0}, g_dsvCreated{0};
static std::atomic<uint64_t> g_resBuf{0}, g_resTex{0}, g_resRTDS{0}, g_resFailed{0};
static std::atomic<uint64_t> g_depthFunc[10];   // PSO depth func tally (index = D3D12_COMPARISON_FUNC, 9 = depth disabled)
static std::atomic<uint32_t> g_window{1};       // summary window id (for distinct RT/DS per window)
std::atomic<uint32_t> g_frame{0};
std::atomic<bool> g_detailFrame{true};          // frames 1..3 are detail frames

static UINT g_rtvInc = 0, g_dsvInc = 0;

// ================================================================ queues
struct QInfo { void* q; int type; int idx; bool swapchain; std::atomic<uint64_t> ecl{0}, lists{0}; std::atomic<DWORD> tid{0}; };
static QInfo g_queues[32];
static std::atomic<int> g_nq{0};
static SRWLOCK g_qLock = SRWLOCK_INIT;

static QInfo* FindQueue(void* q) {
    int n = g_nq.load();
    for (int i = 0; i < n; ++i) if (g_queues[i].q == q) return &g_queues[i];
    return nullptr;
}
static QInfo* AddQueue(void* q, int type) {
    SrwX lk(&g_qLock);
    if (QInfo* e = FindQueue(q)) { e->type = type; return e; }
    int n = g_nq.load();
    if (n >= 32) return nullptr;
    g_queues[n].q = q; g_queues[n].type = type; g_queues[n].idx = n; g_queues[n].swapchain = false;
    g_nq.store(n + 1);
    return &g_queues[n];
}
std::string QueueLabel(void* q) {
    QInfo* e = FindQueue(q);
    return e ? Fmt("Q%d(%s)", e->idx, QueueTypeName(e->type)) : Fmt("Q?(%p)", q);
}
void RegisterQueueForSwapchain(void* queue, void* /*sc*/) {
    if (QInfo* e = FindQueue(queue)) e->swapchain = true;
}

// ================================================================ resources & views
static SRWLOCK g_resLock = SRWLOCK_INIT;
static std::unordered_map<void*, ResInfo*>* g_resMap = new std::unordered_map<void*, ResInfo*>();
static std::vector<ResInfo*>* g_resAll = new std::vector<ResInfo*>();

static bool SameDesc(const D3D12_RESOURCE_DESC& a, const D3D12_RESOURCE_DESC& b) {
    return a.Dimension == b.Dimension && a.Width == b.Width && a.Height == b.Height && a.DepthOrArraySize == b.DepthOrArraySize &&
           a.Format == b.Format && a.SampleDesc.Count == b.SampleDesc.Count && a.Flags == b.Flags && a.MipLevels == b.MipLevels;
}

ResInfo* RegisterResource(void* res, const D3D12_RESOURCE_DESC& d, const char* origin, bool bb) {
    SrwX lk(&g_resLock);
    auto it = g_resMap->find(res);
    if (it != g_resMap->end() && SameDesc(it->second->desc, d)) {
        if (bb) it->second->backbuffer = true;
        return it->second;
    }
    if (g_resAll->size() >= 100000) return nullptr;
    ResInfo* r = new ResInfo();
    r->id = (int)g_resAll->size() + 1;
    r->res = res; r->desc = d; r->backbuffer = bb;
    strncpy_s(r->origin, origin, _TRUNCATE);
    r->firstSeen = NowSec(); r->firstFrame = g_frame.load();
    r->lastDepthClear = std::nanf("");
    r->tableBindsSnapshot = 0;
    g_resAll->push_back(r);
    (*g_resMap)[res] = r;
    return r;
}
ResInfo* FindResource(void* res) {
    SrwS lk(&g_resLock);
    auto it = g_resMap->find(res);
    return it == g_resMap->end() ? nullptr : it->second;
}

struct View { ResInfo* ri; DXGI_FORMAT fmt; };
static SRWLOCK g_viewLock = SRWLOCK_INIT;
static std::unordered_map<SIZE_T, View>* g_views = new std::unordered_map<SIZE_T, View>();

static std::string ResShort(ResInfo* r, DXGI_FORMAT viewFmt) {
    if (!r) return "?";
    std::string s = Fmt("#%d %llux%u %s", r->id, (unsigned long long)r->desc.Width, r->desc.Height, FmtName(r->desc.Format));
    if (viewFmt != DXGI_FORMAT_UNKNOWN && viewFmt != r->desc.Format) s += Fmt("(view %s)", FmtName(viewFmt));
    if (r->desc.DepthOrArraySize > 1) s += Fmt(" arr%u", r->desc.DepthOrArraySize);
    if (r->desc.SampleDesc.Count > 1) s += Fmt(" ms%u", r->desc.SampleDesc.Count);
    if (r->backbuffer) s += " BACKBUFFER";
    return s;
}

// distinct RT/DS resources bound in the current summary window
static SRWLOCK g_winLock = SRWLOCK_INIT;
static std::vector<ResInfo*> g_winRT, g_winDS;

static void MarkBound(ResInfo* r, bool ds) {
    uint32_t w = g_window.load(std::memory_order_relaxed);
    r->lastBoundFrame.store(g_frame.load(std::memory_order_relaxed), std::memory_order_relaxed);
    if (ds) { r->dsBinds.fetch_add(1, std::memory_order_relaxed); if (r->winDS.exchange(w) != w) { SrwX lk(&g_winLock); g_winDS.push_back(r); } }
    else    { r->rtBinds.fetch_add(1, std::memory_order_relaxed); if (r->winRT.exchange(w) != w) { SrwX lk(&g_winLock); g_winRT.push_back(r); } }
}

// ================================================================ Phase 6: draws per render target (F3), only while g_countDraws
std::atomic<bool> g_countDraws{false};
struct DrawSlot { std::atomic<ResInfo*> ri{nullptr}; std::atomic<uint32_t> n{0}; };
static DrawSlot g_dc[32];
static void CountDraw(ResInfo* ri) {
    if (!ri) return;
    for (auto& d : g_dc) {
        ResInfo* cur = d.ri.load(std::memory_order_relaxed);
        if (cur == ri) { d.n.fetch_add(1, std::memory_order_relaxed); return; }
        if (!cur) { ResInfo* exp = nullptr; if (d.ri.compare_exchange_strong(exp, ri) || exp == ri) { d.n.fetch_add(1, std::memory_order_relaxed); return; } }
    }
}
// top render targets by draws since the last call (then reset); *mainDraws = draws on the most-drawn MSAA target
// whose size equals the largest target seen (the main scene), or on the most-drawn target if none is MSAA
void DrawCountsTake(std::string& out, uint32_t* mainDraws) {
    struct E { ResInfo* ri; uint32_t n; };
    std::vector<E> v;
    for (auto& d : g_dc) { ResInfo* r = d.ri.load(); if (r) v.push_back({r, d.n.exchange(0)}); }
    std::sort(v.begin(), v.end(), [](const E& a, const E& b) { return a.n > b.n; });
    uint64_t maxArea = 0;
    for (auto& e : v) maxArea = std::max<uint64_t>(maxArea, (uint64_t)e.ri->desc.Width * e.ri->desc.Height);
    *mainDraws = 0; bool found = false;
    for (auto& e : v) if (e.ri->desc.SampleDesc.Count > 1 && (uint64_t)e.ri->desc.Width * e.ri->desc.Height == maxArea) { *mainDraws = e.n; found = true; break; }
    if (!found && !v.empty()) *mainDraws = v[0].n;
    out.clear();
    for (size_t i = 0; i < v.size() && i < 4; ++i) out += Fmt("%s{%s}: %u", i ? ", " : "", ResShort(v[i].ri, DXGI_FORMAT_UNKNOWN).c_str(), v[i].n);
}

// ================================================================ per command list state
struct ListStats {
    void* list = nullptr;
    int type = -1;
    uint64_t c[NC] = {};
    bool detail = false;
    uint32_t resetFrame = 0;
    std::vector<std::string> ev;
    uint32_t evDropped = 0;
    int lastOmEv = -1;
    uint32_t drawsSinceOm = 0;
    D3D12_VIEWPORT lastVp = {};
    uint32_t id = 0;
    bool recording = false, recOverflow = false;
    std::vector<uint8_t> rec;
    std::vector<std::pair<uint32_t, uint64_t>> binds;   // Phase 3: graphics root CBV (index, VA) while g_trackBinds
    std::vector<DsSeg> segs;                             // vrhook_st2: depth buffer bound + draws, while g_stArmed
    ResInfo* rt0 = nullptr;                              // Phase 6: render target 0 currently bound (draw counting for F3)
    // vrhook_st6 (while g_vrFx): post-processing stage of the game's frame, survives Reset (one list, reset many times per frame)
    ResInfo* fxMain = nullptr; int fxStage = 0;          // 1 = tone-mapped picture drawn into fxMain, 2 = its blurred copies made: the next pass into fxMain + depth is the HUD
    bool hudOn = false, haveVp = false, haveSc = false, velRt = false; VrHudXf hud = {};
    D3D12_VIEWPORT gameVp = {}; D3D12_RECT gameSc = {}; SIZE_T velRtv = 0;   // what the game itself set
    void Clear() {
        hudOn = haveVp = haveSc = velRt = false;
        binds.clear(); segs.clear(); rt0 = nullptr;
        memset(c, 0, sizeof(c)); ev.clear(); evDropped = 0; lastOmEv = -1; drawsSinceOm = 0; lastVp = {};
        rec.clear(); recOverflow = false; recording = false;
    }
};
static SRWLOCK g_listLock = SRWLOCK_INIT;
static std::unordered_map<void*, ListStats*>* g_lists = new std::unordered_map<void*, ListStats*>();
struct TlCache { void* list; ListStats* ls; };
static thread_local TlCache tl_cache = {nullptr, nullptr};

static ListStats* LS(void* self) {
    if (tl_cache.list == self && tl_cache.ls) return tl_cache.ls;
    ListStats* ls = nullptr;
    { SrwS lk(&g_listLock); auto it = g_lists->find(self); if (it != g_lists->end()) ls = it->second; }
    if (!ls) {
        SrwX lk(&g_listLock);
        ListStats*& slot = (*g_lists)[self];
        if (!slot) { static uint32_t ids = 0; slot = new ListStats(); slot->list = self; slot->id = ++ids; }
        ls = slot;
    }
    tl_cache.list = self; tl_cache.ls = ls;
    return ls;
}

static const size_t kMaxEvPerList = 400;
static void Ev(ListStats* ls, std::string s) {
    if (ls->ev.size() < kMaxEvPerList) ls->ev.push_back(std::move(s)); else ls->evDropped++;
}
// ---- Phase 1 command recording (only for lists Reset while a dump is armed)
static const size_t kMaxRecBytes = 48u << 20;
static void Rec(ListStats* ls, uint16_t op, const void* p, size_t len) {
    if (len > 0xFFFF) return;
    if (ls->rec.size() + len + 4 > kMaxRecBytes) { ls->recOverflow = true; return; }
    size_t o = ls->rec.size();
    ls->rec.resize(o + 4 + len);
    uint16_t l = (uint16_t)len;
    memcpy(&ls->rec[o], &op, 2); memcpy(&ls->rec[o + 2], &l, 2);
    if (len) memcpy(&ls->rec[o + 4], p, len);
}
template <class T> static void RecT(ListStats* ls, uint16_t op, const T& v) { Rec(ls, op, &v, sizeof(T)); }
static void RecPtrOp(ListStats* ls, uint16_t op, void* ptr) { RecPtr r{ptr}; RecT(ls, op, r); }
static void RecConstOp(ListStats* ls, uint16_t op, UINT idx, UINT off, UINT n, const void* vals) {
    if (!vals || n > 64) return;
    uint8_t buf[sizeof(RecConst) + 64 * 4];
    RecConst h{idx, off, n}; memcpy(buf, &h, sizeof(h)); memcpy(buf + sizeof(h), vals, n * 4);
    Rec(ls, op, buf, sizeof(h) + n * 4);
}
static void RecStart(ListStats* ls, void* initialPso) {
    ls->recording = g_recMode.load();
    if (ls->recording) RecPtrOp(ls, OP_RESET, initialPso);
}
bool GetListBinds(void* list, const std::vector<std::pair<uint32_t, uint64_t>>** binds) {
    ListStats* ls = nullptr;
    { SrwS lk(&g_listLock); auto it = g_lists->find(list); if (it != g_lists->end()) ls = it->second; }
    if (!ls) return false;
    *binds = &ls->binds;
    return true;
}
bool GetListDsSegs(void* list, const std::vector<DsSeg>** segs) {
    ListStats* ls = nullptr;
    { SrwS lk(&g_listLock); auto it = g_lists->find(list); if (it != g_lists->end()) ls = it->second; }
    if (!ls) return false;
    *segs = &ls->segs;
    return true;
}
bool GetListRecording(void* list, const uint8_t** data, size_t* len, int* type, uint32_t* id, bool* overflow) {
    ListStats* ls = nullptr;
    { SrwS lk(&g_listLock); auto it = g_lists->find(list); if (it != g_lists->end()) ls = it->second; }
    if (!ls || !ls->recording) return false;
    *data = ls->rec.data(); *len = ls->rec.size(); *type = ls->type; *id = ls->id; *overflow = ls->recOverflow;
    return true;
}

// ================================================================ vrhook_st6: HUD placement + motion blur off (docs\vr.md phase 13)
// Pass order at the end of a game frame (2560x1440, detail frames of 2026-12-21): motion vectors (R16G16_FLOAT, half size, one
// draw, only while driving) -> tone mapping into a R10G10B10A2_TYPELESS target without depth -> overlays into it with depth ->
// small R8G8B8A8 blur copies of it -> HUD into it with depth -> final copies into other targets.
void VrNoteBlurClear();
static thread_local bool tl_fx = false;                  // our own calls pass the hooks untouched
struct FxSelf { FxSelf() { tl_fx = true; } ~FxSelf() { tl_fx = false; } };
static D3D12_VIEWPORT HudVp(const VrHudXf& x, D3D12_VIEWPORT v) { v.TopLeftX = (float)(x.ox + v.TopLeftX * x.sx); v.TopLeftY = (float)(x.oy + v.TopLeftY * x.sy); v.Width = (float)(v.Width * x.sx); v.Height = (float)(v.Height * x.sy); return v; }
static D3D12_RECT HudSc(const VrHudXf& x, const D3D12_RECT& r) {
    auto f = [](double v) { return (LONG)(v < -32768 ? -32768 : v > 32767 ? 32767 : v); };
    if (r.right <= r.left || r.bottom <= r.top) return r;
    return {f(std::floor(x.ox + r.left * x.sx)), f(std::floor(x.oy + r.top * x.sy)), f(std::ceil(x.ox + r.right * x.sx)), f(std::ceil(x.oy + r.bottom * x.sy))};
}
static void FxTargets(ID3D12GraphicsCommandList* cl, ListStats* ls, UINT n, const SIZE_T* rt, bool ds) {   // after the game's OMSetRenderTargets
    ResInfo* r = nullptr; DXGI_FORMAT vf = DXGI_FORMAT_UNKNOWN;
    if (n == 1) { SrwS lk(&g_viewLock); auto it = g_views->find(rt[0]); if (it != g_views->end()) { r = it->second.ri; vf = it->second.fmt; } }
    bool hud = false; ls->velRt = false;
    if (r) {
        const D3D12_RESOURCE_DESC& d = r->desc; const bool ms = d.SampleDesc.Count > 1;
        if (!ds && !ms && d.Format == DXGI_FORMAT_R16G16_FLOAT && d.Width >= 256) { ls->velRt = true; ls->velRtv = rt[0]; }
        else if (!ds && !ms && d.Format == DXGI_FORMAT_R10G10B10A2_TYPELESS && d.Width >= 512) { ls->fxMain = r; ls->fxStage = 1; }
        else if (r == ls->fxMain && ds) hud = ls->fxStage == 2;
        else if (!ds && ls->fxStage == 1 && (vf == DXGI_FORMAT_R8G8B8A8_UNORM || d.Format == DXGI_FORMAT_R8G8B8A8_UNORM) && d.Width * 2 <= ls->fxMain->desc.Width) ls->fxStage = 2;
        else if (ls->fxStage && d.Width >= ls->fxMain->desc.Width && d.Height >= ls->fxMain->desc.Height) ls->fxStage = 0;   // final copy: this frame's picture is finished
    }
    if (hud) hud = VrHudTransform((double)r->desc.Width, (double)r->desc.Height, ls->hud);
    if (!hud && !ls->hudOn) return;
    ls->hudOn = hud;
    FxSelf self;   // the game may have set viewport and scissor before the target: bring both in line
    if (ls->haveVp) { D3D12_VIEWPORT v = hud ? HudVp(ls->hud, ls->gameVp) : ls->gameVp; cl->RSSetViewports(1, &v); }
    if (ls->haveSc) { D3D12_RECT q = hud ? HudSc(ls->hud, ls->gameSc) : ls->gameSc; cl->RSSetScissorRects(1, &q); }
}
static void FxAfterDraw(ID3D12GraphicsCommandList* cl, ListStats* ls) {   // the motion vectors were just drawn (target still bound, RENDER_TARGET state)
    if (!ls->velRt || !g_vrNoBlur.load(std::memory_order_relaxed)) return;
    FxSelf self; const float zero[4] = {0, 0, 0, 0}; D3D12_CPU_DESCRIPTOR_HANDLE h; h.ptr = ls->velRtv;
    cl->ClearRenderTargetView(h, zero, 0, nullptr); VrNoteBlurClear();
}

static void CloseOmEvent(ListStats* ls) {
    if (ls->lastOmEv >= 0 && ls->lastOmEv < (int)ls->ev.size())
        ls->ev[ls->lastOmEv] += Fmt("  -> draws=%u", ls->drawsSinceOm);
    ls->lastOmEv = -1; ls->drawsSinceOm = 0;
}

// ================================================================ hook objects
#define SH(n, s) SlotHook n{s, {}, {}, 0}
SH(H_CreateCommandQueue, "ID3D12Device::CreateCommandQueue");
SH(H_CreateCommandAllocator, "ID3D12Device::CreateCommandAllocator");
SH(H_CreateGraphicsPipelineState, "ID3D12Device::CreateGraphicsPipelineState");
SH(H_CreateComputePipelineState, "ID3D12Device::CreateComputePipelineState");
SH(H_CreateCommandList, "ID3D12Device::CreateCommandList");
SH(H_CreateDescriptorHeap, "ID3D12Device::CreateDescriptorHeap");
SH(H_CreateRootSignature, "ID3D12Device::CreateRootSignature");
SH(H_CreateRenderTargetView, "ID3D12Device::CreateRenderTargetView");
SH(H_CreateDepthStencilView, "ID3D12Device::CreateDepthStencilView");
SH(H_CreateCommittedResource, "ID3D12Device::CreateCommittedResource");
SH(H_CreateHeap, "ID3D12Device::CreateHeap");
SH(H_CreatePlacedResource, "ID3D12Device::CreatePlacedResource");
SH(H_CreateReservedResource, "ID3D12Device::CreateReservedResource");
SH(H_CreateFence, "ID3D12Device::CreateFence");
SH(H_CreatePipelineState, "ID3D12Device2::CreatePipelineState");
SH(H_CreateCommandList1, "ID3D12Device4::CreateCommandList1");
SH(H_CreateCommittedResource1, "ID3D12Device4::CreateCommittedResource1");
SH(H_CreateReservedResource1, "ID3D12Device4::CreateReservedResource1");
SH(H_CreateCommittedResource2, "ID3D12Device8::CreateCommittedResource2");
SH(H_CreatePlacedResource1, "ID3D12Device8::CreatePlacedResource1");
SH(H_CreateCommittedResource3, "ID3D12Device10::CreateCommittedResource3");
SH(H_CreatePlacedResource2, "ID3D12Device10::CreatePlacedResource2");
SH(H_CreateReservedResource2, "ID3D12Device10::CreateReservedResource2");
SH(H_ExecuteCommandLists, "ID3D12CommandQueue::ExecuteCommandLists");
SH(H_Signal, "ID3D12CommandQueue::Signal");
SH(H_Wait, "ID3D12CommandQueue::Wait");
SH(H_CL_QI, "ID3D12GraphicsCommandList::QueryInterface");
SH(H_Reset, "ID3D12GraphicsCommandList::Reset");
SH(H_DrawInstanced, "ID3D12GraphicsCommandList::DrawInstanced");
SH(H_DrawIndexedInstanced, "ID3D12GraphicsCommandList::DrawIndexedInstanced");
SH(H_Dispatch, "ID3D12GraphicsCommandList::Dispatch");
SH(H_CopyBufferRegion, "ID3D12GraphicsCommandList::CopyBufferRegion");
SH(H_CopyTextureRegion, "ID3D12GraphicsCommandList::CopyTextureRegion");
SH(H_CopyResource, "ID3D12GraphicsCommandList::CopyResource");
SH(H_ResolveSubresource, "ID3D12GraphicsCommandList::ResolveSubresource");
SH(H_RSSetViewports, "ID3D12GraphicsCommandList::RSSetViewports");
SH(H_RSSetScissorRects, "ID3D12GraphicsCommandList::RSSetScissorRects");
SH(H_SetPipelineState, "ID3D12GraphicsCommandList::SetPipelineState");
SH(H_ResourceBarrier, "ID3D12GraphicsCommandList::ResourceBarrier");
SH(H_ExecuteBundle, "ID3D12GraphicsCommandList::ExecuteBundle");
SH(H_SetGraphicsRootSignature, "ID3D12GraphicsCommandList::SetGraphicsRootSignature");
SH(H_SetGraphicsRoot32BitConstant, "ID3D12GraphicsCommandList::SetGraphicsRoot32BitConstant");
SH(H_SetGraphicsRoot32BitConstants, "ID3D12GraphicsCommandList::SetGraphicsRoot32BitConstants");
SH(H_SetGraphicsRootConstantBufferView, "ID3D12GraphicsCommandList::SetGraphicsRootConstantBufferView");
SH(H_OMSetRenderTargets, "ID3D12GraphicsCommandList::OMSetRenderTargets");
SH(H_ClearDepthStencilView, "ID3D12GraphicsCommandList::ClearDepthStencilView");
SH(H_ClearRenderTargetView, "ID3D12GraphicsCommandList::ClearRenderTargetView");
SH(H_ExecuteIndirect, "ID3D12GraphicsCommandList::ExecuteIndirect");
SH(H_BeginRenderPass, "ID3D12GraphicsCommandList4::BeginRenderPass");
SH(H_Barrier, "ID3D12GraphicsCommandList7::Barrier");
SH(H_IASetPrimitiveTopology, "ID3D12GraphicsCommandList::IASetPrimitiveTopology");
SH(H_IASetVertexBuffers, "ID3D12GraphicsCommandList::IASetVertexBuffers");
SH(H_IASetIndexBuffer, "ID3D12GraphicsCommandList::IASetIndexBuffer");
SH(H_SetDescriptorHeaps, "ID3D12GraphicsCommandList::SetDescriptorHeaps");
SH(H_SetComputeRootSignature, "ID3D12GraphicsCommandList::SetComputeRootSignature");
SH(H_SetComputeRootDescriptorTable, "ID3D12GraphicsCommandList::SetComputeRootDescriptorTable");
SH(H_SetGraphicsRootDescriptorTable, "ID3D12GraphicsCommandList::SetGraphicsRootDescriptorTable");
SH(H_SetComputeRoot32BitConstant, "ID3D12GraphicsCommandList::SetComputeRoot32BitConstant");
SH(H_SetComputeRoot32BitConstants, "ID3D12GraphicsCommandList::SetComputeRoot32BitConstants");
SH(H_SetComputeRootConstantBufferView, "ID3D12GraphicsCommandList::SetComputeRootConstantBufferView");
SH(H_SetComputeRootShaderResourceView, "ID3D12GraphicsCommandList::SetComputeRootShaderResourceView");
SH(H_SetGraphicsRootShaderResourceView, "ID3D12GraphicsCommandList::SetGraphicsRootShaderResourceView");
SH(H_SetComputeRootUnorderedAccessView, "ID3D12GraphicsCommandList::SetComputeRootUnorderedAccessView");
SH(H_SetGraphicsRootUnorderedAccessView, "ID3D12GraphicsCommandList::SetGraphicsRootUnorderedAccessView");
SH(H_EndRenderPass, "ID3D12GraphicsCommandList4::EndRenderPass");

static void HookQueue(ID3D12CommandQueue* q);
static void HookCommandList(IUnknown* obj, const char* why);
static void HookPsoObject(void* pso);

// ================================================================ device: queues, lists, allocators
static void PostCreateQueue(const D3D12_COMMAND_QUEUE_DESC* d, REFIID r, void** pp, HRESULT hr) {
    void* q = (SUCCEEDED(hr) && pp) ? *pp : nullptr;
    QInfo* qi = nullptr;
    if (q && d) qi = AddQueue(q, d->Type);
    Logf("CreateCommandQueue hr=0x%08lX type=%s priority=%d flags=0x%X node=0x%X riid=%s -> %p %s",
         hr, d ? QueueTypeName(d->Type) : "?", d ? d->Priority : -1, d ? d->Flags : 0, d ? d->NodeMask : 0,
         IidName(r).c_str(), q, qi ? Fmt("= Q%d caller=%s", qi->idx, Caller().c_str()).c_str() : "");
    if (q) {
        ID3D12CommandQueue* cq = nullptr;
        if (SUCCEEDED(((IUnknown*)q)->QueryInterface(__uuidof(ID3D12CommandQueue), (void**)&cq)) && cq) {
            HookQueue(cq); cq->Release();
        }
    }
}
template <int K> HRESULT STDMETHODCALLTYPE D_CreateCommandQueue(ID3D12Device* s, const D3D12_COMMAND_QUEUE_DESC* d, REFIID r, void** pp) {
    void* ra = _ReturnAddress();
    HRESULT hr = ORIG(H_CreateCommandQueue, D_CreateCommandQueue)(s, d, r, pp);
    Guard([&] { tl_ra = ra; PostCreateQueue(d, r, pp, hr); });
    return hr;
}

template <int K> HRESULT STDMETHODCALLTYPE D_CreateCommandAllocator(ID3D12Device* s, D3D12_COMMAND_LIST_TYPE t, REFIID r, void** pp) {
    void* ra = _ReturnAddress();
    HRESULT hr = ORIG(H_CreateCommandAllocator, D_CreateCommandAllocator)(s, t, r, pp);
    Guard([&] { tl_ra = ra;
        uint64_t n = ++g_allocsCreated;
        if (n <= 40) Logf("CreateCommandAllocator #%llu type=%s hr=0x%08lX -> %p caller=%s", n, QueueTypeName(t), hr, (SUCCEEDED(hr) && pp) ? *pp : nullptr, Caller().c_str());
        else if (n == 41) Logf("CreateCommandAllocator: further calls only counted");
    });
    return hr;
}

static SRWLOCK g_riidLock = SRWLOCK_INIT;
struct RiidSeen { const char* how; IID iid; };
static std::vector<RiidSeen>* g_riidSeen = new std::vector<RiidSeen>();
static void NoteListRiid(const char* how, REFIID r, HRESULT hr) {
    {
        SrwX lk(&g_riidLock);
        for (auto& e : *g_riidSeen) if (e.how == how && InlineIsEqualGUID(e.iid, r)) return;
        if (g_riidSeen->size() > 200) return;
        g_riidSeen->push_back({how, r});
    }
    Logf("command list interface requested via %s: %s (hr=0x%08lX) [first occurrence]", how, IidName(r).c_str(), hr);
}

static void PostCreateList(const char* api, UINT node, D3D12_COMMAND_LIST_TYPE t, UINT flags, REFIID r, void** pp, HRESULT hr, bool open, void* pso) {
    uint64_t n = ++g_listsCreated;
    void* obj = (SUCCEEDED(hr) && pp) ? *pp : nullptr;
    if (n <= 80) Logf("%s #%llu type=%s node=0x%X flags=0x%X riid=%s hr=0x%08lX -> %p (%s) caller=%s", api, n, QueueTypeName(t), node, flags,
                      IidName(r).c_str(), hr, obj, open ? "created open/recording" : "created closed", Caller().c_str());
    else if (n == 81) Logf("%s: further command list creations only counted", api);
    NoteListRiid(api, r, hr);
    if (!obj || g_light) return;   // light mode: no command-list hooks at all
    HookCommandList((IUnknown*)obj, api);
    ListStats* ls = LS(obj);
    ls->Clear(); ls->type = t; ls->detail = g_detailFrame.load(); ls->resetFrame = g_frame.load();
    if (open) RecStart(ls, pso);
}
template <int K> HRESULT STDMETHODCALLTYPE D_CreateCommandList(ID3D12Device* s, UINT node, D3D12_COMMAND_LIST_TYPE t, ID3D12CommandAllocator* a, ID3D12PipelineState* p, REFIID r, void** pp) {
    void* ra = _ReturnAddress();
    HRESULT hr = ORIG(H_CreateCommandList, D_CreateCommandList)(s, node, t, a, p, r, pp);
    Guard([&] { tl_ra = ra; PostCreateList("CreateCommandList", node, t, 0, r, pp, hr, true, p); });
    return hr;
}
template <int K> HRESULT STDMETHODCALLTYPE D_CreateCommandList1(ID3D12Device4* s, UINT node, D3D12_COMMAND_LIST_TYPE t, D3D12_COMMAND_LIST_FLAGS f, REFIID r, void** pp) {
    void* ra = _ReturnAddress();
    HRESULT hr = ORIG(H_CreateCommandList1, D_CreateCommandList1)(s, node, t, f, r, pp);
    Guard([&] { tl_ra = ra; PostCreateList("CreateCommandList1", node, t, f, r, pp, hr, false, nullptr); });
    return hr;
}

template <int K> HRESULT STDMETHODCALLTYPE D_CreateDescriptorHeap(ID3D12Device* s, const D3D12_DESCRIPTOR_HEAP_DESC* d, REFIID r, void** pp) {
    void* ra = _ReturnAddress();
    HRESULT hr = ORIG(H_CreateDescriptorHeap, D_CreateDescriptorHeap)(s, d, r, pp);
    Guard([&] { tl_ra = ra;
        static const char* tn[] = {"CBV_SRV_UAV","SAMPLER","RTV","DSV"};
        uint64_t n = ++g_descHeaps;
        if (!g_light && d && SUCCEEDED(hr) && pp && *pp && InlineIsEqualGUID(r, __uuidof(ID3D12DescriptorHeap))) CapRegisterHeap((ID3D12DescriptorHeap*)*pp, *d, s);
        if (n <= 200 && d) Logf("CreateDescriptorHeap #%llu type=%s num=%u flags=%s hr=0x%08lX -> %p caller=%s", n,
                                (unsigned)d->Type < 4 ? tn[d->Type] : "?", d->NumDescriptors,
                                (d->Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) ? "SHADER_VISIBLE" : "none", hr, (SUCCEEDED(hr) && pp) ? *pp : nullptr, Caller().c_str());
    });
    return hr;
}

template <int K> HRESULT STDMETHODCALLTYPE D_CreateHeap(ID3D12Device* s, const D3D12_HEAP_DESC* d, REFIID r, void** pp) {
    void* ra = _ReturnAddress();
    HRESULT hr = ORIG(H_CreateHeap, D_CreateHeap)(s, d, r, pp);
    Guard([&] { tl_ra = ra;
        uint64_t n = ++g_heaps;
        if (n <= 60 && d) Logf("CreateHeap #%llu size=%llu (%.1f MB) type=%s align=%llu flags=0x%X hr=0x%08lX", n,
                               (unsigned long long)d->SizeInBytes, d->SizeInBytes / 1048576.0, HeapTypeName(d->Properties.Type),
                               (unsigned long long)d->Alignment, d->Flags, hr);
    });
    return hr;
}

template <int K> HRESULT STDMETHODCALLTYPE D_CreateRootSignature(ID3D12Device* s, UINT node, const void* b, SIZE_T sz, REFIID r, void** pp) {
    void* ra = _ReturnAddress();
    HRESULT hr = ORIG(H_CreateRootSignature, D_CreateRootSignature)(s, node, b, sz, r, pp);
    Guard([&] { tl_ra = ra; uint64_t n = ++g_rootSigs; if (n <= 10) Logf("CreateRootSignature #%llu blob=%zu bytes hr=0x%08lX", n, (size_t)sz, hr);
        if (!g_light && SUCCEEDED(hr) && pp && *pp) CapRegisterRootSig(*pp, b, sz); });
    return hr;
}
template <int K> HRESULT STDMETHODCALLTYPE D_CreateFence(ID3D12Device* s, UINT64 v, D3D12_FENCE_FLAGS f, REFIID r, void** pp) {
    void* ra = _ReturnAddress();
    HRESULT hr = ORIG(H_CreateFence, D_CreateFence)(s, v, f, r, pp);
    Guard([&] { tl_ra = ra; uint64_t n = ++g_fences; if (n <= 20) Logf("CreateFence #%llu initial=%llu flags=0x%X hr=0x%08lX -> %p caller=%s", n, (unsigned long long)v, f, hr, (SUCCEEDED(hr) && pp) ? *pp : nullptr, Caller().c_str()); });
    return hr;
}

// ================================================================ device: pipeline states
static const char* CmpName(int f) {
    static const char* n[] = {"NONE","NEVER","LESS","EQUAL","LESS_EQUAL","GREATER","NOT_EQUAL","GREATER_EQUAL","ALWAYS"};
    return (unsigned)f < 9 ? n[f] : "?";
}
struct PsoInfo {
    bool haveDS = false; BOOL depthEnable = FALSE; int depthWrite = -1; int depthFunc = 0; BOOL stencil = FALSE;
    UINT numRT = 0; DXGI_FORMAT rt[8] = {}; DXGI_FORMAT dsv = DXGI_FORMAT_UNKNOWN; UINT samples = 0;
    int cull = 0; BOOL ccw = FALSE; int topo = 0; UINT viewInstances = 0; bool cs = false; bool ms = false;
    SIZE_T vs = 0, ps = 0;
    PsoShaders sh = {};
};
static std::string PsoStr(const PsoInfo& p) {
    std::string rts;
    for (UINT i = 0; i < p.numRT && i < 8; ++i) rts += Fmt("%s%s", i ? "," : "", FmtName(p.rt[i]));
    return Fmt("RTs=%u[%s] DSV=%s samples=%u depth=%s write=%d func=%s stencil=%d cull=%d ccw=%d topo=%d vs=%zu ps=%zu%s%s%s",
               p.numRT, rts.c_str(), FmtName(p.dsv), p.samples, p.haveDS ? (p.depthEnable ? "on" : "off") : "default",
               p.depthWrite, CmpName(p.depthFunc), (int)p.stencil, p.cull, (int)p.ccw, p.topo, p.vs, p.ps,
               p.viewInstances ? Fmt(" VIEW_INSTANCING=%u", p.viewInstances).c_str() : "", p.cs ? " COMPUTE" : "", p.ms ? " MESH" : "");
}
static void TallyPso(const PsoInfo& p) {
    if (p.cs) return;
    bool en = p.haveDS ? !!p.depthEnable : true;   // D3D12 default: depth enabled, LESS
    int f = p.haveDS ? p.depthFunc : D3D12_COMPARISON_FUNC_LESS;
    if (!en) g_depthFunc[9]++; else if ((unsigned)f < 9) g_depthFunc[f]++;
}

// shared by CreateGraphicsPipelineState and ID3D12PipelineLibrary::LoadGraphicsPipeline
static std::string RegisterGfxDesc(const D3D12_GRAPHICS_PIPELINE_STATE_DESC* d, void* pso) {
    PsoInfo p; p.haveDS = true; p.depthEnable = d->DepthStencilState.DepthEnable; p.depthWrite = d->DepthStencilState.DepthWriteMask;
        p.depthFunc = d->DepthStencilState.DepthFunc; p.stencil = d->DepthStencilState.StencilEnable; p.numRT = d->NumRenderTargets;
        for (int i = 0; i < 8; ++i) p.rt[i] = d->RTVFormats[i];
        p.dsv = d->DSVFormat; p.samples = d->SampleDesc.Count; p.cull = d->RasterizerState.CullMode; p.ccw = d->RasterizerState.FrontCounterClockwise;
        p.topo = d->PrimitiveTopologyType; p.vs = d->VS.BytecodeLength; p.ps = d->PS.BytecodeLength;
        TallyPso(p);
        if (!g_light && pso) {
            p.sh.vs = d->VS; p.sh.ps = d->PS; p.sh.ds = d->DS; p.sh.hs = d->HS; p.sh.gs = d->GS; p.sh.rootSig = d->pRootSignature; p.sh.topo = d->PrimitiveTopologyType;
            CapRegisterPso(pso, false, p.sh, PsoStr(p));
        }
        return PsoStr(p);
}
template <int K> HRESULT STDMETHODCALLTYPE D_CreateGraphicsPipelineState(ID3D12Device* s, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* d, REFIID r, void** pp) {
    void* ra = _ReturnAddress();
    HRESULT hr = ORIG(H_CreateGraphicsPipelineState, D_CreateGraphicsPipelineState)(s, d, r, pp);
    Guard([&] { tl_ra = ra;
        uint64_t n = ++g_gfxPso;
        if (!d) return;
        std::string desc = RegisterGfxDesc(d, (SUCCEEDED(hr) && pp) ? *pp : nullptr);
        if (SUCCEEDED(hr) && pp && *pp) HookPsoObject(*pp);
        if (n <= 40) Logf("CreateGraphicsPipelineState #%llu hr=0x%08lX %s", n, hr, desc.c_str());
    });
    return hr;
}
template <int K> HRESULT STDMETHODCALLTYPE D_CreateComputePipelineState(ID3D12Device* s, const D3D12_COMPUTE_PIPELINE_STATE_DESC* d, REFIID r, void** pp) {
    void* ra = _ReturnAddress();
    HRESULT hr = ORIG(H_CreateComputePipelineState, D_CreateComputePipelineState)(s, d, r, pp);
    Guard([&] { tl_ra = ra; uint64_t n = ++g_computePso; if (n <= 5) Logf("CreateComputePipelineState #%llu hr=0x%08lX", n, hr);
        if (!g_light && d && SUCCEEDED(hr) && pp && *pp) { PsoShaders sh = {}; sh.cs = d->CS; sh.rootSig = d->pRootSignature; CapRegisterPso(*pp, true, sh, "compute"); } });
    return hr;
}

// Pipeline state stream parsing (read only, bounded by SizeInBytes). Layout per subobject is
// struct alignas(void*) { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type; Inner value; } as in d3dx12.h.
#pragma warning(disable : 4324)   // padding due to alignas is exactly the layout we want to mirror
template <class T> struct alignas(void*) SO { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t; T v; };
#define SOI(T) { offsetof(SO<T>, v), sizeof(SO<T>) }
struct SoLayout { size_t off, size; };
static bool StreamLayout(int type, SoLayout& L) {
    switch (type) {
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE: L = SOI(ID3D12RootSignature*); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS:
        L = SOI(D3D12_SHADER_BYTECODE); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT: L = SOI(D3D12_STREAM_OUTPUT_DESC); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND: L = SOI(D3D12_BLEND_DESC); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK: L = SOI(UINT); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER: L = SOI(D3D12_RASTERIZER_DESC); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL: L = SOI(D3D12_DEPTH_STENCIL_DESC); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT: L = SOI(D3D12_INPUT_LAYOUT_DESC); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE: L = SOI(D3D12_INDEX_BUFFER_STRIP_CUT_VALUE); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY: L = SOI(D3D12_PRIMITIVE_TOPOLOGY_TYPE); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS: L = SOI(D3D12_RT_FORMAT_ARRAY); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT: L = SOI(DXGI_FORMAT); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC: L = SOI(DXGI_SAMPLE_DESC); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK: L = SOI(D3D12_NODE_MASK); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO: L = SOI(D3D12_CACHED_PIPELINE_STATE); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS: L = SOI(D3D12_PIPELINE_STATE_FLAGS); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1: L = SOI(D3D12_DEPTH_STENCIL_DESC1); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING: L = SOI(D3D12_VIEW_INSTANCING_DESC); return true;
    default: return false;
    }
}
static std::string ParseStream(const D3D12_PIPELINE_STATE_STREAM_DESC* d, PsoInfo& p) {
    const char* b = (const char*)d->pPipelineStateSubobjectStream;
    size_t size = d->SizeInBytes, off = 0;
    p.samples = 1;
    while (off + sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE) <= size) {
        int t = *(const D3D12_PIPELINE_STATE_SUBOBJECT_TYPE*)(b + off);
        SoLayout L;
        if (!StreamLayout(t, L)) return Fmt(" (stream parse stopped at unknown subobject type %d)", t);
        if (off + L.size > size) return " (stream truncated)";
        const char* v = b + off + L.off;
        switch (t) {
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL: { auto& x = *(const D3D12_DEPTH_STENCIL_DESC*)v;
            p.haveDS = true; p.depthEnable = x.DepthEnable; p.depthWrite = x.DepthWriteMask; p.depthFunc = x.DepthFunc; p.stencil = x.StencilEnable; break; }
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1: { auto& x = *(const D3D12_DEPTH_STENCIL_DESC1*)v;
            p.haveDS = true; p.depthEnable = x.DepthEnable; p.depthWrite = x.DepthWriteMask; p.depthFunc = x.DepthFunc; p.stencil = x.StencilEnable; break; }
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS: { auto& x = *(const D3D12_RT_FORMAT_ARRAY*)v;
            p.numRT = x.NumRenderTargets; for (int i = 0; i < 8; ++i) p.rt[i] = x.RTFormats[i]; break; }
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT: p.dsv = *(const DXGI_FORMAT*)v; break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC: p.samples = ((const DXGI_SAMPLE_DESC*)v)->Count; break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER: { auto& x = *(const D3D12_RASTERIZER_DESC*)v; p.cull = x.CullMode; p.ccw = x.FrontCounterClockwise; break; }
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY: p.topo = *(const int*)v; break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING: p.viewInstances = ((const D3D12_VIEW_INSTANCING_DESC*)v)->ViewInstanceCount; break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS: p.sh.vs = *(const D3D12_SHADER_BYTECODE*)v; p.vs = p.sh.vs.BytecodeLength; break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS: p.sh.ps = *(const D3D12_SHADER_BYTECODE*)v; p.ps = p.sh.ps.BytecodeLength; break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS: p.sh.ds = *(const D3D12_SHADER_BYTECODE*)v; break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS: p.sh.hs = *(const D3D12_SHADER_BYTECODE*)v; break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS: p.sh.gs = *(const D3D12_SHADER_BYTECODE*)v; break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS: p.sh.as = *(const D3D12_SHADER_BYTECODE*)v; break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS: p.sh.cs = *(const D3D12_SHADER_BYTECODE*)v; p.cs = true; break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS: p.sh.ms = *(const D3D12_SHADER_BYTECODE*)v; p.ms = true; break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE: p.sh.rootSig = *(void* const*)v; break;
        }
        off += L.size;
    }
    return "";
}
template <int K> HRESULT STDMETHODCALLTYPE D_CreatePipelineState(ID3D12Device2* s, const D3D12_PIPELINE_STATE_STREAM_DESC* d, REFIID r, void** pp) {
    void* ra = _ReturnAddress();
    HRESULT hr = ORIG(H_CreatePipelineState, D_CreatePipelineState)(s, d, r, pp);
    Guard([&] { tl_ra = ra;
        uint64_t n = ++g_streamPso;
        if (!d || !d->pPipelineStateSubobjectStream) return;
        PsoInfo p;
        std::string note = ParseStream(d, p);
        if (note.empty()) TallyPso(p);
        if (!g_light && SUCCEEDED(hr) && pp && *pp) { p.sh.topo = p.topo; CapRegisterPso(*pp, p.cs, p.sh, PsoStr(p) + note); }
        if (n <= 40) Logf("CreatePipelineState(stream) #%llu %zu bytes hr=0x%08lX %s%s", n, (size_t)d->SizeInBytes, hr, PsoStr(p).c_str(), note.c_str());
    });
    return hr;
}

// ================================================================ pipeline libraries (Azimuth's PSOs do not come from CreateGraphicsPipelineState)
SH(H_CreatePipelineLibrary, "ID3D12Device1::CreatePipelineLibrary");
SH(H_LibStore, "ID3D12PipelineLibrary::StorePipeline");
SH(H_LibLoadGfx, "ID3D12PipelineLibrary::LoadGraphicsPipeline");
SH(H_LibLoadCompute, "ID3D12PipelineLibrary::LoadComputePipeline");
SH(H_LibSerSize, "ID3D12PipelineLibrary::GetSerializedSize");
SH(H_LibSerialize, "ID3D12PipelineLibrary::Serialize");
SH(H_LibLoadStream, "ID3D12PipelineLibrary1::LoadPipeline");
SH(H_PsoCachedBlob, "ID3D12PipelineState::GetCachedBlob");
static std::atomic<uint64_t> g_libCreated{0}, g_libStore{0}, g_libLoadOk{0}, g_libLoadMiss{0}, g_libSerialize{0}, g_cachedBlob{0};
static void HookPsoObject(void* pso);
template <int K> HRESULT STDMETHODCALLTYPE D_LibStore(ID3D12PipelineLibrary* s, LPCWSTR name, ID3D12PipelineState* pso) {
    HRESULT hr = ORIG(H_LibStore, D_LibStore)(s, name, pso);
    Guard([&] { uint64_t n = ++g_libStore; if (n <= 20) Logf("PipelineLibrary::StorePipeline #%llu name=%ls pso=%p hr=0x%08lX", n, name ? name : L"(null)", (void*)pso, hr); });
    return hr;
}
static void NoteLoad(const char* what, LPCWSTR name, HRESULT hr, void* pso, const std::string& desc) {
    uint64_t n = SUCCEEDED(hr) ? ++g_libLoadOk : ++g_libLoadMiss;
    if (n <= 25) Logf("PipelineLibrary::%s %s #%llu name=%ls hr=0x%08lX -> %p %s", what, SUCCEEDED(hr) ? "hit" : "miss", n, name ? name : L"(null)", hr, pso, desc.c_str());
    if (pso) HookPsoObject(pso);
}
template <int K> HRESULT STDMETHODCALLTYPE D_LibLoadGfx(ID3D12PipelineLibrary* s, LPCWSTR name, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* d, REFIID r, void** pp) {
    HRESULT hr = ORIG(H_LibLoadGfx, D_LibLoadGfx)(s, name, d, r, pp);
    Guard([&] {
        void* pso = (SUCCEEDED(hr) && pp) ? *pp : nullptr;
        std::string desc = d ? RegisterGfxDesc(d, pso) : "";
        NoteLoad("LoadGraphicsPipeline", name, hr, pso, desc);
    });
    return hr;
}
template <int K> HRESULT STDMETHODCALLTYPE D_LibLoadCompute(ID3D12PipelineLibrary* s, LPCWSTR name, const D3D12_COMPUTE_PIPELINE_STATE_DESC* d, REFIID r, void** pp) {
    HRESULT hr = ORIG(H_LibLoadCompute, D_LibLoadCompute)(s, name, d, r, pp);
    Guard([&] {
        void* pso = (SUCCEEDED(hr) && pp) ? *pp : nullptr;
        if (pso && d && !g_light) { PsoShaders sh = {}; sh.cs = d->CS; sh.rootSig = d->pRootSignature; CapRegisterPso(pso, true, sh, "compute(library)"); }
        NoteLoad("LoadComputePipeline", name, hr, pso, "compute");
    });
    return hr;
}
template <int K> HRESULT STDMETHODCALLTYPE D_LibLoadStream(ID3D12PipelineLibrary1* s, LPCWSTR name, const D3D12_PIPELINE_STATE_STREAM_DESC* d, REFIID r, void** pp) {
    HRESULT hr = ORIG(H_LibLoadStream, D_LibLoadStream)(s, name, d, r, pp);
    Guard([&] {
        void* pso = (SUCCEEDED(hr) && pp) ? *pp : nullptr;
        std::string desc;
        if (d && d->pPipelineStateSubobjectStream) {
            PsoInfo p; std::string note = ParseStream(d, p);
            desc = PsoStr(p) + note;
            if (pso && !g_light) { p.sh.topo = p.topo; CapRegisterPso(pso, p.cs, p.sh, desc); }
        }
        NoteLoad("LoadPipeline(stream)", name, hr, pso, desc);
    });
    return hr;
}
template <int K> SIZE_T STDMETHODCALLTYPE D_LibSerSize(ID3D12PipelineLibrary* s) {
    SIZE_T n = ORIG(H_LibSerSize, D_LibSerSize)(s);
    Guard([&] { static std::atomic<int> c{0}; if (++c <= 5) Logf("PipelineLibrary::GetSerializedSize -> %zu bytes", (size_t)n); });
    return n;
}
template <int K> HRESULT STDMETHODCALLTYPE D_LibSerialize(ID3D12PipelineLibrary* s, void* data, SIZE_T size) {
    HRESULT hr = ORIG(H_LibSerialize, D_LibSerialize)(s, data, size);
    Guard([&] { uint64_t n = ++g_libSerialize; if (n <= 5) Logf("PipelineLibrary::Serialize #%llu %zu bytes hr=0x%08lX", n, (size_t)size, hr); });
    return hr;
}
template <int K> HRESULT STDMETHODCALLTYPE D_PsoCachedBlob(ID3D12PipelineState* s, ID3DBlob** b) {
    HRESULT hr = ORIG(H_PsoCachedBlob, D_PsoCachedBlob)(s, b);
    Guard([&] { uint64_t n = ++g_cachedBlob; if (n <= 10) Logf("PipelineState::GetCachedBlob #%llu pso=%p hr=0x%08lX size=%zu", n, (void*)s, hr,
                                                               (SUCCEEDED(hr) && b && *b) ? (size_t)(*b)->GetBufferSize() : (size_t)0); });
    return hr;
}
static void HookPsoObject(void* pso) {
    SlotReq q[] = {{&H_PsoCachedBlob, g_slots.Pso_GetCachedBlob, DET4(D_PsoCachedBlob)}};
    InstallSlots("ID3D12PipelineState", *(void***)pso, q, 1);
}
static void HookLibrary(IUnknown* obj) {
    ID3D12PipelineLibrary* lib = nullptr;
    if (FAILED(obj->QueryInterface(__uuidof(ID3D12PipelineLibrary), (void**)&lib)) || !lib) return;
    std::vector<SlotReq> r = {
        {&H_LibStore, g_slots.Lib_StorePipeline, DET4(D_LibStore)},
        {&H_LibLoadGfx, g_slots.Lib_LoadGraphicsPipeline, DET4(D_LibLoadGfx)},
        {&H_LibLoadCompute, g_slots.Lib_LoadComputePipeline, DET4(D_LibLoadCompute)},
        {&H_LibSerSize, g_slots.Lib_GetSerializedSize, DET4(D_LibSerSize)},
        {&H_LibSerialize, g_slots.Lib_Serialize, DET4(D_LibSerialize)},
    };
    IUnknown* l1 = nullptr;
    if (SUCCEEDED(lib->QueryInterface(__uuidof(ID3D12PipelineLibrary1), (void**)&l1)) && l1) {
        r.push_back({&H_LibLoadStream, g_slots.Lib1_LoadPipeline, DET4(D_LibLoadStream)}); l1->Release();
    }
    InstallSlots("ID3D12PipelineLibrary", *(void***)lib, r.data(), (int)r.size());
    lib->Release();
}
template <int K> HRESULT STDMETHODCALLTYPE D_CreatePipelineLibrary(ID3D12Device1* s, const void* blob, SIZE_T len, REFIID r, void** pp) {
    void* ra = _ReturnAddress();
    HRESULT hr = ORIG(H_CreatePipelineLibrary, D_CreatePipelineLibrary)(s, blob, len, r, pp);
    Guard([&] { tl_ra = ra;
        uint64_t n = ++g_libCreated;
        std::string head;
        if (blob && len) { uint8_t b[32] = {}; size_t k = len < 32 ? len : 32; memcpy(b, blob, k); for (size_t i = 0; i < k; ++i) head += Fmt("%02x", b[i]); }
        Logf("CreatePipelineLibrary #%llu blob=%zu bytes head=%s riid=%s hr=0x%08lX -> %p caller=%s", n, (size_t)len, head.empty() ? "(empty)" : head.c_str(),
             IidName(r).c_str(), hr, (SUCCEEDED(hr) && pp) ? *pp : nullptr, Caller().c_str());
        if (SUCCEEDED(hr) && pp && *pp) HookLibrary((IUnknown*)*pp);
    });
    return hr;
}

// ================================================================ device: resources & views
static bool IsResourceIid(REFIID r) {
    return InlineIsEqualGUID(r, __uuidof(ID3D12Resource)) || InlineIsEqualGUID(r, __uuidof(ID3D12Resource1)) ||
           InlineIsEqualGUID(r, __uuidof(ID3D12Resource2));
}
static void PostRes(const char* api, const D3D12_HEAP_PROPERTIES* hp, int heapFlags, const D3D12_RESOURCE_DESC* d,
                    int stateOrLayout, bool isLayout, const D3D12_CLEAR_VALUE* cv, REFIID r, void** pp, HRESULT hr, UINT64 placedOffset) {
    if (!d) return;
    if (FAILED(hr)) g_resFailed++;
    void* res = (SUCCEEDED(hr) && pp) ? *pp : nullptr;
    bool rtds = (d->Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) != 0;
    bool buf = d->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
    uint64_t n; bool log;
    if (rtds) { n = ++g_resRTDS; log = n <= 4000; }
    else if (buf) { n = ++g_resBuf; log = n <= 100; }
    else { n = ++g_resTex; log = n <= 300; }
    ResInfo* ri = nullptr;
    if (rtds && res && IsResourceIid(r)) { ri = RegisterResource(res, *d, api, false); DdNoteResource(ri); }
    if (!g_light && buf && res && IsResourceIid(r)) {
        CapRegisterBuffer((ID3D12Resource*)res, *d, hp ? (int)hp->Type : -1);
        CapHookResource((ID3D12Resource*)res);
    }
    if (log) {
        std::string clr;
        if (cv) {
            if (d->Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) clr = Fmt(" clear=%s depth=%g stencil=%u", FmtName(cv->Format), cv->DepthStencil.Depth, cv->DepthStencil.Stencil);
            else clr = Fmt(" clear=%s (%g,%g,%g,%g)", FmtName(cv->Format), cv->Color[0], cv->Color[1], cv->Color[2], cv->Color[3]);
        }
        Logf("%s hr=0x%08lX heap=%s heapFlags=0x%X%s %s %s=%d%s -> %p%s caller=%s", api, hr, hp ? HeapTypeName(hp->Type) : "placed/reserved", heapFlags,
             placedOffset != ~0ull ? Fmt(" offset=%llu", (unsigned long long)placedOffset).c_str() : "", DescStr(*d).c_str(),
             isLayout ? "layout" : "state", stateOrLayout, clr.c_str(), res, ri ? Fmt(" (#%d)", ri->id).c_str() : "", Caller().c_str());
    } else if (n == (rtds ? 4001u : buf ? 101u : 301u)) {
        Logf("%s: further %s creations only counted", api, rtds ? "RT/DS" : buf ? "buffer" : "texture");
    }
}
#define NOOFF (~0ull)
template <int K> HRESULT STDMETHODCALLTYPE D_CreateCommittedResource(ID3D12Device* s, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS hf, const D3D12_RESOURCE_DESC* d, D3D12_RESOURCE_STATES st, const D3D12_CLEAR_VALUE* cv, REFIID r, void** pp) {
    void* ra = _ReturnAddress();
    HRESULT hr = ORIG(H_CreateCommittedResource, D_CreateCommittedResource)(s, hp, hf, d, st, cv, r, pp);
    Guard([&] { tl_ra = ra; PostRes("CreateCommittedResource", hp, hf, d, st, false, cv, r, pp, hr, NOOFF); });
    return hr;
}
template <int K> HRESULT STDMETHODCALLTYPE D_CreateCommittedResource1(ID3D12Device4* s, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS hf, const D3D12_RESOURCE_DESC* d, D3D12_RESOURCE_STATES st, const D3D12_CLEAR_VALUE* cv, ID3D12ProtectedResourceSession* ps, REFIID r, void** pp) {
    void* ra = _ReturnAddress();
    HRESULT hr = ORIG(H_CreateCommittedResource1, D_CreateCommittedResource1)(s, hp, hf, d, st, cv, ps, r, pp);
    Guard([&] { tl_ra = ra; PostRes("CreateCommittedResource1", hp, hf, d, st, false, cv, r, pp, hr, NOOFF); });
    return hr;
}
// D3D12_RESOURCE_DESC1 begins with exactly the D3D12_RESOURCE_DESC fields, so it is read through that prefix.
template <int K> HRESULT STDMETHODCALLTYPE D_CreateCommittedResource2(ID3D12Device8* s, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS hf, const D3D12_RESOURCE_DESC1* d, D3D12_RESOURCE_STATES st, const D3D12_CLEAR_VALUE* cv, ID3D12ProtectedResourceSession* ps, REFIID r, void** pp) {
    void* ra = _ReturnAddress();
    HRESULT hr = ORIG(H_CreateCommittedResource2, D_CreateCommittedResource2)(s, hp, hf, d, st, cv, ps, r, pp);
    Guard([&] { tl_ra = ra; PostRes("CreateCommittedResource2", hp, hf, (const D3D12_RESOURCE_DESC*)d, st, false, cv, r, pp, hr, NOOFF); });
    return hr;
}
template <int K> HRESULT STDMETHODCALLTYPE D_CreateCommittedResource3(ID3D12Device10* s, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS hf, const D3D12_RESOURCE_DESC1* d, D3D12_BARRIER_LAYOUT lay, const D3D12_CLEAR_VALUE* cv, ID3D12ProtectedResourceSession* ps, UINT32 nc, const DXGI_FORMAT* cf, REFIID r, void** pp) {
    void* ra = _ReturnAddress();
    HRESULT hr = ORIG(H_CreateCommittedResource3, D_CreateCommittedResource3)(s, hp, hf, d, lay, cv, ps, nc, cf, r, pp);
    Guard([&] { tl_ra = ra; PostRes("CreateCommittedResource3", hp, hf, (const D3D12_RESOURCE_DESC*)d, lay, true, cv, r, pp, hr, NOOFF); });
    return hr;
}
template <int K> HRESULT STDMETHODCALLTYPE D_CreatePlacedResource(ID3D12Device* s, ID3D12Heap* h, UINT64 off, const D3D12_RESOURCE_DESC* d, D3D12_RESOURCE_STATES st, const D3D12_CLEAR_VALUE* cv, REFIID r, void** pp) {
    void* ra = _ReturnAddress();
    HRESULT hr = ORIG(H_CreatePlacedResource, D_CreatePlacedResource)(s, h, off, d, st, cv, r, pp);
    Guard([&] { tl_ra = ra; PostRes("CreatePlacedResource", nullptr, 0, d, st, false, cv, r, pp, hr, off); });
    return hr;
}
template <int K> HRESULT STDMETHODCALLTYPE D_CreatePlacedResource1(ID3D12Device8* s, ID3D12Heap* h, UINT64 off, const D3D12_RESOURCE_DESC1* d, D3D12_RESOURCE_STATES st, const D3D12_CLEAR_VALUE* cv, REFIID r, void** pp) {
    void* ra = _ReturnAddress();
    HRESULT hr = ORIG(H_CreatePlacedResource1, D_CreatePlacedResource1)(s, h, off, d, st, cv, r, pp);
    Guard([&] { tl_ra = ra; PostRes("CreatePlacedResource1", nullptr, 0, (const D3D12_RESOURCE_DESC*)d, st, false, cv, r, pp, hr, off); });
    return hr;
}
template <int K> HRESULT STDMETHODCALLTYPE D_CreatePlacedResource2(ID3D12Device10* s, ID3D12Heap* h, UINT64 off, const D3D12_RESOURCE_DESC1* d, D3D12_BARRIER_LAYOUT lay, const D3D12_CLEAR_VALUE* cv, UINT32 nc, const DXGI_FORMAT* cf, REFIID r, void** pp) {
    void* ra = _ReturnAddress();
    HRESULT hr = ORIG(H_CreatePlacedResource2, D_CreatePlacedResource2)(s, h, off, d, lay, cv, nc, cf, r, pp);
    Guard([&] { tl_ra = ra; PostRes("CreatePlacedResource2", nullptr, 0, (const D3D12_RESOURCE_DESC*)d, lay, true, cv, r, pp, hr, off); });
    return hr;
}
template <int K> HRESULT STDMETHODCALLTYPE D_CreateReservedResource(ID3D12Device* s, const D3D12_RESOURCE_DESC* d, D3D12_RESOURCE_STATES st, const D3D12_CLEAR_VALUE* cv, REFIID r, void** pp) {
    void* ra = _ReturnAddress();
    HRESULT hr = ORIG(H_CreateReservedResource, D_CreateReservedResource)(s, d, st, cv, r, pp);
    Guard([&] { tl_ra = ra; PostRes("CreateReservedResource", nullptr, 0, d, st, false, cv, r, pp, hr, NOOFF); });
    return hr;
}
template <int K> HRESULT STDMETHODCALLTYPE D_CreateReservedResource1(ID3D12Device4* s, const D3D12_RESOURCE_DESC* d, D3D12_RESOURCE_STATES st, const D3D12_CLEAR_VALUE* cv, ID3D12ProtectedResourceSession* ps, REFIID r, void** pp) {
    void* ra = _ReturnAddress();
    HRESULT hr = ORIG(H_CreateReservedResource1, D_CreateReservedResource1)(s, d, st, cv, ps, r, pp);
    Guard([&] { tl_ra = ra; PostRes("CreateReservedResource1", nullptr, 0, d, st, false, cv, r, pp, hr, NOOFF); });
    return hr;
}
template <int K> HRESULT STDMETHODCALLTYPE D_CreateReservedResource2(ID3D12Device10* s, const D3D12_RESOURCE_DESC* d, D3D12_BARRIER_LAYOUT lay, const D3D12_CLEAR_VALUE* cv, ID3D12ProtectedResourceSession* ps, UINT32 nc, const DXGI_FORMAT* cf, REFIID r, void** pp) {
    void* ra = _ReturnAddress();
    HRESULT hr = ORIG(H_CreateReservedResource2, D_CreateReservedResource2)(s, d, lay, cv, ps, nc, cf, r, pp);
    Guard([&] { tl_ra = ra; PostRes("CreateReservedResource2", nullptr, 0, d, lay, true, cv, r, pp, hr, NOOFF); });
    return hr;
}

static void PostView(bool ds, ID3D12Resource* res, DXGI_FORMAT viewFmt, int viewDim, SIZE_T handle) {
    uint64_t n = ds ? ++g_dsvCreated : ++g_rtvCreated;
    if (!res) {   // null descriptor
        SrwX lk(&g_viewLock); g_views->erase(handle);
        return;
    }
    D3D12_RESOURCE_DESC d = res->GetDesc();
    ResInfo* ri = RegisterResource(res, d, ds ? "DSV" : "RTV", false);
    { SrwX lk(&g_viewLock); (*g_views)[handle] = View{ri, viewFmt}; }
    if (n <= 150) Logf("Create%s #%llu handle=0x%llX viewFmt=%s viewDim=%d -> %s", ds ? "DepthStencilView" : "RenderTargetView", n,
                       (unsigned long long)handle, FmtName(viewFmt), viewDim, ResShort(ri, viewFmt).c_str());
    else if (n == 151) Logf("Create%s: further view creations only counted", ds ? "DepthStencilView" : "RenderTargetView");
}
template <int K> void STDMETHODCALLTYPE D_CreateRenderTargetView(ID3D12Device* s, ID3D12Resource* res, const D3D12_RENDER_TARGET_VIEW_DESC* vd, D3D12_CPU_DESCRIPTOR_HANDLE h) {
    ORIG(H_CreateRenderTargetView, D_CreateRenderTargetView)(s, res, vd, h);
    Guard([&] { PostView(false, res, vd ? vd->Format : DXGI_FORMAT_UNKNOWN, vd ? vd->ViewDimension : -1, h.ptr); });
}
template <int K> void STDMETHODCALLTYPE D_CreateDepthStencilView(ID3D12Device* s, ID3D12Resource* res, const D3D12_DEPTH_STENCIL_VIEW_DESC* vd, D3D12_CPU_DESCRIPTOR_HANDLE h) {
    ORIG(H_CreateDepthStencilView, D_CreateDepthStencilView)(s, res, vd, h);
    Guard([&] { PostView(true, res, vd ? vd->Format : DXGI_FORMAT_UNKNOWN, vd ? vd->ViewDimension : -1, h.ptr); });
}

// ================================================================ queue
static std::string ListCounters(const ListStats* ls) {
    std::string s;
    for (int k = 0; k < NC; ++k) if (ls->c[k]) s += Fmt(" %s=%llu", kCName[k], (unsigned long long)ls->c[k]);
    return s.empty() ? " (empty)" : s;
}
static void PreECL(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists) {
    QInfo* qi = FindQueue(q);
    if (!qi) { D3D12_COMMAND_QUEUE_DESC d = q->GetDesc(); qi = AddQueue(q, d.Type);
               Logf("ExecuteCommandLists on a queue not seen at creation: %p type=%s -> %s", (void*)q, QueueTypeName(d.Type), QueueLabel(q).c_str()); }
    if (qi) { qi->ecl++; qi->lists += n; qi->tid = GetCurrentThreadId(); }
    g_eclCalls++; g_listsExec += n;
    if (CapCapturing()) CapOnECL(QueueLabel(q), n, lists);
    if (g_stArmed.load(std::memory_order_relaxed)) StOnECL(n, lists);   // vrhook_st: depth captures in these lists get submission numbers
    if (g_trackBinds.load(std::memory_order_relaxed) && CamOnECL(n, lists)) VrOnRenderEcl(q);   // F10/F11: may patch camera constants before submission; Phase 9b: render queue
    bool frameDetail = g_detailFrame.load();
    std::string out;
    for (UINT i = 0; i < n && lists; ++i) {
        void* l = lists[i];
        if (!l) continue;
        ListStats* ls = nullptr;
        { SrwS lk(&g_listLock); auto it = g_lists->find(l); if (it != g_lists->end()) ls = it->second; }
        if (!ls) { if (frameDetail) out += Fmt("      list[%u] %p (not traced)\n", i, l); continue; }
        for (int k = 0; k < NC; ++k) if (ls->c[k]) g_tot[k].fetch_add(ls->c[k], std::memory_order_relaxed);
        if (frameDetail || ls->detail) {
            CloseOmEvent(ls);
            out += Fmt("      list[%u] %p type=%s recordedFrame=%u:%s\n", i, l, QueueTypeName(ls->type), ls->resetFrame, ListCounters(ls).c_str());
            for (auto& e : ls->ev) out += "          " + e + "\n";
            if (ls->evDropped) out += Fmt("          ... %u more events not shown\n", ls->evDropped);
        }
    }
    if (!out.empty() || frameDetail)
        LogBlock(Fmt("+%9.3f %5lu  [frame %u] ExecuteCommandLists %s lists=%u\n", NowSec(), GetCurrentThreadId(), g_frame.load() + 1,
                     QueueLabel(q).c_str(), n) + out);
}
template <int K> void STDMETHODCALLTYPE D_ExecuteCommandLists(ID3D12CommandQueue* s, UINT n, ID3D12CommandList* const* l) {
    void* ra = _ReturnAddress();
    Guard([&] { if (IsHostCaller(ra)) g_eclHost++; PreECL(s, n, l); });   // before: lists may be reset by another thread right after submission
    ORIG(H_ExecuteCommandLists, D_ExecuteCommandLists)(s, n, l);
    if (DdActive()) Guard([&] { DdAfterECL(s, n, l); });   // vrhook_st2: depth dump fence
}
template <int K> HRESULT STDMETHODCALLTYPE D_Signal(ID3D12CommandQueue* s, ID3D12Fence* f, UINT64 v) {
    HRESULT hr = ORIG(H_Signal, D_Signal)(s, f, v);
    g_signals.fetch_add(1, std::memory_order_relaxed);
    Guard([&] { VrOnQueueSignal(s, f, v); });   // Phase 9b: frame pairing from the host's own fences
    return hr;
}
template <int K> HRESULT STDMETHODCALLTYPE D_Wait(ID3D12CommandQueue* s, ID3D12Fence* f, UINT64 v) {
    Guard([&] { VrOnQueueWait(s, f, v); });
    HRESULT hr = ORIG(H_Wait, D_Wait)(s, f, v);
    g_waits.fetch_add(1, std::memory_order_relaxed);
    return hr;
}

static void HookQueue(ID3D12CommandQueue* q) {
    SlotReq r[] = {
        {&H_ExecuteCommandLists, g_slots.Q_ExecuteCommandLists, DET4(D_ExecuteCommandLists)},
        {&H_Signal, g_slots.Q_Signal, DET4(D_Signal)},
        {&H_Wait, g_slots.Q_Wait, DET4(D_Wait)},
    };
    InstallSlots("ID3D12CommandQueue", *(void***)q, r, 3);
}

// ================================================================ command list methods
static void* g_clVtbls[8]; static std::atomic<int> g_nClVtbls{0};
static thread_local bool tl_selfQI = false;   // our own QueryInterface calls are not reported
static bool IsClVtbl(void* v) { int n = g_nClVtbls.load(); for (int i = 0; i < n; ++i) if (g_clVtbls[i] == v) return true; return false; }

template <int K> HRESULT STDMETHODCALLTYPE D_CL_QI(IUnknown* s, REFIID r, void** pp) {
    HRESULT hr = ORIG(H_CL_QI, D_CL_QI)(s, r, pp);
    if (!tl_selfQI && IsClVtbl(*(void**)s)) Guard([&] { NoteListRiid("QueryInterface", r, hr); });
    return hr;
}
template <int K> HRESULT STDMETHODCALLTYPE D_Reset(ID3D12GraphicsCommandList* s, ID3D12CommandAllocator* a, ID3D12PipelineState* p) {
    void* ra = _ReturnAddress();
    HRESULT hr = ORIG(H_Reset, D_Reset)(s, a, p);
    if (g_stArmed.load(std::memory_order_relaxed)) Guard([&] { StOnReset(s); });
    Guard([&] { if (IsHostCaller(ra)) g_resetsHost++; ListStats* ls = LS(s); ls->Clear(); ls->detail = g_detailFrame.load(); ls->resetFrame = g_frame.load() + 1; g_resets++;
                if (ls->type < 0) ls->type = s->GetType();
                RecStart(ls, p); });
    return hr;
}
template <int K> void STDMETHODCALLTYPE D_DrawInstanced(ID3D12GraphicsCommandList* s, UINT a, UINT b, UINT c, UINT d) {
    ORIG(H_DrawInstanced, D_DrawInstanced)(s, a, b, c, d);
    Guard([&] { ListStats* ls = LS(s); ls->c[C_DRAW]++; ls->drawsSinceOm++; if (!ls->segs.empty()) ls->segs.back().draws++; if (g_countDraws.load(std::memory_order_relaxed)) CountDraw(ls->rt0); if (ls->velRt && g_vrFx.load(std::memory_order_relaxed)) FxAfterDraw(s, ls); if (ls->recording) RecT(ls, OP_DRAW, RecDraw{a, b, c, (int32_t)d, 0}); });
}
template <int K> void STDMETHODCALLTYPE D_DrawIndexedInstanced(ID3D12GraphicsCommandList* s, UINT a, UINT b, UINT c, INT d, UINT e) {
    ORIG(H_DrawIndexedInstanced, D_DrawIndexedInstanced)(s, a, b, c, d, e);
    Guard([&] { ListStats* ls = LS(s); ls->c[C_DRAWIDX]++; ls->drawsSinceOm++; if (!ls->segs.empty()) ls->segs.back().draws++; if (g_countDraws.load(std::memory_order_relaxed)) CountDraw(ls->rt0); if (ls->velRt && g_vrFx.load(std::memory_order_relaxed)) FxAfterDraw(s, ls); if (ls->recording) RecT(ls, OP_DRAWIDX, RecDraw{a, b, c, d, e}); });
}
template <int K> void STDMETHODCALLTYPE D_Dispatch(ID3D12GraphicsCommandList* s, UINT x, UINT y, UINT z) {
    ORIG(H_Dispatch, D_Dispatch)(s, x, y, z);
    Guard([&] { ListStats* ls = LS(s); ls->c[C_DISPATCH]++; if (DdRecording()) DdOnEvent(s, Fmt("Dispatch(%u,%u,%u)", x, y, z).c_str()); if (ls->recording) RecT(ls, OP_DISPATCH, RecDraw{x, y, z, 0, 0}); });
}
template <int K> void STDMETHODCALLTYPE D_CopyBufferRegion(ID3D12GraphicsCommandList* s, ID3D12Resource* d, UINT64 o, ID3D12Resource* sr, UINT64 so, UINT64 n) {
    ORIG(H_CopyBufferRegion, D_CopyBufferRegion)(s, d, o, sr, so, n);
    Guard([&] { ListStats* ls = LS(s); ls->c[C_COPYBUF]++; if (ls->recording) RecT(ls, OP_COPYBUF, RecCopyBuf{d, o, sr, so, n}); });
}
template <int K> void STDMETHODCALLTYPE D_CopyTextureRegion(ID3D12GraphicsCommandList* s, const D3D12_TEXTURE_COPY_LOCATION* d, UINT x, UINT y, UINT z, const D3D12_TEXTURE_COPY_LOCATION* sr, const D3D12_BOX* b) {
    ORIG(H_CopyTextureRegion, D_CopyTextureRegion)(s, d, x, y, z, sr, b);
    Guard([&] { ListStats* ls = LS(s); ls->c[C_COPYTEX]++; if (ls->recording) Rec(ls, OP_COPYTEX, nullptr, 0); });
}
static std::string AnyRes(ID3D12Resource* r) {
    if (!r) return "null";
    if (ResInfo* ri = FindResource(r)) return ResShort(ri, DXGI_FORMAT_UNKNOWN);
    return DescStr(r->GetDesc());
}
template <int K> void STDMETHODCALLTYPE D_CopyResource(ID3D12GraphicsCommandList* s, ID3D12Resource* d, ID3D12Resource* sr) {
    ORIG(H_CopyResource, D_CopyResource)(s, d, sr);
    Guard([&] { ListStats* ls = LS(s); ls->c[C_COPYRES]++; if (DdRecording()) DdOnEvent(s, Fmt("CopyResource dst=%s src=%s", AnyRes(d).c_str(), AnyRes(sr).c_str()).c_str()); if (ls->recording) RecT(ls, OP_COPYRES, RecTwo{d, sr, 0});
                if (ls->detail) Ev(ls, Fmt("CopyResource dst=%s src=%s", AnyRes(d).c_str(), AnyRes(sr).c_str())); });
}
template <int K> void STDMETHODCALLTYPE D_ResolveSubresource(ID3D12GraphicsCommandList* s, ID3D12Resource* d, UINT ds, ID3D12Resource* sr, UINT ss, DXGI_FORMAT f) {
    ORIG(H_ResolveSubresource, D_ResolveSubresource)(s, d, ds, sr, ss, f);
    Guard([&] { ListStats* ls = LS(s); ls->c[C_RESOLVE]++; if (DdRecording()) DdOnEvent(s, Fmt("ResolveSubresource dst=%s src=%s", AnyRes(d).c_str(), AnyRes(sr).c_str()).c_str()); if (ls->recording) RecT(ls, OP_RESOLVE, RecTwo{d, sr, (uint32_t)f});
                if (ls->detail) Ev(ls, Fmt("ResolveSubresource fmt=%s dst=%s src=%s", FmtName(f), AnyRes(d).c_str(), AnyRes(sr).c_str())); });
}
template <int K> void STDMETHODCALLTYPE D_RSSetViewports(ID3D12GraphicsCommandList* s, UINT n, const D3D12_VIEWPORT* v) {
    D3D12_VIEWPORT hv; const D3D12_VIEWPORT* use = v;
    if (g_vrFx.load(std::memory_order_relaxed) && !tl_fx) Guard([&] { ListStats* ls = LS(s); ls->haveVp = n == 1 && v; if (ls->haveVp) { ls->gameVp = *v; if (ls->hudOn) { hv = HudVp(ls->hud, *v); use = &hv; } } });
    ORIG(H_RSSetViewports, D_RSSetViewports)(s, n, use);
    if (tl_fx) return;
    Guard([&] { ListStats* ls = LS(s); ls->c[C_VP]++; if (ls->recording) RecT(ls, OP_VP, RecVP{n, (n && v) ? v[0] : D3D12_VIEWPORT{}});
        if (ls->detail && n && v && memcmp(&ls->lastVp, v, sizeof(*v)) != 0) {
            ls->lastVp = v[0];
            Ev(ls, Fmt("Viewport n=%u [0]=(%g,%g %gx%g depth %g..%g)", n, v[0].TopLeftX, v[0].TopLeftY, v[0].Width, v[0].Height, v[0].MinDepth, v[0].MaxDepth));
        } });
}
template <int K> void STDMETHODCALLTYPE D_RSSetScissorRects(ID3D12GraphicsCommandList* s, UINT n, const D3D12_RECT* r) {
    D3D12_RECT hr; const D3D12_RECT* use = r;
    if (g_vrFx.load(std::memory_order_relaxed) && !tl_fx) Guard([&] { ListStats* ls = LS(s); ls->haveSc = n == 1 && r; if (ls->haveSc) { ls->gameSc = *r; if (ls->hudOn) { hr = HudSc(ls->hud, *r); use = &hr; } } });
    ORIG(H_RSSetScissorRects, D_RSSetScissorRects)(s, n, use);
    if (tl_fx) return;
    Guard([&] { ListStats* ls = LS(s); ls->c[C_SC]++; if (ls->recording) RecT(ls, OP_SC, RecSC{n, (n && r) ? r[0] : D3D12_RECT{}}); });
}
template <int K> void STDMETHODCALLTYPE D_SetPipelineState(ID3D12GraphicsCommandList* s, ID3D12PipelineState* p) {
    ORIG(H_SetPipelineState, D_SetPipelineState)(s, p);
    Guard([&] { ListStats* ls = LS(s); ls->c[C_PSO]++; if (ls->recording) RecPtrOp(ls, OP_PSO, p); });
}
template <int K> void STDMETHODCALLTYPE D_ResourceBarrier(ID3D12GraphicsCommandList* s, UINT n, const D3D12_RESOURCE_BARRIER* b) {
    ORIG(H_ResourceBarrier, D_ResourceBarrier)(s, n, b);
    Guard([&] { ListStats* ls = LS(s); ls->c[C_RB_CALLS]++; ls->c[C_RB_N] += n; });
    if (g_stArmed.load(std::memory_order_relaxed)) Guard([&] { StOnBarrier(s, n, b); });   // vrhook_st: depth capture after the game's own transition
}
template <int K> void STDMETHODCALLTYPE D_ExecuteBundle(ID3D12GraphicsCommandList* s, ID3D12GraphicsCommandList* b) {
    ORIG(H_ExecuteBundle, D_ExecuteBundle)(s, b);
    Guard([&] { ListStats* ls = LS(s); ls->c[C_BUNDLE]++; if (ls->recording) RecPtrOp(ls, OP_BUNDLE, b); });
}
template <int K> void STDMETHODCALLTYPE D_SetGraphicsRootSignature(ID3D12GraphicsCommandList* s, ID3D12RootSignature* r) {
    ORIG(H_SetGraphicsRootSignature, D_SetGraphicsRootSignature)(s, r);
    Guard([&] { ListStats* ls = LS(s); ls->c[C_ROOTSIG]++; if (ls->recording) RecPtrOp(ls, OP_GRS, r); });
}
template <int K> void STDMETHODCALLTYPE D_SetGraphicsRoot32BitConstant(ID3D12GraphicsCommandList* s, UINT i, UINT v, UINT o) {
    ORIG(H_SetGraphicsRoot32BitConstant, D_SetGraphicsRoot32BitConstant)(s, i, v, o);
    Guard([&] { ListStats* ls = LS(s); ls->c[C_RC1]++; if (ls->recording) RecConstOp(ls, OP_GCONST, i, o, 1, &v); });
}
template <int K> void STDMETHODCALLTYPE D_SetGraphicsRoot32BitConstants(ID3D12GraphicsCommandList* s, UINT i, UINT n, const void* d, UINT o) {
    ORIG(H_SetGraphicsRoot32BitConstants, D_SetGraphicsRoot32BitConstants)(s, i, n, d, o);
    Guard([&] { ListStats* ls = LS(s); ls->c[C_RCN]++; if (ls->recording) RecConstOp(ls, OP_GCONST, i, o, n, d); });
}
template <int K> void STDMETHODCALLTYPE D_SetGraphicsRootConstantBufferView(ID3D12GraphicsCommandList* s, UINT i, D3D12_GPU_VIRTUAL_ADDRESS a) {
    ORIG(H_SetGraphicsRootConstantBufferView, D_SetGraphicsRootConstantBufferView)(s, i, a);
    Guard([&] { ListStats* ls = LS(s); ls->c[C_CBV]++; if (ls->recording) RecT(ls, OP_GCBV, RecVa{i, a});
                if (g_trackBinds.load(std::memory_order_relaxed) && ls->binds.size() < 200000) ls->binds.push_back({i, a}); });
}

static View LookupView(SIZE_T h) {
    SrwS lk(&g_viewLock);
    auto it = g_views->find(h);
    return it == g_views->end() ? View{nullptr, DXGI_FORMAT_UNKNOWN} : it->second;
}
static void BindTargets(ListStats* ls, const char* what, UINT n, const SIZE_T* rt, const SIZE_T* ds, uint16_t recOp) {
    std::string e;
    uint8_t rbuf[sizeof(RecOM) + 8 * sizeof(RecTarget)];
    RecOM rh{}; RecTarget rts[8] = {};
    if (ls->detail) { CloseOmEvent(ls); e = Fmt("%s rt[%u]=", what, n); }
    if (g_stArmed.load(std::memory_order_relaxed)) {   // vrhook_st2: which depth buffer the following draws use
        ResInfo* d = ds ? LookupView(*ds).ri : nullptr;
        uint32_t before = ls->segs.empty() ? 0 : ls->segs.back().draws;
        if (ls->segs.size() < 4096) ls->segs.push_back({d, (uint32_t)ls->binds.size(), 0});
        std::string t;
        if (DdRecording()) { t = "SetTargets"; for (UINT i = 0; i < n && i < 8; ++i) t += " rt{" + ResShort(LookupView(rt[i]).ri, LookupView(rt[i]).fmt) + "}"; t += d ? " ds{" + ResShort(d, DXGI_FORMAT_UNKNOWN) + "}" : std::string(" ds none"); }
        if (DdActive()) DdOnTargets(recOp == OP_OM ? (ID3D12GraphicsCommandList*)ls->list : nullptr, t.c_str(), d, before);
    }
    ls->rt0 = nullptr;
    for (UINT i = 0; i < n && i < 8; ++i) {
        View v = LookupView(rt[i]);
        if (v.ri) MarkBound(v.ri, false);
        rts[i] = RecTarget{v.ri, (uint32_t)v.fmt, (uint64_t)rt[i]};
        if (i == 0) ls->rt0 = v.ri;
        if (ls->detail) e += Fmt("%s{%s}", i ? " " : "", v.ri ? ResShort(v.ri, v.fmt).c_str() : Fmt("unknown handle 0x%llX", (unsigned long long)rt[i]).c_str());
    }
    if (ds) {
        View v = LookupView(*ds);
        if (v.ri) MarkBound(v.ri, true);
        rh.hasDs = 1; rh.ds = RecTarget{v.ri, (uint32_t)v.fmt, (uint64_t)*ds};
        if (ls->detail) e += Fmt(" ds={%s}", v.ri ? ResShort(v.ri, v.fmt).c_str() : Fmt("unknown handle 0x%llX", (unsigned long long)*ds).c_str());
    } else if (ls->detail) e += " ds=none";
    if (ls->detail) { Ev(ls, std::move(e)); ls->lastOmEv = (int)ls->ev.size() - 1; ls->drawsSinceOm = 0; }
    if (ls->recording) {
        rh.n = n < 8 ? n : 8;
        memcpy(rbuf, &rh, sizeof(rh)); memcpy(rbuf + sizeof(rh), rts, rh.n * sizeof(RecTarget));
        Rec(ls, recOp, rbuf, sizeof(rh) + rh.n * sizeof(RecTarget));
    }
}
template <int K> void STDMETHODCALLTYPE D_OMSetRenderTargets(ID3D12GraphicsCommandList* s, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* rts, BOOL single, const D3D12_CPU_DESCRIPTOR_HANDLE* ds) {
    ORIG(H_OMSetRenderTargets, D_OMSetRenderTargets)(s, n, rts, single, ds);
    Guard([&] {
        ListStats* ls = LS(s); ls->c[C_OM]++;
        SIZE_T h[8] = {}; UINT cnt = 0;
        if (rts) for (UINT i = 0; i < n && i < 8; ++i) h[cnt++] = single ? rts[0].ptr + (SIZE_T)i * g_rtvInc : rts[i].ptr;
        SIZE_T d = ds ? ds->ptr : 0;
        BindTargets(ls, "OMSetRenderTargets", cnt, h, ds ? &d : nullptr, OP_OM);
        if (g_vrFx.load(std::memory_order_relaxed)) FxTargets(s, ls, cnt, h, ds != nullptr); else ls->velRt = false;
    });
}
template <int K> void STDMETHODCALLTYPE D_BeginRenderPass(ID3D12GraphicsCommandList4* s, UINT n, const D3D12_RENDER_PASS_RENDER_TARGET_DESC* rts, const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC* ds, D3D12_RENDER_PASS_FLAGS f) {
    ORIG(H_BeginRenderPass, D_BeginRenderPass)(s, n, rts, ds, f);
    Guard([&] {
        ListStats* ls = LS(s); ls->c[C_RP]++;
        SIZE_T h[8] = {}; UINT cnt = 0;
        if (rts) for (UINT i = 0; i < n && i < 8; ++i) h[cnt++] = rts[i].cpuDescriptor.ptr;
        SIZE_T d = ds ? ds->cpuDescriptor.ptr : 0;
        BindTargets(ls, "BeginRenderPass", cnt, h, ds ? &d : nullptr, OP_BEGINRP);
    });
}
template <int K> void STDMETHODCALLTYPE D_ClearRenderTargetView(ID3D12GraphicsCommandList* s, D3D12_CPU_DESCRIPTOR_HANDLE h, const FLOAT c[4], UINT n, const D3D12_RECT* r) {
    ORIG(H_ClearRenderTargetView, D_ClearRenderTargetView)(s, h, c, n, r);
    if (tl_fx) return;
    Guard([&] {
        ListStats* ls = LS(s); ls->c[C_CLEAR_RT]++;
        View v = LookupView(h.ptr);
        if (v.ri) v.ri->rtClears++;
        if (ls->recording) { RecClearRT rc{{v.ri, (uint32_t)v.fmt, h.ptr}, {c ? c[0] : 0.f, c ? c[1] : 0.f, c ? c[2] : 0.f, c ? c[3] : 0.f}}; RecT(ls, OP_CLEARRT, rc); }
        if (ls->detail) Ev(ls, Fmt("ClearRT {%s} color=(%g,%g,%g,%g) rects=%u", v.ri ? ResShort(v.ri, v.fmt).c_str() : "unknown",
                                   c ? c[0] : 0.f, c ? c[1] : 0.f, c ? c[2] : 0.f, c ? c[3] : 0.f, n));
    });
}
template <int K> void STDMETHODCALLTYPE D_ClearDepthStencilView(ID3D12GraphicsCommandList* s, D3D12_CPU_DESCRIPTOR_HANDLE h, D3D12_CLEAR_FLAGS f, FLOAT d, UINT8 st, UINT n, const D3D12_RECT* r) {
    ORIG(H_ClearDepthStencilView, D_ClearDepthStencilView)(s, h, f, d, st, n, r);
    Guard([&] {
        ListStats* ls = LS(s); ls->c[C_CLEAR_DS]++;
        View v = LookupView(h.ptr);
        if (g_stArmed.load(std::memory_order_relaxed) && (f & D3D12_CLEAR_FLAG_DEPTH)) StOnClearDepth(s, v.ri);
        if (v.ri) { v.ri->dsClears++; if (f & D3D12_CLEAR_FLAG_DEPTH) v.ri->lastDepthClear = d; }
        if (ls->recording) RecT(ls, OP_CLEARDS, RecClearDS{{v.ri, (uint32_t)v.fmt, h.ptr}, (uint32_t)f, d, st});
        if (ls->detail) Ev(ls, Fmt("ClearDS {%s} flags=%s%s depth=%g stencil=%u rects=%u", v.ri ? ResShort(v.ri, v.fmt).c_str() : "unknown",
                                   (f & D3D12_CLEAR_FLAG_DEPTH) ? "D" : "", (f & D3D12_CLEAR_FLAG_STENCIL) ? "S" : "", d, st, n));
    });
}
template <int K> void STDMETHODCALLTYPE D_ExecuteIndirect(ID3D12GraphicsCommandList* s, ID3D12CommandSignature* cs, UINT m, ID3D12Resource* a, UINT64 ao, ID3D12Resource* c, UINT64 co) {
    ORIG(H_ExecuteIndirect, D_ExecuteIndirect)(s, cs, m, a, ao, c, co);
    Guard([&] { ListStats* ls = LS(s); ls->c[C_EI]++; ls->drawsSinceOm++; if (!ls->segs.empty()) ls->segs.back().draws++; if (ls->recording) RecT(ls, OP_EI, RecEI{cs, m, a, ao, c, co});
                if (ls->detail) Ev(ls, Fmt("ExecuteIndirect maxCommands=%u countBuffer=%s", m, c ? "yes" : "no")); });
}
template <int K> void STDMETHODCALLTYPE D_Barrier(ID3D12GraphicsCommandList7* s, UINT32 n, const D3D12_BARRIER_GROUP* g) {
    ORIG(H_Barrier, D_Barrier)(s, n, g);
    Guard([&] { ListStats* ls = LS(s); ls->c[C_EB_CALLS]++; ls->c[C_EB_GROUPS] += n;
                if (g) for (UINT32 i = 0; i < n; ++i) ls->c[C_EB_N] += g[i].NumBarriers; });
}

// Phase 1 state-setting hooks: they only record; when no dump is in progress they cost one atomic load.
#define RECGATE(...) if (g_anyRec.load(std::memory_order_relaxed)) Guard([&] { ListStats* ls = LS(s); if (ls->recording) { __VA_ARGS__; } })
template <int K> void STDMETHODCALLTYPE D_IASetPrimitiveTopology(ID3D12GraphicsCommandList* s, D3D12_PRIMITIVE_TOPOLOGY t) {
    ORIG(H_IASetPrimitiveTopology, D_IASetPrimitiveTopology)(s, t);
    RECGATE(uint32_t v = (uint32_t)t; Rec(ls, OP_TOPO, &v, 4));
}
template <int K> void STDMETHODCALLTYPE D_IASetVertexBuffers(ID3D12GraphicsCommandList* s, UINT start, UINT n, const D3D12_VERTEX_BUFFER_VIEW* v) {
    ORIG(H_IASetVertexBuffers, D_IASetVertexBuffers)(s, start, n, v);
    RECGATE(
        uint8_t buf[sizeof(RecVB) + 32 * sizeof(D3D12_VERTEX_BUFFER_VIEW)] = {};
        uint32_t cnt = n < 32 ? n : 32; RecVB h{start, cnt}; memcpy(buf, &h, sizeof(h));
        if (v) memcpy(buf + sizeof(h), v, cnt * sizeof(D3D12_VERTEX_BUFFER_VIEW));
        Rec(ls, OP_VB, buf, sizeof(h) + cnt * sizeof(D3D12_VERTEX_BUFFER_VIEW)));
}
template <int K> void STDMETHODCALLTYPE D_IASetIndexBuffer(ID3D12GraphicsCommandList* s, const D3D12_INDEX_BUFFER_VIEW* v) {
    ORIG(H_IASetIndexBuffer, D_IASetIndexBuffer)(s, v);
    RECGATE(RecT(ls, OP_IB, RecIB{v ? 1u : 0u, v ? *v : D3D12_INDEX_BUFFER_VIEW{}}));
}
template <int K> void STDMETHODCALLTYPE D_SetDescriptorHeaps(ID3D12GraphicsCommandList* s, UINT n, ID3D12DescriptorHeap* const* h) {
    ORIG(H_SetDescriptorHeaps, D_SetDescriptorHeaps)(s, n, h);
    RECGATE(RecHeaps r{}; r.n = n; for (UINT i = 0; i < n && i < 2 && h; ++i) r.h[i] = h[i]; RecT(ls, OP_HEAPS, r));
}
template <int K> void STDMETHODCALLTYPE D_SetComputeRootSignature(ID3D12GraphicsCommandList* s, ID3D12RootSignature* r) {
    ORIG(H_SetComputeRootSignature, D_SetComputeRootSignature)(s, r);
    RECGATE(RecPtrOp(ls, OP_CRS, r));
}
template <int K> void STDMETHODCALLTYPE D_SetComputeRootDescriptorTable(ID3D12GraphicsCommandList* s, UINT i, D3D12_GPU_DESCRIPTOR_HANDLE h) {
    ORIG(H_SetComputeRootDescriptorTable, D_SetComputeRootDescriptorTable)(s, i, h);
    RECGATE(RecT(ls, OP_CTAB, RecVa{i, h.ptr}));
}
template <int K> void STDMETHODCALLTYPE D_SetGraphicsRootDescriptorTable(ID3D12GraphicsCommandList* s, UINT i, D3D12_GPU_DESCRIPTOR_HANDLE h) {
    ORIG(H_SetGraphicsRootDescriptorTable, D_SetGraphicsRootDescriptorTable)(s, i, h);
    RECGATE(RecT(ls, OP_GTAB, RecVa{i, h.ptr}));
}
template <int K> void STDMETHODCALLTYPE D_SetComputeRoot32BitConstant(ID3D12GraphicsCommandList* s, UINT i, UINT v, UINT o) {
    ORIG(H_SetComputeRoot32BitConstant, D_SetComputeRoot32BitConstant)(s, i, v, o);
    RECGATE(RecConstOp(ls, OP_CCONST, i, o, 1, &v));
}
template <int K> void STDMETHODCALLTYPE D_SetComputeRoot32BitConstants(ID3D12GraphicsCommandList* s, UINT i, UINT n, const void* d, UINT o) {
    ORIG(H_SetComputeRoot32BitConstants, D_SetComputeRoot32BitConstants)(s, i, n, d, o);
    RECGATE(RecConstOp(ls, OP_CCONST, i, o, n, d));
}
template <int K> void STDMETHODCALLTYPE D_SetComputeRootConstantBufferView(ID3D12GraphicsCommandList* s, UINT i, D3D12_GPU_VIRTUAL_ADDRESS a) {
    ORIG(H_SetComputeRootConstantBufferView, D_SetComputeRootConstantBufferView)(s, i, a);
    RECGATE(RecT(ls, OP_CCBV, RecVa{i, a}));
    if (g_trackBinds.load(std::memory_order_relaxed)) Guard([&] { ListStats* ls = LS(s); if (ls->binds.size() < 200000) ls->binds.push_back({i, a}); });   // st7: the light culling's camera block
}
template <int K> void STDMETHODCALLTYPE D_SetComputeRootShaderResourceView(ID3D12GraphicsCommandList* s, UINT i, D3D12_GPU_VIRTUAL_ADDRESS a) {
    ORIG(H_SetComputeRootShaderResourceView, D_SetComputeRootShaderResourceView)(s, i, a);
    RECGATE(RecT(ls, OP_CSRV, RecVa{i, a}));
}
template <int K> void STDMETHODCALLTYPE D_SetGraphicsRootShaderResourceView(ID3D12GraphicsCommandList* s, UINT i, D3D12_GPU_VIRTUAL_ADDRESS a) {
    ORIG(H_SetGraphicsRootShaderResourceView, D_SetGraphicsRootShaderResourceView)(s, i, a);
    RECGATE(RecT(ls, OP_GSRV, RecVa{i, a}));
}
template <int K> void STDMETHODCALLTYPE D_SetComputeRootUnorderedAccessView(ID3D12GraphicsCommandList* s, UINT i, D3D12_GPU_VIRTUAL_ADDRESS a) {
    ORIG(H_SetComputeRootUnorderedAccessView, D_SetComputeRootUnorderedAccessView)(s, i, a);
    RECGATE(RecT(ls, OP_CUAV, RecVa{i, a}));
}
template <int K> void STDMETHODCALLTYPE D_SetGraphicsRootUnorderedAccessView(ID3D12GraphicsCommandList* s, UINT i, D3D12_GPU_VIRTUAL_ADDRESS a) {
    ORIG(H_SetGraphicsRootUnorderedAccessView, D_SetGraphicsRootUnorderedAccessView)(s, i, a);
    RECGATE(RecT(ls, OP_GUAV, RecVa{i, a}));
}
template <int K> void STDMETHODCALLTYPE D_EndRenderPass(ID3D12GraphicsCommandList4* s) {
    ORIG(H_EndRenderPass, D_EndRenderPass)(s);
    RECGATE(Rec(ls, OP_ENDRP, nullptr, 0));
}

static int g_clVer = 0;
static void HookCommandListImpl(IUnknown* obj, const char* why);
static void HookCommandList(IUnknown* obj, const char* why) {
    struct Flag { Flag() { tl_selfQI = true; } ~Flag() { tl_selfQI = false; } } flag;
    HookCommandListImpl(obj, why);
}
static void HookCommandListImpl(IUnknown* obj, const char* why) {
    ID3D12GraphicsCommandList* gl = nullptr;
    if (FAILED(obj->QueryInterface(__uuidof(ID3D12GraphicsCommandList), (void**)&gl)) || !gl) return;  // e.g. video lists
    void* vt = *(void**)gl;
    if (IsClVtbl(vt)) { gl->Release(); return; }
    int ver = 0;
    const IID* ids[] = {&__uuidof(ID3D12GraphicsCommandList1), &__uuidof(ID3D12GraphicsCommandList2), &__uuidof(ID3D12GraphicsCommandList3),
                        &__uuidof(ID3D12GraphicsCommandList4), &__uuidof(ID3D12GraphicsCommandList5), &__uuidof(ID3D12GraphicsCommandList6),
                        &__uuidof(ID3D12GraphicsCommandList7)};
    for (int i = 0; i < 7; ++i) { IUnknown* u = nullptr; if (SUCCEEDED(gl->QueryInterface(*ids[i], (void**)&u)) && u) { ver = i + 1; u->Release(); } }
    g_clVer = ver;
    std::vector<SlotReq> r = {
        {&H_CL_QI, g_slots.QueryInterface, DET4(D_CL_QI)},
        {&H_Reset, g_slots.CL_Reset, DET4(D_Reset)},
        {&H_DrawInstanced, g_slots.CL_DrawInstanced, DET4(D_DrawInstanced)},
        {&H_DrawIndexedInstanced, g_slots.CL_DrawIndexedInstanced, DET4(D_DrawIndexedInstanced)},
        {&H_Dispatch, g_slots.CL_Dispatch, DET4(D_Dispatch)},
        {&H_CopyBufferRegion, g_slots.CL_CopyBufferRegion, DET4(D_CopyBufferRegion)},
        {&H_CopyTextureRegion, g_slots.CL_CopyTextureRegion, DET4(D_CopyTextureRegion)},
        {&H_CopyResource, g_slots.CL_CopyResource, DET4(D_CopyResource)},
        {&H_ResolveSubresource, g_slots.CL_ResolveSubresource, DET4(D_ResolveSubresource)},
        {&H_RSSetViewports, g_slots.CL_RSSetViewports, DET4(D_RSSetViewports)},
        {&H_RSSetScissorRects, g_slots.CL_RSSetScissorRects, DET4(D_RSSetScissorRects)},
        {&H_SetPipelineState, g_slots.CL_SetPipelineState, DET4(D_SetPipelineState)},
        {&H_ResourceBarrier, g_slots.CL_ResourceBarrier, DET4(D_ResourceBarrier)},
        {&H_ExecuteBundle, g_slots.CL_ExecuteBundle, DET4(D_ExecuteBundle)},
        {&H_SetGraphicsRootSignature, g_slots.CL_SetGraphicsRootSignature, DET4(D_SetGraphicsRootSignature)},
        {&H_SetGraphicsRoot32BitConstant, g_slots.CL_SetGraphicsRoot32BitConstant, DET4(D_SetGraphicsRoot32BitConstant)},
        {&H_SetGraphicsRoot32BitConstants, g_slots.CL_SetGraphicsRoot32BitConstants, DET4(D_SetGraphicsRoot32BitConstants)},
        {&H_SetGraphicsRootConstantBufferView, g_slots.CL_SetGraphicsRootConstantBufferView, DET4(D_SetGraphicsRootConstantBufferView)},
        {&H_OMSetRenderTargets, g_slots.CL_OMSetRenderTargets, DET4(D_OMSetRenderTargets)},
        {&H_ClearDepthStencilView, g_slots.CL_ClearDepthStencilView, DET4(D_ClearDepthStencilView)},
        {&H_ClearRenderTargetView, g_slots.CL_ClearRenderTargetView, DET4(D_ClearRenderTargetView)},
        {&H_ExecuteIndirect, g_slots.CL_ExecuteIndirect, DET4(D_ExecuteIndirect)},
    };
    r.push_back({&H_IASetPrimitiveTopology, g_slots.CL_IASetPrimitiveTopology, DET4(D_IASetPrimitiveTopology)});
    r.push_back({&H_IASetVertexBuffers, g_slots.CL_IASetVertexBuffers, DET4(D_IASetVertexBuffers)});
    r.push_back({&H_IASetIndexBuffer, g_slots.CL_IASetIndexBuffer, DET4(D_IASetIndexBuffer)});
    r.push_back({&H_SetDescriptorHeaps, g_slots.CL_SetDescriptorHeaps, DET4(D_SetDescriptorHeaps)});
    r.push_back({&H_SetComputeRootSignature, g_slots.CL_SetComputeRootSignature, DET4(D_SetComputeRootSignature)});
    r.push_back({&H_SetComputeRootDescriptorTable, g_slots.CL_SetComputeRootDescriptorTable, DET4(D_SetComputeRootDescriptorTable)});
    r.push_back({&H_SetGraphicsRootDescriptorTable, g_slots.CL_SetGraphicsRootDescriptorTable, DET4(D_SetGraphicsRootDescriptorTable)});
    r.push_back({&H_SetComputeRoot32BitConstant, g_slots.CL_SetComputeRoot32BitConstant, DET4(D_SetComputeRoot32BitConstant)});
    r.push_back({&H_SetComputeRoot32BitConstants, g_slots.CL_SetComputeRoot32BitConstants, DET4(D_SetComputeRoot32BitConstants)});
    r.push_back({&H_SetComputeRootConstantBufferView, g_slots.CL_SetComputeRootConstantBufferView, DET4(D_SetComputeRootConstantBufferView)});
    r.push_back({&H_SetComputeRootShaderResourceView, g_slots.CL_SetComputeRootShaderResourceView, DET4(D_SetComputeRootShaderResourceView)});
    r.push_back({&H_SetGraphicsRootShaderResourceView, g_slots.CL_SetGraphicsRootShaderResourceView, DET4(D_SetGraphicsRootShaderResourceView)});
    r.push_back({&H_SetComputeRootUnorderedAccessView, g_slots.CL_SetComputeRootUnorderedAccessView, DET4(D_SetComputeRootUnorderedAccessView)});
    r.push_back({&H_SetGraphicsRootUnorderedAccessView, g_slots.CL_SetGraphicsRootUnorderedAccessView, DET4(D_SetGraphicsRootUnorderedAccessView)});
    if (ver >= 4) {
        r.push_back({&H_BeginRenderPass, g_slots.CL4_BeginRenderPass, DET4(D_BeginRenderPass)});
        r.push_back({&H_EndRenderPass, g_slots.CL4_EndRenderPass, DET4(D_EndRenderPass)});
    }
    if (ver >= 7) r.push_back({&H_Barrier, g_slots.CL7_Barrier, DET4(D_Barrier)});
    Logf("new command list class (first seen via %s, type %s): vtable %s, object supports up to ID3D12GraphicsCommandList%d",
         why, QueueTypeName(gl->GetType()), ModuleOf(vt).c_str(), ver);
    InstallSlots("ID3D12GraphicsCommandList", (void**)vt, r.data(), (int)r.size());
    int n = g_nClVtbls.load();
    if (n < 8) { g_clVtbls[n] = vt; g_nClVtbls.store(n + 1); }
    gl->Release();
}

// ================================================================ device hook & D3D12CreateDevice
static SRWLOCK g_devLock = SRWLOCK_INIT;
void HookD3D12Device(ID3D12Device* dev, const char* why) {
    SrwX lk(&g_devLock);
    int ver = 0;
    const IID* ids[] = {&__uuidof(ID3D12Device1), &__uuidof(ID3D12Device2), &__uuidof(ID3D12Device3), &__uuidof(ID3D12Device4),
                        &__uuidof(ID3D12Device5), &__uuidof(ID3D12Device6), &__uuidof(ID3D12Device7), &__uuidof(ID3D12Device8),
                        &__uuidof(ID3D12Device9), &__uuidof(ID3D12Device10)};
    for (int i = 0; i < 10; ++i) { IUnknown* u = nullptr; if (SUCCEEDED(dev->QueryInterface(*ids[i], (void**)&u)) && u) { ver = i + 1; u->Release(); } }
    g_rtvInc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    g_dsvInc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    void** vt = *(void***)dev;
    Logf("device %p (%s): supports up to ID3D12Device%d, vtable %s, RTV inc=%u DSV inc=%u", (void*)dev, why, ver, ModuleOf(vt).c_str(), g_rtvInc, g_dsvInc);
    std::vector<SlotReq> r = {
        {&H_CreateCommandQueue, g_slots.Dev_CreateCommandQueue, DET4(D_CreateCommandQueue)},
        {&H_CreateCommandAllocator, g_slots.Dev_CreateCommandAllocator, DET4(D_CreateCommandAllocator)},
        {&H_CreateGraphicsPipelineState, g_slots.Dev_CreateGraphicsPipelineState, DET4(D_CreateGraphicsPipelineState)},
        {&H_CreateComputePipelineState, g_slots.Dev_CreateComputePipelineState, DET4(D_CreateComputePipelineState)},
        {&H_CreateCommandList, g_slots.Dev_CreateCommandList, DET4(D_CreateCommandList)},
        {&H_CreateDescriptorHeap, g_slots.Dev_CreateDescriptorHeap, DET4(D_CreateDescriptorHeap)},
        {&H_CreateRootSignature, g_slots.Dev_CreateRootSignature, DET4(D_CreateRootSignature)},
        {&H_CreateRenderTargetView, g_slots.Dev_CreateRenderTargetView, DET4(D_CreateRenderTargetView)},
        {&H_CreateDepthStencilView, g_slots.Dev_CreateDepthStencilView, DET4(D_CreateDepthStencilView)},
        {&H_CreateCommittedResource, g_slots.Dev_CreateCommittedResource, DET4(D_CreateCommittedResource)},
        {&H_CreateHeap, g_slots.Dev_CreateHeap, DET4(D_CreateHeap)},
        {&H_CreatePlacedResource, g_slots.Dev_CreatePlacedResource, DET4(D_CreatePlacedResource)},
        {&H_CreateReservedResource, g_slots.Dev_CreateReservedResource, DET4(D_CreateReservedResource)},
        {&H_CreateFence, g_slots.Dev_CreateFence, DET4(D_CreateFence)},
    };
    if (ver >= 1) r.push_back({&H_CreatePipelineLibrary, g_slots.Dev1_CreatePipelineLibrary, DET4(D_CreatePipelineLibrary)});
    if (ver >= 2) r.push_back({&H_CreatePipelineState, g_slots.Dev2_CreatePipelineState, DET4(D_CreatePipelineState)});
    if (ver >= 4) {
        r.push_back({&H_CreateCommandList1, g_slots.Dev4_CreateCommandList1, DET4(D_CreateCommandList1)});
        r.push_back({&H_CreateCommittedResource1, g_slots.Dev4_CreateCommittedResource1, DET4(D_CreateCommittedResource1)});
        r.push_back({&H_CreateReservedResource1, g_slots.Dev4_CreateReservedResource1, DET4(D_CreateReservedResource1)});
    }
    if (ver >= 8) {
        r.push_back({&H_CreateCommittedResource2, g_slots.Dev8_CreateCommittedResource2, DET4(D_CreateCommittedResource2)});
        r.push_back({&H_CreatePlacedResource1, g_slots.Dev8_CreatePlacedResource1, DET4(D_CreatePlacedResource1)});
    }
    if (ver >= 10) {
        r.push_back({&H_CreateCommittedResource3, g_slots.Dev10_CreateCommittedResource3, DET4(D_CreateCommittedResource3)});
        r.push_back({&H_CreatePlacedResource2, g_slots.Dev10_CreatePlacedResource2, DET4(D_CreatePlacedResource2)});
        r.push_back({&H_CreateReservedResource2, g_slots.Dev10_CreateReservedResource2, DET4(D_CreateReservedResource2)});
    }
    InstallSlots("ID3D12Device", vt, r.data(), (int)r.size());
    if (!g_light) CapHookDevice(dev);
}

HRESULT WINAPI Hk_D3D12CreateDevice(IUnknown* ad, D3D_FEATURE_LEVEL fl, REFIID r, void** pp) {
    HRESULT hr = o_D3D12CreateDevice(ad, fl, r, pp);
    Guard([&] {
        std::string adapter = "default adapter";
        IDXGIAdapter* a = nullptr;
        if (ad && SUCCEEDED(ad->QueryInterface(__uuidof(IDXGIAdapter), (void**)&a)) && a) {
            DXGI_ADAPTER_DESC d = {};
            if (SUCCEEDED(a->GetDesc(&d)))
                adapter = Fmt("%ls vendor=0x%X device=0x%X vram=%llu MB", d.Description, d.VendorId, d.DeviceId, (unsigned long long)(d.DedicatedVideoMemory >> 20));
            a->Release();
        }
        wchar_t core[MAX_PATH] = L"(not loaded)";
        if (HMODULE m = GetModuleHandleW(L"D3D12Core.dll")) GetModuleFileNameW(m, core, MAX_PATH);
        void* dev = (SUCCEEDED(hr) && pp) ? *pp : nullptr;
        Logf("D3D12CreateDevice adapter=[%s] minFL=0x%X riid=%s ppDevice=%s hr=0x%08lX -> %p ; D3D12Core: %ls",
             adapter.c_str(), (unsigned)fl, IidName(r).c_str(), pp ? "set" : "NULL (capability check)", hr, dev, core);
        if (dev) {
            ID3D12Device* d = nullptr;
            if (SUCCEEDED(((IUnknown*)dev)->QueryInterface(__uuidof(ID3D12Device), (void**)&d)) && d) { HookD3D12Device(d, "D3D12CreateDevice"); d->Release(); }
        }
    });
    return hr;
}

// ================================================================ per-frame accounting / summaries
static SRWLOCK g_frameLock = SRWLOCK_INIT;
static double g_lastPresent = -1, g_firstPresent = -1, g_winStart = -1, g_dtMin = 1e9, g_dtMax = 0, g_cpuSum = 0, g_cpuMax = 0;
static uint32_t g_syncMask = 0, g_flagsOr = 0, g_lastSwapchainFrame = 0xF0000000u, g_winFrames = 0;
static uint64_t g_lastEclHost = 0, g_lastResetsHost = 0;
static uint64_t g_lastTot[NC] = {}, g_lastEcl = 0, g_lastLists = 0, g_lastResets = 0, g_lastSig = 0, g_lastWait = 0;
static uint64_t g_lastQEcl[32] = {};
static void* g_winSwapchains[4]; static int g_nWinSc = 0;
static const uint32_t kDetailEvery = 900;

static bool IsDetail(uint32_t f) {
    if (g_quiet) return false;
    return f <= 3 || (f > g_lastSwapchainFrame && f <= g_lastSwapchainFrame + 3) || (f % kDetailEvery) == 0;
}
void NoteNewSwapChain() {
    SrwX lk(&g_frameLock);
    g_lastSwapchainFrame = g_frame.load();
    if (g_quiet) return;
    if (!g_detailFrame.exchange(true)) Logf("=== frames %u..%u will be logged in detail (new swap chain) ===", g_lastSwapchainFrame + 1, g_lastSwapchainFrame + 3);
}

static std::string GroupTargets(std::vector<ResInfo*>& v) {
    std::map<std::string, int> g;
    for (ResInfo* r : v) {
        std::string k = Fmt("%llux%u %s%s%s", (unsigned long long)r->desc.Width, r->desc.Height, FmtName(r->desc.Format),
                            r->desc.SampleDesc.Count > 1 ? Fmt(" ms%u", r->desc.SampleDesc.Count).c_str() : "", r->backbuffer ? " BB" : "");
        g[k]++;
    }
    std::string s; int shown = 0;
    for (auto& e : g) { if (shown++ == 14) { s += " ..."; break; } s += Fmt("%s%s x%d", s.empty() ? "" : ", ", e.first.c_str(), e.second); }
    return s.empty() ? "none" : s;
}

static void Summary(uint32_t f, double now) {
    double secs = now - g_winStart;
    std::string s = Fmt("[summary %s] frames %u-%u: %.2f fps (dt min %.2f / max %.2f ms) present-call cpu avg %.3f max %.3f ms, sync mask 0x%X flags 0x%X, swapchains %d |",
                        g_light ? "LIGHT" : "FULL", f - g_winFrames + 1, f, secs > 0 ? g_winFrames / secs : 0.0, g_dtMin * 1000, g_dtMax * 1000,
                        g_winFrames ? g_cpuSum / g_winFrames : 0.0, g_cpuMax, g_syncMask, g_flagsOr, g_nWinSc);
    uint64_t ecl = g_eclCalls.load(), lists = g_listsExec.load(), resets = g_resets.load(), sig = g_signals.load(), wt = g_waits.load();
    uint64_t eh = g_eclHost.load(), rh = g_resetsHost.load();
    s += Fmt(" ECL=%llu (from exe %llu) lists=%llu resets=%llu (from exe %llu) signals=%llu waits=%llu (", ecl - g_lastEcl, eh - g_lastEclHost,
             lists - g_lastLists, resets - g_lastResets, rh - g_lastResetsHost, sig - g_lastSig, wt - g_lastWait);
    g_lastEclHost = eh; g_lastResetsHost = rh;
    g_lastEcl = ecl; g_lastLists = lists; g_lastResets = resets; g_lastSig = sig; g_lastWait = wt;
    int nq = g_nq.load();
    for (int i = 0; i < nq; ++i) {
        uint64_t e = g_queues[i].ecl.load();
        if (e - g_lastQEcl[i]) s += Fmt("Q%d %s%s:%llu tid%lu ", i, QueueTypeName(g_queues[i].type), g_queues[i].swapchain ? "[SC]" : "",
                                        e - g_lastQEcl[i], g_queues[i].tid.load());
        g_lastQEcl[i] = e;
    }
    s += ") |";
    for (int k = 0; k < NC; ++k) {
        uint64_t v = g_tot[k].load(); uint64_t d = v - g_lastTot[k]; g_lastTot[k] = v;
        if (d) s += Fmt(" %s=%llu", kCName[k], (unsigned long long)d);
    }
    std::vector<ResInfo*> rt, ds;
    { SrwX lk(&g_winLock); rt.swap(g_winRT); ds.swap(g_winDS); }
    g_window.fetch_add(1);
    s += " | RT: " + GroupTargets(rt) + " | DS: " + GroupTargets(ds);
    s += Fmt(" | faults=%ld", g_faults);
    Logf("%s", s.c_str());
}

void OnPresentFrame(void* sc, UINT sync, UINT flags, int which, double cpuMs) {
    SrwX lk(&g_frameLock);
    uint32_t f = g_frame.fetch_add(1) + 1;   // frame f just ended
    CapOnPresent(f);
    CamOnPresent(f);
    double now = NowSec();
    if (g_firstPresent < 0) { g_firstPresent = now; g_winStart = now; }
    double dt = g_lastPresent >= 0 ? now - g_lastPresent : 0;
    g_lastPresent = now;
    if (g_winFrames > 0 || f == 1) { if (dt > 0) { g_dtMin = std::min(g_dtMin, dt); g_dtMax = std::max(g_dtMax, dt); } }
    g_winFrames++; g_cpuSum += cpuMs; g_cpuMax = std::max(g_cpuMax, cpuMs);
    g_syncMask |= 1u << (sync & 7); g_flagsOr |= flags;
    bool known = false; for (int i = 0; i < g_nWinSc; ++i) if (g_winSwapchains[i] == sc) known = true;
    if (!known && g_nWinSc < 4) g_winSwapchains[g_nWinSc++] = sc;
    if (f <= 5) Logf("Present%s #%u swapchain=%p sync=%u flags=0x%X call took %.3f ms, dt=%.2f ms", which == 1 ? "1" : "", f, sc, sync, flags, cpuMs, dt * 1000);
    if (g_detailFrame.load()) Logf("=== end of detail frame %u (Present%s on %p) ===", f, which == 1 ? "1" : "", sc);
    bool next = IsDetail(f + 1);
    g_detailFrame.store(next);
    if (next) Logf("=== detail frame %u begins ===", f + 1);
    if (f % 60 == 0) {
        Summary(f, now);
        g_winStart = now; g_winFrames = 0; g_dtMin = 1e9; g_dtMax = 0; g_cpuSum = 0; g_cpuMax = 0; g_syncMask = 0; g_flagsOr = 0; g_nWinSc = 0;
    }
}

// ================================================================ RT/DS resource tables (flush thread)
static void Table(bool full, const char* title) {
    std::vector<ResInfo*> all;
    { SrwS lk(&g_resLock); all = *g_resAll; }
    std::vector<std::pair<uint64_t, ResInfo*>> rows;
    for (ResInfo* r : all) {
        uint64_t b = r->rtBinds.load() + r->dsBinds.load();
        uint64_t delta = b - r->tableBindsSnapshot;
        r->tableBindsSnapshot = b;
        if (full || delta) rows.push_back({full ? (uint64_t)r->id : delta, r});
    }
    if (full) std::sort(rows.begin(), rows.end(), [](auto& a, auto& b) { return a.first < b.first; });
    else std::sort(rows.begin(), rows.end(), [](auto& a, auto& b) { return a.first > b.first; });
    std::string s = Fmt("+%9.3f %5lu  ===== %s: %zu resources (frame %u) =====\n", NowSec(), GetCurrentThreadId(), title, rows.size(), g_frame.load());
    s += full ? "      id   size              fmt                      ms  arr flags        bb origin                   firstFrame  rtBinds  dsBinds rtClr dsClr lastDepthClear\n"
              : "      id   size              fmt                      ms  arr flags        bb origin                   bindsInWindow  rtBinds  dsBinds lastBoundFrame lastDepthClear\n";
    int shown = 0;
    const size_t limit = full ? 400 : 40;
    for (auto& e : rows) {
        if ((size_t)shown++ >= limit) { s += Fmt("      ... %zu more\n", rows.size() - limit); break; }
        ResInfo* r = e.second;
        std::string size = Fmt("%llux%u", (unsigned long long)r->desc.Width, r->desc.Height);
        std::string dc = std::isnan(r->lastDepthClear) ? "-" : Fmt("%g", r->lastDepthClear);
        if (full)
            s += Fmt("      #%-4d %-17s %-24s %2u %4u %-12s %2s %-24s %10u %8llu %8llu %5llu %5llu %s\n", r->id, size.c_str(), FmtName(r->desc.Format),
                     r->desc.SampleDesc.Count, r->desc.DepthOrArraySize, ResFlagsStr(r->desc.Flags).c_str(), r->backbuffer ? "BB" : "", r->origin,
                     r->firstFrame, r->rtBinds.load(), r->dsBinds.load(), r->rtClears.load(), r->dsClears.load(), dc.c_str());
        else
            s += Fmt("      #%-4d %-17s %-24s %2u %4u %-12s %2s %-24s %13llu %8llu %8llu %14u %s\n", r->id, size.c_str(), FmtName(r->desc.Format),
                     r->desc.SampleDesc.Count, r->desc.DepthOrArraySize, ResFlagsStr(r->desc.Flags).c_str(), r->backbuffer ? "BB" : "", r->origin,
                     e.first, r->rtBinds.load(), r->dsBinds.load(), r->lastBoundFrame.load(), dc.c_str());
    }
    s += Fmt("      PSO depth-func tally (all PSOs so far): ");
    static const char* dn[] = {"NONE","NEVER","LESS","EQUAL","LESS_EQUAL","GREATER","NOT_EQUAL","GREATER_EQUAL","ALWAYS","DEPTH_OFF"};
    for (int i = 0; i < 10; ++i) if (g_depthFunc[i].load()) s += Fmt("%s=%llu ", dn[i], g_depthFunc[i].load());
    s += Fmt("\n      totals: gfxPSO=%llu streamPSO=%llu computePSO=%llu rootSigs=%llu lists=%llu allocators=%llu fences=%llu descHeaps=%llu heaps=%llu RTV=%llu DSV=%llu resources: RT/DS=%llu tex=%llu buf=%llu failed=%llu, list class max version=%d\n      pipeline libraries: created=%llu StorePipeline=%llu Load hits=%llu misses=%llu Serialize=%llu GetCachedBlob=%llu\n",
             g_gfxPso.load(), g_streamPso.load(), g_computePso.load(), g_rootSigs.load(), g_listsCreated.load(), g_allocsCreated.load(), g_fences.load(),
             g_descHeaps.load(), g_heaps.load(), g_rtvCreated.load(), g_dsvCreated.load(), g_resRTDS.load(), g_resTex.load(), g_resBuf.load(), g_resFailed.load(), g_clVer,
             g_libCreated.load(), g_libStore.load(), g_libLoadOk.load(), g_libLoadMiss.load(), g_libSerialize.load(), g_cachedBlob.load());
    LogBlock(s);
}

void PeriodicTick() {
    if (g_quiet) return;
    static bool first10 = false;
    static double nextWindow = 0;
    double fp;
    { SrwS lk(&g_frameLock); fp = g_firstPresent; }
    if (fp < 0) return;
    double now = NowSec();
    if (!first10 && now >= fp + 10) {
        first10 = true; nextWindow = now + 60;
        Table(true, "RT/DS/backbuffer resources seen in the first 10 s after the first Present");
    } else if (first10 && now >= nextWindow) {
        nextWindow = now + 60;
        Table(false, "RT/DS bound during the last 60 s, by bind count (top 40)");
    }
}
void ProcessExitSummary() {}
