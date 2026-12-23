// hands_draw.h - shows where the controllers are: small world-placed quad layers over the game picture (hands.ini showhands).
// The OpenXR compositor draws them for each eye at the display rate; the game's picture is not touched. They are always in FRONT
// of the game (no occlusion by the dashboard). One static texture: open hand | closed (holding) hand | wheel circle. XR thread only.
#pragma once
#include "hands.h"
#include <d3d12.h>

namespace hands {
constexpr int kCell = 256;                                 // atlas: 3 cells side by side
void PaintAtlas(uint8_t* rgba, size_t rowPitch);           // straight alpha, sRGB-encoded, R8G8B8A8
struct QuadAt { vrm::Pose pose; double size; int cell; };  // OpenXR world (base space), facing its own +z
int PlaceQuads(const HandsView& v, const vrm::Pose& ref, const vrm::Pose& head, QuadAt out[3]);   // wheel first, then the hands
}
class HandsDraw {
public:
    static const int kMaxLayers = 3;
    bool Create(const XrFns& f, XrSession ses, ID3D12Device* dev, ID3D12CommandQueue* q, int64_t fmt, std::string* note);   // false: no markers, nothing else affected
    uint32_t Layers(const HandsView& v, const vrm::Pose& ref, const vrm::Pose& head, XrSpace space, const XrCompositionLayerBaseHeader** out);   // valid until the next call
    void Destroy(const XrFns& f, bool gpuIdle);            // before xrDestroySession
private:
    XrSwapchain sc_ = XR_NULL_HANDLE; bool ok_ = false; XrCompositionLayerQuad q_[kMaxLayers] = {};
};
