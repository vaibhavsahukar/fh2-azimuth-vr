// vrcopy.h - D3D12 copy/scale of the presented picture into eye images (used by vrhook.dll and vrselftest.exe).
// All objects are created on the device given to Init (in vrhook: the GAME's device). Submission is non-blocking: a ring
// of 3 command allocators, each guarded by our own fence value; if none is free the frame is skipped (never waits).
// The source SRV is written per submission into the descriptor slot of the ring entry being used, so a descriptor is
// never rewritten while the GPU may still read it, and no reference to the game's back buffers is kept (a kept
// reference would make the host's ResizeBuffers fail).
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
#include <string>

typedef void (*VrCopyLog)(const char* line);

struct VrCopyRegion { float u0, v0, u1, v1; };          // source rectangle, normalised
struct VrCopyViewport { float x, y, w, h; };            // destination viewport in pixels
// Stereo by depth reprojection (vrhook_st): per viewport (eye) a horizontal shift du = k[i] / z of every source sample
// (picture uv, z = view depth in metres from the depth texture, which spans exactly the game picture). k = 0: plain copy.
struct VrStereoSrc {
    ID3D12Resource* depth = nullptr;                      // R32_FLOAT single-sample 2D texture (our copy of the game's depth)
    D3D12_RESOURCE_STATES depthState = D3D12_RESOURCE_STATE_COMMON;   // its state on the queue (restored afterwards)
    float A = 0, B = 0.1f;                                // device depth d -> z = B / (d - A) (reversed Z: A = -n/(f-n), B = nf/(f-n))
    bool linear = false;                                  // the texture holds view z directly
    float zmin = 0.25f;                                   // nearest depth considered (m): bounds the search range
    int steps = 48;                                       // march steps per pixel
    float k[16] = {};                                     // per viewport
};

class VrCopier {
public:
    static const int kRing = 3, kMaxDst = 16;
    bool Init(ID3D12Device* dev, DXGI_FORMAT dstViewFormat, VrCopyLog log);
    void Shutdown(DWORD waitMs);                         // waits (bounded) for our GPU work, then releases everything
    bool SetTarget(int idx, ID3D12Resource* dst);        // RTV for destination image idx (0..kMaxDst-1); not AddRef'd
    // Records and submits on `queue`: src (in srcState) -> PIXEL_SHADER_RESOURCE, draw into dst idx (must be in
    // RENDER_TARGET) for each viewport, src back to srcState. Returns false (nothing submitted) if no allocator is free.
    bool Submit(ID3D12CommandQueue* queue, ID3D12Resource* src, D3D12_RESOURCE_STATES srcState, int dstIdx, const VrCopyViewport* vps, int nvp,
                const VrCopyRegion& region, bool decodeSrgb, std::string* why, const VrStereoSrc* stereo = nullptr);
    double GpuMsAvg(bool reset);                          // GPU time of our copies (timestamps), average since the last reset; <0 unknown
    bool Idle() const;                                   // all our submitted work completed
    bool WaitIdle(DWORD ms) const;
    UINT64 Submitted() const { return m_last; }
    UINT64 Completed() const { return m_fence ? m_fence->GetCompletedValue() : 0; }   // fence value our copies reached on the GPU
    bool Ready() const { return m_pso != nullptr; }
private:
    void L(const char* fmt, ...);
    ID3D12Device* m_dev = nullptr;
    ID3D12RootSignature* m_rs = nullptr;
    ID3D12PipelineState* m_pso = nullptr;
    ID3D12DescriptorHeap* m_srvHeap = nullptr; ID3D12DescriptorHeap* m_rtvHeap = nullptr;
    UINT m_srvInc = 0, m_rtvInc = 0;
    ID3D12CommandAllocator* m_alloc[kRing] = {};
    UINT64 m_allocFence[kRing] = {};
    ID3D12GraphicsCommandList* m_list = nullptr;
    ID3D12Fence* m_fence = nullptr; UINT64 m_last = 0;
    ID3D12QueryHeap* m_qh = nullptr; ID3D12Resource* m_qrb = nullptr; UINT64* m_qmap = nullptr; double m_tsFreq = 0;
    UINT64 m_qPending[kRing] = {};   // fence value of the timestamps written by ring entry k (0 = none)
    double m_gpuSum = 0; UINT64 m_gpuN = 0; void HarvestTimes();
    ID3D12Resource* m_dst[kMaxDst] = {};
    D3D12_RESOURCE_DESC m_dstDesc[kMaxDst] = {};
    DXGI_FORMAT m_fmt = DXGI_FORMAT_UNKNOWN;
    VrCopyLog m_log = nullptr;
};
DXGI_FORMAT VrViewFormat(DXGI_FORMAT f);   // typeless -> a typed view format (UNORM), others unchanged
