// vrdepth.h - depth helpers shared by vrhook.dll and vrselftest.exe (no game, no hooks):
//  * DepthGate: is a sampled depth plausible for the main camera? If not, the frame stays MONO (never warp with garbage).
//  * RecordDepthCapture: single-sample or MSAA depth buffer -> R32_FLOAT texture, barriers/resolve/copy only (no
//    pipeline state is touched, so it can be appended to the game's own command list).
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
#include <cstdint>
#include <cstdio>
#include <cmath>
#include <algorithm>

// Limits (vrhook_st3, from the first real stereo run, trace-20261221-180330): looking down inside the car nothing is beyond
// 1.5 m, and in the bonnet view up to 33% of the picture is nearer than 0.15 m (the bonnet right under the camera). Both
// are real depth, so "no far content" is no reason to reject any more and "near" needs most of the picture.
static const double kGateNearZ = 0.15, kGateNearMax = 0.75;   // more than 75% nearer than 0.15 m: not a usable depth
static const double kGatePinV = 0.99, kGatePinMax = 0.20;     // more than 20% within 1 mm of the near plane: inverted depth (FH2 #33 = 1 - depth) or a mask
static const double kGateFarZ = 1.5;                          // statistics only
static const double kGateMidMax = 1000, kGateMidMin = 0.05;   // 0/1 mask: near values, but less than 5% between 0.15 m and 1 km
struct DepthGate {
    uint64_t n = 0, bad = 0, out = 0, nearN = 0, farN = 0, midN = 0, zeroN = 0, pinN = 0;
    double mn = 1e30, mx = -1e30;
    void Add(float v, bool linear, double A, double B) {
        ++n;
        if (!std::isfinite(v)) { ++bad; return; }
        mn = std::min(mn, (double)v); mx = std::max(mx, (double)v);
        if (v == 0) ++zeroN;
        if (v < -1e-4f || (!linear && v > 1.0001f)) { ++out; return; }
        double z = linear ? v : (v - A > 1e-12 ? B / (v - A) : 1e9);
        if (!linear && v > kGatePinV) ++pinN;
        if (z < kGateNearZ) ++nearN; else if (z <= kGateMidMax) ++midN;
        if (z > kGateFarZ) ++farN;
    }
    double Pct(uint64_t c) const { return n ? 100.0 * c / n : 0; }
    // nullptr = plausible, else the reason. *hard: cannot be a depth buffer whatever the view is
    const char* Reject(bool* hard = nullptr) const {
        if (hard) *hard = true;
        if (!n) return "no samples";
        if (bad * 100 > n) return "non-finite values";
        if (out * 100 > n) return "values outside the depth range";
        if (!(mx - mn > 1e-6)) return "constant (cleared, never written)";
        if (hard) *hard = false;
        if (pinN > kGatePinMax * n) return "values piled up at the near plane (inverted depth or a mask)";
        if (nearN > kGateNearMax * n) return "near-everything (too much nearer than 0.15 m)";
        if (midN < kGateMidMin * n && nearN * 100 > n) return "no mid-range content (looks like a 0/1 mask)";
        return nullptr;
    }
};
// Stereo/mono decision over time: the current state is kept unless the samples disagree with it WITHOUT INTERRUPTION for
// kGateHold seconds, so it cannot flap. Only a hard reason closes at once. The first sample decides directly.
static const double kGateHold = 1.0;
struct GateFilter {
    bool open = false, any = false;
    double since = -1;   // start of the current run of samples that disagree with the state (-1: none)
    // returns true if the state changed (or was decided for the first time)
    bool Update(double t, bool good, bool hard) {
        if (!any) { any = true; open = good; since = -1; return true; }
        if (good == open) { since = -1; return false; }
        if (since < 0) since = t;
        if ((open && hard) || t - since >= kGateHold) { open = good; since = -1; return true; }
        return false;
    }
};

bool VrDepthIsR32(DXGI_FORMAT f);                       // depth formats whose depth plane is a 32-bit float
D3D12_RESOURCE_DESC VrDepthResolveDesc(const D3D12_RESOURCE_DESC& src);   // single-sample intermediate for an MSAA source
// src (a depth buffer; subresource 0 is in state `srcState`) -> dst (R32_FLOAT, same size, in COMMON, returned to COMMON).
// MSAA: `resolve` (made from VrDepthResolveDesc, in COMMON, returned to COMMON) receives the MAX of the samples = the
// NEAREST surface in reversed Z. Returns false (nothing recorded) if the list cannot do it.
bool VrRecordDepthCapture(ID3D12GraphicsCommandList* cl, ID3D12Resource* src, D3D12_RESOURCE_STATES srcState, const D3D12_RESOURCE_DESC& sd,
                          ID3D12Resource* resolve, ID3D12Resource* dst);
