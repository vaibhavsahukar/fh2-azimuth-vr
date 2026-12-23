// hands_wheel.h - virtual steering wheel held by the Quest controllers + mapping to a gamepad state.
// Pure maths: no Windows / OpenXR dependency (unit-tested by handstest.exe). See docs\hands.md.
//
// SEAT SPACE (all positions here): the pose-block convention of vrxr_math.h: origin = the neutral (recentred) eye,
// left-handed, +x right, +y up, +z forward, metres. A controller pose gets here with ToLH(RelativeTo(reference, grip)).
// Wheel plane: u = right, v = "up" along the wheel face (top leaning away by the rake), n = towards the driver.
// Hand angle around the wheel: 0 at the top, POSITIVE CLOCKWISE as the driver sees it = steering right = stick +x.
#pragma once
#include "vrxr_math.h"
#include <cstdint>
#include <cstdlib>
#include <string>

namespace hands {
using vrm::Vec3;
constexpr double kPi = 3.14159265358979323846;
inline double Wrap(double a) { while (a > kPi) a -= 2 * kPi; while (a < -kPi) a += 2 * kPi; return a; }
inline double Clamp(double v, double lo, double hi) { return v < lo ? lo : v > hi ? hi : v; }
inline bool Finite(const Vec3& v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }

struct WheelCfg {
    // start value: a plain guess; calibrate in VR
    Vec3 centre{0.0, -0.25, 0.50};
   
    double rakeDeg = 20;             // wheel top leans away from the driver
    double radius = 0.185;           // rim centre line
    double grabDist = 0.10;          // palm to rim centre line, at the moment the grip closes
    double loseDist = 0.30;          // a closed hand further than this from the rim has let go
    double gripOn = 0.70, gripOff = 0.35;   // squeeze hysteresis
    double lockDeg = 135;            // wheel angle for full steering (each side)
    double releaseSec = 0.25;        // no hand: wheel runs back to the centre in this time (0 = at once)
    double lostSec = 0.25;           // hand tracking lost this long = hand off the wheel
    double curve = 1.0;              // output = |s|^curve
    double deadzone = 0.0;           // inner deadzone of the game to jump over (0..0.5)
};

struct HandIn { bool valid = false; Vec3 pos{0, 0, 0}; double squeeze = 0; };   // valid: position tracked, seat space

struct WheelOut { double steer = 0, angle = 0; bool held[2] = {false, false}; bool grabbed[2] = {false, false}; bool any() const { return held[0] || held[1]; } };

struct RimCoord { double angle, rho, dist; };   // dist = distance to the rim centre line (a circle)
inline RimCoord ToRim(const WheelCfg& c, const Vec3& p) {
    double r = c.rakeDeg * kPi / 180, s = std::sin(r), k = std::cos(r);
    Vec3 d = vrm::VSub(p, c.centre);
    double a = d.x, b = d.y * k + d.z * s, h = d.y * s - d.z * k;
    double rho = std::sqrt(a * a + b * b);
    return {std::atan2(a, b), rho, std::sqrt((rho - c.radius) * (rho - c.radius) + h * h)};
}
inline Vec3 RimPoint(const WheelCfg& c, double angle, double rho) {   // inverse (on the wheel plane); also for drawing
    double r = c.rakeDeg * kPi / 180, a = rho * std::sin(angle), b = rho * std::cos(angle);
    return {c.centre.x + a, c.centre.y + b * std::cos(r), c.centre.z + b * std::sin(r)};
}

class WheelModel {
public:
    WheelCfg cfg;
    void Reset() { for (auto& h : h_) h = {}; angle_ = 0; relT_ = 0; relFrom_ = 0; }
    double angle() const { return angle_; }
    // one tick; dt seconds since the previous one
    WheelOut Update(const HandIn in[2], double dt) {
        WheelOut o;
        if (!std::isfinite(dt) || dt < 0 || dt > 0.5) { Reset(); dt = 0; }   // the loop stalled: nobody holds the wheel
        const double lock = Clamp(cfg.lockDeg, 10, 540) * kPi / 180;
        bool lostOne = false; const bool wasHeld = h_[0].held || h_[1].held;
        for (int i = 0; i < 2; ++i) {
            H& h = h_[i];
            if (!(in[i].valid && Finite(in[i].pos) && std::isfinite(in[i].squeeze))) {
                h.bad += dt;
                if (h.bad >= cfg.lostSec) { if (h.held) { h.held = false; lostOne = true; } h.closed = true; }   // must open and close again
                continue;
            }
            h.bad = 0;
            const bool was = h.closed;
            h.closed = was ? in[i].squeeze > cfg.gripOff : in[i].squeeze >= cfg.gripOn;
            RimCoord rc = ToRim(cfg, in[i].pos);
            if (h.held) {
                if (!h.closed || rc.dist > cfg.loseDist) { h.held = false; lostOne = true; }
                else if (rc.rho > 0.25 * cfg.radius) { h.un += Wrap(rc.angle - h.last); h.last = rc.angle; }   // near the hub the angle means nothing
            } else if (h.closed && !was && rc.dist <= cfg.grabDist && rc.rho > 0.25 * cfg.radius) {   // only the closing of the hand grabs
                h.held = o.grabbed[i] = true; h.last = h.un = rc.angle; h.off = h.un - angle_;
            }
        }
        const int n = (int)h_[0].held + (int)h_[1].held;
        if (n) {
            if (lostOne) Rebase();   // the remaining hand carries on from the present angle, no jump
            double sum = 0; for (auto& h : h_) if (h.held) sum += h.un - h.off;
            angle_ = sum / n;
            if (std::fabs(angle_) > lock) { angle_ = Clamp(angle_, -lock, lock); Rebase(); }   // end stop: turning back acts at once
            relT_ = 0;
        } else {
            if (wasHeld) { relFrom_ = angle_; relT_ = 0; }
            relT_ += dt;
            angle_ = cfg.releaseSec > 0 && relT_ < cfg.releaseSec ? relFrom_ * (1 - relT_ / cfg.releaseSec) : 0;
        }
        o.held[0] = h_[0].held; o.held[1] = h_[1].held; o.angle = angle_;
        double s = Clamp(angle_ / lock, -1, 1), m = std::pow(std::fabs(s), Clamp(cfg.curve, 0.2, 5));
        if (m > 1e-4) { double dz = Clamp(cfg.deadzone, 0, 0.5); o.steer = (s < 0 ? -1 : 1) * (dz + (1 - dz) * m); }
        return o;
    }
private:
    struct H { bool held = false, closed = true; double last = 0, un = 0, off = 0, bad = 0; };   // closed at start: an already closed hand does not grab
    H h_[2]; double angle_ = 0, relT_ = 0, relFrom_ = 0;
    void Rebase() { for (auto& h : h_) if (h.held) h.off = h.un - angle_; }
};

// Calibration: both hands on the visible rim at 9 and 3 o'clock. Centre = middle, radius = half the distance.
// The rake cannot be seen from two points; it is kept. false (cfg untouched) when the pose is implausible.
inline bool CalibrateNineThree(WheelCfg& c, const Vec3& left, const Vec3& right, std::string* why = nullptr) {
    auto no = [&](const char* w) { if (why) *why = w; return false; };
    if (!Finite(left) || !Finite(right)) return no("a hand is not tracked");
    if (right.x <= left.x) return no("hands crossed");
    Vec3 d = vrm::VSub(right, left); double r = std::sqrt(vrm::VDot(d, d)) / 2;
    if (r < 0.12 || r > 0.28) return no("hands not a wheel diameter apart (24..56 cm)");
    if (std::fabs(d.y) > 0.08 || std::fabs(d.z) > 0.12) return no("hands not level");
    Vec3 m{(left.x + right.x) / 2, (left.y + right.y) / 2, (left.z + right.z) / 2};
    if (std::fabs(m.x) > 0.35 || m.y > 0.10 || m.y < -0.80 || m.z < 0.10 || m.z > 0.90) return no("not in front of the driver (recentre first)");
    c.centre = m; c.radius = r; return true;
}

// ---------------------------------------------------------------- controllers -> gamepad
// button bits = Windows.Gaming.Input.GamepadButtons
enum : uint32_t { PB_MENU = 1, PB_VIEW = 2, PB_A = 4, PB_B = 8, PB_X = 16, PB_Y = 32, PB_UP = 64, PB_DOWN = 128, PB_LEFT = 256, PB_RIGHT = 512,
                  PB_LB = 1024, PB_RB = 2048, PB_LTHUMB = 4096, PB_RTHUMB = 8192 };
struct Pad { uint32_t buttons = 0; double lt = 0, rt = 0, lx = 0, ly = 0, rx = 0, ry = 0; bool realStick = false, padMode = false; };   // realStick (hands' pad): the real pad's left stick may take over (menus, or stickfallback=1); padMode: the player drives with the real pad, the hands' pad is not merged at all
struct Ctl { bool active = false; double trigger = 0, sx = 0, sy = 0; bool lower = false, upper = false, thumb = false, menu = false; };   // lower = X / A, upper = Y / B

// Driving: right trigger = throttle, left = brake, left stick = D-PAD ONLY (it must never steer), right stick = look.
// Menu (no live driving camera): the left stick is the left stick; the wheel is off.
// Left stick click = LB, right stick click = RB; menu button: short = Menu, held 0.6 s = View.
class PadMapper {
public:
    void Reset() { *this = PadMapper(); }
    Pad Map(const Ctl c[2], double steer, bool menuMode, double dt) {
        Pad p;
        auto unit = [](double v) { return std::isfinite(v) ? Clamp(v, -1, 1) : 0.0; };
        auto pos = [](double v) { return std::isfinite(v) ? Clamp(v, 0, 1) : 0.0; };
        if (!std::isfinite(dt) || dt < 0) dt = 0;
        const Ctl &l = c[0], &r = c[1];
        if (l.active) {
            p.lt = pos(l.trigger);
            double x = unit(l.sx), y = unit(l.sy);
            if (menuMode) { p.lx = x; p.ly = y; }
            else {
                if (std::fabs(x) > std::fabs(y)) { dx_ = std::fabs(x) > (dx_ ? 0.45 : 0.65) ? (x > 0 ? 1 : -1) : 0; dy_ = 0; }
                else { dy_ = std::fabs(y) > (dy_ ? 0.45 : 0.65) ? (y > 0 ? 1 : -1) : 0; dx_ = 0; }
                p.buttons |= dx_ > 0 ? PB_RIGHT : dx_ < 0 ? PB_LEFT : 0; p.buttons |= dy_ > 0 ? PB_UP : dy_ < 0 ? PB_DOWN : 0;
            }
            if (l.lower) p.buttons |= PB_X;
            if (l.upper) p.buttons |= PB_Y;
            if (l.thumb) p.buttons |= PB_LB;
        } else dx_ = dy_ = 0;
        const bool m = l.active && l.menu;
        if (m) { held_ += dt; if (held_ >= 0.6) p.buttons |= PB_VIEW; }
        else { if (held_ > 0 && held_ < 0.6 && l.active) pulse_ = 0.12; held_ = 0; }
        if (pulse_ > 0) { p.buttons |= PB_MENU; pulse_ -= dt; }
        if (r.active) {
            p.rt = pos(r.trigger); p.rx = unit(r.sx); p.ry = unit(r.sy);
            if (r.lower) p.buttons |= PB_A;
            if (r.upper) p.buttons |= PB_B;
            if (r.thumb) p.buttons |= PB_RB;
        }
        if (!menuMode) p.lx = unit(steer);
        return p;
    }
private:
    int dx_ = 0, dy_ = 0; double held_ = 0, pulse_ = 0;
};

// The hands' pad merged into the real one: buttons OR, triggers the larger, right stick the larger deflection. Left stick: the
// hands own it. Design rule: with no hand on the wheel the car does not steer - while driving the
// real left stick is ignored completely. Only with h.realStick (menus; stickfallback=1) a clear push (> 0.25) of it wins.
inline Pad MergePads(const Pad& real, const Pad& h) {
    Pad o; o.buttons = real.buttons | h.buttons; o.lt = real.lt > h.lt ? real.lt : h.lt; o.rt = real.rt > h.rt ? real.rt : h.rt;
    bool realLeft = h.realStick && std::hypot(real.lx, real.ly) > 0.25; o.lx = realLeft ? real.lx : h.lx; o.ly = realLeft ? real.ly : h.ly;
    bool realRight = std::hypot(real.rx, real.ry) >= std::hypot(h.rx, h.ry); o.rx = realRight ? real.rx : h.rx; o.ry = realRight ? real.ry : h.ry;
    return o;
}

// HANDS mode / PAD mode (hands.ini padmode=1). The rule "no hand on the wheel = no steering" belongs to driving with the hands. Somebody
// who takes the Xbox pad instead is in PAD mode: markers hidden, the real pad reaches the game untouched (it steers, whatever stickfallback says).
//   -> PAD    no hand holds the wheel and the real pad is used on purpose: a button, or stick > 0.35 / trigger > 0.25 for 80 ms (drift is less)
//   -> HANDS  a hand takes the wheel: at once. Or a Quest button, or trigger / stick > 0.6 for 150 ms, while the real pad was left alone for 0.5 s
// Neither mode ends by itself: putting everything down changes nothing (no flicker).
class PadSwitch {
public:
    bool pad = false;
    void Reset() { *this = PadSwitch(); }
    bool Update(const Pad* real, const Ctl c[2], bool holding, double dt) {   // real: null = no (fresh) real pad. true: `pad` changed
        if (!std::isfinite(dt) || dt < 0) dt = 0;
        bool rb = real && real->buttons, ra = real && (std::hypot(real->lx, real->ly) > 0.35 || std::hypot(real->rx, real->ry) > 0.35 || real->lt > 0.25 || real->rt > 0.25);
        realT_ = ra ? realT_ + dt : 0; quiet_ = ra || rb ? 0 : quiet_ + dt;
        bool qb = false, qa = false;
        for (int i = 0; i < 2; ++i) if (c[i].active) { qb |= c[i].lower || c[i].upper || c[i].thumb || c[i].menu; qa |= c[i].trigger > 0.6 || std::hypot(c[i].sx, c[i].sy) > 0.6; }
        questT_ = qa ? questT_ + dt : 0;
        bool was = pad;
        if (holding) pad = false;
        else if (!pad) pad = rb || realT_ >= 0.08;
        else if (quiet_ >= 0.5 && (qb || questT_ >= 0.15)) pad = false;
        return pad != was;
    }
private:
    double realT_ = 0, questT_ = 0, quiet_ = 1;
};
inline bool SanePad(const Pad& p) {
    auto in = [](double v, double lo) { return v >= lo && v <= 1; };   // false for NaN
    return !(p.buttons & ~0x3FFFu) && in(p.lt, 0) && in(p.rt, 0) && in(p.lx, -1) && in(p.ly, -1) && in(p.rx, -1) && in(p.ry, -1);
}

// Two buttons at the same time, one on each hand, held: what the mod itself does (docs\\hands.md). While both are down neither reaches the game;
// the first of the two may get through for the moment before the second one follows.
//   both stick clicks 1 s = recentre     Y + B 1.5 s = 3D / flat screen     X + A 1.5 s with both grips closed (hands at 9 and 3) = calibrate the wheel
enum Combo { CB_NONE, CB_RECENTRE, CB_FLAT, CB_WHEEL };
class ComboDetector {
public:
    void Reset() { *this = ComboDetector(); }
    Combo Update(Ctl c[2], bool gripsClosed, double dt) {   // clears the buttons it took in c
        if (!std::isfinite(dt) || dt < 0 || dt > 0.5) dt = 0;
        bool d[3] = {both(c, &Ctl::thumb), both(c, &Ctl::upper), both(c, &Ctl::lower) && gripsClosed};
        const Combo id[3] = {CB_RECENTRE, CB_FLAT, CB_WHEEL}; const double need[3] = {1.0, 1.5, 1.5};
        bool Ctl::*const b[3] = {&Ctl::thumb, &Ctl::upper, &Ctl::lower};
        Combo out = CB_NONE;
        for (int i = 0; i < 3; ++i) {
            if (d[i]) mine_[i] = true;
            else if (!(c[0].*b[i]) && !(c[1].*b[i])) mine_[i] = false;   // both let go: the buttons are the game's again
            t_[i] = d[i] ? t_[i] + dt : 0;
            if (!d[i]) fired_[i] = false;
            if (t_[i] >= need[i] && !fired_[i] && out == CB_NONE) { fired_[i] = true; out = id[i]; }
            if (mine_[i]) c[0].*b[i] = c[1].*b[i] = false;
        }
        if (out != CB_NONE) last_ = out;
        return out;
    }
    Combo last() const { return last_; }
private:
    static bool both(const Ctl c[2], bool Ctl::*b) { return c[0].active && c[1].active && c[0].*b && c[1].*b; }
    double t_[3] = {}; bool fired_[3] = {}, mine_[3] = {}; Combo last_ = CB_NONE;
};

// ---------------------------------------------------------------- settings (hands.ini, key=value)
#ifdef FH2VR_MOD
constexpr bool kHandsDefault = true;    // packaged mod: hands are on unless settings.ini says hands=0
#else
constexpr bool kHandsDefault = false;
#endif
struct Settings { bool enabled = kHandsDefault; bool stickFallback = false; int showHands = 1; bool padMode = true; WheelCfg wheel; };   // showHands 0 nothing, 1 hands, 2 hands + the wheel circle
inline bool SetKey(Settings& s, const std::string& k, const std::string& v) {   // false: unknown key or value out of range (old value kept)
    char* end = nullptr; double d = std::strtod(v.c_str(), &end);
    if (end == v.c_str() || !std::isfinite(d)) return false;
    if (k == "hands") { s.enabled = d != 0; return true; }
    if (k == "stickfallback") { s.stickFallback = d != 0; return true; }
    if (k == "padmode") { s.padMode = d != 0; return true; }
    if (k == "showhands") { if (d < 0 || d > 2) return false; s.showHands = (int)d; return true; }
    WheelCfg& w = s.wheel;
    struct E { const char* n; double* p; double lo, hi; } t[] = {
        {"wheelx", &w.centre.x, -0.6, 0.6}, {"wheely", &w.centre.y, -1, 0.3}, {"wheelz", &w.centre.z, 0.05, 1}, {"wheelrake", &w.rakeDeg, -10, 80},
        {"wheelradius", &w.radius, 0.10, 0.30}, {"grabdist", &w.grabDist, 0.03, 0.30}, {"losedist", &w.loseDist, 0.05, 1}, {"gripon", &w.gripOn, 0.05, 1},
        {"gripoff", &w.gripOff, 0.01, 0.95}, {"wheellock", &w.lockDeg, 30, 540}, {"releasesec", &w.releaseSec, 0, 2}, {"steercurve", &w.curve, 0.2, 5}, {"steerdeadzone", &w.deadzone, 0, 0.5}};
    for (auto& e : t) if (k == e.n) { if (d < e.lo || d > e.hi) return false; *e.p = d; return true; }
    return false;
}
inline Settings ParseSettings(const std::string& text) {
    Settings s; size_t i = 0;
    auto trim = [](std::string x) { size_t a = x.find_first_not_of(" \t\r"), b = x.find_last_not_of(" \t\r"); return a == std::string::npos ? std::string() : x.substr(a, b - a + 1); };
    while (i < text.size()) {
        size_t e = text.find('\n', i); if (e == std::string::npos) e = text.size();
        std::string l = text.substr(i, e - i); i = e + 1;
        size_t c = l.find(';'); if (c != std::string::npos) l.resize(c);
        size_t q = l.find('='); if (q != std::string::npos) SetKey(s, trim(l.substr(0, q)), trim(l.substr(q + 1)));
    }
    if (s.wheel.gripOff >= s.wheel.gripOn) { WheelCfg d; s.wheel.gripOn = d.gripOn; s.wheel.gripOff = d.gripOff; }
    return s;
}
}   // namespace hands
