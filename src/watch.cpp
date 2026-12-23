// watch.cpp - F8: hardware write watchpoints on the camera object's position and fov fields (about 3 s).
// Debug registers DR0..DR2 are set on every thread of the process (except the arming thread) with
// SuspendThread/SetThreadContext. A vectored exception handler records each writer (thread, RIP after the write,
// value, a short stack). Each thread's original debug registers are restored when the window ends.
// Output: logs\writers-<timestamp>.txt
#include "capture.h"
#include <tlhelp32.h>
#include <algorithm>

extern std::wstring g_logsDir;
bool CamGetObject(uintptr_t* posAddr, uintptr_t* posDAddr, uintptr_t* fovAddr);

static bool SafeReadW(void* dst, const void* src, size_t n) {
    __try { memcpy(dst, src, n); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// ---- state shared with the vectored handler (fixed arrays only: no allocation or locking inside the handler)
struct Writer {
    volatile LONG used; DWORD tid; uintptr_t rip; int slot; volatile LONG hits;
    double firstVal, lastVal; uintptr_t stack[12]; bool heur[12]; int nstack; uint8_t before[16]; bool haveBefore;
};
static const int kMaxWriters = 64;
static Writer g_writers[kMaxWriters];
static volatile LONG g_armed = 0, g_totalHits = 0, g_droppedHits = 0, g_foreignSingleStep = 0;
static uintptr_t g_watch[4] = {};
static int g_watchKind[4] = {};   // 0 float, 1 double
static PVOID g_veh = nullptr;
static const LONG kMaxTotalHits = 20000;

static void CaptureStack(CONTEXT* c, uintptr_t* out, bool* heur, int* n) {
    *n = 0;
    CONTEXT ctx = *c;
    for (int i = 0; i < 12; ++i) {
        DWORD64 imageBase = 0;
        PRUNTIME_FUNCTION fe = RtlLookupFunctionEntry(ctx.Rip, &imageBase, nullptr);
        if (!fe) {   // no unwind data (e.g. code outside registered images): fall back to [rsp] as a guess for one frame
            uintptr_t ret = 0;
            if (i == 0 && SafeReadW(&ret, (void*)ctx.Rsp, 8)) { heur[*n] = true; out[(*n)++] = ret; }
            return;
        }
        PVOID handlerData; DWORD64 establisher;
        __try { RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, ctx.Rip, fe, &ctx, &handlerData, &establisher, nullptr); }
        __except (EXCEPTION_EXECUTE_HANDLER) { return; }
        if (!ctx.Rip) return;
        heur[*n] = false; out[(*n)++] = (uintptr_t)ctx.Rip;
    }
}

static DWORD64 Dr7For(int slot, int lenBytes);
static LONG CALLBACK WatchHandler(EXCEPTION_POINTERS* ep) {
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP) return EXCEPTION_CONTINUE_SEARCH;
    CONTEXT* c = ep->ContextRecord;
    DWORD64 dr6 = c->Dr6;
    int slot = -1;
    for (int i = 0; i < 4; ++i) if ((dr6 & (1ull << i)) && g_watch[i] && (&c->Dr0)[i] == g_watch[i]) { slot = i; break; }
    if (slot < 0) { InterlockedIncrement(&g_foreignSingleStep); return EXCEPTION_CONTINUE_SEARCH; }   // not ours (e.g. a debugger's TF step)
    c->Dr6 = 0;
    if (!g_armed) {   // late hit after the window (thread whose registers could not be restored): disable and continue, never crash
        c->Dr7 &= ~(Dr7For(slot, 8) | (3ull << (18 + slot * 4)));
        c->ContextFlags |= CONTEXT_DEBUG_REGISTERS;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (InterlockedIncrement(&g_totalHits) > kMaxTotalHits) { InterlockedIncrement(&g_droppedHits); return EXCEPTION_CONTINUE_EXECUTION; }
    DWORD tid = GetCurrentThreadId();
    uintptr_t rip = (uintptr_t)c->Rip;   // data breakpoints trap AFTER the writing instruction
    double val = 0;
    if (g_watchKind[slot] == 1) { double d; if (SafeReadW(&d, (void*)g_watch[slot], 8)) val = d; }
    else { float f; if (SafeReadW(&f, (void*)g_watch[slot], 4)) val = f; }
    for (int i = 0; i < kMaxWriters; ++i) {
        Writer& w = g_writers[i];
        if (w.used == 2 && w.tid == tid && w.rip == rip && w.slot == slot) { InterlockedIncrement(&w.hits); w.lastVal = val; return EXCEPTION_CONTINUE_EXECUTION; }
        if (w.used == 0 && InterlockedCompareExchange(&w.used, 1, 0) == 0) {
            w.tid = tid; w.rip = rip; w.slot = slot; w.hits = 1; w.firstVal = w.lastVal = val;
            w.haveBefore = SafeReadW(w.before, (void*)(rip - 16), 16);
            CaptureStack(c, w.stack, w.heur, &w.nstack);
            InterlockedExchange(&w.used, 2);
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    InterlockedIncrement(&g_droppedHits);
    return EXCEPTION_CONTINUE_EXECUTION;
}

struct ThreadDr { DWORD tid; DWORD64 dr[4]; DWORD64 dr7; bool set; DWORD err; };

static DWORD64 Dr7For(int slot, int lenBytes) {
    DWORD64 len = lenBytes == 8 ? 2 : lenBytes == 4 ? 3 : lenBytes == 2 ? 1 : 0;   // LEN encoding: 00=1, 01=2, 11=4, 10=8
    DWORD64 rw = 1;   // break on data writes
    return (1ull << (slot * 2)) | (rw << (16 + slot * 4)) | (len << (18 + slot * 4));
}

static bool SetThreadDr(ThreadDr& t, const uintptr_t addr[4], const int len[4], bool arm) {
    HANDLE h = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE, t.tid);
    if (!h) { t.err = GetLastError(); return false; }
    bool ok = false;
    if (SuspendThread(h) != (DWORD)-1) {
        CONTEXT c = {}; c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
        if (GetThreadContext(h, &c)) {
            if (arm) {
                t.dr[0] = c.Dr0; t.dr[1] = c.Dr1; t.dr[2] = c.Dr2; t.dr[3] = c.Dr3; t.dr7 = c.Dr7;
                if (c.Dr7 & 0xff) { t.err = 0xD7; }   // somebody else already uses DR0-DR3: leave this thread alone
                else {
                    DWORD64 dr7 = c.Dr7;
                    for (int i = 0; i < 4; ++i) if (addr[i]) { (&c.Dr0)[i] = addr[i]; dr7 |= Dr7For(i, len[i]); }
                    c.Dr7 = dr7; c.Dr6 = 0;
                    ok = SetThreadContext(h, &c) != 0;
                    if (!ok) t.err = GetLastError();
                }
            } else {
                c.Dr0 = t.dr[0]; c.Dr1 = t.dr[1]; c.Dr2 = t.dr[2]; c.Dr3 = t.dr[3]; c.Dr7 = t.dr7; c.Dr6 = 0;
                ok = SetThreadContext(h, &c) != 0;
                if (!ok) t.err = GetLastError();
            }
        } else t.err = GetLastError();
        ResumeThread(h);
    } else t.err = GetLastError();
    CloseHandle(h);
    return ok;
}

static std::string Where(uintptr_t a) {
    MEMORY_BASIC_INFORMATION mi = {};
    if (!VirtualQuery((void*)a, &mi, sizeof(mi))) return Fmt("%p (unmapped?)", (void*)a);
    if (mi.Type == MEM_IMAGE) return Fmt("%p = %s", (void*)a, ModuleOf((void*)a).c_str());
    return Fmt("%p = %s allocation %p +0x%llx (protect 0x%lx)", (void*)a, mi.Type == MEM_PRIVATE ? "PRIVATE" : mi.Type == MEM_MAPPED ? "MAPPED" : "?",
               mi.AllocationBase, (unsigned long long)(a - (uintptr_t)mi.AllocationBase), mi.Protect);
}

static volatile LONG g_watchBusy = 0;
static DWORD WINAPI WatchThread(void*) {
    Guard([] {
        uintptr_t pos = 0, posD = 0, fov = 0;
        if (!CamGetObject(&pos, &posD, &fov)) { Logf("F8: no camera object yet - press F10 first (with the car stopped)"); return; }
        uintptr_t addr[4] = {pos & ~(uintptr_t)3, posD & ~(uintptr_t)7, fov & ~(uintptr_t)3, 0};
        int len[4] = {4, 8, 4, 0};
        g_watch[0] = addr[0]; g_watch[1] = addr[1]; g_watch[2] = addr[2]; g_watch[3] = 0;
        g_watchKind[0] = 0; g_watchKind[1] = 1; g_watchKind[2] = 0;
        memset((void*)g_writers, 0, sizeof(g_writers));
        g_totalHits = g_droppedHits = g_foreignSingleStep = 0;
        if (!g_veh) g_veh = AddVectoredExceptionHandler(1, WatchHandler);   // stays installed for the life of the process (late hits are absorbed)
        if (!g_veh) { Logf("F8: AddVectoredExceptionHandler failed"); return; }
        std::vector<ThreadDr> threads;
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snap != INVALID_HANDLE_VALUE) {
            THREADENTRY32 te; te.dwSize = sizeof(te);
            for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te))
                if (te.th32OwnerProcessID == GetCurrentProcessId() && te.th32ThreadID != GetCurrentThreadId()) threads.push_back({te.th32ThreadID, {}, 0, false, 0});
            CloseHandle(snap);
        }
        g_armed = 1;
        int armedN = 0;
        for (auto& t : threads) { t.set = SetThreadDr(t, addr, len, true); armedN += t.set; }
        Logf("F8: write watchpoints armed on %d of %zu threads: pos(float x) %p, pos(double x) %p, fov %p; watching for 3 s",
             armedN, threads.size(), (void*)addr[0], (void*)addr[1], (void*)addr[2]);
        double t0 = NowSec();
        Sleep(3000);
        int restored = 0;
        for (auto& t : threads) if (t.set) { if (SetThreadDr(t, addr, len, false)) restored++; }
        Sleep(50);   // let in-flight exceptions finish before the handler stops recording
        g_armed = 0;
        double dur = NowSec() - t0;
        // report
        SYSTEMTIME st; GetLocalTime(&st);
        wchar_t name[96]; swprintf_s(name, L"\\writers-%04u%02u%02u-%02u%02u%02u.txt", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        const char* slotName[3] = {"position (float x)", "position (double x)", "fov_deg"};
        std::string r = Fmt("# vrhook F8 writer discovery (%.2f s window)\nwatched: [0] %s %s\n         [1] %s %s\n         [2] %s %s\n",
                            dur, slotName[0], Where(addr[0]).c_str(), slotName[1], addr[1] ? Where(addr[1]).c_str() : "(none)", slotName[2], addr[2] ? Where(addr[2]).c_str() : "(none)");
        r += Fmt("threads: %zu found, %d armed, %d restored afterwards. total hits %ld (dropped %ld), foreign single-step exceptions passed on %ld\n",
                 threads.size(), armedN, restored, g_totalHits, g_droppedHits, g_foreignSingleStep);
        for (auto& t : threads) if (!t.set)
            r += Fmt("  thread %lu NOT armed: %s\n", t.tid, t.err == 0xD7 ? "debug registers already in use by someone else" : Fmt("error %lu", t.err).c_str());
        r += "Threads created after arming are not watched. Data breakpoints trap after the write: RIP below is the instruction AFTER the writing one;\n"
             "the 16 bytes before it are listed so the writing instruction can be disassembled later. Stack frames come from x64 unwind data;\n"
             "a frame marked (heuristic) is just the qword at RSP because the code has no registered unwind data.\n\n";
        std::vector<Writer*> ws;
        for (auto& w : g_writers) if (w.used == 2) ws.push_back(&w);
        std::sort(ws.begin(), ws.end(), [](Writer* a, Writer* b) { return a->hits > b->hits; });
        for (int sl = 0; sl < 3; ++sl) {
            r += Fmt("## writers of %s\n", slotName[sl]);
            int n = 0;
            for (auto* w : ws) if (w->slot == sl) {
                ++n;
                r += Fmt("  thread %lu  RIP after write %s  hits %ld (%.1f per second)  first value %.6g  last value %.6g\n",
                         w->tid, Where(w->rip).c_str(), w->hits, w->hits / std::max(0.001, dur), w->firstVal, w->lastVal);
                if (w->haveBefore) { std::string hx; for (int i = 0; i < 16; ++i) hx += Fmt("%02x ", w->before[i]); r += "    bytes before RIP: " + hx + "\n"; }
                for (int i = 0; i < w->nstack; ++i)
                    r += Fmt("    frame %d: %s%s\n", i + 1, Where(w->stack[i]).c_str(), w->heur[i] ? " (heuristic)" : "");
            }
            if (!n) r += "  no writes observed in the window\n";
        }
        std::wstring path = g_logsDir + name;
        HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) { DWORD wr; WriteFile(h, r.data(), (DWORD)r.size(), &wr, nullptr); CloseHandle(h); }
        Logf("F8: writers written: %ls (%zu distinct writers, %ld hits, debug registers restored on %d of %d armed threads)", path.c_str(), ws.size(), g_totalHits, restored, armedN);
    });
    InterlockedExchange(&g_watchBusy, 0);
    return 0;
}

void CamTriggerWatch(const char* why) {
    if (g_light) { Logf("F8 (%s) ignored: light mode", why); return; }
    if (InterlockedCompareExchange(&g_watchBusy, 1, 0) != 0) { Logf("F8 (%s) ignored: already watching", why); return; }
    Logf("F8 armed by %s", why);
    HANDLE t = CreateThread(nullptr, 0, WatchThread, nullptr, 0, nullptr);
    if (t) CloseHandle(t); else InterlockedExchange(&g_watchBusy, 0);
}

// ================================================================ Phase 7: F8b - write watchpoints on the ORIENTATION fields
// Two windows of 1.5 s, 4 debug registers each (DR0..DR3). Window 1: object forward row (base+0x100), view matrix
// element [0] (base+0x20) and its translation x (base+0x50), forward copy (base+0x1F0). Window 2: position copy
// (base+0x250) and up to 3 orientation copies OUTSIDE the object found by the last F10 scan.
// Each writer is described by gamecode.cpp (function, copy or arithmetic, source); writers of the view matrix are kept
// as candidates for F2. Output: logs\writers-orient-<ts>.txt
std::string GameDescribeWriter(uintptr_t rip, bool viewSlot, double hitsPerSec);
void GameClearViewCandidates();
bool CamGetExtOrient(std::vector<uintptr_t>& out);
static DWORD WINAPI WatchOrientThread(void*) {
    Guard([] {
        uintptr_t anchor = 0;
        if (!CamGetAnchor(&anchor)) { Logf("F8b: no camera object yet - press F10 first (with the car stopped)"); return; }
        uintptr_t base = anchor - 0x110;
        std::vector<uintptr_t> ext; CamGetExtOrient(ext);
        struct W { uintptr_t a[4]; const char* n[4]; };
        W win[2] = {{{base + 0x100, base + 0x20, base + 0x50, base + 0x1F0}, {"object forward row x (base+0x100)", "object view matrix [0] (base+0x20)", "object view translation x (base+0x50)", "object forward copy x (base+0x1F0)"}},
                    {{base + 0x250, 0, 0, 0}, {"object position copy x (base+0x250)", "external orientation copy 1", "external orientation copy 2", "external orientation copy 3"}}};
        for (size_t i = 0; i < ext.size() && i < 3; ++i) win[1].a[1 + i] = ext[i] & ~(uintptr_t)3;
        GameClearViewCandidates();
        if (!g_veh) g_veh = AddVectoredExceptionHandler(1, WatchHandler);
        if (!g_veh) { Logf("F8b: AddVectoredExceptionHandler failed"); return; }
        std::string r = Fmt("# vrhook F8b orientation writer discovery: camera object base %p (anchor %p)\n", (void*)base, (void*)anchor);
        r += "Data breakpoints trap after the write; RIP is the instruction after the writing one. 'arithmetic' = the function computes\n"
             "the value (mul/add/shuffle/sqrt/div), 'plain copy' = loads and stores only. Writers of the view matrix are F2 candidates.\n\n";
        int totalHits = 0;
        for (int wi = 0; wi < 2; ++wi) {
            W& w = win[wi];
            uintptr_t addr[4]; int len[4];
            for (int i = 0; i < 4; ++i) { addr[i] = w.a[i]; len[i] = w.a[i] ? 4 : 0; g_watch[i] = addr[i]; g_watchKind[i] = 0; }
            memset((void*)g_writers, 0, sizeof(g_writers));
            g_totalHits = g_droppedHits = g_foreignSingleStep = 0;
            std::vector<ThreadDr> threads;
            HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
            if (snap != INVALID_HANDLE_VALUE) {
                THREADENTRY32 te; te.dwSize = sizeof(te);
                for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te))
                    if (te.th32OwnerProcessID == GetCurrentProcessId() && te.th32ThreadID != GetCurrentThreadId()) threads.push_back({te.th32ThreadID, {}, 0, false, 0});
                CloseHandle(snap);
            }
            g_armed = 1;
            int armedN = 0;
            for (auto& t : threads) { t.set = SetThreadDr(t, addr, len, true); armedN += t.set; }
            Logf("F8b window %d: watchpoints armed on %d of %zu threads for 1.5 s", wi + 1, armedN, threads.size());
            double t0 = NowSec();
            Sleep(1500);
            int restored = 0;
            for (auto& t : threads) if (t.set) { if (SetThreadDr(t, addr, len, false)) restored++; }
            Sleep(50);
            g_armed = 0;
            double dur = NowSec() - t0;
            r += Fmt("## window %d (%.2f s): %d threads armed, %d restored, %ld hits (dropped %ld)\n", wi + 1, dur, armedN, restored, g_totalHits, g_droppedHits);
            totalHits += g_totalHits;
            std::vector<Writer*> ws;
            for (auto& x : g_writers) if (x.used == 2) ws.push_back(&x);
            std::sort(ws.begin(), ws.end(), [](Writer* a, Writer* b) { return a->hits > b->hits; });
            for (int sl = 0; sl < 4; ++sl) {
                if (!w.a[sl]) { r += Fmt("### %s: not watched (none found)\n", w.n[sl]); continue; }
                r += Fmt("### %s = %s\n", w.n[sl], Where(w.a[sl]).c_str());
                int n = 0;
                for (auto* x : ws) if (x->slot == sl) {
                    ++n;
                    double rate = x->hits / std::max(0.001, dur);
                    r += Fmt("  thread %lu  RIP after write %s  hits %ld (%.1f/s)  last value %.6g\n", x->tid, Where(x->rip).c_str(), x->hits, rate, x->lastVal);
                    if (x->haveBefore) { std::string hx; for (int i = 0; i < 16; ++i) hx += Fmt("%02x ", x->before[i]); r += "    bytes before RIP: " + hx + "\n"; }
                    r += GameDescribeWriter(x->rip, wi == 0 && (sl == 1 || sl == 2), rate);
                }
                if (!n) r += "  no writes observed in the window\n";
            }
            r += "\n";
        }
        SYSTEMTIME st; GetLocalTime(&st);
        wchar_t name[96]; swprintf_s(name, L"\\writers-orient-%04u%02u%02u-%02u%02u%02u.txt", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        std::wstring path = g_logsDir + name;
        HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) { DWORD wr; WriteFile(h, r.data(), (DWORD)r.size(), &wr, nullptr); CloseHandle(h); }
        Logf("F8b: orientation writers written: %ls (%d hits in 2 windows)", path.c_str(), totalHits);
    });
    InterlockedExchange(&g_watchBusy, 0);
    return 0;
}
void CamTriggerWatchOrient(const char* why) {
    if (g_light) { Logf("F8b (%s) ignored: light mode", why); return; }
    if (InterlockedCompareExchange(&g_watchBusy, 1, 0) != 0) { Logf("F8b (%s) ignored: a watch is already running", why); return; }
    GameImageLog("F8b");
    Logf("F8b armed by %s (read only: 2 x 1.5 s of write watchpoints on orientation fields)", why);
    HANDLE t = CreateThread(nullptr, 0, WatchOrientThread, nullptr, 0, nullptr);
    if (t) CloseHandle(t); else InterlockedExchange(&g_watchBusy, 0);
}