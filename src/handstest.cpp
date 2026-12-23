// handstest.cpp - unit tests of the hands pieces: wheel maths, mapping, settings, OpenXR action reading (fake runtime), and the
// input hook on this program (fake Windows.Gaming.Input objects; --wgi: the real one, passive). No headset, no game, no OpenXR runtime.
#include "hands.h"
#include "hands_draw.h"
#include <roapi.h>
#include <winstring.h>
#include <windows.gaming.input.h>
#include <cstdarg>
#include <cstdio>
#include <map>
#include <vector>
#include "../third_party/minhook/include/MinHook.h"
using namespace hands;
namespace wgi = ABI::Windows::Gaming::Input;
static int g_pass = 0, g_fail = 0;
#define CHECK(c, ...) do { if (c) ++g_pass; else { ++g_fail; printf("FAIL line %d: %s  ", __LINE__, #c); printf(__VA_ARGS__); printf("\n"); } } while (0)
static bool Near(double a, double b, double e) { return std::fabs(a - b) <= e; }
static void Log(const char* f, ...) { va_list a; va_start(a, f); printf("    log: "); vprintf(f, a); printf("\n"); va_end(a); }
static const double D = kPi / 180, T = 1 / 72.0;

struct Sim {   // two hands on a wheel; angles in degrees around the rim
    WheelModel m; HandIn in[2]; WheelOut o;
    void Hand(int i, double deg, double sq, double rhoAdd = 0) { in[i] = {true, RimPoint(m.cfg, deg * D, m.cfg.radius + rhoAdd), sq}; }
    WheelOut& Step(double dt = T) { return o = m.Update(in, dt); }
    void Open() { Hand(0, -90, 0); Hand(1, 90, 0); Step(); }
};
static void TestWheel() {
    { WheelCfg c; for (double a = -170; a <= 170; a += 20) { RimCoord r = ToRim(c, RimPoint(c, a * D, 0.2)); CHECK(Near(r.angle, a * D, 1e-9) && Near(r.rho, 0.2, 1e-9) && Near(r.dist, std::fabs(0.2 - c.radius), 1e-9), "a=%g", a); }
      CHECK(RimPoint(c, 90 * D, .2).x > c.centre.x && RimPoint(c, 0, .2).y > c.centre.y && RimPoint(c, 0, .2).z > c.centre.z, "right is right, top is up and further away"); }
    { Sim s; s.Open(); for (int a = 0; a <= 60; ++a) { s.Hand(0, -90 + a, 0); s.Hand(1, 90 + a, 0); s.Step(); CHECK(s.o.steer == 0 && !s.o.any(), "open hands moving must not steer"); } }
    { Sim s; s.Open(); s.Hand(1, 90, 1); s.Step(); CHECK(s.o.held[1] && s.o.grabbed[1] && !s.o.held[0] && s.o.steer == 0, "grab does not turn");
      for (int a = 1; a <= 45; ++a) { s.Hand(1, 90 + a, 1); s.Step(); }
      CHECK(Near(s.o.angle, 45 * D, 1e-9) && Near(s.o.steer, 45 / 135., 1e-9), "one hand 45 deg: %g", s.o.angle / D);
      double prev = s.o.steer; bool mono = true; s.Hand(1, 135, 0);
      for (int i = 0; i < 20; ++i) { s.Step(); mono &= s.o.steer <= prev && s.o.steer >= 0 && prev - s.o.steer < 0.05; prev = s.o.steer; }
      CHECK(mono && s.o.steer == 0 && s.o.angle == 0, "release runs back smoothly to exactly 0: %g", s.o.steer);
      for (int a = 0; a < 50; ++a) { s.Hand(1, 135 - a, 0); s.Step(); CHECK(s.o.steer == 0, "no steering after release"); } }
    { Sim s; s.m.cfg.releaseSec = 0; s.Open(); s.Hand(0, -90, 1); s.Step(); s.Hand(0, -120, 1); s.Step(); CHECK(Near(s.o.angle, -30 * D, 1e-9) && s.o.steer < 0, "left");
      s.Hand(0, -120, 0); s.Step(); CHECK(s.o.steer == 0, "releaseSec=0 is immediate"); }
    { Sim s; s.Open(); s.Hand(0, -90, 1); s.Hand(1, 90, 1); s.Step(); for (int a = 1; a <= 30; ++a) { s.Hand(0, -90 + a, 1); s.Hand(1, 90 + a, 1); s.Step(); }
      CHECK(s.o.held[0] && s.o.held[1] && Near(s.o.angle, 30 * D, 1e-9), "two hands: %g", s.o.angle / D);
      s.Hand(0, -50, 1); s.Step(); CHECK(Near(s.o.angle, 35 * D, 1e-9), "two hands average");   // left alone +10
      s.Hand(0, -50, 0); s.Step(); CHECK(Near(s.o.angle, 35 * D, 1e-9) && s.o.held[1] && !s.o.held[0], "one lets go: no jump, still steering");
      s.Hand(1, 130, 1); s.Step(); CHECK(Near(s.o.angle, 45 * D, 1e-9), "other hand carries on: %g", s.o.angle / D);
      s.Hand(0, -20, 1); s.Step(); CHECK(s.o.held[0] && Near(s.o.angle, 45 * D, 1e-9), "regrab at another place: no jump"); }
    { Sim s; s.m.cfg.lockDeg = 400; s.Open(); s.Hand(1, 90, 1); s.Step(); for (int a = 0; a <= 360; a += 5) { s.Hand(1, 90 + a, 1); s.Step(); } CHECK(Near(s.o.angle, 360 * D, 1e-6), "through the bottom, a whole turn: %g", s.o.angle / D); }
    { Sim s; s.Open(); s.Hand(1, 90, 1); s.Step(); for (int a = 0; a <= 170; a += 5) { s.Hand(1, 90 + a, 1); s.Step(); CHECK(s.o.steer <= 1, "clamped"); }
      CHECK(s.o.steer == 1, "full lock"); s.Hand(1, 250, 1); s.Step(); CHECK(Near(s.o.angle, 125 * D, 1e-9), "turning back from the stop acts at once: %g", s.o.angle / D); }
    { Sim s; s.Open(); s.Hand(1, 90, 1, 0.2); s.Step(); CHECK(!s.o.any(), "closing far away does not grab"); s.Hand(1, 90, 1); s.Step(); CHECK(!s.o.any(), "a fist moved into the rim does not grab");
      s.Hand(1, 90, 0.5); s.Step(); s.Hand(1, 90, 1); s.Step(); CHECK(!s.o.any(), "hysteresis"); s.Hand(1, 90, 0.2); s.Step(); s.Hand(1, 90, 1); s.Step(); CHECK(s.o.held[1], "open, then close: grabs");
      s.Hand(1, 90, 0.5); s.Step(); CHECK(s.o.held[1], "still held at half squeeze"); s.Hand(1, 100, 1, 0.31); s.Step(); CHECK(!s.o.held[1], "pulled away: lets go"); }
    { Sim s; s.Open(); s.Hand(1, 90, 1); s.Step(); s.Hand(1, 120, 1); s.Step(); s.in[1].valid = false; for (int i = 0; i < 10; ++i) s.Step(); CHECK(s.o.held[1] && Near(s.o.angle, 30 * D, 1e-9), "short tracking loss: holds");
      for (int i = 0; i < 40; ++i) s.Step(); CHECK(!s.o.any() && s.o.steer == 0, "long tracking loss: off the wheel"); s.Hand(1, 60, 1); s.Step(); CHECK(!s.o.any(), "comes back closed: must grab again"); }
    { Sim s; s.Open(); s.Hand(1, 90, 1); s.Step(); s.Hand(1, 130, 1); s.Step(); s.in[1].pos.x = NAN; s.Step(); CHECK(std::isfinite(s.o.steer), "NaN pose"); s.Hand(1, 130, 1); s.Step(2.0); CHECK(!s.o.any() && s.o.steer == 0, "stall: nobody holds"); s.Step(NAN); CHECK(s.o.steer == 0, "NaN dt"); }
    { Sim s; s.Open(); s.Hand(1, 90, 1); s.Step(); s.Hand(1, 100, 1); s.Step(); double a = s.o.angle; s.in[1].pos = s.m.cfg.centre; s.Step(); CHECK(s.o.angle == a, "across the hub: angle kept"); }
    { Sim s; s.m.cfg.deadzone = 0.2; s.m.cfg.curve = 2; s.Open(); s.Hand(1, 90, 1); s.Step(); CHECK(s.o.steer == 0, "centre stays 0 with a deadzone jump"); s.Hand(1, 157.5, 1); s.Step(); CHECK(Near(s.o.steer, 0.2 + 0.8 * 0.25, 1e-9), "curve+deadzone %g", s.o.steer); }
    { WheelCfg c; std::string w; CHECK(CalibrateNineThree(c, {-0.17, -0.3, 0.4}, {0.19, -0.28, 0.42}, &w) && Near(c.centre.x, 0.01, 1e-9) && Near(c.radius, 0.1806, 1e-3), "calibrate %g", c.radius);
      WheelCfg k = c; CHECK(!CalibrateNineThree(k, {-0.05, -0.3, 0.4}, {0.05, -0.3, 0.4}) && !CalibrateNineThree(k, {0.2, -0.3, 0.4}, {-0.2, -0.3, 0.4}) && !CalibrateNineThree(k, {-0.2, -0.3, -0.4}, {0.2, -0.3, -0.4}) && k.radius == c.radius, "implausible refused"); }
    { Settings s = ParseSettings("hands=1\r\n; note\nwheelx = 0.05 ; c\nwheelradius=9\nwheellock=abc\nwheely=-0.4\n"); CHECK(s.enabled && s.wheel.centre.x == 0.05 && s.wheel.centre.y == -0.4 && s.wheel.radius == 0.185 && s.wheel.lockDeg == 135, "settings"); CHECK(!ParseSettings("").enabled, "off by default"); }
}
static void TestMap() {
    PadMapper m; Ctl c[2]; c[0].active = c[1].active = true;
    c[0].sx = 1; Pad p = m.Map(c, 0, false, T); CHECK(p.lx == 0 && p.buttons == PB_RIGHT, "driving: the left stick never steers");
    p = m.Map(c, 0.5, false, T); CHECK(p.lx == 0.5, "the wheel steers"); p = m.Map(c, 0.5, true, T); CHECK(p.lx == 1 && p.buttons == 0, "menu: left stick, no wheel");
    c[0] = {}; c[0].active = true; c[0].trigger = .4; c[1].trigger = 2; c[1].lower = c[0].lower = c[1].thumb = true; p = m.Map(c, 0, false, T); CHECK(p.lt == .4 && p.rt == 1 && p.buttons == (PB_A | PB_X | PB_RB), "buttons %x", p.buttons);
    c[1].lower = c[0].lower = c[1].thumb = false;
    c[0].menu = true; for (int i = 0; i < 10; ++i) p = m.Map(c, 0, false, T); CHECK(!p.buttons, "waits"); c[0].menu = false; p = m.Map(c, 0, false, T); CHECK(p.buttons == PB_MENU, "short press: Menu"); for (int i = 0; i < 20; ++i) p = m.Map(c, 0, false, T); CHECK(!p.buttons, "pulse ends");
    c[0].menu = true; for (int i = 0; i < 60; ++i) p = m.Map(c, 0, false, T); CHECK(p.buttons == PB_VIEW, "long press: View"); c[0].menu = false; p = m.Map(c, 0, false, T); CHECK(!p.buttons, "no Menu after View");
    Pad r, h; r.lx = 0.1; h.lx = 0; CHECK(MergePads(r, h).lx == 0, "drift does not steer"); r.lx = -0.8; h.lx = .5; CHECK(MergePads(r, h).lx == .5, "driving: the real stick never steers"); h.lx = 0; CHECK(MergePads(r, h).lx == 0 && MergePads(r, h).ly == 0, "no hand on the wheel: a full push of the real stick does not steer");
    h.lx = .5; h.realStick = true; CHECK(MergePads(r, h).lx == -0.8, "menu / stickfallback: a real push wins"); r.lx = .1; CHECK(MergePads(r, h).lx == .5, "menu / stickfallback: drift does not"); h.realStick = false;
    CHECK(!ParseSettings("hands=1").stickFallback && ParseSettings("stickfallback=1").stickFallback && ParseSettings("showhands=7").showHands == 1 && ParseSettings("showhands=2").showHands == 2 && ParseSettings("showhands=0").showHands == 0, "stickfallback is opt-in; showhands"); h.lt = NAN; CHECK(!SanePad(h), "NaN refused");
}

static void TestPadSwitch() {
    PadSwitch s; Ctl c[2]; c[0].active = c[1].active = true; Pad p; const double dt = 1 / 72.;
    auto run = [&](double sec, bool hold = false, bool real = true) { int ch = 0; for (double t = 0; t < sec; t += dt) ch += s.Update(real ? &p : nullptr, c, hold, dt); return ch; };
    p.lx = 0.2; p.rt = 0.1; CHECK(run(5) == 0 && !s.pad, "drift does not switch to the pad");
    p.lx = 0.9; CHECK(run(0.04) == 0 && !s.pad, "a twitch does not"); CHECK(run(0.2) == 1 && s.pad, "a push of the real stick: pad mode"); p = {}; CHECK(run(30) == 0 && s.pad, "stays in pad mode when nothing is touched");
    c[1].trigger = 0.3; c[0].sx = 0.3; CHECK(run(2) == 0 && s.pad, "a Quest controller lying around does not end it"); c[1] = {}; c[0] = {}; c[0].active = c[1].active = true;
    CHECK(run(dt, true) == 1 && !s.pad, "a hand on the wheel: hands at once"); p.lx = -1; p.buttons = PB_A; CHECK(run(2, true) == 0 && !s.pad, "while a hand holds the wheel the pad never takes over");
    CHECK(run(dt) == 1 && s.pad, "wheel let go, pad button: pad mode"); c[1].lower = true; CHECK(run(1) == 0 && s.pad, "Quest button while the pad is in use: no flapping");
    p = {}; CHECK(run(0.3) == 0 && s.pad, "pad just used"); CHECK(run(0.4) == 1 && !s.pad, "pad quiet, Quest button: hands"); c[1].lower = false;
    p.rt = 1; run(0.2); CHECK(s.pad, "real trigger: pad mode"); CHECK(run(1, false, false) == 0 && s.pad, "pad unplugged: nothing changes by itself"); c[1].trigger = 1; CHECK(run(1, false, false) == 1 && !s.pad, "Quest trigger: hands");
    s.pad = true; s.Reset(); CHECK(!s.pad, "reset"); Settings d = ParseSettings("hands=1"); CHECK(d.showHands == 1 && d.padMode && !ParseSettings("padmode=0").padMode, "defaults: no wheel circle, pad mode on");
}

// ---------------------------------------------------------------- fake OpenXR runtime
static std::map<std::string, XrPath> g_paths; static std::map<XrAction, std::string> g_act; static std::map<XrSpace, std::pair<std::string, int>> g_sp;
static int g_attach = 0, g_sets = 0; static XrResult g_sync = XR_SUCCESS; static bool g_posOk = true, g_handOn[2] = {true, true};
static XrVector3f g_pos[2] = {}; static float g_sq[2] = {}, g_tr[2] = {}; static uint32_t g_bound = 0; static std::string g_missing;
static int HandOf(XrPath p) { return p == g_paths["/user/hand/right"]; }
static XrResult XRAPI_CALL F_Path(XrInstance, const char* s, XrPath* p) { auto& v = g_paths[s]; if (!v) v = g_paths.size(); *p = v; return XR_SUCCESS; }
static XrResult XRAPI_CALL F_Set(XrInstance, const XrActionSetCreateInfo*, XrActionSet* s) { *s = (XrActionSet)(uintptr_t)77; ++g_sets; return XR_SUCCESS; }
static XrResult XRAPI_CALL F_DSet(XrActionSet) { --g_sets; return XR_SUCCESS; }
static XrResult XRAPI_CALL F_Act(XrActionSet, const XrActionCreateInfo* c, XrAction* a) { *a = (XrAction)(uintptr_t)(100 + g_act.size()); g_act[*a] = c->actionName; return XR_SUCCESS; }
static XrResult XRAPI_CALL F_Sug(XrInstance, const XrInteractionProfileSuggestedBinding* b) { g_bound = b->countSuggestedBindings; return g_attach ? XR_ERROR_ACTIONSETS_ALREADY_ATTACHED : XR_SUCCESS; }
static XrResult XRAPI_CALL F_Att(XrSession, const XrSessionActionSetsAttachInfo*) { return g_attach++ ? XR_ERROR_ACTIONSETS_ALREADY_ATTACHED : XR_SUCCESS; }
static XrResult XRAPI_CALL F_Spc(XrSession, const XrActionSpaceCreateInfo* c, XrSpace* s) { static uintptr_t n = 500; *s = (XrSpace)++n; g_sp[*s] = {g_act[c->action], HandOf(c->subactionPath)}; return XR_SUCCESS; }
static XrResult XRAPI_CALL F_DSpc(XrSpace s) { g_sp.erase(s); return XR_SUCCESS; }
static XrResult XRAPI_CALL F_Sync(XrSession, const XrActionsSyncInfo*) { return g_sync; }
static XrResult XRAPI_CALL F_Fl(XrSession, const XrActionStateGetInfo* i, XrActionStateFloat* s) { int h = HandOf(i->subactionPath); s->isActive = 1; s->currentState = g_act[i->action] == "squeeze" ? g_sq[h] : g_tr[h]; return XR_SUCCESS; }
static XrResult XRAPI_CALL F_Bo(XrSession, const XrActionStateGetInfo* i, XrActionStateBoolean* s) { s->isActive = 1; s->currentState = g_act[i->action] == "lower_button" && HandOf(i->subactionPath) == 1; return XR_SUCCESS; }
static XrResult XRAPI_CALL F_V2(XrSession, const XrActionStateGetInfo*, XrActionStateVector2f* s) { s->isActive = 1; s->currentState = {0, 0}; return XR_SUCCESS; }
static XrResult XRAPI_CALL F_Po(XrSession, const XrActionStateGetInfo* i, XrActionStatePose* s) { s->isActive = g_handOn[HandOf(i->subactionPath)]; return XR_SUCCESS; }
static XrResult XRAPI_CALL F_Loc(XrSpace s, XrSpace, XrTime, XrSpaceLocation* l) { l->locationFlags = g_posOk ? 15 : 7; l->pose.orientation = {0, 0, 0, 1}; l->pose.position = g_pos[g_sp[s].second]; return XR_SUCCESS; }
static XrResult XRAPI_CALL F_Hap(XrSession, const XrHapticActionInfo*, const XrHapticBaseHeader*) { return XR_SUCCESS; }
static XrResult XRAPI_CALL F_Gipa(XrInstance, const char* n, PFN_xrVoidFunction* f) {
    static const std::map<std::string, void*> t = {{"xrStringToPath", (void*)F_Path}, {"xrCreateActionSet", (void*)F_Set}, {"xrDestroyActionSet", (void*)F_DSet}, {"xrCreateAction", (void*)F_Act}, {"xrSuggestInteractionProfileBindings", (void*)F_Sug},
        {"xrAttachSessionActionSets", (void*)F_Att}, {"xrCreateActionSpace", (void*)F_Spc}, {"xrDestroySpace", (void*)F_DSpc}, {"xrSyncActions", (void*)F_Sync}, {"xrGetActionStateFloat", (void*)F_Fl}, {"xrGetActionStateBoolean", (void*)F_Bo},
        {"xrGetActionStateVector2f", (void*)F_V2}, {"xrGetActionStatePose", (void*)F_Po}, {"xrLocateSpace", (void*)F_Loc}, {"xrApplyHapticFeedback", (void*)F_Hap}};
    auto i = t.find(n); if (i == t.end() || g_missing == n) { *f = nullptr; return XR_ERROR_FUNCTION_UNSUPPORTED; }
    *f = (PFN_xrVoidFunction)i->second; return XR_SUCCESS;
}
static const XrInstance kI = (XrInstance)(uintptr_t)1; static const XrSession kS = (XrSession)(uintptr_t)2; static const XrSpace kB = (XrSpace)(uintptr_t)3;
static void TestXr() {
    HandsXr x; std::string e; HandsSample s; g_missing = "xrSyncActions"; CHECK(!x.Create(F_Gipa, kI, kS, &e) && !x.ok() && g_sets == 0, "missing function"); g_missing.clear();
    CHECK(!x.Poll(kB, 1, s), "poll before create"); CHECK(x.Create(F_Gipa, kI, kS, &e) && g_bound == 19 && g_sp.size() == 4, "%s bound %u", e.c_str(), g_bound);
    g_sq[1] = .9f; g_tr[0] = .3f; g_pos[1] = {1, 2, 3}; CHECK(x.Poll(kB, 1, s) && s.h[1].valid && s.h[1].grip.p.z == 3 && s.h[1].squeeze == .9f && s.h[0].trigger == .3f && s.h[1].lower && !s.h[0].lower, "values reach the right hand");
    g_posOk = false; CHECK(x.Poll(kB, 1, s) && s.h[1].active && !s.h[1].valid, "position not tracked -> not valid"); g_posOk = true; g_sync = XR_SESSION_NOT_FOCUSED; CHECK(!x.Poll(kB, 1, s) && !s.focused, "not focused -> nothing"); g_sync = XR_SUCCESS;
    x.Destroy(); CHECK(g_sets == 0 && g_sp.empty(), "all destroyed"); g_attach = 0;
}

// ---------------------------------------------------------------- fake Windows.Gaming.Input (this exe plays the host)
typedef __FIEventHandler_1_Windows__CGaming__CInput__CGamepad PadHandler; typedef __FIVectorView_1_Windows__CGaming__CInput__CGamepad PadView;
#define INSP(...) HRESULT STDMETHODCALLTYPE QueryInterface(REFIID r, void** pp) override { if (r == __uuidof(IUnknown) || r == __uuidof(IInspectable) __VA_ARGS__) { *pp = this; return S_OK; } *pp = nullptr; return E_NOINTERFACE; } \
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; } ULONG STDMETHODCALLTYPE Release() override { return 1; } HRESULT STDMETHODCALLTYPE GetIids(ULONG*, IID**) override { return E_NOTIMPL; } \
    HRESULT STDMETHODCALLTYPE GetRuntimeClassName(HSTRING*) override { return E_NOTIMPL; } HRESULT STDMETHODCALLTYPE GetTrustLevel(TrustLevel*) override { return E_NOTIMPL; }
struct FakePad : wgi::IGamepad { INSP(|| r == __uuidof(wgi::IGamepad)) wgi::GamepadReading v{}; HRESULT hr = S_OK;
    HRESULT STDMETHODCALLTYPE get_Vibration(wgi::GamepadVibration*) override { return S_OK; } HRESULT STDMETHODCALLTYPE put_Vibration(wgi::GamepadVibration) override { return S_OK; }
    __declspec(noinline) HRESULT STDMETHODCALLTYPE GetCurrentReading(wgi::GamepadReading* r) override { if (FAILED(hr)) return hr; *r = v; return hr; } };
struct FakeView : PadView { INSP() std::vector<wgi::IGamepad*> p;
    HRESULT STDMETHODCALLTYPE GetAt(unsigned i, wgi::IGamepad** o) override { if (i >= p.size()) return E_BOUNDS; *o = p[i]; return S_OK; } HRESULT STDMETHODCALLTYPE get_Size(unsigned* n) override { *n = (unsigned)p.size(); return S_OK; }
    HRESULT STDMETHODCALLTYPE IndexOf(wgi::IGamepad*, unsigned*, boolean*) override { return E_NOTIMPL; } HRESULT STDMETHODCALLTYPE GetMany(unsigned, unsigned, wgi::IGamepad**, unsigned*) override { return E_NOTIMPL; } };
struct FakeStatics : wgi::IGamepadStatics { INSP(|| r == __uuidof(wgi::IGamepadStatics)) FakeView v; std::vector<PadHandler*> a, d;
    __declspec(noinline) HRESULT STDMETHODCALLTYPE add_GamepadAdded(PadHandler* h, EventRegistrationToken* t) override { a.push_back(h); t->value = (int64_t)a.size(); return S_OK; } HRESULT STDMETHODCALLTYPE remove_GamepadAdded(EventRegistrationToken) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE add_GamepadRemoved(PadHandler* h, EventRegistrationToken* t) override { d.push_back(h); t->value = 100 + (int64_t)d.size(); return S_OK; } HRESULT STDMETHODCALLTYPE remove_GamepadRemoved(EventRegistrationToken) override { return S_FALSE; }
    HRESULT STDMETHODCALLTYPE get_Gamepads(PadView** o) override { *o = &v; return S_OK; } };
struct HostH : PadHandler { std::vector<wgi::IGamepad*> got; HRESULT STDMETHODCALLTYPE QueryInterface(REFIID r, void** pp) override { if (r == __uuidof(IUnknown) || r == __uuidof(IAgileObject) || r == __uuidof(PadHandler)) { *pp = this; return S_OK; } *pp = nullptr; return E_NOINTERFACE; } ULONG STDMETHODCALLTYPE AddRef() override { return 2; } ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE Invoke(IInspectable*, wgi::IGamepad* p) override { got.push_back(p); return S_OK; } };
static bool Same(const wgi::GamepadReading& a, const wgi::GamepadReading& b) { return memcmp(&a, &b, sizeof(a)) == 0; }
static void TestHook() {
    static FakeStatics st; static FakePad pad, pad2; static HostH host; wgi::IGamepad* vp = &pad; wgi::GamepadReading r; EventRegistrationToken t;
    pad.v = {123, (wgi::GamepadButtons)PB_Y, .1, .2, .05, 0, .3, -.4}; const auto real = pad.v;
    auto read = [&](wgi::IGamepad* volatile p) { memset(&r, 0xCD, sizeof(r)); return p->GetCurrentReading(&r); };
    st.v.p.push_back(&pad);
    CHECK(HandsInputAttach(&st), "attach"); wgi::IGamepadStatics* volatile vs = &st; vs->add_GamepadAdded(&host, &t);
    auto q = HandsInputGetStats(); CHECK(q.attached && q.hostHandler && q.readingHooked && q.realPads == 1, "state: handler %d hooked %d pads %d", q.hostHandler, q.readingHooked, q.realPads);
    st.a[0]->Invoke(nullptr, &pad); CHECK(HandsInputGetStats().realPads == 1, "listed + event = one pad");
    read(vp); CHECK(Same(r, real), "off: untouched"); Pad h; h.lx = -.5; h.rt = .9; h.buttons = PB_A; HandsInputPublish(h); read(vp); CHECK(Same(r, real), "published but not enabled: untouched");
    HandsInputEnable(true); read(vp); CHECK(r.LeftThumbstickX == -.5 && r.RightTrigger == .9 && r.LeftTrigger == .1 && (uint32_t)r.Buttons == (PB_A | PB_Y) && r.RightThumbstickY == -.4 && r.Timestamp == 123, "merged");
    Sleep(160); read(vp); CHECK(Same(r, real), "stale (160 ms): untouched");
    h.lx = NAN; HandsInputPublish(h); read(vp); CHECK(Same(r, real), "NaN: untouched"); h.lx = -.5;
    HandsInputPublish(h); pad.hr = E_FAIL; CHECK(read(vp) == E_FAIL && r.Timestamp == 0xCDCDCDCDCDCDCDCDull, "a failing pad stays failing"); pad.hr = S_OK;
    HandsInputPublish(h); pad2.v = real; st.a[0]->Invoke(nullptr, &pad2); read(&pad2); CHECK(Same(r, real), "only one pad carries the hands");
    h.padMode = true; HandsInputPublish(h); read(vp); CHECK(Same(r, real), "pad mode: the real pad untouched, it steers"); h.padMode = false;
    { Pad seen; CHECK(HandsInputReal(seen) && seen.lx == real.LeftThumbstickX && seen.rt == real.RightTrigger, "the real pad is seen as it is, not merged"); }
    HandsInputPublish(h); HandsInputPump(); CHECK(host.got.empty(), "no virtual pad while a real one is there");
    HandsInputEnable(false); read(vp); CHECK(Same(r, real), "off again: untouched");
    st.d[0]->Invoke(nullptr, &pad); st.d[0]->Invoke(nullptr, &pad); st.d[0]->Invoke(nullptr, &pad2); CHECK(HandsInputGetStats().realPads == 0, "pads left");
    HandsInputPump(); CHECK(host.got.empty(), "off: no virtual pad"); HandsInputEnable(true); HandsInputPublish(h); HandsInputPump(); HandsInputPump(); CHECK(host.got.size() == 1, "virtual pad announced once");
    if (host.got.size() == 1) { wgi::IGamepad* v = host.got[0]; IUnknown* u = nullptr; CHECK(v->QueryInterface(__uuidof(IUnknown), (void**)&u) == S_OK && u, "identity"); HandsInputPublish(h); read(v); CHECK(r.LeftThumbstickX == -.5 && r.RightTrigger == .9, "virtual pad reads the hands");
        Sleep(160); CHECK(read(v) == S_OK && r.LeftThumbstickX == 0 && r.RightTrigger == 0 && (uint32_t)r.Buttons == 0, "virtual pad at rest when stale"); HandsInputEnable(false); HandsInputPublish(h); read(v); CHECK(r.LeftThumbstickX == 0 && r.RightTrigger == 0, "virtual pad at rest when off"); HandsInputEnable(true); v->put_Vibration({.5, .25, 0, 0}); CHECK(HandsInputGetStats().rumbleLow == .5, "rumble kept"); }
    st.a[0]->Invoke(nullptr, &pad); HandsInputPublish(h); read(vp); CHECK(Same(r, real), "a real pad coming later is untouched (the virtual one steers)");
    CHECK(HandsInputGetStats().faults == 0, "no faults");
}
static void TestGlue(const wchar_t* dir) {   // hands.ini -> fake controllers -> wheel -> virtual pad
    std::wstring ini = std::wstring(dir) + L"\\handstest.ini"; FILE* f = nullptr; _wfopen_s(&f, ini.c_str(), L"wb"); if (!f) { CHECK(false, "ini"); return; } fputs("; keep me\r\nhands=1\r\nreleasesec=0\r\n", f); fclose(f);
    HandsInit(ini, Log); CHECK(HandsEnabled(), "enabled"); g_attach = 0; g_sq[0] = g_sq[1] = g_tr[0] = 0; g_tr[1] = .7f; HandsSessionCreated(F_Gipa, kI, kS);
    vrm::Pose ref{vrm::QAxisAngle({0, 1, 0}, .7), {1, 1.2, -2}}; WheelCfg w; double now = 10;
    auto put = [&](int i, double deg) { Vec3 p = RimPoint(w, deg * D, w.radius); vrm::Pose q = vrm::Compose(ref, {{0, 0, 0, 1}, vrm::ToLH(p)}); g_pos[i] = {(float)q.p.x, (float)q.p.y, (float)q.p.z}; };
    auto fr = [&](bool menu = false) { HandsFrame(kB, 1, ref, true, menu, now += T); };
    put(0, -90); put(1, 90); fr(); g_sq[1] = 1; fr(); for (int a = 0; a <= 54; ++a) { put(1, 90 + a); fr(); }
    HandsView v = HandsGetView(); CHECK(v.valid && v.held[1] && !v.held[0] && Near(v.angle, 54 * D, 1e-4), "yawed + shifted reference: %g deg", v.angle / D);
    Pad h; (void)h; auto s0 = HandsInputGetStats(); CHECK(s0.virtualAdded, "virtual pad from the hook test");
    HandsSessionEnding(); CHECK(!HandsGetView().valid && g_sets == 0, "session end cleans up");
    g_attach = 0; HandsSessionCreated(F_Gipa, kI, kS); g_sq[1] = 0; g_pos[0] = g_pos[1] = {}; w.centre = {0.02, -.30, .45}; w.radius = .17; put(0, -90); put(1, 90); HandsRequestCalibrate(); fr(); HandsPoll();
    std::string t(512, 0); _wfopen_s(&f, ini.c_str(), L"rb"); if (f) { t.resize(fread(&t[0], 1, 512, f)); fclose(f); } Settings s = ParseSettings(t);
    CHECK(t.find("; keep me") != std::string::npos && s.enabled && s.wheel.releaseSec == 0 && Near(s.wheel.centre.x, .02, 2e-3) && Near(s.wheel.radius, .17, 2e-3), "calibration saved: %s", t.c_str());
    {   // the whole chain on the virtual pad: hands off -> 0, controllers asleep -> still fed (0), not focused -> goes stale
        HandsInputStats a = HandsInputGetStats(); g_handOn[0] = g_handOn[1] = false; fr(); CHECK(HandsGetView().valid && !HandsGetView().held[0] && !HandsGetView().held[1] && HandsGetView().angle == 0, "controllers asleep: nobody holds the wheel"); g_handOn[0] = g_handOn[1] = true; (void)a; }
    g_sync = XR_SESSION_NOT_FOCUSED; fr(); CHECK(!HandsGetView().valid, "focus lost: view off"); g_sync = XR_SUCCESS; HandsSessionEnding();
}
static int RealWgi() {   // same calls as azimuth.exe, with the hook in place; reads pads only
    CHECK(SUCCEEDED(RoInitialize(RO_INIT_MULTITHREADED)), "RoInitialize"); CHECK(HandsInputInstall(Log), "install");
    HSTRING_HEADER hh; HSTRING s; WindowsCreateStringReference(RuntimeClass_Windows_Gaming_Input_Gamepad, (UINT32)wcslen(RuntimeClass_Windows_Gaming_Input_Gamepad), &hh, &s);
    wgi::IGamepadStatics* st = nullptr; static HostH host; EventRegistrationToken t; CHECK(SUCCEEDED(RoGetActivationFactory(s, __uuidof(wgi::IGamepadStatics), (void**)&st)) && st, "factory"); if (!st) return 1;
    CHECK(SUCCEEDED(st->add_GamepadAdded(&host, &t)), "event");
    // then the list, like azimuth.exe (RVA 0x4B0700): a pad that arrived before the subscription raises no event for it
    auto list = [&] { PadView* w = nullptr; unsigned n = 0; if (SUCCEEDED(st->get_Gamepads(&w)) && w) { w->get_Size(&n); for (unsigned i = 0; i < n; ++i) { wgi::IGamepad* p = nullptr; if (SUCCEEDED(w->GetAt(i, &p)) && p) { bool have = false; for (auto x : host.got) have |= x == p; if (!have) host.got.push_back(p); } } w->Release(); } };
    list(); Sleep(1500);
    auto q = HandsInputGetStats(); printf("real WGI: attached %d, host handler %d, real pads %d, reading hooked %d, host saw %zu\n", q.attached, q.hostHandler, q.realPads, q.readingHooked, host.got.size());
    CHECK(q.attached && q.hostHandler, "attached through RoGetActivationFactory"); CHECK((int)host.got.size() == q.realPads, "our hook must not hide a pad from the host: %zu of %d", host.got.size(), q.realPads);
    Pad h; h.lx = -.5; h.rt = .75; HandsInputEnable(true); HandsInputPublish(h); HandsInputPump(); wgi::GamepadReading r{}; q = HandsInputGetStats();
    if (q.realPads == 0) { CHECK(host.got.size() == 1, "virtual pad"); } if (host.got.size()) { HandsInputPublish(h); CHECK(SUCCEEDED(host.got[0]->GetCurrentReading(&r)) && r.LeftThumbstickX == -.5 && r.RightTrigger == .75, "hands in the reading: %g %g", r.LeftThumbstickX, r.RightTrigger); }
    st->remove_GamepadAdded(t); return 0;
}
static void TestDraw() {
    std::vector<uint8_t> a(3 * kCell * kCell * 4); PaintAtlas(a.data(), 3 * kCell * 4);
    auto al = [&](int c, int x, int y) { return a[((size_t)y * 3 * kCell + c * kCell + x) * 4 + 3]; };
    CHECK(al(0, 128, 170) > 200 && al(1, 128, 128) > 200 && al(2, 128, 128) == 0 && al(2, 128, 8) > 100 && !al(0, 0, 0) && !al(1, 0, 0) && !al(2, 0, 0), "hand markers painted, wheel circle hollow");
    HandsView v = {}; v.valid = true; v.show = 2; v.wheel = WheelCfg(); v.handValid[0] = v.handValid[1] = true; v.held[1] = true; v.hand[0] = {{0, 0, 0, 1}, {-0.17, -0.3, 0.45}}; v.hand[1] = {{0, 0, 0, 1}, {0.17, -0.3, 0.45}};
    vrm::Pose ref = {vrm::QAxisAngle({0, 1, 0}, 0.5), {1, 1.2, -2}}, head = ref; QuadAt q[3];
    int n = PlaceQuads(v, ref, head, q); CHECK(n == 3 && q[0].cell == 2 && q[1].cell == 0 && q[2].cell == 1, "wheel + open left + holding right");
    for (int i = 1; i < 3; ++i) { vrm::Pose r = vrm::RelativeTo(ref, q[i].pose); CHECK(std::fabs(r.p.x - v.hand[i - 1].p.x) < 1e-6 && std::fabs(r.p.y + 0.3) < 1e-6 && std::fabs(r.p.z + 0.45) < 1e-6, "marker where the controller is");
        vrm::Vec3 z = vrm::QRotate(q[i].pose.q, {0, 0, 1}), d = vrm::VSub(head.p, q[i].pose.p); double l = std::sqrt(vrm::VDot(d, d)); CHECK(vrm::VDot(z, d) / l > 0.99999, "marker faces the eyes"); }
    v.angle = 0; PlaceQuads(v, ref, head, q); vrm::Vec3 c = v.wheel.centre, top = vrm::QRotate(vrm::RelativeTo(ref, q[0].pose).q, {0, 1, 0}); CHECK(top.y > 0.5 && top.z < 0 && std::fabs(vrm::RelativeTo(ref, q[0].pose).p.z + c.z) < 1e-6, "wheel circle: top leans away from the driver");
    v.angle = 0.6; PlaceQuads(v, ref, head, q); vrm::Vec3 t2 = vrm::QRotate(vrm::RelativeTo(ref, q[0].pose).q, {0, 1, 0}); CHECK(t2.x > 0.4, "wheel turned right: the mark goes right");
    v.show = 1; CHECK(PlaceQuads(v, ref, head, q) == 2, "showhands=1: hands only"); v.show = 0; CHECK(PlaceQuads(v, ref, head, q) == 0, "showhands=0"); v.show = 2; v.valid = false; CHECK(PlaceQuads(v, ref, head, q) == 0, "no view, no markers");
}

static void TestCombo() {
    ComboDetector d; Ctl c[2]; int fired = 0; Combo last = CB_NONE;
    auto run = [&](double sec, bool Ctl::*b, bool l, bool r, bool grip = false) { for (double t = 0; t < sec; t += T) { c[0] = c[1] = Ctl(); c[0].active = c[1].active = true; c[0].*b = l; c[1].*b = r;
        Combo k = d.Update(c, grip, T); if (k) { ++fired; last = k; } } };
    run(.9, &Ctl::thumb, 1, 1); CHECK(!fired, "too short"); run(.3, &Ctl::thumb, 1, 1); CHECK(fired == 1 && last == CB_RECENTRE, "both sticks"); run(3, &Ctl::thumb, 1, 1); CHECK(fired == 1, "once per press");
    run(.1, &Ctl::thumb, 1, 0); CHECK(!c[0].thumb, "one still down after the combination: not the game's"); run(.1, &Ctl::thumb, 0, 0); run(.1, &Ctl::thumb, 1, 0); CHECK(c[0].thumb, "single press reaches the game");
    fired = 0; run(3, &Ctl::upper, 0, 1); CHECK(!fired && c[1].upper, "B alone"); run(1.6, &Ctl::upper, 1, 1); CHECK(fired == 1 && last == CB_FLAT, "Y + B");
    fired = 0; run(3, &Ctl::lower, 1, 1); CHECK(!fired && c[0].lower && c[1].lower, "X + A with open hands stay the game's"); run(.1, &Ctl::lower, 0, 0); run(1.6, &Ctl::lower, 1, 1, true); CHECK(fired == 1 && last == CB_WHEEL, "X + A + grips");
    d.Reset(); fired = 0; for (int i = 0; i < 400; ++i) { c[0] = c[1] = Ctl(); c[0].active = true; c[0].thumb = c[1].thumb = true; if (d.Update(c, false, T)) ++fired; } CHECK(!fired, "one controller asleep");
}
int wmain(int c, wchar_t** v) {
    CHECK(MH_Initialize() == MH_OK, "minhook");
    if (c > 1 && !wcscmp(v[1], L"--wgi")) RealWgi();
    else { TestWheel(); TestDraw(); TestMap(); TestPadSwitch(); TestCombo(); TestXr(); TestHook(); TestGlue(c > 1 ? v[1] : L"."); }
    printf("handstest: %d passed, %d failed\n", g_pass, g_fail);
    fflush(stdout); TerminateProcess(GetCurrentProcess(), g_fail ? 1 : 0); return 0;   // hooks stay in place: no orderly unload
}
