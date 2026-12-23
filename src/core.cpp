// core.cpp - logging, hook installation helpers, names, init thread, DllMain
#include "capture.h"
#include "hands.h"
#include "modstatus.h"
#include <tlhelp32.h>
#include <algorithm>
#include "../third_party/minhook/include/MinHook.h"

volatile LONG g_faults = 0;
bool g_quiet = false;
static HMODULE g_self = nullptr;
std::wstring g_logsDir;

// ================================================================ logging
// Producers append formatted text to an in-memory buffer under a short SRW lock;
// a background thread swaps the buffer out every 250 ms and writes it to disk.
static SRWLOCK g_logLock = SRWLOCK_INIT;
static std::string* g_logBuf = nullptr;
static HANDLE g_logFile = INVALID_HANDLE_VALUE;
static HANDLE g_stopEvt = nullptr;
static LARGE_INTEGER g_qpf, g_qpc0;
static std::atomic<uint64_t> g_droppedBytes{0};
static const size_t kMaxPending = 64u << 20;

double NowSec() {
    LARGE_INTEGER t; QueryPerformanceCounter(&t);
    return double(t.QuadPart - g_qpc0.QuadPart) / double(g_qpf.QuadPart);
}

void LogInit(const wchar_t* path) {
    QueryPerformanceFrequency(&g_qpf); QueryPerformanceCounter(&g_qpc0);
    g_logBuf = new std::string(); g_logBuf->reserve(1 << 20);
    g_logFile = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
}

static void Append(const char* s, size_t n) {
    if (!g_logBuf) return;
    SrwX lk(&g_logLock);
    if (g_logBuf->size() + n > kMaxPending) { g_droppedBytes += n; return; }
    g_logBuf->append(s, n);
}

std::string Fmt(const char* fmt, ...) {
    char tmp[1024];
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n < 0) return std::string();
    if (n < (int)sizeof(tmp)) return std::string(tmp, n);
    std::string s; s.resize(n + 1);
    va_start(ap, fmt); vsnprintf(&s[0], n + 1, fmt, ap); va_end(ap);
    s.resize(n); return s;
}

// packaged mod: only lines a person can use to find out why VR does not work; decided by the format string, before any formatting
static bool QuietKeep(const char* f) {
    static const char* const no[] = {"VR frame identity", "VR: event"};
    static const char* const yes[] = {"FH2VR", "VR", "HANDS", "MH_", "export hook", "init done", "eye rewrite ->", "pose channel", "F4 ALL OFF", "F3 mode", "game image identity", "%s refused",
                                      "%s: view writer", "D3D12CreateDevice", "Present returned", "ResizeBuffers"};
    for (auto* p : no) if (!strncmp(f, p, strlen(p))) return false;
    for (auto* p : yes) if (!strncmp(f, p, strlen(p))) return true;
    return false;
}
void Logf(const char* fmt, ...) {
    if (g_quiet && !QuietKeep(fmt)) return;
    char tmp[2048];
    int p = snprintf(tmp, sizeof(tmp), "+%9.3f %5lu  ", NowSec(), GetCurrentThreadId());
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(tmp + p, sizeof(tmp) - p - 2, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n < sizeof(tmp) - p - 2) {
        size_t len = (size_t)p + (size_t)n;
        tmp[len++] = '\n';
        Append(tmp, len);
        return;
    }
    std::string big(tmp, p);   // long line: format again into a heap string
    big.resize((size_t)p + n + 1);
    va_start(ap, fmt); vsnprintf(&big[p], (size_t)n + 1, fmt, ap); va_end(ap);
    big[(size_t)p + n] = '\n';
    Append(big.data(), big.size());
}

void LogBlock(const std::string& s) { if (g_quiet) return; Append(s.data(), s.size()); }

static void WriteOut(const std::string& s) {
    if (g_logFile == INVALID_HANDLE_VALUE || s.empty()) return;
    if (g_quiet) {   // packaged mod: never more than about 4 MB per game start
        static size_t total = 0; static bool full = false;
        if (full) return;
        total += s.size();
        if (total > (4u << 20)) { full = true; static const char m[] = "log full, nothing more is written\n"; DWORD w2 = 0; WriteFile(g_logFile, m, sizeof(m) - 1, &w2, nullptr); return; }
    }
    DWORD w = 0; WriteFile(g_logFile, s.data(), (DWORD)s.size(), &w, nullptr);
}

static void FlushNow() {
    std::string out;
    { SrwX lk(&g_logLock); out.swap(*g_logBuf); }
    WriteOut(out);
}

// Called from DLL_PROCESS_DETACH at process exit: other threads are already gone and might have
// died holding the lock, so only try-acquire; never block.
void LogFinalFlush(const char* extra) {
    if (!g_logBuf) return;
    if (!TryAcquireSRWLockExclusive(&g_logLock)) return;
    std::string out; out.swap(*g_logBuf);
    ReleaseSRWLockExclusive(&g_logLock);
    char tail[256];
    int n = snprintf(tail, sizeof(tail), "+%9.3f %5lu  process exiting (DLL_PROCESS_DETACH): frames=%u faults=%ld dropped_log_bytes=%llu\n",
                     NowSec(), GetCurrentThreadId(), g_frame.load(), g_faults, (unsigned long long)g_droppedBytes.load());
    out.append(tail, n > 0 ? n : 0);
    if (extra) out += extra;
    WriteOut(out);
    FlushFileBuffers(g_logFile);
}

static DWORD WINAPI FlushThread(void*) {
    for (;;) {
        DWORD r = WaitForSingleObject(g_stopEvt, 250);
        Guard([] { PeriodicTick(); });
        Guard([] { FlushNow(); });
        if (r == WAIT_OBJECT_0) break;
    }
    return 0;
}

// ================================================================ names
static const char* kFmt[] = {
 "UNKNOWN","R32G32B32A32_TYPELESS","R32G32B32A32_FLOAT","R32G32B32A32_UINT","R32G32B32A32_SINT",
 "R32G32B32_TYPELESS","R32G32B32_FLOAT","R32G32B32_UINT","R32G32B32_SINT","R16G16B16A16_TYPELESS",
 "R16G16B16A16_FLOAT","R16G16B16A16_UNORM","R16G16B16A16_UINT","R16G16B16A16_SNORM","R16G16B16A16_SINT",
 "R32G32_TYPELESS","R32G32_FLOAT","R32G32_UINT","R32G32_SINT","R32G8X24_TYPELESS","D32_FLOAT_S8X24_UINT",
 "R32_FLOAT_X8X24_TYPELESS","X32_TYPELESS_G8X24_UINT","R10G10B10A2_TYPELESS","R10G10B10A2_UNORM",
 "R10G10B10A2_UINT","R11G11B10_FLOAT","R8G8B8A8_TYPELESS","R8G8B8A8_UNORM","R8G8B8A8_UNORM_SRGB",
 "R8G8B8A8_UINT","R8G8B8A8_SNORM","R8G8B8A8_SINT","R16G16_TYPELESS","R16G16_FLOAT","R16G16_UNORM",
 "R16G16_UINT","R16G16_SNORM","R16G16_SINT","R32_TYPELESS","D32_FLOAT","R32_FLOAT","R32_UINT","R32_SINT",
 "R24G8_TYPELESS","D24_UNORM_S8_UINT","R24_UNORM_X8_TYPELESS","X24_TYPELESS_G8_UINT","R8G8_TYPELESS",
 "R8G8_UNORM","R8G8_UINT","R8G8_SNORM","R8G8_SINT","R16_TYPELESS","R16_FLOAT","D16_UNORM","R16_UNORM",
 "R16_UINT","R16_SNORM","R16_SINT","R8_TYPELESS","R8_UNORM","R8_UINT","R8_SNORM","R8_SINT","A8_UNORM",
 "R1_UNORM","R9G9B9E5_SHAREDEXP","R8G8_B8G8_UNORM","G8R8_G8B8_UNORM","BC1_TYPELESS","BC1_UNORM",
 "BC1_UNORM_SRGB","BC2_TYPELESS","BC2_UNORM","BC2_UNORM_SRGB","BC3_TYPELESS","BC3_UNORM","BC3_UNORM_SRGB",
 "BC4_TYPELESS","BC4_UNORM","BC4_SNORM","BC5_TYPELESS","BC5_UNORM","BC5_SNORM","B5G6R5_UNORM",
 "B5G5R5A1_UNORM","B8G8R8A8_UNORM","B8G8R8X8_UNORM","R10G10B10_XR_BIAS_A2_UNORM","B8G8R8A8_TYPELESS",
 "B8G8R8A8_UNORM_SRGB","B8G8R8X8_TYPELESS","B8G8R8X8_UNORM_SRGB","BC6H_TYPELESS","BC6H_UF16","BC6H_SF16",
 "BC7_TYPELESS","BC7_UNORM","BC7_UNORM_SRGB" };

const char* FmtName(DXGI_FORMAT f) {
    if ((unsigned)f < sizeof(kFmt) / sizeof(kFmt[0])) return kFmt[f];
    static thread_local char b[16];
    snprintf(b, sizeof(b), "fmt#%u", (unsigned)f);
    return b;
}

std::string GuidStr(const GUID& g) {
    return Fmt("{%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}", g.Data1, g.Data2, g.Data3,
               g.Data4[0], g.Data4[1], g.Data4[2], g.Data4[3], g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7]);
}

std::string IidName(REFIID r) {
    struct E { const IID* iid; const char* n; };
    static const E t[] = {
        {&__uuidof(IUnknown), "IUnknown"},
        {&__uuidof(ID3D12Device), "ID3D12Device"}, {&__uuidof(ID3D12Device1), "ID3D12Device1"},
        {&__uuidof(ID3D12Device2), "ID3D12Device2"}, {&__uuidof(ID3D12Device3), "ID3D12Device3"},
        {&__uuidof(ID3D12Device4), "ID3D12Device4"}, {&__uuidof(ID3D12Device5), "ID3D12Device5"},
        {&__uuidof(ID3D12Device6), "ID3D12Device6"}, {&__uuidof(ID3D12Device7), "ID3D12Device7"},
        {&__uuidof(ID3D12Device8), "ID3D12Device8"}, {&__uuidof(ID3D12Device9), "ID3D12Device9"},
        {&__uuidof(ID3D12Device10), "ID3D12Device10"},
        {&__uuidof(ID3D12CommandList), "ID3D12CommandList"},
        {&__uuidof(ID3D12GraphicsCommandList), "ID3D12GraphicsCommandList"},
        {&__uuidof(ID3D12GraphicsCommandList1), "ID3D12GraphicsCommandList1"},
        {&__uuidof(ID3D12GraphicsCommandList2), "ID3D12GraphicsCommandList2"},
        {&__uuidof(ID3D12GraphicsCommandList3), "ID3D12GraphicsCommandList3"},
        {&__uuidof(ID3D12GraphicsCommandList4), "ID3D12GraphicsCommandList4"},
        {&__uuidof(ID3D12GraphicsCommandList5), "ID3D12GraphicsCommandList5"},
        {&__uuidof(ID3D12GraphicsCommandList6), "ID3D12GraphicsCommandList6"},
        {&__uuidof(ID3D12GraphicsCommandList7), "ID3D12GraphicsCommandList7"},
        {&__uuidof(ID3D12CommandQueue), "ID3D12CommandQueue"},
        {&__uuidof(ID3D12Resource), "ID3D12Resource"}, {&__uuidof(ID3D12Resource1), "ID3D12Resource1"},
        {&__uuidof(ID3D12Resource2), "ID3D12Resource2"}, {&__uuidof(ID3D12Pageable), "ID3D12Pageable"},
        {&__uuidof(ID3D12DeviceChild), "ID3D12DeviceChild"}, {&__uuidof(ID3D12Object), "ID3D12Object"},
        {&__uuidof(ID3D12PipelineState), "ID3D12PipelineState"},
        {&__uuidof(IDXGIFactory), "IDXGIFactory"}, {&__uuidof(IDXGIFactory1), "IDXGIFactory1"},
        {&__uuidof(IDXGIFactory2), "IDXGIFactory2"}, {&__uuidof(IDXGIFactory3), "IDXGIFactory3"},
        {&__uuidof(IDXGIFactory4), "IDXGIFactory4"}, {&__uuidof(IDXGIFactory5), "IDXGIFactory5"},
        {&__uuidof(IDXGIFactory6), "IDXGIFactory6"}, {&__uuidof(IDXGIFactory7), "IDXGIFactory7"},
        {&__uuidof(IDXGISwapChain), "IDXGISwapChain"}, {&__uuidof(IDXGISwapChain1), "IDXGISwapChain1"},
        {&__uuidof(IDXGISwapChain2), "IDXGISwapChain2"}, {&__uuidof(IDXGISwapChain3), "IDXGISwapChain3"},
        {&__uuidof(IDXGISwapChain4), "IDXGISwapChain4"},
        {&IID_IDirectInput8W, "IDirectInput8W"}, {&IID_IDirectInput8A, "IDirectInput8A"},
    };
    for (auto& e : t) if (InlineIsEqualGUID(r, *e.iid)) return e.n;
    return GuidStr(r);
}

std::string ResFlagsStr(UINT f) {
    static const char* n[] = {"RT","DS","UAV","NOSRV","XADAPTER","SIMUL","VDECREF","VENCREF","RTAS"};
    std::string s;
    for (int i = 0; i < 9; ++i) if (f & (1u << i)) { if (!s.empty()) s += '|'; s += n[i]; }
    if (f & ~0x1FFu) s += Fmt("%s0x%X", s.empty() ? "" : "|", f & ~0x1FFu);
    return s.empty() ? "none" : s;
}

std::string DescStr(const D3D12_RESOURCE_DESC& d) {
    static const char* dim[] = {"UNKNOWN","BUFFER","TEX1D","TEX2D","TEX3D"};
    const char* dn = (unsigned)d.Dimension < 5 ? dim[d.Dimension] : "DIM?";
    if (d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
        return Fmt("BUFFER %llu bytes flags=%s", (unsigned long long)d.Width, ResFlagsStr(d.Flags).c_str());
    return Fmt("%s %llux%u%s%u mips=%u fmt=%s samples=%u/q%u layout=%d flags=%s", dn,
               (unsigned long long)d.Width, d.Height,
               d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? " depth=" : " arr=", d.DepthOrArraySize,
               d.MipLevels, FmtName(d.Format), d.SampleDesc.Count, d.SampleDesc.Quality, (int)d.Layout,
               ResFlagsStr(d.Flags).c_str());
}

const char* QueueTypeName(int t) {
    static const char* n[] = {"DIRECT","BUNDLE","COMPUTE","COPY","VIDEO_DECODE","VIDEO_PROCESS","VIDEO_ENCODE"};
    return (unsigned)t < 7 ? n[t] : "TYPE?";
}
const char* HeapTypeName(int t) {
    static const char* n[] = {"?","DEFAULT","UPLOAD","READBACK","CUSTOM","GPU_UPLOAD"};
    return (unsigned)t < 6 ? n[t] : "HEAP?";
}

std::string ModuleOf(const void* addr) {
    HMODULE m = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCWSTR)addr, &m) || !m)
        return Fmt("%p", addr);
    wchar_t p[MAX_PATH] = {};
    GetModuleFileNameW(m, p, MAX_PATH);
    const wchar_t* b = wcsrchr(p, L'\\'); b = b ? b + 1 : p;
    return Fmt("%ls+0x%llX", b, (unsigned long long)((const char*)addr - (const char*)m));
}

// ================================================================ vtable hook installation
static SRWLOCK g_hookLock = SRWLOCK_INIT;
static std::vector<std::pair<void*, SlotHook*>>* g_hooked = nullptr;

void InstallSlots(const char* what, void** vtbl, const SlotReq* reqs, int count) {
    SrwX lk(&g_hookLock);
    if (!g_hooked) g_hooked = new std::vector<std::pair<void*, SlotHook*>>();
    // fast path: this exact (vtable, batch) was processed before
    static std::vector<std::pair<void**, const char*>>* seen = new std::vector<std::pair<void**, const char*>>();
    for (auto& p : *seen) if (p.first == vtbl && strcmp(p.second, what) == 0) return;
    seen->push_back({vtbl, what});
    std::vector<void*> fns(count);
    for (int i = 0; i < count; ++i) fns[i] = vtbl[reqs[i].slot];
    std::string report = Fmt("hooking %s (vtable %s):", what, ModuleOf(vtbl).c_str());
    int created = 0;
    for (int i = 0; i < count; ++i) {
        SlotHook* h = reqs[i].h; void* fn = fns[i];
        bool dupInBatch = false;
        for (int j = 0; j < count; ++j) if (j != i && fns[j] == fn) dupInBatch = true;
        bool mine = false; SlotHook* other = nullptr;
        for (auto& p : *g_hooked) if (p.first == fn) { if (p.second == h) mine = true; else other = p.second; }
        if (mine) continue;   // this implementation already hooked
        if (dupInBatch || other) {
            report += Fmt("\n      SKIP %s slot %d: implementation %s shared with %s", h->name, reqs[i].slot,
                          ModuleOf(fn).c_str(), other ? other->name : "another slot of this vtable");
            continue;
        }
        LONG k = h->n;
        if (k >= kMaxImpl) { report += Fmt("\n      SKIP %s: more than %d implementations", h->name, kMaxImpl); continue; }
        MH_STATUS st = MH_CreateHook(fn, reqs[i].det.d[k], &h->tramps[k]);
        if (st == MH_OK) st = MH_QueueEnableHook(fn);
        if (st != MH_OK) {
            report += Fmt("\n      FAIL %s slot %d at %s: %s", h->name, reqs[i].slot, ModuleOf(fn).c_str(), MH_StatusToString(st));
            continue;
        }
        h->targets[k] = fn;
        InterlockedExchange(&h->n, k + 1);
        g_hooked->push_back({fn, h});
        report += Fmt("\n      ok   %-48s slot %3d impl#%ld %s", h->name, reqs[i].slot, k, ModuleOf(fn).c_str());
        ++created;
    }
    MH_STATUS ap = created ? MH_ApplyQueued() : MH_OK;
    report += Fmt("\n      -> %d new hooks, apply=%s", created, MH_StatusToString(ap));
    Logf("%s", report.c_str());
}

// ================================================================ init
decltype(&Hk_D3D12CreateDevice) o_D3D12CreateDevice = nullptr;
decltype(&Hk_CreateDXGIFactory) o_CreateDXGIFactory = nullptr;
decltype(&Hk_CreateDXGIFactory1) o_CreateDXGIFactory1 = nullptr;
decltype(&Hk_CreateDXGIFactory2) o_CreateDXGIFactory2 = nullptr;
decltype(&Hk_DirectInput8Create) o_DirectInput8Create = nullptr;

static bool HookExport(const wchar_t* dll, const char* fn, void* detour, void** orig) {
    HMODULE m = GetModuleHandleW(dll);
    const char* how = "already loaded by host";
    if (!m) {
        wchar_t p[MAX_PATH]; UINT n = GetSystemDirectoryW(p, MAX_PATH);
        if (n == 0 || n > MAX_PATH - 40) return false;
        wcscat_s(p, L"\\"); wcscat_s(p, dll);
        m = LoadLibraryW(p);
        how = "loaded by vrhook from System32";
    }
    if (!m) { Logf("export hook %ls!%s: module not loadable (err %lu)", dll, fn, GetLastError()); return false; }
    wchar_t path[MAX_PATH] = {}; GetModuleFileNameW(m, path, MAX_PATH);
    void* t = (void*)GetProcAddress(m, fn);
    if (!t) { Logf("export hook %ls!%s: export not found in %ls", dll, fn, path); return false; }
    MH_STATUS st = MH_CreateHook(t, detour, orig);
    if (st == MH_OK) st = MH_QueueEnableHook(t);
    Logf("export hook %-32s %s  [%ls, %s] at %s", fn, MH_StatusToString(st), path, how, ModuleOf(t).c_str());
    return st == MH_OK;
}

// packaged mod: logs\FH2VR-*.log, the newest four of earlier starts are kept
static void PruneLogs(const std::wstring& logs) {
    std::vector<std::wstring> v; WIN32_FIND_DATAW fd; HANDLE h = FindFirstFileW((logs + L"\\FH2VR-*.log").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do { if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) v.push_back(fd.cFileName); } while (FindNextFileW(h, &fd));
    FindClose(h);
    std::sort(v.begin(), v.end());   // the name holds the date
    for (size_t i = 0; i + 4 < v.size(); ++i) DeleteFileW((logs + L"\\" + v[i]).c_str());
}
static bool IniFlag(const std::wstring& path, const char* key) {   // key=1 at the start of a line
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    static char b[16384]; DWORD n = 0; ReadFile(f, b, sizeof(b) - 2, &n, nullptr); CloseHandle(f);
    std::string t = "\n" + std::string(b, n), k = std::string("\n") + key + "=1";
    return t.find(k) != std::string::npos;
}
static void DoInit() {
    wchar_t dllPath[MAX_PATH] = {}; GetModuleFileNameW(g_self, dllPath, MAX_PATH);
    std::wstring dir(dllPath);
    dir = dir.substr(0, dir.find_last_of(L'\\'));            // ...\bin
    std::wstring root = dir.substr(0, dir.find_last_of(L'\\')); // ...\vr
    std::wstring logs = root + L"\\logs";
    g_logsDir = logs;
    CreateDirectoryW(logs.c_str(), nullptr);
    if (kMod) { g_quiet = !IniFlag(root + L"\\settings.ini", "developer"); if (g_quiet) g_detailFrame = false; PruneLogs(logs); }
    SYSTEMTIME t; GetLocalTime(&t);
    wchar_t name[MAX_PATH];
    swprintf_s(name, L"%s\\trace-%04u%02u%02u-%02u%02u%02u.log", logs.c_str(), t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    if (kMod) swprintf_s(name, L"%s\\FH2VR-%04u%02u%02u-%02u%02u%02u.log", logs.c_str(), t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    else if (GetFileAttributesW(name) != INVALID_FILE_ATTRIBUTES)
        swprintf_s(name, L"%s\\trace-%04u%02u%02u-%02u%02u%02u-%lu.log", logs.c_str(), t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, GetCurrentProcessId());
    LogInit(name);
    if (kMod) Logf("FH2VR %s, built " __DATE__ ", started %04u-%02u-%02u %02u:%02u:%02u%s", FH2VR_VERSION, t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, g_quiet ? "" : ", DEVELOPER mode");

    wchar_t exe[MAX_PATH] = {}; GetModuleFileNameW(nullptr, exe, MAX_PATH);
    Logf("vrhook phase-0 tracer (passive) built " __DATE__ " " __TIME__);
    Logf("local time %04u-%02u-%02u %02u:%02u:%02u  pid=%lu", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, GetCurrentProcessId());
    Logf("host exe: %ls", exe);
    Logf("cmdline : %ls", GetCommandLineW());
    Logf("vrhook  : %ls", dllPath);
    Logf("log     : %ls", name);

    std::string mods = "modules loaded at injection time:";
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        MODULEENTRY32W me; me.dwSize = sizeof(me);
        for (BOOL ok = Module32FirstW(snap, &me); ok; ok = Module32NextW(snap, &me))
            mods += Fmt("\n      %p %8lu  %ls", me.modBaseAddr, me.modBaseSize, me.szExePath);
        CloseHandle(snap);
    }
    Logf("%s", mods.c_str());

    // light mode is requested by vrlaunch --light through a named event (no environment or file changes)
    wchar_t lightName[64]; swprintf_s(lightName, L"Local\\vrhook_light_%lu", GetCurrentProcessId());
    HANDLE lightEv = OpenEventW(SYNCHRONIZE, FALSE, lightName);
    bool light = lightEv != nullptr;
    if (lightEv) CloseHandle(lightEv);
    Logf("mode: %s", light ? "LIGHT (Present/ECL/swapchain/resource-creation hooks only; no per-draw hooks, no frame dumps)"
                           : "FULL (per-draw counters; F9 frame dump available)");
    CapInit(light);
    GameImageLog("startup");
    GamePoseChannelInit();     // shared memory Local\vrhook_pose_<pid> (only read while the pose-channel mode is on)   // read only; under Azimuth the title image is normally not mapped yet at this point

    MH_STATUS st = MH_Initialize();
    Logf("MH_Initialize: %s", MH_StatusToString(st));
    if (st != MH_OK) return;
    HookExport(L"d3d12.dll", "D3D12CreateDevice", (void*)&Hk_D3D12CreateDevice, (void**)&o_D3D12CreateDevice);
    HookExport(L"dxgi.dll", "CreateDXGIFactory", (void*)&Hk_CreateDXGIFactory, (void**)&o_CreateDXGIFactory);
    HookExport(L"dxgi.dll", "CreateDXGIFactory1", (void*)&Hk_CreateDXGIFactory1, (void**)&o_CreateDXGIFactory1);
    HookExport(L"dxgi.dll", "CreateDXGIFactory2", (void*)&Hk_CreateDXGIFactory2, (void**)&o_CreateDXGIFactory2);
    HookExport(L"dinput8.dll", "DirectInput8Create", (void*)&Hk_DirectInput8Create, (void**)&o_DirectInput8Create);
    { wchar_t hi[MAX_PATH] = {}; DWORD n = GetEnvironmentVariableW(L"VRHOOK_HANDS_INI", hi, MAX_PATH); HandsInit(n && n < MAX_PATH ? std::wstring(hi) : root + (kMod ? L"\\settings.ini" : L"\\hands.ini"), &Logf); }   // the variable: tests only
    st = MH_ApplyQueued();
    Logf("export hooks applied: %s", MH_StatusToString(st));
}

static DWORD WINAPI InitThread(void*) {
    Guard([] { DoInit(); });
    Guard([] {
        g_stopEvt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE ft = CreateThread(nullptr, 0, FlushThread, nullptr, 0, nullptr);
        if (ft) CloseHandle(ft);
        FlushNow();
    });
    // tell vrlaunch (if it launched us) that hooks are in place; it resumes the main thread then
    wchar_t ev[64]; swprintf_s(ev, L"Local\\vrhook_init_%lu", GetCurrentProcessId());
    HANDLE h = OpenEventW(EVENT_MODIFY_STATE, FALSE, ev);
    Guard([h] { Logf("init done; launcher event %s", h ? "signalled" : "not present (not started by vrlaunch)"); });
    if (h) { SetEvent(h); CloseHandle(h); }
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_self = inst;
        DisableThreadLibraryCalls(inst);
        HMODULE pin;   // never unload while hooks point into us
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, (LPCWSTR)&DllMain, &pin);
        // Do no real work under the loader lock: the init thread starts once LoadLibrary returns.
        HANDLE th = CreateThread(nullptr, 0, InitThread, nullptr, 0, nullptr);
        if (th) CloseHandle(th);
    } else if (reason == DLL_PROCESS_DETACH && reserved) {
        Guard([] {
            std::string st = Fmt("+%9.3f %5lu  mode states at process exit: %s; %s%s\n", NowSec(), GetCurrentThreadId(), GameModeStates().c_str(), CamModeStates().c_str(),
                                 (GameHooksActive() || CamShiftMode() || CamF12Mode()) ? "  ** WARNING: a test mode was still ON at exit **" : "");
            LogFinalFlush(st.c_str());
        });
    }
    return TRUE;
}
