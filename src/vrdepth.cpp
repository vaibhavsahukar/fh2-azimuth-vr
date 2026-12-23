// vrdepth.cpp - see vrdepth.h
#include "vrdepth.h"

bool VrDepthIsR32(DXGI_FORMAT f) {
    return f == DXGI_FORMAT_R32_TYPELESS || f == DXGI_FORMAT_D32_FLOAT || f == DXGI_FORMAT_R32G8X24_TYPELESS || f == DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
}
static bool HasStencil(DXGI_FORMAT f) { return f == DXGI_FORMAT_R32G8X24_TYPELESS || f == DXGI_FORMAT_D32_FLOAT_S8X24_UINT; }
D3D12_RESOURCE_DESC VrDepthResolveDesc(const D3D12_RESOURCE_DESC& s) {
    D3D12_RESOURCE_DESC d = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, s.Width, s.Height, 1, 1, HasStencil(s.Format) ? DXGI_FORMAT_R32G8X24_TYPELESS : DXGI_FORMAT_R32_TYPELESS,
                             {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL};
    return d;
}
static D3D12_RESOURCE_BARRIER Tr(ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b, UINT sub) {
    D3D12_RESOURCE_BARRIER x = {}; x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    x.Transition.pResource = r; x.Transition.StateBefore = a; x.Transition.StateAfter = b; x.Transition.Subresource = sub;
    return x;
}
bool VrRecordDepthCapture(ID3D12GraphicsCommandList* cl, ID3D12Resource* src, D3D12_RESOURCE_STATES ss, const D3D12_RESOURCE_DESC& sd,
                          ID3D12Resource* rs, ID3D12Resource* dst) {
    if (!cl || !src || !dst || !VrDepthIsR32(sd.Format)) return false;
    const bool ms = sd.SampleDesc.Count > 1;
    ID3D12GraphicsCommandList1* c1 = nullptr;
    if (ms && (!rs || cl->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT || FAILED(cl->QueryInterface(IID_PPV_ARGS(&c1))) || !c1)) return false;
    // only subresource 0 (the depth plane) of the game's resource is touched and put back; its stencil plane keeps its state
    const D3D12_RESOURCE_STATES need = ms ? D3D12_RESOURCE_STATE_RESOLVE_SOURCE : D3D12_RESOURCE_STATE_COPY_SOURCE;
    const bool move = (ss & need) == 0;
    D3D12_RESOURCE_BARRIER b[2]; UINT n = 0;
    if (move) b[n++] = Tr(src, ss, need, 0);
    b[n++] = ms ? Tr(rs, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RESOLVE_DEST, 0) : Tr(dst, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST, 0);
    cl->ResourceBarrier(n, b);
    ID3D12Resource* from = src;
    if (ms) {
        c1->ResolveSubresourceRegion(rs, 0, 0, 0, src, 0, nullptr, HasStencil(sd.Format) ? DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS : DXGI_FORMAT_R32_FLOAT, D3D12_RESOLVE_MODE_MAX);
        b[0] = Tr(rs, D3D12_RESOURCE_STATE_RESOLVE_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE, 0);
        b[1] = Tr(dst, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST, 0);
        cl->ResourceBarrier(2, b);
        from = rs;
        c1->Release();
    }
    D3D12_TEXTURE_COPY_LOCATION d = {dst, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, s = {from, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    d.SubresourceIndex = 0; s.SubresourceIndex = 0;   // plane 0 = depth
    cl->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
    n = 0;
    b[n++] = Tr(dst, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON, 0);
    if (ms) b[n++] = Tr(rs, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON, 0);
    cl->ResourceBarrier(n, b);
    if (move) { b[0] = Tr(src, need, ss, 0); cl->ResourceBarrier(1, b); }
    return true;
}
