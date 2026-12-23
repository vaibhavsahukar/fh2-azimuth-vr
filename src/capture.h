// capture.h - Phase 1: hotkey-triggered full-frame dump (command recording, state replay, constant data)
#pragma once
#include "common.h"

extern std::atomic<bool> g_light;    // light mode: no per-draw hooks (set at init from vrlaunch --light)
extern std::atomic<bool> g_recMode;  // command lists Reset now start recording
extern std::atomic<bool> g_anyRec;   // some list may be recording (cheap gate for the extra hooks)

// ---------------------------------------------------------------- recorded command stream
// Each record is { uint16 op; uint16 len; payload[len] }. Pointers are stored raw and resolved at replay.
enum CapOp : uint16_t {
    OP_RESET = 1, OP_PSO, OP_GRS, OP_CRS, OP_GCONST, OP_CCONST, OP_GCBV, OP_GSRV, OP_GUAV, OP_CCBV, OP_CSRV, OP_CUAV,
    OP_GTAB, OP_CTAB, OP_TOPO, OP_VB, OP_IB, OP_VP, OP_SC, OP_OM, OP_HEAPS, OP_DRAW, OP_DRAWIDX, OP_DISPATCH, OP_EI,
    OP_COPYBUF, OP_CLEARRT, OP_CLEARDS, OP_RESOLVE, OP_COPYRES, OP_COPYTEX, OP_BUNDLE, OP_BEGINRP, OP_ENDRP,
};
#pragma pack(push, 4)
struct RecTarget { ResInfo* ri; uint32_t fmt; uint64_t handle; };
struct RecPtr { void* p; };
struct RecConst { uint32_t idx, off, n; /* uint32 vals[n] follow */ };
struct RecVa { uint32_t idx; uint64_t va; };
struct RecVB { uint32_t start, n; /* D3D12_VERTEX_BUFFER_VIEW v[n] follow */ };
struct RecIB { uint32_t has; D3D12_INDEX_BUFFER_VIEW v; };
struct RecVP { uint32_t n; D3D12_VIEWPORT v; };
struct RecSC { uint32_t n; D3D12_RECT r; };
struct RecOM { uint32_t n, hasDs; RecTarget ds; /* RecTarget rt[n] follow */ };
struct RecHeaps { uint32_t n; void* h[2]; };
struct RecDraw { uint32_t a, b, c; int32_t d; uint32_t e; };
struct RecEI { void* sig; uint32_t max; void* arg; uint64_t argOff; void* cnt; uint64_t cntOff; };
struct RecCopyBuf { void* dst; uint64_t dstOff; void* src; uint64_t srcOff; uint64_t n; };
struct RecClearRT { RecTarget t; float c[4]; };
struct RecClearDS { RecTarget t; uint32_t flags; float d; uint32_t s; };
struct RecTwo { void* a; void* b; uint32_t fmt; };
#pragma pack(pop)

// ---------------------------------------------------------------- registries (always on in full mode)
void CapInit(bool light);  // starts the hotkey thread (full mode)
void CapRegisterRootSig(void* rs, const void* blob, size_t size);
struct PsoShaders { D3D12_SHADER_BYTECODE vs, ps, ds, hs, gs, cs, as, ms; void* rootSig; int topo; };
void CapRegisterPso(void* pso, bool compute, const PsoShaders& sh, const std::string& desc);
void CapRegisterHeap(ID3D12DescriptorHeap* h, const D3D12_DESCRIPTOR_HEAP_DESC& d, ID3D12Device* dev);
void CapRegisterBuffer(ID3D12Resource* r, const D3D12_RESOURCE_DESC& d, int heapType);
void CapHookDevice(ID3D12Device* dev);      // CBV/SRV/UAV creation + CopyDescriptors* shadowing
void CapHookResource(ID3D12Resource* r);    // Map/Unmap

// ---------------------------------------------------------------- frame capture state machine
void CapOnPresent(uint32_t frame);          // called at every frame boundary
bool CapCapturing();                        // true while ECLs belong to the captured frame
void CapOnECL(const std::string& qlabel, UINT n, ID3D12CommandList* const* lists);

uint8_t* CapCpuForVa(uint64_t va, uint64_t* avail);                       // CPU pointer of a mapped buffer VA
void CapMappedRanges(std::vector<std::pair<uintptr_t, size_t>>& out);       // CPU ranges of mapped buffers

// camtools.cpp (Phase 3): F10 camera memory scan, F11 eye-shift test
void CamTriggerScan(const char* why);
void CamCycleShift(const char* why);
void CamCycleF12(const char* why);       // F12 camera-object write test
void CamTriggerWatch(const char* why);   // F8 hardware write watchpoints (watch.cpp)
bool CamAdoptObject(uintptr_t anchor);   // camera object found by the view writer's caller (vrhook_st4)
bool CamGetAnchor(uintptr_t* anchor);    // camera object anchor (float position, base + 0x110) from the last F10 scan
// gamecode.cpp (Phase 5): game image identity, .pdata, signature-checked RVAs, F6 code dump
void GameImageLog(const char* why);      // "startup" or a hotkey name (logged once at the first hotkey use)
void GameCodeDump(const char* why);      // F6 (read only)
void GameCycleFov(const char* why);      // F7: fov setter hook, off -> 70 -> 90 -> off
void GameCyclePose(const char* why);     // F5: position-copy post hooks, off -> +1 m -> -1 m -> off
void GameHooksPoll();                    // hotkey thread: automatic switch-off when the object stops validating
bool GameHooksActive();
bool GamePoseOn(); bool GameF3On();
void GameCycleF3(const char* why);       // F3: decoupled fov (game culls wide, picture kept), 50 -> 90 -> 120 -> off
void GameAllOff(const char* why);        // F4: everything off
void GameCycleView(const char* why);     // F2: view-matrix writer hook (needs F8b), yaw +-15 / pitch +-10
void GameCycleViewT(const char* why);    // F1: same hook, +0.3 m right/up/forward, roll +10, combined
void GameTogglePoseChannel(const char* why);   // Shift+F1: external head pose from Local\vrhook_pose_<pid>
void GamePoseChannelInit();              // creates the shared memory (at start-up)
struct VrPoseBlock;
bool GameGetEyeData(VrPoseBlock& out);   // eye data from the pose block (per-eye b2 rewrite)
bool CamEyeOn();
void CamSetB3Follow(bool on);            // keep b3 camera positions on the (translated) eye
void CamToggleEye(const char* why);      // Shift+F2: per-eye b2/b3 rewrite from the pose block
void CamTriggerWatchOrient(const char* why);   // F8b (Shift+F8): orientation writer watchpoints (watch.cpp)
void GameLogModeStates(const char* where);
std::string GameModeStates();
// camtools.cpp: F11/F12 control for F4/auto-revert, F3 b2 rewrite
int CamShiftMode(); void CamShiftOff(const char* why); int CamF12Mode(); void CamF12Off(const char* why);
void CamAutoRevert(double limitSec); std::string CamModeStates();
void CamSetDecoupledFov(bool on, double origFov);
bool CamValidateAnchor(uintptr_t anchor, std::string& why);   // fixed-offset layout check of a camera object anchor
// hooks_d3d12.cpp: draws per render target while g_countDraws
extern std::atomic<bool> g_countDraws;
void DrawCountsTake(std::string& out, uint32_t* mainDraws);
struct MainView { double fov, aspect, pos[3], right[3], fwd[3]; };
void GameHooksOnFrame(const MainView* mv, uintptr_t anchor, bool objOk, const char* why, uint32_t frame, const char* missing);   // render thread, g_camLock held
uint32_t CamOnECL(UINT n, ID3D12CommandList* const* lists);   // before the real ExecuteCommandLists; returns the b2 (camera) binds seen
bool CamPeekMainView(double fwd[3], double right[3], double pos[3], double* xs, double* ys);   // main b2 view of the CURRENT window so far (Phase 9b)
void CamOnPresent(uint32_t frame);
extern std::atomic<bool> g_trackBinds;                    // record root CBV bindings per command list
bool GetListBinds(void* list, const std::vector<std::pair<uint32_t, uint64_t>>** binds);

// vrxr.cpp (Phase 9): OpenXR session inside the game process
// vrhook_st5: identity of a rendered view = the head pose (sequence number) and eye it was written with
struct VrViewId { bool matched, ambiguous; uint32_t seq; int eye; float dist, deg; };   // eye -1 = both; dist/deg: to the nearest view we wrote (diagnostics)
struct VrSubView { VrViewId id; int proj; double xs, ys, tan[4], fwd[3], pos[3]; };      // proj 0 the game's own (xs, ys), 1 wide (tan), 2 rewrite failed (xs, ys)
VrViewId VrMatchView(const double fwd[3], const double right[3], const double pos[3]);
void VrNoteSubmitted(const VrSubView* v, int n);         // CamOnECL, submission order: the main camera copies of one ExecuteCommandLists
// vrhook_st6 "nativeproj": while the wide culling fov is on, the camera OBJECT itself gets this vertical fov and aspect, so that everything
// the game computes from its camera (name tags, light glows, culling, unprojection) uses the same frustum as the picture. fov 0 = off (120 deg, own aspect)
void GameSetWideProj(float fovDeg, float aspect);
double GameRenderAspect();                               // the game's own aspect = that of its render target (0: never changed by us)
bool GameWideProj(double* xs, double* ys);               // the projection the object gets (false: off)
struct NatStats { uint32_t writes, putBack, kept; bool hooked; uint64_t match, other; }; NatStats GameNatStats();
struct LightStats { uint64_t same, proj, view, fixed, failed, invSame, invOther, invFixed; }; LightStats CamLightStats();   // vrhook_st7: the light culling's and the pixel shaders' own copies of the projection
extern std::atomic<uint64_t> g_natMatch, g_natOther;     // main b2 copies whose game-made projection was / was not ours
bool VrFlat();                                           // vrhook_st6: a menu (or no live camera) is shown as a flat screen: the game draws its own, unchanged view
struct VrHudXf { double sx, sy, ox, oy; };                // target pixels: x' = ox + x * sx, y' = oy + y * sy
bool VrHudTransform(double w, double h, VrHudXf& x);     // render thread, main target w x h: false = leave the HUD where the game puts it
extern std::atomic<bool> g_vrFx, g_vrNoBlur;             // render-list hooks needed (HUD placement, motion blur off)
bool VrWideTangents(float t[4]);                         // the frustum of wide mode (both eyes inside); false: no session
std::string GameViewText();                              // view writer counters
void VrPoll();                                           // hotkey thread: events vr / vroff / recentre / vrwide, session end
void VrHotkey(int which);                                // 0 = Shift+F4 (vr on/off), 1 = Shift+F3 (recentre), 2 = Shift+F5 (wide on/off)
void VrInitEvents();                                     // creates the named events (at start-up)
void VrRequestStop(const char* why);                     // F4 / vr off: the XR thread tears the session down
bool VrSuppressAutoRevert();                             // true while a real VR session runs with the auto-revert disabled
std::string VrStateText();
void VrOnSwapchain(IUnknown* sc, IUnknown* deviceOrQueue);   // CreateSwapChain*: remembers the swap chain's queue
void VrOnPresentPre(IDXGISwapChain* sc);                 // before the real Present: copy into the eye image
void VrOnResizePre(IDXGISwapChain* sc);                  // before ResizeBuffers
void VrNoteMainView(uint32_t frame, const double* fwd, const double* right, const double* pos, double xs, double ys);   // CamOnPresent
void VrOnRenderEcl(void* queue);                         // PreECL: this ECL carried camera (b2) binds -> render queue, window
void VrOnQueueSignal(void* queue, void* fence, uint64_t value);   // ID3D12CommandQueue::Signal (after the real call)
void VrOnQueueWait(void* queue, void* fence, uint64_t value);     // ID3D12CommandQueue::Wait (before the real call)
bool GameChanOn(); bool GameChanLive(); int GameF3Mode();   // Live: the head pose reached a game view within 0.4 s
VrPoseBlock* GamePoseBlock();
void GameSetAltEye(bool on, double xLeft, double xRight); bool GameAltEye();   // alternate-eye stereo: camera offsets along its own x axis (m)

// vrstereo.cpp (vrhook_st2): per-frame capture of the MAIN CAMERA's depth buffer for stereo by depth reprojection
extern std::atomic<bool> g_stArmed;                      // hooks needed (VR on with stereo, or a depth dump)
void StArm(bool on);                                     // VR stereo on/off
void StArmDump(bool on);                                 // depth dump on/off
void StNoteMainDepth(ResInfo* ds, uint32_t draws);       // CamOnECL: draws that ran with the main camera's b2 and this depth buffer
void StOnPresent(UINT64 bbW, UINT bbH);                  // Present thread: picks the main camera's depth buffer
ResInfo* StMainDepth(); std::string StMainText();
void StMaintain(ID3D12Device* dev);                      // hotkey thread: our copy ring for the active source
void StOnBarrier(ID3D12GraphicsCommandList* cl, UINT n, const D3D12_RESOURCE_BARRIER* b);   // after the game's ResourceBarrier
void StOnClearDepth(void* list, ResInfo* ri);            // after the game's ClearDepthStencilView (depth plane)
void StOnReset(void* list);
void StOnECL(UINT n, ID3D12CommandList* const* lists);   // before the real ExecuteCommandLists
struct StSelf { StSelf(); ~StSelf(); bool prev; };        // scope: barriers recorded by us are ignored by our own hooks
uint64_t StCapturesSubmitted();
uint32_t StCaptureGen(uint64_t num);                     // game frame (depth-clear count) of a capture
ID3D12Resource* StCapture(uint64_t num, UINT64* w, UINT* h);
std::string StStatsText();
std::string StProbeText();
bool StGateOpen();                                       // the newest depth samples look like the main camera's depth
void StProbeSubmit(ID3D12CommandQueue* q, ID3D12Resource* tex, UINT64 w, UINT h);
void StProbeHarvest(bool linear, double A, double B);

// vrdepthdump.cpp: event 'depthdump' - one game frame, every depth-like full/quarter-res texture + the command stream -> logs
void DdNoteResource(ResInfo* ri);                        // every RT/DS resource creation
void DdTrigger(const char* why);                         // hotkey thread
void DdPoll(ID3D12Device* dev);                          // hotkey thread
bool DdActive();
void DdOnBarrier(ID3D12GraphicsCommandList* cl, UINT n, const D3D12_RESOURCE_BARRIER* b);
void DdOnMainClear(void* list);
void DdOnClear(void* list, ResInfo* ri);               // any depth clear: that buffer is in DEPTH_WRITE
void DdOnTargets(ID3D12GraphicsCommandList* cl, const char* text, ResInfo* ds, uint32_t drawsBefore);
void DdOnEvent(void* list, const char* text);            // dispatch / copy / resolve / clear, only while a dump records
bool DdRecording();
void DdAfterECL(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists);
void DdOnPresentPre(ID3D12CommandQueue* q, ID3D12Resource* bb);
std::string VrWriteBmp(const std::wstring& path, const uint8_t* m, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp, DXGI_FORMAT f, UINT w, UINT h);   // vrxr.cpp

// per list: depth buffer bound from bind index `bindStart` on, draws made with it (hooks_d3d12.cpp, while g_stArmed)
struct DsSeg { ResInfo* ds; uint32_t bindStart, draws; };
bool GetListDsSegs(void* list, const std::vector<DsSeg>** segs);

// provided by hooks_d3d12.cpp: access to a list's recorded stream
bool GetListRecording(void* list, const uint8_t** data, size_t* len, int* type, uint32_t* id, bool* overflow);
// packaged mod
int GameModProbe(); bool GameViewWatch(bool on); double GameMainViewAge(); void VrModKeys();
