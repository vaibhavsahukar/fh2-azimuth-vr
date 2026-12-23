// vrxr_math.h - pure maths for the OpenXR component (no Windows/OpenXR dependency; unit-tested by vrselftest.exe).
//
// Conventions
//   OpenXR (XR):   right-handed, +x right, +y up, -z forward, metres; quaternion (x, y, z, w), Hamilton product.
//   pose block:    camera-local LEFT-handed, +x right, +y up, +z forward (docs\pose-api.md / vrpose.h).
//                  XR -> LH: position (x, y, -z); quaternion (-qx, -qy, qz, qw)  (mirror of the z axis).
//   Reference ("neutral head"): set at recentre = the head POSITION and the YAW part of the head orientation (pitch and
//   roll are not taken into the reference, so the game horizon stays level with the real horizon).
//   Head delta (what the view hook applies to the game's cockpit camera) = reference^-1 * head, expressed in LH.
//   Projection layer pose of a frame = the XR head pose whose delta the game rendered with (ref * delta = head).
#pragma once
#include <cmath>

namespace vrm {

struct Quat { double x, y, z, w; };
struct Vec3 { double x, y, z; };
struct Pose { Quat q; Vec3 p; };

inline Quat QMul(const Quat& a, const Quat& b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
            a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
            a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}
inline Quat QConj(const Quat& a) { return {-a.x, -a.y, -a.z, a.w}; }
inline double QNorm(const Quat& a) { return std::sqrt(a.x * a.x + a.y * a.y + a.z * a.z + a.w * a.w); }
inline Quat QNormalize(const Quat& a) { double n = QNorm(a); if (!(n > 1e-12)) return {0, 0, 0, 1}; return {a.x / n, a.y / n, a.z / n, a.w / n}; }
inline Vec3 QRotate(const Quat& q, const Vec3& v) {   // q v q*
    Quat p{v.x, v.y, v.z, 0};
    Quat r = QMul(QMul(q, p), QConj(q));
    return {r.x, r.y, r.z};
}
inline Vec3 VSub(const Vec3& a, const Vec3& b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline Vec3 VAdd(const Vec3& a, const Vec3& b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline double VDot(const Vec3& a, const Vec3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline Quat QAxisAngle(const Vec3& axis, double rad) { double s = std::sin(rad / 2); return {axis.x * s, axis.y * s, axis.z * s, std::cos(rad / 2)}; }

// XR (right-handed, -z forward) -> pose-block LH (+z forward)
inline Vec3 ToLH(const Vec3& v) { return {v.x, v.y, -v.z}; }
inline Quat ToLH(const Quat& q) { return {-q.x, -q.y, q.z, q.w}; }

// yaw-only part of an XR orientation: rotation about +y that turns -z to the horizontal projection of the head forward
inline Quat YawOnly(const Quat& q) {
    Vec3 f = QRotate(q, {0, 0, -1});
    double h = std::sqrt(f.x * f.x + f.z * f.z);
    if (h < 1e-6) {   // looking straight up/down: use the up vector's horizontal part instead (rare)
        Vec3 u = QRotate(q, {0, 1, 0});
        f = {f.y > 0 ? -u.x : u.x, 0, f.y > 0 ? -u.z : u.z};
        h = std::sqrt(f.x * f.x + f.z * f.z);
        if (h < 1e-6) return {0, 0, 0, 1};
    }
    double yaw = std::atan2(-f.x, -f.z);   // angle about +y from -z toward -x (right-hand rule)
    return QAxisAngle({0, 1, 0}, yaw);
}
inline Pose MakeReference(const Pose& head) { return {YawOnly(QNormalize(head.q)), head.p}; }

// head delta relative to the reference, in XR (RH) coordinates of the reference frame
inline Pose RelativeTo(const Pose& ref, const Pose& head) {
    Quat ri = QConj(ref.q);
    return {QNormalize(QMul(ri, head.q)), QRotate(ri, VSub(head.p, ref.p))};
}
inline Pose Compose(const Pose& a, const Pose& b) { return {QNormalize(QMul(a.q, b.q)), VAdd(a.p, QRotate(a.q, b.p))}; }

// OpenXR XrFovf angles (left/down negative) -> positive tangents left, right, up, down
inline void FovToTangents(double angleLeft, double angleRight, double angleUp, double angleDown, double out[4]) {
    out[0] = std::tan(-angleLeft); out[1] = std::tan(angleRight); out[2] = std::tan(angleUp); out[3] = std::tan(-angleDown);
}
inline void TangentsToFov(const double t[4], double& angleLeft, double& angleRight, double& angleUp, double& angleDown) {
    angleLeft = -std::atan(t[0]); angleRight = std::atan(t[1]); angleUp = std::atan(t[2]); angleDown = -std::atan(t[3]);
}
// symmetric tangents of the game's own projection (b2: xs = P[0][0], ys = P[1][1])
inline void GameTangents(double xs, double ys, double out[4]) { out[0] = out[1] = 1.0 / xs; out[2] = out[3] = 1.0 / ys; }
// the b2 projection rows 0/1 the eye rewrite writes for tangents (same formula as camtools EyeRewriteB2)
inline void ProjFromTangents(const double t[4], double& a, double& b, double& ys, double& yo) {
    a = 2 / (t[0] + t[1]); b = (t[0] - t[1]) / (t[0] + t[1]); ys = 2 / (t[2] + t[3]); yo = (t[3] - t[2]) / (t[2] + t[3]);
}

// Where the game's picture sits inside the presented back buffer, assuming the host scales the render target to the
// window keeping its aspect and centring it (a GUESS about Azimuth's scaler; exact when both aspects are equal).
struct Rect { double x0, y0, x1, y1; };   // normalised 0..1
inline Rect FitRect(double renderAspect, double bbW, double bbH) {
    double bbA = bbW / bbH;
    if (!(renderAspect > 0) || std::fabs(renderAspect - bbA) <= 0.01 * bbA) return {0, 0, 1, 1};
    if (renderAspect < bbA) { double w = renderAspect / bbA; return {(1 - w) / 2, 0, (1 + w) / 2, 1}; }   // pillarbox
    double h = bbA / renderAspect; return {0, (1 - h) / 2, 1, (1 + h) / 2};                                // letterbox
}

// ---- stereo by depth reprojection (vrhook_st): the game renders ONE view (the head centre); each eye is synthesised
// from that picture + its depth by a pure horizontal shift (the eye = the render camera moved by its offset t along the
// camera's own x axis, same orientation, same projection). A point at view depth z moves in picture uv (0..1 across the
// game picture) by du = k / z with k = -t / (tanL + tanR)   (t in metres, negative for the left eye -> k > 0 -> the
// left eye sees near things further RIGHT, as it must). Exact for every visible surface; disoccluded areas are filled
// with the neighbouring background.
inline double StereoK(double eyeX, const double tan[4]) { double s = tan[0] + tan[1]; return s > 0 ? -eyeX / s : 0; }
// reversed-Z device depth (near -> 1, far -> 0) of a D3D projection with near n / far f: d = A + B / z
inline void ReversedZCoeffs(double n, double f, double& A, double& B) { A = -n / (f - n); B = n * f / (f - n); }
inline double ReversedZDepth(double z, double n, double f) { double A, B; ReversedZCoeffs(n, f, A, B); return A + B / z; }

}   // namespace vrm
