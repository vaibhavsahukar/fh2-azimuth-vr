// vrselftest.exe - Phase 9 self-test without a headset and without Azimuth:
//  1. pose maths (vrxr_math.h): OpenXR head pose -> pose-block delta (LH) and back, recentre (yaw-only reference),
//     fov angle <-> tangent conversion, the b2 projection terms, fit rectangle, swapchain format choice.
//  3. stereo (vrhook_st): the depth reprojection shader on a synthetic picture + depth, disparity checked in px.
//  2. the D3D12 copy path (vrcopy.cpp, the same code vrhook uses) on its own device: a synthetic "back buffer"
//     (R10G10B10A2_UNORM, sRGB-encoded grey + a white box, left in COMMON state like a presented buffer) is scaled into a
//     side-by-side two-eye image in RENDER_TARGET state (like an OpenXR swapchain image), read back and checked.
#include "vrxr_math.h"
#include "vrcopy.h"
#include "vrdepth.h"
#include "vrcompose.h"
#include "vrmenu.h"
#include "vrmatch.h"
#include "vrviewblock.h"
#include "vrsteady.h"
#include <map>
#include "vrxr_loader.h"   // XrPickFormat only (no runtime is loaded here)
#include <dxgi1_6.h>
#include <cstdio>
#include <vector>
#include <algorithm>

static int g_fail = 0, g_pass = 0;
static void Check(bool ok, const char* what, double got, double want) {
    printf("  %s %-70s got %.6f want %.6f\n", ok ? "PASS" : "FAIL", what, got, want);
    if (ok) ++g_pass; else ++g_fail;
}
static const double kPi = 3.14159265358979;
static void Log(const char* s) { printf("  [vrcopy] %s\n", s); }

static void MathTests() {
    using namespace vrm;
    printf("== pose maths\n");
    // a head that starts yawed 30 deg LEFT, pitched 10 deg down, rolled 5 deg, at (0.1, 1.6, -0.2) in XR LOCAL
    auto euler = [](double yawLeftDeg, double pitchUpDeg, double rollDeg) {   // XR: yaw about +y, pitch about +x, roll about +z (RH)
        Quat qy = QAxisAngle({0, 1, 0}, yawLeftDeg * kPi / 180), qx = QAxisAngle({1, 0, 0}, pitchUpDeg * kPi / 180), qz = QAxisAngle({0, 0, 1}, rollDeg * kPi / 180);
        return QMul(QMul(qy, qx), qz);
    };
    Pose head0{euler(30, -10, 5), {0.1, 1.6, -0.2}};
    Pose ref = MakeReference(head0);
    Vec3 rf = QRotate(ref.q, {0, 0, -1});
    Check(Near(rf.y, 0, 1e-9), "reference forward is horizontal (pitch/roll not in the reference)", rf.y, 0);
    Check(Near(std::atan2(-rf.x, -rf.z) * 180 / kPi, 30, 1e-6), "reference yaw = head yaw (30 deg left)", std::atan2(-rf.x, -rf.z) * 180 / kPi, 30);
    // delta at the recentre moment: pitch/roll only, no position
    Pose d0 = RelativeTo(ref, head0);
    Check(Near(std::sqrt(VDot(d0.p, d0.p)), 0, 1e-12), "delta position at recentre is 0", std::sqrt(VDot(d0.p, d0.p)), 0);
    // the head turns 15 deg to the RIGHT (from 30 left -> 15 left) with no pitch/roll, and moves 0.1 m to its right
    Pose head1{euler(15, 0, 0), VAdd(head0.p, QRotate(ref.q, {0.1, 0, 0}))};
    Pose d1 = RelativeTo(ref, head1);
    Quat lh = ToLH(d1.q); Vec3 lp = ToLH(d1.p);
    // pose-api: yaw right = +angle about +y (LH). Expected quaternion (0, sin(7.5 deg), 0, cos(7.5 deg))
    Check(Near(lh.y, std::sin(7.5 * kPi / 180), 1e-9) && Near(lh.x, 0, 1e-9) && Near(lh.z, 0, 1e-9), "turn right 15 deg -> LH quat y = +sin(7.5 deg)", lh.y, std::sin(7.5 * kPi / 180));
    Check(Near(lp.x, 0.1, 1e-9) && Near(lp.y, 0, 1e-9) && Near(lp.z, 0, 1e-9), "move 0.1 m right -> LH pos x = +0.1", lp.x, 0.1);
    // look up 10 deg (XR +10 about +x) -> LH: -angle about +x
    Pose head2{QMul(ref.q, euler(0, 10, 0)), ref.p};
    Quat lh2 = ToLH(RelativeTo(ref, head2).q);
    Check(Near(lh2.x, -std::sin(5 * kPi / 180), 1e-9), "look up 10 deg -> LH quat x = -sin(5 deg)", lh2.x, -std::sin(5 * kPi / 180));
    // move forward 0.2 m (XR -z) -> LH +z
    Pose head3{ref.q, VAdd(ref.p, QRotate(ref.q, {0, 0, -0.2}))};
    Vec3 lp3 = ToLH(RelativeTo(ref, head3).p);
    Check(Near(lp3.z, 0.2, 1e-9), "move 0.2 m forward -> LH pos z = +0.2", lp3.z, 0.2);
    // round trip: reference composed with the delta gives the head back (this is the projection-layer pose)
    Pose back = Compose(ref, d1);
    double e = std::fabs(back.p.x - head1.p.x) + std::fabs(back.p.y - head1.p.y) + std::fabs(back.p.z - head1.p.z);
    double dq = std::fabs(std::fabs(QMul(QConj(back.q), head1.q).w) - 1);
    Check(e < 1e-12 && dq < 1e-12, "reference * delta == head (layer pose of the rendered frame)", e + dq, 0);
    // the LH delta applied to camera-local vectors (gamecode QuatToMat convention) turns +z (forward) to the right (+x)
    Vec3 fwd = QRotate(lh, {0, 0, 1});
    Check(Near(fwd.x, std::sin(15 * kPi / 180), 1e-9), "LH delta turns game forward toward +x (right) by 15 deg", fwd.x, std::sin(15 * kPi / 180));
    // fov conversion (Quest-2-like asymmetric left eye) and the b2 projection terms
    double t[4]; FovToTangents(-0.9425, 0.7854, 0.8203, -0.8727, t);
    Check(Near(t[0], std::tan(0.9425), 1e-12) && Near(t[3], std::tan(0.8727), 1e-12), "XrFovf -> positive tangents", t[0], std::tan(0.9425));
    double al, ar, au, ad; TangentsToFov(t, al, ar, au, ad);
    Check(Near(al, -0.9425, 1e-12) && Near(ad, -0.8727, 1e-12) && Near(au, 0.8203, 1e-12), "tangents -> XrFovf round trip", al, -0.9425);
    double a, b, ys, yo; ProjFromTangents(t, a, b, ys, yo);
    // a point on the left frustum edge (x/z = -tanL) must land at x_ndc = -1, right edge at +1
    Check(Near(a * -t[0] + b, -1, 1e-12) && Near(a * t[1] + b, 1, 1e-12), "projection: frustum left/right edges -> ndc -1/+1", a * -t[0] + b, -1);
    Check(Near(ys * t[2] + yo, 1, 1e-12) && Near(ys * -t[3] + yo, -1, 1e-12), "projection: frustum top/bottom edges -> ndc +1/-1", ys * t[2] + yo, 1);
    double g[4]; GameTangents(0.897701, 2.144507, g);
    Check(Near(2 * std::atan(g[2]) * 180 / kPi, 50, 1e-3) && Near(g[0] / g[2], 2.38889, 1e-4), "game b2 (xs 0.8977, ys 2.1445) -> 50 deg vertical, aspect 2.389", 2 * std::atan(g[2]) * 180 / kPi, 50);
    Rect r = FitRect(1.0, 3440, 1440);
    Check(Near(r.x0, (1 - 1440.0 / 3440) / 2, 1e-12) && r.y0 == 0 && r.y1 == 1, "fit: 1:1 picture in 3440x1440 -> centred pillarbox", r.x0, (1 - 1440.0 / 3440) / 2);
    Rect r2 = FitRect(5160.0 / 2160, 3440, 1440);
    Check(r2.x0 == 0 && r2.x1 == 1 && r2.y0 == 0 && r2.y1 == 1, "fit: same aspect -> full back buffer", r2.x1, 1);
    int64_t offer[] = {DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_R10G10B10A2_UNORM};
    const char* why; int64_t pick = XrPickFormat(offer, 4, &why);
    Check(pick == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, "format choice prefers R8G8B8A8_UNORM_SRGB", (double)pick, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
    int64_t offer2[] = {DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R16G16B16A16_FLOAT};
    pick = XrPickFormat(offer2, 2, &why);
    Check(pick == DXGI_FORMAT_R16G16B16A16_FLOAT, "format choice without sRGB -> R16G16B16A16_FLOAT (linear)", (double)pick, DXGI_FORMAT_R16G16B16A16_FLOAT);
}

#define HR(x) do { HRESULT h_ = (x); if (FAILED(h_)) { printf("  FAIL %s -> 0x%08lX\n", #x, h_); ++g_fail; return; } } while (0)
static void CopyTest(ID3D12Device* dev, ID3D12CommandQueue* q, DXGI_FORMAT dstFmt, const char* name, VrCopyRegion rg, double expectX, double expectGrey) {
    printf("== copy path: dst %s, source region u %.3f..%.3f\n", name, rg.u0, rg.u1);
    const UINT SW = 640, SH = 360, EW = 256, EH = 256;
    D3D12_HEAP_PROPERTIES dh = {D3D12_HEAP_TYPE_DEFAULT}, uh = {D3D12_HEAP_TYPE_UPLOAD}, rh = {D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC sd = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, SW, SH, 1, 1, DXGI_FORMAT_R10G10B10A2_UNORM, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    ID3D12Resource* src = nullptr; HR(dev->CreateCommittedResource(&dh, D3D12_HEAP_FLAG_NONE, &sd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&src)));
    D3D12_RESOURCE_DESC dd = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 2 * EW, EH, 1, 1, dstFmt, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    ID3D12Resource* dst = nullptr; HR(dev->CreateCommittedResource(&dh, D3D12_HEAP_FLAG_NONE, &dd, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&dst)));
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT sfp, dfp; UINT64 stot, dtot;
    dev->GetCopyableFootprints(&sd, 0, 1, 0, &sfp, nullptr, nullptr, &stot);
    dev->GetCopyableFootprints(&dd, 0, 1, 0, &dfp, nullptr, nullptr, &dtot);
    D3D12_RESOURCE_DESC bd = {D3D12_RESOURCE_DIMENSION_BUFFER, 0, stot, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    ID3D12Resource* up = nullptr; HR(dev->CreateCommittedResource(&uh, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&up)));
    bd.Width = dtot;
    ID3D12Resource* rb = nullptr; HR(dev->CreateCommittedResource(&rh, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rb)));
    uint8_t* p = nullptr; HR(up->Map(0, nullptr, (void**)&p));
    for (UINT y = 0; y < SH; ++y) for (UINT x = 0; x < SW; ++x) {
        uint32_t v = (x >= 400 && x < 480 && y >= 100 && y < 180) ? 1023 : 512;   // white box, sRGB-encoded 0.5 grey elsewhere
        uint32_t px = v | (v << 10) | (v << 20) | (3u << 30);
        memcpy(p + sfp.Offset + (size_t)y * sfp.Footprint.RowPitch + x * 4, &px, 4);
    }
    up->Unmap(0, nullptr);
    ID3D12CommandAllocator* al; HR(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&al)));
    ID3D12GraphicsCommandList* cl; HR(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al, nullptr, IID_PPV_ARGS(&cl)));
    D3D12_TEXTURE_COPY_LOCATION tdst = {src, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}; tdst.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION tsrc = {up, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}; tsrc.PlacedFootprint = sfp;
    cl->CopyTextureRegion(&tdst, 0, 0, 0, &tsrc, nullptr);
    D3D12_RESOURCE_BARRIER b = {}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition.pResource = src; b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST; b.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;   // like a presented back buffer
    cl->ResourceBarrier(1, &b);
    HR(cl->Close());
    ID3D12CommandList* l1[] = {cl}; q->ExecuteCommandLists(1, l1);
    VrCopier cp;
    if (!cp.Init(dev, dstFmt, Log)) { printf("  FAIL VrCopier::Init\n"); ++g_fail; return; }
    cp.SetTarget(0, dst);
    VrCopyViewport vps[2] = {{0, 0, (float)EW, (float)EH}, {(float)EW, 0, (float)EW, (float)EH}};
    std::string why;
    bool ok = cp.Submit(q, src, D3D12_RESOURCE_STATE_COMMON, 0, vps, 2, rg, true, &why);
    Check(ok, "Submit on the queue (non-blocking)", ok, 1);
    // ring behaviour: three more submits without waiting must either succeed or report 'in flight', never block
    int okN = 0, busy = 0; for (int i = 0; i < 3; ++i) { if (cp.Submit(q, src, D3D12_RESOURCE_STATE_COMMON, 0, vps, 2, rg, true, &why)) ++okN; else ++busy; }
    printf("  ring: 3 back-to-back submits: %d submitted, %d skipped (%s)\n", okN, busy, busy ? why.c_str() : "-");
    bool idle = cp.WaitIdle(5000);
    Check(idle, "our fence completes (GPU work finished)", idle, 1);
    HR(al->Reset()); HR(cl->Reset(al, nullptr));
    b.Transition.pResource = dst; b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET; b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    cl->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION rdst = {rb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}; rdst.PlacedFootprint = dfp;
    D3D12_TEXTURE_COPY_LOCATION rsrc = {dst, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}; rsrc.SubresourceIndex = 0;
    cl->CopyTextureRegion(&rdst, 0, 0, 0, &rsrc, nullptr);
    HR(cl->Close());
    ID3D12Fence* f; HR(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f)));
    q->ExecuteCommandLists(1, l1); q->Signal(f, 1);
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr); f->SetEventOnCompletion(1, ev); WaitForSingleObject(ev, 5000);
    uint8_t* r = nullptr; HR(rb->Map(0, nullptr, (void**)&r));
    for (int eye = 0; eye < 2; ++eye) {
        double sx = 0, sy = 0, n = 0; double grey = r[dfp.Offset + 10 * dfp.Footprint.RowPitch + (eye * EW + 10) * 4];
        for (UINT y = 0; y < EH; ++y) for (UINT x = 0; x < EW; ++x) if (r[dfp.Offset + y * dfp.Footprint.RowPitch + (eye * EW + x) * 4] > 200) { sx += x; sy += y; ++n; }
        char t[128];
        snprintf(t, sizeof(t), "eye %d: white box centroid x (expect %.1f)", eye, expectX);
        Check(n > 0 && Near(sx / n, expectX, 1.0), t, n ? sx / n : -1, expectX);
        snprintf(t, sizeof(t), "eye %d: white box centroid y (140/360*256)", eye);
        Check(n > 0 && Near(sy / n, 140.0 / 360 * 256 - 0.5, 1.0), t, n ? sy / n : -1, 140.0 / 360 * 256 - 0.5);
        snprintf(t, sizeof(t), "eye %d: grey 0.5 sRGB stored correctly for this format", eye);
        Check(Near(grey, expectGrey, 1.5), t, grey, expectGrey);
    }
    rb->Unmap(0, nullptr);
    cp.Shutdown(2000);
    CloseHandle(ev); f->Release(); cl->Release(); al->Release(); rb->Release(); up->Release(); dst->Release(); src->Release();
}

// ---- stereo by depth reprojection (vrhook_st): synthetic picture + depth, both eyes, numerical disparity
// Source 640x360 grey (sRGB 0.5) with a white bar at x 300..339 (z = 1 m) and a white bar at x 480..499 (z = 4 m), the
// rest at z = 50 m. Eye images 640x360 each (same scale as the source). Game projection: 50 deg vertical at 16:9 ->
// tanL = tanR = 1/xs. Each eye = the render camera moved by -/+ 32 mm: expected shift k/z * 640 px.
static void StereoTest(ID3D12Device* dev, ID3D12CommandQueue* q, bool linearDepth) {
    using namespace vrm;
    printf("== stereo reprojection (depth %s)\n", linearDepth ? "LINEAR view z" : "reversed-Z device depth, near 0.1 far 50000");
    const UINT SW = 640, SH = 360, EW = 640, EH = 360;
    D3D12_HEAP_PROPERTIES dh = {D3D12_HEAP_TYPE_DEFAULT}, uh = {D3D12_HEAP_TYPE_UPLOAD}, rh = {D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC sd = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, SW, SH, 1, 1, DXGI_FORMAT_R10G10B10A2_UNORM, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    D3D12_RESOURCE_DESC zd = sd; zd.Format = DXGI_FORMAT_R32_FLOAT; zd.Flags = D3D12_RESOURCE_FLAG_NONE;
    D3D12_RESOURCE_DESC dd = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 3 * EW, EH, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    ID3D12Resource *src = nullptr, *dep = nullptr, *dst = nullptr, *up = nullptr, *rb = nullptr;
    HR(dev->CreateCommittedResource(&dh, D3D12_HEAP_FLAG_NONE, &sd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&src)));
    HR(dev->CreateCommittedResource(&dh, D3D12_HEAP_FLAG_NONE, &zd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&dep)));
    HR(dev->CreateCommittedResource(&dh, D3D12_HEAP_FLAG_NONE, &dd, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&dst)));
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT sfp, zfp, dfp; UINT64 stot, ztot, dtot;
    dev->GetCopyableFootprints(&sd, 0, 1, 0, &sfp, nullptr, nullptr, &stot);
    dev->GetCopyableFootprints(&zd, 0, 1, 0, &zfp, nullptr, nullptr, &ztot);
    dev->GetCopyableFootprints(&dd, 0, 1, 0, &dfp, nullptr, nullptr, &dtot);
    zfp.Offset = (stot + 511) & ~511ull;
    D3D12_RESOURCE_DESC bd = {D3D12_RESOURCE_DIMENSION_BUFFER, 0, zfp.Offset + ztot, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    HR(dev->CreateCommittedResource(&uh, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&up)));
    bd.Width = dtot;
    HR(dev->CreateCommittedResource(&rh, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rb)));
    const double n = 0.1, f = 50000;
    auto zOf = [](UINT x) { return (x >= 300 && x < 340) ? 1.0 : (x >= 480 && x < 500) ? 4.0 : 50.0; };
    uint8_t* p = nullptr; HR(up->Map(0, nullptr, (void**)&p));
    for (UINT y = 0; y < SH; ++y) for (UINT x = 0; x < SW; ++x) {
        bool bar = zOf(x) < 10;
        uint32_t v = bar ? 1023 : 512;
        uint32_t px = v | (v << 10) | (v << 20) | (3u << 30);
        memcpy(p + sfp.Offset + (size_t)y * sfp.Footprint.RowPitch + x * 4, &px, 4);
        float d = linearDepth ? (float)zOf(x) : (float)ReversedZDepth(zOf(x), n, f);
        memcpy(p + zfp.Offset + (size_t)y * zfp.Footprint.RowPitch + x * 4, &d, 4);
    }
    up->Unmap(0, nullptr);
    ID3D12CommandAllocator* al; HR(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&al)));
    ID3D12GraphicsCommandList* cl; HR(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al, nullptr, IID_PPV_ARGS(&cl)));
    D3D12_TEXTURE_COPY_LOCATION t1 = {src, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, s1 = {up, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}; s1.PlacedFootprint = sfp;
    cl->CopyTextureRegion(&t1, 0, 0, 0, &s1, nullptr);
    D3D12_TEXTURE_COPY_LOCATION t2 = {dep, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, s2 = {up, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}; s2.PlacedFootprint = zfp;
    cl->CopyTextureRegion(&t2, 0, 0, 0, &s2, nullptr);
    D3D12_RESOURCE_BARRIER b[2] = {};
    for (int i = 0; i < 2; ++i) { b[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b[i].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES; b[i].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST; b[i].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON; }
    b[0].Transition.pResource = src; b[1].Transition.pResource = dep;
    cl->ResourceBarrier(2, b);
    HR(cl->Close());
    ID3D12CommandList* l1[] = {cl}; q->ExecuteCommandLists(1, l1);
    VrCopier cp;
    if (!cp.Init(dev, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, Log)) { printf("  FAIL VrCopier::Init\n"); ++g_fail; return; }
    cp.SetTarget(0, dst);
    // viewports: [0] left eye, [1] right eye, [2] mono (k = 0)
    VrCopyViewport vps[3] = {{0, 0, (float)EW, (float)EH}, {(float)EW, 0, (float)EW, (float)EH}, {(float)(2 * EW), 0, (float)EW, (float)EH}};
    double ys = 1 / std::tan(25 * kPi / 180), xs = ys / (16.0 / 9.0), tan[4]; GameTangents(xs, ys, tan);
    VrStereoSrc st; st.depth = dep; st.depthState = D3D12_RESOURCE_STATE_COMMON; st.linear = linearDepth; st.zmin = 0.25f; st.steps = 48;
    double A, B; ReversedZCoeffs(n, f, A, B); st.A = (float)A; st.B = (float)B;
    st.k[0] = (float)StereoK(-0.032, tan); st.k[1] = (float)StereoK(0.032, tan); st.k[2] = 0;
    std::string why;
    double gmin = 1e9;
    for (int rep = 0; rep < 10; ++rep) {   // repeated: the GPU time is the minimum (another app may share the GPU)
        bool ok = cp.Submit(q, src, D3D12_RESOURCE_STATE_COMMON, 0, vps, 3, {0, 0, 1, 1}, true, &why, &st);
        if (rep == 0) Check(ok, "stereo Submit", ok, 1);
        cp.WaitIdle(5000);
        double g = cp.GpuMsAvg(true); if (g >= 0) gmin = std::min(gmin, g);
    }
    Check(cp.Idle(), "stereo copy finished on the GPU", 1, 1);
    double gmono = 1e9;
    for (int rep = 0; rep < 10; ++rep) { cp.Submit(q, src, D3D12_RESOURCE_STATE_COMMON, 0, vps, 3, {0, 0, 1, 1}, true, &why, nullptr); cp.WaitIdle(5000); double g = cp.GpuMsAvg(true); if (g >= 0) gmono = std::min(gmono, g); }
    printf("  same copy MONO (no reprojection): min %.3f ms of 10 -> the reprojection adds %.3f ms here\n", gmono, gmin - gmono);
    cp.Submit(q, src, D3D12_RESOURCE_STATE_COMMON, 0, vps, 3, {0, 0, 1, 1}, true, &why, &st); cp.WaitIdle(5000); cp.GpuMsAvg(true);   // the image checked below is the stereo one
    printf("  GPU time of one stereo copy (3 viewports 640x360 = 0.69 Mpx, 48 steps): min %.3f ms of 10 (timestamps; shared GPU)\n", gmin);
    HR(al->Reset()); HR(cl->Reset(al, nullptr));
    b[0].Transition.pResource = dst; b[0].Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET; b[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    cl->ResourceBarrier(1, b);
    D3D12_TEXTURE_COPY_LOCATION rdst = {rb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}; rdst.PlacedFootprint = dfp;
    D3D12_TEXTURE_COPY_LOCATION rsrc = {dst, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    cl->CopyTextureRegion(&rdst, 0, 0, 0, &rsrc, nullptr);
    HR(cl->Close());
    ID3D12Fence* fe; HR(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fe)));
    q->ExecuteCommandLists(1, l1); q->Signal(fe, 1);
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr); fe->SetEventOnCompletion(1, ev); WaitForSingleObject(ev, 5000);
    uint8_t* r = nullptr; HR(rb->Map(0, nullptr, (void**)&r));
    auto px = [&](int vp, UINT x, UINT y) { return r[dfp.Offset + y * dfp.Footprint.RowPitch + (vp * EW + x) * 4]; };
    // centroid of white pixels in an x window of viewport vp, rows 100..259
    // (weights = linear-light excess over the grey background, so partially covered edge pixels count fractionally)
    auto lin = [](double v) { v /= 255; return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4); };
    auto centroid = [&](int vp, UINT x0, UINT x1, double* width) {
        double sx = 0, cnt = 0, g = lin(128);
        for (UINT y = 100; y < 260; ++y) for (UINT x = x0; x < x1; ++x) { double w = (lin(px(vp, x, y)) - g) / (1 - g); if (w > 0.02) { sx += x * w; cnt += w; } }
        if (width) *width = cnt / 160; return cnt ? sx / cnt : -1.0; };
    char* dumpEnv = nullptr; size_t dumpLen = 0; _dupenv_s(&dumpEnv, &dumpLen, "VRST_DUMP");
    if (dumpEnv) free(dumpEnv);
    if (dumpLen) for (int vp = 0; vp < 3; ++vp) { printf("  row180 vp%d:", vp); for (UINT x = 295; x < 360; ++x) printf(" %u", px(vp, x, 180)); printf("\n"); }
    double w0, wl, wr;
    double c0 = centroid(2, 250, 400, &w0), cl1 = centroid(0, 250, 400, &wl), cr1 = centroid(1, 250, 400, &wr);
    double c4 = centroid(2, 440, 560, nullptr), cl4 = centroid(0, 440, 560, nullptr), cr4 = centroid(1, 440, 560, nullptr);
    double e1 = st.k[0] / 1.0 * EW, e4 = st.k[0] / 4.0 * EW;
    printf("  mono bar centroids: 1 m %.2f, 4 m %.2f; expected eye shifts: 1 m %+.2f px, 4 m %+.2f px (left eye; right eye opposite)\n", c0, c4, e1, e4);
    Check(Near(c0, 319.5, 0.6), "mono (k = 0) viewport: 1 m bar unmoved", c0, 319.5);
    Check(Near(cl1 - c0, e1, 0.6), "LEFT eye: 1 m bar shift = k/z * width", cl1 - c0, e1);
    Check(Near(cr1 - c0, -e1, 0.6), "RIGHT eye: 1 m bar shift = -k/z * width", cr1 - c0, -e1);
    Check(Near(cl4 - c4, e4, 0.6), "LEFT eye: 4 m bar shift", cl4 - c4, e4);
    Check(Near(cr4 - c4, -e4, 0.6), "RIGHT eye: 4 m bar shift", cr4 - c4, -e4);
    Check(Near((cl1 - cr1) - (cl4 - cr4), 2 * (e1 - e4), 0.8), "binocular disparity difference 1 m vs 4 m bar", (cl1 - cr1) - (cl4 - cr4), 2 * (e1 - e4));
    Check(Near(wl, 40, 1.5) && Near(wr, 40, 1.5), "bar width preserved in both eyes (40 px)", (wl + wr) / 2, 40);
    // disocclusion: left eye reveals background at x 300 .. 300 + shift: must be background grey, not the bar
    UINT hx = 300 + (UINT)(e1 / 2);
    Check(px(0, hx, 180) < 200 && px(0, hx, 180) > 60, "LEFT eye disoccluded strip (behind the 1 m bar) filled with background", px(0, hx, 180), 128);
    UINT hr = 339 - (UINT)(e1 / 2);
    Check(px(1, hr, 180) < 200 && px(1, hr, 180) > 60, "RIGHT eye disoccluded strip filled with background", px(1, hr, 180), 128);
    // far background (50 m) shift is k/50*640 = 0.25 px: a grey pixel far from the bars stays grey
    Check(Near(px(0, 100, 180), 128, 2) && Near(px(1, 100, 180), 128, 2), "background colour unchanged in both eyes", px(0, 100, 180), 128);
    rb->Unmap(0, nullptr);
    cp.Shutdown(2000);
    CloseHandle(ev); fe->Release(); cl->Release(); al->Release(); rb->Release(); up->Release(); dst->Release(); dep->Release(); src->Release();
}

// ---- vrhook_st2: capture of an MSAA / single-sample depth buffer (the code that runs in the game's list) + plausibility gate
static void DepthCaptureTest(ID3D12Device* dev, ID3D12CommandQueue* q, DXGI_FORMAT fmt, DXGI_FORMAT dsv, UINT samples, const char* name) {
    printf("== depth capture: %s x%u -> R32_FLOAT\n", name, samples);
    const UINT W = 640, H = 360;
    D3D12_HEAP_PROPERTIES dh = {D3D12_HEAP_TYPE_DEFAULT}, rh = {D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC sd = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, W, H, 1, 1, fmt, {samples, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL};
    D3D12_CLEAR_VALUE cv = {}; cv.Format = dsv;
    ID3D12Resource *src, *rs = nullptr, *dst, *rb;
    HR(dev->CreateCommittedResource(&dh, D3D12_HEAP_FLAG_NONE, &sd, D3D12_RESOURCE_STATE_DEPTH_WRITE, &cv, IID_PPV_ARGS(&src)));
    D3D12_RESOURCE_DESC rd = VrDepthResolveDesc(sd);
    if (samples > 1) HR(dev->CreateCommittedResource(&dh, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&rs)));
    D3D12_RESOURCE_DESC td = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, W, H, 1, 1, DXGI_FORMAT_R32_FLOAT, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE};
    HR(dev->CreateCommittedResource(&dh, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&dst)));
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp; UINT64 tot; dev->GetCopyableFootprints(&td, 0, 1, 0, &fp, nullptr, nullptr, &tot);
    D3D12_RESOURCE_DESC bd = {D3D12_RESOURCE_DIMENSION_BUFFER, 0, tot, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    HR(dev->CreateCommittedResource(&rh, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rb)));
    D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1}; ID3D12DescriptorHeap* heap; HR(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)));
    D3D12_DEPTH_STENCIL_VIEW_DESC vd = {}; vd.Format = dsv; vd.ViewDimension = samples > 1 ? D3D12_DSV_DIMENSION_TEXTURE2DMS : D3D12_DSV_DIMENSION_TEXTURE2D;
    D3D12_CPU_DESCRIPTOR_HANDLE h = heap->GetCPUDescriptorHandleForHeapStart(); dev->CreateDepthStencilView(src, &vd, h);
    ID3D12CommandAllocator* al; HR(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&al)));
    ID3D12GraphicsCommandList* cl; HR(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al, nullptr, IID_PPV_ARGS(&cl)));
    // scene: sky 0, road (20 m) in the middle, dashboard (0.8 m) below
    cl->ClearDepthStencilView(h, D3D12_CLEAR_FLAG_DEPTH, 0, 0, 0, nullptr);
    D3D12_RECT r1 = {0, 160, (LONG)W, 260}, r2 = {0, 260, (LONG)W, (LONG)H};
    cl->ClearDepthStencilView(h, D3D12_CLEAR_FLAG_DEPTH, 0.1f / 20, 0, 1, &r1); cl->ClearDepthStencilView(h, D3D12_CLEAR_FLAG_DEPTH, 0.1f / 0.8f, 0, 1, &r2);
    D3D12_RESOURCE_BARRIER b = {}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition.pResource = src; b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    const D3D12_RESOURCE_STATES S = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_DEPTH_READ;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_DEPTH_WRITE; b.Transition.StateAfter = S; cl->ResourceBarrier(1, &b);
    bool rec = VrRecordDepthCapture(cl, src, S, sd, rs, dst);
    Check(rec, "capture recorded", rec, 1);
    b.Transition.StateBefore = S; b.Transition.StateAfter = D3D12_RESOURCE_STATE_DEPTH_WRITE; cl->ResourceBarrier(1, &b);   // the game goes on: must still be in S
    b.Transition.pResource = dst; b.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON; b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE; cl->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION td1 = {rb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}, ts = {dst, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}; td1.PlacedFootprint = fp; ts.SubresourceIndex = 0;
    cl->CopyTextureRegion(&td1, 0, 0, 0, &ts, nullptr);
    HRESULT hc = cl->Close(); Check(SUCCEEDED(hc), "list closes without error", (double)(unsigned)hc, 0);
    if (FAILED(hc)) return;
    ID3D12CommandList* l[] = {cl}; q->ExecuteCommandLists(1, l);
    ID3D12Fence* fe; HR(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fe))); q->Signal(fe, 1);
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr); fe->SetEventOnCompletion(1, ev); WaitForSingleObject(ev, 5000);
    Check(SUCCEEDED(dev->GetDeviceRemovedReason()), "device alive", 0, 0);
    uint8_t* m; HR(rb->Map(0, nullptr, (void**)&m));
    auto at = [&](UINT x, UINT y) { float v; memcpy(&v, m + fp.Offset + (size_t)y * fp.Footprint.RowPitch + x * 4, 4); return v; };
    Check(at(320, 80) == 0, "sky 0", at(320, 80), 0); Check(Near(at(5, 200), 0.005, 1e-6), "road 20 m = 0.005", at(5, 200), 0.005); Check(Near(at(630, 350), 0.125, 1e-6), "dash 0.8 m = 0.125", at(630, 350), 0.125);
    double A, B; vrm::ReversedZCoeffs(0.1, 50000, A, B);
    DepthGate g; for (UINT y = 0; y < H; y += 4) for (UINT x = 0; x < W; x += 4) g.Add(at(x, y), false, A, B);
    Check(!g.Reject(), g.Reject() ? g.Reject() : "gate accepts this scene", 0, 0);
    rb->Unmap(0, nullptr); CloseHandle(ev);
    fe->Release(); cl->Release(); al->Release(); heap->Release(); rb->Release(); dst->Release(); if (rs) rs->Release(); src->Release();
}
static void GateTests() {
    printf("== depth plausibility gate\n");
    double A, B; vrm::ReversedZCoeffs(0.1, 50000, A, B);
    auto run = [&](const char* name, bool accept, auto f) {
        DepthGate g; for (int i = 0; i < 10000; ++i) g.Add((float)f(i / 10000.0, i), false, A, B);
        const char* r = g.Reject(); char t[200]; snprintf(t, sizeof(t), "%s -> %s", name, r ? r : "plausible"); Check((r == nullptr) == accept, t, r == nullptr, accept);
    };
    // percentiles (0,1,10,25,50,75,90,99,100%) of the real textures, depthdump-20261221-180717
    auto pct = [](const double* v, double u) { static const double q[9] = {0, .01, .1, .25, .5, .75, .9, .99, 1}; int k = 0; while (k < 7 && u > q[k + 1]) ++k; return v[k] + (v[k + 1] - v[k]) * (u - q[k]) / (q[k + 1] - q[k]); };
    static const double r33[9] = {.651394, .701956, .760452, .80701, .864969, .994829, .997503, .999292, 1}, r30[9] = {0, .000711615, .00250215, .00517618, .135281, .19323, .239587, .298064, .348606};
    run("REAL #33 (= 1 - depth)", false, [&](double u, int) { return pct(r33, u); });
    run("REAL #30 (main depth, cockpit)", true, [&](double u, int) { return pct(r30, u); });
    run("first run's decoy probe 0.758..0.996", false, [](double u, int) { return 0.758 + 0.238 * u; });
    // real views that vrhook_st2 rejected (trace-20261221-180330)
    auto interior = [](double u, int) { return 0.1 / (0.25 + 1.24 * u); };                                       // +408.8 s: 0.25..1.49 m, nothing beyond
    auto bonnet = [](double u, int) { return u < 0.33 ? 0.1 / (0.1002 + 0.15 * u) : u < 0.7 ? 0.1 / (0.15 + u) : 0.1 / (4 + 100 * (u - 0.7)); };   // +394.6 s: 33% nearer than 0.15 m
    run("interior only, nothing beyond 1.5 m", true, interior);
    run("bonnet view, 33% nearer than 0.15 m", true, bonnet);
    run("bonnet view INVERTED (1 - depth)", false, [&](double u, int i) { return 1 - bonnet(u, i); });
    run("interior only INVERTED (1 - depth)", false, [&](double u, int i) { return 1 - interior(u, i); });
    run("open sky with 3% scenery", true, [](double u, int) { return u < 0.03 ? 0.1 / 20 : 0.0; });
    run("0/1 shadow mask, 20% ones", false, [](double, int i) { return i % 5 == 0 ? 1.0 : 0.0; });
    run("cleared texture", false, [](double, int) { return 0.0; });
    run("cockpit: 55% dash 0.4-1.5 m, 25% road 5-200 m, 20% sky", true, [](double u, int) { return u < 0.55 ? 0.1 / (0.4 + 2 * u) : u < 0.8 ? 0.1 / (5 + 780 * (u - 0.55)) : 0.0; });
    run("cockpit looking down: 97% 0.3-1.2 m, 3% window", true, [](double u, int) { return u < 0.97 ? 0.1 / (0.3 + 0.9 * u) : 0.1 / 30; });
    run("NaN texture", false, [](double, int) { return std::nan(""); });
    // over time: samples every 1/35 s
    struct R { int sw; bool open; double closedAt; };
    auto seq = [&](double secs, auto sample) {   // sample(t, hard) -> good
        GateFilter f; R r = {0, false, -1}; f.Update(0, true, false);
        for (double t = 1 / 35.0; t < secs; t += 1 / 35.0) { bool hard = false; bool good = sample(t, hard); if (f.Update(t, good, hard)) { ++r.sw; if (!f.open && r.closedAt < 0) r.closedAt = t; } }
        r.open = f.open; return r;
    };
    auto judge = [&](double nearFrac, double farFrac, bool& hard) {   // a picture with these fractions, the rest 0.3..1.4 m
        DepthGate g; for (int i = 0; i < 2000; ++i) { double u = i / 2000.0; g.Add((float)(u < nearFrac ? 0.1 / (0.11 + 0.03 * u) : u > 1 - farFrac ? 0.1 / 30 : 0.1 / (0.3 + 1.1 * u)), false, A, B); }
        return g.Reject(&hard) == nullptr;
    };
    R r = seq(20, [&](double t, bool& h) { return judge(0, ((int)(t * 10) & 1) ? 0.009 : 0.018, h); });
    Check(r.sw == 0 && r.open, "far content hovering 0.9/1.8% every 100 ms: stays stereo, 0 switches", r.sw, 0);
    r = seq(20, [&](double t, bool& h) { return judge(((int)(t * 10) & 1) ? 0.74 : 0.77, 0.05, h); });
    Check(r.sw == 0 && r.open, "near content hovering around its own limit: 0 switches", r.sw, 0);
    r = seq(20, [&](double t, bool& h) { return judge(t > 5 ? 0.95 : 0, 0.05, h); });
    Check(r.sw == 1 && !r.open && r.closedAt < 6.1, "lasting near-everything from 5 s on: mono within 1.1 s, once", r.closedAt, 6);
    r = seq(20, [&](double t, bool& h) { h = t > 5 && t < 8; return !h; });
    Check(r.sw == 2 && r.open && r.closedAt < 5.05, "hard reason (constant) 5..8 s: mono at once, stereo again after 1 s", r.closedAt, 5);
    r = seq(20, [&](double t, bool& h) { h = ((int)(t * 10) & 1) != 0; return !h; });
    Check(r.sw == 1 && !r.open, "constant/plausible alternating every 100 ms: one switch, stays mono", r.sw, 1);
}

// ---- vrhook_st4: the submitted layer (vrlayer.h, vrcompose.hlsl)
static const double kTanQ2[2][4] = {{1.28, 1.0, 1.11, 1.19}, {1.0, 1.28, 1.11, 1.19}}, kTanPic[4] = {0.829, 0.829, 0.4663, 0.4663};
static void LayerMath() {
    using namespace vrm;
    printf("== submitted layer: a world point must appear in each eye in its true direction\n");
    Pose head = {QMul(QAxisAngle({0, 1, 0}, 0.4), QAxisAngle({1, 0, 0}, -0.1)), {0.1, 1.6, -0.2}};
    double cant = 3 * kPi / 180;   // deliberately canted views: the orientation of xrLocateViews must be honoured
    Pose vr[2] = {{QAxisAngle({0, 1, 0}, cant), {-0.0316, 0, 0}}, {QAxisAngle({0, 1, 0}, -cant), {0.0316, 0, 0}}};
    double ex[2] = {-0.0316, 0.0316};
    for (int mode : {LM_NATIVE, LM_PROJ, LM_QUAD2, LM_QUAD}) for (int stereo = 0; stereo < 2; ++stereo) {
        LayerCfg c; c.mode = mode; c.window = 0;
        double worst = 0, worstLR = 0, wantV = 0;
        for (double z : {0.8, 3.0, 1e6}) for (double tx : {-0.4, 0.0, 0.3}) for (double ty : {-0.3, 0.2}) {
            Vec3 X = {tx * z, ty * z, -z}, seen[2], dirHead[2];
            for (int e = 0; e < 2; ++e) {
                EyePlan p = PlanEye(c, e, head, kTanPic, stereo != 0, ex, vr, kTanQ2);
                double cam = stereo ? (mode == LM_QUAD ? ex[0] : ex[e]) : 0;    // which camera made the picture (quad shows the left one to both)
                double u, v; PlanProject(p, (X.x - cam) / z, X.y / z, u, v);
                double bx, by; bool in = PlanSample(p, u, v, bx, by);
                if (!in || std::fabs(bx - (X.x - cam) / z) > 1e-9 || std::fabs(by - X.y / z) > 1e-9) worst = 99;
                Vec3 eye = VAdd(head.p, QRotate(head.q, vr[e].p)), d;
                if (mode == LM_QUAD || mode == LM_QUAD2) d = VSub(VAdd(p.pose.p, QRotate(p.pose.q, {(u - 0.5) * p.quadW, (0.5 - v) * p.quadH, 0})), mode == LM_QUAD ? eye : eye);
                else d = QRotate(p.pose.q, {-p.out[0] + u * (p.out[0] + p.out[1]), p.out[2] - v * (p.out[2] + p.out[3]), -1});
                double n = std::sqrt(VDot(d, d)); d = {d.x / n, d.y / n, d.z / n}; seen[e] = d;
                Vec3 t = VSub(VAdd(head.p, QRotate(head.q, X)), eye); n = std::sqrt(VDot(t, t)); t = {t.x / n, t.y / n, t.z / n};
                dirHead[e] = QRotate(QConj(head.q), d);
                if (stereo && mode != LM_QUAD) { Vec3 q = VSub(d, t); worst = std::max(worst, std::sqrt(VDot(q, q)) * 57.29578); }
            }
            // vertical disparity and vergence: what decides whether two pictures can be fused at all
            worstLR = std::max(worstLR, std::fabs(dirHead[0].y / dirHead[0].z - dirHead[1].y / dirHead[1].z) * 57.29578);
            double verg = (dirHead[0].x / -dirHead[0].z - dirHead[1].x / -dirHead[1].z), want = mode == LM_QUAD || (mode == LM_QUAD2 && !stereo) ? 0.0632 / c.quadDist : stereo ? 0.0632 / z : 0;   // one flat picture: at the quad
            wantV = std::max(wantV, std::fabs(verg - want) * 57.29578);
        }
        char n[160]; snprintf(n, sizeof(n), "layer=%s %s: direction error (deg)", LayerName(mode), stereo ? "stereo" : "mono"); Check(worst < 1e-4, n, worst, 0);
        snprintf(n, sizeof(n), "layer=%s %s: vertical disparity (deg)", LayerName(mode), stereo ? "stereo" : "mono"); Check(worstLR < 1e-4, n, worstLR, 0);
        snprintf(n, sizeof(n), "layer=%s %s: convergence error (deg)", LayerName(mode), stereo ? "stereo" : "mono"); Check(wantV < 1e-4, n, wantV, 0);
    }
    {   // wide mode: one frustum around both eyes fills both eyes to 100 %, also with canted views; the st4 average did not
        LayerCfg c; c.window = 0; Pose flat[2] = {{{0, 0, 0, 1}, vr[0].p}, {{0, 0, 0, 1}, vr[1].p}};
        for (int cv = 0; cv < 2; ++cv) {
            const Pose* w = cv ? vr : flat; double t[4], avg[4]; WideFrustum(w, kTanQ2, t);
            for (int k = 0; k < 4; ++k) avg[k] = 0.5 * (kTanQ2[0][k] + kTanQ2[1][k]);
            for (int e = 0; e < 2; ++e) for (int st = 0; st < 2; ++st) { char n[120]; snprintf(n, sizeof(n), "wide %s, %s, %s eye: picture covers the eye image (%%)", cv ? "canted 3 deg" : "Quest 2", st ? "stereo" : "mono", e ? "right" : "left");
                double g = 100 * PlanCoverage(PlanEye(c, e, head, t, st != 0, ex, w, kTanQ2)); Check(g == 100, n, g, 100); }
            double o = 100 * PlanCoverage(PlanEye(c, 0, head, avg, false, ex, w, kTanQ2)); Check(o < 97, "  (for comparison: averaged tangents of st4 leave a border, %)", o, 94);
            if (!cv) Check(Near(t[0], 1.28 * 1.002, 1e-6) && Near(t[1], 1.28 * 1.002, 1e-6) && Near(t[2], 1.11 * 1.002, 1e-6) && Near(t[3], 1.19 * 1.002, 1e-6), "wide frustum = per side the larger of both eyes", t[0], 1.28 * 1.002);
        }
    }
    {   // floating window: both picture borders have the disparity of a frame at 0.6 m
        LayerCfg c; c.window = 0.6; EyePlan l = PlanEye(c, 0, head, kTanPic, true, ex, vr, kTanQ2), rr = PlanEye(c, 1, head, kTanPic, true, ex, vr, kTanQ2);
        Check(Near(l.clip[0] - rr.clip[0], 0.0632 / 0.6, 1e-9) && Near(l.clip[1] - rr.clip[1], 0.0632 / 0.6, 1e-9), "window=0.6: left and right picture border both at 0.6 m (tangent disparity)", l.clip[0] - rr.clip[0], 0.0632 / 0.6);
        c.monoDist = 2; c.mode = LM_NATIVE; l = PlanEye(c, 0, head, kTanPic, false, ex, vr, kTanQ2); rr = PlanEye(c, 1, head, kTanPic, false, ex, vr, kTanQ2);
        Check(Near(rr.shift - l.shift, 0.0632 / 2, 1e-9), "monodist=2: mono picture placed at 2 m", rr.shift - l.shift, 0.0632 / 2);
    }
}
static void ComposeTest(ID3D12Device* dev, ID3D12CommandQueue* q, int mode, bool pattern, bool swap) {
    using namespace vrm;
    printf("== compositor pass: layer=%s%s%s\n", LayerName(mode), pattern ? ", test pattern" : ", picture", swap ? ", swapeyes" : "");
    const UINT E = 800;
    VrComposer c; if (!c.Init(dev, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, Log)) { Check(false, "composer init", 0, 1); return; }
    D3D12_HEAP_PROPERTIES dh = {D3D12_HEAP_TYPE_DEFAULT}, rh = {D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC td = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 2 * E, E, 1, 1, DXGI_FORMAT_R8G8B8A8_TYPELESS, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    ID3D12Resource *img = nullptr, *slot = nullptr, *rb = nullptr; ID3D12CommandAllocator* al = nullptr; ID3D12GraphicsCommandList* cl = nullptr; ID3D12Fence* fe = nullptr; ID3D12DescriptorHeap* rt = nullptr;
    dev->CreateCommittedResource(&dh, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&img));
    dev->CreateCommittedResource(&dh, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&slot));
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp; UINT64 tot; dev->GetCopyableFootprints(&td, 0, 1, 0, &fp, nullptr, nullptr, &tot);
    D3D12_RESOURCE_DESC bd = {D3D12_RESOURCE_DIMENSION_BUFFER, 0, tot, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    dev->CreateCommittedResource(&rh, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rb));
    dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&al)); dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al, nullptr, IID_PPV_ARGS(&cl)); dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fe));
    D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0}; dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rt));
    D3D12_RENDER_TARGET_VIEW_DESC rv = {}; rv.Format = DXGI_FORMAT_R8G8B8A8_UNORM; rv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D; auto rh0 = rt->GetCPUDescriptorHandleForHeapStart(); dev->CreateRenderTargetView(slot, &rv, rh0);
    c.SetTarget(0, img);
    // slot: left half red-ish with a white box, right half green-ish with a white box, box centre at picture tangents (0.2, 0.1)
    const float cr[4] = {0.5f, 0, 0, 1}, cg[4] = {0, 0.5f, 0, 1}, wh[4] = {1, 1, 1, 1};
    for (LONG e = 0; e < 2; ++e) {
        D3D12_RECT half = {e * (LONG)E, 0, (e + 1) * (LONG)E, (LONG)E}; cl->ClearRenderTargetView(rh0, e ? cg : cr, 1, &half);
        LONG x = (LONG)((0.2 + 0.829) / 1.658 * E), y = (LONG)((0.4663 - 0.1) / 0.9326 * E); D3D12_RECT bx = {e * (LONG)E + x - 8, y - 8, e * (LONG)E + x + 8, y + 8}; cl->ClearRenderTargetView(rh0, wh, 1, &bx);
    }
    D3D12_RESOURCE_BARRIER b = {}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition = {slot, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE}; cl->ResourceBarrier(1, &b);
    LayerCfg lc; lc.mode = mode; lc.pattern = pattern; lc.swapEyes = swap; lc.window = 0;
    Pose head = {{0, 0, 0, 1}, {0, 1.6, 0}}, vr[2] = {{{0, 0, 0, 1}, {-0.0316, 0, 0}}, {{0, 0, 0, 1}, {0.0316, 0, 0}}}; double ex[2] = {-0.0316, 0.0316};
    const double wide[4] = {1.0, 1.0, 1.0, 1.0}; const double* src = pattern ? wide : kTanPic;
    EyePlan pl[2];
    c.Begin(cl, 0, pattern ? nullptr : slot, 0);
    for (int e = 0; e < 2; ++e) pl[e] = PlanEye(lc, e, head, src, false, ex, vr, kTanQ2);
    for (int e = 0; e < 2; ++e) { int from = swap ? 1 - e : e; EyePlan d = pl[e]; d.cam = pl[from].cam; VrCopyViewport vp = {(float)(e * E), 0, (float)E, (float)E}; c.Eye(cl, d, src, from, vp, pattern, mode == LM_QUAD ? 0 : from + 1, head); }
    b.Transition = {img, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE}; cl->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION dl = {rb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}, sl = {img, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}; dl.PlacedFootprint = fp; sl.SubresourceIndex = 0; cl->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
    cl->Close(); ID3D12CommandList* l[] = {cl}; q->ExecuteCommandLists(1, l); q->Signal(fe, 1);
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr); fe->SetEventOnCompletion(1, ev); WaitForSingleObject(ev, 5000); CloseHandle(ev);
    uint8_t* m = nullptr; rb->Map(0, nullptr, (void**)&m);
    auto centre = [&](int e, auto pred, double& cx, double& cy) { double n = 0; cx = cy = 0; for (UINT y = 0; y < E; ++y) for (UINT x = 0; x < E; ++x) { const uint8_t* p = m + fp.Offset + y * (size_t)fp.Footprint.RowPitch + (e * E + x) * 4; if (pred(p)) { cx += x + 0.5; cy += y + 0.5; n++; } } if (n) { cx /= n; cy /= n; } return n; };
    auto white = [](const uint8_t* p) { return p[0] > 245 && p[1] > 245 && p[2] > 245; };
    auto yellow = [](const uint8_t* p) { return p[0] > 200 && p[1] > 200 && p[2] < 60; };
    auto cyan = [](const uint8_t* p) { return p[0] < 40 && p[1] > 180 && p[2] > 180; };
    auto red = [](const uint8_t* p) { return p[0] > 230 && p[1] < 120 && p[2] < 120; };
    auto green = [](const uint8_t* p) { return p[1] > 230 && p[0] < 120 && p[2] < 120; };
    double x[2], y[2], u, v;
    // tangent under a pixel of the submitted eye image
    auto tanX = [&](int e, double px) { return -pl[e].out[0] + px / E * (pl[e].out[0] + pl[e].out[1]); };
    if (pattern) {
        double n0 = centre(0, white, x[0], y[0]), n1 = centre(1, white, x[1], y[1]);
        Check(n0 > 20 && n1 > 20 && Near(tanX(0, x[0]), tanX(1, x[1]), 0.003), "crosshair: same direction in both eyes (at infinity)", tanX(0, x[0]) - tanX(1, x[1]), 0);
        Check(Near(y[0], y[1], 0.6), "crosshair: same height in both eyes (px)", y[0] - y[1], 0);
        double sg = swap ? -1 : 1, q1 = mode == LM_QUAD ? 0 : 1;
        n0 = centre(0, yellow, x[0], y[0]); n1 = centre(1, yellow, x[1], y[1]);
        Check(n0 > 20 && n1 > 20 && Near(tanX(0, x[0]) - tanX(1, x[1]), q1 * sg * 0.0632 / 0.6, 0.004), "yellow marker: disparity of 0.6 m", tanX(0, x[0]) - tanX(1, x[1]), q1 * sg * 0.0632 / 0.6);
        n0 = centre(0, cyan, x[0], y[0]); n1 = centre(1, cyan, x[1], y[1]);
        Check(n0 > 20 && n1 > 20 && Near(tanX(0, x[0]) - tanX(1, x[1]), q1 * sg * 0.0632 / 2, 0.004), "cyan marker: disparity of 2 m", tanX(0, x[0]) - tanX(1, x[1]), q1 * sg * 0.0632 / 2);
        double L0 = centre(0, red, u, v), L1 = centre(1, red, u, v), R0 = centre(0, green, u, v), R1 = centre(1, green, u, v);
        if (mode != LM_QUAD) { if (swap) { std::swap(L0, L1); std::swap(R0, R1); } Check(L0 > 20 && L1 == 0 && R1 > 20 && R0 == 0, swap ? "swapeyes: 'L' now only in the right eye, 'R' only in the left" : "'L' only in the left eye, 'R' only in the right", L0 > 20 && L1 == 0 && R1 > 20 && R0 == 0, 1); }
    } else for (int e = 0; e < 2; ++e) {
        double n = centre(e, white, x[e], y[e]); PlanProject(pl[e], 0.2, 0.1, u, v);
        Check(n > 20 && Near(x[e], u * E, 0.8) && Near(y[e], v * E, 0.8), e ? "right eye: picture point lands where the plan says (x px)" : "left eye: picture point lands where the plan says (x px)", x[e], u * E);
        const uint8_t* p = m + fp.Offset + (E / 2) * (size_t)fp.Footprint.RowPitch + (e * E + E / 2) * 4; int side = p[1] > p[0];
        Check(side == (swap ? 1 - e : e), "picture half used (0 left, 1 right)", side, swap ? 1 - e : e);
        const uint8_t* k0 = m + fp.Offset + 4 * (size_t)fp.Footprint.RowPitch + (e * E + E / 2) * 4;
        if (mode == LM_NATIVE) Check(k0[0] + k0[1] + k0[2] == 0, "native: black outside the picture", k0[0] + k0[1] + k0[2], 0);
    }
    if (mode == LM_NATIVE && pattern && !swap) {   // for the eye: logs\testpattern-native.bmp (24 bit)
        FILE* f = nullptr; fopen_s(&f, "testpattern-native.bmp", "wb");
        if (f) { UINT row = 2 * E * 3; BITMAPFILEHEADER fh = {0x4D42, 54 + row * E, 0, 0, 54}; BITMAPINFOHEADER ih = {40, (LONG)(2 * E), (LONG)E, 1, 24, 0, 0, 0, 0, 0, 0}; fwrite(&fh, 14, 1, f); fwrite(&ih, 40, 1, f);
            std::vector<uint8_t> ln(row); for (int yy = (int)E - 1; yy >= 0; --yy) { for (UINT xx = 0; xx < 2 * E; ++xx) { const uint8_t* p = m + fp.Offset + yy * (size_t)fp.Footprint.RowPitch + xx * 4; ln[xx * 3] = p[2]; ln[xx * 3 + 1] = p[1]; ln[xx * 3 + 2] = p[0]; } fwrite(ln.data(), row, 1, f); } fclose(f); }
    }
    rb->Unmap(0, nullptr); c.Release();
    for (IUnknown* o : {(IUnknown*)img, (IUnknown*)slot, (IUnknown*)rb, (IUnknown*)cl, (IUnknown*)al, (IUnknown*)fe, (IUnknown*)rt}) if (o) o->Release();
}
// ---------------- vrhook_st6: menu records, on/off switch, HUD rectangle, view block precision
static std::map<uint64_t, uint8_t> g_fm;   // fake game memory
static bool FmRead(uint64_t a, void* d, size_t n) { for (size_t i = 0; i < n; ++i) { auto it = g_fm.find(a + i); if (it == g_fm.end()) return false; ((uint8_t*)d)[i] = it->second; } return true; }
template <class T> static void FmPut(uint64_t a, T v) { for (size_t i = 0; i < sizeof(T); ++i) g_fm[a + i] = ((uint8_t*)&v)[i]; }
static void FmRec(uint64_t a, const char* name, int type, float active, int sub) { FmPut(a, 1.0f); FmPut(a + 4, active); FmPut(a + 8, sub); FmPut(a + 12, type); for (size_t i = 0; i < 24; ++i) g_fm[a + 16 + i] = i < strlen(name) ? name[i] : 0; }
static void MenuTests() {
    using namespace vrmenu;
    const uint64_t au = 0x200000000ull, re = 0x200010000ull, pl = 0x200020000ull, gm = 0x200030000ull, sm = 0x200040000ull;
    auto world = [&](float load, float pause, int psub, float map, int msub) {
        FmPut(kBase + kAudio, au); FmPut(au + 0x630, re); FmRec(re + kRecLoading, "BASE_Loading", 1, load, 0); FmRec(re + kRecPause, "BASE_Paused", 2, pause, psub); FmRec(re + kRecMap, "BASE_Map_Paused", 2, map, msub);
        uint32_t f[6] = {0, 0, 0, 0xC2A00000, 0xC2A00000, 0xC2A00000}; for (int i = 0; i < 6; ++i) FmPut(au + 0x30 + 4 * i, f[i]);
        FmPut(kBase + kPlayer, pl); FmPut(pl + 0x48, gm); FmPut(pl + 0x50, sm); FmPut(gm, kBase + kGmVt); FmPut(sm, kBase + kSmVt);
        uint8_t g[8] = {0, 1, 1, 1, 1, 1, 1, 0}; for (int i = 0; i < 8; ++i) FmPut(gm + 0x28 + i, g[i]);
        int32_t s[6] = {1, 0, 1, 0, 0, 5}; for (int i = 0; i < 6; ++i) FmPut(sm + 0x10 + 4 * i, s[i]);
    };
    auto is = [&](int want, const char* what) { int m = Detect(FmRead); Check(m == want, what, m, want); };
    g_fm.clear(); is(UM_NONE, "menu: nothing readable -> no menu");
    world(0, 0, 0, 0, 0); is(UM_NONE, "menu: driving"); world(1, 0, 0, 0, 0); is(UM_LOADING, "menu: loading"); world(0, 1, 1, 0, 0); is(UM_PAUSE, "menu: pause");
    world(0, 1, 2, 0, 0); is(UM_PHOTO, "menu: photo mode"); world(0, 0, 0, 1, 1); is(UM_MAP, "menu: map"); world(0, 1, 7, 0, 0); is(UM_NONE, "menu: unknown pause submode -> no menu");
    world(0, 0, 0, 0, 0); FmPut(sm + 0x10, 3); is(UM_GARAGE, "menu: garage"); FmPut(sm + 0x10, 2); is(UM_HUB, "menu: hub"); FmPut(au + 0x38, 0xC2A00000u); is(UM_NONE, "menu: hub values without the front end mark -> no menu");
    world(0, 0, 0, 0, 0); FmPut(gm + 0x2D, (uint8_t)0); FmPut(gm + 0x2E, (uint8_t)0); is(UM_LOADING, "menu: game manager loading");
    world(0, 1, 1, 0, 0); FmPut(re + kRecPause + 16, 'X'); is(UM_NONE, "menu: other record name (other game build) -> no menu");
    // values read from the running game in its pause menu, 2026-12-21
    world(0, 1, 1, 0, 0); { uint32_t f[6] = {0, 0, 0xC2A00000, 0, 0xC2A00000, 0xC2A00000}; for (int i = 0; i < 6; ++i) FmPut(au + 0x30 + 4 * i, f[i]); } FmPut(gm + 0x28, (uint8_t)1); is(UM_PAUSE, "menu: pause as recorded on the real game");
    Switch s; double t = 0; int flips = 0; bool ok = true;
    for (int i = 0; i < 100; ++i, t += 14) flips += s.Update(i == 50, t); Check(flips == 0 && !s.on, "switch: one stray look does nothing", flips, 0);
    double t0 = t; while (!s.Update(true, t)) t += 14; Check(t - t0 <= 60 && s.on, "switch: on within 60 ms", t - t0, 28);
    for (int i = 0; i < 100; ++i, t += 14) ok &= !s.Update(i % 15 != 0, t); Check(ok && s.on, "switch: short gaps keep the flat screen", ok, 1);
    t0 = t; while (!s.Update(false, t)) t += 14; Check(t - t0 >= 300 && t - t0 < 330 && !s.on, "switch: off after 0.3 s", t - t0, 300);
}
static void HudTests() {
    const double wt[4] = {1.25, 1.25, 1.1, 1.2}; double sx, sy, ox, oy, w = 2560, h = 1440;
    bool ok = vrm::HudPlace(wt, w, h, 66, 2, 0, sx, sy, ox, oy); Check(ok, "HUD: placed", ok, 1);
    auto tx = [&](double x) { return (ox + x * sx) / w * (wt[0] + wt[1]) - wt[0]; }; auto ty = [&](double y) { return wt[2] - (oy + y * sy) / h * (wt[2] + wt[3]); };
    double hw = std::tan(33 * 3.14159265358979 / 180);
    Check(Near(tx(0), -hw, 1e-9) && Near(tx(w), hw, 1e-9), "HUD: 66 degrees wide, centred", tx(w), hw);
    Check(Near(ty(h / 2), 0, 1e-9) && Near((ty(0) - ty(h)) / (tx(w) - tx(0)), 9.0 / 16, 1e-9), "HUD: at eye height, undistorted 16:9", (ty(0) - ty(h)) / (tx(w) - tx(0)), 9.0 / 16);
    vrm::HudPlace(wt, w, h, 66, 2, 0.032, sx, sy, ox, oy); Check(Near(tx(w / 2), -0.016, 1e-9), "HUD: right eye sees it 0.032/2 to the left (2 m away)", tx(w / 2), -0.016);
    vrm::HudPlace(wt, w, h, 120, 2, 0, sx, sy, ox, oy); Check(ox >= -1e-6 && oy >= -1e-6 && ox + sx * w <= w + 1e-6 && oy + sy * h <= h + 1e-6, "HUD: never larger than the picture", ox, 0);
    Check(!vrm::HudPlace(wt, w, h, 0, 2, 0, sx, sy, ox, oy), "HUD: hud=0 leaves it alone", 0, 0);
}
static void ViewBlockTests() {   // float blocks like the game's, at places on the map, random directions
    uint32_t seed = 12345; auto rnd = [&] { seed = seed * 1664525u + 1013904223u; return (seed >> 8) / 16777216.0 * 2 - 1; };
    const double places[4][3] = {{1057, 8, -5572}, {-334.9, 5.7, -5814.4}, {9800, 300, 2000}, {3, 1, 2}};
    for (auto& c : places) {
        int bad = 0, badEye = 0; double worst = 0; std::string first;
        for (int n = 0; n < 20000; ++n) {
            double y = rnd() * 3.14159, p = rnd() * 1.2, r = rnd() * 0.3, cy = cos(y), sy = sin(y), cp = cos(p), sp = sin(p), cr = cos(r), sr = sin(r);
            double f[3] = {sy * cp, sp, cy * cp}, r0[3] = {cy, 0, -sy}, u0[3] = {f[1] * r0[2] - f[2] * r0[1], f[2] * r0[0] - f[0] * r0[2], f[0] * r0[1] - f[1] * r0[0]}, R[3][3], pos[3];
            for (int k = 0; k < 3; ++k) { R[0][k] = cr * r0[k] + sr * u0[k]; R[1][k] = -sr * r0[k] + cr * u0[k]; R[2][k] = f[k]; pos[k] = c[k] + rnd() * 50; }
            double xs = 1.2062, ys = 2.1445, zn = 0.1, zf = 50000, A = -zn / (zf - zn), B = zn * zf / (zf - zn);   // reversed Z
            double V[4][4] = {}, P[4][4] = {{xs, 0, 0, 0}, {0, ys, 0, 0}, {0, 0, A, B}, {0, 0, 1, 0}}, VP[4][4], CR[4][4]; V[3][3] = 1;
            for (int i = 0; i < 3; ++i) for (int k = 0; k < 3; ++k) { V[i][k] = R[i][k]; V[i][3] -= R[i][k] * pos[k]; }
            Mul4(P, V, VP); double V0[4][4]; memcpy(V0, V, sizeof(V)); V0[0][3] = V0[1][3] = V0[2][3] = 0; Mul4(P, V0, CR);
            float b[100] = {};
            for (int i = 0; i < 4; ++i) for (int j = 0; j < 4; ++j) { b[i * 4 + j] = (float)V[i][j]; b[16 + i * 4 + j] = (float)VP[i][j]; b[64 + i * 4 + j] = (float)CR[i][j]; }
            for (int at : {32, 80, 84}) { for (int k = 0; k < 3; ++k) b[at + k] = (float)pos[k]; b[at + 3] = 1; } for (int k = 0; k < 3; ++k) b[92 + k] = (float)trunc(pos[k]); b[95] = 1;
            ViewBlock v; const char* why = "";
            if (!ParseViewBlock(b, v, &why)) { if (!bad++) first = why; continue; }
            worst = std::max(worst, std::fabs(v.xs - xs));
            float o[100]; memcpy(o, b, 400); float ee[3] = {n & 1 ? 0.032f : -0.032f, 0, 0}, et[4] = {1.25f, 1.2f, 1.1f, 1.15f}; ViewBlock v2; if (!EyeRewriteB2(o, v, ee, et) || !ParseViewBlock(o, v2, &why) || std::fabs(v2.P[0][2] - 0.05 / 2.45) > 1e-3) ++badEye;
        }
        Check(bad == 0, (std::string("view block: every direction parses at x = ") + std::to_string((int)c[0]) + (bad ? " (" + first + ")" : "")).c_str(), bad, 0);
        Check(badEye == 0, "view block: the eye rewrite is accepted and parses again", badEye, 0);
    }
}

// ---------------- vrhook_st7: which view is it, no-camera screens, reason of an old picture
static void LightTests() {   // values of frame-20261218-183420-177: compute b0 of draws 1998 and 1969, PS b1 of draws 2614..3283, mirror
    float a[48] = {0.96927f, 0.0080645f, -0.24585f, 0, -0.013513f, 0.9997f, -0.020483f, 0, 0.24562f, 0.023176f, 0.96909f, 0, 311.21f, 108.33f, 5382.5f, 1, 0.8977f, 0, 0, 0, 0, 2.1445f, 0, 0, 0, 0, 1.0002f, 1, 0, 0, -0.10002f, 0,
                   0.96927f, -0.013513f, 0.24562f, 0, 0.0080645f, 0.9997f, 0.023176f, 0, -0.24585f, -0.020483f, 0.96909f, 0, 1020.8f, 6.1535f, -5295, 1};
    LightBlock b; bool ok = ParseLightBlock(a, b);
    Check(ok && !b.hasVP && Near(b.pos[0], 1020.8, 1) && Near(b.pos[1], 6.15, 1) && Near(b.pos[2], -5295, 1) && Near(b.fwd[2], 0.969, 1e-3), "light block: recorded culling block, its view is the main camera", b.pos[0], 1020.8);
    LightRewrite(a, b, 0.78, 0.84); Check(a[16] == 0.78f && a[21] == 0.84f && a[32] == 0.96927f, "light block: projection replaced, inverse view kept", a[16], 0.78);
    float c[48]; memcpy(c, a, sizeof(c)); c[16] = 0.8977f; c[21] = 2.1445f; for (int i = 0; i < 4; ++i) { c[32 + i * 4] = c[i * 4] * c[16]; c[33 + i * 4] = c[i * 4 + 1] * c[21]; c[34 + i * 4] = 0; c[35 + i * 4] = c[i * 4 + 2]; }
    ok = ParseLightBlock(c, b); LightRewrite(c, b, 0.78, 0.84); Check(ok && b.hasVP && Near(c[32], 0.96927 * 0.78, 1e-5) && Near(c[45], 108.33 * 0.84, 1e-3) && c[35] == c[2], "light block: flare form, view-projection follows", c[45], 108.33 * 0.84);
    c[24] = 0.1f; Check(!ParseLightBlock(c, b), "light block: off-centre projection refused", 0, 0);
    float v[48] = {1.114f, -0.f, -0.f, -0.f, -0.f, 0.46631f, -0.f, -0.f, -0.f, -0.f, -0.f, 10, 0, -0.f, 1, 2e-5f, 5160, 2160, 2, 1.5f}; InvBlock ib;
    Check(ParseInvBlock(v, ib) && ib.w == 5160 && Near(ib.tx, 1.114, 1e-6), "inverse projection block: recorded one accepted", ib.tx, 1.114); v[14] = 0; Check(!ParseInvBlock(v, ib), "inverse projection block: other data refused", 0, 0);
    using namespace vrmenu; Motion m; double p[3] = {0, 0, 0}, t = 0; auto go = [&](double v, double sec) { for (double s = 0; s < sec; s += 0.02) { t += 20; p[0] += v * 0.02; m.Update(p, t); } };
    go(0, 2); Check(!m.driving, "motion: standing", 0, 0); go(8, 2); Check(m.driving, "motion: driving at 30 km/h", 0, 0); go(0, 0.6); Check(!m.driving, "motion: stopped", 0, 0); p[0] += 5000; go(0, 2); Check(!m.driving, "motion: a jump (garage) is no drive", 0, 0);
    for (double s = 0; s < 10; s += 0.02) { t += 20; p[0] += 0.03 * std::sin(s * 9); m.Update(p, t); if (m.driving) break; } Check(!m.driving, "motion: head movement is no drive", 0, 0);
    Check(!MeansFlat(UM_HUB, false) && !MeansFlat(UM_HUB, true) && !MeansFlat(UM_NONE, false), "flat: the hub rule (true in tunnels) never makes it flat", 0, 0);
    Check(MeansFlat(UM_GARAGE, false) && !MeansFlat(UM_GARAGE, true) && !MeansFlat(UM_LOADING, true) && MeansFlat(UM_LOADING, false) && MeansFlat(UM_PAUSE, true) && MeansFlat(UM_MAP, false) && MeansFlat(UM_PHOTO, true), "flat: garage / loading only when not driving; pause, map, photo always", 0, 0);
}
static void MatchTests() {
    using namespace vrmatch; View r[64] = {}; uint32_t n = 0; const double f[3] = {0, 0, 1}, x[3] = {1, 0, 0};
    auto add = [&](int eye, double px, double noise = 0) { View& v = r[n % 64]; v = {100 + n, true, eye, {0, 0, 1}, {1, 0, 0}, {px + noise, 1, 5}}; ++n; };
    for (int i = 0; i < 70; ++i) add(i & 1, i & 1 ? 0.032 : -0.032, 0.0002 * (i % 5));   // standing car, position noise
    double L[3] = {-0.032, 1, 5}, R[3] = {0.032, 1, 5}, M[3] = {0, 1, 5}, far_[3] = {3, 1, 5};
    Id a = Match(r, 64, n, f, x, L), b = Match(r, 64, n, f, x, R);
    Check(a.matched && a.eye == 0 && a.seq == 168, "match: standing car, left eye -> the NEWEST left view", a.seq, 168);
    Check(b.matched && b.eye == 1 && b.seq == 169, "match: standing car, right eye -> the newest right view", b.seq, 169);
    a = Match(r, 64, n, f, x, far_); Check(!a.matched && !a.ambiguous, "match: a camera of the game's own is not ours", a.dist, 0);
    View q[4] = {{1, true, 0, {0, 0, 1}, {1, 0, 0}, {0, 1, 5}}, {2, true, 1, {0, 0, 1}, {1, 0, 0}, {0.001, 1, 5}}};
    a = Match(q, 4, 2, f, x, M); Check(!a.matched && a.ambiguous, "match: both eyes equally near -> refused", a.ambiguous, 1);
    View w[2] = {{7, true, 0, {std::sin(0.002), 0, std::cos(0.002)}, {std::cos(0.002), 0, -std::sin(0.002)}, {0, 1, 5}}, {6, true, 0, {0, 0, 1}, {1, 0, 0}, {0, 1, 5}}}; std::swap(w[0], w[1]);
    a = Match(w, 2, 2, f, x, M); Check(a.matched && a.seq == 6, "match: a turned newer view does not replace the right older one", a.seq, 6);
    View m[2] = {{8, true, -1, {0, 0, 1}, {1, 0, 0}, {0, 1, 5}}, {9, true, -1, {0, 0, 1}, {1, 0, 0}, {0.0001, 1, 5}}};
    a = Match(m, 2, 2, f, x, M); Check(a.matched && a.eye == -1 && a.seq == 9, "match: mono -> newest", a.seq, 9);
    Check(!Match(m, 2, 0, f, x, M).matched, "match: nothing written yet", 0, 0);
    Check(NoCamera(250, 20) && !NoCamera(250, 0) && !NoCamera(100, 20), "no camera: draws without it for 200 ms; a stall is not one", 0, 0);
    Check(WhyOld(100, 900, 900, 900, 0) == OLD_NONE && WhyOld(900, 900, 900, 900, 0) == OLD_NO_PRESENT && WhyOld(900, 900, 10, 900, 0) == OLD_STALLED && WhyOld(900, 10, 10, 900, 50) == OLD_NO_CAMERA
          && WhyOld(900, 900, 10, 10, 1) == OLD_REFUSED && WhyOld(900, 10, 10, 10, 1) == OLD_POSE, "old picture: reasons", 0, 0);
}
static void SteadyTests() {
    auto run = [](double sway, double from, double till, bool worn, double& at) { SteadyHead s; s.Arm(); int n = 0; at = -1;
        for (double t = 0; t < till; t += 1 / 72.0) { vrm::Pose h = {{0, 0, 0, 1}, {t < from ? sway * std::sin(6 * t) : 0.2, 1.6, 0}}; if (s.Update(worn, h, t)) { ++n; at = t; } } return n; };
    double at; int n = run(0, 0, 30, true, at); Check(n == 1 && at > 1.45 && at < 1.6, "still head: recentred once after 1.5 s", at, 1.5);
    n = run(0.2, 5, 30, true, at); Check(n == 1 && at > 5.95 && at < 6.2, "moving until 5 s: recentred 1 s later", at, 6);
    n = run(0.2, 25, 40, true, at); Check(n == 0, "never still for 20 s: left alone", n, 0);
    n = run(0, 0, 30, false, at); Check(n == 0, "headset not worn: nothing", n, 0);
}
int main() {
    SteadyTests();
    LayerMath();
    MathTests();
    GateTests();
    MenuTests(); HudTests(); ViewBlockTests();
    ID3D12Debug* dbg = nullptr; if (GetEnvironmentVariableA("VRST_DEBUG", nullptr, 0) && SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dbg)))) { dbg->EnableDebugLayer(); printf("D3D12 debug layer ON\n"); }
    ID3D12Device* dev = nullptr;
    if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) { printf("no D3D12 device\n"); return 2; }
    D3D12_COMMAND_QUEUE_DESC qd = {}; ID3D12CommandQueue* q = nullptr;
    if (FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)))) return 2;
    // grey: sRGB 512/1023 -> linear 0.2143 -> stored as sRGB 128 (UNORM_SRGB) or linear 55 (UNORM)
    // box centre u = 440/640 = 0.6875 -> x = 0.6875*256 - 0.5 = 175.5 (full source); with source u 0.25..0.75 -> 0.875*256 - 0.5 = 223.5
    CopyTest(dev, q, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, "R8G8B8A8_UNORM_SRGB", {0, 0, 1, 1}, 175.5, 128);
    CopyTest(dev, q, DXGI_FORMAT_R8G8B8A8_UNORM, "R8G8B8A8_UNORM (linear)", {0, 0, 1, 1}, 175.5, 54.6);
    CopyTest(dev, q, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, "R8G8B8A8_UNORM_SRGB, pillarbox crop", {0.25f, 0, 0.75f, 1}, 223.5, 128);
    for (int m : {vrm::LM_NATIVE, vrm::LM_PROJ, vrm::LM_QUAD2, vrm::LM_QUAD}) { ComposeTest(dev, q, m, false, false); ComposeTest(dev, q, m, true, false); }
    ComposeTest(dev, q, vrm::LM_NATIVE, true, true); ComposeTest(dev, q, vrm::LM_NATIVE, false, true);
    StereoTest(dev, q, false);
    StereoTest(dev, q, true);
    {   // maths of the stereo constants
        double t[4] = {1.0, 1.0, 0.5, 0.5};
        Check(Near(vrm::StereoK(-0.032, t), 0.016, 1e-12) && Near(vrm::StereoK(0.032, t), -0.016, 1e-12), "StereoK: left eye k = +t/(tanL+tanR), right eye negative", vrm::StereoK(-0.032, t), 0.016);
        double A, B; vrm::ReversedZCoeffs(0.1, 50000, A, B);
        Check(Near(A + B / 0.1, 1, 1e-9) && Near(A + B / 50000, 0, 1e-9), "reversed-Z coefficients: near -> 1, far -> 0", A + B / 0.1, 1);
    }
    MatchTests(); LightTests();
    DepthCaptureTest(dev, q, DXGI_FORMAT_R32G8X24_TYPELESS, DXGI_FORMAT_D32_FLOAT_S8X24_UINT, 4, "R32G8X24_TYPELESS (FH2 #30)");
    DepthCaptureTest(dev, q, DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_D32_FLOAT, 4, "R32_TYPELESS");
    DepthCaptureTest(dev, q, DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_D32_FLOAT, 1, "R32_TYPELESS (FH2 #34)");
    ID3D12InfoQueue* iq = nullptr;
    if (dbg && SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&iq)))) {
        UINT64 nm = iq->GetNumStoredMessages(); int errs = 0;
        for (UINT64 i = 0; i < nm; ++i) { SIZE_T len = 0; iq->GetMessage(i, nullptr, &len); std::vector<char> buf(len); D3D12_MESSAGE* msg = (D3D12_MESSAGE*)buf.data(); iq->GetMessage(i, msg, &len);
            if (msg->Severity <= D3D12_MESSAGE_SEVERITY_WARNING) { printf("  [debug layer] sev %d: %s\n", (int)msg->Severity, msg->pDescription); if (msg->Severity <= D3D12_MESSAGE_SEVERITY_ERROR) ++errs; } }
        Check(errs == 0, "D3D12 debug layer: no errors", errs, 0); iq->Release();
    }
    q->Release(); dev->Release();
    printf("vrselftest: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
