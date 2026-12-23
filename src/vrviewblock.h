// vrviewblock.h - the game's view constant block (b2): strict parser and the per-eye projection rewrite.
// Moved out of camtools.cpp for vrhook_st6 so that vrselftest.exe can test it (no Windows/D3D dependency).
//
// Precision (st6): the block holds floats and world coordinates of several km, so everything computed from the translation
// column is only as good as a float at that size (5600 m: steps of 0.5 mm). The checks of those terms scale with the distance
// from the origin; up to st5 they were fixed at 1 mm and refused many of the main camera's blocks, depending on the direction.
#pragma once
#include <cmath>
#include <cstdint>
#include <cstring>
#include <algorithm>

static const size_t kB2Bytes = 400, kB3Bytes = 960;
struct ViewBlock {
    double V[4][4], VP[4][4], P[4][4];
    double pos[3], right[3], up[3], fwd[3];
    double vpos[3];   // camera position computed from the view matrix itself (what the picture is rendered with)
    double xs, ys, A, B, fov, aspect, nearZ, farZ;
    bool reversed;
};
inline void Mul4(const double a[4][4], const double b[4][4], double r[4][4]) {
    for (int i = 0; i < 4; ++i) for (int j = 0; j < 4; ++j) { double s = 0; for (int k = 0; k < 4; ++k) s += a[i][k] * b[k][j]; r[i][j] = s; }
}
inline bool Near(double a, double b, double tol) { return std::fabs(a - b) <= tol; }

inline bool ParseViewBlock(const float* f, ViewBlock& v, const char** why) {
    *why = "";
    for (int i = 0; i < 4; ++i) for (int j = 0; j < 4; ++j) { v.V[i][j] = f[i * 4 + j]; v.VP[i][j] = f[16 + i * 4 + j]; }
    for (int i = 0; i < 100; ++i) if (!std::isfinite(f[i])) { *why = "non-finite"; return false; }
    if (!(f[12] == 0 && f[13] == 0 && f[14] == 0 && f[15] == 1.0f)) { *why = "view row3 != (0,0,0,1)"; return false; }
    if (f[35] != 1.0f) { *why = "pos.w != 1"; return false; }
    for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) {
        double d = v.V[i][0] * v.V[j][0] + v.V[i][1] * v.V[j][1] + v.V[i][2] * v.V[j][2];
        if (!Near(d, i == j ? 1.0 : 0.0, 2e-3)) { *why = "view not orthonormal"; return false; }
    }
    for (int k = 0; k < 3; ++k) { v.right[k] = v.V[0][k]; v.up[k] = v.V[1][k]; v.fwd[k] = v.V[2][k]; v.pos[k] = f[32 + k]; }
    double det = v.right[0] * (v.up[1] * v.fwd[2] - v.up[2] * v.fwd[1]) - v.right[1] * (v.up[0] * v.fwd[2] - v.up[2] * v.fwd[0]) +
                 v.right[2] * (v.up[0] * v.fwd[1] - v.up[1] * v.fwd[0]);
    if (det < 0.99) { *why = "view det != +1"; return false; }
    // camera from view: c = -R^T t
    double c[3];
    for (int k = 0; k < 3; ++k) c[k] = -(v.V[0][k] * v.V[0][3] + v.V[1][k] * v.V[1][3] + v.V[2][k] * v.V[2][3]);
    for (int k = 0; k < 3; ++k) v.vpos[k] = c[k];
    double mag = std::fabs(c[0]) + std::fabs(c[1]) + std::fabs(c[2]);
    for (int k = 0; k < 3; ++k) if (!Near(c[k], v.pos[k], 0.05 + 2e-6 * mag)) { *why = "view translation != pos(+128)"; return false; }
    for (int k = 0; k < 4; ++k) if (f[80 + k] != f[32 + k] || f[84 + k] != f[32 + k]) { *why = "pos copies (+320/+336) differ"; return false; }
    // P = VP * inv(V), inv(V) = [R^T c; 0 1]
    double inv[4][4] = {};
    for (int i = 0; i < 3; ++i) { for (int j = 0; j < 3; ++j) inv[i][j] = v.V[j][i]; inv[i][3] = c[i]; }
    inv[3][3] = 1;
    Mul4(v.VP, inv, v.P);
    const double(&P)[4][4] = v.P;
    v.xs = P[0][0]; v.ys = P[1][1]; v.A = P[2][2]; v.B = P[2][3];
    double sc = std::max(std::fabs(v.xs), std::fabs(v.ys)), tt = 1e-3 + 1.5e-6 * mag;   // tt: tolerance of terms from the translation column
    if (!(Near(P[3][0], 0, 1e-3) && Near(P[3][1], 0, 1e-3) && Near(P[3][2], 1, 1e-3) && Near(P[3][3], 0, tt))) { *why = "P row3 != (0,0,1,0)"; return false; }
    if (!(Near(P[0][1], 0, 1e-3 * sc) && Near(P[1][0], 0, 1e-3 * sc) && Near(P[0][3], 0, 1e-2 + tt * sc) && Near(P[1][3], 0, 1e-2 + tt * sc) &&
          Near(P[2][0], 0, 1e-3) && Near(P[2][1], 0, 1e-3))) { *why = "P not a perspective matrix"; return false; }
    if (v.xs <= 1e-3 || v.ys <= 1e-3 || std::fabs(v.B) < 1e-9) { *why = "P degenerate"; return false; }
    v.fov = 2 * std::atan(1 / v.ys) * 57.29577951308232; v.aspect = v.ys / v.xs;
    if (v.fov < 5 || v.fov > 170) { *why = "fov out of range"; return false; }
    // camera-relative VP: same rotation/projection columns as VP
    for (int i = 0; i < 4; ++i) for (int j = 0; j < 3; ++j)
        if (!Near(f[64 + i * 4 + j], v.VP[i][j], 1e-4 * std::max(1.0, std::fabs(v.VP[i][j])))) { *why = "camera-relative VP (+256) mismatch"; return false; }
    double A = v.A, B = v.B;
    v.reversed = A < 0.5;
    if (v.reversed) { v.nearZ = std::fabs(1 - A) > 1e-12 ? B / (1 - A) : 0; v.farZ = std::fabs(A) > 1e-9 ? -B / A : INFINITY; }
    else { v.nearZ = std::fabs(A) > 1e-12 ? -B / A : 0; v.farZ = std::fabs(1 - A) > 1e-9 ? B / (1 - A) : INFINITY; }
    return true;
}
// rewrite one strictly-parsed main b2 block for an eye: camera moved by e (camera axes), projection rows 0/1 asymmetric
inline bool EyeRewriteB2(float* f, const ViewBlock& v, const float e[3], const float tan4[4]) {
    double tl = tan4[0], tr = tan4[1], tu = tan4[2], td = tan4[3];
    if (!(tl > 0.05 && tr > 0.05 && tu > 0.05 && td > 0.05 && tl < 10 && tr < 10 && tu < 10 && td < 10)) return false;
    double V[4][4]; memcpy(V, v.V, sizeof(V));
    for (int i = 0; i < 3; ++i) V[i][3] -= e[i];                    // t'_i = t_i - e_i (axes unchanged)
    double P[4][4]; memcpy(P, v.P, sizeof(P));
    double a = 2 / (tl + tr), b = (tl - tr) / (tl + tr), ys = 2 / (tu + td), yo = (td - tu) / (tu + td);
    P[0][0] = a; P[0][1] = 0; P[0][2] = b; P[0][3] = 0;
    P[1][0] = 0; P[1][1] = ys; P[1][2] = yo; P[1][3] = 0;
    P[2][0] = P[2][1] = 0; P[3][0] = P[3][1] = P[3][3] = 0; P[3][2] = 1;   // st6: the exact rows, not the ones recovered from floats
    double VP[4][4], R[4][4], CR[4][4];
    Mul4(P, V, VP);
    memcpy(R, V, sizeof(R)); R[0][3] = R[1][3] = R[2][3] = 0;
    Mul4(P, R, CR);
    double c[3];
    for (int k = 0; k < 3; ++k) c[k] = v.pos[k] + e[0] * v.right[k] + e[1] * v.up[k] + e[2] * v.fwd[k];
    bool floorIsTrunc = true;
    for (int k = 0; k < 3; ++k) if (f[92 + k] != (float)std::trunc(v.pos[k])) floorIsTrunc = false;
    for (int i = 0; i < 4; ++i) { f[i * 4 + 3] = (float)V[i][3]; for (int j = 0; j < 4; ++j) { f[16 + i * 4 + j] = (float)VP[i][j]; f[64 + i * 4 + j] = (float)CR[i][j]; } }
    for (int base : {32, 80, 84}) for (int k = 0; k < 3; ++k) f[base + k] = (float)c[k];
    if (floorIsTrunc) for (int k = 0; k < 3; ++k) f[92 + k] = (float)std::trunc(c[k]);
    return true;
}

// ---- vrhook_st7: other blocks that carry the main camera's projection (frame-20261218-183420-177)
// "light" block: compute b0 of the dispatches right before the main scene (and of the lens flare occlusion): view and projection in row-vector form,
// then either view * projection (flares) or the inverse view (light culling). "inverse" block: PS b1 of 510 main scene draws: the inverse projection
// (diag 1/xs, 1/ys), near, render size. Both must have the projection the picture is drawn with, or lights are looked up in the wrong place of the screen.
struct LightBlock { double xs, ys, fwd[3], pos[3]; bool hasVP; };
inline bool ParseLightBlock(const float* f, LightBlock& b) {   // f: 48 floats
    for (int i = 0; i < 48; ++i) if (!std::isfinite(f[i])) return false;
    if (f[3] != 0 || f[7] != 0 || f[11] != 0 || f[15] != 1.0f || f[27] != 1.0f || f[31] != 0 || !(f[16] > 1e-3f) || !(f[21] > 1e-3f)) return false;
    for (int i : {17, 18, 19, 20, 22, 23, 24, 25, 28, 29}) if (std::fabs(f[i]) > 1e-6f) return false;
    for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) if (!Near((double)f[i * 4] * f[j * 4] + (double)f[i * 4 + 1] * f[j * 4 + 1] + (double)f[i * 4 + 2] * f[j * 4 + 2], i == j, 2e-3)) return false;
    b.xs = f[16]; b.ys = f[21]; b.hasVP = true;
    for (int k = 0; k < 3; ++k) { b.fwd[k] = f[k * 4 + 2]; b.pos[k] = -((double)f[12] * f[k * 4] + (double)f[13] * f[k * 4 + 1] + (double)f[14] * f[k * 4 + 2]); }
    for (int i = 0; i < 3; ++i) if (!Near(f[32 + i * 4], f[i * 4] * b.xs, 1e-4 * (1 + b.xs)) || !Near(f[33 + i * 4], f[i * 4 + 1] * b.ys, 1e-4 * (1 + b.ys))) b.hasVP = false;
    return true;
}
inline void LightRewrite(float* f, const LightBlock& b, double xs, double ys) {   // symmetric projection only
    f[16] = (float)xs; f[21] = (float)ys;
    if (b.hasVP) for (int i = 0; i < 4; ++i) { f[32 + i * 4] = (float)(f[32 + i * 4] * (xs / b.xs)); f[33 + i * 4] = (float)(f[33 + i * 4] * (ys / b.ys)); }
}
struct InvBlock { double tx, ty, w, h; };
inline bool ParseInvBlock(const float* f, InvBlock& b) {   // f: 18 floats
    for (int i : {1, 2, 3, 4, 6, 7, 8, 9, 10, 12}) if (f[i] != 0) return false;   // also -0
    if (!(f[0] > 0.02f && f[0] < 20 && f[5] > 0.02f && f[5] < 20 && f[11] > 0 && f[14] == 1.0f)) return false;
    if (!(f[16] >= 64 && f[16] <= 16384 && f[17] >= 64 && f[17] <= 16384 && f[16] == std::floor(f[16]) && f[17] == std::floor(f[17]))) return false;
    b = {f[0], f[5], f[16], f[17]}; return Near(b.tx / b.ty, b.w / b.h, 0.6 * b.w / b.h);
}
