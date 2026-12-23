// hands_xr.cpp - see hands_xr.h
#include "hands_xr.h"
#include <cstring>

bool HandsXr::Create(PFN_xrGetInstanceProcAddr gipa, XrInstance inst, XrSession ses, std::string* err) {
    auto fail = [&](const std::string& w) { if (err) *err = w; Destroy(); return false; };
    if (set_ != XR_NULL_HANDLE) return fail("already created");
    if (!gipa || inst == XR_NULL_HANDLE || ses == XR_NULL_HANDLE) return fail("no session");
#define HANDS_XR_G(n) if (XR_FAILED(gipa(inst, #n, (PFN_xrVoidFunction*)&n##_)) || !n##_) return fail("runtime lacks " #n);
    HANDS_XR_FNS(HANDS_XR_G)
#undef HANDS_XR_G
    ses_ = ses;
    XrResult r = XR_SUCCESS;
    auto path = [&](const char* s) { XrPath p = XR_NULL_PATH; XrResult q = xrStringToPath_(inst, s, &p); if (XR_FAILED(q)) r = q; return p; };
    hand_[0] = path("/user/hand/left"); hand_[1] = path("/user/hand/right");
    XrActionSetCreateInfo si = {XR_TYPE_ACTION_SET_CREATE_INFO};
    strcpy_s(si.actionSetName, "driving"); strcpy_s(si.localizedActionSetName, "Driving");
    if (XR_FAILED(r) || XR_FAILED(r = xrCreateActionSet_(inst, &si, &set_))) { set_ = XR_NULL_HANDLE; return fail("xrCreateActionSet: " + std::to_string((int)r)); }
    struct A { XrAction* a; const char* n; const char* loc; XrActionType t; } acts[] = {
        {&grip_, "grip_pose", "Hand", XR_ACTION_TYPE_POSE_INPUT}, {&aim_, "aim_pose", "Pointer", XR_ACTION_TYPE_POSE_INPUT},
        {&squeeze_, "squeeze", "Hold the wheel", XR_ACTION_TYPE_FLOAT_INPUT}, {&trigger_, "trigger", "Throttle and brake", XR_ACTION_TYPE_FLOAT_INPUT},
        {&stick_, "stick", "Stick", XR_ACTION_TYPE_VECTOR2F_INPUT}, {&lower_, "lower_button", "X and A", XR_ACTION_TYPE_BOOLEAN_INPUT},
        {&upper_, "upper_button", "Y and B", XR_ACTION_TYPE_BOOLEAN_INPUT}, {&thumb_, "stick_click", "Stick click", XR_ACTION_TYPE_BOOLEAN_INPUT},
        {&menu_, "menu", "Menu", XR_ACTION_TYPE_BOOLEAN_INPUT}, {&haptic_, "haptic", "Vibration", XR_ACTION_TYPE_VIBRATION_OUTPUT}};
    for (auto& a : acts) {
        XrActionCreateInfo ci = {XR_TYPE_ACTION_CREATE_INFO};
        ci.actionType = a.t; ci.countSubactionPaths = 2; ci.subactionPaths = hand_;
        strcpy_s(ci.actionName, a.n); strcpy_s(ci.localizedActionName, a.loc);
        if (XR_FAILED(r = xrCreateAction_(set_, &ci, a.a))) return fail(std::string("xrCreateAction ") + a.n + ": " + std::to_string((int)r));
    }
    std::vector<XrActionSuggestedBinding> b;
    auto both = [&](XrAction a, const char* tail) { for (const char* h : {"/user/hand/left", "/user/hand/right"}) b.push_back({a, path((std::string(h) + tail).c_str())}); };
    both(grip_, "/input/grip/pose"); both(aim_, "/input/aim/pose"); both(squeeze_, "/input/squeeze/value"); both(trigger_, "/input/trigger/value");
    both(stick_, "/input/thumbstick"); both(thumb_, "/input/thumbstick/click"); both(haptic_, "/output/haptic");
    b.push_back({lower_, path("/user/hand/left/input/x/click")}); b.push_back({lower_, path("/user/hand/right/input/a/click")});
    b.push_back({upper_, path("/user/hand/left/input/y/click")}); b.push_back({upper_, path("/user/hand/right/input/b/click")});
    b.push_back({menu_, path("/user/hand/left/input/menu/click")});
    XrInteractionProfileSuggestedBinding sb = {XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
    sb.interactionProfile = path("/interaction_profiles/oculus/touch_controller");
    sb.countSuggestedBindings = (uint32_t)b.size(); sb.suggestedBindings = b.data();
    if (XR_FAILED(r)) return fail("xrStringToPath: " + std::to_string((int)r));
    if (XR_FAILED(r = xrSuggestInteractionProfileBindings_(inst, &sb))) return fail("xrSuggestInteractionProfileBindings: " + std::to_string((int)r));
    for (int i = 0; i < 2; ++i) {
        XrActionSpaceCreateInfo sp = {XR_TYPE_ACTION_SPACE_CREATE_INFO}; sp.subactionPath = hand_[i]; sp.poseInActionSpace.orientation.w = 1;
        sp.action = grip_; if (XR_FAILED(r = xrCreateActionSpace_(ses, &sp, &gripSp_[i]))) return fail("xrCreateActionSpace: " + std::to_string((int)r));
        sp.action = aim_; if (XR_FAILED(r = xrCreateActionSpace_(ses, &sp, &aimSp_[i]))) return fail("xrCreateActionSpace: " + std::to_string((int)r));
    }
    XrSessionActionSetsAttachInfo ai = {XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO}; ai.countActionSets = 1; ai.actionSets = &set_;
    if (XR_FAILED(r = xrAttachSessionActionSets_(ses, &ai))) return fail("xrAttachSessionActionSets: " + std::to_string((int)r));
    attached_ = true;
    return true;
}

bool HandsXr::Poll(XrSpace base, XrTime t, HandsSample& out) {
    out = {};
    if (!ok()) return false;
    XrActiveActionSet as = {set_, XR_NULL_PATH};
    XrActionsSyncInfo si = {XR_TYPE_ACTIONS_SYNC_INFO}; si.countActiveActionSets = 1; si.activeActionSets = &as;
    if (xrSyncActions_(ses_, &si) != XR_SUCCESS) return false;   // XR_SESSION_NOT_FOCUSED is a success code but gives no input
    out.focused = true;
    for (int i = 0; i < 2; ++i) {
        HandSample& h = out.h[i];
        XrActionStateGetInfo gi = {XR_TYPE_ACTION_STATE_GET_INFO}; gi.subactionPath = hand_[i];
        auto f = [&](XrAction a) { gi.action = a; XrActionStateFloat s = {XR_TYPE_ACTION_STATE_FLOAT}; return XR_SUCCEEDED(xrGetActionStateFloat_(ses_, &gi, &s)) && s.isActive ? s.currentState : 0.f; };
        auto k = [&](XrAction a) { gi.action = a; XrActionStateBoolean s = {XR_TYPE_ACTION_STATE_BOOLEAN}; return XR_SUCCEEDED(xrGetActionStateBoolean_(ses_, &gi, &s)) && s.isActive && s.currentState; };
        auto loc = [&](XrSpace sp, vrm::Pose& p) {
            XrSpaceLocation l = {XR_TYPE_SPACE_LOCATION};
            const XrSpaceLocationFlags need = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_POSITION_TRACKED_BIT;
            if (XR_FAILED(xrLocateSpace_(sp, base, t, &l)) || (l.locationFlags & need) != need) return false;
            p = {{l.pose.orientation.x, l.pose.orientation.y, l.pose.orientation.z, l.pose.orientation.w}, {l.pose.position.x, l.pose.position.y, l.pose.position.z}};
            return true;
        };
        gi.action = grip_; XrActionStatePose ps = {XR_TYPE_ACTION_STATE_POSE};
        h.active = XR_SUCCEEDED(xrGetActionStatePose_(ses_, &gi, &ps)) && ps.isActive;
        if (!h.active) continue;
        h.valid = loc(gripSp_[i], h.grip); h.aimValid = loc(aimSp_[i], h.aim);
        h.squeeze = f(squeeze_); h.trigger = f(trigger_);
        gi.action = stick_; XrActionStateVector2f v = {XR_TYPE_ACTION_STATE_VECTOR2F};
        if (XR_SUCCEEDED(xrGetActionStateVector2f_(ses_, &gi, &v)) && v.isActive) { h.sx = v.currentState.x; h.sy = v.currentState.y; }
        h.lower = k(lower_); h.upper = k(upper_); h.thumb = k(thumb_); h.menu = i == 0 && k(menu_);
    }
    return true;
}

void HandsXr::Haptic(int hand, float amplitude, float seconds) {
    if (!ok() || hand < 0 || hand > 1) return;
    XrHapticActionInfo hi = {XR_TYPE_HAPTIC_ACTION_INFO}; hi.action = haptic_; hi.subactionPath = hand_[hand];
    XrHapticVibration v = {XR_TYPE_HAPTIC_VIBRATION}; v.amplitude = amplitude < 0 ? 0 : amplitude > 1 ? 1 : amplitude;
    v.duration = (XrDuration)(seconds * 1e9); v.frequency = XR_FREQUENCY_UNSPECIFIED;
    xrApplyHapticFeedback_(ses_, &hi, (const XrHapticBaseHeader*)&v);
}

void HandsXr::Destroy() {
    for (int i = 0; i < 2; ++i) for (XrSpace* s : {&gripSp_[i], &aimSp_[i]}) { if (*s != XR_NULL_HANDLE && xrDestroySpace_) xrDestroySpace_(*s); *s = XR_NULL_HANDLE; }
    if (set_ != XR_NULL_HANDLE && xrDestroyActionSet_) xrDestroyActionSet_(set_);   // destroys its actions too
    set_ = XR_NULL_HANDLE; attached_ = false; ses_ = XR_NULL_HANDLE;
    grip_ = aim_ = squeeze_ = trigger_ = stick_ = lower_ = upper_ = thumb_ = menu_ = haptic_ = XR_NULL_HANDLE;
}
