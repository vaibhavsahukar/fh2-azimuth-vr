// vrcompose.h - draws the submitted eye images (vrlayer.h plans) into the OpenXR swapchain image. Only records commands into
// the caller's list; the caller owns submission, fences and barriers. Descriptors are per ring entry k: the caller must
// not reuse k before the GPU finished the list recorded with it.
#pragma once
#include "vrcopy.h"
#include "vrlayer.h"
class VrComposer {
public:
    static const int kRing = 3, kMaxDst = 16;
    bool Init(ID3D12Device* dev, DXGI_FORMAT viewFmt, VrCopyLog log);
    void Release();                                       // GPU idle required
    void SetTarget(int idx, ID3D12Resource* img);
    // src (null = test pattern only) must be in PIXEL_SHADER_RESOURCE, the target in RENDER_TARGET.
    void Begin(ID3D12GraphicsCommandList* cl, int k, ID3D12Resource* src, int dst);
    void Eye(ID3D12GraphicsCommandList* cl, const vrm::EyePlan& p, const double srcTan[4], int srcHalf, const VrCopyViewport& vp, bool pattern, int label, const vrm::Pose& ref);
private:
    ID3D12Device* m_dev = nullptr; ID3D12RootSignature* m_rs = nullptr; ID3D12PipelineState* m_pso = nullptr;
    ID3D12DescriptorHeap *m_srv = nullptr, *m_rtv = nullptr; UINT m_si = 0, m_ri = 0; DXGI_FORMAT m_fmt = DXGI_FORMAT_UNKNOWN;
};
