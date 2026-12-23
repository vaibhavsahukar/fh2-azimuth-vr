// vrxr_loader.h - minimal in-process OpenXR "loader": finds the active runtime (read only: registry value
// HKLM\SOFTWARE\Khronos\OpenXR\1\ActiveRuntime, or the XR_RUNTIME_JSON environment variable if set), reads its manifest,
// LoadLibrary's the runtime DLL and negotiates with xrNegotiateLoaderRuntimeInterface (loader-runtime interface 1).
// API layers are NOT loaded (deliberate: nothing else gets injected into the host). Header-only; used by vrhook.dll and
// xrprobe.exe. Nothing is written anywhere.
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
#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_D3D12
#include "../third_party/OpenXR-SDK/include/openxr/openxr.h"
#include "../third_party/OpenXR-SDK/include/openxr/openxr_platform.h"
#include "../third_party/OpenXR-SDK/include/openxr/openxr_loader_negotiation.h"

struct XrRuntimeLib {
    HMODULE dll = nullptr;
    PFN_xrGetInstanceProcAddr gipa = nullptr;
    std::wstring manifest, library;
    uint32_t ifaceVersion = 0; XrVersion apiVersion = 0;
    std::string error;
};

// tiny JSON reader for the manifest: the string value of "library_path" (handles \\ and \" escapes only)
inline bool XrJsonLibraryPath(const std::string& json, std::string& out) {
    size_t k = json.find("\"library_path\"");
    if (k == std::string::npos) return false;
    k = json.find(':', k);
    if (k == std::string::npos) return false;
    k = json.find('"', k);
    if (k == std::string::npos) return false;
    out.clear();
    for (size_t i = k + 1; i < json.size(); ++i) {
        char c = json[i];
        if (c == '\\' && i + 1 < json.size()) { out += json[++i]; continue; }
        if (c == '"') return true;
        out += c;
    }
    return false;
}

inline bool XrLoadRuntime(XrRuntimeLib& rt) {
    wchar_t env[1024] = {};
    DWORD n = GetEnvironmentVariableW(L"XR_RUNTIME_JSON", env, 1024);
    if (n > 0 && n < 1024) rt.manifest = env;
    else {
        wchar_t val[1024] = {}; DWORD sz = sizeof(val);
        LONG r = RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Khronos\\OpenXR\\1", L"ActiveRuntime", RRF_RT_REG_SZ | RRF_SUBKEY_WOW6464KEY, nullptr, val, &sz);
        if (r != ERROR_SUCCESS) { rt.error = "no active OpenXR runtime (registry HKLM\\SOFTWARE\\Khronos\\OpenXR\\1 ActiveRuntime missing, error " + std::to_string(r) + ")"; return false; }
        rt.manifest = val;
    }
    HANDLE f = CreateFileW(rt.manifest.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) { rt.error = "cannot open the runtime manifest"; return false; }
    char buf[8192]; DWORD got = 0;
    BOOL ok = ReadFile(f, buf, sizeof(buf) - 1, &got, nullptr);
    CloseHandle(f);
    if (!ok || got == 0) { rt.error = "cannot read the runtime manifest"; return false; }
    std::string json(buf, got), lib;
    if (!XrJsonLibraryPath(json, lib)) { rt.error = "manifest has no library_path"; return false; }
    std::wstring wlib(lib.begin(), lib.end());   // ASCII paths only (true for the Oculus manifest)
    bool relative = !(wlib.size() > 2 && (wlib[1] == L':' || (wlib[0] == L'\\' && wlib[1] == L'\\')));
    if (relative) {
        std::wstring dir = rt.manifest.substr(0, rt.manifest.find_last_of(L"\\/") + 1);
        wlib = dir + wlib;
    }
    wchar_t full[MAX_PATH] = {};
    if (GetFullPathNameW(wlib.c_str(), MAX_PATH, full, nullptr)) wlib = full;
    rt.library = wlib;
    // LOAD_WITH_ALTERED_SEARCH_PATH: the runtime's own dependencies are found next to it
    rt.dll = LoadLibraryExW(wlib.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!rt.dll) { rt.error = "LoadLibrary of the runtime failed, error " + std::to_string(GetLastError()); return false; }
    auto neg = (PFN_xrNegotiateLoaderRuntimeInterface)GetProcAddress(rt.dll, "xrNegotiateLoaderRuntimeInterface");
    if (!neg) { rt.error = "runtime does not export xrNegotiateLoaderRuntimeInterface"; return false; }
    XrNegotiateLoaderInfo li = {};
    li.structType = XR_LOADER_INTERFACE_STRUCT_LOADER_INFO; li.structVersion = XR_LOADER_INFO_STRUCT_VERSION; li.structSize = sizeof(li);
    li.minInterfaceVersion = 1; li.maxInterfaceVersion = XR_CURRENT_LOADER_RUNTIME_VERSION;
    li.minApiVersion = XR_MAKE_VERSION(1, 0, 0); li.maxApiVersion = XR_MAKE_VERSION(1, 0x3ff, 0xfff);
    XrNegotiateRuntimeRequest rq = {};
    rq.structType = XR_LOADER_INTERFACE_STRUCT_RUNTIME_REQUEST; rq.structVersion = XR_RUNTIME_INFO_STRUCT_VERSION; rq.structSize = sizeof(rq);
    XrResult r = neg(&li, &rq);
    if (XR_FAILED(r) || !rq.getInstanceProcAddr) { rt.error = "runtime negotiation failed, XrResult " + std::to_string((int)r); return false; }
    rt.gipa = rq.getInstanceProcAddr; rt.ifaceVersion = rq.runtimeInterfaceVersion; rt.apiVersion = rq.runtimeApiVersion;
    return true;
}

// all OpenXR entry points we use, resolved through the runtime's xrGetInstanceProcAddr
struct XrFns {
#define XRFN(n) PFN_##n n = nullptr;
#define XR_FN_LIST(F) F(xrEnumerateInstanceExtensionProperties) F(xrCreateInstance) F(xrDestroyInstance) F(xrGetInstanceProperties) \
    F(xrGetSystem) F(xrGetSystemProperties) F(xrEnumerateViewConfigurations) F(xrEnumerateViewConfigurationViews) \
    F(xrEnumerateEnvironmentBlendModes) F(xrGetD3D12GraphicsRequirementsKHR) F(xrCreateSession) F(xrDestroySession) \
    F(xrBeginSession) F(xrEndSession) F(xrRequestExitSession) F(xrPollEvent) F(xrEnumerateSwapchainFormats) F(xrCreateSwapchain) \
    F(xrDestroySwapchain) F(xrEnumerateSwapchainImages) F(xrAcquireSwapchainImage) F(xrWaitSwapchainImage) F(xrReleaseSwapchainImage) \
    F(xrCreateReferenceSpace) F(xrDestroySpace) F(xrLocateSpace) F(xrLocateViews) F(xrWaitFrame) F(xrBeginFrame) F(xrEndFrame) \
    F(xrResultToString) F(xrEnumerateReferenceSpaces)
    XR_FN_LIST(XRFN)
#undef XRFN
    // global functions (instance = XR_NULL_HANDLE) first, the rest after xrCreateInstance
    bool LoadGlobal(PFN_xrGetInstanceProcAddr g) {
        return XR_SUCCEEDED(g(XR_NULL_HANDLE, "xrEnumerateInstanceExtensionProperties", (PFN_xrVoidFunction*)&xrEnumerateInstanceExtensionProperties)) &&
               XR_SUCCEEDED(g(XR_NULL_HANDLE, "xrCreateInstance", (PFN_xrVoidFunction*)&xrCreateInstance));
    }
    std::string LoadInstance(PFN_xrGetInstanceProcAddr g, XrInstance inst) {
        std::string missing;
#define XRGET(n) if (XR_FAILED(g(inst, #n, (PFN_xrVoidFunction*)&n)) || !n) missing += std::string(" ") + #n;
        XR_FN_LIST(XRGET)
#undef XRGET
        return missing;
    }
};
// Swapchain colour format choice. Our copy shader always outputs LINEAR light (it decodes the game's sRGB-encoded back
// buffer). sRGB formats come first: the RTV encodes linear->sRGB in hardware and the compositor decodes it (correct,
// 8 bits are enough after the encode). Float formats are linear too. Plain UNORM formats are last: the runtime treats
// them as linear, so they would band in the dark.
inline int64_t XrPickFormat(const int64_t* fmts, uint32_t n, const char** why) {
    static const struct { int64_t f; const char* why; } pref[] = {
        {DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, "R8G8B8A8_UNORM_SRGB (sRGB, preferred)"}, {DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, "B8G8R8A8_UNORM_SRGB (sRGB)"},
        {DXGI_FORMAT_R16G16B16A16_FLOAT, "R16G16B16A16_FLOAT (linear float)"}, {DXGI_FORMAT_R11G11B10_FLOAT, "R11G11B10_FLOAT (linear float)"},
        {DXGI_FORMAT_R10G10B10A2_UNORM, "R10G10B10A2_UNORM (linear UNORM, may band)"}, {DXGI_FORMAT_R8G8B8A8_UNORM, "R8G8B8A8_UNORM (linear UNORM, will band)"},
        {DXGI_FORMAT_B8G8R8A8_UNORM, "B8G8R8A8_UNORM (linear UNORM, will band)"}};
    for (auto& p : pref) for (uint32_t i = 0; i < n; ++i) if (fmts[i] == p.f) { if (why) *why = p.why; return p.f; }
    if (why) *why = "none of the supported formats offered";
    return 0;
}
inline std::string XrResStr(const XrFns& f, XrInstance inst, XrResult r) {
    char b[XR_MAX_RESULT_STRING_SIZE] = {};
    if (f.xrResultToString && inst != XR_NULL_HANDLE && XR_SUCCEEDED(f.xrResultToString(inst, r, b))) return std::string(b) + "(" + std::to_string((int)r) + ")";
    return "XrResult " + std::to_string((int)r);
}
