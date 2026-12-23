// fh2vr.cpp - FH2VR.exe, the launcher of the packaged mod: finds Azimuth, checks what can be checked, starts it with bin\FH2VR.dll
// loaded (in memory only: nothing is written into Azimuth's or the game's folder) and shows in one line what VR is doing.
// Test switches: --quiet (no message boxes and no window; the text goes to logs\launcher.log), --args "<text>" (arguments for the
// started program), --exe <path>, --no-running-check, --check (all checks, nothing is started).
#ifndef UNICODE
#define UNICODE
#endif
#define _UNICODE
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shobjidl.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include <string>
#include <vector>
#include "modstatus.h"

static std::wstring g_dir;        // folder of FH2VR.exe
static bool g_quietUi = false;
static HWND g_wnd = nullptr, g_text = nullptr;
static const wchar_t* const kTitle = L"FH2VR";

static bool Exists(const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }
static void LogLine(const std::wstring& s) {
    CreateDirectoryW((g_dir + L"\\logs").c_str(), nullptr);
    HANDLE f = CreateFileW((g_dir + L"\\logs\\launcher.log").c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    SYSTEMTIME t; GetLocalTime(&t); wchar_t h[40]; swprintf_s(h, L"%04u-%02u-%02u %02u:%02u:%02u  ", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    std::wstring l = h + s + L"\r\n"; for (size_t i = 0; i + 2 < l.size(); ++i) if (l[i] == L'\n' || l[i] == L'\r') l[i] = L' ';
    char u[4096]; int n = WideCharToMultiByte(CP_UTF8, 0, l.c_str(), (int)l.size(), u, sizeof(u), nullptr, nullptr); DWORD w = 0;
    if (n > 0) WriteFile(f, u, (DWORD)n, &w, nullptr);
    CloseHandle(f);
}
static int Say(const std::wstring& s, UINT flags) {   // --quiet: logged, "OK" / "Yes"
    LogLine(s);
    if (g_quietUi) return (flags & MB_YESNO) == MB_YESNO ? IDYES : IDOK;
    return MessageBoxW(g_wnd, s.c_str(), kTitle, flags | MB_SETFOREGROUND);
}
static int Stop(const std::wstring& s) { Say(s, MB_OK | MB_ICONWARNING); return 1; }

// ---------------------------------------------------------------- the Azimuth folder
static std::wstring LauncherIni() { return g_dir + L"\\launcher.ini"; }
static std::wstring FullPath(const std::wstring& p) { wchar_t b[1024]; DWORD n = GetFullPathNameW(p.c_str(), 1024, b, nullptr); return n && n < 1024 ? std::wstring(b, n) : p; }
static std::wstring InFolder(const std::wstring& d) {   // azimuth.exe in d or in its usual sub folder
    for (const wchar_t* s : {L"\\azimuth.exe", L"\\azimuth-windows\\azimuth.exe"}) if (Exists(d + s)) return FullPath(d + s);
    return L"";
}
static void Remember(const std::wstring& exe) {   // UTF-16 file, so that every folder name works
    std::wstring t = L"\xFEFF[launcher]\r\nazimuth=" + exe + L"\r\n";
    HANDLE f = CreateFileW(LauncherIni().c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD w = 0; WriteFile(f, t.data(), (DWORD)(t.size() * sizeof(wchar_t)), &w, nullptr); CloseHandle(f);
}
static std::wstring PickFolder() {
    std::wstring out; IFileOpenDialog* d = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&d)))) return out;
    DWORD o = 0; d->GetOptions(&o); d->SetOptions(o | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    d->SetTitle(L"Choose the folder that contains azimuth.exe");
    if (SUCCEEDED(d->Show(g_wnd))) {
        IShellItem* it = nullptr;
        if (SUCCEEDED(d->GetResult(&it)) && it) { PWSTR p = nullptr; if (SUCCEEDED(it->GetDisplayName(SIGDN_FILESYSPATH, &p)) && p) { out = p; CoTaskMemFree(p); } it->Release(); }
    }
    d->Release(); return out;
}
static std::wstring AskAzimuth() {
    for (;;) {
        std::wstring d = PickFolder(); if (d.empty()) return L"";
        std::wstring e = InFolder(d); if (!e.empty()) { Remember(e); return e; }
        if (Say(L"There is no azimuth.exe in that folder.\n\nPlease choose the folder you unpacked Azimuth into.", MB_OKCANCEL | MB_ICONINFORMATION) != IDOK) return L"";
    }
}
static std::wstring FindAzimuth() {
    wchar_t b[1024] = {}; GetPrivateProfileStringW(L"launcher", L"azimuth", L"", b, 1024, LauncherIni().c_str());
    if (b[0] && Exists(b)) return b;
    for (const std::wstring& d : {g_dir, g_dir + L"\\.."}) { std::wstring e = InFolder(d); if (!e.empty()) { Remember(e); return e; } }
    if (g_quietUi) return L"";
    if (Say(L"Welcome!\n\nFH2VR needs to know where Azimuth is. In the next window, please choose the folder that contains azimuth.exe.\n\nYou only have to do this once.", MB_OKCANCEL | MB_ICONINFORMATION) != IDOK) return L"";
    return AskAzimuth();
}

// ---------------------------------------------------------------- checks before the start (all read only)
static std::wstring FileVersion(const std::wstring& p) {
    DWORD h = 0, n = GetFileVersionInfoSizeW(p.c_str(), &h); if (!n) return L"";
    std::vector<BYTE> v(n); VS_FIXEDFILEINFO* i = nullptr; UINT l = 0;
    if (!GetFileVersionInfoW(p.c_str(), 0, n, v.data()) || !VerQueryValueW(v.data(), L"\\", (void**)&i, &l) || !i) return L"";
    wchar_t b[64]; swprintf_s(b, L"%u.%u.%u", HIWORD(i->dwFileVersionMS), LOWORD(i->dwFileVersionMS), HIWORD(i->dwFileVersionLS)); return b;
}
static bool Running(const wchar_t* name) {
    HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0); if (s == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W e = {sizeof(e)}; bool f = false;
    for (BOOL ok = Process32FirstW(s, &e); ok && !f; ok = Process32NextW(s, &e)) f = _wcsicmp(e.szExeFile, name) == 0;
    CloseHandle(s); return f;
}
static bool ReadHeader(const std::wstring& p, uint32_t& stamp, uint32_t& size) {
    HANDLE f = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    BYTE b[4096]; DWORD n = 0; BOOL ok = ReadFile(f, b, sizeof(b), &n, nullptr); CloseHandle(f);
    if (!ok || n < sizeof(b)) return false;
    auto* d = (IMAGE_DOS_HEADER*)b; if (d->e_magic != IMAGE_DOS_SIGNATURE || d->e_lfanew <= 0 || d->e_lfanew > (LONG)(sizeof(b) - sizeof(IMAGE_NT_HEADERS64))) return false;
    auto* nt = (IMAGE_NT_HEADERS64*)(b + d->e_lfanew); if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
    stamp = nt->FileHeader.TimeDateStamp; size = nt->OptionalHeader.SizeOfImage; return true;
}
enum Game { G_UNKNOWN, G_OK, G_OTHER };
static Game CheckGame(const std::wstring& azimuthDir) {   // the game folder Azimuth itself remembers; nothing known = the dll checks when the game runs
    std::wstring ini = azimuthDir + L"\\data\\azimuth.ini"; if (!Exists(ini)) return G_UNKNOWN;
    wchar_t d[1024] = {}; GetPrivateProfileStringW(L"title-1a96545b", L"folder", L"", d, 1024, ini.c_str());
    if (!d[0]) return G_UNKNOWN;
    for (const wchar_t* s : {L"\\Mount\\forza_durango_release_final.exe", L"\\forza_durango_release_final.exe"}) {
        uint32_t t = 0, z = 0; if (ReadHeader(std::wstring(d) + s, t, z)) return t == kGameTimeStamp && z == kGameImageSize ? G_OK : G_OTHER;
    }
    return G_UNKNOWN;
}
static bool RuntimePath(std::wstring& p) {
    wchar_t v[1024] = {}; DWORD n = sizeof(v);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Khronos\\OpenXR\\1", L"ActiveRuntime", RRF_RT_REG_SZ | RRF_SUBKEY_WOW6464KEY, nullptr, v, &n) != ERROR_SUCCESS || !v[0]) return false;
    p = v; return true;
}

// ---------------------------------------------------------------- start with the dll
static const wchar_t* const kBlocked = L"\n\nThe usual reason is an antivirus program. It can be suspicious of FH2VR because it loads a DLL into another program (that is how the mod works). See \"Antivirus\" in README.txt.";
static HANDLE StartWithDll(const std::wstring& exe, const std::wstring& dll, const std::wstring& args, DWORD& pid, ModStatus*& ms) {
    std::wstring cmd = L"\"" + exe + L"\"" + (args.empty() ? L"" : L" " + args), dir = exe.substr(0, exe.find_last_of(L'\\'));
    STARTUPINFOW si = {sizeof(si)}; PROCESS_INFORMATION pi = {};
    if (!CreateProcessW(exe.c_str(), &cmd[0], nullptr, nullptr, FALSE, CREATE_SUSPENDED, nullptr, dir.c_str(), &si, &pi)) {
        Stop(L"Azimuth could not be started (Windows error " + std::to_wstring(GetLastError()) + L")."); return nullptr;
    }
    pid = pi.dwProcessId;
    auto fail = [&](const std::wstring& w) -> HANDLE {   // ends only the process started above; it has not run yet
        TerminateProcess(pi.hProcess, 1); CloseHandle(pi.hThread); CloseHandle(pi.hProcess); Stop(w); return nullptr;
    };
    wchar_t n[64]; swprintf_s(n, L"Local\\FH2VR_status_%lu", pid);
    HANDLE map = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, 4096, n);
    ms = map ? (ModStatus*)MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, 4096) : nullptr;
    if (ms) { ms->state = MS_INIT; ms->why = 0; ms->magic = kModMagic; }
    swprintf_s(n, L"Local\\vrhook_init_%lu", pid);
    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, n);
    if (!ev) return fail(L"FH2VR could not prepare the start (Windows error " + std::to_wstring(GetLastError()) + L").");
    size_t bytes = (dll.size() + 1) * sizeof(wchar_t);
    void* r = VirtualAllocEx(pi.hProcess, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!r || !WriteProcessMemory(pi.hProcess, r, dll.c_str(), bytes, nullptr)) return fail(std::wstring(L"The VR part could not be loaded into Azimuth.") + kBlocked);
    HANDLE th = CreateRemoteThread(pi.hProcess, nullptr, 0, (LPTHREAD_START_ROUTINE)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW"), r, 0, nullptr);
    if (!th) return fail(std::wstring(L"The VR part could not be loaded into Azimuth.") + kBlocked);
    DWORD w = WaitForSingleObject(th, 30000), code = 0; GetExitCodeThread(th, &code); CloseHandle(th);
    if (w != WAIT_OBJECT_0 || !code) return fail(std::wstring(L"Azimuth did not accept the VR part (bin\\FH2VR.dll).") + kBlocked);
    VirtualFreeEx(pi.hProcess, r, 0, MEM_RELEASE);
    if (WaitForSingleObject(ev, 15000) != WAIT_OBJECT_0) return fail(std::wstring(L"The VR part did not report that it is ready, so Azimuth was not started.") + kBlocked);
    CloseHandle(ev);
    if (ResumeThread(pi.hThread) == (DWORD)-1) return fail(L"Azimuth could not be started (Windows error " + std::to_wstring(GetLastError()) + L").");
    CloseHandle(pi.hThread);
    return pi.hProcess;
}

// ---------------------------------------------------------------- the small window
static const wchar_t* StateText(uint32_t s, uint32_t why) {
    switch (s) {
    case MS_WAIT_GAME: return L"Azimuth is open. Start Forza Horizon 2 in it.";
    case MS_WRONG_BUILD: return L"This is not the supported version of the game. FH2VR only works with Forza Horizon 2 build 1.0.0.64 (Xbox One). The game runs normally, without VR.";
    case MS_REFUSED: return L"The game does not look the way FH2VR expects, so VR stays off. The game runs normally. (Another mod or a different game version?)";
    case MS_WAIT_DRIVE: return L"The game is running. VR starts by itself as soon as you are in the car.";
    case MS_WAIT_HEADSET:
        if (why == MW_NO_RUNTIME) return L"VR cannot start: Meta Quest Link is not installed or not set as the OpenXR runtime (Meta Quest Link app > Settings > General).";
        if (why == MW_NO_HEADSET) return L"Waiting for the headset. Connect the Quest, start Quest Link in the headset and put it on.";
        if (why == MW_GPU) return L"VR cannot start: the headset and the game use different graphics cards. Let Azimuth run on the graphics card that Meta Quest Link uses.";
        return L"Waiting for the headset. Put it on; if nothing happens, check that Quest Link is running in it.";
    case MS_RUN_3D: return L"VR is running.";
    case MS_RUN_FLAT: return L"VR is running (flat screen: menu, loading, or chosen with Y + B).";
    case MS_OFF: return L"VR is switched off. Press F8 in the game to switch it on.";
    }
    return L"Starting...";
}
static HANDLE g_proc = nullptr; static ModStatus* g_ms = nullptr; static uint32_t g_last = ~0u; static HFONT g_font = nullptr, g_big = nullptr;
enum { ID_SET = 100, ID_READ, ID_FOLDER, ID_LOG };
static void Refresh() {
    if (WaitForSingleObject(g_proc, 0) == WAIT_OBJECT_0) { LogLine(L"Azimuth was closed"); if (g_wnd) DestroyWindow(g_wnd); return; }
    uint32_t s = g_ms ? g_ms->state : MS_INIT, y = g_ms ? g_ms->why : 0, k = s * 16 + y;
    if (k == g_last) return;
    g_last = k; LogLine(StateText(s, y));
    if (!g_wnd) return;
    SetWindowTextW(g_text, StateText(s, y));
    if (s == MS_WRONG_BUILD || s == MS_REFUSED || (s == MS_WAIT_HEADSET && (y == MW_NO_RUNTIME || y == MW_GPU))) { FLASHWINFO f = {sizeof(f), g_wnd, FLASHW_ALL | FLASHW_TIMERNOFG, 6, 0}; FlashWindowEx(&f); }
}
static void Open(const wchar_t* rel) { ShellExecuteW(g_wnd, L"open", (g_dir + rel).c_str(), nullptr, nullptr, SW_SHOWNORMAL); }
static LRESULT CALLBACK Proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_TIMER: Refresh(); return 0;
    case WM_COMMAND:
        if (LOWORD(w) == ID_SET) ShellExecuteW(h, L"open", L"notepad.exe", (L"\"" + g_dir + L"\\settings.ini\"").c_str(), nullptr, SW_SHOWNORMAL);
        else if (LOWORD(w) == ID_READ) Open(L"\\README.txt");
        else if (LOWORD(w) == ID_LOG) Open(L"\\logs");
        else if (LOWORD(w) == ID_FOLDER) { if (!AskAzimuth().empty()) Say(L"Saved. The new folder is used the next time you start FH2VR.", MB_OK | MB_ICONINFORMATION); }
        return 0;
    case WM_CTLCOLORSTATIC: SetBkMode((HDC)w, TRANSPARENT); return (LRESULT)GetSysColorBrush(COLOR_WINDOW);
    case WM_DESTROY: g_wnd = nullptr; PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}
static void MakeWindow(HINSTANCE inst) {
    const int dpi = (int)GetDpiForSystem(); auto S = [dpi](int v) { return MulDiv(v, dpi, 96); };
    WNDCLASSW c = {}; c.lpfnWndProc = Proc; c.hInstance = inst; c.lpszClassName = L"FH2VR"; c.hCursor = LoadCursorW(nullptr, IDC_ARROW); c.hbrBackground = GetSysColorBrush(COLOR_WINDOW);
    c.hIcon = LoadIconW(nullptr, IDI_APPLICATION); RegisterClassW(&c);
    RECT r = {0, 0, S(580), S(316)}; const DWORD st = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX; AdjustWindowRect(&r, st, FALSE);
    g_wnd = CreateWindowW(L"FH2VR", L"FH2VR - Forza Horizon 2 in VR", st, CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, nullptr, nullptr, inst, nullptr);
    g_font = CreateFontW(-S(14), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI"); g_big = CreateFontW(-S(17), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    auto mk = [&](const wchar_t* cls, const wchar_t* t, DWORD s, int x, int y, int w, int h, int id, HFONT f) { HWND e = CreateWindowW(cls, t, WS_CHILD | WS_VISIBLE | s, S(x), S(y), S(w), S(h), g_wnd, (HMENU)(INT_PTR)id, inst, nullptr); SendMessageW(e, WM_SETFONT, (WPARAM)f, TRUE); return e; };
    g_text = mk(L"STATIC", L"Starting...", SS_NOPREFIX, 18, 14, 544, 72, 0, g_big);
    const wchar_t* rows[4][3] = {{L"In the game", L"Keyboard", L"Quest controllers (hold)"}, {L"Recentre the view", L"F7", L"both stick clicks, 1 second"},
        {L"VR on / off", L"F8", L"Y + B, 1.5 seconds: 3D / flat screen"}, {L"Calibrate the wheel", L"F9", L"grip at 9 and 3 o'clock, then X + A, 1.5 seconds"}};
    const int cx[3] = {18, 160, 240}, cw[3] = {138, 76, 322};
    for (int i = 0; i < 4; ++i) for (int j = 0; j < 3; ++j) mk(L"STATIC", rows[i][j], SS_NOPREFIX, cx[j], 98 + 22 * i, cw[j], 21, 0, g_font);
    mk(L"STATIC", L"Keep the game window in front, otherwise it ignores all controllers.\nThis window closes by itself when you close Azimuth.", SS_NOPREFIX, 18, 200, 544, 48, 0, g_font);
    int x = 18; struct { const wchar_t* t; int id, w; } b[] = {{L"Settings", ID_SET, 86}, {L"Read me", ID_READ, 86}, {L"Logs", ID_LOG, 70}, {L"Other Azimuth folder...", ID_FOLDER, 186}};
    for (auto& e : b) { mk(L"BUTTON", e.t, WS_TABSTOP, x, 268, e.w, 30, e.id, g_font); x += e.w + 12; }
    SetTimer(g_wnd, 1, 500, nullptr);
    ShowWindow(g_wnd, SW_SHOWNORMAL); UpdateWindow(g_wnd);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR, int) {
    wchar_t self[1024]; GetModuleFileNameW(nullptr, self, 1024); g_dir = self; g_dir.resize(g_dir.find_last_of(L'\\'));
    std::wstring exe, args; bool runCheck = true, checkOnly = false; int argc = 0; LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; argv && i < argc; ++i) {
        std::wstring a = argv[i];
        if (a == L"--quiet") g_quietUi = true; else if (a == L"--no-running-check") runCheck = false; else if (a == L"--check") checkOnly = true;
        else if (a == L"--args" && i + 1 < argc) args = argv[++i]; else if (a == L"--exe" && i + 1 < argc) exe = argv[++i];
    }
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return 1;
    DeleteFileW((g_dir + L"\\logs\\launcher.log").c_str());   // only the last start
    const std::wstring dll = g_dir + L"\\bin\\FH2VR.dll";
    if (!Exists(dll)) return Stop(L"A part of FH2VR is missing: bin\\FH2VR.dll.\n\nPlease unpack the whole zip file into a folder first (do not start FH2VR from inside the zip). If you did that, your antivirus program may have removed the file; see \"Antivirus\" in README.txt.");
    { std::wstring t = g_dir + L"\\write-test.tmp"; HANDLE f = CreateFileW(t.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE, nullptr);
      if (f == INVALID_HANDLE_VALUE) return Stop(L"FH2VR cannot save its settings in this folder. Please move the FH2VR folder somewhere else, for example into Documents or onto another drive (not into Program Files)."); CloseHandle(f); }
    if (runCheck && Running(L"azimuth.exe")) return Stop(L"Azimuth is already running.\n\nPlease close it, then start FH2VR again. VR only works when FH2VR starts Azimuth.");
    if (exe.empty()) exe = FindAzimuth();
    if (exe.empty()) { LogLine(L"no Azimuth folder"); return 1; }
    if (!Exists(exe)) return Stop(L"azimuth.exe was not found.");
    std::wstring rt;
    if (!RuntimePath(rt)) return Stop(L"No VR software was found on this PC.\n\nPlease install the free \"Meta Quest Link\" app from meta.com, connect your Quest once, then start FH2VR again.");
    for (wchar_t& ch : rt) ch = (wchar_t)towlower(ch);
    if (rt.find(L"oculus") == std::wstring::npos && Say(L"Another VR program (not Meta Quest Link) is set as the VR system of this PC. FH2VR was only tested with Meta Quest Link.\n\nTo change it: Meta Quest Link app > Settings > General > OpenXR Runtime > Set as active.\n\nStart anyway?", MB_YESNO | MB_ICONQUESTION) != IDYES) return 1;
    std::wstring ver = FileVersion(exe);
    if (ver != L"1.0.4" && Say(L"FH2VR was made for Azimuth 1.0.4. Yours is " + (ver.empty() ? std::wstring(L"an unknown version") : L"version " + ver) + L".\n\nIt may still work. Start anyway?", MB_YESNO | MB_ICONQUESTION) != IDYES) return 1;
    const Game game = CheckGame(exe.substr(0, exe.find_last_of(L'\\')));
    if (game == G_OTHER)
        return Stop(L"The game that Azimuth is set up with is not the version FH2VR was made for.\n\nFH2VR only works with Forza Horizon 2 for Xbox One, build 1.0.0.64.");
    if (checkOnly) { LogLine(L"checks passed: Azimuth " + ver + (game == G_OK ? L", supported game found" : L", game not known yet")); return 0; }
    DWORD pid = 0; g_proc = StartWithDll(exe, dll, args, pid, g_ms);
    if (!g_proc) return 1;
    LogLine(L"Azimuth " + ver + L" started with FH2VR");
    AllowSetForegroundWindow(pid);
    if (g_quietUi) { while (WaitForSingleObject(g_proc, 200) == WAIT_TIMEOUT) Refresh(); LogLine(L"Azimuth was closed"); return 0; }
    MakeWindow(inst);
    MSG m; while (GetMessageW(&m, nullptr, 0, 0) > 0) if (!g_wnd || !IsDialogMessageW(g_wnd, &m)) { TranslateMessage(&m); DispatchMessageW(&m); }
    return 0;
}
