// hands.h - the small surface vrxr.cpp / core.cpp call (integration points: docs\hands.md). Off unless hands.ini has hands=1.
#pragma once
#include "hands_xr.h"
#include "hands_input.h"
#include <string>

struct HandsView { bool valid, padMode; int show; vrm::Pose hand[2]; bool handValid[2], held[2]; double angle; hands::WheelCfg wheel; };   // seat space (LH), for drawing

void HandsInit(const std::wstring& iniPath, HandsLogFn log);   // core.cpp DoInit, after MH_Initialize; no-op with hands=0
bool HandsEnabled();
void HandsSessionCreated(PFN_xrGetInstanceProcAddr gipa, XrInstance inst, XrSession ses);   // vrxr.cpp, after xrCreateSession
// XR thread, once per frame after the head pose was located. ref = the recentre reference (g_ref) in `base`; menu = no live driving camera
void HandsFrame(XrSpace base, XrTime t, const vrm::Pose& ref, bool haveRef, bool menu, double nowSec);
void HandsSessionEnding();     // vrxr.cpp teardown, before xrDestroySession (safe to call when nothing was created)
void HandsPoll();              // hotkey thread (VrPoll): settings reload once a second, virtual pad
void HandsRequestCalibrate();  // next frame with both hands tracked: wheel = hands at 9 and 3 o'clock, saved to hands.ini
int HandsTakeCombo();          // hotkey thread: a button combination held since the last call (hands::Combo), 0 = none
HandsView HandsGetView();
