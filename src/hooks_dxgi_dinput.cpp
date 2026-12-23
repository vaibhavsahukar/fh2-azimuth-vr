// hooks_dxgi_dinput.cpp - DXGI factory / swap chain and DirectInput8 tracing (passive)
#include "capture.h"
#include <intrin.h>

// ================================================================ DXGI
#define SH(n, s) SlotHook n{s, {}, {}, 0}
SH(H_F_CreateSwapChain, "IDXGIFactory::CreateSwapChain");
SH(H_F2_CreateSwapChainForHwnd, "IDXGIFactory2::CreateSwapChainForHwnd");
SH(H_SC_Present, "IDXGISwapChain::Present");
SH(H_SC_SetFullscreenState, "IDXGISwapChain::SetFullscreenState");
SH(H_SC_ResizeBuffers, "IDXGISwapChain::ResizeBuffers");
SH(H_SC1_Present1, "IDXGISwapChain1::Present1");
SH(H_SC2_SetMaximumFrameLatency, "IDXGISwapChain2::SetMaximumFrameLatency");
SH(H_SC2_GetFrameLatencyWaitableObject, "IDXGISwapChain2::GetFrameLatencyWaitableObject");
SH(H_SC3_ResizeBuffers1, "IDXGISwapChain3::ResizeBuffers1");

static std::atomic<uint64_t> g_factories{0}, g_testPresents{0};

static const char* SwapEffectName(int e) {
    switch (e) { case 0: return "DISCARD"; case 1: return "SEQUENTIAL"; case 3: return "FLIP_SEQUENTIAL"; case 4: return "FLIP_DISCARD"; }
    return "?";
}
static std::string SwapFlagsStr(UINT f) {
    static const struct { UINT v; const char* n; } t[] = {
        {1, "NONPREROTATED"}, {2, "ALLOW_MODE_SWITCH"}, {4, "GDI_COMPATIBLE"}, {8, "RESTRICTED_CONTENT"},
        {16, "RESTRICT_SHARED_RESOURCE_DRIVER"}, {32, "DISPLAY_ONLY"}, {64, "FRAME_LATENCY_WAITABLE_OBJECT"},
        {128, "FOREGROUND_LAYER"}, {256, "FULLSCREEN_VIDEO"}, {512, "YUV_VIDEO"}, {1024, "HW_PROTECTED"},
        {2048, "ALLOW_TEARING"}, {4096, "RESTRICTED_TO_ALL_HOLOGRAPHIC_DISPLAYS"}};
    std::string s;
    for (auto& e : t) if (f & e.v) { if (!s.empty()) s += '|'; s += e.n; }
    return s.empty() ? "none" : s;
}
static std::string WindowStr(HWND h) {
    if (!h || !IsWindow(h)) return Fmt("hwnd=%p (invalid)", (void*)h);
    RECT rc = {}; GetClientRect(h, &rc);
    wchar_t title[128] = {}, cls[128] = {};
    InternalGetWindowText(h, title, 127);      // never sends messages (no cross-thread deadlock risk)
    GetClassNameW(h, cls, 127);
    return Fmt("hwnd=%p client=%ldx%ld style=0x%llX title=\"%ls\" class=\"%ls\"", (void*)h, rc.right - rc.left, rc.bottom - rc.top,
               (unsigned long long)GetWindowLongPtrW(h, GWL_STYLE), title, cls);
}

static void RegisterBackbuffers(IDXGISwapChain* sc, const char* why) {
    DXGI_SWAP_CHAIN_DESC d = {};
    if (FAILED(sc->GetDesc(&d))) return;
    std::string s = Fmt("swapchain %p backbuffers (%s):", (void*)sc, why);
    for (UINT i = 0; i < d.BufferCount && i < 16; ++i) {
        ID3D12Resource* r = nullptr;
        if (SUCCEEDED(sc->GetBuffer(i, __uuidof(ID3D12Resource), (void**)&r)) && r) {
            D3D12_RESOURCE_DESC rd = r->GetDesc();
            ResInfo* ri = RegisterResource(r, rd, "swapchain", true);
            s += Fmt(" [%u]=%p #%d %s", i, (void*)r, ri ? ri->id : -1, DescStr(rd).c_str());
            r->Release();
        } else s += Fmt(" [%u]=(GetBuffer as ID3D12Resource failed)", i);
    }
    Logf("%s", s.c_str());
}

static thread_local int tl_presentDepth = 0;
static LARGE_INTEGER QpcNow() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t; }
static double QpcMs(LARGE_INTEGER a, LARGE_INTEGER b) { static LARGE_INTEGER f = [] { LARGE_INTEGER x; QueryPerformanceFrequency(&x); return x; }(); return double(b.QuadPart - a.QuadPart) * 1000.0 / double(f.QuadPart); }

template <int K> HRESULT STDMETHODCALLTYPE D_Present(IDXGISwapChain* s, UINT sync, UINT flags) {
    if (tl_presentDepth == 0 && !(flags & DXGI_PRESENT_TEST)) Guard([&] { VrOnPresentPre(s); });   // Phase 9: copy into the OpenXR eye image
    LARGE_INTEGER t0 = QpcNow();
    ++tl_presentDepth;
    HRESULT hr = ORIG(H_SC_Present, D_Present)(s, sync, flags);
    --tl_presentDepth;
    LARGE_INTEGER t1 = QpcNow();
    if (tl_presentDepth == 0) Guard([&] {
        if (flags & DXGI_PRESENT_TEST) { g_testPresents++; return; }
        if (FAILED(hr) || hr != S_OK) { static std::atomic<int> n{0}; if (++n <= 20) Logf("Present returned 0x%08lX", hr); }
        OnPresentFrame(s, sync, flags, 0, QpcMs(t0, t1));
    });
    return hr;
}
template <int K> HRESULT STDMETHODCALLTYPE D_Present1(IDXGISwapChain1* s, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* p) {
    if (tl_presentDepth == 0 && !(flags & DXGI_PRESENT_TEST)) Guard([&] { VrOnPresentPre(s); });
    LARGE_INTEGER t0 = QpcNow();
    ++tl_presentDepth;
    HRESULT hr = ORIG(H_SC1_Present1, D_Present1)(s, sync, flags, p);
    --tl_presentDepth;
    LARGE_INTEGER t1 = QpcNow();
    if (tl_presentDepth == 0) Guard([&] {
        if (flags & DXGI_PRESENT_TEST) { g_testPresents++; return; }
        if (FAILED(hr) || hr != S_OK) { static std::atomic<int> n{0}; if (++n <= 20) Logf("Present1 returned 0x%08lX", hr); }
        static std::atomic<int> np{0};
        if (p && (p->DirtyRectsCount || p->pScrollRect) && ++np <= 5) Logf("Present1 with dirty rects=%u scroll=%s", p->DirtyRectsCount, p->pScrollRect ? "yes" : "no");
        OnPresentFrame(s, sync, flags, 1, QpcMs(t0, t1));
    });
    return hr;
}
template <int K> HRESULT STDMETHODCALLTYPE D_SetFullscreenState(IDXGISwapChain* s, BOOL fs, IDXGIOutput* o) {
    HRESULT hr = ORIG(H_SC_SetFullscreenState, D_SetFullscreenState)(s, fs, o);
    Guard([&] { Logf("SetFullscreenState swapchain=%p fullscreen=%d output=%p hr=0x%08lX", (void*)s, fs, (void*)o, hr); });
    return hr;
}
template <int K> HRESULT STDMETHODCALLTYPE D_ResizeBuffers(IDXGISwapChain* s, UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT fl) {
    Guard([&] { VrOnResizePre(s); });
    HRESULT hr = ORIG(H_SC_ResizeBuffers, D_ResizeBuffers)(s, n, w, h, f, fl);
    Guard([&] {
        Logf("ResizeBuffers swapchain=%p count=%u %ux%u fmt=%s flags=%s hr=0x%08lX", (void*)s, n, w, h, FmtName(f), SwapFlagsStr(fl).c_str(), hr);
        if (SUCCEEDED(hr)) { RegisterBackbuffers(s, "after ResizeBuffers"); NoteNewSwapChain(); }
    });
    return hr;
}
template <int K> HRESULT STDMETHODCALLTYPE D_ResizeBuffers1(IDXGISwapChain3* s, UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT fl, const UINT* nodes, IUnknown* const* qs) {
    Guard([&] { VrOnResizePre(s); });
    HRESULT hr = ORIG(H_SC3_ResizeBuffers1, D_ResizeBuffers1)(s, n, w, h, f, fl, nodes, qs);
    Guard([&] {
        std::string ql;
        for (UINT i = 0; qs && i < n && i < 8; ++i) ql += " " + QueueLabel(qs[i]);
        Logf("ResizeBuffers1 swapchain=%p count=%u %ux%u fmt=%s flags=%s queues:%s hr=0x%08lX", (void*)s, n, w, h, FmtName(f), SwapFlagsStr(fl).c_str(), ql.c_str(), hr);
        if (SUCCEEDED(hr)) { RegisterBackbuffers(s, "after ResizeBuffers1"); NoteNewSwapChain(); }
    });
    return hr;
}
template <int K> HRESULT STDMETHODCALLTYPE D_SetMaximumFrameLatency(IDXGISwapChain2* s, UINT n) {
    HRESULT hr = ORIG(H_SC2_SetMaximumFrameLatency, D_SetMaximumFrameLatency)(s, n);
    Guard([&] { Logf("SetMaximumFrameLatency swapchain=%p latency=%u hr=0x%08lX", (void*)s, n, hr); });
    return hr;
}
template <int K> HANDLE STDMETHODCALLTYPE D_GetFrameLatencyWaitableObject(IDXGISwapChain2* s) {
    HANDLE h = ORIG(H_SC2_GetFrameLatencyWaitableObject, D_GetFrameLatencyWaitableObject)(s);
    Guard([&] { static std::atomic<int> n{0}; if (++n <= 5) Logf("GetFrameLatencyWaitableObject swapchain=%p -> %p", (void*)s, h); });
    return h;
}

static void HookSwapChain(IUnknown* obj) {
    IDXGISwapChain* sc = nullptr;
    if (FAILED(obj->QueryInterface(__uuidof(IDXGISwapChain), (void**)&sc)) || !sc) return;
    int ver = 0;
    const IID* ids[] = {&__uuidof(IDXGISwapChain1), &__uuidof(IDXGISwapChain2), &__uuidof(IDXGISwapChain3), &__uuidof(IDXGISwapChain4)};
    for (int i = 0; i < 4; ++i) { IUnknown* u = nullptr; if (SUCCEEDED(sc->QueryInterface(*ids[i], (void**)&u)) && u) { ver = i + 1; u->Release(); } }
    void** vt = *(void***)sc;
    std::vector<SlotReq> r = {
        {&H_SC_Present, g_slots.SC_Present, DET4(D_Present)},
        {&H_SC_SetFullscreenState, g_slots.SC_SetFullscreenState, DET4(D_SetFullscreenState)},
        {&H_SC_ResizeBuffers, g_slots.SC_ResizeBuffers, DET4(D_ResizeBuffers)},
    };
    if (ver >= 1) r.push_back({&H_SC1_Present1, g_slots.SC1_Present1, DET4(D_Present1)});
    if (ver >= 2) {
        r.push_back({&H_SC2_SetMaximumFrameLatency, g_slots.SC2_SetMaximumFrameLatency, DET4(D_SetMaximumFrameLatency)});
        r.push_back({&H_SC2_GetFrameLatencyWaitableObject, g_slots.SC2_GetFrameLatencyWaitableObject, DET4(D_GetFrameLatencyWaitableObject)});
    }
    if (ver >= 3) r.push_back({&H_SC3_ResizeBuffers1, g_slots.SC3_ResizeBuffers1, DET4(D_ResizeBuffers1)});
    Logf("swapchain %p supports up to IDXGISwapChain%d, vtable %s", (void*)sc, ver, ModuleOf(vt).c_str());
    InstallSlots("IDXGISwapChain", vt, r.data(), (int)r.size());
    sc->Release();
}

static void PostSwapChain(const char* api, IUnknown* dev, HWND hwnd, std::string descStr, IUnknown* sc, HRESULT hr) {
    std::string q = dev ? QueueLabel(dev) : "null";
    Logf("%s hr=0x%08lX -> swapchain %p ; device/queue arg=%p %s ; %s ; %s", api, hr, (void*)sc, (void*)dev, q.c_str(), descStr.c_str(), WindowStr(hwnd).c_str());
    if (!sc || FAILED(hr)) return;
    RegisterQueueForSwapchain(dev, sc);
    VrOnSwapchain(sc, dev);
    HookSwapChain(sc);
    IDXGISwapChain* s = nullptr;
    if (SUCCEEDED(sc->QueryInterface(__uuidof(IDXGISwapChain), (void**)&s)) && s) { RegisterBackbuffers(s, "at creation"); s->Release(); }
    NoteNewSwapChain();
}
template <int K> HRESULT STDMETHODCALLTYPE D_CreateSwapChainForHwnd(IDXGIFactory2* s, IUnknown* dev, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1* d,
                                                                  const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fs, IDXGIOutput* out, IDXGISwapChain1** pp) {
    HRESULT hr = ORIG(H_F2_CreateSwapChainForHwnd, D_CreateSwapChainForHwnd)(s, dev, hwnd, d, fs, out, pp);
    Guard([&] {
        std::string ds = d ? Fmt("desc %ux%u fmt=%s stereo=%d samples=%u usage=0x%X buffers=%u scaling=%d swapEffect=%s alpha=%d flags=%s",
                                 d->Width, d->Height, FmtName(d->Format), d->Stereo, d->SampleDesc.Count, d->BufferUsage, d->BufferCount,
                                 d->Scaling, SwapEffectName(d->SwapEffect), d->AlphaMode, SwapFlagsStr(d->Flags).c_str()) : "desc=null";
        if (fs) ds += Fmt(" ; fullscreenDesc windowed=%d refresh=%u/%u scanline=%d scaling=%d", fs->Windowed, fs->RefreshRate.Numerator,
                          fs->RefreshRate.Denominator, fs->ScanlineOrdering, fs->Scaling);
        else ds += " ; fullscreenDesc=null";
        ds += Fmt(" ; restrictToOutput=%p", (void*)out);
        PostSwapChain("CreateSwapChainForHwnd", dev, hwnd, ds, (SUCCEEDED(hr) && pp) ? *pp : nullptr, hr);
    });
    return hr;
}
template <int K> HRESULT STDMETHODCALLTYPE D_CreateSwapChain(IDXGIFactory* s, IUnknown* dev, DXGI_SWAP_CHAIN_DESC* d, IDXGISwapChain** pp) {
    HRESULT hr = ORIG(H_F_CreateSwapChain, D_CreateSwapChain)(s, dev, d, pp);
    Guard([&] {
        std::string ds = d ? Fmt("desc %ux%u fmt=%s refresh=%u/%u samples=%u usage=0x%X buffers=%u windowed=%d swapEffect=%s flags=%s",
                                 d->BufferDesc.Width, d->BufferDesc.Height, FmtName(d->BufferDesc.Format), d->BufferDesc.RefreshRate.Numerator,
                                 d->BufferDesc.RefreshRate.Denominator, d->SampleDesc.Count, d->BufferUsage, d->BufferCount, d->Windowed,
                                 SwapEffectName(d->SwapEffect), SwapFlagsStr(d->Flags).c_str()) : "desc=null";
        PostSwapChain("CreateSwapChain", dev, d ? d->OutputWindow : nullptr, ds, (SUCCEEDED(hr) && pp) ? *pp : nullptr, hr);
    });
    return hr;
}

void HookDxgiFactory(IUnknown* f, const char* why) {
    IDXGIFactory* f0 = nullptr;
    if (SUCCEEDED(f->QueryInterface(__uuidof(IDXGIFactory), (void**)&f0)) && f0) {
        SlotReq r[] = {{&H_F_CreateSwapChain, g_slots.F_CreateSwapChain, DET4(D_CreateSwapChain)}};
        InstallSlots("IDXGIFactory", *(void***)f0, r, 1);
        f0->Release();
    }
    IDXGIFactory2* f2 = nullptr;
    if (SUCCEEDED(f->QueryInterface(__uuidof(IDXGIFactory2), (void**)&f2)) && f2) {
        SlotReq r[] = {{&H_F2_CreateSwapChainForHwnd, g_slots.F2_CreateSwapChainForHwnd, DET4(D_CreateSwapChainForHwnd)}};
        InstallSlots("IDXGIFactory2", *(void***)f2, r, 1);
        f2->Release();
    } else Logf("factory from %s does not support IDXGIFactory2", why);
}

HRESULT WINAPI Hk_CreateDXGIFactory(REFIID r, void** pp) {
    HRESULT hr = o_CreateDXGIFactory(r, pp);
    void* ra = _ReturnAddress();
    Guard([&] { uint64_t n = ++g_factories; void* f = (SUCCEEDED(hr) && pp) ? *pp : nullptr;
                if (n <= 20) Logf("CreateDXGIFactory #%llu riid=%s hr=0x%08lX -> %p (caller %s)", n, IidName(r).c_str(), hr, f, ModuleOf(ra).c_str());
                if (f) HookDxgiFactory((IUnknown*)f, "CreateDXGIFactory"); });
    return hr;
}
HRESULT WINAPI Hk_CreateDXGIFactory1(REFIID r, void** pp) {
    HRESULT hr = o_CreateDXGIFactory1(r, pp);
    void* ra = _ReturnAddress();
    Guard([&] { uint64_t n = ++g_factories; void* f = (SUCCEEDED(hr) && pp) ? *pp : nullptr;
                if (n <= 20) Logf("CreateDXGIFactory1 #%llu riid=%s hr=0x%08lX -> %p (caller %s)", n, IidName(r).c_str(), hr, f, ModuleOf(ra).c_str());
                if (f) HookDxgiFactory((IUnknown*)f, "CreateDXGIFactory1"); });
    return hr;
}
HRESULT WINAPI Hk_CreateDXGIFactory2(UINT fl, REFIID r, void** pp) {
    HRESULT hr = o_CreateDXGIFactory2(fl, r, pp);
    void* ra = _ReturnAddress();
    Guard([&] { uint64_t n = ++g_factories; void* f = (SUCCEEDED(hr) && pp) ? *pp : nullptr;
                if (n <= 20) Logf("CreateDXGIFactory2 #%llu flags=0x%X riid=%s hr=0x%08lX -> %p (caller %s)", n, fl, IidName(r).c_str(), hr, f, ModuleOf(ra).c_str());
                if (f) HookDxgiFactory((IUnknown*)f, "CreateDXGIFactory2"); });
    return hr;
}

// ================================================================ DirectInput8
SH(H_DIW_CreateDevice, "IDirectInput8W::CreateDevice");
SH(H_DIW_EnumDevices, "IDirectInput8W::EnumDevices");
SH(H_DIA_CreateDevice, "IDirectInput8A::CreateDevice");
SH(H_DIA_EnumDevices, "IDirectInput8A::EnumDevices");

static std::atomic<uint64_t> g_enumCalls{0}, g_diCreates{0};
static SRWLOCK g_diLock = SRWLOCK_INIT;
static std::vector<GUID>* g_diSeen = new std::vector<GUID>();

static const char* DevTypeName(DWORD t) {
    static const char* n[] = {"DEVICE","MOUSE","KEYBOARD","JOYSTICK","GAMEPAD","DRIVING","FLIGHT","1STPERSON","DEVICECTRL","SCREENPOINTER","REMOTE","SUPPLEMENTAL"};
    BYTE b = LOBYTE(t);
    return (b >= 0x11 && b <= 0x1C) ? n[b - 0x11] : "?";
}
static void NoteDevice(const GUID& inst, const GUID& prod, DWORD type, const std::string& iname, const std::string& pname) {
    {
        SrwX lk(&g_diLock);
        for (auto& g : *g_diSeen) if (InlineIsEqualGUID(g, inst)) return;
        if (g_diSeen->size() > 64) return;
        g_diSeen->push_back(inst);
    }
    BYTE t = LOBYTE(type);
    Logf("DirectInput device enumerated: \"%s\" product=\"%s\" type=%s(0x%02X) subtype=0x%02X%s productGuid=%s (VID 0x%04X PID 0x%04X) instance=%s",
         iname.c_str(), pname.c_str(), DevTypeName(type), t, HIBYTE(LOWORD(type)), t == DI8DEVTYPE_DRIVING ? "  <-- RACING WHEEL CLASS" : "",
         GuidStr(prod).c_str(), LOWORD(prod.Data1), HIWORD(prod.Data1), GuidStr(inst).c_str());
}
struct EnumCtx { LPDIENUMDEVICESCALLBACKW w; LPDIENUMDEVICESCALLBACKA a; void* ref; int count; };
static BOOL CALLBACK EnumCbW(LPCDIDEVICEINSTANCEW i, LPVOID p) {
    EnumCtx* c = (EnumCtx*)p;
    Guard([&] { c->count++; if (i) NoteDevice(i->guidInstance, i->guidProduct, i->dwDevType, Fmt("%ls", i->tszInstanceName), Fmt("%ls", i->tszProductName)); });
    return c->w(i, c->ref);
}
static BOOL CALLBACK EnumCbA(LPCDIDEVICEINSTANCEA i, LPVOID p) {
    EnumCtx* c = (EnumCtx*)p;
    Guard([&] { c->count++; if (i) NoteDevice(i->guidInstance, i->guidProduct, i->dwDevType, Fmt("%s", i->tszInstanceName), Fmt("%s", i->tszProductName)); });
    return c->a(i, c->ref);
}
static void LogEnum(const char* api, DWORD type, DWORD flags, HRESULT hr, int count) {
    uint64_t n = ++g_enumCalls;
    if (n <= 5) Logf("%s #%llu devType=0x%X flags=0x%X hr=0x%08lX -> %d devices reported", api, n, type, flags, hr, count);
    else if (n == 6 || (n % 100) == 0) Logf("%s called %llu times so far (only new devices are logged)", api, n);
}
template <int K> HRESULT STDMETHODCALLTYPE D_DIW_EnumDevices(IDirectInput8W* s, DWORD type, LPDIENUMDEVICESCALLBACKW cb, LPVOID ref, DWORD fl) {
    if (!cb) return ORIG(H_DIW_EnumDevices, D_DIW_EnumDevices)(s, type, cb, ref, fl);
    EnumCtx c{cb, nullptr, ref, 0};
    HRESULT hr = ORIG(H_DIW_EnumDevices, D_DIW_EnumDevices)(s, type, EnumCbW, &c, fl);
    Guard([&] { LogEnum("IDirectInput8W::EnumDevices", type, fl, hr, c.count); });
    return hr;
}
template <int K> HRESULT STDMETHODCALLTYPE D_DIA_EnumDevices(IDirectInput8A* s, DWORD type, LPDIENUMDEVICESCALLBACKA cb, LPVOID ref, DWORD fl) {
    if (!cb) return ORIG(H_DIA_EnumDevices, D_DIA_EnumDevices)(s, type, cb, ref, fl);
    EnumCtx c{nullptr, cb, ref, 0};
    HRESULT hr = ORIG(H_DIA_EnumDevices, D_DIA_EnumDevices)(s, type, EnumCbA, &c, fl);
    Guard([&] { LogEnum("IDirectInput8A::EnumDevices", type, fl, hr, c.count); });
    return hr;
}
static std::string KnownDevGuid(REFGUID g) {
    if (InlineIsEqualGUID(g, GUID_SysKeyboard)) return "GUID_SysKeyboard";
    if (InlineIsEqualGUID(g, GUID_SysMouse)) return "GUID_SysMouse";
    return GuidStr(g);
}
template <int K> HRESULT STDMETHODCALLTYPE D_DIW_CreateDevice(IDirectInput8W* s, REFGUID g, LPDIRECTINPUTDEVICE8W* pp, LPUNKNOWN o) {
    HRESULT hr = ORIG(H_DIW_CreateDevice, D_DIW_CreateDevice)(s, g, pp, o);
    Guard([&] {
        uint64_t n = ++g_diCreates; if (n > 40) return;
        std::string info;
        if (SUCCEEDED(hr) && pp && *pp) {
            DIDEVICEINSTANCEW di = {}; di.dwSize = sizeof(di);
            if (SUCCEEDED((*pp)->GetDeviceInfo(&di))) info = Fmt("\"%ls\" type=%s(0x%02X)", di.tszProductName, DevTypeName(di.dwDevType), LOBYTE(di.dwDevType));
        }
        Logf("IDirectInput8W::CreateDevice #%llu %s hr=0x%08lX -> %p %s", n, KnownDevGuid(g).c_str(), hr, (SUCCEEDED(hr) && pp) ? (void*)*pp : nullptr, info.c_str());
    });
    return hr;
}
template <int K> HRESULT STDMETHODCALLTYPE D_DIA_CreateDevice(IDirectInput8A* s, REFGUID g, LPDIRECTINPUTDEVICE8A* pp, LPUNKNOWN o) {
    HRESULT hr = ORIG(H_DIA_CreateDevice, D_DIA_CreateDevice)(s, g, pp, o);
    Guard([&] {
        uint64_t n = ++g_diCreates; if (n > 40) return;
        std::string info;
        if (SUCCEEDED(hr) && pp && *pp) {
            DIDEVICEINSTANCEA di = {}; di.dwSize = sizeof(di);
            if (SUCCEEDED((*pp)->GetDeviceInfo(&di))) info = Fmt("\"%s\" type=%s(0x%02X)", di.tszProductName, DevTypeName(di.dwDevType), LOBYTE(di.dwDevType));
        }
        Logf("IDirectInput8A::CreateDevice #%llu %s hr=0x%08lX -> %p %s", n, KnownDevGuid(g).c_str(), hr, (SUCCEEDED(hr) && pp) ? (void*)*pp : nullptr, info.c_str());
    });
    return hr;
}

void HookDInput(IUnknown* di, REFIID r) {
    if (InlineIsEqualGUID(r, IID_IDirectInput8W)) {
        SlotReq q[] = {{&H_DIW_CreateDevice, g_slots.DI_CreateDevice, DET4(D_DIW_CreateDevice)},
                       {&H_DIW_EnumDevices, g_slots.DI_EnumDevices, DET4(D_DIW_EnumDevices)}};
        InstallSlots("IDirectInput8W", *(void***)di, q, 2);
    } else if (InlineIsEqualGUID(r, IID_IDirectInput8A)) {
        SlotReq q[] = {{&H_DIA_CreateDevice, g_slots.DI_CreateDevice, DET4(D_DIA_CreateDevice)},
                       {&H_DIA_EnumDevices, g_slots.DI_EnumDevices, DET4(D_DIA_EnumDevices)}};
        InstallSlots("IDirectInput8A", *(void***)di, q, 2);
    } else Logf("DirectInput8Create with unexpected riid %s: interface methods not hooked", IidName(r).c_str());
}

HRESULT WINAPI Hk_DirectInput8Create(HINSTANCE h, DWORD ver, REFIID r, LPVOID* pp, LPUNKNOWN outer) {
    HRESULT hr = o_DirectInput8Create(h, ver, r, pp, outer);
    Guard([&] {
        void* o = (SUCCEEDED(hr) && pp) ? *pp : nullptr;
        Logf("DirectInput8Create version=0x%04lX riid=%s outer=%p hr=0x%08lX -> %p", ver, IidName(r).c_str(), (void*)outer, hr, o);
        if (o) HookDInput((IUnknown*)o, r);
    });
    return hr;
}
