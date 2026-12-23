// hands_input.h - puts a hands::Pad into the gamepad the host (azimuth.exe) reads through Windows.Gaming.Input.
// OFF unless HandsInputInstall() is called, and then a pure pass-through unless enabled AND the last HandsInputPublish is
// younger than kHandsStaleMs. Real pad present: its reading is merged (hands::MergePads). No real pad: one virtual pad is
// announced to the host. Only calls coming from the host exe itself are changed. See docs\hands.md.
#pragma once
#include "hands_wheel.h"
struct IUnknown;

constexpr double kHandsStaleMs = 100;
typedef void (*HandsLogFn)(const char* fmt, ...);

bool HandsInputInstall(HandsLogFn log);        // after MH_Initialize, before the host's first pad access (init thread)
bool HandsInputAttach(IUnknown* gamepadStatics);   // called by the hook with the host's IGamepadStatics; tests call it directly
void HandsInputEnable(bool on);                // off: the real pad, untouched; an announced virtual pad stays, at rest
void HandsInputPublish(const hands::Pad& p);   // XR thread, every frame
bool HandsInputReal(hands::Pad& p);          // XR thread: the real pad as the host last read it, before any merging; false: none in the last 0.5 s
void HandsInputPump();                         // hotkey thread, a few times per second: announces the virtual pad when needed
struct HandsInputStats { bool installed, attached, hostHandler, readingHooked, virtualAdded; int realPads; unsigned long long reads, merged, stale, faults; double rumbleLow, rumbleHigh; };
HandsInputStats HandsInputGetStats();
