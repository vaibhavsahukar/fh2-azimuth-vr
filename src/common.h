// common.h - shared infrastructure for vrhook.dll (passive D3D12/DXGI/DInput tracer)
#pragma once
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define DIRECTINPUT_VERSION 0x0800
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <dinput.h>
#include <atomic>
#include <string>
#include <vector>
#include <cstdint>
#include <cstdio>
#include <cstdarg>
#include "slots.h"

#ifdef FH2VR_MOD
constexpr bool kMod = true;    // the packaged mod (package.bat): VR starts by itself, one settings.ini, small log
#else
constexpr bool kMod = false;   // developer build (build.bat)
#endif
extern bool g_quiet;           // packaged mod without developer=1: no test keys/events/dumps, short log

// ---------------------------------------------------------------- logging
void LogInit(const wchar_t* path);
void Logf(const char* fmt, ...);            // one line, prefixed "+sec.ms tid", '\n' appended
void LogBlock(const std::string& s);        // raw text, already newline-terminated
void LogFinalFlush(const char* extra = nullptr);   // best effort, used at process exit
double NowSec();                            // seconds since tracer init
std::string Fmt(const char* fmt, ...);

extern volatile LONG g_faults;              // swallowed exceptions inside hook bodies

// Run logging code with every exception (SEH or C++) swallowed and GetLastError preserved,
// so nothing we do can escape into the host. Requires /EHa so C++ locals unwind.
template <class F> inline void Guard(F&& f) {
    DWORD le = GetLastError();
    __try { f(); } __except (EXCEPTION_EXECUTE_HANDLER) { InterlockedIncrement(&g_faults); }
    SetLastError(le);
}

// RAII SRW locks (so an exception can never leave a lock held)
struct SrwX { SRWLOCK* l; explicit SrwX(SRWLOCK* x) : l(x) { AcquireSRWLockExclusive(l); } ~SrwX() { ReleaseSRWLockExclusive(l); } };
struct SrwS { SRWLOCK* l; explicit SrwS(SRWLOCK* x) : l(x) { AcquireSRWLockShared(l); } ~SrwS() { ReleaseSRWLockShared(l); } };

// ---------------------------------------------------------------- vtable hooking
// One SlotHook per interface method. Each distinct implementation function found in that slot
// (normally exactly one) gets its own MinHook hook and its own templated detour instance <K>,
// so every detour knows its exact trampoline. Max 4 implementation classes per slot.
constexpr int kMaxImpl = 4;
struct SlotHook {
    const char* name;
    void* targets[kMaxImpl];
    void* tramps[kMaxImpl];
    volatile LONG n;
};
struct Det4 { void* d[kMaxImpl]; };
#define DET4(fn) Det4{ { (void*)&fn<0>, (void*)&fn<1>, (void*)&fn<2>, (void*)&fn<3> } }
// call the original from inside detour template `fn<K>`
#define ORIG(H, fn) ((decltype(&fn<K>))((H).tramps[K]))

// Install hooks for a batch of slots of one vtable. Slots whose implementation function is shared
// with another slot (identical-code folding) are skipped and reported, so a detour can never
// see arguments of the wrong method. Applies all queued hooks at once.
struct SlotReq { SlotHook* h; int slot; Det4 det; };
void InstallSlots(const char* what, void** vtbl, const SlotReq* reqs, int count);

// ---------------------------------------------------------------- names / formatting helpers
const char* FmtName(DXGI_FORMAT f);         // "R8G8B8A8_UNORM" or "fmt#123"
std::string IidName(REFIID riid);
std::string GuidStr(const GUID& g);
std::string ResFlagsStr(UINT f);
std::string DescStr(const D3D12_RESOURCE_DESC& d);
const char* QueueTypeName(int t);
const char* HeapTypeName(int t);
std::string ModuleOf(const void* addr);     // "d3d12core.dll+0x1234"

// ---------------------------------------------------------------- shared tracer state
// resource registry (render targets / depth targets / backbuffers)
struct ResInfo {
    int id;
    void* res;
    D3D12_RESOURCE_DESC desc;
    bool backbuffer;
    char origin[24];
    double firstSeen;
    uint32_t firstFrame;
    std::atomic<uint64_t> rtBinds{0}, dsBinds{0}, rtClears{0}, dsClears{0};
    std::atomic<uint32_t> winRT{0xffffffff}, winDS{0xffffffff};
    std::atomic<uint32_t> lastBoundFrame{0};
    float lastDepthClear;    // NaN until cleared
    uint64_t tableBindsSnapshot;  // flush thread only
};
ResInfo* RegisterResource(void* res, const D3D12_RESOURCE_DESC& d, const char* origin, bool backbuffer);
ResInfo* FindResource(void* res);

extern std::atomic<uint32_t> g_frame;       // number of Presents seen (frame index)
extern std::atomic<bool> g_detailFrame;     // current frame is a per-frame-detail frame
void OnPresentFrame(void* swapchain, UINT sync, UINT flags, int which, double cpuMs);
void NoteNewSwapChain();
void RegisterQueueForSwapchain(void* queue, void* swapchain);
std::string QueueLabel(void* queue);

// hook entry points used across files
void HookD3D12Device(ID3D12Device* dev, const char* why);
void HookDxgiFactory(IUnknown* factory, const char* why);
void HookDInput(IUnknown* di, REFIID riid);
void PeriodicTick();   // called by the flush thread
void ProcessExitSummary();

// export-level detours (defined in hooks_*.cpp)
HRESULT WINAPI Hk_D3D12CreateDevice(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
HRESULT WINAPI Hk_CreateDXGIFactory(REFIID, void**);
HRESULT WINAPI Hk_CreateDXGIFactory1(REFIID, void**);
HRESULT WINAPI Hk_CreateDXGIFactory2(UINT, REFIID, void**);
HRESULT WINAPI Hk_DirectInput8Create(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN);
extern decltype(&Hk_D3D12CreateDevice) o_D3D12CreateDevice;
extern decltype(&Hk_CreateDXGIFactory) o_CreateDXGIFactory;
extern decltype(&Hk_CreateDXGIFactory1) o_CreateDXGIFactory1;
extern decltype(&Hk_CreateDXGIFactory2) o_CreateDXGIFactory2;
extern decltype(&Hk_DirectInput8Create) o_DirectInput8Create;
