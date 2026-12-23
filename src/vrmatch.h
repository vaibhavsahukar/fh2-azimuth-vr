// vrmatch.h - which of the views we wrote is a rendered camera view, and "the game draws without our camera" (vrhook_st7; pure logic,
// unit-tested by vrselftest.exe).
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace vrmatch {
struct View { uint32_t seq; bool full; int eye; double fwd[3], right[3], pos[3]; };
struct Id { bool matched, ambiguous; uint32_t seq; int eye; float dist, deg; };
constexpr double kSamePos = 0.001, kSameCos = 1.5e-7;   // float noise of a position ~6000 m from the origin; 0.03 deg

// ring: the last `size` views written, total = number ever written. Alternate eyes: the two cameras differ by position only (6 cm), so the
// nearest position decides; if a view of the other eye is about as near (car moving sideways) it is refused.
// Several views can be equally good: with the car standing and the head still ALL of the last ~2 s are. The NEWEST of them is the answer
// (until st6 float noise decided, so a new picture could be tagged with a pose up to 2 s old).
inline Id Match(const View* ring, uint32_t size, uint32_t total, const double fwd[3], const double right[3], const double pos[3]) {
    Id r = {false, false, 0, -1, 999.f, 180.f};
    uint32_t n = std::min(total, size);
    auto dot = [](const double* a, const double* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };
    auto at = [&](uint32_t i) -> const View& { return ring[(total - 1 - i) % size]; };
    auto dist = [&](const View& a) { return std::sqrt((pos[0] - a.pos[0]) * (pos[0] - a.pos[0]) + (pos[1] - a.pos[1]) * (pos[1] - a.pos[1]) + (pos[2] - a.pos[2]) * (pos[2] - a.pos[2])); };
    auto turn = [&](const View& a) { return std::min(dot(fwd, a.fwd), dot(right, a.right)); };
    double bestS = 0, eyeDp[2] = {1, 1}, nearDp = 1e9; bool mono = false;
    for (uint32_t i = 0; i < n; ++i) {
        const View& a = at(i); double dp = dist(a), s = turn(a);
        if (dp < nearDp) { nearDp = dp; r.dist = (float)dp; r.deg = (float)(std::acos(std::max(-1.0, std::min(1.0, s))) * 57.29578); r.seq = a.seq; r.eye = a.eye; }
        if (!a.full || !(s > 0.99999)) continue;
        if (a.eye >= 0) { if (dp < 0.01) eyeDp[a.eye & 1] = std::min(eyeDp[a.eye & 1], dp); }
        else if (dp < 0.02) { mono = true; bestS = std::max(bestS, s); }
    }
    int e = eyeDp[0] <= eyeDp[1] ? 0 : 1;
    if (eyeDp[e] < 0.01) {
        if (eyeDp[1 - e] < 0.01 && eyeDp[1 - e] < eyeDp[e] + 0.002) { r.ambiguous = true; return r; }
        double top = 0;   // the best direction among the views at this place
        for (uint32_t i = 0; i < n; ++i) { const View& a = at(i); if (a.full && a.eye == e && dist(a) <= eyeDp[e] + kSamePos) top = std::max(top, turn(a)); }
        for (uint32_t i = 0; i < n; ++i) { const View& a = at(i); if (a.full && a.eye == e && dist(a) <= eyeDp[e] + kSamePos && turn(a) >= top - kSameCos) { r.matched = true; r.seq = a.seq; r.eye = e; return r; } }
    }
    if (mono) for (uint32_t i = 0; i < n; ++i) { const View& a = at(i); if (a.full && a.eye < 0 && dist(a) < 0.02 && turn(a) >= bestS - kSameCos) { r.matched = true; r.seq = a.seq; r.eye = -1; return r; } }
    return r;
}

// The game goes on drawing (its render queue signals) but nothing with the main camera any more: a full-screen 2D screen (map, menu, ...).
// No signals at all = the game is stalled: the last picture is still the newest one, nothing to switch.
constexpr double kNoCamMs = 200; constexpr uint32_t kNoCamSignals = 6;
inline bool NoCamera(double msSinceCamera, uint32_t signalsSince) { return msSinceCamera > kNoCamMs && signalsSince >= kNoCamSignals; }
enum Old { OLD_NONE, OLD_NO_PRESENT, OLD_STALLED, OLD_NO_CAMERA, OLD_REFUSED, OLD_POSE, OLD_COUNT };
inline const char* OldName(int o) { static const char* n[OLD_COUNT] = {"-", "the game stopped presenting", "the game is stalled (presents repeat its last picture)", "the game draws without the main camera (2D screen)",
    "new pictures were refused (camera or eye not certain)", "the newest picture itself was rendered with an old view"}; return n[o >= 0 && o < OLD_COUNT ? o : 0]; }
constexpr double kOldMs = 250;   // a shown pose older than this is reported
inline int WhyOld(double poseAge, double copyAge, double presentAge, double camAge, uint32_t signals) {
    if (poseAge <= kOldMs) return OLD_NONE;
    if (presentAge > 150) return OLD_NO_PRESENT;
    if (camAge > 150) return signals >= kNoCamSignals ? OLD_NO_CAMERA : OLD_STALLED;
    return copyAge > 150 ? OLD_REFUSED : OLD_POSE;
}
}   // namespace vrmatch
