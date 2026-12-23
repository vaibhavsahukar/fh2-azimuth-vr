// hands_xr.h - Quest Touch controllers through OpenXR actions (grip/aim poses, squeeze, trigger, sticks, buttons, haptics).
// Uses an existing instance + session (created by vrxr.cpp) and resolves its own entry points through the runtime's
// xrGetInstanceProcAddr. No extension needed. XR thread only. Any failure leaves the picture session untouched.
#pragma once
#include <vector>
#include "vrxr_loader.h"
#include "vrxr_math.h"

struct HandSample {
    bool active = false;      // the controller is on and bound
    bool valid = false;       // grip orientation + position valid AND position really tracked
    vrm::Pose grip{{0, 0, 0, 1}, {0, 0, 0}}, aim{{0, 0, 0, 1}, {0, 0, 0}}; bool aimValid = false;   // in the base space (OpenXR axes)
    float squeeze = 0, trigger = 0, sx = 0, sy = 0;
    bool lower = false, upper = false, thumb = false, menu = false;   // X/A, Y/B, stick click, menu (left only)
};
struct HandsSample { bool focused = false; HandSample h[2]; };

class HandsXr {
public:
    // once per session, any time after xrCreateSession (action sets can be attached only once per session)
    bool Create(PFN_xrGetInstanceProcAddr gipa, XrInstance inst, XrSession ses, std::string* err);
    // once per frame after xrBeginFrame. false = nothing usable (also when the session is not focused)
    bool Poll(XrSpace base, XrTime t, HandsSample& out);
    void Haptic(int hand, float amplitude, float seconds);
    void Destroy();           // before xrDestroySession
    bool ok() const { return set_ != XR_NULL_HANDLE && attached_; }
private:
#define HANDS_XR_FNS(F) F(xrStringToPath) F(xrCreateActionSet) F(xrDestroyActionSet) F(xrCreateAction) F(xrSuggestInteractionProfileBindings) \
    F(xrAttachSessionActionSets) F(xrCreateActionSpace) F(xrDestroySpace) F(xrSyncActions) F(xrGetActionStateFloat) F(xrGetActionStateBoolean) \
    F(xrGetActionStateVector2f) F(xrGetActionStatePose) F(xrLocateSpace) F(xrApplyHapticFeedback)
#define HANDS_XR_D(n) PFN_##n n##_ = nullptr;
    HANDS_XR_FNS(HANDS_XR_D)
#undef HANDS_XR_D
    XrSession ses_ = XR_NULL_HANDLE; XrActionSet set_ = XR_NULL_HANDLE; bool attached_ = false;
    XrPath hand_[2] = {};
    XrAction grip_ = XR_NULL_HANDLE, aim_ = XR_NULL_HANDLE, squeeze_ = XR_NULL_HANDLE, trigger_ = XR_NULL_HANDLE, stick_ = XR_NULL_HANDLE,
             lower_ = XR_NULL_HANDLE, upper_ = XR_NULL_HANDLE, thumb_ = XR_NULL_HANDLE, menu_ = XR_NULL_HANDLE, haptic_ = XR_NULL_HANDLE;
    XrSpace gripSp_[2] = {}, aimSp_[2] = {};
};
