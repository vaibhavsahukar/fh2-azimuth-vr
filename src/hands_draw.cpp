// hands_draw.cpp - see hands_draw.h
#include "hands_draw.h"
#include <cmath>
#include <vector>

namespace hands {
static double Cap(double x, double y, double ax, double ay, double bx, double by, double r) {   // signed distance to a capsule
    double px = x - ax, py = y - ay, dx = bx - ax, dy = by - ay, t = Clamp((px * dx + py * dy) / (dx * dx + dy * dy), 0, 1);
    return std::hypot(px - t * dx, py - t * dy) - r;
}
void PaintAtlas(uint8_t* out, size_t pitch) {
    for (int c = 0; c < 3; ++c) for (int j = 0; j < kCell; ++j) for (int i = 0; i < kCell; ++i) {
        double x = (i + 0.5) / kCell * 2 - 1, y = 1 - (j + 0.5) / kCell * 2, d, col[3] = {60, 170, 255}, a = 0.85;
        if (c == 0) {   // open hand: palm, four fingers, thumb
            d = Cap(x, y, -0.18, -0.35, 0.18, -0.35, 0.30);
            for (int f = 0; f < 4; ++f) d = std::fmin(d, Cap(x, y, -0.36 + 0.24 * f, -0.2, -0.42 + 0.28 * f, f == 0 || f == 3 ? 0.42 : 0.62, 0.095));
            d = std::fmin(d, Cap(x, y, 0.3, -0.4, 0.68, 0.02, 0.10));
        } else if (c == 1) { d = Cap(x, y, -0.2, 0, 0.2, 0, 0.45); col[0] = 70; col[1] = 230; col[2] = 110; }   // fist
        else {          // wheel: a thin circle with a mark at the top
            d = std::fabs(std::hypot(x, y) - 0.95) - 0.022;
            if (y > 0) d = std::fmin(d, std::fmax(std::fabs(x) - 0.03, std::fabs(std::hypot(x, y) - 0.90) - 0.07));
            col[0] = 255; col[1] = 200; col[2] = 60; a = 0.7;
        }
        double px = 2.0 / kCell, cov = Clamp(0.5 - d / px, 0, 1), edge = c == 2 ? 1 : Clamp((-d) / 0.05, 0, 1);   // dark outline on the hands
        uint8_t* p = out + j * pitch + (size_t)(c * kCell + i) * 4;
        for (int k = 0; k < 3; ++k) p[k] = (uint8_t)(col[k] * (0.25 + 0.75 * edge));
        p[3] = (uint8_t)(255 * a * cov + 0.5);
    }
}
int PlaceQuads(const HandsView& v, const vrm::Pose& ref, const vrm::Pose& head, QuadAt out[3]) {
    if (!v.valid || v.show <= 0) return 0;
    using namespace vrm; int n = 0;
    auto world = [&](const Quat& q, const Vec3& p) { return Compose(ref, Pose{q, ToLH(p)}); };   // ToLH is its own inverse
    if (v.show >= 2) {
        Quat q = QMul(QAxisAngle({1, 0, 0}, -v.wheel.rakeDeg * kPi / 180), QAxisAngle({0, 0, 1}, -v.angle));   // top leans away; clockwise = right
        out[n++] = {world(q, v.wheel.centre), 2 * v.wheel.radius / 0.95, 2};
    }
    for (int i = 0; i < 2; ++i) if (v.handValid[i]) {
        Pose h = world(ToLH(v.hand[i].q), v.hand[i].p);
        Vec3 z = VSub(head.p, h.p); double l = std::sqrt(VDot(z, z)); if (l < 0.05) continue;   // turned towards the eyes, upright
        double yaw = std::atan2(z.x, z.z), pitch = std::asin(Clamp(z.y / l, -1, 1));
        h.q = QMul(QAxisAngle({0, 1, 0}, yaw), QAxisAngle({1, 0, 0}, -pitch));
        out[n++] = {h, 0.10, v.held[i] ? 1 : 0};
    }
    return n;
}
}   // namespace hands

bool HandsDraw::Create(const XrFns& f, XrSession ses, ID3D12Device* dev, ID3D12CommandQueue* q, int64_t fmt, std::string* note) {
    using namespace hands;
    const bool bgra = fmt == DXGI_FORMAT_B8G8R8A8_UNORM || fmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, rgba = fmt == DXGI_FORMAT_R8G8B8A8_UNORM || fmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    if (!bgra && !rgba) { *note = "swapchain format " + std::to_string(fmt); return false; }
    XrSwapchainCreateInfo sw = {XR_TYPE_SWAPCHAIN_CREATE_INFO};
    sw.createFlags = XR_SWAPCHAIN_CREATE_STATIC_IMAGE_BIT; sw.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT; sw.format = fmt; sw.sampleCount = 1;
    sw.width = 3 * kCell; sw.height = kCell; sw.faceCount = sw.arraySize = sw.mipCount = 1;
    XrResult r = f.xrCreateSwapchain(ses, &sw, &sc_);
    if (XR_FAILED(r)) { sc_ = XR_NULL_HANDLE; *note = "xrCreateSwapchain " + std::to_string((int)r); return false; }
    uint32_t n = 0, idx = 0; f.xrEnumerateSwapchainImages(sc_, 0, &n, nullptr);
    std::vector<XrSwapchainImageD3D12KHR> im(n, {XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR});
    XrSwapchainImageAcquireInfo ai = {XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO}; XrSwapchainImageWaitInfo wi = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO}; wi.timeout = 500000000;
    bool acq = n && XR_SUCCEEDED(f.xrEnumerateSwapchainImages(sc_, n, &n, (XrSwapchainImageBaseHeader*)im.data())) && XR_SUCCEEDED(f.xrAcquireSwapchainImage(sc_, &ai, &idx));
    if (!acq || f.xrWaitSwapchainImage(sc_, &wi) != XR_SUCCESS || idx >= n) { *note = "no image"; return false; }
    D3D12_RESOURCE_DESC td = im[idx].texture->GetDesc(), bd = {}; D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {}; UINT64 tot = 0;
    dev->GetCopyableFootprints(&td, 0, 1, 0, &fp, nullptr, nullptr, &tot); fp.Footprint.Format = (DXGI_FORMAT)fmt;
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = tot; bd.Height = 1; bd.DepthOrArraySize = bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    D3D12_HEAP_PROPERTIES up = {D3D12_HEAP_TYPE_UPLOAD};
    ID3D12Resource* buf = nullptr; ID3D12CommandAllocator* al = nullptr; ID3D12GraphicsCommandList* cl = nullptr; ID3D12Fence* fe = nullptr; uint8_t* m = nullptr;
    bool ok = SUCCEEDED(dev->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&buf))) && SUCCEEDED(buf->Map(0, nullptr, (void**)&m)) &&
              SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&al))) && SUCCEEDED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al, nullptr, IID_PPV_ARGS(&cl))) &&
              SUCCEEDED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fe)));
    bool done = true;
    if (ok) {
        PaintAtlas(m + fp.Offset, fp.Footprint.RowPitch);
        if (bgra) for (int y = 0; y < kCell; ++y) for (int x = 0; x < 3 * kCell; ++x) { uint8_t* p = m + fp.Offset + (size_t)y * fp.Footprint.RowPitch + x * 4; std::swap(p[0], p[2]); }
        buf->Unmap(0, nullptr);
        D3D12_RESOURCE_BARRIER b = {}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition.pResource = im[idx].texture; b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET; b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST; cl->ResourceBarrier(1, &b);
        D3D12_TEXTURE_COPY_LOCATION to = {im[idx].texture, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, fr = {buf, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}; to.SubresourceIndex = 0; fr.PlacedFootprint = fp;
        cl->CopyTextureRegion(&to, 0, 0, 0, &fr, nullptr);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter); cl->ResourceBarrier(1, &b);
        ok = SUCCEEDED(cl->Close());
        if (ok) {
            ID3D12CommandList* l[] = {cl}; q->ExecuteCommandLists(1, l); q->Signal(fe, 1);
            HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (ev) { if (SUCCEEDED(fe->SetEventOnCompletion(1, ev))) WaitForSingleObject(ev, 2000); CloseHandle(ev); }
            done = fe->GetCompletedValue() >= 1;
        }
    }
    if (done) { if (cl) cl->Release(); if (al) al->Release(); if (fe) fe->Release(); if (buf) buf->Release(); }   // else leaked on purpose
    XrSwapchainImageReleaseInfo ri = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    ok_ = XR_SUCCEEDED(f.xrReleaseSwapchainImage(sc_, &ri)) && ok && done;
    if (!ok_) *note = "texture upload failed";
    return ok_;
}
uint32_t HandsDraw::Layers(const HandsView& v, const vrm::Pose& ref, const vrm::Pose& head, XrSpace space, const XrCompositionLayerBaseHeader** out) {
    if (!ok_) return 0;
    hands::QuadAt at[3]; int n = hands::PlaceQuads(v, ref, head, at);
    for (int i = 0; i < n; ++i) {
        XrCompositionLayerQuad& q = q_[i]; q = {XR_TYPE_COMPOSITION_LAYER_QUAD};
        q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT | XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT;
        q.space = space; q.eyeVisibility = XR_EYE_VISIBILITY_BOTH; q.subImage.swapchain = sc_;
        q.subImage.imageRect = {{at[i].cell * hands::kCell, 0}, {hands::kCell, hands::kCell}};
        const vrm::Pose& p = at[i].pose; q.pose.orientation = {(float)p.q.x, (float)p.q.y, (float)p.q.z, (float)p.q.w}; q.pose.position = {(float)p.p.x, (float)p.p.y, (float)p.p.z};
        q.size = {(float)at[i].size, (float)at[i].size};
        out[i] = (const XrCompositionLayerBaseHeader*)&q;
    }
    return (uint32_t)n;
}
void HandsDraw::Destroy(const XrFns& f, bool gpuIdle) { ok_ = false; if (sc_ != XR_NULL_HANDLE && gpuIdle) f.xrDestroySwapchain(sc_); sc_ = XR_NULL_HANDLE; }
