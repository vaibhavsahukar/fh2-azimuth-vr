// hands.cpp - glue: controllers -> seat space -> wheel -> pad -> host input. See hands.h, docs\hands.md.
#include "hands.h"
#include <atomic>
#include <cstdio>

static HandsLogFn g_hl = nullptr;
#define HL(...) do { if (g_hl) g_hl(__VA_ARGS__); } while (0)
static std::atomic<bool> g_en{false}, g_cal{false}, g_save{false};
static std::wstring g_ini; static FILETIME g_iniT = {};
static SRWLOCK g_l = SRWLOCK_INIT;                         // g_set, g_view
static hands::Settings g_set; static bool g_setNew = false; static HandsView g_view = {};
struct Lk { Lk() { AcquireSRWLockExclusive(&g_l); } ~Lk() { ReleaseSRWLockExclusive(&g_l); } };
static HandsXr g_xr; static hands::WheelModel g_wheel; static hands::PadMapper g_map; static hands::PadSwitch g_sw; static hands::ComboDetector g_combo; static std::atomic<int> g_comboOut{0}; static double g_last = -1;   // XR thread

static bool ReadText(std::string& out, FILETIME* ft) {
    HANDLE f = CreateFileW(g_ini.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    static char b[16384]; DWORD n = 0;   // hotkey thread (and once at start) only
    BOOL ok = ReadFile(f, b, sizeof(b), &n, nullptr); if (ft) GetFileTime(f, nullptr, nullptr, ft);
    CloseHandle(f); if (ok) out.assign(b, n);
    return ok != 0;
}
static void SaveWheel() {   // replaces only the four calibrated keys, keeps every other line
    std::string t, o; hands::WheelCfg w; ReadText(t, nullptr);
    { Lk k; w = g_set.wheel; }
    for (size_t i = 0; i < t.size();) {
        size_t e = t.find('\n', i); if (e == std::string::npos) e = t.size();
        std::string l = t.substr(i, e - i); i = e + 1; if (!l.empty() && l.back() == '\r') l.pop_back();
        size_t a = l.find_first_not_of(" \t"); std::string key = a == std::string::npos ? "" : l.substr(a, l.find_first_of(" \t=", a) - a);
        if (key != "wheelx" && key != "wheely" && key != "wheelz" && key != "wheelradius") o += l + "\r\n";
    }
    char b[200]; int n = snprintf(b, sizeof(b), "wheelx=%.3f\r\nwheely=%.3f\r\nwheelz=%.3f\r\nwheelradius=%.3f\r\n", w.centre.x, w.centre.y, w.centre.z, w.radius);
    o.append(b, n);
    std::wstring tmp = g_ini + L".tmp"; DWORD wr = 0;
    HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) { HL("HANDS: calibration not saved (error %lu)", GetLastError()); return; }
    BOOL ok = WriteFile(f, o.data(), (DWORD)o.size(), &wr, nullptr) && wr == o.size(); CloseHandle(f);
    ok = ok && MoveFileExW(tmp.c_str(), g_ini.c_str(), MOVEFILE_REPLACE_EXISTING);
    HL("HANDS: wheel calibration %s", ok ? "saved" : "NOT saved");
}
bool HandsEnabled() { return g_en.load(); }
void HandsInit(const std::wstring& ini, HandsLogFn log) {
    g_hl = log; g_ini = ini;
    std::string t; if (ReadText(t, &g_iniT)) { Lk k; g_set = hands::ParseSettings(t); g_setNew = true; }
    if (!g_set.enabled) { HL("HANDS: off (hands=1 in the settings, then restart the game)"); return; }
    g_en = HandsInputInstall(log);
}
void HandsSessionCreated(PFN_xrGetInstanceProcAddr gipa, XrInstance inst, XrSession ses) {
    if (!g_en.load()) return;
    std::string why; bool ok = g_xr.Create(gipa, inst, ses, &why);
    g_wheel.Reset(); g_map.Reset(); g_combo.Reset(); g_last = -1;
    HL("HANDS: controller actions %s%s", ok ? "ready" : "NOT available: ", ok ? "" : why.c_str());
}
static hands::Vec3 Seat(const vrm::Pose& ref, const vrm::Pose& p, vrm::Pose* full) {
    vrm::Pose r = vrm::RelativeTo(ref, p); r = {vrm::ToLH(r.q), vrm::ToLH(r.p)}; if (full) *full = r; return r.p;
}
void HandsFrame(XrSpace base, XrTime t, const vrm::Pose& ref, bool haveRef, bool menu, double now) {
    if (!g_en.load() || !g_xr.ok()) return;
    bool fallback, autoPad; int show; { Lk k; if (g_setNew) { g_setNew = false; g_wheel.cfg = g_set.wheel; } fallback = g_set.stickFallback; show = g_set.showHands; autoPad = g_set.padMode; }
    double dt = g_last < 0 ? 0 : now - g_last; g_last = now;
    HandsSample s; HandsView v = {};
    if (!g_xr.Poll(base, t, s) || !haveRef) {   // no input session (headset off, system menu): nothing published -> real pad only
        g_wheel.Reset(); g_map.Reset(); HandsInputEnable(false); Lk k; g_view = v; return;
    }
    hands::HandIn in[2]; hands::Ctl c[2];
    for (int i = 0; i < 2; ++i) {
        const HandSample& h = s.h[i];
        if (h.valid) in[i].pos = Seat(ref, h.grip, &v.hand[i]);
        v.handValid[i] = h.valid; in[i].valid = h.active && h.valid && !menu; in[i].squeeze = h.squeeze;
        c[i] = {h.active, h.trigger, h.sx, h.sy, h.lower, h.upper, h.thumb, h.menu};
    }
    switch (g_combo.Update(c, s.h[0].squeeze > 0.5f && s.h[1].squeeze > 0.5f, dt)) {
    case hands::CB_RECENTRE: case hands::CB_FLAT: g_comboOut = g_combo.last(); g_xr.Haptic(0, 0.6f, 0.08f); g_xr.Haptic(1, 0.6f, 0.08f); break;
    case hands::CB_WHEEL: if (!menu) { g_cal = true; HL("HANDS: wheel calibration requested (X + A)"); } break;
    default: break;
    }
    if (g_cal.load() && s.h[0].valid && s.h[1].valid) {
        g_cal = false; std::string why;
        if (hands::CalibrateNineThree(g_wheel.cfg, in[0].pos, in[1].pos, &why)) {
            const auto& w = g_wheel.cfg; { Lk k; g_set.wheel = w; } g_save = true;
            HL("HANDS: wheel calibrated: centre %.3f %.3f %.3f m, radius %.3f m", w.centre.x, w.centre.y, w.centre.z, w.radius);
            g_xr.Haptic(0, 0.8f, 0.1f); g_xr.Haptic(1, 0.8f, 0.1f);
        } else { HL("HANDS: calibration refused: %s", why.c_str()); g_xr.Haptic(0, 0.4f, 0.6f); g_xr.Haptic(1, 0.4f, 0.6f); }   // one long buzz
    }
    if (menu) g_wheel.Reset();
    hands::WheelOut w = g_wheel.Update(in, dt);
    for (int i = 0; i < 2; ++i) if (w.grabbed[i]) g_xr.Haptic(i, 0.5f, 0.04f);
    // controllers switched off or put away = no hand on the wheel: still no steering (user's rule); the rest of the real pad works
    hands::Pad p = g_map.Map(c, w.steer, menu, dt); p.realStick = menu || fallback;
    hands::Pad real; bool haveReal = HandsInputReal(real);
    if (!autoPad) g_sw.Reset();
    else if (g_sw.Update(haveReal ? &real : nullptr, c, w.held[0] || w.held[1], dt))
        HL("HANDS: %s", g_sw.pad ? "PAD mode: the real gamepad is being used, hands hidden, the pad steers" : "HANDS mode: markers shown, steering only with a hand on the wheel");
    p.padMode = g_sw.pad;
    HandsInputPublish(p); HandsInputEnable(true);
    v.valid = true; v.show = g_sw.pad ? 0 : show; v.padMode = g_sw.pad; v.held[0] = w.held[0]; v.held[1] = w.held[1]; v.angle = w.angle; v.wheel = g_wheel.cfg;
    Lk k; g_view = v;
}
void HandsSessionEnding() { HandsInputEnable(false); g_xr.Destroy(); g_wheel.Reset(); g_map.Reset(); g_sw.Reset(); g_last = -1; Lk k; g_view = {}; }
int HandsTakeCombo() { return g_comboOut.exchange(0); }
void HandsRequestCalibrate() { if (g_en.load()) g_cal = true; }
HandsView HandsGetView() { Lk k; return g_view; }
void HandsPoll() {
    if (!g_en.load()) return;
    HandsInputPump();
    if (g_save.exchange(false)) SaveWheel();
    static ULONGLONG last = 0; ULONGLONG n = GetTickCount64(); if (n - last < 1000) return; last = n;
    WIN32_FILE_ATTRIBUTE_DATA a = {}; std::string t; FILETIME ft = {};
    if (!GetFileAttributesExW(g_ini.c_str(), GetFileExInfoStandard, &a) || CompareFileTime(&a.ftLastWriteTime, &g_iniT) == 0) return;
    if (ReadText(t, &ft)) { g_iniT = ft; Lk k; g_set = hands::ParseSettings(t); g_setNew = true; HL("HANDS: settings re-read (hands=0/1 itself needs a game restart)"); }
}
