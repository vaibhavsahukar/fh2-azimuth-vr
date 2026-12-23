// vrxr.cpp - Phase 9: OpenXR inside the game process (first real VR milestone: head-tracked, mono image per eye).
//
// Safe by default: nothing happens until the event Local\vrhook_vr_<pid> or Shift+F4. Local\vrhook_vroff_<pid>, a second
// Shift+F4 or F4 tear it down and return the game to normal (F4 ALL OFF). Recentre: Local\vrhook_recentre_<pid> or
// Shift+F3. Wide (HMD fov rendered by the game through the eye rewrite + F3 wide culling): Local\vrhook_vrwide_<pid> or
// Shift+F5. Optional settings in vr.ini (see docs\vr.md). If no headset/session is available: logged, nothing done.
// Debug dump of the copied back buffer + the eye image after our copy: Local\vrhook_vrdump_<pid> (logs\vrdump-*).
//
// Phase 9b (2026-12-20) frame pipeline, decoupled from the game's GPU timeline:
//   Present thread (VrOnPresentPre, right before the host's Present): scaled copy of the back buffer into one of 3 SLOTS
//     (our own textures, eye-image sized) on the swap chain's queue (Q3 under Azimuth: ordered after the host's own
//     back-buffer copy, which waits for the game's frame on the GPU), plus the slot's metadata: the head pose that frame
//     was rendered with (frame tag), its projection, the window number. No OpenXR call on this thread any more.
//   XR thread: own pace (xrWaitFrame). Each display frame: head pose at the predicted display time -> pose block (the game
//     renders with it); then the NEWEST slot whose copy has COMPLETED on the GPU (fence) is copied into the OpenXR
//     swapchain image on OUR OWN high-priority queue (the session's binding queue), and submitted with ITS pose and fov.
//     When no new game frame is complete, the previous image is re-submitted with its own pose (world-locked; the
//     compositor re-projects rotation every refresh). The compositor therefore never waits for the game's GPU work.
//   Frame tag = which pose block a presented frame was rendered with. The lag between the window whose camera (b2) we saw
//     and the Present that shows it is MEASURED from the host's own fences (lag=auto): the Wait the swap chain's queue
//     issues before its copy is matched to the Signal on the render queue that satisfies it; the render queue's last
//     window with camera binds before that Signal is the window whose picture is copied. lag 0 = the current window: its
//     main b2 is read at Present time (CamPeekMainView), before the real Present.
#include "capture.h"
#include "vrpose.h"
#include "vrxr_loader.h"
#include "vrxr_math.h"
#include "vrcopy.h"
#include "vrcompose.h"
#include "vrmenu.h"
#include "vrmatch.h"
#include "hands.h"
#include "hands_draw.h"
#include "modstatus.h"
#include "vrsteady.h"
#include <cmath>
using namespace vrm;

extern std::wstring g_logsDir;
void GameCycleF3Off(const char* why);

// ================================================================ settings (vr.ini, optional; read at each start)
struct VrCfg {
    int lag = -1;              // -1 auto (measured from the host's fences; 0 until measured), else fixed Present windows
    bool autorevert = false;   // false: the 40 s test auto-revert is suspended while VR is on
    int crop = 0;              // 0 auto (fit by aspect), 1 full back buffer, 2 manual rectangle
    float rect[4] = {0, 0, 1, 1};
    bool wide = kMod;          // start in wide mode
    bool decode = true;        // back buffer holds sRGB-encoded SDR values
    double scale = 1.0;        // eye image size = recommended * scale
    double fakeRb = 1.3, fakeHz = 72, fakeLose = 0;   // fakelose (test backend only): the session is lost that many seconds after the start, the next two reconnects fail
    int fakeNoHead = 0;        // tests: the first n looks of the fake backend find no headset
    bool autoStart = true;     // packaged mod: VR starts by itself when the game draws its 3D camera
    double predictMs = 0;      // extra head-pose prediction for the game (ms beyond the runtime's predicted display time)
    // vrhook_st: stereo by depth reprojection (docs\vr.md "Phase 10")
    bool stereo = !kMod;       // synthesise left/right eyes from the game's picture + its depth; false = mono (both eyes the same picture)
    int depthEnc = -1;         // -1 auto (probe), 0 reversed-Z device depth, 1 linear view z
    double zNear = 0.1, zFar = 50000;   // the game's projection (b2, verified): reversed-Z device depth -> metres
    double zMin = kMod ? 0.6 : 0.25;        // nearest distance the reprojection handles (m); nearer is treated as this distance
    int steps = 48;            // march steps per pixel
    double ipd = 0;            // 0 = the runtime's eye positions; else metres (both eyes +-ipd/2)
    double stereoScale = 1.0;  // multiplies the eye separation (1 = real scale)
    bool alt = kMod;           // vrhook_st4: stereo=alt - the game renders the left and the right eye in turn (no depth warp)
    LayerCfg lay;              // vrhook_st4: how the picture is handed to the compositor (vrlayer.h); re-read while VR runs
    // vrhook_st6
    int menu = -1;             // menus on a flat screen: -1 auto (read from the game), 0 never, 1 always
    double menuDist = 2.0, menuWidth = 2.6;   // m
    double hudDeg = kMod ? 66 : 0, hudDist = 2.0;        // wide mode: the HUD fills this horizontal angle (0 = where the game puts it), seen at this distance (m)
    bool nativeProj = true;    // wide mode: the game's own camera gets the wide frustum (0 = st5: 120 deg camera, only the main view constants rewritten)
    bool motionBlur = false;   // false: the game's motion vectors are cleared, so its blur pass has nothing to smear
    bool eyeCap = true;        // eye image no larger than the game's back buffer per dimension (more pixels than the source add only cost)
};
static VrCfg g_cfg;
static std::wstring g_iniPath; static FILETIME g_iniTime = {};
static FILETIME IniTime() { WIN32_FILE_ATTRIBUTE_DATA a = {}; GetFileAttributesExW(g_iniPath.c_str(), GetFileExInfoStandard, &a); return a.ftLastWriteTime; }
static std::string LayText(const VrCfg& c) {
    return Fmt("stereo %s, wide %d, stereoscale %.2f, layer=%s, testpattern %d, swapeyes %d, samerect %d, window %.2f m, monodist %.2f m, quaddist %.2f m, menu %s (%.2f m wide at %.2f m), hud %.0f deg at %.1f m, motionblur %d, nativeproj %d", c.alt ? "ALT (alternate eyes)" : c.stereo ? "1 (depth)" : "0 (mono)", c.wide, c.stereoScale, LayerName(c.lay.mode), c.lay.pattern,
               c.lay.swapEyes, c.lay.sameRect, c.lay.window, c.lay.monoDist, c.lay.quadDist, c.menu < 0 ? "auto" : c.menu ? "ALWAYS flat" : "0", c.menuWidth, c.menuDist, c.hudDeg, c.hudDist, c.motionBlur, c.nativeProj);
}
static bool ReadCfg() {   // false: no file
    g_cfg = VrCfg();
    std::wstring root = g_logsDir.substr(0, g_logsDir.find_last_of(L'\\'));
    std::wstring path = root + (kMod ? L"\\settings.ini" : L"\\vr.ini");
    wchar_t alt[MAX_PATH] = {};   // self-tests only: another ini, so that they do not depend on the user's settings
    if (GetEnvironmentVariableW(L"VRHOOK_INI", alt, MAX_PATH) - 1 < MAX_PATH - 1) path = alt;
    g_iniPath = path; g_iniTime = IniTime();
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) { Logf("VR: no %ls - defaults (stereo 1, depth auto, lag auto, autorevert 0, crop auto, wide 0, decode 1, scale 1, predictms 0)", kMod ? L"settings.ini (then: wide 1, stereo alt, hud 66)" : path.c_str()); return false; }
    const std::wstring shown = kMod ? L"settings.ini" : path;   // no folder names in the mod's log
    static char buf[16384]; memset(buf, 0, sizeof(buf)); DWORD got = 0; ReadFile(f, buf, sizeof(buf) - 1, &got, nullptr); CloseHandle(f);
    char* ctx = nullptr;
    for (char* line = strtok_s(buf, "\r\n", &ctx); line; line = strtok_s(nullptr, "\r\n", &ctx)) {
        char* sc = strchr(line, ';'); if (sc) *sc = 0;
        char key[32] = {}, val[96] = {};
        if (sscanf_s(line, " %31[^= ] = %95[^\n]", key, (unsigned)sizeof(key), val, (unsigned)sizeof(val)) != 2) continue;
        if (!strcmp(key, "lag")) g_cfg.lag = !strncmp(val, "auto", 4) ? -1 : std::max(0, std::min(8, atoi(val)));
        else if (!strcmp(key, "autorevert")) g_cfg.autorevert = atoi(val) != 0;
        else if (!strcmp(key, "fakenohead")) g_cfg.fakeNoHead = atoi(val);
        else if (!strcmp(key, "autostart")) g_cfg.autoStart = atoi(val) != 0;
        else if (!strcmp(key, "wide")) g_cfg.wide = atoi(val) != 0;
        else if (!strcmp(key, "decode")) g_cfg.decode = atoi(val) != 0;
        else if (!strcmp(key, "scale")) g_cfg.scale = std::max(0.25, std::min(2.0, atof(val)));
        else if (!strcmp(key, "fakelose")) g_cfg.fakeLose = atof(val);
        else if (!strcmp(key, "fakerb")) g_cfg.fakeRb = atof(val);
        else if (!strcmp(key, "fakehz")) g_cfg.fakeHz = std::max(10.0, std::min(144.0, atof(val)));
        else if (!strcmp(key, "predictms")) g_cfg.predictMs = std::max(0.0, std::min(100.0, atof(val)));
        else if (!strcmp(key, "stereo")) { g_cfg.alt = !strncmp(val, "alt", 3); g_cfg.stereo = !g_cfg.alt && atoi(val) != 0; }
        else if (!strcmp(key, "depth")) g_cfg.depthEnc = !strncmp(val, "device", 6) ? 0 : !strncmp(val, "linear", 6) ? 1 : -1;
        else if (!strcmp(key, "znear")) g_cfg.zNear = std::max(0.001, atof(val));
        else if (!strcmp(key, "zfar")) g_cfg.zFar = std::max(1.0, atof(val));
        else if (!strcmp(key, "zmin")) g_cfg.zMin = std::max(0.05, std::min(10.0, atof(val)));
        else if (!strcmp(key, "steps")) g_cfg.steps = std::max(8, std::min(128, atoi(val)));
        else if (!strcmp(key, "ipd")) g_cfg.ipd = std::max(0.0, std::min(0.1, atof(val)));
        else if (!strcmp(key, "stereoscale")) g_cfg.stereoScale = std::max(0.0, std::min(3.0, atof(val)));
        else if (!strcmp(key, "layer")) g_cfg.lay.mode = !strncmp(val, "quad2", 5) ? LM_QUAD2 : !strncmp(val, "quad", 4) ? LM_QUAD : !strncmp(val, "proj", 4) ? LM_PROJ : LM_NATIVE;
        else if (!strcmp(key, "testpattern")) g_cfg.lay.pattern = atoi(val) != 0;
        else if (!strcmp(key, "swapeyes")) g_cfg.lay.swapEyes = atoi(val) != 0;
        else if (!strcmp(key, "samerect")) g_cfg.lay.sameRect = atoi(val) != 0;
        else if (!strcmp(key, "window")) g_cfg.lay.window = std::max(0.0, std::min(20.0, atof(val)));
        else if (!strcmp(key, "monodist")) g_cfg.lay.monoDist = std::max(0.0, std::min(100.0, atof(val)));
        else if (!strcmp(key, "quaddist")) g_cfg.lay.quadDist = std::max(0.3, std::min(20.0, atof(val)));
        else if (!strcmp(key, "menu")) g_cfg.menu = !strncmp(val, "auto", 4) ? -1 : atoi(val) != 0;
        else if (!strcmp(key, "menudist")) g_cfg.menuDist = std::max(0.5, std::min(20.0, atof(val)));
        else if (!strcmp(key, "menuwidth")) g_cfg.menuWidth = std::max(0.3, std::min(30.0, atof(val)));
        else if (!strcmp(key, "hud")) g_cfg.hudDeg = atof(val) > 0 ? std::max(20.0, std::min(120.0, atof(val))) : 0;
        else if (!strcmp(key, "huddist")) g_cfg.hudDist = std::max(0.5, std::min(100.0, atof(val)));
        else if (!strcmp(key, "nativeproj")) g_cfg.nativeProj = atoi(val) != 0;
        else if (!strcmp(key, "motionblur")) g_cfg.motionBlur = atoi(val) != 0;
        else if (!strcmp(key, "eyecap")) g_cfg.eyeCap = atoi(val) != 0;
        else if (!strcmp(key, "crop")) {
            if (!strncmp(val, "auto", 4)) g_cfg.crop = 0;
            else if (!strncmp(val, "full", 4)) g_cfg.crop = 1;
            else if (sscanf_s(val, "%f %f %f %f", &g_cfg.rect[0], &g_cfg.rect[1], &g_cfg.rect[2], &g_cfg.rect[3]) == 4) g_cfg.crop = 2;
        }
    }
    Logf("VR: %ls: stereo %d (depth %s, znear %g zfar %g, zmin %.2f m, steps %d, ipd %s, stereoscale %.2f)", shown.c_str(), g_cfg.stereo, g_cfg.depthEnc < 0 ? "auto" : g_cfg.depthEnc ? "linear" : "device",
         g_cfg.zNear, g_cfg.zFar, g_cfg.zMin, g_cfg.steps, g_cfg.ipd > 0 ? Fmt("%.4f m", g_cfg.ipd).c_str() : "runtime", g_cfg.stereoScale);
    Logf("VR: %ls: lag %s, autorevert %d, crop %s (%.3f %.3f %.3f %.3f), wide %d, decode %d, scale %.2f, predictms %.1f", shown.c_str(),
         g_cfg.lag < 0 ? "auto" : Fmt("%d (fixed)", g_cfg.lag).c_str(), g_cfg.autorevert,
         g_cfg.crop == 0 ? "auto" : g_cfg.crop == 1 ? "full" : "manual", g_cfg.rect[0], g_cfg.rect[1], g_cfg.rect[2], g_cfg.rect[3], g_cfg.wide, g_cfg.decode, g_cfg.scale, g_cfg.predictMs);
    Logf("VR: display settings (re-read while VR runs, no restart needed): %s", LayText(g_cfg).c_str());
    return true;
}
std::atomic<bool> g_vrFx{false}, g_vrNoBlur{false};
static std::atomic<float> g_hudDeg{0}, g_hudDist{2};   // copies for the game's render thread
static void PublishFx() { g_hudDeg = (float)g_cfg.hudDeg; g_hudDist = (float)g_cfg.hudDist; g_vrNoBlur = !g_cfg.motionBlur; }
// packaged mod: XR thread -> status for the launcher; the user's own wishes
static std::atomic<uint32_t> g_why{MW_NONE};
static std::atomic<bool> g_userFlat{false}, g_steadyCancel{false};
static SteadyHead g_steady; static bool g_worn = false;   // XR thread
static std::atomic<bool> g_wantWide{false};   // vr.ini wide / key / event; the hotkey thread (VrPoll) makes it so
// XR thread, once a second: vr.ini saved -> take over the display settings (the rest needs a VR restart)
static void ReloadCfg() {
    FILETIME t = IniTime();
    if (g_iniPath.empty() || !CompareFileTime(&t, &g_iniTime)) return;
    VrCfg old = g_cfg;
    if (!ReadCfg()) { g_cfg = old; return; }   // the editor is just replacing the file: try again
    VrCfg n = g_cfg; g_cfg = old;
    g_cfg.lay = n.lay; g_cfg.stereo = n.stereo; g_cfg.alt = n.alt; g_cfg.stereoScale = n.stereoScale; g_cfg.zMin = n.zMin; g_cfg.ipd = n.ipd; g_cfg.steps = n.steps;
    g_cfg.menu = n.menu; g_cfg.menuDist = n.menuDist; g_cfg.menuWidth = n.menuWidth; g_cfg.hudDeg = n.hudDeg; g_cfg.hudDist = n.hudDist; g_cfg.motionBlur = n.motionBlur; g_cfg.nativeProj = n.nativeProj; PublishFx();
    if (n.wide != old.wide) { g_cfg.wide = n.wide; g_wantWide = n.wide; }
    if (n.stereo != old.stereo) StArm(n.stereo);
    Logf("VR: vr.ini changed -> now active: %s", LayText(g_cfg).c_str());
}

// ================================================================ state
enum { VS_OFF, VS_STARTING, VS_RUNNING, VS_STOPPING };
static const char* kVsName[] = {"off", "starting", "running", "stopping"};
static std::atomic<int> g_vs{VS_OFF};
static std::atomic<bool> g_stopReq{false}, g_recentreReq{false}, g_wide{false}, g_fake{false}, g_threadEnded{false}, g_sessionLive{false}, g_ran{false};
static HANDLE g_xrThread = nullptr; static bool g_userOff = false;   // the player switched VR off: no automatic start
static HANDLE g_evOn = nullptr, g_evOff = nullptr, g_evRecentre = nullptr, g_evWide = nullptr, g_evDepth = nullptr, g_evWheelCal = nullptr;
static bool g_weChan = false, g_weEye = false, g_weF3 = false;   // game-side modes WE switched on (hotkey thread only)

static SRWLOCK g_scLock = SRWLOCK_INIT;
static void* g_gameSc = nullptr; static ID3D12CommandQueue* g_gameQ = nullptr;   // the queue is AddRef'd (lives as long as the game)

// copy side (Present thread under g_copyLock)
static SRWLOCK g_copyLock = SRWLOCK_INIT;
static std::atomic<bool> g_copyOn{false};
static VrCopier* g_copier = nullptr;
static uint32_t g_eyeW = 0, g_eyeH = 0;
static int g_acquired = -1; static bool g_waited = false;   // XR thread only
// OpenXR objects
static XrRuntimeLib g_rt; static bool g_rtLoaded = false; static XrFns g_f;
static XrInstance g_inst = XR_NULL_HANDLE; static XrSession g_ses = XR_NULL_HANDLE; static XrSpace g_local = XR_NULL_HANDLE, g_viewSp = XR_NULL_HANDLE;
static XrSwapchain g_swap = XR_NULL_HANDLE;
// fake backend (vrtest5 only: event Local\vrhook_vrfake_<pid> exists at start): one plain D3D12 texture as the "image"
static ID3D12Resource* g_fakeImg = nullptr; static ID3D12Resource* g_fakeRb = nullptr;
static D3D12_PLACED_SUBRESOURCE_FOOTPRINT g_rbFp = {};

// reference pose and the pose ring (XR thread writes, Present thread reads)
static SRWLOCK g_ringLock = SRWLOCK_INIT;
static Pose g_ref = {{0, 0, 0, 1}, {0, 0, 0}}; static bool g_haveRef = false;
struct PoseRec { uint32_t seq; Pose head; double tan[4]; bool wide; int64_t xrTime; int64_t qpc; double eyeX[2]; Pose viewRel[2]; double viewTan[2][4]; };   // eyeX: eye offsets along the head's x axis (m, XR)   // xrTime: display time the head was predicted for (ns)
static PoseRec g_ring[256]; static uint32_t g_lastSeq = 0; static PoseRec g_lastRec = {};
// vrhook_st6: flat screen for menus. g_flat is decided by the XR thread; the screen stands where the head was when it came up
static std::atomic<bool> g_flat{false}; static std::atomic<int64_t> g_flatQpc{0};   // time of the last change
static Pose g_flatPose = {{0, 0, 0, 1}, {0, 0, 0}};   // g_ringLock
static std::atomic<int64_t> g_camQpc{0}, g_presQpc{0}; static std::atomic<uint32_t> g_sigSince{0};   // st7: last submission with the main camera; last Present; render queue signals since that submission
static std::atomic<bool> g_driving{false};   // the main camera travels like a car (vrmenu::Motion)
static bool g_noCam = false, g_menuTold = false;
static vrmenu::Switch g_flatSw; static int g_menuMode = 0; static bool g_menuKnown = false;   // XR thread
bool VrFlat() { return g_flat.load(std::memory_order_relaxed); }
static double g_eyeTan[2][4] = {};   // headset per-eye tangents (last xrLocateViews), under g_ringLock
// views the game rendered with (game thread) and the main view seen per Present window (Present thread)
static SRWLOCK g_appLock = SRWLOCK_INIT;
typedef vrmatch::View Applied;
static Applied g_app[64]; static uint32_t g_appN = 0;
struct Rendered { uint32_t frame, seq; bool matched, approx; double xs, ys; int eye; };
static Rendered g_rend[32];
static double g_lastXs = 0, g_lastYs = 0;
// one copied game frame (Present thread -> slot -> XR thread)
struct Published { bool valid; uint64_t n; Pose pose; double tan[4]; bool tagged, approx, screen; uint32_t seq, frame; int lag; int64_t poseXrTime, poseQpc, copyQpc;
                   bool stereo; double eyeX[2]; uint64_t cap; Pose viewRel[2]; double viewTan[2][4]; bool wide, unresolved; /* wide: tan = the headset frustum; unresolved: identity still to be confirmed by the render queue's Signal */ int eye; /* alternate-eye frame, rendered from eye 0 / 1; -1 = both */ double dist; /* screen: metres */ };   // stereo: each eye synthesised at pose * (eyeX, 0, 0)

// slots: the game frames copied at Present (written on the swap chain's queue, read on our queue)
static const int kSlots = 3;
struct Slot { ID3D12Resource* tex; bool writing, reading, ready; UINT64 copyValue, readValue; Published meta; };
static SRWLOCK g_slotLock = SRWLOCK_INIT;
static Slot g_slot[kSlots] = {};
static int g_lastWritten = -1; static uint64_t g_pubN = 0;
static std::atomic<uint64_t> g_shownN{0};
static Published g_shown = {};   // XR thread: the frame currently submitted as the layer
// our queue (session binding queue) and its blit list
static ID3D12CommandQueue* g_xq = nullptr; static ID3D12Fence* g_xFence = nullptr; static UINT64 g_xValue = 0;
static ID3D12CommandAllocator* g_xAlloc[3] = {}; static UINT64 g_xAllocV[3] = {}; static ID3D12GraphicsCommandList* g_xList = nullptr;

// statistics
struct VrStats {
    std::atomic<uint64_t> xrFrames{0}, layers{0}, emptyNoFrame{0}, emptyNoRender{0}, copies{0}, busy{0}, slotBusy{0}, waitTimeout{0}, lockBusy{0}, tagged{0}, approx{0}, untagged{0},
        poseWrites{0}, poseInvalid{0}, appliedMatched{0}, appliedMiss{0}, newFrames{0}, repeats{0}, dropped{0}, blitFail{0}, peekHit{0}, peekMiss{0}, peekAgree{0}, peekDisagree{0},
        stereoFrames{0}, monoOff{0}, monoNoSource{0}, monoNoCapture{0}, monoStale{0}, monoEnc{0}, capPairedWait{0}, capPending{0}, capLatest{0}, altEye0{0}, altEye1{0}, altUntagged{0}, altPairs{0}, altSingle{0},
        idWait{0}, idPending{0}, idConfirmed{0}, idCorrected{0}, idNewest{0}, dropMixed{0}, dropUnmatched{0}, wideFrames{0}, flatFrames{0}, dropSwitch{0}, oldPose{0};
    std::atomic<uint64_t> hudPasses{0}, blurClears{0};
    std::atomic<int64_t> copyUsMax{0}, copyUsSum{0};
    // XR thread only
    uint64_t old[vrmatch::OLD_COUNT] = {}; double winSum = 0; uint64_t winN = 0;   // st7: layers shown with a pose older than 250 ms, by reason; age since the last report
    double ageSum = 0, ageMax = 0; uint64_t ageN = 0;                 // layer pose age at display (ms)
    double latSum = 0, latMax = 0; uint64_t latN = 0;                 // pose written -> frame copied at Present (ms)
    double waitDtSum = 0, waitDtMax = 0; uint64_t waitDtN = 0; int64_t period = 0;   // xrWaitFrame interval, predictedDisplayPeriod
};
static VrStats g_st;

bool VrSuppressAutoRevert() {   // the whole time VR is on (also while the headset is off the face / session not focused)
    int s = g_vs.load();
    return (s == VS_RUNNING || s == VS_STARTING) && !g_cfg.autorevert;
}
std::string VrStateText() {
    return Fmt("VR %s%s%s%s", kVsName[g_vs.load() & 3], g_fake.load() ? " (FAKE backend)" : "", g_wide.load() ? ", wide" : "",
               VrSuppressAutoRevert() ? ", auto-revert suspended" : "");
}

// ================================================================ frame-lag measurement from the host's fences
// render queue = the queue whose ECLs carry camera (b2) binds; per Signal on it: the last window with camera binds.
// Wait on the swap chain's queue = what the host's back-buffer copy depends on. Matching Wait(f, v) to the first
// Signal(f, >= v) on the render queue gives the window whose picture the copy sees -> lag = present window - that window.
static std::atomic<bool> g_measOn{false};
static std::atomic<void*> g_renderQ{nullptr};
static std::atomic<uint32_t> g_lastB2Win{0};
static SRWLOCK g_measLock = SRWLOCK_INIT;
// vrhook_st5: what the game frame being submitted was rendered with, in the render queue's submission order. A Signal of that
// queue closes it over everything before; the picture a Present shows is the one its host Wait waited for, so
// Present -> Wait -> Signal -> camera is exact, whatever side of the Present the game's submissions fall on.
struct FrameId { uint64_t n; bool any, matched, conflict; uint32_t seq; int eye; uint32_t nWide, nGame; double tan[4], xs, ys; };
static FrameId g_curId = {};                                     // g_measLock
static FrameId g_winId[64]; static uint32_t g_winIdWin[64];      // per window, once its Wait is satisfied
struct SigRec { void* fence; uint64_t value; uint32_t b2Win; uint64_t cap; FrameId id; };   // cap: depth captures submitted before this Signal (vrhook_st)
static SigRec g_sig[512]; static uint32_t g_sigN = 0;
struct WaitRec { void* fence; uint64_t value; uint32_t win; bool known; };
static WaitRec g_pend[64]; static uint32_t g_pendN = 0;
static int g_winLag[64]; static uint32_t g_winLagFrame[64];   // per window: smallest measured lag (-1 none)
static uint32_t g_lagHist[6] = {}, g_lagNone = 0, g_waitsSeen = 0, g_waitsOther = 0; static uint32_t g_finalisedUpTo = 0;
static std::atomic<int> g_autoLag{-1};   // -1 not measured yet
static std::atomic<uint64_t> g_pendAgree{0}, g_pendDisagree{0};
static uint64_t g_usedCap[64]; static uint32_t g_usedWin[64];   // per window: capture used while the host's wait was not signalled yet (checked when the Signal arrives)
static uint64_t g_winCap[64]; static uint32_t g_winCapWin[64];   // per window: the depth capture its picture belongs to (via the satisfied Signal)
static void NoteCap(uint32_t win, uint64_t cap) { uint32_t i = win % 64;
    if (g_usedWin[i] == win && g_usedCap[i]) { if (StCaptureGen(g_usedCap[i]) == StCaptureGen(cap)) g_pendAgree++; else g_pendDisagree++; g_usedCap[i] = 0; }
    if (g_winCapWin[i] != win || cap > g_winCap[i]) { g_winCapWin[i] = win; g_winCap[i] = cap; } }   // g_measLock held
static int g_autoLagLogged = -2;

static void NoteLag(uint32_t win, int lag) {   // g_measLock held
    uint32_t i = win % 64;
    if (g_winLagFrame[i] != win) { g_winLagFrame[i] = win; g_winLag[i] = -1; }
    if (lag >= 0 && (g_winLag[i] < 0 || lag < g_winLag[i])) g_winLag[i] = lag;
}
static void NoteId(uint32_t win, const FrameId& id) { uint32_t i = win % 64; if (g_winIdWin[i] != win || id.n > g_winId[i].n) { g_winIdWin[i] = win; g_winId[i] = id; } }   // g_measLock held
static void ConfirmSlot(uint32_t win);
static double QpcToMs(int64_t d) { static int64_t f = [] { LARGE_INTEGER x; QueryPerformanceFrequency(&x); return x.QuadPart; }(); return (double)d * 1000.0 / (double)f; }
void VrNoteSubmitted(const VrSubView* v, int n) {
    if (!g_measOn.load(std::memory_order_relaxed) || n <= 0) return;
    int m = -1; bool conflict = false, unmatched = false;
    for (int i = 0; i < n; ++i) {
        if (!v[i].id.matched) { unmatched = true; if (v[i].id.ambiguous) conflict = true; continue; }
        if (m >= 0 && v[i].id.eye != v[m].id.eye) conflict = true;
        if (m < 0 || (int32_t)(v[i].id.seq - v[m].id.seq) > 0) m = i;
    }
    if (m >= 0 && v[m].id.eye >= 0 && unmatched) conflict = true;
    { LARGE_INTEGER t; QueryPerformanceCounter(&t); g_camQpc = t.QuadPart; g_sigSince = 0;
      static vrmenu::Motion mo; mo.Update(v[0].pos, QpcToMs(t.QuadPart)); g_driving = mo.driving; }
    if (!g_sessionLive.load(std::memory_order_relaxed)) return;   // no headset session (headset off, reconnecting): we write no views, nothing to compare
    {
        SrwX lk(&g_measLock);
        FrameId& c = g_curId;
        bool sameFrame = c.any && m >= 0 && c.matched && c.seq == v[m].id.seq && c.eye == v[m].id.eye;
        if (!sameFrame) { uint64_t k = c.n; c = {}; c.n = k + 1; c.any = true; c.eye = -1; }
        if (m >= 0) { c.matched = true; c.seq = v[m].id.seq; c.eye = v[m].id.eye; }
        c.conflict |= conflict;
        for (int i = 0; i < n; ++i) {
            if (v[i].proj == 1) { c.nWide++; for (int k = 0; k < 4; ++k) c.tan[k] = v[i].tan[k]; } else c.nGame++;
            c.xs = v[i].xs; c.ys = v[i].ys;
        }
    }
    if (m < 0 || conflict) {   // diagnostics, rate limited
        static double last = -10; static uint32_t cnt = 0; ++cnt; double now = NowSec();
        if (now - last > 3) { last = now; const VrSubView& b = v[0];
            Logf("VR frame identity: %s in a submission with %d main camera copies (%u such submissions so far): position %.3f %.3f %.3f forward %.4f %.4f %.4f is %.4f m / %.3f deg from the nearest view we wrote (seq %u, eye %d); %s",
                 conflict ? "CONFLICTING cameras" : "no view of ours", n, cnt, b.pos[0], b.pos[1], b.pos[2], b.fwd[0], b.fwd[1], b.fwd[2], b.id.dist, b.id.deg, b.id.seq, b.id.eye, GameViewText().c_str()); }
    }
}
void VrOnRenderEcl(void* q) {
    if (!g_measOn.load(std::memory_order_relaxed)) return;
    g_renderQ.store(q, std::memory_order_relaxed);
    g_lastB2Win.store(g_frame.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
}
void VrOnQueueSignal(void* q, void* f, uint64_t v) {
    if (!g_measOn.load(std::memory_order_relaxed) || q != g_renderQ.load(std::memory_order_relaxed)) return;
    g_sigSince++;
    uint32_t done[64]; int nd = 0;
    {
    SrwX lk(&g_measLock);
    uint32_t b2w = g_lastB2Win.load(std::memory_order_relaxed);
    uint64_t cap = StCapturesSubmitted();
    g_sig[g_sigN++ % 512] = {f, v, b2w, cap, g_curId};
    for (uint32_t i = 0; i < std::min<uint32_t>(g_pendN, 64); ++i) {
        WaitRec& w = g_pend[i];
        if (w.fence == f && v >= w.value) { NoteLag(w.win, (int)(w.win - b2w)); NoteCap(w.win, cap); NoteId(w.win, g_curId); w.fence = nullptr; done[nd++] = w.win; }
    }
    }
    for (int i = 0; i < nd; ++i) ConfirmSlot(done[i]);
}
void VrOnQueueWait(void* q, void* f, uint64_t v) {
    if (!g_measOn.load(std::memory_order_relaxed)) return;
    { SrwS lk(&g_scLock); if (q != g_gameQ) return; }
    uint32_t win = g_frame.load(std::memory_order_relaxed) + 1;
    SrwX lk(&g_measLock);
    g_waitsSeen++;
    // the first Signal (in submission order) of this fence with a value >= v satisfies the wait
    uint32_t n = std::min<uint32_t>(g_sigN, 512), first = g_sigN - n;
    bool knownFence = false;
    for (uint32_t k = first; k < g_sigN; ++k) {
        const SigRec& s = g_sig[k % 512];
        if (s.fence != f) continue;
        knownFence = true;
        if (s.value >= v) { NoteLag(win, (int)(win - s.b2Win)); NoteCap(win, s.cap); NoteId(win, s.id); return; }
    }
    if (!knownFence && g_sigN > 64) { g_waitsOther++; return; }   // not a render-queue fence (DXGI/runtime internal)
    for (uint32_t i = 0; i < 64; ++i) if (!g_pend[i].fence || i >= g_pendN) { g_pend[i] = {f, v, win, knownFence}; if (i >= g_pendN) g_pendN = i + 1; return; }
}
// Present thread, at the start of window `win`: windows older than 4 are final -> histogram -> auto lag
static void MeasureFinalise(uint32_t win) {
    SrwX lk(&g_measLock);
    for (uint32_t i = 0; i < std::min<uint32_t>(g_pendN, 64); ++i) if (g_pend[i].fence && g_pend[i].win + 8 < win) g_pend[i].fence = nullptr;   // never satisfied by the render queue
    if (win < 6) return;
    if (g_finalisedUpTo == 0 || g_finalisedUpTo + 64 < win) g_finalisedUpTo = win - 6;
    while (g_finalisedUpTo + 5 < win) {
        uint32_t w = ++g_finalisedUpTo, i = w % 64;
        int lag = g_winLagFrame[i] == w ? g_winLag[i] : -1;
        if (lag >= 0 && lag <= 4) g_lagHist[lag]++; else if (lag > 4) g_lagHist[5]++; else g_lagNone++;
    }
    uint32_t tot = 0, best = 0; int bl = -1;
    for (int k = 0; k <= 4; ++k) { tot += g_lagHist[k]; if (g_lagHist[k] > best) { best = g_lagHist[k]; bl = k; } }
    if (tot >= 10 && best * 10 >= tot * 6) g_autoLag = bl;   // a clear majority (>= 60%) of at least 10 windows
}
static std::string LagText() {
    SrwS lk(&g_measLock);
    return Fmt("lag histogram (windows) 0:%u 1:%u 2:%u 3:%u 4:%u >4:%u none:%u, swap-chain-queue waits %u (not render-queue fences %u)", g_lagHist[0], g_lagHist[1], g_lagHist[2],
               g_lagHist[3], g_lagHist[4], g_lagHist[5], g_lagNone, g_waitsSeen, g_waitsOther);
}
static int EffectiveLag(bool* measured) {
    int a = g_autoLag.load();
    if (measured) *measured = g_cfg.lag < 0 && a >= 0;
    if (g_cfg.lag >= 0) return g_cfg.lag;
    return a >= 0 ? a : 0;   // unmeasured: 0 (Azimuth: the swap chain's copy and the render queue's write of the same front buffer share a window; see docs\vr.md)
}
static void MeasureReset() {
    SrwX lk(&g_measLock);
    g_sigN = 0; g_pendN = 0; memset(g_pend, 0, sizeof(g_pend)); memset(g_winLagFrame, 0, sizeof(g_winLagFrame));
    memset(g_lagHist, 0, sizeof(g_lagHist)); g_lagNone = g_waitsSeen = g_waitsOther = 0; g_finalisedUpTo = 0;
    memset(g_usedCap, 0, sizeof(g_usedCap)); memset(g_usedWin, 0, sizeof(g_usedWin)); g_pendAgree = g_pendDisagree = 0;
    memset(g_winCap, 0, sizeof(g_winCap)); memset(g_winCapWin, 0, sizeof(g_winCapWin));
    memset(g_winId, 0, sizeof(g_winId)); memset(g_winIdWin, 0, sizeof(g_winIdWin)); g_curId = {};
    g_autoLag = -1; g_autoLagLogged = -2; g_renderQ = nullptr;
}

// ================================================================ hooks from the rest of vrhook
void VrOnSwapchain(IUnknown* sc, IUnknown* devOrQueue) {
    if (!sc || !devOrQueue) return;
    ID3D12CommandQueue* q = nullptr;
    if (FAILED(devOrQueue->QueryInterface(__uuidof(ID3D12CommandQueue), (void**)&q)) || !q) { Logf("VR: swapchain %p was not created with a D3D12 queue: not usable", (void*)sc); return; }
    IDXGISwapChain* s = nullptr;
    if (FAILED(sc->QueryInterface(__uuidof(IDXGISwapChain), (void**)&s)) || !s) { q->Release(); return; }
    SrwX lk(&g_scLock);
    g_gameSc = s; s->Release();   // raw pointer only, used for comparison
    if (g_gameQ) g_gameQ->Release();
    g_gameQ = q;                  // keep our reference
    Logf("VR: swapchain %p presents through queue %p %s: VR frames will be copied on this queue", (void*)g_gameSc, (void*)q, QueueLabel(q).c_str());
}
void VrOnResizePre(IDXGISwapChain*) { /* nothing cached per back buffer (SRV written per submit); our work is on the same queue the host flushes */ }

void VrNoteApplied(uint32_t seq, bool full, const double fwd[3], const double right[3], const double pos[3], int eye) {
    if (!g_sessionLive.load(std::memory_order_relaxed)) return;
    SrwX lk(&g_appLock);
    Applied& a = g_app[g_appN++ % 64];
    a.seq = seq; a.full = full; a.eye = eye;
    for (int k = 0; k < 3; ++k) { a.fwd[k] = fwd[k]; a.right[k] = right[k]; a.pos[k] = pos[k]; }
}
// a main camera view -> the view we wrote (pose block sequence number, eye): vrmatch.h
VrViewId VrMatchView(const double fwd[3], const double right[3], const double pos[3]) {
    if (!g_sessionLive.load(std::memory_order_relaxed)) return {false, false, 0, -1, 999.f, 180.f};
    SrwS lk(&g_appLock);
    vrmatch::Id m = vrmatch::Match(g_app, 64, g_appN, fwd, right, pos);   // the newest of equally good views (st7)
    return {m.matched, m.ambiguous, m.seq, m.eye, m.dist, m.deg};
}
static Rendered MatchView(uint32_t frame, const double* fwd, const double* right, const double* pos, double xs, double ys) {
    Rendered r = {frame, 0, false, false, xs, ys, -1};
    if (!fwd) return r;
    VrViewId v = VrMatchView(fwd, right, pos);
    if (v.matched) { r.matched = true; r.seq = v.seq; r.eye = v.eye; return r; }
    SrwS lk(&g_appLock);
    if (g_appN) { r.seq = g_app[(g_appN - 1) % 64].seq; r.approx = true; }   // best guess: the newest view the game wrote
    return r;
}
void VrNoteMainView(uint32_t frame, const double* fwd, const double* right, const double* pos, double xs, double ys) {
    if (!g_sessionLive.load(std::memory_order_relaxed)) return;
    if (fwd) { g_lastXs = xs; g_lastYs = ys; }
    Rendered r = MatchView(frame, fwd, right, pos, xs, ys);
    if (r.matched) g_st.appliedMatched++; else g_st.appliedMiss++;
    Rendered pre = g_rend[frame % 32];   // what the Present-time peek saw for this window (lag 0)
    if (pre.frame == frame && pre.matched && r.matched) { if (pre.seq == r.seq && pre.eye == r.eye) g_st.peekAgree++; else g_st.peekDisagree++; }
    g_rend[frame % 32] = r;
}

// ================================================================ pose block writer (XR thread)
static uint32_t WritePose(const Pose& delta, const double tan[2][4], const Vec3 eyeOff[2], bool enable) {
    VrPoseBlock* b = GamePoseBlock();
    if (!b) return 0;
    Quat q = ToLH(delta.q); Vec3 p = ToLH(delta.p);
    uint32_t n = b->seqEnd;
    b->seqBegin = n + 1;
    MemoryBarrier();
    b->flags = (enable ? VRPOSE_ENABLE : 0) | VRPOSE_EYE_VALID;
    b->eye = 0;   // the wide rewrite uses one frustum around both eyes; an eye offset is in the game camera itself (alternate eyes)
    LARGE_INTEGER t; QueryPerformanceCounter(&t); b->timestampQpc = t.QuadPart;
    b->headPos[0] = (float)p.x; b->headPos[1] = (float)p.y; b->headPos[2] = (float)p.z;
    b->headQuat[0] = (float)q.x; b->headQuat[1] = (float)q.y; b->headQuat[2] = (float)q.z; b->headQuat[3] = (float)q.w;
    for (int e = 0; e < 2; ++e) {
        Vec3 o = ToLH(eyeOff[e]);
        b->eyeOffset[e][0] = (float)o.x; b->eyeOffset[e][1] = (float)o.y; b->eyeOffset[e][2] = (float)o.z;
        for (int k = 0; k < 4; ++k) b->fovTan[e][k] = (float)tan[e][k];
    }
    b->nearZ = 0.1f; b->farZ = 50000.f;
    MemoryBarrier();
    b->seqEnd = n + 2;
    b->seqBegin = n + 2;
    g_st.poseWrites++;
    return n + 2;
}
static int64_t QpcNow() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }
static double g_wideTan[4] = {};   // the frustum of wide mode: contains both eyes completely (g_ringLock)
bool VrWideTangents(float t[4]) {
    if (!g_sessionLive.load(std::memory_order_relaxed)) return false;
    SrwS lk(&g_ringLock);
    if (!(g_wideTan[0] > 0)) return false;
    for (int k = 0; k < 4; ++k) t[k] = (float)g_wideTan[k];
    return true;
}
// ---- vrhook_st6: menus -> flat screen
static bool MenuRead(uint64_t a, void* d, size_t n) { __try { memcpy(d, (const void*)a, n); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; } }
static void FlatPoll(const Pose& head, bool recentred) {   // XR thread, every XR frame
    bool known = false; int mode = vrmenu::Detect(MenuRead, &known);
    if (known != g_menuKnown) { g_menuKnown = known; Logf("VR menu detection: the game's menu records are %s", known ? "readable" : "NOT there (menus are then only recognised when the game camera stops)"); }
    bool noCam = vrmatch::NoCamera(QpcToMs(QpcNow() - g_camQpc.load()), g_sigSince.load());
    if (noCam != g_noCam || !g_menuTold) {   // st7: also proves why the menu records did or did not say so
        if (g_menuTold) Logf("VR no-camera detection: %s", noCam ? "the game goes on drawing without its main camera (2D screen, map, menu): flat screen" : "the main camera is drawn again");
        g_noCam = noCam; g_menuTold = true; Logf("VR menu records: %s", vrmenu::Describe(MenuRead).c_str());
    }
    if (mode != g_menuMode) { Logf("VR menu detection: %s -> %s", vrmenu::Name(g_menuMode), vrmenu::Name(mode)); g_menuMode = mode; }
    bool live = GameChanLive(), want = g_cfg.menu > 0 || g_userFlat.load() || (g_cfg.menu < 0 && (vrmenu::MeansFlat(mode, g_driving.load()) || !live || noCam));
    bool changed = g_flatSw.Update(want, QpcToMs(QpcNow()));
    if ((changed && g_flatSw.on) || recentred) { SrwX lk(&g_ringLock); g_flatPose = MakeReference(head); }
    if (!changed) return;
    g_flatQpc = QpcNow(); g_flat = g_flatSw.on;
    Logf("VR picture -> %s (%s%s)", g_flatSw.on ? "FLAT SCREEN" : "3D", g_cfg.menu > 0 ? "menu=1" : g_userFlat.load() ? "chosen by the player" : vrmenu::Name(mode), !live ? ", no live game camera" : noCam ? ", nothing drawn with the main camera" : "");
}
bool VrHudTransform(double w, double h, VrHudXf& x) {
    double deg = g_hudDeg.load(std::memory_order_relaxed);
    if (!(deg > 0) || VrFlat() || !g_sessionLive.load(std::memory_order_relaxed)) return false;
    int eye = -1;
    { SrwS lk(&g_measLock); if (!g_curId.any || !g_curId.nWide || g_curId.nGame) return false; if (g_curId.matched && !g_curId.conflict) eye = g_curId.eye; }   // the frame being drawn has the wide projection
    double t[4], ex; { SrwS lk(&g_ringLock); memcpy(t, g_wideTan, sizeof(t)); ex = eye >= 0 ? g_lastRec.eyeX[eye & 1] : 0; }
    if (!HudPlace(t, w, h, deg, g_hudDist.load(std::memory_order_relaxed), ex, x.sx, x.sy, x.ox, x.oy)) return false;
    g_st.hudPasses++;
    return true;
}
void VrNoteBlurClear() { g_st.blurClears++; }
// one head sample -> reference (on recentre) -> delta -> pose block; remembers the record for the layer
static void PublishHead(const Pose& head, const double tan[2][4], const Pose viewRel[2], int64_t xrTime) {
    const Vec3 eyeOff[2] = {viewRel[0].p, viewRel[1].p};
    bool recentred = false;
    if (kMod) {   // the first position was taken while the headset was being put on: once more when the head is still
        if (g_steadyCancel.exchange(false)) g_steady.armed = false;
        if (g_steady.Update(g_worn, head, NowSec())) { g_recentreReq = true; Logf("VR: head still: recentred by itself"); }
    }
    if (g_recentreReq.exchange(false) || !g_haveRef) {
        recentred = true;
        Pose r = MakeReference(head);
        SrwX lk(&g_ringLock); g_ref = r; g_haveRef = true;
        Vec3 f = QRotate(r.q, {0, 0, -1});
        Logf("VR: recentred: reference = head position (%.3f %.3f %.3f) and yaw %.1f deg (pitch/roll stay real)", r.p.x, r.p.y, r.p.z, std::atan2(-f.x, -f.z) * 57.29578);
    }
    Pose ref; { SrwS lk(&g_ringLock); ref = g_ref; }
    Pose d = RelativeTo(ref, head);
    uint32_t seq = WritePose(d, tan, eyeOff, true);
    PoseRec rec = {seq, head, {}, g_wide.load(), xrTime, QpcNow(), {eyeOff[0].x, eyeOff[1].x}, {viewRel[0], viewRel[1]}, {}};
    memcpy(rec.viewTan, tan, sizeof(rec.viewTan));
    if (g_cfg.ipd > 0) { rec.eyeX[0] = -g_cfg.ipd / 2; rec.eyeX[1] = g_cfg.ipd / 2; }
    for (double& x : rec.eyeX) x *= g_cfg.stereoScale;
    FlatPoll(head, recentred);
    GameSetAltEye(g_cfg.alt && !VrFlat() && !g_stopReq.load() && (rec.eyeX[0] != 0 || rec.eyeX[1] != 0), rec.eyeX[0], rec.eyeX[1]);
    double wt[4]; WideFrustum(viewRel, tan, wt);
    if (g_cfg.nativeProj) {   // a frustum the game can make itself (symmetric): 3 % more height on a Quest 2
        wt[0] = wt[1] = std::max(wt[0], wt[1]); wt[2] = wt[3] = std::max(wt[2], wt[3]);
        GameSetWideProj((float)(2 * std::atan(wt[2]) * 180 / 3.14159265358979), (float)(wt[0] / wt[2]));
    } else GameSetWideProj(0, 0);
    for (int k = 0; k < 4; ++k) rec.tan[k] = wt[k];
    SrwX lk(&g_ringLock);
    memcpy(g_wideTan, wt, sizeof(g_wideTan));
    memcpy(g_eyeTan, tan, sizeof(g_eyeTan));
    g_ring[(seq / 2) % 256] = rec; g_lastSeq = seq; g_lastRec = rec;
}

// ================================================================ debug dump (event Local\vrhook_vrdump_<pid>, Shift-less: event only)
// On the next copied frame: reads back the back buffer that was copied AND the eye image right after our copy (same
// queue, so exactly what the compositor gets), writes logs\vrdump-<ts>-backbuffer.bmp, -eye.bmp (both eye halves) and
// -info.txt (crop, tangents, headset eye fov, implied stretch). One-off: objects are created and freed per dump.
static std::atomic<bool> g_dumpReq{false}, g_geoLogged{false}, g_dumpSubmit{false};
static HANDLE g_evDump = nullptr;
static std::vector<ID3D12Resource*> g_eyeImgs;   // swapchain images (not AddRef'd; valid while the session lives)
struct DumpJob {
    ID3D12Device* dev = nullptr; ID3D12CommandAllocator* al = nullptr; ID3D12GraphicsCommandList* cl = nullptr; ID3D12Fence* fe = nullptr;
    ID3D12Resource* rb[2] = {}; D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp[2] = {}; DXGI_FORMAT fmt[2] = {}; UINT w[2] = {}, h[2] = {};
    std::string info; std::wstring base;
};
static float HalfToFloat(uint16_t h) {
    uint32_t s = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023;
    float v = e == 0 ? std::ldexp((float)m, -24) : e == 31 ? 65504.f : std::ldexp((float)(m | 1024), (int)e - 25);
    return s ? -v : v;
}
static uint8_t EncSrgb(float c) {
    c = c < 0 ? 0 : c > 1 ? 1 : c;
    float s = c <= 0.0031308f ? 12.92f * c : 1.055f * std::pow(c, 1 / 2.4f) - 0.055f;
    return (uint8_t)(s * 255 + 0.5f);
}
// one texel -> 8-bit sRGB-encoded RGB as stored (UNORM/SRGB 8-bit and 10-bit are written as stored: what the display gets)
static bool TexelRgb(DXGI_FORMAT f, const uint8_t* p, uint8_t rgb[3]) {
    switch (f) {
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UNORM: {
        uint32_t v; memcpy(&v, p, 4); rgb[0] = (uint8_t)((v & 1023) >> 2); rgb[1] = (uint8_t)(((v >> 10) & 1023) >> 2); rgb[2] = (uint8_t)(((v >> 20) & 1023) >> 2); return true; }
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: rgb[0] = p[0]; rgb[1] = p[1]; rgb[2] = p[2]; return true;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: rgb[0] = p[2]; rgb[1] = p[1]; rgb[2] = p[0]; return true;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: { uint16_t c[3]; memcpy(c, p, 6); for (int k = 0; k < 3; ++k) rgb[k] = EncSrgb(HalfToFloat(c[k])); return true; }
    default: return false;
    }
}
std::string VrWriteBmp(const std::wstring& path, const uint8_t* m, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp, DXGI_FORMAT f, UINT w, UINT h) {
    uint8_t probe[3];
    if (!TexelRgb(f, m + fp.Offset, probe)) return Fmt("format %s not supported by the dump", FmtName(f));
    UINT row = (w * 3 + 3) & ~3u;
    std::vector<uint8_t> px((size_t)row * h);
    for (UINT y = 0; y < h; ++y) {
        const uint8_t* s = m + fp.Offset + (size_t)y * fp.Footprint.RowPitch;
        uint8_t* d = px.data() + (size_t)(h - 1 - y) * row;   // bottom-up
        UINT bpp = f == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8 : 4;
        for (UINT x = 0; x < w; ++x) { uint8_t c[3]; TexelRgb(f, s + (size_t)x * bpp, c); d[x * 3] = c[2]; d[x * 3 + 1] = c[1]; d[x * 3 + 2] = c[0]; }
    }
    BITMAPFILEHEADER fh = {}; BITMAPINFOHEADER ih = {};
    fh.bfType = 0x4D42; fh.bfOffBits = sizeof(fh) + sizeof(ih); fh.bfSize = fh.bfOffBits + (DWORD)px.size();
    ih.biSize = sizeof(ih); ih.biWidth = (LONG)w; ih.biHeight = (LONG)h; ih.biPlanes = 1; ih.biBitCount = 24; ih.biCompression = BI_RGB; ih.biSizeImage = (DWORD)px.size();
    HANDLE fl = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (fl == INVALID_HANDLE_VALUE) return "cannot create file";
    DWORD wr = 0; bool ok = WriteFile(fl, &fh, sizeof(fh), &wr, nullptr) && WriteFile(fl, &ih, sizeof(ih), &wr, nullptr) && WriteFile(fl, px.data(), (DWORD)px.size(), &wr, nullptr);
    CloseHandle(fl);
    return ok ? std::string() : "write failed";
}
static DWORD WINAPI DumpWriter(void* arg) {
    DumpJob* j = (DumpJob*)arg;
    Guard([&] {
        bool done = j->fe->GetCompletedValue() >= 1;
        if (!done) { HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr); if (ev) { if (SUCCEEDED(j->fe->SetEventOnCompletion(1, ev))) WaitForSingleObject(ev, 5000); CloseHandle(ev); } done = j->fe->GetCompletedValue() >= 1; }
        if (!done) { Logf("VR dump: GPU readback did not finish in 5 s; objects leaked on purpose, nothing written"); j = nullptr; return; }
        const wchar_t* tag[2] = {L"backbuffer", L"eye"};
        std::string res;
        for (int k = j->rb[0] ? 0 : 1; k < 2; ++k) {
            uint8_t* m = nullptr; D3D12_RANGE rr = {0, (SIZE_T)(j->fp[k].Offset + (UINT64)j->fp[k].Footprint.RowPitch * j->h[k])};
            std::wstring p = j->base + L"-" + tag[k] + L".bmp";
            if (FAILED(j->rb[k]->Map(0, &rr, (void**)&m)) || !m) { res += Fmt(" %ls: map failed;", tag[k]); continue; }
            std::string e = VrWriteBmp(p, m, j->fp[k], j->fmt[k], j->w[k], j->h[k]);
            D3D12_RANGE nw = {0, 0}; j->rb[k]->Unmap(0, &nw);
            res += e.empty() ? Fmt(" %ls", p.c_str()) : Fmt(" %ls: %s;", tag[k], e.c_str());
        }
        std::wstring ip = j->base + L"-info.txt";
        HANDLE fl = CreateFileW(ip.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
        if (fl != INVALID_HANDLE_VALUE) { DWORD wr = 0; WriteFile(fl, j->info.data(), (DWORD)j->info.size(), &wr, nullptr); CloseHandle(fl); }
        Logf("VR dump written:%s %ls", res.c_str(), ip.c_str());
    });
    if (j) {
        for (auto* r : j->rb) if (r) r->Release();
        if (j->cl) j->cl->Release(); if (j->al) j->al->Release(); if (j->fe) j->fe->Release(); if (j->dev) j->dev->Release();
        delete j;
    }
    return 0;
}
// Present thread, right after our copy was submitted on q (eye image still acquired: it is released after this)
static void DumpRecord(ID3D12CommandQueue* q, ID3D12Resource* bb, ID3D12Resource* eye, const std::string& info, const wchar_t* suffix = L"") {   // bb may be null (only the second image)
    DumpJob* j = new DumpJob; j->info = info;
    SYSTEMTIME t; GetLocalTime(&t);
    wchar_t ts[64]; swprintf_s(ts, L"\\vrdump-%04u%02u%02u-%02u%02u%02u", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    j->base = g_logsDir + ts + suffix;
    ID3D12Resource* src[2] = {bb, eye};
    const D3D12_RESOURCE_STATES st[2] = {D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET};   // OpenXR D3D12 colour images: RENDER_TARGET while acquired
    bool ok = eye && SUCCEEDED(q->GetDevice(IID_PPV_ARGS(&j->dev)));
    D3D12_HEAP_PROPERTIES rh = {D3D12_HEAP_TYPE_READBACK};
    for (int k = bb ? 0 : 1; ok && k < 2; ++k) {
        D3D12_RESOURCE_DESC d = src[k]->GetDesc(); UINT64 tot = 0;
        j->fmt[k] = d.Format; j->w[k] = (UINT)d.Width; j->h[k] = d.Height;
        j->dev->GetCopyableFootprints(&d, 0, 1, 0, &j->fp[k], nullptr, nullptr, &tot);
        D3D12_RESOURCE_DESC bd = {D3D12_RESOURCE_DIMENSION_BUFFER, 0, tot, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        ok = SUCCEEDED(j->dev->CreateCommittedResource(&rh, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&j->rb[k])));
    }
    ok = ok && SUCCEEDED(j->dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&j->al))) &&
         SUCCEEDED(j->dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, j->al, nullptr, IID_PPV_ARGS(&j->cl))) &&
         SUCCEEDED(j->dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&j->fe)));
    if (ok) {
        for (int k = bb ? 0 : 1; k < 2; ++k) {
            D3D12_RESOURCE_BARRIER b = {}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition.pResource = src[k]; b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b.Transition.StateBefore = st[k]; b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            j->cl->ResourceBarrier(1, &b);
            D3D12_TEXTURE_COPY_LOCATION dst = {j->rb[k], D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}; dst.PlacedFootprint = j->fp[k];
            D3D12_TEXTURE_COPY_LOCATION s = {src[k], D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}; s.SubresourceIndex = 0;
            j->cl->CopyTextureRegion(&dst, 0, 0, 0, &s, nullptr);
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE; b.Transition.StateAfter = st[k];
            j->cl->ResourceBarrier(1, &b);
        }
        ok = SUCCEEDED(j->cl->Close());
    }
    if (ok) {
        ID3D12CommandList* l[] = {j->cl}; q->ExecuteCommandLists(1, l); q->Signal(j->fe, 1);
        HANDLE th = CreateThread(nullptr, 0, DumpWriter, j, 0, nullptr);
        if (th) { CloseHandle(th); Logf("VR dump: readback of back buffer %ux%u %s and eye image %ux%u %s submitted", j->w[0], j->h[0], FmtName(j->fmt[0]), j->w[1], j->h[1], FmtName(j->fmt[1])); return; }
        Logf("VR dump: writer thread failed; objects leaked on purpose (GPU may still use them)");
        return;
    }
    Logf("VR dump: setup failed (nothing submitted)");
    for (auto* r : j->rb) if (r) r->Release();
    if (j->cl) j->cl->Release(); if (j->al) j->al->Release(); if (j->fe) j->fe->Release(); if (j->dev) j->dev->Release();
    delete j;
}
// layer span vs the headset eye span (tangent units) and the implied horizontal/vertical stretch of the picture
static std::string GeometryText(const double lt[4], const Rect& rc, double bbW, double bbH, bool wide) {
    double e[2][4]; { SrwS lk(&g_ringLock); memcpy(e, g_eyeTan, sizeof(e)); }
    double lw = lt[0] + lt[1], lh = lt[2] + lt[3];
    double pxPerTanX = (rc.x1 - rc.x0) * bbW / lw, pxPerTanY = (rc.y1 - rc.y0) * bbH / lh;
    std::string s = Fmt("layer tangents L%.4f R%.4f U%.4f D%.4f (fov %.1f x %.1f deg), source px per tangent unit x %.1f y %.1f -> stretch x/y %.4f (1 = undistorted%s)",
                        lt[0], lt[1], lt[2], lt[3], (std::atan(lt[0]) + std::atan(lt[1])) * 57.29578, (std::atan(lt[2]) + std::atan(lt[3])) * 57.29578, pxPerTanX, pxPerTanY, pxPerTanX / pxPerTanY, wide ? "; WIDE mode: the game projection is anisotropic on purpose, the back buffer is pre-stretched, so this number is expected to differ from 1" : "");
    for (int k = 0; k < 2; ++k) {
        double ew = e[k][0] + e[k][1], eh = e[k][2] + e[k][3];
        if (ew > 0 && eh > 0)
            s += Fmt("; %s eye fov L%.1f R%.1f U%.1f D%.1f deg, the picture covers %.0f%% of its width and %.0f%% of its height (tangent span)", k ? "right" : "left",
                     std::atan(e[k][0]) * 57.29578, std::atan(e[k][1]) * 57.29578, std::atan(e[k][2]) * 57.29578, std::atan(e[k][3]) * 57.29578,
                     100 * (std::min(lt[0], e[k][0]) + std::min(lt[1], e[k][1])) / ew, 100 * (std::min(lt[2], e[k][2]) + std::min(lt[3], e[k][3])) / eh);
    }
    return s;
}

// ================================================================ Present thread: copy the frame into a slot
static XrFovf FovOf(const double t[4]) { XrFovf f; double l, r, u, d; TangentsToFov(t, l, r, u, d); f.angleLeft = (float)l; f.angleRight = (float)r; f.angleUp = (float)u; f.angleDown = (float)d; return f; }

enum { ID_OK, ID_APPROX, ID_DROP, ID_OLD };
static const double kMaxPoseMs = 500;   // st7: an identity older than this at the Present is not believed: newest pose, one picture for both eyes
// identity of the presented picture -> pose, eye and projection of the published frame
static int FillIdentity(Published& p, const FrameId& id, bool chan) {
    PoseRec pr = {}; bool found = false;
    { SrwS lk(&g_ringLock); if (id.any && id.matched && !id.conflict) { const PoseRec& c = g_ring[(id.seq / 2) % 256]; if (c.seq == id.seq) { pr = c; found = true; } } if (!found) pr = g_lastRec; p.pose = chan ? pr.head : g_ref; }
    const bool old = found && chan && QpcToMs(QpcNow() - pr.qpc) > kMaxPoseMs;
    if (old) { SrwS lk(&g_ringLock); pr = g_lastRec; p.pose = pr.head; found = false; g_st.oldPose++; }
    p.tagged = found; p.approx = !found; p.seq = pr.seq; p.screen = !chan;
    for (int e = 0; e < 2; ++e) { p.viewRel[e] = pr.viewRel[e]; p.eyeX[e] = pr.eyeX[e]; memcpy(p.viewTan[e], pr.viewTan[e], sizeof(p.viewTan[e])); }
    p.poseXrTime = pr.xrTime; p.poseQpc = pr.qpc;
    p.eye = found && chan ? id.eye : -1; p.stereo = p.eye >= 0;
    p.wide = id.any && id.nWide > id.nGame;
    if (id.any && id.nWide > 0 && id.nGame > 0) return ID_DROP;            // half wide, half not: no projection is right
    if (p.wide) for (int k = 0; k < 4; ++k) p.tan[k] = id.tan[k];
    else if (id.any && id.xs > 0 && id.ys > 0) GameTangents(id.xs, id.ys, p.tan);
    return found ? ID_OK : old ? ID_OLD : ID_APPROX;
}
static int64_t g_lastTaggedQpc = 0;   // Present thread / render queue thread; only a time stamp
// a picture whose camera we do not know: dropped, never shown at a guessed pose or eye - unless nothing certain came for 200 ms
static bool AcceptIdentity(int r, const FrameId& id, bool chan) {
    int64_t sw = g_flatQpc.load();   // st6: right after a menu the flat picture stays until the first complete 3D picture (at most 1 s)
    if (sw && !VrFlat() && QpcToMs(QpcNow() - sw) < 1000 && (r != ID_OK || (GameAltEye() && id.eye < 0) || (g_cfg.wide && g_wide.load() && !id.nWide))) { g_st.dropSwitch++; return false; }
    if (r == ID_DROP && QpcToMs(QpcNow() - g_lastTaggedQpc) <= 200) { g_st.dropMixed++; return false; }
    if (r == ID_OK) { if (GameAltEye() && chan && id.eye < 0) { g_st.altUntagged++; return false; } g_lastTaggedQpc = QpcNow(); return true; }
    if (!chan || r == ID_OLD || QpcToMs(QpcNow() - g_lastTaggedQpc) > 200) return true;
    if (GameAltEye()) g_st.altUntagged++; else g_st.dropUnmatched++;
    return false;
}
// the Signal a pending Present waited for has arrived: its slot gets the exact identity. The slot cannot have been shown before
// (its GPU copy runs after the host's Wait on this very Signal, and PickSlot refuses unresolved slots).
static void ConfirmSlot(uint32_t win) {
    FrameId id; { SrwS lk(&g_measLock); if (g_winIdWin[win % 64] != win) return; id = g_winId[win % 64]; }
    SrwX lk(&g_slotLock);
    for (auto& sl : g_slot) if (sl.ready && sl.meta.unresolved && sl.meta.frame == win) {
        Published p = sl.meta; bool chan = !p.screen;
        int r = FillIdentity(p, id, chan);
        if (sl.meta.eye == p.eye && sl.meta.seq == p.seq && sl.meta.wide == p.wide && sl.meta.tagged == p.tagged) g_st.idConfirmed++; else g_st.idCorrected++;
        p.unresolved = false; if (sl.meta.cap) p.stereo = sl.meta.stereo;
        if (!AcceptIdentity(r, id, chan)) { sl.ready = false; continue; }
        if (p.eye >= 0) { if (p.eye) g_st.altEye1++; else g_st.altEye0++; }
        if (p.wide) g_st.wideFrames++;
        sl.meta = p;
    }
}

void VrOnPresentPre(IDXGISwapChain* sc) {
    if (g_stArmed.load(std::memory_order_relaxed)) {   // vrhook_st2: main-camera depth selection, depth dump (also with VR off)
        ID3D12CommandQueue* q = nullptr; ID3D12Resource* bb = nullptr; IDXGISwapChain3* s3 = nullptr;
        { SrwS lk(&g_scLock); if (sc == g_gameSc) q = g_gameQ; }
        if (q && SUCCEEDED(sc->QueryInterface(__uuidof(IDXGISwapChain3), (void**)&s3)) && s3) { s3->GetBuffer(s3->GetCurrentBackBufferIndex(), __uuidof(ID3D12Resource), (void**)&bb); s3->Release(); }
        if (bb) { D3D12_RESOURCE_DESC d = bb->GetDesc(); StOnPresent(d.Width, d.Height); if (DdActive()) DdOnPresentPre(q, bb); bb->Release(); }
    }
    if (!g_copyOn.load(std::memory_order_relaxed)) return;
    ID3D12CommandQueue* q = nullptr;
    { SrwS lk(&g_scLock); if (sc != g_gameSc) return; q = g_gameQ; }
    uint32_t frame = g_frame.load() + 1;   // the window this Present ends
    g_presQpc = QpcNow();
    MeasureFinalise(frame);
    bool measured = false;
    int lag = EffectiveLag(&measured);
    if (g_cfg.lag < 0 && g_autoLag.load() != g_autoLagLogged) { g_autoLagLogged = g_autoLag.load(); Logf("VR frame lag (auto): %s; %s", g_autoLagLogged >= 0 ? Fmt("MEASURED %d", g_autoLagLogged).c_str() : "not measured yet, using 0", LagText().c_str()); }
    // lag 0: this window's main b2 view, read now (before the real Present; CamOnPresent sees it only afterwards)
    Rendered cur = {};
    if (lag == 0) {
        double f[3], r[3], p[3], xs = 0, ys = 0;
        bool ok = CamPeekMainView(f, r, p, &xs, &ys);
        cur = MatchView(frame, ok ? f : nullptr, r, p, xs, ys);
        if (ok) { g_st.peekHit++; g_lastXs = xs; g_lastYs = ys; } else g_st.peekMiss++;
        g_rend[frame % 32] = cur;   // CamOnPresent replaces it after the Present (and counts agreement)
    }
    if (!TryAcquireSRWLockExclusive(&g_copyLock)) { g_st.lockBusy++; return; }
    int64_t t0 = QpcNow();
    Guard([&] {
        if (!g_copyOn.load() || !g_copier) return;
        // 1. a free slot (not being read by our queue)
        int s = -1;
        UINT64 xdone = g_xFence ? g_xFence->GetCompletedValue() : ~0ull;
        {
            SrwX lk(&g_slotLock);
            for (int k = 1; k <= kSlots && s < 0; ++k) {
                int c = ((g_lastWritten < 0 ? 0 : g_lastWritten) + k) % kSlots;
                const Slot& sl = g_slot[c];
                if (sl.tex && !sl.reading && sl.readValue <= xdone) s = c;
            }
            if (s >= 0) {
                if (g_slot[s].ready && g_slot[s].meta.n > g_shownN.load()) g_st.dropped++;   // a finished frame the XR thread never showed
                g_slot[s].writing = true; g_slot[s].ready = false;
            }
        }
        if (s < 0) { g_st.slotBusy++; return; }
        // 2. the back buffer about to be presented
        ID3D12Resource* bb = nullptr;
        IDXGISwapChain3* s3 = nullptr;
        if (SUCCEEDED(sc->QueryInterface(__uuidof(IDXGISwapChain3), (void**)&s3)) && s3) { s3->GetBuffer(s3->GetCurrentBackBufferIndex(), __uuidof(ID3D12Resource), (void**)&bb); s3->Release(); }
        if (!bb) { SrwX lk(&g_slotLock); g_slot[s].writing = false; return; }
        D3D12_RESOURCE_DESC bd = bb->GetDesc();
        // 3. which camera this picture was rendered with: through the host's own Wait -> Signal -> submissions
        uint32_t w = frame - (uint32_t)lag;
        Rendered rd = lag == 0 ? cur : g_rend[w % 32];
        FrameId id = {}; bool pend = false, exact = false;
        {
            SrwS lk(&g_measLock);
            uint32_t i = frame % 64;
            if (g_winIdWin[i] == frame) { id = g_winId[i]; exact = true; }
            else {
                for (uint32_t k = 0; k < std::min<uint32_t>(g_pendN, 64); ++k) if (g_pend[k].fence && g_pend[k].known && g_pend[k].win == frame) pend = true;
                id = g_curId;   // pending: provisional (confirmed by the Signal); one queue: the newest submission is what this Present shows
            }
        }
        if (!exact && !pend && (lag != 0 || !id.any)) {   // no fence information: the per-window view (st4 way)
            id = {}; id.eye = -1;
            if (rd.frame == w && (rd.matched || rd.approx)) { id.any = true; id.matched = rd.matched; id.seq = rd.seq; id.eye = rd.eye; id.xs = rd.xs; id.ys = rd.ys; id.nGame = CamEyeOn() ? 0 : 1; if (CamEyeOn()) { SrwS lr(&g_ringLock); id.nWide = 1; for (int k = 0; k < 4; ++k) id.tan[k] = g_wideTan[k]; } }
        }
        if (exact) g_st.idWait++; else if (pend) g_st.idPending++; else g_st.idNewest++;
        double xs = id.any && id.xs > 0 ? id.xs : g_lastXs, ys = id.any && id.ys > 0 ? id.ys : g_lastYs;
        double bbAspect = (double)bd.Width / bd.Height;
        if (!(xs > 0 && ys > 0)) { ys = 1 / std::tan(25 * 3.14159265358979 / 180); xs = ys / bbAspect; }   // unknown: 50 deg at the back-buffer aspect
        bool chan = GameChanLive();
        Published p = {};
        p.valid = true; p.frame = frame; p.lag = lag; p.eye = -1; p.copyQpc = QpcNow();
        GameTangents(xs, ys, p.tan);
        int idr = FillIdentity(p, id, chan);
        const bool tagged = p.tagged, wideNow = p.wide;
        p.unresolved = pend;
        const bool flat = VrFlat() || !chan;
        if (flat) {   // st6: menu or no camera: the whole picture on a screen in front of the player, the same for both eyes
            bool mine = id.any && (id.nWide || (id.matched && id.eye >= 0));
            if (mine && VrFlat() && QpcToMs(QpcNow() - g_flatQpc.load()) < 250) { g_st.dropSwitch++; bb->Release(); SrwX lk(&g_slotLock); g_slot[s].writing = false; return; }   // still drawn with our camera
            p.unresolved = false; p.tagged = p.approx = p.stereo = p.wide = false; p.screen = true; p.eye = -1; p.poseXrTime = p.poseQpc = 0; p.dist = g_cfg.menuDist;
            { SrwS lk(&g_ringLock); p.pose = g_flatPose; }
        }
        if (flat) g_st.flatFrames++; else if (tagged) g_st.tagged++; else if (id.any) g_st.approx++; else g_st.untagged++;
        if (!pend && !flat) {
            if (!AcceptIdentity(idr, id, chan)) { bb->Release(); SrwX lk(&g_slotLock); g_slot[s].writing = false; return; }
            if (p.eye >= 0) { if (p.eye) g_st.altEye1++; else g_st.altEye0++; }
            if (wideNow) g_st.wideFrames++;
        }
        Rect rc = g_cfg.crop == 1 ? Rect{0, 0, 1, 1} : g_cfg.crop == 2 ? Rect{g_cfg.rect[0], g_cfg.rect[1], g_cfg.rect[2], g_cfg.rect[3]} : FitRect(GameRenderAspect() > 0 ? GameRenderAspect() : ys / xs, (double)bd.Width, (double)bd.Height);
        if (flat) {   // screen size -> tangents at its distance
            double a = (rc.x1 - rc.x0) * bd.Width / ((rc.y1 - rc.y0) * bd.Height), h = g_cfg.menuWidth / 2 / p.dist;
            p.tan[0] = p.tan[1] = h; p.tan[2] = p.tan[3] = h / a;
        }
        VrCopyRegion reg = {(float)rc.x0, (float)rc.y0, (float)rc.x1, (float)rc.y1};
        VrCopyViewport vps[2] = {{0, 0, (float)g_eyeW, (float)g_eyeH}, {(float)g_eyeW, 0, (float)g_eyeW, (float)g_eyeH}};
        // 4. stereo (vrhook_st): the depth capture of THIS picture's game frame -> each eye shifted by its own offset
        double zA, zB; ReversedZCoeffs(g_cfg.zNear, g_cfg.zFar, zA, zB);
        bool linearZ = g_cfg.depthEnc == 1;   // vr.ini depth=linear (tests); the main depth buffer is reversed-Z device depth
        StProbeHarvest(linearZ, zA, zB);
        VrStereoSrc stp; const VrStereoSrc* stPtr = nullptr;
        ID3D12Resource* depthTex = nullptr; UINT64 dw = 0; UINT dh = 0;
        if (flat || p.eye >= 0 || (pend && GameAltEye())) {}
        else if (!g_cfg.stereo) g_st.monoOff++;
        else {
            uint64_t cap = 0; bool paired = false, pending = false, noWaits = false;
            { SrwS lk(&g_measLock); uint32_t i = frame % 64; if (g_winCapWin[i] == frame && g_winCap[i]) { cap = g_winCap[i]; paired = true; } noWaits = g_waitsSeen == 0;
              if (!paired) for (uint32_t k = 0; k < std::min<uint32_t>(g_pendN, 64); ++k) if (g_pend[k].fence && g_pend[k].win == frame) pending = true; }
            bool oneQueue = g_renderQ.load() == (void*)q;   // the game renders on the swap chain's own queue
            if (!paired && (noWaits || oneQueue)) cap = StCapturesSubmitted();   // one queue: the newest submitted capture is before this Present in GPU order
            // the host waits for a Signal the render queue has not issued yet (Azimuth: about every 2nd window): that Signal comes
            // after everything submitted so far, so the newest submitted capture is this picture's depth; our copy runs behind
            // the host's wait on the GPU. NoteCap checks the choice when the Signal arrives (stats: agree/DISAGREE).
            if (!paired && !cap && pending) { cap = StCapturesSubmitted(); SrwX lk(&g_measLock); g_usedWin[frame % 64] = frame; g_usedCap[frame % 64] = cap; } else pending = false;
            if (!cap) g_st.monoNoCapture++;
            else if (!(depthTex = StCapture(cap, &dw, &dh))) g_st.monoStale++;
            else if (!StGateOpen()) g_st.monoEnc++;
            else {
                stp.depth = depthTex; stp.depthState = D3D12_RESOURCE_STATE_COMMON; stp.A = (float)zA; stp.B = (float)zB; stp.linear = linearZ;
                stp.zmin = (float)g_cfg.zMin; stp.steps = g_cfg.steps;
                for (int e = 0; e < 2; ++e) { stp.k[e] = (float)StereoK(p.eyeX[e], p.tan); }
                p.stereo = p.eyeX[0] != 0 || p.eyeX[1] != 0; p.cap = cap;
                if (p.stereo) { stPtr = &stp; g_st.stereoFrames++; if (paired) g_st.capPairedWait++; else if (pending) g_st.capPending++; else g_st.capLatest++; } else g_st.monoOff++;
            }
        }
        std::string why;
        bool ok = g_copier->Submit(q, bb, D3D12_RESOURCE_STATE_PRESENT, s, vps, 2, reg, g_cfg.decode, &why, stPtr);
        if (ok && depthTex) StProbeSubmit(q, depthTex, dw, dh);   // plausibility gate: as often as the readback completes
        bool geoNow = ok && !g_geoLogged.exchange(true), dumpNow = ok && g_dumpReq.exchange(false);
        if (geoNow || dumpNow) {
            std::string geo = GeometryText(p.tan, rc, (double)bd.Width, (double)bd.Height, wideNow);
            if (geoNow) Logf("VR geometry (first copy): back buffer %llux%u %s, game projection xs %.6f ys %.6f (aspect %.4f), crop %s %.4f %.4f %.4f %.4f; %s",
                             (unsigned long long)bd.Width, bd.Height, FmtName(bd.Format), xs, ys, ys / xs, g_cfg.crop == 0 ? "auto" : g_cfg.crop == 1 ? "full" : "manual", rc.x0, rc.y0, rc.x1, rc.y1, geo.c_str());
            if (dumpNow) {
                std::string info = Fmt("vrhook VR dump, frame %u\r\nback buffer %llux%u %s (Present-time copy source)\r\ngame projection (b2) xs %.6f ys %.6f -> aspect %.4f, %s\r\n"
                                       "crop %s: u %.4f..%.4f v %.4f..%.4f\r\neye image %ux%u per eye, slot %d (two eyes side by side, %s)\r\nlayer: %s, %s, decode %d, lag %d%s\r\n%s\r\nstereo: %s\r\n",
                                       frame, (unsigned long long)bd.Width, bd.Height, FmtName(bd.Format), xs, ys, ys / xs, id.any && id.xs > 0 ? "this frame's b2" : "last known b2",
                                       g_cfg.crop == 0 ? "auto" : g_cfg.crop == 1 ? "full" : "manual", rc.x0, rc.x1, rc.y0, rc.y1, g_eyeW, g_eyeH, s,
                                       p.eye >= 0 ? (p.eye ? "ALTERNATE EYES: this is a RIGHT eye frame (in both halves)" : "ALTERNATE EYES: this is a LEFT eye frame (in both halves)") : p.stereo ? "STEREO: left/right synthesised from the picture + depth" : "MONO: same picture",
                                       p.screen ? "SCREEN mode" : p.tagged ? "tagged head pose" : p.approx ? "approx (newest applied) head pose" : "latest head pose", wideNow ? "WIDE (one frustum around both eyes)" : "game fov",
                                       g_cfg.decode, lag, measured ? " (measured)" : g_cfg.lag < 0 ? " (auto, not measured yet)" : " (fixed)", geo.c_str(),
                                       p.stereo ? Fmt("capture #%llu, eye x %+.4f / %+.4f m, k %+.5f / %+.5f (picture uv per 1/m), depth %llux%u %s; probe: %s", (unsigned long long)p.cap, p.eyeX[0], p.eyeX[1],
                                                      stp.k[0], stp.k[1], (unsigned long long)dw, dh, linearZ ? "linear" : "device", StProbeText().c_str()).c_str() : StProbeText().c_str());
                DumpRecord(q, bb, g_slot[s].tex, info);
                g_dumpSubmit = true;   // and the image really handed to the compositor (XR thread)
            }
        }
        bb->Release();
        {
            SrwX lk(&g_slotLock);
            g_slot[s].writing = false;
            if (ok) { p.n = ++g_pubN; g_slot[s].meta = p; g_slot[s].copyValue = g_copier->Submitted(); g_slot[s].ready = true; g_lastWritten = s; }
        }
        if (ok && pend && !flat) ConfirmSlot(frame);   // the Signal may have arrived while we were copying
        if (!ok) { g_st.busy++; static int n = 0; if (++n <= 10) Logf("VR: copy skipped: %s", why.c_str()); return; }
        g_st.copies++;
    });
    int64_t us = (int64_t)(QpcToMs(QpcNow() - t0) * 1000);
    g_st.copyUsSum += us; if (us > g_st.copyUsMax.load()) g_st.copyUsMax = us;
    ReleaseSRWLockExclusive(&g_copyLock);
}

// ================================================================ XR thread: newest finished slot -> swapchain image (our queue)
// the newest slot whose copy finished on the GPU and that is newer than what is shown; marks it `reading`
static uint64_t g_altN[2] = {};      // newest frame number taken per eye (XR thread)
static int PickSlot(Published& out) {
    SrwX lk(&g_slotLock);
    UINT64 cdone = g_copier ? g_copier->Completed() : 0;
    int best = -1;
    for (int s = 0; s < kSlots; ++s) {
        const Slot& sl = g_slot[s];
        if (!sl.tex || !sl.ready || sl.writing || sl.meta.unresolved || sl.copyValue > cdone || sl.meta.n <= (sl.meta.eye >= 0 ? g_altN[sl.meta.eye] : g_shownN.load())) continue;
        // alternate eyes: the eye whose shown picture is older comes first, so neither eye can starve
        auto key = [](const Slot& x) { int e = x.meta.eye; return (e >= 0 && g_altN[e] <= g_altN[1 - e] ? 1ull << 60 : 0ull) + x.meta.n; };
        if (best < 0 || key(sl) > key(g_slot[best])) best = s;
    }
    if (best >= 0) { g_slot[best].reading = true; out = g_slot[best].meta; }
    return best;
}
static void UnmarkSlot(int s) { SrwX lk(&g_slotLock); g_slot[s].reading = false; }
// what is currently in the released swapchain image (XR thread only)
struct ShownPlan { bool valid, pattern, stereo, alt; int have; Published em[2]; LayerCfg cfg; EyePlan eye[2]; VrCopyViewport vp[2]; Pose head; };
static ShownPlan g_plan = {};
static uint32_t g_natW = 0, g_natH = 0;   // per-eye size in native/pattern-native mode (>= the slot's eye size)
static VrComposer g_comp;
// alternate eyes: our copy of the newest picture of EACH eye (halves left|right), with the pose each was rendered with
static ID3D12Resource* g_cache = nullptr; static Published g_cacheM[2] = {};
// Draws both eyes of game frame np (slot s) or, with s < 0, only the test pattern at np.pose into img; records plan. `rb`: fake backend readback.
static bool Blit(int s, const Published& np, int imgIdx, ID3D12Resource* img, ID3D12Resource* rb, std::string* why) {
    UINT64 done = g_xFence->GetCompletedValue();
    int k = -1;
    for (int i = 0; i < 3; ++i) if (g_xAllocV[i] <= done) { k = i; break; }
    if (k < 0) { *why = "blit allocators in flight"; if (s >= 0) UnmarkSlot(s); return false; }
    if (FAILED(g_xAlloc[k]->Reset()) || FAILED(g_xList->Reset(g_xAlloc[k], nullptr))) { *why = "blit list reset failed"; if (s >= 0) UnmarkSlot(s); return false; }
    ShownPlan pl = {}; pl.valid = true; pl.cfg = g_cfg.lay; pl.stereo = np.stereo; pl.head = np.pose; pl.pattern = s < 0; pl.cfg.pattern = pl.pattern;
    if (!pl.pattern && np.screen) { pl.cfg.mode = LM_QUAD; pl.cfg.quadDist = np.dist; }   // menu / no head-tracked camera: a flat screen at a finite distance
    if (np.wide || g_cfg.wide) pl.cfg.window = 0;   // the picture fills the eye: a floating window would cut a black strip at each outer edge
    bool nat = pl.cfg.mode == LM_NATIVE;
    Pose ref; { SrwS lk(&g_ringLock); ref = g_ref; }
    ID3D12Resource* src = s >= 0 ? g_slot[s].tex : nullptr;
    D3D12_RESOURCE_BARRIER b = {}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.pResource = src; b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET; b.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    const Published* em[2] = {&np, &np}; Published cm[2]; int half[2] = {0, 1};
    if (src && np.eye >= 0) {
        // this eye's picture -> its half of the cache; the other half keeps the other eye's newest picture
        D3D12_RESOURCE_BARRIER cb[2] = {b, b};
        cb[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        cb[1].Transition.pResource = g_cache; cb[1].Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE; cb[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        g_xList->ResourceBarrier(2, cb);
        D3D12_TEXTURE_COPY_LOCATION to = {g_cache, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, fr = {src, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}; to.SubresourceIndex = fr.SubresourceIndex = 0;
        D3D12_BOX bx = {(UINT)np.eye * g_eyeW, 0, 0, (UINT)(np.eye + 1) * g_eyeW, g_eyeH, 1};
        g_xList->CopyTextureRegion(&to, (UINT)np.eye * g_eyeW, 0, 0, &fr, &bx);
        for (auto& x : cb) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
        g_xList->ResourceBarrier(2, cb);
        cm[0] = g_cacheM[0]; cm[1] = g_cacheM[1]; cm[np.eye] = np;
        const Published& o = cm[1 - np.eye];
        bool pair = o.valid && QpcToMs(np.copyQpc - o.copyQpc) < 200;
        pl.alt = true; pl.have = pair ? 3 : 1 << np.eye;
        if (!pair) { cm[1 - np.eye] = np; half[0] = half[1] = np.eye; }   // the other eye's picture is missing or old: this one for both
        em[0] = &cm[0]; em[1] = &cm[1]; pl.em[0] = cm[0]; pl.em[1] = cm[1];
        if (pair) g_st.altPairs++; else g_st.altSingle++;
        src = nullptr;
    }
    if (src) g_xList->ResourceBarrier(1, &b);
    g_comp.Begin(g_xList, k, pl.alt ? g_cache : src, imgIdx);
    float w = (float)(nat ? g_natW : g_eyeW), h = (float)(nat ? g_natH : g_eyeH);
    for (int e = 0; e < 2; ++e) {
        const Published& pe = *em[e];
        if (pl.alt && pl.have != 3) {   // one picture for both eyes: both eyes at its camera
            double same[2] = {pe.eyeX[pe.eye], pe.eyeX[pe.eye]}; Pose vr[2] = {pe.viewRel[0], pe.viewRel[1]}; LayerCfg c1 = pl.cfg; c1.window = 0;
            pl.eye[e] = PlanEye(c1, e, pe.pose, pe.tan, true, same, vr, pe.viewTan);
        } else pl.eye[e] = PlanEye(pl.cfg, e, pe.pose, pe.tan, pe.stereo, pe.eyeX, pe.viewRel, pe.viewTan);
        pl.vp[e] = {e * (float)(nat ? g_natW : g_eyeW), 0, w, h};
        int from = pl.cfg.swapEyes ? 1 - e : e;                       // swapeyes: the pictures change sides, poses/fov/rects stay
        EyePlan draw = pl.eye[e];
        if (from != e) { const Published& po = *em[from]; EyePlan o = PlanEye(pl.cfg, from, po.pose, po.tan, po.stereo, po.eyeX, po.viewRel, po.viewTan); draw.cam = o.cam; for (int i = 0; i < 4; ++i) draw.clip[i] = o.clip[i]; }
        g_comp.Eye(g_xList, draw, em[from]->tan, half[from], pl.vp[e], pl.pattern, pl.cfg.mode == LM_QUAD ? 0 : from + 1, ref);
    }
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    if (src) g_xList->ResourceBarrier(1, &b);
    if (rb) {   // fake backend: read the "swapchain image" back right after the draw
        b.Transition.pResource = img; b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET; b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        g_xList->ResourceBarrier(1, &b);
        D3D12_TEXTURE_COPY_LOCATION dst = {rb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}; dst.PlacedFootprint = g_rbFp;
        D3D12_TEXTURE_COPY_LOCATION sl = {img, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}; sl.SubresourceIndex = 0;
        g_xList->CopyTextureRegion(&dst, 0, 0, 0, &sl, nullptr);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        g_xList->ResourceBarrier(1, &b);
    }
    if (FAILED(g_xList->Close())) { *why = "blit list Close failed"; if (s >= 0) UnmarkSlot(s); return false; }
    ID3D12CommandList* l[] = {g_xList};
    g_xq->ExecuteCommandLists(1, l);
    g_xq->Signal(g_xFence, ++g_xValue);
    g_xAllocV[k] = g_xValue;
    g_plan = pl;
    if (np.eye >= 0) { g_cacheM[np.eye] = np; g_altN[np.eye] = np.n; } else if (s >= 0) g_altN[0] = g_altN[1] = np.n;
    if (s >= 0) { SrwX lk(&g_slotLock); g_slot[s].readValue = g_xValue; g_slot[s].reading = false; }
    if (s >= 0 && g_dumpSubmit.exchange(false)) DumpRecord(g_xq, nullptr, img, Fmt("image handed to the compositor: layer=%s, per-eye rect %.0fx%.0f\r\n", LayerName(pl.cfg.mode), w, h), L"-submitted");
    return true;
}
// the pose/fov/projection data of a pattern frame (no game picture involved)
static Published PatternFrame(const Pose& head, const Pose viewRel[2], const double viewTan[2][4]) {
    Published p = {}; p.valid = true; p.pose = head; p.tagged = true; p.eye = -1;
    for (int e = 0; e < 2; ++e) { p.viewRel[e] = viewRel[e]; p.eyeX[e] = viewRel[e].p.x; memcpy(p.viewTan[e], viewTan[e], sizeof(p.viewTan[e])); }
    if (g_lastXs > 0 && g_lastYs > 0) GameTangents(g_lastXs, g_lastYs, p.tan); else { p.tan[0] = p.tan[1] = 0.829; p.tan[2] = p.tan[3] = 0.4663; }
    return p;
}
// audit: per eye, what the runtime reports now against what we submit (once per session and after every settings change)
static void AuditLog(const Pose& head, const Pose viewRel[2], const double viewTan[2][4]) {
    static LayerCfg last; static bool lastSt = false; static uint64_t ses = ~0ull; static int lines = 0;
    if (!g_plan.valid) return;
    static int64_t prev = 0;
    bool same = !memcmp(&last, &g_plan.cfg, sizeof(last)) && lastSt == g_plan.stereo && ses == (uint64_t)g_ses;
    if (same && QpcToMs(QpcNow() - prev) < 30000) return;
    if (same && ++lines > 6) return;
    if (!same) lines = 0;
    last = g_plan.cfg; lastSt = g_plan.stereo; ses = (uint64_t)g_ses; prev = QpcNow();
    auto deg = [](double t) { return std::atan(t) * 57.29578; };
    for (int e = 0; e < 2; ++e) {
        const Pose& v = viewRel[e]; const EyePlan& p = g_plan.eye[e]; Pose now = Compose(head, v), rel = RelativeTo(now, p.pose);
        Logf("VR AUDIT %s eye: runtime (xrLocateViews): offset from the head %+.2f %+.2f %+.2f mm, rotated against the head by %.3f deg, fov L%.2f R%.2f U%.2f D%.2f | submitted (layer=%s%s%s): %s pose vs the runtime's eye now "
             "%+.1f %+.1f %+.1f mm, %.2f deg (= head motion since that frame%s), fov L%.2f R%.2f U%.2f D%.2f, imageRect x %.0f y 0 %.0fx%.0f, array 0",
             e ? "RIGHT" : "LEFT ", v.p.x * 1000, v.p.y * 1000, v.p.z * 1000, 2 * std::acos(std::min(1.0, std::fabs(v.q.w))) * 57.29578, deg(viewTan[e][0]), deg(viewTan[e][1]), deg(viewTan[e][2]), deg(viewTan[e][3]),
             LayerName(g_plan.cfg.mode), g_plan.pattern ? ", TEST PATTERN" : g_plan.stereo ? ", stereo" : ", mono", g_plan.cfg.swapEyes ? ", SWAPPED" : "", g_plan.cfg.mode == LM_QUAD || g_plan.cfg.mode == LM_QUAD2 ? "quad" : "view",
             rel.p.x * 1000, rel.p.y * 1000, rel.p.z * 1000, 2 * std::acos(std::min(1.0, std::fabs(rel.q.w))) * 57.29578, g_plan.cfg.mode == LM_NATIVE ? "" : " + the layer's own placement",
             deg(p.out[0]), deg(p.out[1]), deg(p.out[2]), deg(p.out[3]), g_plan.cfg.sameRect ? 0.f : g_plan.vp[e].x, g_plan.vp[e].w, g_plan.vp[e].h);
    }
}
// our own queue (the OpenXR session's binding queue): HIGH priority if the driver allows it
static bool XQueue(ID3D12Device* dev) {
    D3D12_COMMAND_QUEUE_DESC qd = {D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_QUEUE_PRIORITY_HIGH, D3D12_COMMAND_QUEUE_FLAG_NONE, 0};
    HRESULT hr = dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&g_xq));
    if (FAILED(hr)) { qd.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL; hr = dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&g_xq)); }
    if (FAILED(hr)) { Logf("VR: own queue creation failed 0x%08lX", hr); g_xq = nullptr; return false; }
    Logf("VR: own %s-priority DIRECT queue %p (OpenXR binding queue + blits into the swapchain image)", qd.Priority == D3D12_COMMAND_QUEUE_PRIORITY_HIGH ? "HIGH" : "NORMAL", (void*)g_xq);
    return true;
}
// blit list/fence and the slot textures (same description as the swapchain image)
static bool XResources(ID3D12Device* dev, const D3D12_RESOURCE_DESC& imgDesc) {
    bool ok = SUCCEEDED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_xFence)));
    for (int i = 0; ok && i < 3; ++i) ok = SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g_xAlloc[i])));
    ok = ok && SUCCEEDED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_xAlloc[0], nullptr, IID_PPV_ARGS(&g_xList)));
    if (ok) g_xList->Close();
    g_xValue = 0; memset(g_xAllocV, 0, sizeof(g_xAllocV));
    D3D12_HEAP_PROPERTIES dh = {D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d = imgDesc; d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET; d.MipLevels = 1; d.DepthOrArraySize = 1; d.SampleDesc = {1, 0}; d.Alignment = 0;
    d.Width = 2 * g_eyeW; d.Height = g_eyeH;   // the picture only; the swapchain image may be larger (native layer)
    SrwX lk(&g_slotLock);
    for (int s = 0; ok && s < kSlots; ++s) {
        g_slot[s] = {};
        HRESULT hr = dev->CreateCommittedResource(&dh, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&g_slot[s].tex));
        if (FAILED(hr)) { Logf("VR: slot texture %d (%llux%u fmt %d) failed 0x%08lX", s, (unsigned long long)d.Width, d.Height, (int)d.Format, hr); ok = false; }
    }
    if (ok) ok = SUCCEEDED(dev->CreateCommittedResource(&dh, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&g_cache)));
    g_cacheM[0] = g_cacheM[1] = {}; g_altN[0] = g_altN[1] = 0;
    g_lastWritten = -1; g_pubN = 0; g_shownN = 0; g_shown = {};
    if (ok) Logf("VR: %d slots %llux%u fmt %d (game frames copied at Present; the XR thread shows the newest finished one)", kSlots, (unsigned long long)d.Width, d.Height, (int)d.Format);
    else Logf("VR: blit/slot setup failed");
    return ok;
}
// waits (bounded) until our queue finished its blits; false if it did not
static bool XWaitIdle() {
    if (!g_xFence || !g_xValue || g_xFence->GetCompletedValue() >= g_xValue) return true;
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (ev) { if (SUCCEEDED(g_xFence->SetEventOnCompletion(g_xValue, ev))) WaitForSingleObject(ev, 2000); CloseHandle(ev); }
    return g_xFence->GetCompletedValue() >= g_xValue;
}
// after the copier and the XR runtime are done with them; objects are released only if all our GPU work finished
static void XTeardown(bool release) {
    if (!XWaitIdle()) { release = false; Logf("VR: our queue did not finish in 2 s: its objects are leaked on purpose"); }
    SrwX lk(&g_slotLock);
    for (auto& s : g_slot) { if (release && s.tex) s.tex->Release(); s = {}; }
    if (release) {
        g_comp.Release();
        if (g_cache) g_cache->Release();
        if (g_xList) g_xList->Release();
        for (auto& a : g_xAlloc) if (a) a->Release();
        if (g_xFence) g_xFence->Release();
        if (g_xq) g_xq->Release();
    }
    g_cache = nullptr; g_xList = nullptr; for (auto& a : g_xAlloc) a = nullptr; g_xFence = nullptr; g_xq = nullptr; g_xValue = 0;
    g_lastWritten = -1;
}

static std::string StereoText() {
    std::string lay = Fmt("layer=%s%s%s; ", LayerName(g_plan.cfg.mode), g_plan.pattern ? " TEST PATTERN" : "", g_plan.cfg.swapEyes ? " SWAPPED EYES" : "");
    if (g_plan.valid && !g_plan.pattern) lay += Fmt("picture %s covers left eye %.1f%%, right eye %.1f%%; ", g_shown.wide ? "(WIDE)" : "(game fov)", 100 * PlanCoverage(g_plan.eye[0]), 100 * PlanCoverage(g_plan.eye[1]));
    lay += Fmt("pose age in THIS window avg %.1f ms; layers with a pose older than %.0f ms: no Present %llu, game stalled %llu, no camera %llu, refused %llu, old view %llu; identities over %.0f ms replaced by the newest pose %llu; ",
               g_st.winN ? g_st.winSum / g_st.winN : 0.0, vrmatch::kOldMs, (unsigned long long)g_st.old[1], (unsigned long long)g_st.old[2], (unsigned long long)g_st.old[3], (unsigned long long)g_st.old[4], (unsigned long long)g_st.old[5], kMaxPoseMs, (unsigned long long)g_st.oldPose.load());
    lay += Fmt("flat screen %s (%s): frames %llu, dropped while switching %llu; HUD passes placed %llu, motion vectors cleared %llu; ", VrFlat() ? "ON" : "off", vrmenu::Name(g_menuMode), (unsigned long long)g_st.flatFrames.load(), (unsigned long long)g_st.dropSwitch.load(), (unsigned long long)g_st.hudPasses.load(), (unsigned long long)g_st.blurClears.load());
    { NatStats n = GameNatStats(); lay += Fmt("nativeproj=%d: main view copies the game made with the wide frustum itself %llu, with another projection %llu (aspect setter %s: ours kept %u times; stored beside the fov %u, put back by the game %u); ", g_cfg.nativeProj, (unsigned long long)n.match, (unsigned long long)n.other, n.hooked ? "hooked" : "NOT hooked", n.kept, n.writes, n.putBack); }
    { LightStats n = CamLightStats(); lay += Fmt("light blocks: right by themselves %llu, wrong projection %llu, wrong view %llu; inverse projection blocks right %llu, wrong %llu; rewritten %llu + %llu, failed %llu; ",
        (unsigned long long)n.same, (unsigned long long)n.proj, (unsigned long long)n.view, (unsigned long long)n.invSame, (unsigned long long)n.invOther, (unsigned long long)n.fixed, (unsigned long long)n.invFixed, (unsigned long long)n.failed); }
    lay += Fmt("frame identity: by the host's wait %llu, signal pending at the Present %llu (confirmed %llu / corrected before showing %llu), newest submission %llu; wide frames %llu; dropped: unknown camera (mono) %llu, half-wide %llu; %s; ",
               (unsigned long long)g_st.idWait.load(), (unsigned long long)g_st.idPending.load(), (unsigned long long)g_st.idConfirmed.load(), (unsigned long long)g_st.idCorrected.load(), (unsigned long long)g_st.idNewest.load(),
               (unsigned long long)g_st.wideFrames.load(), (unsigned long long)g_st.dropUnmatched.load(), (unsigned long long)g_st.dropMixed.load(), GameViewText().c_str());
    double gms = -1;
    if (TryAcquireSRWLockExclusive(&g_copyLock)) { if (g_copier) gms = g_copier->GpuMsAvg(true); ReleaseSRWLockExclusive(&g_copyLock); }
    const Published& p = g_shown;
    if (g_cfg.alt || g_st.altEye0.load() + g_st.altEye1.load())
        lay += Fmt("ALTERNATE EYES %s: game frames tagged left %llu / right %llu, dropped because the eye was not certain %llu; shown as a pair %llu, one eye's picture for both %llu; age difference left/right now %.1f ms; ", GameAltEye() ? "on" : "off",
                   (unsigned long long)g_st.altEye0.load(), (unsigned long long)g_st.altEye1.load(), (unsigned long long)g_st.altUntagged.load(), (unsigned long long)g_st.altPairs.load(), (unsigned long long)g_st.altSingle.load(),
                   g_plan.alt ? std::fabs(QpcToMs(g_plan.em[0].copyQpc - g_plan.em[1].copyQpc)) : 0.0);
    return lay + Fmt("STEREO %s: frames stereo %llu, mono (stereo=0 %llu, no capture for the window %llu, capture overwritten %llu, DEPTH GATE CLOSED %llu); capture pairing via the host's wait %llu, signal still pending %llu (checked later: agree %llu / DISAGREE %llu), newest (one queue) %llu; "
               "%s; last layer %s (eye x %+.4f / %+.4f m); our copy GPU time avg %.3f ms (timestamps, includes waiting for the shared GPU); depth: %s",
               g_cfg.stereo ? "on" : "OFF (vr.ini stereo=0)", (unsigned long long)g_st.stereoFrames.load(), (unsigned long long)g_st.monoOff.load(), (unsigned long long)g_st.monoNoCapture.load(),
               (unsigned long long)g_st.monoStale.load(), (unsigned long long)g_st.monoEnc.load(), (unsigned long long)g_st.capPairedWait.load(), (unsigned long long)g_st.capPending.load(), (unsigned long long)g_pendAgree.load(), (unsigned long long)g_pendDisagree.load(), (unsigned long long)g_st.capLatest.load(),
               StStatsText().c_str(), p.valid ? (p.stereo ? "STEREO" : "mono") : "none", p.eyeX[0], p.eyeX[1], gms, StProbeText().empty() ? "no probe yet" : StProbeText().c_str());
}
// statistics line (every 5 s)
static void StatsLine(const char* where) {
    if (g_quiet) {   // packaged mod: once a minute
        static double last = -100; double now = NowSec();
        if (!g_st.xrFrames.load() || (now - last < 60 && strcmp(where, "teardown") != 0)) return;
        last = now;
    }
    uint64_t c = g_st.copies.load();
    Published p = g_shown;
    bool measured = false; int lag = EffectiveLag(&measured);
    uint64_t tg = g_st.tagged.load(), ap = g_st.approx.load(), un = g_st.untagged.load(), tot = tg + ap + un;
    Logf("VR stats (%s): xr frames %llu (display period %.2f ms = %.1f Hz predicted, xrWaitFrame interval avg %.2f max %.2f ms; layers %llu, empty: no game frame yet %llu, shouldRender=false %llu); "
         "game frames copied %llu (skipped: GPU busy %llu, no free slot %llu, lock busy %llu), shown as NEW layer %llu, re-shown (repeat refreshes) %llu, finished but never shown %llu, blit fail/image wait %llu/%llu; "
         "Present-thread time avg %.3f ms max %.3f ms; frame lag %d (%s); pairing: tagged %llu (%.1f%%), approx %llu, untagged %llu; b2 views matched %llu / not %llu; lag-0 peek hit %llu miss %llu, "
         "peek vs after-Present agree %llu / DISAGREE %llu; layer pose age at display avg %.1f ms max %.1f ms; pose write -> Present copy avg %.1f ms max %.1f ms; pose writes %llu (invalid %llu); "
         "last layer: %s, seq %u, window %u, fov L%.1f R%.1f U%.1f D%.1f deg; %s; %s; %s",
         where, (unsigned long long)g_st.xrFrames.load(), g_st.period / 1e6, g_st.period > 0 ? 1e9 / g_st.period : 0.0, g_st.waitDtN ? g_st.waitDtSum / g_st.waitDtN : 0.0, g_st.waitDtMax,
         (unsigned long long)g_st.layers.load(), (unsigned long long)g_st.emptyNoFrame.load(), (unsigned long long)g_st.emptyNoRender.load(),
         (unsigned long long)c, (unsigned long long)g_st.busy.load(), (unsigned long long)g_st.slotBusy.load(), (unsigned long long)g_st.lockBusy.load(),
         (unsigned long long)g_st.newFrames.load(), (unsigned long long)g_st.repeats.load(), (unsigned long long)g_st.dropped.load(), (unsigned long long)g_st.blitFail.load(), (unsigned long long)g_st.waitTimeout.load(),
         c ? g_st.copyUsSum.load() / 1000.0 / c : 0.0, g_st.copyUsMax.load() / 1000.0, lag, measured ? "MEASURED from the host's fences" : g_cfg.lag >= 0 ? "fixed in vr.ini" : "auto, not measured yet",
         (unsigned long long)tg, tot ? 100.0 * tg / tot : 0.0, (unsigned long long)ap, (unsigned long long)un,
         (unsigned long long)g_st.appliedMatched.load(), (unsigned long long)g_st.appliedMiss.load(), (unsigned long long)g_st.peekHit.load(), (unsigned long long)g_st.peekMiss.load(),
         (unsigned long long)g_st.peekAgree.load(), (unsigned long long)g_st.peekDisagree.load(),
         g_st.ageN ? g_st.ageSum / g_st.ageN : 0.0, g_st.ageMax, g_st.latN ? g_st.latSum / g_st.latN : 0.0, g_st.latMax,
         (unsigned long long)g_st.poseWrites.load(), (unsigned long long)g_st.poseInvalid.load(),
         !p.valid ? "none yet" : p.screen ? "SCREEN (menu or no live game camera)" : p.tagged ? "tagged head pose" : p.approx ? "approx head pose (newest applied view)" : "latest head pose (untagged)",
         p.seq, p.frame, std::atan(p.tan[0]) * 57.29578, std::atan(p.tan[1]) * 57.29578, std::atan(p.tan[2]) * 57.29578, std::atan(p.tan[3]) * 57.29578, LagText().c_str(), VrStateText().c_str(),
         StereoText().c_str());
    g_st.winSum = 0; g_st.winN = 0;
    g_st.copyUsMax = 0; g_st.ageMax = 0; g_st.latMax = 0; g_st.waitDtMax = 0;
}

static bool CopierSetup(ID3D12Device* dev, DXGI_FORMAT fmt, const std::vector<ID3D12Resource*>& imgs) {
    if (!g_comp.Init(dev, fmt, [](const char* s) { Logf("VR %s", s); })) return false;
    for (size_t i = 0; i < imgs.size(); ++i) g_comp.SetTarget((int)i, imgs[i]);
    g_plan = {};
    VrCopier* c = new VrCopier();
    if (!c->Init(dev, fmt, [](const char* s) { Logf("VR %s", s); })) { delete c; return false; }
    for (int s = 0; s < kSlots; ++s) c->SetTarget(s, g_slot[s].tex);   // the copier draws into the SLOTS
    AcquireSRWLockExclusive(&g_copyLock); g_copier = c; g_acquired = -1; g_waited = false; g_eyeImgs = imgs; ReleaseSRWLockExclusive(&g_copyLock);
    return true;
}
// stop copying; true if all our GPU work finished (then images may be destroyed)
static bool CopierTeardown() {
    g_copyOn = false;
    AcquireSRWLockExclusive(&g_copyLock);   // the Present thread holds it for a few ms at most
    VrCopier* c = g_copier; g_copier = nullptr;
    int acquired = g_acquired; bool waited = g_waited; g_acquired = -1; g_waited = false; g_eyeImgs.clear(); g_dumpReq = false;
    ReleaseSRWLockExclusive(&g_copyLock);
    if (acquired >= 0 && waited && g_swap != XR_NULL_HANDLE) { XrSwapchainImageReleaseInfo ri = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO}; g_f.xrReleaseSwapchainImage(g_swap, &ri); }
    bool idle = true;
    if (c) { idle = c->WaitIdle(2000); c->Shutdown(idle ? 0 : 1); if (idle) delete c; }
    g_shown = {};
    return idle;
}
static ID3D12CommandQueue* WaitForQueue(ID3D12Device** dev) {
    for (int i = 0; i < 100 && !g_stopReq.load(); ++i) {
        { SrwS lk(&g_scLock); if (g_gameQ) { g_gameQ->AddRef(); ID3D12CommandQueue* q = g_gameQ; if (SUCCEEDED(q->GetDevice(IID_PPV_ARGS(dev)))) return q; q->Release(); } }
        Sleep(50);
    }
    return nullptr;
}
// per display frame, after the head pose: the layer's statistics
static void NoteShown(int64_t displayTime, bool isNew) {
    if (!g_shown.valid) return;
    if (isNew) g_st.newFrames++;
    if (isNew && g_shown.poseQpc) { double lat = QpcToMs(g_shown.copyQpc - g_shown.poseQpc); g_st.latSum += lat; g_st.latN++; g_st.latMax = std::max(g_st.latMax, lat); }
    if (!isNew) g_st.repeats++;
    if (g_shown.poseXrTime) { double age = (displayTime - g_shown.poseXrTime) / 1e6; g_st.ageSum += age; g_st.ageN++; g_st.ageMax = std::max(g_st.ageMax, age); g_st.winSum += age; g_st.winN++;
        int64_t n = QpcNow(); double pres = QpcToMs(n - g_presQpc.load()), cam = QpcToMs(n - g_camQpc.load()), copy = QpcToMs(n - g_shown.copyQpc); uint32_t sig = g_sigSince.load();
        int why = vrmatch::WhyOld(age, copy, pres, cam, sig);
        if (why) {
            static double last[vrmatch::OLD_COUNT] = {}; double now = NowSec(); g_st.old[why]++;
            if (now - last[why] > 1) { last[why] = now;
                Logf("VR OLD PICTURE: %s. Pose %.0f ms old at display, picture copied %.0f ms ago (seq %u of %u, eye %d); last Present %.0f ms ago, last submission with the main camera %.0f ms ago, %u render queue signals since; refused so far: eye not certain %llu, unknown camera %llu, half-wide %llu, after a menu %llu",
                     vrmatch::OldName(why), age, copy, g_shown.seq, g_lastSeq, g_shown.eye, pres, cam, sig, (unsigned long long)g_st.altUntagged.load(), (unsigned long long)g_st.dropUnmatched.load(), (unsigned long long)g_st.dropMixed.load(), (unsigned long long)g_st.dropSwitch.load()); }
        }
    }
}

// a session begins to run (first start, headset put on again, reconnect): nothing timed before it counts
static std::atomic<bool> g_sessRan{false};
static void SessionUp() {
    int64_t n = QpcNow(); g_camQpc = n; g_presQpc = n; g_sigSince = 0; g_lastTaggedQpc = 0;
    g_sessRan = true; g_ran = true; g_sessionLive = true; g_copyOn = true;
}
// ---------------------------------------------------------------- fake backend (test only)
static int g_fakeLost = 0;   // 0 not yet, 1 lost, 2.. failed reconnects
static void FakeRun() {
    if (g_fakeLost == 1 || g_fakeLost == 2) { ++g_fakeLost; Logf("VR FAKE: no headset (injected)"); return; }
    ID3D12Device* dev = nullptr; ID3D12CommandQueue* q = WaitForQueue(&dev);
    if (!q) { Logf("VR FAKE: no swap chain with a D3D12 queue yet; nothing started"); return; }
    g_eyeW = 512; g_eyeH = 512; g_natW = 512; g_natH = 512;
    D3D12_HEAP_PROPERTIES dh = {D3D12_HEAP_TYPE_DEFAULT}, rh = {D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC d = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 2 * g_eyeW, g_eyeH, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    UINT64 tot = 0; dev->GetCopyableFootprints(&d, 0, 1, 0, &g_rbFp, nullptr, nullptr, &tot);
    D3D12_RESOURCE_DESC bd = {D3D12_RESOURCE_DIMENSION_BUFFER, 0, tot, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    bool ok = SUCCEEDED(dev->CreateCommittedResource(&dh, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&g_fakeImg))) &&
              SUCCEEDED(dev->CreateCommittedResource(&rh, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&g_fakeRb)));
    std::vector<ID3D12Resource*> imgs = {g_fakeImg};
    if (!ok || !XQueue(dev) || !XResources(dev, d) || !CopierSetup(dev, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, imgs)) {
        Logf("VR FAKE: setup failed"); XTeardown(true);
        if (g_fakeImg) g_fakeImg->Release(); if (g_fakeRb) g_fakeRb->Release(); g_fakeImg = g_fakeRb = nullptr;
        q->Release(); dev->Release(); return;
    }
    Logf("VR FAKE: running on the game's device %p, copies on the swap chain's queue %p %s, blits on our queue %p: synthetic head (still 6 s, then yaw sway +-10 deg at 0.25 Hz and +-5 cm x), %.0f Hz, eye image 2x%ux%u R8G8B8A8_UNORM_SRGB",
         (void*)dev, (void*)q, QueueLabel(q).c_str(), (void*)g_xq, g_cfg.fakeHz, g_eyeW, g_eyeH);
    SessionUp(); g_vs = VS_RUNNING; g_steady.Arm(); g_worn = true;
    double t0 = NowSec(), lastStats = t0, lastRb = t0, lastWait = t0, lastCfg = t0; ShownPlan rbPlan = {}; UINT64 rbValue = 0; Published rbMeta = {};
    const double tanF[4] = {1.0, 1.0, 1.0, 1.0};   // 90 deg square fake eye
    while (!g_stopReq.load()) {
        Sleep((DWORD)(1000.0 / g_cfg.fakeHz));
        if (g_cfg.fakeLose > 0 && !g_fakeLost && NowSec() - t0 > g_cfg.fakeLose) { g_fakeLost = 1; Logf("VR FAKE: session LOST (injected)"); break; }
        double now = NowSec(); double dt = (now - lastWait) * 1000; lastWait = now;
        g_st.waitDtSum += dt; g_st.waitDtN++; g_st.waitDtMax = std::max(g_st.waitDtMax, dt); g_st.period = (int64_t)(1e9 / g_cfg.fakeHz);
        double t = now - t0, s = t < 6 ? 0 : std::sin(2 * 3.14159265358979 * 0.25 * (t - 6));
        Pose head = {QAxisAngle({0, 1, 0}, -10 * s * 3.14159265358979 / 180), {0.05 * s, 1.6, 0}};   // XR: -angle about +y = turn right
        double tan[2][4]; for (int e = 0; e < 2; ++e) for (int k = 0; k < 4; ++k) tan[e][k] = tanF[k];
        // the native layer uses a Quest-2-like asymmetric fov and slightly canted views (1 deg, to test the remapping)
        const double tanN[2][4] = {{1.28, 1.0, 1.11, 1.19}, {1.0, 1.28, 1.11, 1.19}};
        if (now - lastCfg > 1) { lastCfg = now; ReloadCfg(); }
        if (g_cfg.lay.mode == LM_NATIVE) memcpy(tan, tanN, sizeof(tan));
        double cant = g_cfg.lay.mode == LM_NATIVE ? 1.0 * 3.14159265358979 / 180 : 0;
        Pose eo[2] = {{QAxisAngle({0, 1, 0}, cant), {-0.032, 0, 0}}, {QAxisAngle({0, 1, 0}, -cant), {0.032, 0, 0}}};
        int64_t dispNs = (int64_t)(now * 1e9) + g_st.period;   // fake "predicted display time" in ns
        PublishHead(head, tan, eo, dispNs);
        g_st.xrFrames++;
        bool pat = g_cfg.lay.pattern;
        Published np; int sl = pat ? -1 : PickSlot(np);
        if (pat) np = PatternFrame(head, eo, tan);
        AuditLog(head, eo, tan);
        bool wantRb = rbValue == 0 && now - lastRb > g_cfg.fakeRb;
        bool isNew = false;
        if (sl >= 0 || pat) {
            std::string why;
            if (Blit(sl, np, 0, g_fakeImg, wantRb ? g_fakeRb : nullptr, &why)) {
                g_shown = np; if (!pat) g_shownN = np.n; isNew = true;
                if (wantRb) { rbValue = g_xValue; rbMeta = np; rbPlan = g_plan; lastRb = now; }
            } else { g_st.blitFail++; static int n = 0; if (++n <= 10) Logf("VR FAKE: blit failed: %s", why.c_str()); }
        }
        if (g_shown.valid) { g_st.layers++; NoteShown(dispNs, isNew); } else g_st.emptyNoFrame++;
        if (NowSec() - lastStats > 5) { lastStats = NowSec(); StatsLine("fake"); }
        if (rbValue && g_xFence->GetCompletedValue() >= rbValue) {
            uint8_t* m = nullptr; D3D12_RANGE rr = {0, (SIZE_T)tot};
            if (SUCCEEDED(g_fakeRb->Map(0, &rr, (void**)&m))) {
                // bright blobs per eye: runs of columns with bright pixels (gap >= 3 columns ends a blob)
                struct Blob { double cx, cy, n; int x0, x1; };
                std::vector<Blob> blobs[2];
                for (int e = 0; e < 2; ++e) {
                    std::vector<double> colN(g_eyeW, 0), colY(g_eyeW, 0);
                    for (UINT y = 0; y < g_eyeH; ++y) for (UINT x = 0; x < g_eyeW; ++x) if (m[g_rbFp.Offset + y * g_rbFp.Footprint.RowPitch + (e * g_eyeW + x) * 4] > 128) { colN[x]++; colY[x] += y; }
                    int gap = 99; Blob b = {};
                    for (UINT x = 0; x <= g_eyeW; ++x) {
                        bool on = x < g_eyeW && colN[x] > 0;
                        if (on) { if (gap >= 3 && b.n > 0) { blobs[e].push_back(b); b = {}; } if (b.n == 0) b.x0 = (int)x; b.x1 = (int)x; b.cx += x * colN[x]; b.cy += colY[x]; b.n += colN[x]; gap = 0; }
                        else ++gap;
                    }
                    if (b.n > 0) blobs[e].push_back(b);
                    for (auto& bl : blobs[e]) { bl.cx /= bl.n; bl.cy /= bl.n; }
                }
                D3D12_RANGE nw = {0, 0}; g_fakeRb->Unmap(0, &nw);
                // expected eye-image x of vrtest5's bars (cockpit-eye coordinates, LH): far bar (0, 0, 10) always; near bar
                // (-0.25, 0, 1.0) only with --stereo. Each eye is seen from the layer's eye pose: pose * (eyeX, 0, 0) in stereo,
                // the head centre in mono. If picture and layer pose belong together the error is ~0.
                const Vec3 bars[2] = {{0, 0, 10}, {-0.25, 0, 1.0}};
                double meas[2][2] = {{-1, -1}, {-1, -1}}, expc[2][2] = {};
                std::string s2;
                double tl = rbPlan.eye[0].out[0], tr = rbPlan.eye[0].out[1];
                for (int e = 0; e < 2; ++e) {
                    int from = rbPlan.cfg.swapEyes ? 1 - e : e;
                    if (rbPlan.alt) rbMeta = rbPlan.em[from];
                    Pose eyeP = rbMeta.pose;
                    if (rbMeta.stereo) eyeP.p = VAdd(eyeP.p, QRotate(eyeP.q, {rbMeta.eyeX[from], 0, 0}));
                    Pose rel = RelativeTo(g_ref, eyeP);
                    Quat lq = ToLH(rel.q); Vec3 lp = ToLH(rel.p);
                    for (int k = 0; k < 2; ++k) {
                        Vec3 loc = QRotate(QConj(lq), VSub(bars[k], lp));
                        double pu, pv; PlanProject(rbPlan.eye[e], loc.x / loc.z, loc.y / loc.z, pu, pv); expc[e][k] = pu * rbPlan.vp[e].w - 0.5;
                        double best = 30;
                        for (auto& bl : blobs[e]) if (std::fabs(bl.cx - expc[e][k]) < best && bl.x1 - bl.x0 < 40) { best = std::fabs(bl.cx - expc[e][k]); meas[e][k] = bl.cx; }
                    }
                    s2 += Fmt(" %s eye: %zu blob(s), far bar x %.2f (expected %.2f), near bar x %.2f (expected %.2f);", e ? "right" : "left", blobs[e].size(), meas[e][0], expc[e][0], meas[e][1], expc[e][1]);
                }
                double err = meas[0][0] >= 0 ? meas[0][0] - expc[0][0] : 0;
                std::string verdict = meas[0][0] >= 0 ? Fmt("PAIRING ERROR %+.2f px (%+.3f deg)", err, std::atan(err / g_eyeW * (tl + tr)) * 57.29578) : std::string("pairing error n/a (far bar not found)");
                if (rbMeta.stereo) {
                    double worst = 0; int found = 0;
                    for (int e = 0; e < 2; ++e) for (int k = 0; k < 2; ++k) if (meas[e][k] >= 0) { worst = std::max(worst, std::fabs(meas[e][k] - expc[e][k])); ++found; }
                    verdict += Fmt("; STEREO: near bar disparity (left - right) measured %.2f px expected %.2f px, far bar measured %.2f px expected %.2f px; worst per-eye error %.2f px over %d bar images",
                                   meas[0][1] >= 0 && meas[1][1] >= 0 ? meas[0][1] - meas[1][1] : -999.0, expc[0][1] - expc[1][1],
                                   meas[0][0] >= 0 && meas[1][0] >= 0 ? meas[0][0] - meas[1][0] : -999.0, expc[0][0] - expc[1][0], worst, found);
                } else verdict += "; MONO frame";
                verdict += Fmt("; wide %d tan %.4f %.4f", rbMeta.wide, rbMeta.tan[0], rbMeta.tan[2]);
                if (rbPlan.alt) {   // could the picture have come from the other camera? compare with the prediction for the opposite eye
                    int bad = 0, seen = 0;
                    for (int e = 0; e < 2; ++e) if (meas[e][1] >= 0) {
                        const Published& pm = rbPlan.em[e]; Pose oth = pm.pose; oth.p = VAdd(oth.p, QRotate(oth.q, {pm.eyeX[1 - pm.eye], 0, 0}));
                        Pose ro = RelativeTo(g_ref, oth); Quat lq = ToLH(ro.q); Vec3 loc = QRotate(QConj(lq), VSub(bars[1], ToLH(ro.p))); double pu, pv;
                        PlanProject(rbPlan.eye[e], loc.x / loc.z, loc.y / loc.z, pu, pv); double ow = pu * rbPlan.vp[e].w - 0.5;
                        ++seen; if (std::fabs(meas[e][1] - ow) < std::fabs(meas[e][1] - expc[e][1]) || pm.eye != (rbPlan.have == 3 ? e : pm.eye)) ++bad;
                    }
                    verdict += Fmt("; ALT: %s, eyes checked %d, WRONG EYE %d", rbPlan.have == 3 ? "pair" : "single", seen, bad);
                }
                Pose rel = RelativeTo(g_ref, rbMeta.pose);
                double yaw = 2 * std::asin(std::max(-1.0, std::min(1.0, ToLH(rel.q).y)));
                Logf("VR FAKE readback t=%.1f s:%s layer seq %u window %u lag %d %s, layer yaw vs reference %.2f deg (positive = right), synthetic head yaw now %.2f deg -> %s",
                     t, s2.c_str(), rbMeta.seq, rbMeta.frame, rbMeta.lag, rbMeta.tagged ? "tagged" : rbMeta.approx ? "APPROX" : "UNTAGGED", yaw * 57.29578, 10 * s, verdict.c_str());
            }
            rbValue = 0;
        }
    }
    StatsLine("fake, stopping");
    g_sessionLive = false;
    bool idle = CopierTeardown();
    XTeardown(idle);
    if (idle) { g_fakeImg->Release(); g_fakeRb->Release(); }
    g_fakeImg = g_fakeRb = nullptr;
    q->Release(); dev->Release();
    Logf("VR FAKE: stopped (GPU work %s)", idle ? "finished, objects released" : "NOT finished in 2 s, objects leaked on purpose");
}

// ---------------------------------------------------------------- real OpenXR session
#define XRCHK(call, what) do { XrResult r_ = (call); if (XR_FAILED(r_)) { Logf("VR: %s failed: %s", what, XrResStr(g_f, g_inst, r_).c_str()); goto teardown; } } while (0)
static void RealRun() {
    ID3D12Device* dev = nullptr; ID3D12CommandQueue* q = nullptr;
    XrSystemId sys = XR_NULL_SYSTEM_ID;
    uint32_t nv = 0; XrViewConfigurationView vcv[2] = {{XR_TYPE_VIEW_CONFIGURATION_VIEW}, {XR_TYPE_VIEW_CONFIGURATION_VIEW}};
    std::vector<int64_t> fmts; int64_t fmt = 0; const char* fmtWhy = "";
    std::vector<ID3D12Resource*> imgs; HandsDraw handDraw; bool firstBegin = true;
    g_worn = false;
    bool running = false, exitReq = false, periodLogged = false; double exitAt = 0, lastStats = 0, lastWaitEnd = 0, lastCfg = 0;
    XrSessionState st = XR_SESSION_STATE_UNKNOWN;
    if (!g_rtLoaded) {
        if (!XrLoadRuntime(g_rt)) { Logf("VR: OpenXR runtime not loaded: %s - nothing started", g_rt.error.c_str()); g_why = MW_NO_RUNTIME; return; }
        g_rtLoaded = true;
        Logf("VR: OpenXR runtime %ls (manifest %ls), loader interface %u, API %u.%u.%u", g_rt.library.c_str(), g_rt.manifest.c_str(), g_rt.ifaceVersion,
             XR_VERSION_MAJOR(g_rt.apiVersion), XR_VERSION_MINOR(g_rt.apiVersion), XR_VERSION_PATCH(g_rt.apiVersion));
    }
    if (!g_f.LoadGlobal(g_rt.gipa)) { Logf("VR: runtime global functions missing"); return; }
    {
        const char* exts[] = {XR_KHR_D3D12_ENABLE_EXTENSION_NAME};
        XrInstanceCreateInfo ci = {XR_TYPE_INSTANCE_CREATE_INFO};
        strcpy_s(ci.applicationInfo.applicationName, "vrhook FH2");
        strcpy_s(ci.applicationInfo.engineName, "vrhook");
        ci.applicationInfo.apiVersion = XR_API_VERSION_1_0;
        ci.enabledExtensionCount = 1; ci.enabledExtensionNames = exts;
        g_why = MW_SESSION;   // unless a better reason is found below
        XRCHK(g_f.xrCreateInstance(&ci, &g_inst), "xrCreateInstance");
        std::string miss = g_f.LoadInstance(g_rt.gipa, g_inst);
        if (!miss.empty()) { Logf("VR: runtime lacks functions:%s", miss.c_str()); goto teardown; }
        XrSystemGetInfo gi = {XR_TYPE_SYSTEM_GET_INFO}; gi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
        XrResult r = g_f.xrGetSystem(g_inst, &gi, &sys);
        if (XR_FAILED(r)) { g_why = MW_NO_HEADSET; Logf("VR: no headset: xrGetSystem(HMD) -> %s (is the Quest connected with Link and the Meta Quest Link app running?) - nothing started", XrResStr(g_f, g_inst, r).c_str()); goto teardown; }
        XrSystemProperties sp = {XR_TYPE_SYSTEM_PROPERTIES};
        g_f.xrGetSystemProperties(g_inst, sys, &sp);
        XRCHK(g_f.xrEnumerateViewConfigurationViews(g_inst, sys, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2, &nv, vcv), "xrEnumerateViewConfigurationViews");
        Logf("VR: system \"%s\": recommended per-eye %ux%u (max %ux%u), max swapchain %ux%u", sp.systemName, vcv[0].recommendedImageRectWidth, vcv[0].recommendedImageRectHeight,
             vcv[0].maxImageRectWidth, vcv[0].maxImageRectHeight, sp.graphicsProperties.maxSwapchainImageWidth, sp.graphicsProperties.maxSwapchainImageHeight);
        XrGraphicsRequirementsD3D12KHR req = {XR_TYPE_GRAPHICS_REQUIREMENTS_D3D12_KHR};
        XRCHK(g_f.xrGetD3D12GraphicsRequirementsKHR(g_inst, sys, &req), "xrGetD3D12GraphicsRequirementsKHR");
        q = WaitForQueue(&dev);
        if (!q) { Logf("VR: the game's swap chain/queue is not known (no D3D12 swap chain created yet) - nothing started"); goto teardown; }
        LUID l = dev->GetAdapterLuid();
        if (l.LowPart != req.adapterLuid.LowPart || l.HighPart != req.adapterLuid.HighPart) {
            g_why = MW_GPU;
            Logf("VR: the game's GPU (LUID %08lX:%08lX) is not the headset's GPU (%08lX:%08lX) - nothing started", l.HighPart, l.LowPart, req.adapterLuid.HighPart, req.adapterLuid.LowPart);
            goto teardown;
        }
        g_eyeW = (uint32_t)(vcv[0].recommendedImageRectWidth * g_cfg.scale); g_eyeH = (uint32_t)(vcv[0].recommendedImageRectHeight * g_cfg.scale);
        g_eyeW = std::min(g_eyeW, sp.graphicsProperties.maxSwapchainImageWidth / 2); g_eyeH = std::min(g_eyeH, sp.graphicsProperties.maxSwapchainImageHeight);
        g_natW = g_eyeW; g_natH = g_eyeH;   // native layer: always the recommended size (it covers the whole eye)
        if (g_cfg.eyeCap) {   // vrhook_st: the eye image shows the game picture only; more pixels than the back buffer has cost GPU time (stereo march) for nothing
            DXGI_SWAP_CHAIN_DESC scd = {};
            { SrwS lk(&g_scLock); if (g_gameSc) ((IDXGISwapChain*)g_gameSc)->GetDesc(&scd); }
            if (scd.BufferDesc.Width >= 256 && scd.BufferDesc.Height >= 256) {
                uint32_t w0 = g_eyeW, h0 = g_eyeH;
                g_eyeW = std::min<uint32_t>(g_eyeW, scd.BufferDesc.Width); g_eyeH = std::min<uint32_t>(g_eyeH, scd.BufferDesc.Height);
                if (w0 != g_eyeW || h0 != g_eyeH) Logf("VR: eye image capped to the game's back buffer %ux%u: %ux%u -> %ux%u per eye (vr.ini eyecap=0 keeps the recommended size)",
                                                       scd.BufferDesc.Width, scd.BufferDesc.Height, w0, h0, g_eyeW, g_eyeH);
            }
        }
        // Phase 9b: the session's queue is OUR OWN queue: the runtime's waits/signals and our blit never wait for the game;
        // the game frame is copied into a slot on the swap chain's queue (ordered after the host's copy) and only a
        // COMPLETED slot is ever handed to the compositor.
        if (!XQueue(dev)) goto teardown;
        XrGraphicsBindingD3D12KHR gb = {XR_TYPE_GRAPHICS_BINDING_D3D12_KHR}; gb.device = dev; gb.queue = g_xq;
        XrSessionCreateInfo sci = {XR_TYPE_SESSION_CREATE_INFO}; sci.next = &gb; sci.systemId = sys;
        XRCHK(g_f.xrCreateSession(g_inst, &sci, &g_ses), "xrCreateSession");
        HandsSessionCreated(g_rt.gipa, g_inst, g_ses);
        Logf("VR: session created on the game's device %p and OUR queue %p; game frames are copied on %p %s", (void*)dev, (void*)g_xq, (void*)q, QueueLabel(q).c_str());
        XrReferenceSpaceCreateInfo rs = {XR_TYPE_REFERENCE_SPACE_CREATE_INFO}; rs.poseInReferenceSpace.orientation.w = 1;
        rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL; XRCHK(g_f.xrCreateReferenceSpace(g_ses, &rs, &g_local), "LOCAL space");
        rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW; XRCHK(g_f.xrCreateReferenceSpace(g_ses, &rs, &g_viewSp), "VIEW space");
        uint32_t nf = 0;
        XRCHK(g_f.xrEnumerateSwapchainFormats(g_ses, 0, &nf, nullptr), "xrEnumerateSwapchainFormats");
        fmts.resize(nf);
        XRCHK(g_f.xrEnumerateSwapchainFormats(g_ses, nf, &nf, fmts.data()), "xrEnumerateSwapchainFormats");
        fmt = XrPickFormat(fmts.data(), nf, &fmtWhy);
        std::string fl; for (auto x : fmts) fl += Fmt(" %lld", (long long)x);
        Logf("VR: swapchain formats offered:%s -> %s", fl.c_str(), fmtWhy);
        if (!fmt) goto teardown;
        XrSwapchainCreateInfo sw = {XR_TYPE_SWAPCHAIN_CREATE_INFO};
        sw.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT; sw.format = fmt; sw.sampleCount = 1;
        sw.width = 2 * std::max(g_eyeW, g_natW); sw.height = std::max(g_eyeH, g_natH); sw.faceCount = 1; sw.arraySize = 1; sw.mipCount = 1;
        XRCHK(g_f.xrCreateSwapchain(g_ses, &sw, &g_swap), "xrCreateSwapchain");
        uint32_t ni = 0;
        XRCHK(g_f.xrEnumerateSwapchainImages(g_swap, 0, &ni, nullptr), "xrEnumerateSwapchainImages");
        std::vector<XrSwapchainImageD3D12KHR> si(ni, {XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR});
        XRCHK(g_f.xrEnumerateSwapchainImages(g_swap, ni, &ni, (XrSwapchainImageBaseHeader*)si.data()), "xrEnumerateSwapchainImages");
        for (auto& x : si) imgs.push_back(x.texture);
        if (imgs.empty() || !imgs[0]) { Logf("VR: no swapchain images"); goto teardown; }
        D3D12_RESOURCE_DESC idesc = imgs[0]->GetDesc();
        Logf("VR: swapchain %ux%u (two eyes side by side; native layer %ux%u each, picture %ux%u each), %u images, format %lld (image resource format %d)", sw.width, sw.height, g_natW, g_natH, g_eyeW, g_eyeH, ni, (long long)fmt, (int)idesc.Format);
        if (!XResources(dev, idesc)) goto teardown;
        if (!CopierSetup(dev, (DXGI_FORMAT)fmt, imgs)) goto teardown;
        if (HandsEnabled()) { std::string why; bool ok = handDraw.Create(g_f, g_ses, dev, g_xq, fmt, &why); Logf("HANDS: markers %s%s", ok ? "ready" : "NOT available: ", why.c_str()); }
    }
    g_vs = VS_RUNNING; lastStats = NowSec(); g_why = MW_NONE;
    for (;;) {
        XrEventDataBuffer ev = {XR_TYPE_EVENT_DATA_BUFFER};
        bool quit = false;
        auto lost = [&](XrResult r) { return r == XR_ERROR_SESSION_LOST || r == XR_ERROR_INSTANCE_LOST || r == XR_ERROR_RUNTIME_FAILURE; };
        XrResult pe;
        while ((pe = g_f.xrPollEvent(g_inst, &ev)) == XR_SUCCESS) {
            if (ev.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
                st = ((XrEventDataSessionStateChanged*)&ev)->state; g_worn = st == XR_SESSION_STATE_FOCUSED;
                Logf("VR: session state -> %d (1 idle, 2 ready, 3 synchronized, 4 visible, 5 focused, 6 stopping, 7 loss pending, 8 exiting)", (int)st);
                if (st == XR_SESSION_STATE_READY) {
                    XrSessionBeginInfo bi = {XR_TYPE_SESSION_BEGIN_INFO}; bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                    XrResult r = g_f.xrBeginSession(g_ses, &bi);
                    Logf("VR: xrBeginSession -> %s", XrResStr(g_f, g_inst, r).c_str());
                    if (XR_SUCCEEDED(r)) { running = true; lastWaitEnd = 0; SessionUp(); if (firstBegin) { firstBegin = false; g_steady.Arm(); } }   // the pause without a session is no frame interval
                } else if (st == XR_SESSION_STATE_STOPPING) {
                    running = false; g_sessionLive = false;
                    g_copyOn = false; GameSetAltEye(false, 0, 0);   // no eye switching on the monitor without a headset
                    XrResult r = g_f.xrEndSession(g_ses);
                    Logf("VR: xrEndSession -> %s%s", XrResStr(g_f, g_inst, r).c_str(), exitReq ? "" : " (headset side: e.g. taken off; the game-side modes stay on, VR resumes when the runtime is ready again)");
                    if (exitReq) quit = true;
                } else if (st == XR_SESSION_STATE_EXITING || st == XR_SESSION_STATE_LOSS_PENDING) quit = true;
            } else if (ev.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) { Logf("VR: instance loss pending"); quit = true; }
            else if (ev.type == XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING) { Logf("VR: runtime recentre/space change -> our reference follows"); g_recentreReq = true; }
            ev = {XR_TYPE_EVENT_DATA_BUFFER};
        }
        if (lost(pe)) { Logf("VR: xrPollEvent -> %s", XrResStr(g_f, g_inst, pe).c_str()); quit = true; }
        if (quit) break;
        if (g_stopReq.load() && !exitReq) {
            exitReq = true; exitAt = NowSec();
            if (running) Logf("VR: stop requested: xrRequestExitSession -> %s", XrResStr(g_f, g_inst, g_f.xrRequestExitSession(g_ses)).c_str());
            else break;
        }
        if (exitReq && NowSec() - exitAt > 3) { Logf("VR: session did not reach STOPPING within 3 s; destroying it anyway"); break; }
        if (!running) { Sleep(20); continue; }
        XrFrameWaitInfo fwi = {XR_TYPE_FRAME_WAIT_INFO}; XrFrameState fs = {XR_TYPE_FRAME_STATE};
        XrResult r = g_f.xrWaitFrame(g_ses, &fwi, &fs);
        if (XR_FAILED(r)) { Logf("VR: xrWaitFrame -> %s", XrResStr(g_f, g_inst, r).c_str()); if (lost(r)) break; Sleep(10); continue; }
        {
            double now = NowSec();
            if (lastWaitEnd > 0) { double dt = (now - lastWaitEnd) * 1000; g_st.waitDtSum += dt; g_st.waitDtN++; g_st.waitDtMax = std::max(g_st.waitDtMax, dt); }
            lastWaitEnd = now; g_st.period = fs.predictedDisplayPeriod;
            if (!periodLogged && fs.predictedDisplayPeriod > 0) { periodLogged = true; Logf("VR: display period %.3f ms (%.1f Hz) as predicted by the runtime", fs.predictedDisplayPeriod / 1e6, 1e9 / fs.predictedDisplayPeriod); }
        }
        XrFrameBeginInfo fbi = {XR_TYPE_FRAME_BEGIN_INFO};
        r = g_f.xrBeginFrame(g_ses, &fbi);
        if (XR_FAILED(r)) { Logf("VR: xrBeginFrame -> %s", XrResStr(g_f, g_inst, r).c_str()); if (lost(r)) break; Sleep(5); continue; }
        g_st.xrFrames++;
        // head + eyes at the predicted display time (+ optional extra prediction) -> pose block
        XrTime poseTime = fs.predictedDisplayTime + (XrTime)(g_cfg.predictMs * 1e6);
        XrSpaceLocation hl = {XR_TYPE_SPACE_LOCATION};
        XrViewLocateInfo vli = {XR_TYPE_VIEW_LOCATE_INFO}; vli.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO; vli.displayTime = poseTime; vli.space = g_local;
        XrViewState vs = {XR_TYPE_VIEW_STATE}; XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}}; uint32_t nvw = 0;
        bool okH = XR_SUCCEEDED(g_f.xrLocateSpace(g_viewSp, g_local, poseTime, &hl)) &&
                   (hl.locationFlags & (XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT)) == (XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT);
        bool okV = XR_SUCCEEDED(g_f.xrLocateViews(g_ses, &vli, &vs, 2, &nvw, views)) && nvw == 2 && (vs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT);
        Published patNow = {}; Pose headNow = {{0, 0, 0, 1}, {0, 0, 0}};
        if (okH && okV) {
            Pose head = {{hl.pose.orientation.x, hl.pose.orientation.y, hl.pose.orientation.z, hl.pose.orientation.w}, {hl.pose.position.x, hl.pose.position.y, hl.pose.position.z}};
            double tan[2][4]; Pose vr[2];
            for (int e = 0; e < 2; ++e) {
                FovToTangents(views[e].fov.angleLeft, views[e].fov.angleRight, views[e].fov.angleUp, views[e].fov.angleDown, tan[e]);
                vr[e] = RelativeTo(head, {{views[e].pose.orientation.x, views[e].pose.orientation.y, views[e].pose.orientation.z, views[e].pose.orientation.w}, {views[e].pose.position.x, views[e].pose.position.y, views[e].pose.position.z}});
            }
            PublishHead(head, tan, vr, poseTime);
            HandsFrame(g_local, poseTime, g_ref, g_haveRef, VrFlat() || !GameChanLive(), NowSec());
            headNow = head;
            patNow = PatternFrame(head, vr, tan); AuditLog(head, vr, tan);
        } else g_st.poseInvalid++;   // nothing written: the game's view fades back to its own after 100 ms
        // the newest finished game frame -> swapchain image (only when it is new); else the previous one again
        bool isNew = false;
        if (NowSec() - lastCfg > 1) { lastCfg = NowSec(); ReloadCfg(); }
        bool pat = g_cfg.lay.pattern && patNow.valid;   // drawn at this frame's own eye poses, every frame, without the game
        if (fs.shouldRender) {
            if (g_acquired < 0) {   // an image may still be acquired from a previous frame whose blit could not be done
                Published np; int sl = pat ? -1 : PickSlot(np);
                if (sl >= 0 || pat) {
                    uint32_t i = 0; XrSwapchainImageAcquireInfo ai = {XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
                    XrResult ra = g_f.xrAcquireSwapchainImage(g_swap, &ai, &i);
                    if (XR_SUCCEEDED(ra)) { g_acquired = (int)i; g_waited = false; }
                    else { static int n = 0; if (++n <= 10) Logf("VR: xrAcquireSwapchainImage -> %s", XrResStr(g_f, g_inst, ra).c_str()); }
                    if (sl >= 0) UnmarkSlot(sl);   // re-picked below (the newest may have changed)
                }
            }
            if (g_acquired >= 0 && !g_waited) {
                XrSwapchainImageWaitInfo wi = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO}; wi.timeout = 20000000;   // 20 ms
                XrResult rw = g_f.xrWaitSwapchainImage(g_swap, &wi);
                if (rw == XR_SUCCESS) g_waited = true; else g_st.waitTimeout++;
            }
            if (g_acquired >= 0 && g_waited) {
                Published np; int sl = pat ? -1 : PickSlot(np);
                if (pat) np = patNow;
                if (sl >= 0 || pat) {
                    std::string why;
                    if (g_acquired < (int)g_eyeImgs.size() && Blit(sl, np, g_acquired, g_eyeImgs[g_acquired], nullptr, &why)) {
                        XrSwapchainImageReleaseInfo ri = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
                        XrResult rr = g_f.xrReleaseSwapchainImage(g_swap, &ri);
                        g_acquired = -1; g_waited = false;
                        if (XR_SUCCEEDED(rr)) { g_shown = np; if (!pat) g_shownN = np.n; isNew = true; }
                        else { static int n = 0; if (++n <= 10) Logf("VR: xrReleaseSwapchainImage -> %s", XrResStr(g_f, g_inst, rr).c_str()); }
                    } else { if (sl >= 0) UnmarkSlot(sl); g_st.blitFail++; static int n = 0; if (++n <= 10) Logf("VR: blit into the swapchain image failed: %s", why.c_str()); }
                }
            }
        }
        // the layer: the shown image at the pose it was rendered with (world-locked; re-projected by the compositor)
        XrCompositionLayerProjectionView pv[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}, {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
        XrCompositionLayerProjection layer = {XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        XrCompositionLayerQuad quad[2] = {{XR_TYPE_COMPOSITION_LAYER_QUAD}, {XR_TYPE_COMPOSITION_LAYER_QUAD}};
        const XrCompositionLayerBaseHeader* layers[2 + HandsDraw::kMaxLayers] = {}; uint32_t nLayers = 0;
        bool show = fs.shouldRender && g_shown.valid && g_plan.valid;
        if (show) {
            auto toXr = [](const Pose& p) { XrPosef o; o.orientation = {(float)p.q.x, (float)p.q.y, (float)p.q.z, (float)p.q.w}; o.position = {(float)p.p.x, (float)p.p.y, (float)p.p.z}; return o; };
            const int m = g_plan.cfg.mode;
            for (int e = 0; e < 2; ++e) {
                XrSwapchainSubImage si = {}; const VrCopyViewport& v = g_plan.vp[g_plan.cfg.sameRect ? 0 : e];
                si.swapchain = g_swap; si.imageArrayIndex = 0; si.imageRect = {{(int32_t)v.x, (int32_t)v.y}, {(int32_t)v.w, (int32_t)v.h}};
                pv[e].pose = toXr(g_plan.eye[e].pose); pv[e].fov = FovOf(g_plan.eye[e].out); pv[e].subImage = si;
                quad[e].space = g_local; quad[e].subImage = si; quad[e].pose = pv[e].pose; quad[e].size = {(float)g_plan.eye[e].quadW, (float)g_plan.eye[e].quadH};
                quad[e].eyeVisibility = m == LM_QUAD ? XR_EYE_VISIBILITY_BOTH : e ? XR_EYE_VISIBILITY_RIGHT : XR_EYE_VISIBILITY_LEFT;
            }
            if (m == LM_QUAD || m == LM_QUAD2) { nLayers = m == LM_QUAD ? 1 : 2; for (uint32_t i = 0; i < nLayers; ++i) layers[i] = (const XrCompositionLayerBaseHeader*)&quad[i]; }
            else { layer.space = g_local; layer.viewCount = 2; layer.views = pv; layers[0] = (const XrCompositionLayerBaseHeader*)&layer; nLayers = 1; }
            if (HandsEnabled() && !VrFlat() && !g_shown.screen) nLayers += handDraw.Layers(HandsGetView(), g_ref, headNow, g_local, layers + nLayers);
            NoteShown(fs.predictedDisplayTime, isNew);
        }
        XrFrameEndInfo fe = {XR_TYPE_FRAME_END_INFO};
        fe.displayTime = fs.predictedDisplayTime; fe.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        fe.layerCount = nLayers; fe.layers = nLayers ? layers : nullptr;
        r = g_f.xrEndFrame(g_ses, &fe);
        if (show) g_st.layers++; else if (!fs.shouldRender) g_st.emptyNoRender++; else g_st.emptyNoFrame++;
        if (XR_FAILED(r)) { static int n = 0; if (++n <= 10) Logf("VR: xrEndFrame -> %s", XrResStr(g_f, g_inst, r).c_str()); if (lost(r)) break; }
        if (NowSec() - lastStats > 5) { lastStats = NowSec(); StatsLine("session"); }
    }
teardown:
    g_sessionLive = false;
    StatsLine("teardown");
    {
        bool idle = CopierTeardown();
        idle = XWaitIdle() && idle;
        if (g_swap != XR_NULL_HANDLE) { if (idle) g_f.xrDestroySwapchain(g_swap); else Logf("VR: our copies did not finish in 2 s: swapchain NOT destroyed (leaked on purpose)"); g_swap = XR_NULL_HANDLE; }
        HandsSessionEnding(); handDraw.Destroy(g_f, idle);
        if (g_viewSp != XR_NULL_HANDLE) g_f.xrDestroySpace(g_viewSp);
        if (g_local != XR_NULL_HANDLE) g_f.xrDestroySpace(g_local);
        g_viewSp = g_local = XR_NULL_HANDLE;
        if (g_ses != XR_NULL_HANDLE) Logf("VR: xrDestroySession -> %d", (int)g_f.xrDestroySession(g_ses));
        g_ses = XR_NULL_HANDLE;
        XTeardown(idle);   // our queue after the session (the runtime used it)
        if (g_inst != XR_NULL_HANDLE) Logf("VR: xrDestroyInstance -> %d", (int)g_f.xrDestroyInstance(g_inst));
        g_inst = XR_NULL_HANDLE;
    }
    if (q) q->Release();
    if (dev) dev->Release();
    Logf("VR: stopped");
}

static DWORD WINAPI XrThread(void*) {
    // st7: a session that ended without the user's stop (Link unplugged, runtime restarted, instance lost) is made again until it works or the
    // user stops VR. The game-side modes and the reference (where "straight ahead" is) stay; each run builds and frees everything of its own.
    // A first start without a headset still ends at once with its message.
    double lostAt = 0; uint32_t tries = 0, noHead = 0;
    for (;;) {
        bool done = false; g_sessRan = false;
        Guard([&] { if (g_fake.load() && noHead < (uint32_t)g_cfg.fakeNoHead) g_why = MW_NO_HEADSET; else if (g_fake.load()) FakeRun(); else RealRun(); done = true; });
        if (!done) { Logf("VR: the session code faulted: not reconnecting"); break; }
        if (g_stopReq.load() || (!kMod && !g_ran.load())) break;
        if (g_sessRan.load()) { lostAt = NowSec(); tries = 0; }
        g_sessionLive = false; g_copyOn = false; GameSetAltEye(false, 0, 0);
        double wait = !g_ran.load() ? (++noHead > 12 ? 15 : 5) : NowSec() - lostAt < 300 ? 2 : 10;   // packaged mod: a headset that is not there yet is waited for
        if (!g_ran.load()) Logf("VR: no headset session yet; next look in %.0f s", wait);
        else
        Logf("VR RECONNECT: the headset session is gone for %.0f s; attempt %u in %.0f s (game modes and reference kept; VR off ends this)", NowSec() - lostAt, ++tries, wait);
        for (double t = NowSec(); NowSec() - t < wait && !g_stopReq.load();) Sleep(50);
        if (g_stopReq.load()) break;
    }
    g_sessionLive = false; g_copyOn = false; g_measOn = false; g_vrFx = false; g_flat = false;
    GameSetAltEye(false, 0, 0); GameSetWideProj(0, 0);
    StArm(false);   // no more depth captures recorded (the ring is kept: lists already recorded may still copy into it)
    g_threadEnded = true;
    return 0;
}
// ================================================================ hotkey thread: start / stop / modes
// wide mode follows g_wantWide (vr.ini wide, re-read while VR runs; Shift+F5 / event vrwide toggle it)
static bool WideOk() { return CamEyeOn() && GameF3Mode() == 3; }
static void EnsureWide(bool on) {
    if (on) {
        if (!CamEyeOn()) { CamToggleEye("VR wide"); g_weEye = CamEyeOn(); }
        int guard = 0;
        while (GameF3Mode() != 3 && guard++ < 4) { GameCycleF3("VR wide (game culls at 120 deg)"); if (!GameF3Mode()) break; }
        g_weF3 = GameF3Mode() != 0;
        if (!WideOk() && g_weEye && CamEyeOn()) { CamToggleEye("VR wide: no wide culling"); g_weEye = false; }   // never a wide picture with the narrow culling
        g_wide = WideOk();
        Logf("VR wide -> %s: the game renders one frustum around both eyes (eye rewrite %s), culling fov %s", g_wide.load() ? "ON" : "not yet (retried every 2 s)", CamEyeOn() ? "on" : "off",
             GameF3Mode() == 3 ? "120, held while VR runs" : "NOT wide (F3 refused)");
    } else {
        g_wide = false;
        if (g_weF3 && GameF3Mode()) GameCycleF3Off("VR wide off");
        if (g_weEye && CamEyeOn()) CamToggleEye("VR wide off");
        g_weEye = g_weF3 = false;
        Logf("VR wide -> OFF: the game renders its own fov; the layer shows it at that fov");
    }
}
static void WidePoll() {
    if (g_vs.load() != VS_RUNNING || g_stopReq.load() || !g_sessionLive.load()) return;
    static double last = -10; double now = NowSec();
    bool want = g_wantWide.load();
    if (want == g_wide.load() && (!want || WideOk())) return;
    if (want && (now - last < 2 || !GameChanLive())) return;   // needs a live game camera (its object is known then)
    last = now;
    EnsureWide(want);
}
static void VrStart(const char* why) {
    int exp = VS_OFF;
    if (!g_vs.compare_exchange_strong(exp, VS_STARTING)) { Logf("VR start (%s) ignored: state %s", why, kVsName[exp & 3]); return; }
    if (g_light) { Logf("VR start (%s) ignored: light mode", why); g_vs = VS_OFF; return; }
    ReadCfg();
    wchar_t n[64]; swprintf_s(n, L"Local\\vrhook_vrfake_%lu", GetCurrentProcessId());
    HANDLE fe = OpenEventW(SYNCHRONIZE, FALSE, n);
    g_fake = fe != nullptr; if (fe) CloseHandle(fe);
    g_userFlat = false; g_steadyCancel = false; g_why = MW_NONE;
    g_fakeLost = 0; g_stopReq = false; g_threadEnded = false; g_ran = false; g_recentreReq = true; g_haveRef = false; g_geoLogged = false; g_dumpReq = false;
    { SrwX lk(&g_ringLock); memset(g_eyeTan, 0, sizeof(g_eyeTan)); }
    { SrwX lk(&g_ringLock); memset(g_ring, 0, sizeof(g_ring)); g_lastSeq = 0; g_lastRec = {}; }
    { SrwX lk(&g_appLock); g_appN = 0; }
    memset(g_rend, 0, sizeof(g_rend));
    g_st.xrFrames = g_st.layers = g_st.emptyNoFrame = g_st.emptyNoRender = g_st.copies = g_st.busy = g_st.slotBusy = g_st.waitTimeout = g_st.lockBusy = 0;
    g_st.tagged = g_st.approx = g_st.untagged = g_st.poseWrites = g_st.poseInvalid = g_st.appliedMatched = g_st.appliedMiss = 0;
    g_st.newFrames = g_st.repeats = g_st.dropped = g_st.blitFail = g_st.peekHit = g_st.peekMiss = g_st.peekAgree = g_st.peekDisagree = 0;
    g_st.stereoFrames = g_st.monoOff = g_st.monoNoSource = g_st.monoNoCapture = g_st.monoStale = g_st.monoEnc = g_st.capPairedWait = g_st.capPending = g_st.capLatest = g_st.altEye0 = g_st.altEye1 = g_st.altUntagged = g_st.altPairs = g_st.altSingle = 0;
    g_st.idWait = g_st.idPending = g_st.idConfirmed = g_st.idCorrected = g_st.idNewest = g_st.dropMixed = g_st.dropUnmatched = g_st.wideFrames = g_st.flatFrames = g_st.dropSwitch = g_st.hudPasses = g_st.blurClears = 0; g_lastTaggedQpc = 0;
    g_flat = false; g_flatQpc = 0; g_flatSw = vrmenu::Switch(); g_menuMode = 0; g_menuKnown = false; g_menuTold = g_noCam = false; g_camQpc = g_presQpc = QpcNow(); g_sigSince = 0; PublishFx(); g_vrFx = true;
    g_st.oldPose = 0; g_st.winSum = 0; g_st.winN = 0; memset(g_st.old, 0, sizeof(g_st.old));
    StArm(g_cfg.stereo);   // vrhook_st: depth captures in the game's command lists (copies + barriers only) while VR is on
    g_st.copyUsMax = 0; g_st.copyUsSum = 0;
    g_st.ageSum = g_st.ageMax = 0; g_st.ageN = 0; g_st.latSum = g_st.latMax = 0; g_st.latN = 0; g_st.waitDtSum = g_st.waitDtMax = 0; g_st.waitDtN = 0; g_st.period = 0;
    MeasureReset(); g_measOn = true;   // frame-lag measurement from the host's fences (cheap; only while VR is on)
    // head tracking through the existing pose channel (needs the F10 camera object and the F8b view writer)
    g_weChan = false;
    if (!GameChanOn()) { GameTogglePoseChannel(Fmt("VR start (%s)", why).c_str()); g_weChan = GameChanOn(); }
    if (!GameChanOn()) Logf("VR: the pose channel could not be switched on (see the line above): the picture will be a FIXED SCREEN in front of you, not head-tracked");
    Logf("VR start (%s): %s backend; auto-revert during the session: %s", why, g_fake.load() ? "FAKE (test, no OpenXR)" : "OpenXR", g_cfg.autorevert ? "kept (40 s)" : "suspended (F4 / vr off stop it)");
    HANDLE t = CreateThread(nullptr, 0, XrThread, nullptr, 0, nullptr);
    if (!t) { Logf("VR: thread creation failed"); g_vs = VS_OFF; return; }
    g_xrThread = t;
    g_wantWide = g_cfg.wide;   // applied by WidePoll as soon as the game camera is live
}
void VrRequestStop(const char* why) {
    int s = g_vs.load();
    if (s == VS_OFF) return;
    GameSetAltEye(false, 0, 0);
    if (!g_stopReq.exchange(true)) Logf("VR stop requested (%s); state %s", why, kVsName[s & 3]);
    g_vs = VS_STOPPING;
}
static void VrStopAll(const char* why) {
    VrRequestStop(why);
    GameAllOff(why);   // returns the game to normal (pose channel, eye rewrite, F3, ...)
}
void VrHotkey(int which) {
    Guard([&] {
        if (which == 0) { g_userOff = g_vs.load() != VS_OFF; if (!g_userOff) VrStart("Shift+F4"); else VrStopAll("Shift+F4 (vr off)"); }
        else if (which == 1) { if (g_vs.load() == VS_RUNNING) { g_recentreReq = true; Logf("VR recentre requested (Shift+F3)"); } }
        else if (which == 2) { if (g_vs.load() == VS_RUNNING || g_vs.load() == VS_STARTING) g_wantWide = !g_wantWide.load(); else Logf("VR wide: VR is not running"); }
    });
}
// ---------------------------------------------------------------- packaged mod: VR starts by itself, own keys, status for the launcher
static ModStatus* g_ms = nullptr; static bool g_autoStart = true, g_modReady = false;   // hotkey thread
static uint32_t g_modState = MS_WAIT_GAME;
static void ModInit() {
    wchar_t n[64]; swprintf_s(n, L"Local\\FH2VR_status_%lu", GetCurrentProcessId());
    if (HANDLE m = OpenFileMappingW(FILE_MAP_WRITE | FILE_MAP_READ, FALSE, n)) {   // kept open for good
        g_ms = (ModStatus*)MapViewOfFile(m, FILE_MAP_WRITE | FILE_MAP_READ, 0, 0, sizeof(ModStatus));
        if (g_ms && g_ms->magic != kModMagic) g_ms = nullptr;
    }
    Logf("FH2VR: keys F7 recentre, F8 VR on/off, F9 wheel calibration; launcher %s", g_ms ? "connected" : "not there");
}
static void ModRecentre(const char* why) {
    if (g_vs.load() != VS_RUNNING) { Logf("FH2VR: recentre (%s) ignored: VR is not running", why); return; }
    g_steadyCancel = true; g_recentreReq = true; Logf("VR recentre requested (%s)", why);
}
static void ModToggle(const char* why) {
    if (g_vs.load() != VS_OFF) { g_userOff = true; VrStopAll(why); return; }
    if (!g_modReady) { Logf("FH2VR: VR on (%s) ignored: the game is not running yet", why); return; }
    if (g_xrThread) return;   // still ending
    g_userOff = false; VrStart(why);
}
static void ModCalibrate(const char* why) {
    if (HandsEnabled() && g_vs.load() == VS_RUNNING && !VrFlat()) { HandsRequestCalibrate(); Logf("HANDS: wheel calibration requested (%s)", why); } else Logf("HANDS: wheel calibration (%s) ignored: needs VR on, 3D picture and hands=1", why);
}
void VrModKeys() {
    static bool was[5] = {}; const int key[5] = {VK_F7, VK_F8, VK_F9, VK_F3, VK_F4};   // Shift+F3 / Shift+F4: as in the test versions
    DWORD pid = 0; HWND fg = GetForegroundWindow(); if (fg) GetWindowThreadProcessId(fg, &pid);
    const bool mine = pid == GetCurrentProcessId(), shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
    for (int i = 0; i < 5; ++i) {
        const bool d = (GetAsyncKeyState(key[i]) & 0x8000) != 0, hit = d && !was[i] && mine; was[i] = d;
        bool test = false;
        if (g_fake.load()) {   // self-test backend only: a key press as an event, so that a test needs no real keyboard input
            wchar_t n[64]; swprintf_s(n, L"Local\\FH2VR_key%d_%lu", i, GetCurrentProcessId());
            if (HANDLE e = OpenEventW(SYNCHRONIZE, FALSE, n)) { test = WaitForSingleObject(e, 0) == WAIT_OBJECT_0; CloseHandle(e); }
        }
        if (!test && (!hit || (i >= 3 && !shift))) continue;
        if (i == 0 || i == 3) ModRecentre("key"); else if (i == 1 || i == 4) ModToggle("key"); else ModCalibrate("F9");
    }
}
static void ModPoll() {
    static double next = 0, badAt = -1, seenAt = -1, retryAt = 0; static int bad = 0;
    const double now = NowSec(); if (now < next) return; next = now + 0.25;
    const int vs = g_vs.load();
    if (!g_modReady) {
        int p = GameModProbe();
        if (p != bad) { bad = p; badAt = now; }
        // the image may still be being filled: "ready" must hold for 2 s, a refusal for longer
        if (p == 3 && now - badAt > 2) { g_modReady = true; Logf("FH2VR: Forza Horizon 2 1.0.0.64 found; VR starts when its 3D camera draws"); }
        uint32_t s = p == 1 && now - badAt > 5 ? MS_WRONG_BUILD : p == 2 && now - badAt > 60 ? MS_REFUSED : MS_WAIT_GAME;
        if (s != g_modState && s != MS_WAIT_GAME) Logf("FH2VR: %s - VR stays off", s == MS_WRONG_BUILD ? "this is not the supported game build (1.0.0.64)" : "the game's code is not as expected");
        g_modState = s;
    } else if (vs != VS_OFF) {
        seenAt = -1;
        g_modState = vs == VS_STOPPING ? MS_OFF : vs != VS_RUNNING || !g_sessionLive.load() ? MS_WAIT_HEADSET : VrFlat() ? MS_RUN_FLAT : MS_RUN_3D;
    } else if (g_userOff || !g_autoStart) { GameViewWatch(false); g_modState = MS_OFF; }
    else if (g_xrThread) {}
    else if (!GameViewWatch(true)) { g_modState = MS_REFUSED; next = now + 10; }
    else {
        g_modState = MS_WAIT_DRIVE;
        if (GameMainViewAge() > 0.4) seenAt = -1;
        else if (seenAt < 0) seenAt = now;
        else if (now - seenAt > 1.5 && now > retryAt) { retryAt = now + 30; seenAt = -1; VrStart("automatic: the game's 3D camera draws"); }   // retryAt: only matters after a fault
    }
    if (g_ms) { g_ms->why = g_why.load(); g_ms->state = g_modState; }
}
void VrInitEvents() {
    DWORD pid = GetCurrentProcessId();
    if (kMod) { ReadCfg(); g_autoStart = g_cfg.autoStart; ModInit(); }
    if (g_quiet) return;   // no test events
    auto mk = [pid](const wchar_t* f) { wchar_t n[64]; swprintf_s(n, f, pid); return CreateEventW(nullptr, FALSE, FALSE, n); };
    g_evOn = mk(L"Local\\vrhook_vr_%lu"); g_evOff = mk(L"Local\\vrhook_vroff_%lu"); g_evRecentre = mk(L"Local\\vrhook_recentre_%lu"); g_evWide = mk(L"Local\\vrhook_vrwide_%lu");
    g_evDump = mk(L"Local\\vrhook_vrdump_%lu"); g_evDepth = mk(L"Local\\vrhook_depthdump_%lu"); g_evWheelCal = mk(L"Local\\vrhook_wheelcal_%lu");
    Logf("VR: event Local\\vrhook_depthdump_%lu: one game frame's depth textures + command stream -> logs\\depthdump-* (works with VR off)", pid);
    Logf("VR: events Local\\vrhook_vr_%lu (start), _vroff_ (stop + all off), _recentre_, _vrwide_, _vrdump_ (back buffer + eye image -> logs\\vrdump-*); keys Shift+F4 (vr on/off), Shift+F3 (recentre), Shift+F5 (wide); everything off until then", pid);
}
void VrPoll() {
    HandsPoll();
    if (int cb = HandsTakeCombo()) {
        if (cb == hands::CB_RECENTRE) ModRecentre("both stick clicks");
        else if (cb == hands::CB_FLAT && g_vs.load() == VS_RUNNING) { g_userFlat = !g_userFlat.load(); Logf("VR: %s chosen (Y + B)", g_userFlat.load() ? "flat screen" : "3D"); }
    }
    if (g_evWheelCal && WaitForSingleObject(g_evWheelCal, 0) == WAIT_OBJECT_0) {
        if (HandsEnabled() && g_vs.load() == VS_RUNNING) { HandsRequestCalibrate(); Logf("HANDS: wheel calibration requested (event)"); } else Logf("HANDS: wheelcal event ignored: %s", HandsEnabled() ? "VR is not running" : "hands are off (hands.ini hands=1, then restart the game)");
    }
    if (g_evDepth && WaitForSingleObject(g_evDepth, 0) == WAIT_OBJECT_0) DdTrigger("depthdump event");
    if (DdActive()) {
        ID3D12Device* dev = nullptr;
        { SrwS lk(&g_scLock); if (g_gameQ) g_gameQ->GetDevice(IID_PPV_ARGS(&dev)); }
        DdPoll(dev); if (dev) dev->Release();
    }
    if (g_stArmed.load() && g_vs.load() != VS_OFF) {   // vrhook_st: our depth copy ring for the game's current depth texture
        ID3D12Device* dev = nullptr;
        { SrwS lk(&g_scLock); if (g_gameQ) g_gameQ->GetDevice(IID_PPV_ARGS(&dev)); }
        if (dev) { StMaintain(dev); dev->Release(); }
    }
    if (g_evOn && WaitForSingleObject(g_evOn, 0) == WAIT_OBJECT_0) { g_userOff = false; VrStart("vr event"); }
    if (g_evOff && WaitForSingleObject(g_evOff, 0) == WAIT_OBJECT_0) { g_userOff = true; VrStopAll("vroff event"); }
    if (g_evRecentre && WaitForSingleObject(g_evRecentre, 0) == WAIT_OBJECT_0) { if (g_vs.load() != VS_OFF) { g_recentreReq = true; Logf("VR recentre requested (event)"); } }
    if (g_evWide && WaitForSingleObject(g_evWide, 0) == WAIT_OBJECT_0) { if (g_vs.load() != VS_OFF) g_wantWide = !g_wantWide.load(); else Logf("VR wide event: VR is not running"); }
    WidePoll();
    if (g_evDump && WaitForSingleObject(g_evDump, 0) == WAIT_OBJECT_0) {
        if (g_vs.load() == VS_RUNNING && g_copyOn.load()) { g_dumpReq = true; Logf("VR dump requested (event): next copied frame"); } else Logf("VR dump event: no VR copy running (state %s)", kVsName[g_vs.load() & 3]);
    }
    if (g_xrThread && g_threadEnded.load()) {   // the XR thread finished (stop, no headset, session ended by the runtime)
        WaitForSingleObject(g_xrThread, 1000); CloseHandle(g_xrThread); g_xrThread = nullptr;
        bool wasStop = g_stopReq.load();
        g_vs = VS_OFF; g_wide = false;
        if (!wasStop && g_ran.load()) GameAllOff("VR session ended by the runtime/headset side");
        else {   // switch off what VR itself turned on (F4/vr off already did everything)
            if (g_weEye && CamEyeOn()) CamToggleEye("VR stopped");
            if (g_weF3 && GameF3Mode()) GameCycleF3Off("VR stopped");
            if (g_weChan && GameChanOn()) GameTogglePoseChannel("VR stopped");
        }
        g_weChan = g_weEye = g_weF3 = false;
        Logf("VR: off; %s; %s", GameModeStates().c_str(), CamModeStates().c_str());
    }
    if (kMod) ModPoll();
}
