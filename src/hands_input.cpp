// hands_input.cpp - see hands_input.h. Evidence for the host side (static reading of azimuth.exe 1.0.4) in docs\hands.md:
//   RoGetActivationFactory("Windows.Gaming.Input.Gamepad", IGamepadStatics); add_GamepadAdded / add_GamepadRemoved /
//   get_Gamepads; then IGamepad::GetCurrentReading (slot 8) per poll and put_Vibration (slot 7). Nothing else is used.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <roapi.h>
#include <winstring.h>
#include <windows.gaming.input.h>
#include <intrin.h>
#include <atomic>
#include "hands_input.h"
#include "../third_party/minhook/include/MinHook.h"

namespace wgi = ABI::Windows::Gaming::Input;
typedef __FIEventHandler_1_Windows__CGaming__CInput__CGamepad PadHandler;
typedef __FIVectorView_1_Windows__CGaming__CInput__CGamepad PadView;

static HandsLogFn g_log = nullptr;
#define HLOG(...) do { if (g_log) g_log(__VA_ARGS__); } while (0)
static std::atomic<unsigned long long> g_reads{0}, g_merged{0}, g_stale{0}, g_hfaults{0};
template <class F> static void HGuard(F&& f) {   // nothing of ours may escape into the host
    DWORD le = GetLastError();
    __try { f(); } __except (EXCEPTION_EXECUTE_HANDLER) { g_hfaults++; }
    SetLastError(le);
}
struct XLock { SRWLOCK* l; explicit XLock(SRWLOCK* x) : l(x) { AcquireSRWLockExclusive(l); } ~XLock() { ReleaseSRWLockExclusive(l); } };

// ---------------------------------------------------------------- mailbox (XR thread -> host's reading thread)
static SRWLOCK g_mbLock = SRWLOCK_INIT;
static hands::Pad g_mb; static LONGLONG g_mbQpc = 0;
static SRWLOCK g_rlLock = SRWLOCK_INIT; static hands::Pad g_rl; static LONGLONG g_rlQpc = 0;   // the real pad (host thread -> XR thread)
static std::atomic<bool> g_on{false}, g_installed{false}, g_attached{false}, g_virtualAdded{false};
static std::atomic<int> g_real{0};
static LONGLONG Qpc() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }
static LONGLONG Qpf() { static LONGLONG f = [] { LARGE_INTEGER t; QueryPerformanceFrequency(&t); return t.QuadPart; }(); return f; }

void HandsInputPublish(const hands::Pad& p) { XLock k(&g_mbLock); g_mb = p; g_mbQpc = hands::SanePad(p) ? Qpc() : 0; }
bool HandsInputReal(hands::Pad& p) { XLock k(&g_rlLock); p = g_rl; return g_rlQpc && double(Qpc() - g_rlQpc) / double(Qpf()) < 0.5; }
void HandsInputEnable(bool on) {
    if (g_on.exchange(on) != on) HLOG("HANDS input: %s", on ? "ON (merged while the hand data is fresh)" : "off (real gamepad untouched)");
    if (!on) { XLock k(&g_mbLock); g_mbQpc = 0; }
}
static bool Fresh(hands::Pad& p) {
    if (!g_on.load(std::memory_order_acquire)) return false;
    if (!TryAcquireSRWLockShared(&g_mbLock)) { AcquireSRWLockShared(&g_mbLock); }   // held for a few ns by the writer only
    p = g_mb; LONGLONG q = g_mbQpc;
    ReleaseSRWLockShared(&g_mbLock);
    if (q && double(Qpc() - q) * 1000.0 / double(Qpf()) <= kHandsStaleMs) return true;
    g_stale++; return false;
}
static void ToReading(const hands::Pad& p, wgi::GamepadReading& r) {
    r.Buttons = (wgi::GamepadButtons)p.buttons; r.LeftTrigger = p.lt; r.RightTrigger = p.rt;
    r.LeftThumbstickX = p.lx; r.LeftThumbstickY = p.ly; r.RightThumbstickX = p.rx; r.RightThumbstickY = p.ry;
}
static bool FromHost(void* ra) {   // other modules in the process (e.g. the VR runtime) always see the real pad
    static uintptr_t lo = 0, hi = 0;
    if (!hi) {
        auto b = (const BYTE*)GetModuleHandleW(nullptr);
        auto nt = (const IMAGE_NT_HEADERS*)(b + ((const IMAGE_DOS_HEADER*)b)->e_lfanew);
        lo = (uintptr_t)b; hi = lo + nt->OptionalHeader.SizeOfImage;
    }
    return (uintptr_t)ra >= lo && (uintptr_t)ra < hi;
}

// ---------------------------------------------------------------- the virtual pad (used only when no real one exists)
static std::atomic<double> g_rumLow{0}, g_rumHigh{0};
struct VirtualPad final : wgi::IGamepad {
    std::atomic<ULONG> n{1};   // a static object: never destroyed
    wgi::GamepadVibration vib{};
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID r, void** pp) override {
        if (!pp) return E_POINTER;
        if (r == __uuidof(IUnknown) || r == __uuidof(IInspectable) || r == __uuidof(IAgileObject) || r == __uuidof(wgi::IGamepad)) { *pp = this; AddRef(); return S_OK; }
        *pp = nullptr; return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++n; }
    ULONG STDMETHODCALLTYPE Release() override { return --n; }
    HRESULT STDMETHODCALLTYPE GetIids(ULONG* c, IID** i) override { if (!c || !i) return E_POINTER; *c = 0; *i = nullptr; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetRuntimeClassName(HSTRING* s) override { return WindowsCreateString(RuntimeClass_Windows_Gaming_Input_Gamepad, (UINT32)wcslen(RuntimeClass_Windows_Gaming_Input_Gamepad), s); }
    HRESULT STDMETHODCALLTYPE GetTrustLevel(TrustLevel* t) override { if (!t) return E_POINTER; *t = BaseTrust; return S_OK; }
    HRESULT STDMETHODCALLTYPE get_Vibration(wgi::GamepadVibration* v) override { if (!v) return E_POINTER; *v = vib; return S_OK; }
    HRESULT STDMETHODCALLTYPE put_Vibration(wgi::GamepadVibration v) override { vib = v; g_rumLow = v.LeftMotor; g_rumHigh = v.RightMotor; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetCurrentReading(wgi::GamepadReading* r) override {
        if (!r) return E_POINTER;
        *r = {}; r->Timestamp = (UINT64)(Qpc() / (Qpf() / 1000000.0));
        g_reads++;
        hands::Pad p; if (Fresh(p) && !p.padMode) { ToReading(p, *r); g_merged++; }   // stale: at rest
        return S_OK;
    }
};
static VirtualPad g_vpad;

// ---------------------------------------------------------------- real pads: hook of IGamepad::GetCurrentReading
typedef HRESULT(STDMETHODCALLTYPE* ReadFn)(wgi::IGamepad*, wgi::GamepadReading*);
constexpr int kImpl = 4;
static ReadFn g_oRead[kImpl] = {}; static void* g_readAt[kImpl] = {}; static std::atomic<int> g_nRead{0};
static std::atomic<wgi::IGamepad*> g_target{nullptr};   // the one pad that carries the hands; compared only, never dereferenced
template <int K> static HRESULT STDMETHODCALLTYPE D_Read(wgi::IGamepad* self, wgi::GamepadReading* out) {
    void* ra = _ReturnAddress();
    HRESULT hr = g_oRead[K](self, out);
    if (!g_on.load(std::memory_order_relaxed) || FAILED(hr) || !out) return hr;
    HGuard([&] {
        if (!FromHost(ra)) return;
        g_reads++;
        wgi::IGamepad* none = nullptr;
        if (!g_target.compare_exchange_strong(none, self) && none != self) return;
        hands::Pad real; real.buttons = (uint32_t)out->Buttons; real.lt = out->LeftTrigger; real.rt = out->RightTrigger;
        real.lx = out->LeftThumbstickX; real.ly = out->LeftThumbstickY; real.rx = out->RightThumbstickX; real.ry = out->RightThumbstickY;
        { XLock k(&g_rlLock); g_rl = real; g_rl.buttons &= 0x3FFFu; g_rlQpc = Qpc(); }
        if (g_virtualAdded.load()) return;   // the virtual pad carries the hands
        hands::Pad h; if (!Fresh(h) || h.padMode) return;   // pad mode: untouched
        hands::Pad m = hands::MergePads(real, h);
        uint32_t extra = real.buttons & ~0x3FFFu; m.buttons &= 0x3FFFu;   // paddles etc. pass through
        if (!hands::SanePad(m)) return;
        m.buttons |= extra;
        wgi::GamepadReading r = *out; ToReading(m, r); *out = r; g_merged++;
    });
    return hr;
}
static SRWLOCK g_padLock = SRWLOCK_INIT;
static void HookPad(wgi::IGamepad* pad) {
    static const ReadFn det[kImpl] = {D_Read<0>, D_Read<1>, D_Read<2>, D_Read<3>};
    XLock k(&g_padLock);
    void* fn = (*(void***)pad)[8];
    int n = g_nRead.load();
    for (int i = 0; i < n; ++i) if (g_readAt[i] == fn) return;
    if (n >= kImpl) return;
    MH_STATUS st = MH_CreateHook(fn, (void*)det[n], (void**)&g_oRead[n]);
    if (st == MH_OK) { g_readAt[n] = fn; st = MH_EnableHook(fn); if (st == MH_OK) g_nRead = n + 1; }
    HLOG("HANDS input: hook of IGamepad::GetCurrentReading at %p: %s", fn, MH_StatusToString(st));
}

// ---------------------------------------------------------------- the host's IGamepadStatics
static void* g_known[16] = {};   // pads present, by address (Windows may report a pad both in the list and as an event)
static bool PadCount(void* pad, bool add) {   // true: the set changed
    XLock k(&g_padLock); void** slot = nullptr;
    for (auto& p : g_known) { if (p == pad) { if (add) return false; p = nullptr; --g_real; return true; } if (!p && !slot) slot = &p; }
    if (!add || !slot) return false;
    *slot = pad; ++g_real; return true;
}
struct PadWatch final : PadHandler {   // our own subscription: knows how many real pads there are
    const bool added; explicit PadWatch(bool a) : added(a) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID r, void** pp) override {
        if (!pp) return E_POINTER;
        if (r == __uuidof(IUnknown) || r == __uuidof(IAgileObject) || r == __uuidof(PadHandler)) { *pp = this; return S_OK; }
        *pp = nullptr; return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE Invoke(IInspectable*, wgi::IGamepad* pad) override {
        HGuard([&] {
            if (!pad) return;
            if (added) { if (PadCount(pad, true)) { HookPad(pad); HLOG("HANDS input: real gamepad arrived (%d)", g_real.load()); } }
            else {
                PadCount(pad, false);
                wgi::IGamepad* t = pad; g_target.compare_exchange_strong(t, nullptr);
                HLOG("HANDS input: real gamepad left (%d)", g_real.load());
            }
        });
        return S_OK;
    }
};
static PadWatch g_wAdd(true), g_wRem(false);
static std::atomic<PadHandler*> g_hostAdded{nullptr};
typedef HRESULT(STDMETHODCALLTYPE* AddFn)(wgi::IGamepadStatics*, PadHandler*, EventRegistrationToken*);
static AddFn g_oAdd = nullptr;
static HRESULT STDMETHODCALLTYPE D_AddAdded(wgi::IGamepadStatics* self, PadHandler* h, EventRegistrationToken* tok) {
    void* ra = _ReturnAddress();
    HRESULT hr = g_oAdd(self, h, tok);
    if (SUCCEEDED(hr) && h) HGuard([&] {
        if (!FromHost(ra)) return;
        PadHandler* none = nullptr; h->AddRef();
        if (g_hostAdded.compare_exchange_strong(none, h)) HLOG("HANDS input: the host's GamepadAdded handler %p captured", (void*)h); else h->Release();
    });
    return hr;
}
bool HandsInputAttach(IUnknown* u) {
    wgi::IGamepadStatics* st = nullptr;
    if (!u || FAILED(u->QueryInterface(__uuidof(wgi::IGamepadStatics), (void**)&st)) || !st) return false;
    if (g_attached.exchange(true)) { st->Release(); return true; }
    PadView* v = nullptr; unsigned n = 0;   // pads already there: no event will come for them
    EventRegistrationToken t1 = {}, t2 = {};
    if (SUCCEEDED(st->get_Gamepads(&v)) && v) {
        v->get_Size(&n);
        for (unsigned i = 0; i < n; ++i) { wgi::IGamepad* p = nullptr; if (SUCCEEDED(v->GetAt(i, &p)) && p) { if (PadCount(p, true)) HookPad(p); p->Release(); } }
        v->Release();
    }
    HRESULT h1 = st->add_GamepadAdded(&g_wAdd, &t1), h2 = st->add_GamepadRemoved(&g_wRem, &t2);
    void* fn = (*(void***)st)[6];
    MH_STATUS ms = MH_CreateHook(fn, (void*)&D_AddAdded, (void**)&g_oAdd);
    if (ms == MH_OK) ms = MH_EnableHook(fn);
    HLOG("HANDS input: attached to the host's Windows.Gaming.Input factory: %u pad(s), events 0x%08lX 0x%08lX, add_GamepadAdded hook %s", n, h1, h2, MH_StatusToString(ms));
    st->Release();
    return true;
}
typedef HRESULT(WINAPI* RoGafFn)(HSTRING, REFIID, void**);
static RoGafFn g_oRo = nullptr;
static HRESULT WINAPI D_Ro(HSTRING cls, REFIID iid, void** pp) {
    HRESULT hr = g_oRo(cls, iid, pp);
    if (SUCCEEDED(hr) && pp && *pp && !g_attached.load() && iid == __uuidof(wgi::IGamepadStatics)) HGuard([&] {
        UINT32 n = 0; const wchar_t* s = WindowsGetStringRawBuffer(cls, &n);
        if (s && wcscmp(s, RuntimeClass_Windows_Gaming_Input_Gamepad) == 0) HandsInputAttach((IUnknown*)*pp);
    });
    return hr;
}
bool HandsInputInstall(HandsLogFn log) {
    if (g_installed.exchange(true)) return true;
    g_log = log;
    HMODULE m = LoadLibraryExW(L"combase.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);   // api-ms-win-core-winrt-l1-1-0 resolves to it
    void* t = m ? (void*)GetProcAddress(m, "RoGetActivationFactory") : nullptr;
    MH_STATUS st = t ? MH_CreateHook(t, (void*)&D_Ro, (void**)&g_oRo) : MH_ERROR_FUNCTION_NOT_FOUND;
    if (st == MH_OK) st = MH_EnableHook(t);
    HLOG("HANDS input: hook of combase!RoGetActivationFactory: %s", MH_StatusToString(st));
    if (st != MH_OK) g_installed = false;
    return st == MH_OK;
}
void HandsInputPump() {
    HGuard([&] {
        PadHandler* h = g_hostAdded.load();
        hands::Pad p;
        if (!h || g_virtualAdded.load() || g_real.load() > 0 || !Fresh(p)) return;
        if (g_virtualAdded.exchange(true)) return;
        HRESULT hr = h->Invoke(nullptr, &g_vpad);
        HLOG("HANDS input: no real gamepad: virtual gamepad announced to the host -> 0x%08lX", hr);
    });
}
HandsInputStats HandsInputGetStats() {
    return {g_installed.load(), g_attached.load(), g_hostAdded.load() != nullptr, g_nRead.load() > 0, g_virtualAdded.load(), g_real.load(),
            g_reads.load(), g_merged.load(), g_stale.load(), g_hfaults.load(), g_rumLow.load(), g_rumHigh.load()};
}
