// vrmenu.h - is the game showing a menu? (vrhook_st6; pure logic, unit-tested by vrselftest.exe)
//
// The record layout and the rules are those of UiModeDetector in FH2VR (https://github.com/Refilewski/FH2VR, MIT License,
// Copyright (c) Refilewski), which is made for the same game build (1.0.0.64). Written anew here; only reads, through a callback.
// Checked on the running game 2026-12-21: pause menu. All other states come from FH2VR and were not seen by us yet.
#pragma once
#include <cstdint>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <string>

namespace vrmenu {
enum Mode { UM_NONE = 0, UM_LOADING, UM_PAUSE, UM_PHOTO, UM_MAP, UM_GARAGE, UM_HUB, UM_COUNT };
inline const char* Name(int m) { static const char* n[UM_COUNT] = {"no menu", "loading", "pause menu", "photo mode", "map", "garage", "horizon hub"}; return n[m >= 0 && m < UM_COUNT ? m : 0]; }
typedef bool (*ReadFn)(uint64_t addr, void* dst, size_t n);   // false: not readable

constexpr uint64_t kBase = 0x140000000ull, kAudio = 0x0365D3D8, kPlayer = 0x034ABA60, kGmVt = 0x02C5F8C8, kSmVt = 0x02C5FD70;
constexpr uint64_t kRecLoading = 0x7A0, kRecPause = 0xC00, kRecMap = 0xE80;

struct Rec { bool ok = false, active = false; int32_t sub = 0; };
inline Rec ReadRec(ReadFn rd, uint64_t at, const char* name, int32_t type) {   // float 1.0, float active, int32 submode, int32 type, name
    struct { float one, active; int32_t sub, type; char name[24]; } b = {};
    Rec r; size_t n = strlen(name) + 1;
    if (!rd(at, &b, 16 + n) || b.one != 1.0f || b.type != type || memcmp(b.name, name, n) != 0) return r;
    if (b.active != 0.0f && b.active != 1.0f) return r;   // fading or not this layout
    r.ok = true; r.active = b.active == 1.0f; r.sub = b.sub;
    return r;
}
inline bool Ptr(ReadFn rd, uint64_t at, uint64_t& p) { p = 0; return rd(at, &p, 8) && p > 0x10000 && p < 0x7FFFFFFFFFFFull && !(p & 3); }

// one look; anything unexpected = UM_NONE (the game stays a 3D picture). *known: the menu records themselves were there
inline int Detect(ReadFn rd, bool* known = nullptr) {
    if (known) *known = false;
    uint64_t audio, reg, audio2, reg2;
    if (!Ptr(rd, kBase + kAudio, audio) || !Ptr(rd, audio + 0x630, reg)) return UM_NONE;
    Rec l = ReadRec(rd, reg + kRecLoading, "BASE_Loading", 1), p = ReadRec(rd, reg + kRecPause, "BASE_Paused", 2), m = ReadRec(rd, reg + kRecMap, "BASE_Map_Paused", 2);
    if (!Ptr(rd, kBase + kAudio, audio2) || !Ptr(rd, audio2 + 0x630, reg2) || audio2 != audio || reg2 != reg) return UM_NONE;   // moved while reading
    if (known) *known = l.ok && p.ok && m.ok;
    if (l.ok && l.active) return UM_LOADING;
    if (p.ok && m.ok) {
        if (p.active && !m.active && p.sub == 1) return UM_PAUSE;
        if (p.active && !m.active && p.sub == 2) return UM_PHOTO;
        if (m.active && !p.active && m.sub == 1) return UM_MAP;
    }
    // garage / hub: only if the front end words and both manager objects look exactly as expected
    uint32_t f[6]; uint64_t player, gm, sm, vt; uint8_t g[8]; int32_t s[6];
    const uint32_t mk = 0xC2A00000u;
    if (!rd(audio + 0x30, f, sizeof(f)) || f[0] || f[1] || f[2] != 0 || f[3] != mk || f[4] != mk || f[5] != mk) return UM_NONE;
    if (!Ptr(rd, kBase + kPlayer, player) || !Ptr(rd, player + 0x48, gm) || !Ptr(rd, player + 0x50, sm)) return UM_NONE;
    if (!rd(gm, &vt, 8) || vt != kBase + kGmVt || !rd(sm, &vt, 8) || vt != kBase + kSmVt) return UM_NONE;
    if (!rd(gm + 0x28, g, 8) || g[0] != 0 || g[1] != 1 || g[2] != 1 || g[3] != 1 || g[4] != 1 || g[7] != 0 || g[5] != g[6] || g[5] > 1) return UM_NONE;
    if (!g[5]) return UM_LOADING;
    if (!rd(sm + 0x10, s, sizeof(s)) || s[2] != 1 || s[5] != 5) return UM_NONE;
    if (s[0] == 3 && s[4] >= 0 && s[4] <= 0x40) return UM_GARAGE;
    if (s[0] == 2 && s[4] == 0) return UM_HUB;
    return UM_NONE;
}

// for the log: what is really there (st7: on the user's game the records were never recognised in a whole session)
inline std::string Describe(ReadFn rd) {
    uint64_t audio = 0, reg = 0; char b[200];
    if (!Ptr(rd, kBase + kAudio, audio)) { snprintf(b, sizeof(b), "no usable pointer at 0x%llx (%llx)", (unsigned long long)(kBase + kAudio), (unsigned long long)audio); return b; }
    if (!Ptr(rd, audio + 0x630, reg)) { snprintf(b, sizeof(b), "object %llx, no usable registry pointer at +0x630 (%llx)", (unsigned long long)audio, (unsigned long long)reg); return b; }
    std::string s; snprintf(b, sizeof(b), "object %llx registry %llx", (unsigned long long)audio, (unsigned long long)reg); s = b;
    for (uint64_t at : {kRecLoading, kRecPause, kRecMap}) {
        struct { float one, active; int32_t sub, type; char name[24]; } r = {};
        if (!rd(reg + at, &r, sizeof(r))) { s += "; unreadable"; continue; }
        for (char& c : r.name) if (c && (c < 32 || c > 126)) c = '?';
        r.name[23] = 0; snprintf(b, sizeof(b), "; +0x%llx %.3g %.3g sub %d type %d '%s'", (unsigned long long)at, r.one, r.active, r.sub, r.type, r.name); s += b;
    }
    return s;
}

// The camera travels (car driven): four steps of 0.25 s in a row at 3 to 150 m/s. A head or an orbiting showroom camera does not do that; a jump does not count.
struct Motion {
    bool driving = false;
    void Update(const double p[3], double ms) {
        if (t_ >= 0 && ms - t_ < 250) return;
        double d = 0; for (int k = 0; k < 3; ++k) { d += (p[k] - p_[k]) * (p[k] - p_[k]); p_[k] = p[k]; }
        double dt = t_ >= 0 ? (ms - t_) / 1000 : 1e9; t_ = ms; d = std::sqrt(d) / dt;
        n_ = dt < 1 && d > 3 && d < 150 ? n_ + 1 : 0; driving = n_ >= 4;
    }
private:
    double p_[3] = {}, t_ = -1; int n_ = 0;
};
// st7: which modes make the picture a flat screen. The hub rule is true in tunnels too (live session 2026-12-21: 4 of 5 hits were normal driving with the
// main camera drawn), and nothing known tells the two apart, so it never does by itself: a hub without the 3D camera is caught by vrmatch::NoCamera.
// Garage and loading: not while the car is moving.
inline bool MeansFlat(int mode, bool driving) {
    if (mode == UM_PAUSE || mode == UM_PHOTO || mode == UM_MAP) return true;
    return (mode == UM_GARAGE || mode == UM_LOADING) && !driving;
}

// on after `onMs` of menu (at least two looks), off after `offMs` without
struct Switch {
    double onMs = 25, offMs = 300;
    bool on = false; int seen = 0; double since = -1;
    bool Update(bool menu, double nowMs) {   // true: `on` changed
        if (menu == on) { since = -1; seen = 0; return false; }
        if (since < 0) since = nowMs;
        ++seen;
        if (seen < 2 || nowMs - since < (menu ? onMs : offMs)) return false;
        on = menu; since = -1; seen = 0; return true;
    }
};
}   // namespace vrmenu
