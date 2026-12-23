// vrlayer.h - pure maths of the submitted layer (vrhook_st4; no Windows/OpenXR dependency; unit-tested by vrselftest.exe).
//
// The game's picture is a pinhole image: tangents src[4] (left, right, up, down, positive), camera = the head pose it was
// rendered with, for stereo moved by (eyeX[e], 0, 0) along the head's own x axis. Four ways to hand it to the compositor:
//   native : projection layer with the RUNTIME'S OWN per-eye pose and fov (what every normal OpenXR game submits); the
//            picture is remapped into it, black outside.
//   quad   : ONE quad layer, one image, visible to both eyes, `dist` metres in front of the render camera. Both eyes look at
//            one flat object: this cannot show two different views.
//   proj   : projection layer with the picture's own (symmetric) fov for both eyes (vrhook .. st3).
//   quad2  : one quad per eye (left image only for the left eye, ...), geometrically the same picture as proj.
#pragma once
#include "vrxr_math.h"
namespace vrm {
enum LayerMode { LM_NATIVE = 0, LM_QUAD = 1, LM_PROJ = 2, LM_QUAD2 = 3 };
inline const char* LayerName(int m) { static const char* n[4] = {"native", "quad", "proj", "quad2"}; return n[m & 3]; }
struct LayerCfg {
    int mode = LM_NATIVE;
    double window = 0.6;      // stereo only: floating window at this distance (m), 0 = off
    double monoDist = 0;      // mono only (native/proj): the picture plane's distance (m); 0 = infinity
    double quadDist = 2.0;    // quad/quad2
    bool pattern = false, swapEyes = false, sameRect = false;
};
struct EyePlan {
    Pose pose;                // submitted view pose (native/proj) or quad centre pose (quad/quad2)
    double out[4];            // tangents of the submitted eye image = submitted fov
    Quat toPic;               // eye-image ray -> picture-camera ray (rotation)
    double shift;             // added to the picture tangent x (monoDist)
    double clip[4];           // visible part of the picture: tangent x min, x max, y min, y max
    double quadW, quadH;      // quad size (m)
    Pose cam;                 // the true viewpoint of this eye image (test pattern)
};
inline EyePlan PlanEye(const LayerCfg& c, int e, const Pose& head, const double src[4], bool stereo, const double eyeX[2], const Pose viewRel[2], const double viewTan[2][4]) {
    EyePlan r = {};
    r.toPic = {0, 0, 0, 1};
    for (int k = 0; k < 4; ++k) r.out[k] = src[k];
    r.clip[0] = -src[0]; r.clip[1] = src[1]; r.clip[2] = -src[3]; r.clip[3] = src[2];
    double x = stereo ? eyeX[e] : 0;
    Pose ec = {head.q, VAdd(head.p, QRotate(head.q, {x, 0, 0}))};   // the camera this eye's picture belongs to
    if (c.mode == LM_NATIVE) {
        r.pose = Compose(head, viewRel[e]);
        r.toPic = viewRel[e].q;
        for (int k = 0; k < 4; ++k) r.out[k] = viewTan[e][k];
        r.cam = r.pose;
    } else if (c.mode == LM_PROJ) { r.pose = ec; r.cam = stereo || c.pattern ? Pose{head.q, VAdd(head.p, QRotate(head.q, {viewRel[e].p.x, 0, 0}))} : head; if (c.pattern) r.pose = r.cam; }
    else {
        double d = c.quadDist;
        Pose from = c.mode == LM_QUAD2 ? ec : head;
        if (c.pattern && c.mode == LM_QUAD2) from.p = VAdd(head.p, QRotate(head.q, {viewRel[e].p.x, 0, 0}));
        r.cam = from;
        r.pose = {head.q, VAdd(from.p, QRotate(head.q, {(src[1] - src[0]) / 2 * d, (src[2] - src[3]) / 2 * d, -d}))};
        r.quadW = (src[0] + src[1]) * d; r.quadH = (src[2] + src[3]) * d;
    }
    if (!stereo && c.monoDist > 0 && (c.mode == LM_NATIVE || c.mode == LM_PROJ)) r.shift = viewRel[e].p.x / c.monoDist;
    // floating window: cut the outer edge of each eye so that the picture's border appears at `window` metres (in front of
    // the cockpit) instead of at infinity, where it would cut through nearer things
    if (stereo && c.window > 0 && c.mode != LM_QUAD) {
        double cut = (eyeX[1] - eyeX[0]) / c.window, lim = 0.25 * (src[0] + src[1]);
        cut = cut < 0 ? 0 : cut > lim ? lim : cut;
        if (e == 0) r.clip[0] += cut; else r.clip[1] -= cut;
    }
    return r;
}
// eye-image position (0..1, y down) -> picture tangents (x right, y up); false = black
inline bool PlanSample(const EyePlan& p, double u, double v, double& tx, double& ty) {
    Vec3 d = QRotate(p.toPic, {-p.out[0] + u * (p.out[0] + p.out[1]), p.out[2] - v * (p.out[2] + p.out[3]), -1});
    if (d.z > -1e-6) return false;
    tx = d.x / -d.z + p.shift; ty = d.y / -d.z;
    return tx >= p.clip[0] && tx <= p.clip[1] && ty >= p.clip[2] && ty <= p.clip[3];
}
// picture tangents -> eye-image position (inverse of PlanSample, without the clip)
inline void PlanProject(const EyePlan& p, double tx, double ty, double& u, double& v) {
    Vec3 d = QRotate(QConj(p.toPic), {tx - p.shift, ty, -1});
    u = (d.x / -d.z + p.out[0]) / (p.out[0] + p.out[1]); v = (p.out[2] - d.y / -d.z) / (p.out[2] + p.out[3]);
}
// share of the eye image that shows the picture (0..1), sampled on a grid that includes the edges
inline double PlanCoverage(const EyePlan& p, int n = 33) {
    int in = 0; double tx, ty;
    for (int y = 0; y < n; ++y) for (int x = 0; x < n; ++x) if (PlanSample(p, x / (n - 1.0), y / (n - 1.0), tx, ty)) ++in;
    return (double)in / (n * n);
}
// wide mode: the smallest frustum along the head's axes that contains both eyes' frusta (their corners, canted views
// included). One frustum for both eyes: the projection is the same in every frame whichever eye the game camera stands in,
// so a wrong eye can never come from it, and effects that compare two frames see no jump. +0.2 % against rounding.
inline void WideFrustum(const Pose viewRel[2], const double viewTan[2][4], double out[4]) {
    for (int k = 0; k < 4; ++k) out[k] = 0;
    for (int e = 0; e < 2; ++e) for (int c = 0; c < 4; ++c) {
        Vec3 d = QRotate(viewRel[e].q, {c & 1 ? viewTan[e][1] : -viewTan[e][0], c & 2 ? viewTan[e][2] : -viewTan[e][3], -1});
        if (d.z > -0.05) continue;
        double x = d.x / -d.z, y = d.y / -d.z, v[4] = {-x, x, y, -y};
        for (int k = 0; k < 4; ++k) if (v[k] * 1.002 > out[k]) out[k] = v[k] * 1.002;
    }
}
// wide mode: the game spreads its HUD (drawn for a flat 16:9 picture w x h) over the whole wide frustum, i.e. to the far corners and
// stretched. This gives the target rectangle (x' = ox + x * sx) that shows it undistorted, `deg` wide, straight ahead,
// `dist` metres away for the eye standing at eyeX (0 = no shift).
inline bool HudPlace(const double t[4], double w, double h, double deg, double dist, double eyeX, double& sx, double& sy, double& ox, double& oy) {
    double W = t[0] + t[1], H = t[2] + t[3];
    if (!(W > 0.1 && H > 0.1 && w > 0 && h > 0 && deg > 0 && dist > 0)) return false;
    double hw = std::tan(deg / 2 * 3.14159265358979 / 180), hh = hw * h / w;
    double fit = std::fmin(1.0, std::fmin(std::fmin(t[0], t[1]) / hw, std::fmin(t[2], t[3]) / hh)); hw *= fit; hh *= fit;   // never larger than the picture
    sx = 2 * hw / W; sy = 2 * hh / H;
    ox = ((t[0] - eyeX / dist) / W - sx / 2) * w; oy = (t[2] / H - sy / 2) * h;
    return true;
}
}   // namespace vrm
