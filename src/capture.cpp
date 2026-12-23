// capture.cpp - Phase 1 frame dump: registries (PSOs, root signatures, descriptor heaps, buffers/mappings),
// hotkey / event trigger, command-stream replay into frame.txt, constant-buffer and shader blob output.
#include "capture.h"
#include <unordered_map>
#include <map>
#include <set>
#include <algorithm>

std::atomic<bool> g_light{false};
std::atomic<bool> g_recMode{false};
std::atomic<bool> g_anyRec{false};

static uint64_t Hash64(const void* p, size_t n) {
    const uint8_t* b = (const uint8_t*)p;
    uint64_t h = 1469598103934665603ull;
    size_t i = 0;
    for (; i + 8 <= n; i += 8) { uint64_t v; memcpy(&v, b + i, 8); h ^= v; h *= 1099511628211ull; h ^= h >> 29; }
    for (; i < n; ++i) { h ^= b[i]; h *= 1099511628211ull; }
    h ^= (uint64_t)n * 0x9E3779B97F4A7C15ull; h ^= h >> 31;
    return h;
}
static std::string H16(uint64_t h) { return Fmt("%016llx", (unsigned long long)h); }

// copies memory that may have gone away; never throws
static bool SafeCopy(void* dst, const void* src, size_t n) {
    __try { memcpy(dst, src, n); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// ================================================================ shaders / PSOs / root signatures
static SRWLOCK g_regLock = SRWLOCK_INIT;
static std::unordered_map<uint64_t, std::string>* g_shaders = new std::unordered_map<uint64_t, std::string>();
static size_t g_shaderBytes = 0;
static const size_t kMaxShaderBytes = 256ull << 20;   // bytecode kept in the host process for dumps

struct PsoRec { int id; uint64_t hash; uint64_t sh[8]; void* rs; bool compute; int topo; std::string desc; };
static std::unordered_map<void*, PsoRec*>* g_psos = new std::unordered_map<void*, PsoRec*>();
static int g_psoIds = 0;
static const char* kShName[8] = {"vs", "ps", "ds", "hs", "gs", "cs", "as", "ms"};

struct RsRange { int type; uint32_t num, base, space, offset; };
struct RsParam { int type; int vis; uint32_t num32, reg, space; std::vector<RsRange> ranges; };
struct RootSigRec { int id; uint64_t hash; bool parsed; std::vector<RsParam> params; };
static std::unordered_map<void*, RootSigRec*>* g_rootSigs = new std::unordered_map<void*, RootSigRec*>();
static int g_rsIds = 0;

static uint64_t StoreShader(const D3D12_SHADER_BYTECODE& b) {
    if (!b.pShaderBytecode || !b.BytecodeLength) return 0;
    uint64_t h = Hash64(b.pShaderBytecode, b.BytecodeLength);
    SrwX lk(&g_regLock);
    if (!g_shaders->count(h)) {
        if (g_shaderBytes + b.BytecodeLength < kMaxShaderBytes) {
            (*g_shaders)[h] = std::string((const char*)b.pShaderBytecode, b.BytecodeLength);
            g_shaderBytes += b.BytecodeLength;
        } else {
            static bool warned = false;
            if (!warned) { warned = true; Logf("shader store full (%zu MB): later shader bytecode is hashed but not kept for dumps", g_shaderBytes >> 20); }
        }
    }
    return h;
}

void CapRegisterPso(void* pso, bool compute, const PsoShaders& s, const std::string& desc) {
    if (!pso) return;
    PsoRec* r = new PsoRec();
    const D3D12_SHADER_BYTECODE* bc[8] = {&s.vs, &s.ps, &s.ds, &s.hs, &s.gs, &s.cs, &s.as, &s.ms};
    for (int i = 0; i < 8; ++i) r->sh[i] = StoreShader(*bc[i]);
    r->rs = s.rootSig; r->compute = compute; r->topo = s.topo; r->desc = desc;
    std::string key = desc; for (int i = 0; i < 8; ++i) key += H16(r->sh[i]);
    r->hash = Hash64(key.data(), key.size());
    SrwX lk(&g_regLock);
    r->id = ++g_psoIds;
    (*g_psos)[pso] = r;   // pointer reuse after release simply replaces the entry
}

static PFN_D3D12_CREATE_VERSIONED_ROOT_SIGNATURE_DESERIALIZER g_deser = nullptr;
void CapRegisterRootSig(void* rs, const void* blob, size_t size) {
    if (!rs || !blob) return;
    RootSigRec* r = new RootSigRec();
    r->hash = Hash64(blob, size); r->parsed = false;
    if (!g_deser) {
        HMODULE m = GetModuleHandleW(L"d3d12.dll");
        if (m) g_deser = (PFN_D3D12_CREATE_VERSIONED_ROOT_SIGNATURE_DESERIALIZER)GetProcAddress(m, "D3D12CreateVersionedRootSignatureDeserializer");
    }
    ID3D12VersionedRootSignatureDeserializer* d = nullptr;
    if (g_deser && SUCCEEDED(g_deser(blob, size, __uuidof(ID3D12VersionedRootSignatureDeserializer), (void**)&d)) && d) {
        const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* vd = nullptr;
        if (SUCCEEDED(d->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_1, &vd)) && vd) {
            const D3D12_ROOT_SIGNATURE_DESC1& rd = vd->Desc_1_1;
            for (UINT i = 0; i < rd.NumParameters; ++i) {
                const D3D12_ROOT_PARAMETER1& p = rd.pParameters[i];
                RsParam q{}; q.type = p.ParameterType; q.vis = p.ShaderVisibility;
                if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) {
                    q.num32 = p.Constants.Num32BitValues; q.reg = p.Constants.ShaderRegister; q.space = p.Constants.RegisterSpace;
                } else if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
                    uint32_t running = 0;
                    for (UINT k = 0; k < p.DescriptorTable.NumDescriptorRanges; ++k) {
                        const D3D12_DESCRIPTOR_RANGE1& rr = p.DescriptorTable.pDescriptorRanges[k];
                        uint32_t off = rr.OffsetInDescriptorsFromTableStart == D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND ? running : rr.OffsetInDescriptorsFromTableStart;
                        q.ranges.push_back({(int)rr.RangeType, rr.NumDescriptors, rr.BaseShaderRegister, rr.RegisterSpace, off});
                        running = (rr.NumDescriptors == UINT_MAX) ? off : off + rr.NumDescriptors;
                    }
                } else { q.reg = p.Descriptor.ShaderRegister; q.space = p.Descriptor.RegisterSpace; }
                r->params.push_back(q);
            }
            r->parsed = true;
        }
        d->Release();
    }
    SrwX lk(&g_regLock);
    r->id = ++g_rsIds;
    (*g_rootSigs)[rs] = r;
}

static PsoRec* FindPso(void* p) { SrwS lk(&g_regLock); auto it = g_psos->find(p); return it == g_psos->end() ? nullptr : it->second; }
static RootSigRec* FindRs(void* p) { SrwS lk(&g_regLock); auto it = g_rootSigs->find(p); return it == g_rootSigs->end() ? nullptr : it->second; }

// ================================================================ descriptor heap shadow (CBV_SRV_UAV only)
enum : uint16_t { DK_NONE = 0, DK_CBV, DK_SRV, DK_UAV, DK_NULL };
struct DescShadow { uint64_t a; uint32_t size; uint16_t kind; uint16_t pad; };
struct HeapRec { SIZE_T cpu; uint64_t gpu; uint32_t num; bool sv; DescShadow* d; };
static SRWLOCK g_heapLock = SRWLOCK_INIT;
static std::vector<HeapRec*>* g_heaps = new std::vector<HeapRec*>();   // sorted by cpu
static UINT g_cbvInc = 0;
static std::atomic<uint64_t> g_descUntracked{0};

void CapRegisterHeap(ID3D12DescriptorHeap* h, const D3D12_DESCRIPTOR_HEAP_DESC& d, ID3D12Device* dev) {
    if (d.Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || !h) return;
    if (!g_cbvInc && dev) g_cbvInc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    HeapRec* r = new HeapRec();
    r->cpu = h->GetCPUDescriptorHandleForHeapStart().ptr;
    r->sv = (d.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) != 0;
    r->gpu = r->sv ? h->GetGPUDescriptorHandleForHeapStart().ptr : 0;
    r->num = d.NumDescriptors;
    r->d = new DescShadow[d.NumDescriptors]();
    SrwX lk(&g_heapLock);
    SIZE_T end = r->cpu + (SIZE_T)r->num * g_cbvInc;
    for (size_t i = 0; i < g_heaps->size();) {   // a released heap's address range was reused
        HeapRec* o = (*g_heaps)[i];
        SIZE_T oend = o->cpu + (SIZE_T)o->num * g_cbvInc;
        if (o->cpu < end && r->cpu < oend) { delete[] o->d; delete o; g_heaps->erase(g_heaps->begin() + i); } else ++i;
    }
    auto pos = std::lower_bound(g_heaps->begin(), g_heaps->end(), r, [](HeapRec* a, HeapRec* b) { return a->cpu < b->cpu; });
    g_heaps->insert(pos, r);
}
// caller holds g_heapLock (shared). Returns entry pointer and how many entries remain in that heap.
static DescShadow* FindDescCpu(SIZE_T cpu, uint32_t* remain) {
    if (!g_cbvInc) return nullptr;
    auto it = std::upper_bound(g_heaps->begin(), g_heaps->end(), cpu, [](SIZE_T v, HeapRec* h) { return v < h->cpu; });
    if (it == g_heaps->begin()) return nullptr;
    HeapRec* h = *(it - 1);
    if (cpu < h->cpu) return nullptr;
    SIZE_T idx = (cpu - h->cpu) / g_cbvInc;
    if (idx >= h->num) return nullptr;
    if (remain) *remain = h->num - (uint32_t)idx;
    return &h->d[idx];
}
static DescShadow* FindDescGpu(uint64_t gpu, uint32_t* remain) {
    if (!g_cbvInc) return nullptr;
    for (HeapRec* h : *g_heaps) {
        if (!h->sv || gpu < h->gpu) continue;
        uint64_t idx = (gpu - h->gpu) / g_cbvInc;
        if (idx < h->num) { if (remain) *remain = h->num - (uint32_t)idx; return &h->d[idx]; }
    }
    return nullptr;
}
static void ShadowCopy(SIZE_T dst, SIZE_T src, uint32_t n) {
    uint32_t rd = 0, rs = 0;
    DescShadow* d = FindDescCpu(dst, &rd);
    if (!d) { g_descUntracked += n; return; }
    DescShadow* s = FindDescCpu(src, &rs);
    uint32_t cnt = std::min(n, rd);
    if (s) { cnt = std::min(cnt, rs); memmove(d, s, cnt * sizeof(DescShadow)); }
    else { memset(d, 0, cnt * sizeof(DescShadow)); g_descUntracked += n; }
}

#define SH(n, s) SlotHook n{s, {}, {}, 0}
SH(H_CreateCBV, "ID3D12Device::CreateConstantBufferView");
SH(H_CreateSRV, "ID3D12Device::CreateShaderResourceView");
SH(H_CreateUAV, "ID3D12Device::CreateUnorderedAccessView");
SH(H_CopyDescriptors, "ID3D12Device::CopyDescriptors");
SH(H_CopyDescriptorsSimple, "ID3D12Device::CopyDescriptorsSimple");
SH(H_Map, "ID3D12Resource::Map");
SH(H_Unmap, "ID3D12Resource::Unmap");

static void SetDesc(SIZE_T cpu, uint16_t kind, uint64_t a, uint32_t size) {
    SrwS lk(&g_heapLock);
    if (DescShadow* e = FindDescCpu(cpu, nullptr)) { e->a = a; e->size = size; e->kind = kind; }
}
template <int K> void STDMETHODCALLTYPE D_CreateCBV(ID3D12Device* s, const D3D12_CONSTANT_BUFFER_VIEW_DESC* d, D3D12_CPU_DESCRIPTOR_HANDLE h) {
    ORIG(H_CreateCBV, D_CreateCBV)(s, d, h);
    Guard([&] { if (d) SetDesc(h.ptr, DK_CBV, d->BufferLocation, d->SizeInBytes); else SetDesc(h.ptr, DK_NULL, 0, 0); });
}
template <int K> void STDMETHODCALLTYPE D_CreateSRV(ID3D12Device* s, ID3D12Resource* r, const D3D12_SHADER_RESOURCE_VIEW_DESC* d, D3D12_CPU_DESCRIPTOR_HANDLE h) {
    ORIG(H_CreateSRV, D_CreateSRV)(s, r, d, h);
    Guard([&] { SetDesc(h.ptr, r ? DK_SRV : DK_NULL, (uint64_t)r, d ? d->ViewDimension : 0); });
}
template <int K> void STDMETHODCALLTYPE D_CreateUAV(ID3D12Device* s, ID3D12Resource* r, ID3D12Resource* c, const D3D12_UNORDERED_ACCESS_VIEW_DESC* d, D3D12_CPU_DESCRIPTOR_HANDLE h) {
    ORIG(H_CreateUAV, D_CreateUAV)(s, r, c, d, h);
    Guard([&] { SetDesc(h.ptr, r ? DK_UAV : DK_NULL, (uint64_t)r, d ? d->ViewDimension : 0); });
}
template <int K> void STDMETHODCALLTYPE D_CopyDescriptorsSimple(ID3D12Device* s, UINT n, D3D12_CPU_DESCRIPTOR_HANDLE dst, D3D12_CPU_DESCRIPTOR_HANDLE src, D3D12_DESCRIPTOR_HEAP_TYPE t) {
    ORIG(H_CopyDescriptorsSimple, D_CopyDescriptorsSimple)(s, n, dst, src, t);
    if (t == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) Guard([&] { SrwS lk(&g_heapLock); ShadowCopy(dst.ptr, src.ptr, n); });
}
template <int K> void STDMETHODCALLTYPE D_CopyDescriptors(ID3D12Device* s, UINT nd, const D3D12_CPU_DESCRIPTOR_HANDLE* ds, const UINT* dsz,
                                                         UINT ns, const D3D12_CPU_DESCRIPTOR_HANDLE* ss, const UINT* ssz, D3D12_DESCRIPTOR_HEAP_TYPE t) {
    ORIG(H_CopyDescriptors, D_CopyDescriptors)(s, nd, ds, dsz, ns, ss, ssz, t);
    if (t != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || !ds || !ss) return;
    Guard([&] {
        SrwS lk(&g_heapLock);
        UINT di = 0, si = 0, doff = 0, soff = 0;
        while (di < nd && si < ns) {
            UINT dn = dsz ? dsz[di] : 1, sn = ssz ? ssz[si] : 1;
            if (dn == 0) { ++di; doff = 0; continue; }
            if (sn == 0) { ++si; soff = 0; continue; }
            UINT cnt = std::min(dn - doff, sn - soff);
            ShadowCopy(ds[di].ptr + (SIZE_T)doff * g_cbvInc, ss[si].ptr + (SIZE_T)soff * g_cbvInc, cnt);
            doff += cnt; soff += cnt;
            if (doff == dn) { ++di; doff = 0; }
            if (soff == sn) { ++si; soff = 0; }
        }
    });
}

void CapHookDevice(ID3D12Device* dev) {
    if (!g_cbvInc) g_cbvInc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    SlotReq r[] = {
        {&H_CreateCBV, g_slots.Dev_CreateConstantBufferView, DET4(D_CreateCBV)},
        {&H_CreateSRV, g_slots.Dev_CreateShaderResourceView, DET4(D_CreateSRV)},
        {&H_CreateUAV, g_slots.Dev_CreateUnorderedAccessView, DET4(D_CreateUAV)},
        {&H_CopyDescriptors, g_slots.Dev_CopyDescriptors, DET4(D_CopyDescriptors)},
        {&H_CopyDescriptorsSimple, g_slots.Dev_CopyDescriptorsSimple, DET4(D_CopyDescriptorsSimple)},
    };
    InstallSlots("ID3D12Device(descriptors)", *(void***)dev, r, 5);
}

// ================================================================ buffers: GPU VA ranges and CPU mappings
struct BufRec { int id; void* res; uint64_t va, size; int heapType; std::atomic<uint8_t*> cpu{nullptr}; std::atomic<int> maps{0}; std::atomic<bool> unmapped{false}; };
static SRWLOCK g_bufLock = SRWLOCK_INIT;
static std::map<uint64_t, BufRec*>* g_bufByVa = new std::map<uint64_t, BufRec*>();
static std::unordered_map<void*, BufRec*>* g_bufByRes = new std::unordered_map<void*, BufRec*>();
static int g_bufIds = 0;

void CapRegisterBuffer(ID3D12Resource* r, const D3D12_RESOURCE_DESC& d, int heapType) {
    if (!r || d.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) return;
    uint64_t va = r->GetGPUVirtualAddress();
    if (!va) return;
    if (heapType < 0) {
        D3D12_HEAP_PROPERTIES hp = {}; D3D12_HEAP_FLAGS hf;
        heapType = SUCCEEDED(r->GetHeapProperties(&hp, &hf)) ? hp.Type : 0;
    }
    SrwX lk(&g_bufLock);
    if (g_bufIds >= 2000000) return;
    BufRec* b = new BufRec();   // never freed: a stale pointer held by a reader stays valid
    b->id = ++g_bufIds; b->res = r; b->va = va; b->size = d.Width; b->heapType = heapType;
    auto it = g_bufByVa->lower_bound(va);
    if (it != g_bufByVa->begin()) { auto p = std::prev(it); if (p->first + p->second->size > va) it = p; }
    while (it != g_bufByVa->end() && it->first < va + d.Width) {
        auto rit = g_bufByRes->find(it->second->res);
        if (rit != g_bufByRes->end() && rit->second == it->second) g_bufByRes->erase(rit);
        it = g_bufByVa->erase(it);
    }
    (*g_bufByVa)[va] = b;
    (*g_bufByRes)[r] = b;
}
static BufRec* FindBufVa(uint64_t va) {
    SrwS lk(&g_bufLock);
    auto it = g_bufByVa->upper_bound(va);
    if (it == g_bufByVa->begin()) return nullptr;
    --it;
    return (va < it->first + it->second->size) ? it->second : nullptr;
}
static BufRec* FindBufRes(void* r) {
    SrwS lk(&g_bufLock);
    auto it = g_bufByRes->find(r);
    return it == g_bufByRes->end() ? nullptr : it->second;
}
template <int K> HRESULT STDMETHODCALLTYPE D_Map(ID3D12Resource* s, UINT sub, const D3D12_RANGE* rr, void** pp) {
    HRESULT hr = ORIG(H_Map, D_Map)(s, sub, rr, pp);
    if (SUCCEEDED(hr) && pp && *pp && sub == 0) Guard([&] { if (BufRec* b = FindBufRes(s)) { b->cpu = (uint8_t*)*pp; b->maps++; } });
    return hr;
}
template <int K> void STDMETHODCALLTYPE D_Unmap(ID3D12Resource* s, UINT sub, const D3D12_RANGE* wr) {
    ORIG(H_Unmap, D_Unmap)(s, sub, wr);
    // keep the last CPU pointer: upload-heap mappings stay valid in practice; dumps flag reads after Unmap
    if (sub == 0) Guard([&] { if (BufRec* b = FindBufRes(s)) { if (--b->maps <= 0) b->unmapped = true; } });
}
uint8_t* CapCpuForVa(uint64_t va, uint64_t* avail) {
    BufRec* b = FindBufVa(va);
    if (!b) return nullptr;
    uint8_t* cpu = b->cpu.load();
    if (!cpu) return nullptr;
    if (avail) *avail = b->va + b->size - va;
    return cpu + (va - b->va);
}
void CapMappedRanges(std::vector<std::pair<uintptr_t, size_t>>& out) {
    SrwS lk(&g_bufLock);
    for (auto& e : *g_bufByRes) if (uint8_t* c = e.second->cpu.load()) out.push_back({(uintptr_t)c, (size_t)e.second->size});
}
void CapHookResource(ID3D12Resource* r) {
    SlotReq q[] = {{&H_Map, g_slots.Res_Map, DET4(D_Map)}, {&H_Unmap, g_slots.Res_Unmap, DET4(D_Unmap)}};
    InstallSlots("ID3D12Resource", *(void***)r, q, 2);
}

// ================================================================ trigger + state machine
enum { CS_IDLE, CS_ARMED, CS_RECORD, CS_CAPTURE, CS_WRITING };
static std::atomic<int> g_capState{CS_IDLE};
static HANDLE g_dumpEvent = nullptr;
extern std::wstring g_logsDir;

static void Trigger(const char* why) {
    if (g_light) { Logf("frame dump requested (%s) but ignored: light mode has no per-draw hooks", why); return; }
    int exp = CS_IDLE;
    if (g_capState.compare_exchange_strong(exp, CS_ARMED)) Logf("frame dump ARMED by %s: recording starts at the next Present, the frame after that is dumped", why);
    else Logf("frame dump request (%s) ignored: a dump is already in progress (state %d)", why, exp);
}
static HANDLE g_scanEvent = nullptr, g_shiftEvent = nullptr, g_f12Event = nullptr, g_watchEvent = nullptr, g_codeEvent = nullptr, g_f7Event = nullptr, g_f5Event = nullptr, g_f3Event = nullptr, g_f4Event = nullptr, g_f2Event = nullptr, g_f8bEvent = nullptr, g_f1Event = nullptr, g_chanEvent = nullptr, g_eyeEvent = nullptr;
static DWORD WINAPI HotkeyThread(void*) {
    const int kKeys = 12;
    bool was[kKeys] = {};
    const int keys[kKeys] = {VK_F9, VK_F10, VK_F11, VK_F12, VK_F8, VK_F6, VK_F7, VK_F5, VK_F3, VK_F4, VK_F2, VK_F1};
    for (;;) {
        Sleep(15);
        Guard([&] {
            if (g_dumpEvent && WaitForSingleObject(g_dumpEvent, 0) == WAIT_OBJECT_0) Trigger("dump event");
            if (g_scanEvent && WaitForSingleObject(g_scanEvent, 0) == WAIT_OBJECT_0) CamTriggerScan("camscan event");
            if (g_shiftEvent && WaitForSingleObject(g_shiftEvent, 0) == WAIT_OBJECT_0) CamCycleShift("shift event");
            if (g_f12Event && WaitForSingleObject(g_f12Event, 0) == WAIT_OBJECT_0) CamCycleF12("f12 event");
            if (g_watchEvent && WaitForSingleObject(g_watchEvent, 0) == WAIT_OBJECT_0) CamTriggerWatch("watch event");
            if (g_codeEvent && WaitForSingleObject(g_codeEvent, 0) == WAIT_OBJECT_0) GameCodeDump("code event");
            if (g_f7Event && WaitForSingleObject(g_f7Event, 0) == WAIT_OBJECT_0) GameCycleFov("f7 event");
            if (g_f5Event && WaitForSingleObject(g_f5Event, 0) == WAIT_OBJECT_0) GameCyclePose("f5 event");
            if (g_f3Event && WaitForSingleObject(g_f3Event, 0) == WAIT_OBJECT_0) GameCycleF3("f3 event");
            if (g_f4Event && WaitForSingleObject(g_f4Event, 0) == WAIT_OBJECT_0) GameAllOff("f4 event");
            if (g_f2Event && WaitForSingleObject(g_f2Event, 0) == WAIT_OBJECT_0) GameCycleView("f2 event");
            if (g_f8bEvent && WaitForSingleObject(g_f8bEvent, 0) == WAIT_OBJECT_0) CamTriggerWatchOrient("f8b event");
            if (g_f1Event && WaitForSingleObject(g_f1Event, 0) == WAIT_OBJECT_0) GameCycleViewT("f1 event");
            if (g_chanEvent && WaitForSingleObject(g_chanEvent, 0) == WAIT_OBJECT_0) GameTogglePoseChannel("posechan event");
            if (g_eyeEvent && WaitForSingleObject(g_eyeEvent, 0) == WAIT_OBJECT_0) CamToggleEye("eye event");
            GameHooksPoll();
            VrPoll();
            if (g_quiet) { VrModKeys(); return; }   // packaged mod: only its own keys
            DWORD pid = 0; HWND fg = GetForegroundWindow();
            if (fg) GetWindowThreadProcessId(fg, &pid);
            bool mine = pid == GetCurrentProcessId();
            for (int k = 0; k < kKeys; ++k) {
                bool down = (GetAsyncKeyState(keys[k]) & 0x8000) != 0;
                if (down && !was[k] && mine) {
                    if (k == 0) Trigger("F9"); else if (k == 1) CamTriggerScan("F10"); else if (k == 2) CamCycleShift("F11");
                    else if (k == 3) CamCycleF12("F12"); else if (k == 4) { if (GetAsyncKeyState(VK_SHIFT) & 0x8000) CamTriggerWatchOrient("Shift+F8"); else CamTriggerWatch("F8"); } else if (k == 5) GameCodeDump("F6");
                    else if (k == 6) GameCycleFov("F7");
                    else if (k == 7) { if (GetAsyncKeyState(VK_SHIFT) & 0x8000) VrHotkey(2); else GameCyclePose("F5"); }
                    else if (k == 8) { if (GetAsyncKeyState(VK_SHIFT) & 0x8000) VrHotkey(1); else GameCycleF3("F3"); }
                    else if (k == 9) { if (GetAsyncKeyState(VK_SHIFT) & 0x8000) VrHotkey(0); else GameAllOff("F4"); } else if (k == 10) { if (GetAsyncKeyState(VK_SHIFT) & 0x8000) CamToggleEye("Shift+F2"); else GameCycleView("F2"); }
                    else if (k == 11) { if (GetAsyncKeyState(VK_SHIFT) & 0x8000) GameTogglePoseChannel("Shift+F1"); else GameCycleViewT("F1"); }
                }
                was[k] = down;
            }
        });
    }
}
void CapInit(bool light) {
    g_light = light;
    if (g_quiet) {
        VrInitEvents();
        HANDLE t = CreateThread(nullptr, 0, HotkeyThread, nullptr, 0, nullptr); if (t) CloseHandle(t);
        return;
    }
    wchar_t n[64]; swprintf_s(n, L"Local\\vrhook_dump_%lu", GetCurrentProcessId());
    g_dumpEvent = CreateEventW(nullptr, FALSE, FALSE, n);
    wchar_t n2[64]; swprintf_s(n2, L"Local\\vrhook_camscan_%lu", GetCurrentProcessId());
    g_scanEvent = CreateEventW(nullptr, FALSE, FALSE, n2);
    wchar_t n3[64]; swprintf_s(n3, L"Local\\vrhook_shift_%lu", GetCurrentProcessId());
    g_shiftEvent = CreateEventW(nullptr, FALSE, FALSE, n3);
    wchar_t n4[64]; swprintf_s(n4, L"Local\\vrhook_f12_%lu", GetCurrentProcessId());
    g_f12Event = CreateEventW(nullptr, FALSE, FALSE, n4);
    wchar_t n5[64]; swprintf_s(n5, L"Local\\vrhook_watch_%lu", GetCurrentProcessId());
    g_watchEvent = CreateEventW(nullptr, FALSE, FALSE, n5);
    wchar_t n6[64]; swprintf_s(n6, L"Local\\vrhook_code_%lu", GetCurrentProcessId());
    g_codeEvent = CreateEventW(nullptr, FALSE, FALSE, n6);
    wchar_t n7[64]; swprintf_s(n7, L"Local\\vrhook_f7_%lu", GetCurrentProcessId());
    g_f7Event = CreateEventW(nullptr, FALSE, FALSE, n7);
    wchar_t n8[64]; swprintf_s(n8, L"Local\\vrhook_f5_%lu", GetCurrentProcessId());
    g_f5Event = CreateEventW(nullptr, FALSE, FALSE, n8);
    wchar_t n9[64]; swprintf_s(n9, L"Local\\vrhook_f3_%lu", GetCurrentProcessId());
    g_f3Event = CreateEventW(nullptr, FALSE, FALSE, n9);
    wchar_t n10[64]; swprintf_s(n10, L"Local\\vrhook_f4_%lu", GetCurrentProcessId());
    g_f4Event = CreateEventW(nullptr, FALSE, FALSE, n10);
    wchar_t n11[64]; swprintf_s(n11, L"Local\\vrhook_f2_%lu", GetCurrentProcessId());
    g_f2Event = CreateEventW(nullptr, FALSE, FALSE, n11);
    wchar_t n12[64]; swprintf_s(n12, L"Local\\vrhook_f8b_%lu", GetCurrentProcessId());
    g_f8bEvent = CreateEventW(nullptr, FALSE, FALSE, n12);
    wchar_t n13[64]; swprintf_s(n13, L"Local\\vrhook_f1_%lu", GetCurrentProcessId());
    g_f1Event = CreateEventW(nullptr, FALSE, FALSE, n13);
    wchar_t n14[64]; swprintf_s(n14, L"Local\\vrhook_posechan_%lu", GetCurrentProcessId());
    g_chanEvent = CreateEventW(nullptr, FALSE, FALSE, n14);
    wchar_t n15[64]; swprintf_s(n15, L"Local\\vrhook_eye_%lu", GetCurrentProcessId());
    g_eyeEvent = CreateEventW(nullptr, FALSE, FALSE, n15);
    VrInitEvents();
    if (!light) { HANDLE t = CreateThread(nullptr, 0, HotkeyThread, nullptr, 0, nullptr); if (t) CloseHandle(t); }
    Logf("hotkeys (foreground window only): F9 frame dump, F10 camera memory scan, F11 eye-shift test, F12 camera-object write test, F8 writer watchpoints, F6 game code dump (read only), F7 fov-setter hook (70/90/off), F5 camera pose hooks (+1 m/-1 m/yaw +15/yaw -15/off), F3 decoupled fov (50/90/120/off), F4 ALL OFF, Shift+F8 orientation writers (F8b), F2 view-writer hook (yaw +-15, pitch +-10), F1 head translation/roll tests, Shift+F1 pose channel, Shift+F2 per-eye b2 rewrite; every test mode turns itself off after 40 s; %s. "
         "Events: %ls, %ls, %ls, %ls, %ls, %ls, %ls, %ls, %ls, %ls, %ls, %ls, %ls, %ls, %ls", light ? "all DISABLED in light mode" : "available", n, n2, n3, n4, n5, n6, n7, n8, n9, n10, n11, n12, n13, n14, n15);
}

// ================================================================ capture data
struct Capture {
    uint32_t frame = 0; double t0 = 0, replayMs = 0;
    std::string listing;
    std::unordered_map<uint64_t, std::string> blobs;   // hash -> bytes (cb-* and rc-*)
    std::set<uint64_t> rcHashes;
    std::map<std::pair<uint64_t, uint64_t>, uint64_t> readCache;   // (va,size) -> hash for mapped reads
    struct Shadow { uint64_t va; std::string bytes; };
    std::vector<Shadow> shadows;                       // CopyBufferRegion writes in this frame, in order
    std::set<void*> psos, rss; std::set<ResInfo*> targets;
    uint64_t order = 0, draws = 0, dispatches = 0, eis = 0, ecls = 0, listsRec = 0, listsUnrec = 0, listsOverflow = 0;
    uint64_t cbResolved = 0, cbFromShadow = 0, cbAfterUnmap = 0, rcSets = 0, bytesRead = 0, blobBytes = 0, blobsDropped = 0;
    uint32_t window = 1;       // capture spans kCaptureWindows Present-to-Present windows
    uint32_t firstFrame = 0;
    std::map<std::string, uint64_t> unresolved;
    SYSTEMTIME st{};
};
static SRWLOCK g_capLock = SRWLOCK_INIT;
static Capture* g_cap = nullptr;
static const uint64_t kMaxBlob = 64 * 1024;

bool CapCapturing() { return g_capState.load(std::memory_order_relaxed) == CS_CAPTURE; }
// The game renders on its own queue out of phase with Azimuth's Present, so one Present window never holds one whole
// game frame (Phase 2). A dump therefore spans 3 consecutive Present windows, each labelled in frame.txt.
static const uint32_t kCaptureWindows = 3;

static DWORD WINAPI WriterThread(void* p);

void CapOnPresent(uint32_t frame) {
    int s = g_capState.load();
    if (s == CS_ARMED) {
        g_recMode = true; g_anyRec = true; g_capState = CS_RECORD;
        Logf("frame dump: recording command lists from frame %u", frame + 1);
    } else if (s == CS_RECORD) {
        Capture* c = new Capture();
        c->frame = frame + 1; c->firstFrame = frame + 1; c->t0 = NowSec(); GetLocalTime(&c->st);
        c->listing += Fmt("\n######## WINDOW 1 of %u: Present #%u -> Present #%u\n", kCaptureWindows, frame, frame + 1);
        { SrwX lk(&g_capLock); g_cap = c; }
        g_capState = CS_CAPTURE;
        Logf("frame dump: capturing %u Present windows starting at frame %u", kCaptureWindows, frame + 1);
    } else if (s == CS_CAPTURE) {
        {
            SrwX lk(&g_capLock);
            if (g_cap && g_cap->window < kCaptureWindows) {
                g_cap->window++;
                g_cap->listing += Fmt("\n######## WINDOW %u of %u: Present #%u -> Present #%u\n", g_cap->window, kCaptureWindows, frame, frame + 1);
                return;
            }
        }
        Capture* c;
        { SrwX lk(&g_capLock); c = g_cap; g_cap = nullptr; }
        g_recMode = false; g_anyRec = false;
        g_capState = CS_WRITING;
        HANDLE t = c ? CreateThread(nullptr, 0, WriterThread, c, 0, nullptr) : nullptr;
        if (t) CloseHandle(t); else { delete c; g_capState = CS_IDLE; }
    }
}

// ---------------------------------------------------------------- replay
struct RootSlot { uint8_t kind; uint32_t maxSet; uint64_t v; uint32_t vals[64]; };
enum : uint8_t { RK_NONE = 0, RK_CONST, RK_CBV, RK_SRV, RK_UAV, RK_TABLE };
struct Pipe { void* rs = nullptr; RootSlot s[64]; };
struct RState {
    void* pso = nullptr; Pipe g, c; uint32_t topo = 0;
    D3D12_VERTEX_BUFFER_VIEW vb[16] = {}; uint32_t nvb = 0;
    bool hasIb = false; D3D12_INDEX_BUFFER_VIEW ib = {};
    D3D12_VIEWPORT vp = {}; uint32_t nvp = 0; D3D12_RECT sc = {}; uint32_t nsc = 0;
    RecTarget rt[8] = {}; uint32_t nrt = 0; bool hasDs = false; RecTarget ds = {};
};

static std::string TargetStr(const RecTarget& t) {
    if (!t.ri) return Fmt("?@0x%llx", (unsigned long long)t.handle);
    ResInfo* r = t.ri;
    std::string s = Fmt("#%d:%llux%u:%s:ms%u", r->id, (unsigned long long)r->desc.Width, r->desc.Height, FmtName(r->desc.Format), r->desc.SampleDesc.Count);
    if (t.fmt && t.fmt != (uint32_t)r->desc.Format) s += Fmt(":view=%s", FmtName((DXGI_FORMAT)t.fmt));
    if (r->backbuffer) s += ":BB";
    return s + Fmt("@0x%llx", (unsigned long long)t.handle);
}

static const uint64_t kMaxDumpBlobBytes = 230ull << 20;   // dump size cap (dedupe first, then stop storing)
static uint64_t AddBlob(Capture* c, const void* p, size_t n) {
    uint64_t h = Hash64(p, n);
    if (!c->blobs.count(h)) {
        if (c->blobBytes + n > kMaxDumpBlobBytes) { c->blobsDropped++; return h; }
        c->blobs[h] = std::string((const char*)p, n);
        c->blobBytes += n;
    }
    return h;
}

// resolve constant data at a GPU VA; returns token text (=cb-HASH or =UNRESOLVED(reason))
static std::string ResolveCB(Capture* c, uint64_t va, uint64_t size, bool sizeKnown) {
    auto fail = [&](const char* why) { c->unresolved[why]++; return Fmt("=UNRESOLVED(%s)", why); };
    if (!va) return fail("null VA");
    BufRec* b = FindBufVa(va);
    if (!b) return fail("no buffer registered at VA");
    uint64_t avail = b->va + b->size - va;
    if (size == 0 || size > avail) size = avail;
    if (size > kMaxBlob) size = kMaxBlob;
    uint8_t* cpu = b->cpu.load();
    if (!cpu) {
        for (auto it = c->shadows.rbegin(); it != c->shadows.rend(); ++it) {   // latest in-frame copy covering va
            if (va >= it->va && va < it->va + it->bytes.size()) {
                uint64_t off = va - it->va, n = std::min<uint64_t>(size, it->bytes.size() - off);
                c->cbResolved++; c->cbFromShadow++;
                return Fmt("=cb-%s", H16(AddBlob(c, it->bytes.data() + off, (size_t)n)).c_str()) + (n < size ? Fmt("(partial %llu)", n) : "");
            }
        }
        return fail(b->heapType == D3D12_HEAP_TYPE_UPLOAD ? "upload buffer never mapped" : "buffer not CPU-visible and no in-frame copy");
    }
    auto key = std::make_pair(va, size);
    auto ci = c->readCache.find(key);
    uint64_t h;
    if (ci != c->readCache.end()) h = ci->second;
    else {
        std::string tmp; tmp.resize((size_t)size);
        if (!SafeCopy(&tmp[0], cpu + (va - b->va), (size_t)size)) return fail("read fault");
        c->bytesRead += size;
        h = AddBlob(c, tmp.data(), tmp.size());
        c->readCache[key] = h;
    }
    c->cbResolved++;
    if (b->unmapped.load()) c->cbAfterUnmap++;
    (void)sizeKnown;
    return Fmt("=cb-%s", H16(h).c_str());
}

static std::string RegName(const char* r, uint32_t reg, uint32_t space) {
    return space ? Fmt("%s%us%u", r, reg, space) : Fmt("%s%u", r, reg);
}

static std::string RootsStr(Capture* c, Pipe& p, const std::vector<uint64_t>& refs) {
    std::string s;
    RootSigRec* rs = p.rs ? FindRs(p.rs) : nullptr;
    if (p.rs) { c->rss.insert(p.rs); s += rs ? Fmt(" | rs=#%d", rs->id) : " | rs=?"; }
    for (uint32_t i = 0; i < 64; ++i) {
        RootSlot& sl = p.s[i];
        const RsParam* pr = (rs && rs->parsed && i < rs->params.size()) ? &rs->params[i] : nullptr;
        if (sl.kind == RK_NONE) continue;
        if (sl.kind == RK_CONST) {
            uint32_t n = pr ? pr->num32 : sl.maxSet;
            if (n == 0 || n > 64) n = sl.maxSet;
            uint64_t h = AddBlob(c, sl.vals, n * 4);
            c->rcHashes.insert(h); c->rcSets++;
            s += Fmt(" r%u:CONST(%sn=%u)=rc-%s", i, pr ? (RegName("b", pr->reg, pr->space) + ",").c_str() : "", n, H16(h).c_str());
        } else if (sl.kind == RK_CBV) {
            auto it = std::upper_bound(refs.begin(), refs.end(), sl.v);   // ring-allocation size heuristic
            uint64_t size = it != refs.end() ? *it - sl.v : kMaxBlob;
            s += Fmt(" r%u:CBV(%sva=0x%llx,size<=%llu)", i, pr ? (RegName("b", pr->reg, pr->space) + ",").c_str() : "", (unsigned long long)sl.v,
                     (unsigned long long)std::min(size, kMaxBlob)) + ResolveCB(c, sl.v, size, false);
        } else if (sl.kind == RK_SRV || sl.kind == RK_UAV) {
            s += Fmt(" r%u:%s(va=0x%llx)", i, sl.kind == RK_SRV ? "SRV" : "UAV", (unsigned long long)sl.v);
        } else if (sl.kind == RK_TABLE) {
            s += Fmt(" r%u:TABLE(gpu=0x%llx", i, (unsigned long long)sl.v);
            if (!pr) { s += ",layout unknown)"; c->unresolved["table: root signature unknown"]++; continue; }
            int nsrv = 0, nuav = 0, nsamp = 0;
            for (auto& r : pr->ranges) {
                if (r.type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV) nsrv += r.num == UINT_MAX ? 1 : r.num;
                else if (r.type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV) nuav += r.num == UINT_MAX ? 1 : r.num;
                else if (r.type == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER) nsamp += r.num;
            }
            s += Fmt(",srv=%d,uav=%d,samp=%d)", nsrv, nuav, nsamp);
            for (auto& r : pr->ranges) {
                if (r.type != D3D12_DESCRIPTOR_RANGE_TYPE_CBV) continue;
                uint32_t cnt = r.num == UINT_MAX ? 16 : std::min<uint32_t>(r.num, 16);
                for (uint32_t k = 0; k < cnt; ++k) {
                    uint64_t gpu = sl.v + (uint64_t)(r.offset + k) * g_cbvInc;
                    DescShadow e = {};
                    bool found;
                    { SrwS lk(&g_heapLock); DescShadow* d = FindDescGpu(gpu, nullptr); found = d != nullptr; if (d) e = *d; }
                    std::string slot = Fmt(" r%u.%s", i, RegName("b", r.base + k, r.space).c_str());
                    if (!found) { s += slot + ":CBV" + Fmt("=UNRESOLVED(%s)", "descriptor heap for GPU handle unknown"); c->unresolved["table: descriptor heap for GPU handle unknown"]++; }
                    else if (e.kind != DK_CBV) {
                        const char* why = e.kind == DK_NONE ? "table: descriptor not tracked (never written via hooked calls)" : e.kind == DK_NULL ? "table: null CBV" : "table: descriptor is not a CBV";
                        s += slot + Fmt(":CBV=UNRESOLVED(%s)", why); c->unresolved[why]++;
                    } else s += slot + Fmt(":CBV(va=0x%llx,size=%u)", (unsigned long long)e.a, e.size) + ResolveCB(c, e.a, e.size, true);
                }
            }
        }
    }
    return s;
}

static std::string PsoStr(Capture* c, void* pso) {
    if (!pso) return " | pso=none";
    c->psos.insert(pso);
    PsoRec* p = FindPso(pso);
    if (!p) return Fmt(" | pso=?%p", pso);
    std::string s = Fmt(" | pso=#%d:%s", p->id, H16(p->hash).c_str());
    for (int i = 0; i < 8; ++i) if (p->sh[i]) s += Fmt(" %s=%s", kShName[i], H16(p->sh[i]).c_str());
    return s;
}

static void Replay(Capture* c, const std::string& ql, uint32_t listIdx, uint32_t listId, void* list, int type, const uint8_t* data, size_t len) {
    std::string& o = c->listing;
    o += Fmt("-- list[%u] L%u %p type=%s recorded bytes=%zu\n", listIdx, listId, list, QueueTypeName(type), len);
    // pre-pass: root CBV addresses in this list (size heuristic for root CBVs, which carry no size)
    std::vector<uint64_t> refs;
    for (size_t p = 0; p + 4 <= len;) {
        uint16_t op, l; memcpy(&op, data + p, 2); memcpy(&l, data + p + 2, 2);
        if ((op == OP_GCBV || op == OP_CCBV) && l >= sizeof(RecVa)) { RecVa v; memcpy(&v, data + p + 4, sizeof(v)); refs.push_back(v.va); }
        p += 4 + l;
    }
    std::sort(refs.begin(), refs.end()); refs.erase(std::unique(refs.begin(), refs.end()), refs.end());

    RState* st = new RState();
    memset(&st->g, 0, sizeof(Pipe)); memset(&st->c, 0, sizeof(Pipe));
    uint32_t cmd = 0;
    for (size_t p = 0; p + 4 <= len; ++cmd) {
        uint16_t op, l; memcpy(&op, data + p, 2); memcpy(&l, data + p + 2, 2);
        const uint8_t* a = data + p + 4;
        p += 4 + l;
        if (p > len) break;
        auto pipeFor = [&](bool compute) -> Pipe& { return compute ? st->c : st->g; };
        switch (op) {
        case OP_RESET: { RecPtr r; memcpy(&r, a, sizeof(r)); st->pso = r.p; break; }
        case OP_PSO: { RecPtr r; memcpy(&r, a, sizeof(r)); st->pso = r.p; break; }
        case OP_GRS: case OP_CRS: { RecPtr r; memcpy(&r, a, sizeof(r)); Pipe& pp = pipeFor(op == OP_CRS);
            if (pp.rs != r.p) memset(pp.s, 0, sizeof(pp.s));   // changing the root signature invalidates bindings
            pp.rs = r.p; break; }
        case OP_GCONST: case OP_CCONST: {
            RecConst h; memcpy(&h, a, sizeof(h));
            if (h.idx >= 64) break;
            RootSlot& sl = pipeFor(op == OP_CCONST).s[h.idx];
            if (sl.kind != RK_CONST) { memset(&sl, 0, sizeof(sl)); sl.kind = RK_CONST; }
            for (uint32_t k = 0; k < h.n && h.off + k < 64; ++k) memcpy(&sl.vals[h.off + k], a + sizeof(h) + 4 * k, 4);
            sl.maxSet = std::max(sl.maxSet, std::min<uint32_t>(64, h.off + h.n));
            break; }
        case OP_GCBV: case OP_GSRV: case OP_GUAV: case OP_CCBV: case OP_CSRV: case OP_CUAV: case OP_GTAB: case OP_CTAB: {
            RecVa v; memcpy(&v, a, sizeof(v));
            if (v.idx >= 64) break;
            bool comp = op == OP_CCBV || op == OP_CSRV || op == OP_CUAV || op == OP_CTAB;
            RootSlot& sl = pipeFor(comp).s[v.idx];
            sl.kind = (op == OP_GCBV || op == OP_CCBV) ? RK_CBV : (op == OP_GSRV || op == OP_CSRV) ? RK_SRV : (op == OP_GUAV || op == OP_CUAV) ? RK_UAV : RK_TABLE;
            sl.v = v.va; break; }
        case OP_TOPO: memcpy(&st->topo, a, 4); break;
        case OP_VB: { RecVB h; memcpy(&h, a, sizeof(h));
            for (uint32_t k = 0; k < h.n && h.start + k < 16; ++k) memcpy(&st->vb[h.start + k], a + sizeof(h) + k * sizeof(D3D12_VERTEX_BUFFER_VIEW), sizeof(D3D12_VERTEX_BUFFER_VIEW));
            st->nvb = std::max(st->nvb, std::min<uint32_t>(16, h.start + h.n)); break; }
        case OP_IB: { RecIB h; memcpy(&h, a, sizeof(h)); st->hasIb = h.has != 0; st->ib = h.v; break; }
        case OP_VP: { RecVP h; memcpy(&h, a, sizeof(h)); st->nvp = h.n; st->vp = h.v; break; }
        case OP_SC: { RecSC h; memcpy(&h, a, sizeof(h)); st->nsc = h.n; st->sc = h.r; break; }
        case OP_OM: case OP_BEGINRP: {
            RecOM h; memcpy(&h, a, sizeof(h));
            st->nrt = std::min<uint32_t>(h.n, 8);
            for (uint32_t k = 0; k < st->nrt; ++k) memcpy(&st->rt[k], a + sizeof(h) + k * sizeof(RecTarget), sizeof(RecTarget));
            st->hasDs = h.hasDs != 0; st->ds = h.ds;
            std::string t = Fmt("  %s rt=[", op == OP_OM ? "OM" : "BEGIN_RP");
            for (uint32_t k = 0; k < st->nrt; ++k) { t += (k ? " " : "") + TargetStr(st->rt[k]); c->targets.insert(st->rt[k].ri); }
            t += "] ds=" + (st->hasDs ? TargetStr(st->ds) : std::string("none"));
            if (st->hasDs) c->targets.insert(st->ds.ri);
            o += t + "\n"; break; }
        case OP_ENDRP: o += "  END_RP\n"; break;
        case OP_HEAPS: break;
        case OP_CLEARRT: { RecClearRT h; memcpy(&h, a, sizeof(h)); o += Fmt("  CLEAR_RT %s color=(%g,%g,%g,%g)\n", TargetStr(h.t).c_str(), h.c[0], h.c[1], h.c[2], h.c[3]); break; }
        case OP_CLEARDS: { RecClearDS h; memcpy(&h, a, sizeof(h)); o += Fmt("  CLEAR_DS %s flags=0x%x depth=%g stencil=%u\n", TargetStr(h.t).c_str(), h.flags, h.d, h.s); break; }
        case OP_RESOLVE: case OP_COPYRES: { RecTwo h; memcpy(&h, a, sizeof(h));
            ResInfo* d = FindResource(h.a); ResInfo* s = FindResource(h.b);
            o += Fmt("  %s dst=%s src=%s%s\n", op == OP_RESOLVE ? "RESOLVE" : "COPY_RESOURCE", d ? Fmt("#%d", d->id).c_str() : Fmt("%p", h.a).c_str(),
                     s ? Fmt("#%d", s->id).c_str() : Fmt("%p", h.b).c_str(), op == OP_RESOLVE ? Fmt(" fmt=%s", FmtName((DXGI_FORMAT)h.fmt)).c_str() : "");
            break; }
        case OP_COPYTEX: break;
        case OP_BUNDLE: o += "  EXECUTE_BUNDLE (bundle contents not traced)\n"; break;
        case OP_COPYBUF: {
            RecCopyBuf h; memcpy(&h, a, sizeof(h));
            BufRec* d = FindBufRes(h.dst); BufRec* s = FindBufRes(h.src);
            std::string note = "not snapshotted";
            if (d && s && s->cpu.load() && h.srcOff < s->size) {
                uint64_t n = std::min<uint64_t>({h.n, kMaxBlob, s->size - h.srcOff});
                Capture::Shadow sh; sh.va = d->va + h.dstOff; sh.bytes.resize((size_t)n);
                if (SafeCopy(&sh.bytes[0], s->cpu.load() + h.srcOff, (size_t)n)) { c->shadows.push_back(std::move(sh)); note = Fmt("snapshot %llu bytes", n); c->bytesRead += n; }
            } else if (!s || !s->cpu.load()) note = "source not CPU-mapped";
            o += Fmt("  COPY_BUFFER dst=%p+%llu (va 0x%llx) src=%p+%llu n=%llu: %s\n", h.dst, (unsigned long long)h.dstOff,
                     d ? (unsigned long long)(d->va + h.dstOff) : 0ull, h.src, (unsigned long long)h.srcOff, (unsigned long long)h.n, note.c_str());
            break; }
        case OP_DRAW: case OP_DRAWIDX: case OP_DISPATCH: case OP_EI: {
            std::string call; bool compute = false;
            if (op == OP_DRAW) { RecDraw d; memcpy(&d, a, sizeof(d)); call = Fmt("DrawInstanced(vtx=%u,inst=%u,startVtx=%u,startInst=%u)", d.a, d.b, d.c, (uint32_t)d.d); c->draws++; }
            else if (op == OP_DRAWIDX) { RecDraw d; memcpy(&d, a, sizeof(d)); call = Fmt("DrawIndexedInstanced(idx=%u,inst=%u,startIdx=%u,baseVtx=%d,startInst=%u)", d.a, d.b, d.c, d.d, d.e); c->draws++; }
            else if (op == OP_DISPATCH) { RecDraw d; memcpy(&d, a, sizeof(d)); call = Fmt("Dispatch(%u,%u,%u)", d.a, d.b, d.c); compute = true; c->dispatches++; }
            else { RecEI e; memcpy(&e, a, sizeof(e)); call = Fmt("ExecuteIndirect(sig=%p,max=%u,args=%p+%llu,count=%p+%llu)", e.sig, e.max, e.arg, (unsigned long long)e.argOff, e.cnt, (unsigned long long)e.cntOff); c->eis++;
                   PsoRec* pr = FindPso(st->pso); compute = pr && pr->compute; }
            std::string line = Fmt("D %llu %s q=%s L%u c%u", (unsigned long long)++c->order, call.c_str(), ql.c_str(), listId, cmd);
            line += PsoStr(c, st->pso);
            if (!compute) {
                line += Fmt(" | topo=%u", st->topo);
                if (st->nvp) line += Fmt(" | vp=%g,%g,%gx%g,%g-%g(n=%u)", st->vp.TopLeftX, st->vp.TopLeftY, st->vp.Width, st->vp.Height, st->vp.MinDepth, st->vp.MaxDepth, st->nvp);
                if (st->nsc) line += Fmt(" sc=%ld,%ld,%ld,%ld", st->sc.left, st->sc.top, st->sc.right, st->sc.bottom);
                line += " | rt=[";
                for (uint32_t k = 0; k < st->nrt; ++k) line += (k ? " " : "") + TargetStr(st->rt[k]);
                line += "] ds=" + (st->hasDs ? TargetStr(st->ds) : std::string("none"));
                line += " | vb=[";
                for (uint32_t k = 0; k < st->nvb; ++k) if (st->vb[k].SizeInBytes) line += Fmt("%u:%u/%u ", k, st->vb[k].SizeInBytes, st->vb[k].StrideInBytes);
                line += "]";
                if (st->hasIb) line += Fmt(" ib=%u/%s", st->ib.SizeInBytes, FmtName(st->ib.Format));
            }
            line += RootsStr(c, compute ? st->c : st->g, refs);
            o += line + "\n";
            break; }
        default: break;
        }
    }
    delete st;
}

void CapOnECL(const std::string& ql, UINT n, ID3D12CommandList* const* lists) {
    double t0 = NowSec();
    SrwX lk(&g_capLock);
    Capture* c = g_cap;
    if (!c) return;
    c->ecls++;
    c->listing += Fmt("== ECL #%llu %s lists=%u tid=%lu\n", (unsigned long long)c->ecls, ql.c_str(), n, GetCurrentThreadId());
    for (UINT i = 0; i < n && lists; ++i) {
        const uint8_t* d = nullptr; size_t len = 0; int type = -1; uint32_t id = 0; bool ovf = false;
        if (!lists[i] || !GetListRecording(lists[i], &d, &len, &type, &id, &ovf)) {
            c->listsUnrec++;
            c->listing += Fmt("-- list[%u] %p NOT RECORDED (reset before recording started, or not a traced graphics list)\n", i, (void*)lists[i]);
            continue;
        }
        c->listsRec++;
        if (ovf) { c->listsOverflow++; c->listing += "   (recording overflowed its cap; the tail of this list is missing)\n"; }
        Replay(c, ql, i, id, lists[i], type, d, len);
    }
    c->replayMs += (NowSec() - t0) * 1000.0;
}

// ---------------------------------------------------------------- writer
static bool WriteFileAll(const std::wstring& path, const void* p, size_t n) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD w = 0; BOOL ok = WriteFile(h, p, (DWORD)n, &w, nullptr);
    CloseHandle(h);
    return ok && w == n;
}
static const char* ParamTypeName(int t) {
    static const char* n[] = {"TABLE", "CONST", "CBV", "SRV", "UAV"};
    return (unsigned)t < 5 ? n[t] : "?";
}
static const char* RangeTypeName(int t) {
    static const char* n[] = {"SRV", "UAV", "CBV", "SAMPLER"};
    return (unsigned)t < 4 ? n[t] : "?";
}

static DWORD WINAPI WriterThread(void* p) {
    Capture* c = (Capture*)p;
    Guard([c] {
        double t0 = NowSec();
        wchar_t name[96];
        swprintf_s(name, L"\\frame-%04u%02u%02u-%02u%02u%02u-%03u", c->st.wYear, c->st.wMonth, c->st.wDay, c->st.wHour, c->st.wMinute, c->st.wSecond, c->st.wMilliseconds);
        std::wstring dir = g_logsDir + name;
        CreateDirectoryW(dir.c_str(), nullptr);
        CreateDirectoryW((dir + L"\\blobs").c_str(), nullptr);
        CreateDirectoryW((dir + L"\\shaders").c_str(), nullptr);
        std::string h = Fmt("# vrhook frame dump\nframe=%u captured_at=%04u-%02u-%02u %02u:%02u:%02u.%03u\n", c->frame, c->st.wYear, c->st.wMonth, c->st.wDay,
                            c->st.wHour, c->st.wMinute, c->st.wSecond, c->st.wMilliseconds);
        h += Fmt("ecl_calls=%llu lists_recorded=%llu lists_not_recorded=%llu lists_overflowed=%llu\n", c->ecls, c->listsRec, c->listsUnrec, c->listsOverflow);
        h += Fmt("draws=%llu dispatches=%llu execute_indirect=%llu\n", c->draws, c->dispatches, c->eis);
        uint64_t unres = 0; for (auto& e : c->unresolved) unres += e.second;
        h += Fmt("constant_refs_resolved=%llu (from in-frame CopyBufferRegion snapshots %llu, read after Unmap %llu) unresolved=%llu root_constant_sets=%llu\n",
                 c->cbResolved, c->cbFromShadow, c->cbAfterUnmap, unres, c->rcSets);
        for (auto& e : c->unresolved) h += Fmt("  unresolved[%s]=%llu\n", e.first.c_str(), e.second);
        h += Fmt("untracked_descriptor_copies_total=%llu (descriptor copies whose source/destination heap was unknown since start)\n", g_descUntracked.load());
        h += Fmt("blobs=%zu blob_bytes=%llu blobs_not_stored_size_cap=%llu bytes_read_from_gpu_upload_memory=%llu replay_cpu_ms=%.1f\n",
                 c->blobs.size(), c->blobBytes, c->blobsDropped, c->bytesRead, c->replayMs);
        h += Fmt("windows=%u (frames %u..%u). Present windows are labelled '######## WINDOW k'. The game queue is not aligned to Present,\n"
                 "so a game frame usually starts inside window 1 and ends inside window 2 or 3 (look for the shadow-map clears that start each game frame).\n",
                 c->window, c->firstFrame, c->firstFrame + c->window - 1);
        h += "format: D <order> <call>(args) q=<queue> L<list id> c<cmd index> | pso=#id:hash vs/ps/..=<bytecode hash> | topo | vp sc | rt=[#res:WxH:fmt:msN@descriptor] ds=.. | vb=[slot:size/stride] ib=size/fmt | rs=#id rN:KIND(...)=cb-<hash>|rc-<hash>|UNRESOLVED(reason)\n";
        h += "blob files: blobs/cb-<hash>.bin (constant buffer bytes, <=64KB; root CBV sizes are bounded by the next root CBV address used in the same list) and blobs/rc-<hash>.bin (root constants as set)\n";
        h += "\n## PSOs used\n";
        std::set<uint64_t> shaders;
        for (void* pp : c->psos) {
            PsoRec* r = FindPso(pp);
            if (!r) { h += Fmt("PSO ?%p (created before tracing or unknown)\n", pp); continue; }
            RootSigRec* rs = r->rs ? FindRs(r->rs) : nullptr;
            h += Fmt("PSO #%d hash=%s %s rs=%s", r->id, H16(r->hash).c_str(), r->compute ? "COMPUTE" : "GRAPHICS", rs ? Fmt("#%d", rs->id).c_str() : "-");
            for (int i = 0; i < 8; ++i) if (r->sh[i]) { h += Fmt(" %s=%s", kShName[i], H16(r->sh[i]).c_str()); shaders.insert(r->sh[i]); }
            h += " " + r->desc + "\n";
        }
        h += "\n## Root signatures used\n";
        for (void* rp : c->rss) {
            RootSigRec* r = FindRs(rp);
            if (!r) { h += Fmt("RS ?%p\n", rp); continue; }
            h += Fmt("RS #%d hash=%s params=%zu%s\n", r->id, H16(r->hash).c_str(), r->params.size(), r->parsed ? "" : " (could not deserialize)");
            for (size_t i = 0; i < r->params.size(); ++i) {
                auto& q = r->params[i];
                h += Fmt("  [%zu] %s vis=%d", i, ParamTypeName(q.type), q.vis);
                if (q.type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) h += Fmt(" %s n=%u", RegName("b", q.reg, q.space).c_str(), q.num32);
                else if (q.type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)
                    for (auto& rr : q.ranges) h += Fmt(" {%s base=%u space=%u n=%d off=%u}", RangeTypeName(rr.type), rr.base, rr.space, rr.num == UINT_MAX ? -1 : (int)rr.num, rr.offset);
                else h += Fmt(" reg=%u space=%u", q.reg, q.space);
                h += "\n";
            }
        }
        h += "\n## Render/depth targets bound in this frame\n";
        for (ResInfo* r : c->targets) if (r)
            h += Fmt("#%d %s %s origin=%s\n", r->id, DescStr(r->desc).c_str(), r->backbuffer ? "BACKBUFFER" : "", r->origin);
        h += "\n## Commands\n";
        std::string all = h + c->listing;
        WriteFileAll(dir + L"\\frame.txt", all.data(), all.size());
        uint64_t bytes = all.size();
        for (auto& b : c->blobs) {
            std::wstring f = dir + L"\\blobs\\" + (c->rcHashes.count(b.first) ? L"rc-" : L"cb-");
            wchar_t hx[20]; swprintf_s(hx, L"%016llx", (unsigned long long)b.first);
            WriteFileAll(f + hx + L".bin", b.second.data(), b.second.size());
            bytes += b.second.size();
        }
        size_t nsh = 0;
        for (uint64_t sh : shaders) {
            std::string bc;
            { SrwS lk(&g_regLock); auto it = g_shaders->find(sh); if (it != g_shaders->end()) bc = it->second; }
            if (bc.empty()) continue;
            wchar_t hx[20]; swprintf_s(hx, L"%016llx", (unsigned long long)sh);
            WriteFileAll(dir + L"\\shaders\\" + hx + L".bin", bc.data(), bc.size());
            bytes += bc.size(); ++nsh;
        }
        Logf("frame dump written: %ls  (%u windows from frame %u: %llu draws, %llu dispatches, %zu blobs, %zu shaders, %.1f MB, replay %.1f ms on render threads, write %.1f s)",
             dir.c_str(), c->window, c->frame, c->draws, c->dispatches, c->blobs.size(), nsh, bytes / 1048576.0, c->replayMs, NowSec() - t0);
    });
    delete c;
    g_capState = CS_IDLE;
    return 0;
}
