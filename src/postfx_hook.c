// postfx_hook.c - plugs the post-processing chain (postfx_core.c) into Condor 3.
//
// How a Condor frame is organised (found with REA/Ghidra, addresses are IDA/Ghidra addresses, base 0x400000):
//
//   0x6D6BB4  frame function           for every window: bind its buffers (0x77DB00), scene (0x73B59C),
//                                      HUD (0x6E7404), Present (0x77DA20)
//   0x73B59C  scene                    land, sky, airports, shadows, trees, clouds, glider, sun, flares
//   0x6E7404  HUD                      <- we run just before this: the scene is complete, the HUD is not
//                                         drawn yet, so text and instruments are never post-processed
//
//   D3D11 objects are plain globals:   0x7DA0EC ID3D11Device*   0x7DA0F4 ID3D11DeviceContext*
//   swap chain manager:                *(*(0x793998)) -> +8 current index, +0xC array of items
//   item (one per swap chain):         +0x14 IDXGISwapChain  +0x18 RTV  +0x1C depth texture (R24G8_TYPELESS,
//                                      DSV + SRV bind)  +0x20 backbuffer texture (multisampled when MSAA is
//                                      on)  +0x24 DSV  +0x28 depth SRV (multisampled)
//   camera manager:                    *(0x7D96F8); D3DX projection matrix at +0x188 (view at +0x108)
//
// Hotkeys (while the game window has focus):  F8 reload postfx.hlsl   F9 post-processing on/off
//                                              F10 write postfx\capture.bin (frame for offline tuning)
#define COBJMACROS
#include "install_patch.h"
#include "dobby.h"
#include "debug_log.h"
#include "postfx_core.h"
#include "chpe_hook.h"
#include "perf_overlay.h"

#include <d3d11.h>
#include <dxgi1_4.h>
#define PSAPI_VERSION 2                 // K32GetProcessMemoryInfo from kernel32 (no psapi.lib)
#include <psapi.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>

#define ADDR_HUD_DRAW     0x006E7404
#define ADDR_DEVICE_VAR   0x007DA0EC
#define ADDR_CONTEXT_VAR  0x007DA0F4
#define ADDR_SWAPMGR_PTR  0x00793998
#define ADDR_CAMMGR_VAR   0x007D96F8

#define MGR_OFF_INDEX     0x08
#define MGR_OFF_ITEMS     0x0C
#define ITEM_OFF_COLOR    0x20
#define ITEM_OFF_DEPTH    0x1C
#define ITEM_OFF_RTV      0x18
#define CAM_OFF_PROJ      0x188

static PfxCore* g_core = NULL;
static char     g_shot[MAX_PATH];     // pending 'shot' request (capture path), consumed by the frame hook
static int      g_enabled = 1;
static int      g_dead = 0;           // gave up (fatal problem)
static int      g_fails = 0;
static char     g_dir[MAX_PATH];      // <exedir>\postfx
static unsigned g_frames = 0, g_hudTicks = 0;
static volatile DWORD g_renderTid;    // the game's render / main thread (set by the HUD hook)
static FILE*    g_logf = NULL;

// ---- world depth capture -------------------------------------------------------------------------------
// The engine clears the depth buffer between the world and the cockpit, so at the HUD hook only the cockpit is
// left. We patch ID3D11DeviceContext::ClearDepthStencilView (vtable slot 53) and copy the depth buffer just before
// every clear of the main depth texture; the last copy of a frame is the world (see PfxCore_Run: max(depth, world)).
#define VT_CLEAR_DSV 53
typedef void (STDMETHODCALLTYPE *ClearDsvFn)(ID3D11DeviceContext*, ID3D11DepthStencilView*, UINT, FLOAT, UINT8);
static ClearDsvFn g_origClear = NULL;
static ID3D11Texture2D* g_mainDepth = NULL;   // watched (set by the HUD hook, not owned)
static ID3D11Texture2D* g_worldCopy = NULL;   // owned
static unsigned g_clearsThisFrame = 0, g_copiesThisFrame = 0, g_worldValid = 0;
static int g_clearLogN = 0;
static unsigned g_clearCalls = 0;          // every call that reaches ClearDsvHook (diagnostics)
static void* g_clearTarget = NULL;         // function address that was in vtable slot 53 when we hooked

// Windows on ARM (CHPE inline hook, chpe_hook.c): while non-zero, calls to ClearDepthStencilView run the original
// instead of ClearDsvHook. ClearDsvHook sets it around its own work, so its call of the original through the function's
// own address does not come back into the hook. Unused (but harmless) with the other hook methods.
static volatile long g_clearPass = 0;

static int DeviceCheck(ID3D11Device* dev);
static void ClearDsvHookBody(ID3D11DeviceContext* self, ID3D11DepthStencilView* dsv, UINT flags, FLOAT d, UINT8 st) {
    g_clearCalls++;
    if (dsv && g_mainDepth && g_enabled) {
        ID3D11Resource* res = NULL;
        ID3D11DepthStencilView_GetResource(dsv, &res);
        if (res) {
            int isMain = ((void*)res == (void*)g_mainDepth);
            if (g_logf && g_clearLogN < 60) {
                g_clearLogN++;
                fprintf(g_logf, "postfx: frame %u clear dsv res=%p main=%d flags=%u depth=%g\n", g_frames, (void*)res, isMain, flags, d);
                fflush(g_logf);
            }
            if (isMain && (flags & D3D11_CLEAR_DEPTH)) {
                D3D11_TEXTURE2D_DESC md, wd;
                ID3D11Device* dev = NULL;
                int changed = 0;
                ID3D11DeviceContext_GetDevice(self, &dev);               // a new flight's first clears come before the HUD hook
                if (dev) { changed = DeviceCheck(dev); ID3D11Device_Release(dev); dev = NULL; }
                if (changed) { ID3D11Resource_Release(res); g_origClear(self, dsv, flags, d, st); return; }   // g_mainDepth was the old flight's
                g_clearsThisFrame++;
                ID3D11Texture2D_GetDesc(g_mainDepth, &md);
                if (g_worldCopy) { ID3D11Texture2D_GetDesc(g_worldCopy, &wd); if (wd.Width != md.Width || wd.Height != md.Height || wd.SampleDesc.Count != md.SampleDesc.Count || wd.Format != md.Format) { ID3D11Texture2D_Release(g_worldCopy); g_worldCopy = NULL; } }
                if (!g_worldCopy) {
                    ID3D11DeviceContext_GetDevice(self, &dev);
                    if (dev) {
                        md.BindFlags = D3D11_BIND_SHADER_RESOURCE; md.Usage = D3D11_USAGE_DEFAULT; md.CPUAccessFlags = 0; md.MiscFlags = 0;
                        if (FAILED(ID3D11Device_CreateTexture2D(dev, &md, NULL, &g_worldCopy)) && g_logf) { fprintf(g_logf, "postfx: world depth copy creation failed\n"); fflush(g_logf); }
                        ID3D11Device_Release(dev);
                    }
                }
                if (g_worldCopy) { ID3D11DeviceContext_CopyResource(self, (ID3D11Resource*)g_worldCopy, res); g_copiesThisFrame++; g_worldValid = 1; }
            }
            ID3D11Resource_Release(res);
        }
    }
    g_origClear(self, dsv, flags, d, st);
}
// ---- frame phases (stutter diagnostics) --------------------------------------------------------------------------
// One frame from the end of one Present to the end of the next: "update" = game loop until the scene starts (the first depth clear
// of the frame; physics, weather, terrain refresh, ...), "scene" = draw calls of the world until the HUD hook (CPU side: the game's
// draw code and the driver), "hud" = our post-processing + HUD + cockpit, "present" = IDXGISwapChain::Present (waits for the GPU
// and the vsync slot: long when the GPU is behind). Frames over 30 ms are logged with their parts, every 10 s a summary.
static double PNow(void) { static LARGE_INTEGER f; LARGE_INTEGER c; if (!f.QuadPart) QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c); return (double)c.QuadPart * 1000.0 / (double)f.QuadPart; }
static double g_fpPrevEnd, g_fpScene, g_fpHud, g_fpPhys; static int g_fpSceneSeen, g_fpHudSeen;
static double g_fpSum[5], g_fpSlowSum[5], g_fpT0; static unsigned g_fpN, g_fpSlowN, g_fpLog;
typedef HRESULT (STDMETHODCALLTYPE* PresentFn)(void* sc, UINT sync, UINT flags);
static PresentFn g_origPresent; static int g_presentHooked;
static unsigned g_fpModels, g_fpParts, g_fpPartsMax; static double g_fpPartsSum;
static BOOL Rd32(uintptr_t addr, uint32_t* out);
static volatile int g_diag;                                    // `frames on`: frame statistics, draw call counting, profiler
int PostFx_Diag(void) { return g_diag; }
static unsigned g_dcFrame, g_dcFrameMax; static double g_dcSum;              // draw calls (counted by the hooks below)
static double g_dcMs, g_dcMaxMs;
static void DcSites(char* s, size_t n, unsigned frames);
static void VramLine(char* s, size_t n) {                     // GPU memory in use / the OS budget for this process (DXGI 1.4)
    uint32_t dev = 0; IDXGIDevice* dd = NULL; IDXGIAdapter* ad = NULL; IDXGIAdapter3* a3 = NULL; DXGI_QUERY_VIDEO_MEMORY_INFO li, nl;
    static const GUID iidDxgiDevice = {0x54ec77fa, 0x1377, 0x44e6, {0x8c, 0x32, 0x88, 0xfd, 0x5f, 0x44, 0xc8, 0x4c}};
    static const GUID iidAdapter3 = {0x645967a4, 0x1392, 0x4310, {0xa7, 0x98, 0x80, 0x53, 0xce, 0x3e, 0x93, 0xfd}};
    s[0] = 0;
    if (!Rd32((uintptr_t)IdaAddrToRuntime(ADDR_DEVICE_VAR), &dev) || !dev) return;
    if (SUCCEEDED(IUnknown_QueryInterface((IUnknown*)(uintptr_t)dev, &iidDxgiDevice, (void**)&dd)) && SUCCEEDED(IDXGIDevice_GetAdapter(dd, &ad)) &&
        SUCCEEDED(IUnknown_QueryInterface((IUnknown*)ad, &iidAdapter3, (void**)&a3)) &&
        SUCCEEDED(IDXGIAdapter3_QueryVideoMemoryInfo(a3, 0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &li)) &&
        SUCCEEDED(IDXGIAdapter3_QueryVideoMemoryInfo(a3, 0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &nl)))
        _snprintf(s, n, "; VRAM %llu of %llu MB budget, shared %llu MB", (unsigned long long)(li.CurrentUsage >> 20),
                  (unsigned long long)(li.Budget >> 20), (unsigned long long)(nl.CurrentUsage >> 20));
    if (a3) IDXGIAdapter3_Release(a3);
    if (ad) IDXGIAdapter_Release(ad);
    if (dd) IDXGIDevice_Release(dd);
}
// ---- sampling profiler of the render thread (stutter diagnostics, only with `frames on`) -----------------------------
// A thread wakes every ~1 ms; during the update and the scene (not in Present / HUD) it suspends the render thread, reads EIP and
// the first return address into Condor.exe on its stack, and resumes it (no allocation, no lock while suspended). A frame whose
// update or scene took > 25 ms logs its most frequent places: "exe XXXXXX" (in Condor.exe, IDA address), or "dll+offset <- exe
// XXXXXX" (in a DLL, called from Condor.exe there).
#define PROF_MAX 512
static volatile DWORD g_profTid; static HANDLE g_profThread; static volatile int g_inPresent, g_profRf, g_profOff;
#define PROF_CHAIN 10
static struct { uintptr_t eip, ret; int phase, nc; uintptr_t chain[PROF_CHAIN]; } g_prof[PROF_MAX]; static volatile LONG g_profN;
static uintptr_t g_exeLo, g_exeHi, g_profStackTop;
#define PROF_STACK 4096                                         // bytes of the render thread's stack copied per sample
static int IsExeRet(uintptr_t v) { return v >= g_exeLo + 0x1000 && v < g_exeHi; }
static DWORD WINAPI ProfThread(LPVOID unused) {
    // The render thread is suspended only for GetThreadContext and a memcpy of the top of its stack (the sampler runs at time
    // critical priority, so it is not preempted meanwhile: a suspended render thread waiting a whole scheduler quantum for the
    // sampler would itself look like a stall). The stack copy is analysed after ResumeThread.
    static uintptr_t stk[PROF_STACK / 4];
    CONTEXT cx; (void)unused;
    timeBeginPeriod(1);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    for (;;) {
        int ph, n = 0, k, ok;
        uintptr_t esp, ret = 0, bp;
        Sleep(1);
        if (!g_diag || g_profOff) { Sleep(200); continue; }
        if (!g_profThread || g_inPresent || g_fpHudSeen || g_profN >= PROF_MAX) continue;   // update (0) and scene (1)
        ph = g_fpSceneSeen ? 1 : g_profRf;                    // 0 update, 1 scene, 2 in a landscape refresh, 3 after it
        if (SuspendThread(g_profThread) == (DWORD)-1) continue;
        memset(&cx, 0, sizeof cx); cx.ContextFlags = CONTEXT_CONTROL;
        ok = GetThreadContext(g_profThread, &cx);
        esp = cx.Esp;
        if (ok && esp && esp < g_profStackTop) { n = (int)(g_profStackTop - esp); if (n > PROF_STACK) n = PROF_STACK; memcpy(stk, (void*)esp, (size_t)n & ~3u); }
        ResumeThread(g_profThread);
        if (!ok) continue;
        n /= 4;
        for (k = 0; k < n && !ret; k++) {                     // the nearest return address into Condor.exe (the caller)
            uintptr_t v = stk[k];
            if (IsExeRet(v) && (*(uint8_t*)(v - 5) == 0xE8 || *(uint8_t*)(v - 3) == 0xFF || *(uint8_t*)(v - 2) == 0xFF || *(uint8_t*)(v - 6) == 0xFF)) ret = v;
        }
        {                                                     // the EBP frame chain (in the copy): the callers (inclusive view)
            int c = 0;
            bp = cx.Ebp;
            for (k = 0; k < 16 && c < PROF_CHAIN; k++) {
                uintptr_t nb, r, o;
                if (bp < esp || (o = (bp - esp) / 4) + 1 >= (uintptr_t)n) break;
                nb = stk[o]; r = stk[o + 1];
                if (IsExeRet(r)) g_prof[g_profN].chain[c++] = r;
                if (nb <= bp || nb - bp > 0x100000) break;
                bp = nb;
            }
            g_prof[g_profN].nc = c;
        }
        g_prof[g_profN].eip = cx.Eip; g_prof[g_profN].ret = ret; g_prof[g_profN].phase = ph; g_profN++;
    }
    return 0;
}
static void ProfStart(void) {                                  // on the render thread, once
    IMAGE_DOS_HEADER* d = (IMAGE_DOS_HEADER*)GetModuleHandleA(NULL); IMAGE_NT_HEADERS* nt;
    if (g_profThread) return;
    nt = (IMAGE_NT_HEADERS*)((uint8_t*)d + d->e_lfanew);
    g_exeLo = (uintptr_t)d; g_exeHi = g_exeLo + nt->OptionalHeader.SizeOfImage;
    g_profStackTop = (uintptr_t)((NT_TIB*)NtCurrentTeb())->StackBase;
    g_profThread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, GetCurrentThreadId());
    if (g_profThread) CreateThread(NULL, 0, ProfThread, NULL, 0, NULL);
}
static void ProfReport1(int phase);
static void ProfReport(double updateMs, double sceneMs) {      // render thread, end of a frame
    if (updateMs > 25) { ProfReport1(0); ProfReport1(2); ProfReport1(3); }
    if (sceneMs > 25) ProfReport1(1);
    g_profN = 0;
}
static void ProfReport1(int phase) {
    int n = g_profN, i, j, o = 0, m = 0; char s[1200];
    static struct { uintptr_t eip, ret; int c; } top[64]; int nt = 0;
    for (i = 0; i < n; i++) m += g_prof[i].phase == phase;
    if (m > 3 && g_logf) {
        for (i = 0; i < n; i++) {                              // group by place: exe EIP (to 64 bytes) or DLL EIP (to 4 KB) + exe caller
            uintptr_t e = g_prof[i].eip, r = g_prof[i].ret, key = (e >= g_exeLo && e < g_exeHi) ? (e & ~63u) : (e & ~15u);   // (DLL: 16 bytes = one system call stub)
            if (g_prof[i].phase != phase) continue;
            for (j = 0; j < nt; j++) if (top[j].eip == key && top[j].ret == r) { top[j].c++; break; }
            if (j == nt && nt < 64) { top[nt].eip = key; top[nt].ret = r; top[nt].c = 1; nt++; }
        }
        o = _snprintf(s, sizeof s, "  %s samples %d:", phase == 1 ? "scene" : phase == 2 ? "in-refresh" : phase == 3 ? "after-refresh" : "update", m);
        for (j = 0; j < 10 && o < (int)sizeof s - 120; j++) {
            int b = -1; char mod[MAX_PATH] = "?"; HMODULE hm;
            for (i = 0; i < nt; i++) if (top[i].c && (b < 0 || top[i].c > top[b].c)) b = i;
            if (b < 0) break;
            if (top[b].eip >= g_exeLo && top[b].eip < g_exeHi) o += _snprintf(s + o, sizeof s - o, " %d x exe %06lx <- %06lx;", top[b].c, (unsigned long)(top[b].eip - g_exeLo + 0x400000),
                                                                                top[b].ret ? (unsigned long)(top[b].ret - g_exeLo + 0x400000) : 0UL);
            else {
                if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)top[b].eip, &hm) && hm) {
                    char* bs; GetModuleFileNameA(hm, mod, sizeof mod); bs = strrchr(mod, '\\'); if (bs) memmove(mod, bs + 1, strlen(bs));
                    o += _snprintf(s + o, sizeof s - o, " %d x %s+%lx <- exe %06lx;", top[b].c, mod, (unsigned long)(top[b].eip - (uintptr_t)hm),
                                   top[b].ret ? (unsigned long)(top[b].ret - g_exeLo + 0x400000) : 0UL);
                } else o += _snprintf(s + o, sizeof s - o, " %d x %08lx <- exe %06lx;", top[b].c, (unsigned long)top[b].eip, top[b].ret ? (unsigned long)(top[b].ret - g_exeLo + 0x400000) : 0UL);
            }
            top[b].c = 0;
        }
        fprintf(g_logf, "%s\n", s); fflush(g_logf);
        nt = 0;                                                 // inclusive: samples per caller in the frame chain (each counted once)
        for (i = 0; i < n; i++) {
            int c;
            if (g_prof[i].phase != phase) continue;
            for (c = 0; c < g_prof[i].nc; c++) {
                uintptr_t r = g_prof[i].chain[c]; int d;
                for (d = 0; d < c && g_prof[i].chain[d] != r; d++) ;
                if (d < c) continue;
                for (j = 0; j < nt; j++) if (top[j].ret == r) { top[j].c++; break; }
                if (j == nt && nt < 64) { top[nt].ret = r; top[nt].c = 1; nt++; }
            }
        }
        o = _snprintf(s, sizeof s, "    inclusive:");
        for (j = 0; j < 16 && o < (int)sizeof s - 40; j++) {
            int b = -1;
            for (i = 0; i < nt; i++) if (top[i].c && (b < 0 || top[i].c > top[b].c)) b = i;
            if (b < 0 || top[b].c < 2) break;
            o += _snprintf(s + o, sizeof s - o, " %d x <- %06lx;", top[b].c, (unsigned long)(top[b].ret - g_exeLo + 0x400000));
            top[b].c = 0;
        }
        fprintf(g_logf, "%s\n", s); fflush(g_logf);
    }
}
// ---- faster sorting of the game's distance lists ------------------------------------------------------------------
// The game's list sort FUN_004B14C4 (EAX = TList, EDX = compare function) is a stable insertion sort that reads and writes every
// element through TList.Get / TList.Put and compares through the function pointer (x87 CompareValue with an epsilon): O(n^2) when
// many elements change place. Measured on Oahu: the per-tile object lists of FUN_0076EBEB (sorted back to front when the camera
// moved > 10 m since the tile was last drawn, compare 0x76E20C: ascending float +0x30, epsilon 1) re-sort all at once when many
// tiles come into view (a turn): 20-300 lists, 4 000-75 000 items, 20-90 ms in one frame. And every frame a ~3 100 element list
// (compare 0x75CC10: ascending float +0x6C) costs a few ms. For these two compare functions the sort is replaced by a stable
// merge sort of the float keys (same ascending order; equal keys keep their order); every other sort runs the original code.
// TList: +4 element array, +8 count. Plain TLists (their Put has no side effect), so writing the array directly is the same.
void* g_c3hSortOrig;                                            // Dobby trampoline to the original (used by the thunk below)
static uintptr_t g_cmpTiles, g_cmpList;
static volatile unsigned g_srtCalls, g_srtItems, g_srtFast;     // per frame (statistics for the slow-frame log)
typedef struct { float k; uint32_t p; } SortKey;
static void MergeKeys(SortKey* a, SortKey* t, int n) {          // stable, ascending
    int w, i;
    if (n <= 24) {                                              // small: insertion sort
        for (i = 1; i < n; i++) { SortKey x = a[i]; int j = i; while (j > 0 && a[j - 1].k > x.k) { a[j] = a[j - 1]; j--; } a[j] = x; }
        return;
    }
    for (w = 1; w < n; w *= 2) {
        int lo;
        for (lo = 0; lo < n; lo += 2 * w) {
            int mid = lo + w < n ? lo + w : n, hi = lo + 2 * w < n ? lo + 2 * w : n, l = lo, r = mid, o = lo;
            while (l < mid && r < hi) t[o++] = a[r].k < a[l].k ? a[r++] : a[l++];
            while (l < mid) t[o++] = a[l++];
            while (r < hi) t[o++] = a[r++];
        }
        memcpy(a, t, (size_t)n * sizeof *a);
    }
}
int __cdecl C3hFastSort(uint32_t list, uint32_t cmp) {          // 1 = done, 0 = let the original sort
    int off, n, i, sorted = 1; uint32_t* arr; SortKey sk[1024], st[1024]; SortKey *k = sk, *t = st;
    g_srtCalls++;
    if (cmp == g_cmpTiles && g_cmpTiles) off = 0x30; else if (cmp == g_cmpList && g_cmpList) off = 0x6c; else return 0;
    if (!list) return 0;
    arr = *(uint32_t**)(uintptr_t)(list + 4); n = *(int*)(uintptr_t)(list + 8);
    g_srtItems += n > 0 ? n : 0;
    if (n < 2) return 1;
    if (!arr || n > 1000000) return 0;
    if (n > 1024) { k = malloc((size_t)n * 2 * sizeof *k); if (!k) return 0; t = k + n; }
    for (i = 0; i < n; i++) { k[i].p = arr[i]; k[i].k = *(const float*)(uintptr_t)(arr[i] + off); if (i && k[i].k < k[i - 1].k) sorted = 0; }
    if (!sorted) { MergeKeys(k, t, n); for (i = 0; i < n; i++) arr[i] = k[i].p; }
    if (k != sk) free(k);
    g_srtFast++;
    return 1;
}
// EAX = list, EDX = compare (Delphi register convention): try the fast sort, else jump to the original with the registers intact
__asm__(".text\n"
        ".globl _C3hSortThunk\n"
        "_C3hSortThunk:\n"
        "    pushl %eax\n    pushl %edx\n"
        "    pushl %edx\n    pushl %eax\n    call _C3hFastSort\n    addl $8, %esp\n"
        "    testl %eax, %eax\n"
        "    popl %edx\n    popl %eax\n"
        "    jz 1f\n"
        "    ret\n"
        "1:  jmp *_g_c3hSortOrig\n");
void C3hSortThunk(void);
static void InstallSortFix(void) {
    int r;
    g_cmpTiles = (uintptr_t)IdaAddrToRuntime(0x0076E20C); g_cmpList = (uintptr_t)IdaAddrToRuntime(0x0075CC10);
    r = DobbyHook(IdaAddrToRuntime(0x004B14C4), (dobby_dummy_func_t)C3hSortThunk, (dobby_dummy_func_t*)&g_c3hSortOrig);
    if (r || !g_c3hSortOrig) g_cmpTiles = g_cmpList = 0;
    if (g_logf) { fprintf(g_logf, "postfx: fast sort of the game's distance lists %s (%d)\n", r || !g_c3hSortOrig ? "NOT installed" : "installed", r); fflush(g_logf); }
}
// ---- landscape refresh stages (diagnostics) ----------------------------------------------------------------------
// FUN_006D6xxx "Landscape Refresh" (main thread, when the terrain cache threads have prepared a new terrain window) calls its stages
// in a fixed order; a timestamp right after each call gives the time of each stage. Logged for every refresh.
static const struct { uint32_t at; const char* name; } kRefreshPts[] = {
    { 0x006D6199, "start" }, { 0x006D61D4, "Replay" },
    { 0x0076D1AC, "LR.tiles" }, { 0x006D61ED, "LR.76D1AC" }, { 0x006D6200, "Avion.AfterRefresh" },
    { 0x006D6219, "GroundObjects.AfterTesselate" }, { 0x006D6266, "Thermals" }, { 0x006D627F, "HighClouds" },
    { 0x006D6298, "MiddleClouds" }, { 0x006D62AE, "Ghosts" }, { 0x006D62C4, "Cameras" }, { 0x006D62DD, "TaskHelpers" },
    { 0x006D62F6, "Airports" } };
#define N_REFRESH (sizeof kRefreshPts / sizeof kRefreshPts[0])
static void* g_rfAddr[N_REFRESH]; static double g_rfT[N_REFRESH];
static int g_rfPending;                                         // log the refresh frame's split at the next Present
static volatile int g_inRefresh; static unsigned g_cbCalls; static double g_cbBytes, g_cbMs;   // CreateBuffer during a refresh
typedef HRESULT (STDMETHODCALLTYPE* CreateBufferFn)(void* dev, const D3D11_BUFFER_DESC* d, const D3D11_SUBRESOURCE_DATA* init, ID3D11Buffer** out);
static CreateBufferFn g_origCreateBuffer;
// ---- terrain tile buffers: recycled instead of destroyed and created again -----------------------------------------
// Land.Refresh (FUN_0075EF8C, the landscape refresh on the render thread, every few km of flight) gives each of the 20 x 20 terrain
// tiles a new vertex and index buffer (FUN_0075DFF8 / FUN_0075E050: CreateBuffer DEFAULT with initial data, 800 calls, a few MB in
// all) after releasing the old ones. Creating and destroying 800 GPU allocations took ~22 ms + the releases. These two callers get
// buffers from a pool instead: size classes (the game draws with its own vertex/index counts, a larger buffer is fine), filled with
// UpdateSubresource; we keep one reference to each, so the game's Release on the next refresh only makes it free again.
#define TB_MAX 4096
static struct { ID3D11Buffer* b; UINT size, bind; } g_tb[TB_MAX]; static int g_ntb; static uintptr_t g_tbRetVb, g_tbRetIb;
static unsigned g_tbReused, g_tbNew;
static UINT TbClass(UINT n) { UINT p = 1024, step; if (n <= p) return p; while (p < n) p <<= 1; step = p >> 3; return (n + step - 1) / step * step; }
static HRESULT TerrainBuffer(void* dev, const D3D11_BUFFER_DESC* d, const D3D11_SUBRESOURCE_DATA* init, ID3D11Buffer** out) {
    ID3D11DeviceContext* ctx = NULL; uint32_t c = 0; UINT cls = TbClass(d->ByteWidth); int i, freeIdx = -1; D3D11_BOX box;
    if (!Rd32((uintptr_t)IdaAddrToRuntime(ADDR_CONTEXT_VAR), &c) || !c) return g_origCreateBuffer(dev, d, init, out);
    ctx = (ID3D11DeviceContext*)(uintptr_t)c;
    for (i = 0; i < g_ntb; i++) if (g_tb[i].size == cls && g_tb[i].bind == d->BindFlags) {
        ULONG rc = ID3D11Buffer_AddRef(g_tb[i].b); ID3D11Buffer_Release(g_tb[i].b);
        if (rc == 2) { freeIdx = i; break; }                    // only our reference: free
    }
    if (freeIdx < 0) {
        D3D11_BUFFER_DESC nd = *d; ID3D11Buffer* b = NULL; HRESULT hr;
        if (g_ntb >= TB_MAX) {                                  // full: drop free ones first
            int k = 0;
            for (i = 0; i < g_ntb; i++) { ULONG rc = ID3D11Buffer_AddRef(g_tb[i].b); ID3D11Buffer_Release(g_tb[i].b);
                if (rc == 2) ID3D11Buffer_Release(g_tb[i].b); else g_tb[k++] = g_tb[i]; }
            g_ntb = k;
            if (g_ntb >= TB_MAX) return g_origCreateBuffer(dev, d, init, out);
        }
        nd.ByteWidth = cls;
        hr = g_origCreateBuffer(dev, &nd, NULL, &b);
        if (FAILED(hr) || !b) return g_origCreateBuffer(dev, d, init, out);
        g_tb[g_ntb].b = b; g_tb[g_ntb].size = cls; g_tb[g_ntb].bind = d->BindFlags; freeIdx = g_ntb++;   // our reference
        g_tbNew++;
    } else g_tbReused++;
    box.left = 0; box.right = d->ByteWidth; box.top = 0; box.bottom = 1; box.front = 0; box.back = 1;
    if (init && init->pSysMem && d->ByteWidth) ID3D11DeviceContext_UpdateSubresource(ctx, (ID3D11Resource*)g_tb[freeIdx].b, 0, &box, init->pSysMem, 0, 0);
    ID3D11Buffer_AddRef(g_tb[freeIdx].b);                      // the game's reference
    *out = g_tb[freeIdx].b;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE CreateBufferHook(void* dev, const D3D11_BUFFER_DESC* d, const D3D11_SUBRESOURCE_DATA* init, ID3D11Buffer** out) {
    double t; HRESULT hr; uintptr_t ret = (uintptr_t)__builtin_return_address(0);
    int terrain = (ret == g_tbRetVb || ret == g_tbRetIb) && g_tbRetVb && d && out && d->Usage == D3D11_USAGE_DEFAULT && !d->CPUAccessFlags && !d->MiscFlags;
    if (!g_inRefresh && !terrain) return g_origCreateBuffer(dev, d, init, out);
    t = PNow(); hr = terrain ? TerrainBuffer(dev, d, init, out) : g_origCreateBuffer(dev, d, init, out);
    if (g_inRefresh) { g_cbMs += PNow() - t; g_cbCalls++; g_cbBytes += d ? d->ByteWidth : 0; }
    return hr;
}
static unsigned g_mcSkipped, g_dacFast, g_dacSlow;
uint32_t g_mvBytes, g_mvCalls;
static void RefreshPt(void* address, DobbyRegisterContext* rc) {
    int i; (void)rc;
    for (i = 0; i < (int)N_REFRESH; i++) if (g_rfAddr[i] == address) break;
    if (i == (int)N_REFRESH) return;
    g_rfT[i] = PNow();
    if (i == 0) { void AirportPrefetch(void); g_inRefresh = 1; g_cbCalls = 0; g_cbBytes = g_cbMs = 0; g_profRf = 2; g_mvBytes = g_mvCalls = 0; AirportPrefetch(); }
    if (i == (int)N_REFRESH - 1) g_profRf = 3;
    if (i == (int)N_REFRESH - 1 && g_logf) {
        char s[900]; int o = 0, k;
        g_inRefresh = 0;
        o += _snprintf(s + o, sizeof s - o, "landscape refresh %.1f ms:", g_rfT[i] - g_rfT[0]);
        for (k = 1; k < (int)N_REFRESH; k++) if (g_rfT[k] >= g_rfT[k - 1] && g_rfT[k] - g_rfT[k - 1] >= 0.5)
            o += _snprintf(s + o, sizeof s - o, " %s %.1f;", kRefreshPts[k].name, g_rfT[k] - g_rfT[k - 1]);
        o += _snprintf(s + o, sizeof s - o, " CreateBuffer %u x, %.1f MB, %.1f ms (terrain buffers reused %u, new %u, pool %d)", g_cbCalls,
                       g_cbBytes / 1048576.0, g_cbMs, g_tbReused, g_tbNew, g_ntb);
        g_tbReused = g_tbNew = 0;
        fprintf(g_logf, "%s; GdiFlush skipped %u; Move %u x, %.1f MB; tile arrays copied in place %u, new %u\n", s, g_mcSkipped, g_mvCalls,
                g_mvBytes / 1048576.0, g_dacFast, g_dacSlow); fflush(g_logf); g_mcSkipped = 0; g_dacFast = g_dacSlow = 0;
        g_rfPending = 1;
    }
}
static void InstallRefreshPts(void) {
    int i, bad = 0;
    for (i = 0; i < (int)N_REFRESH; i++) {
        g_rfAddr[i] = IdaAddrToRuntime(kRefreshPts[i].at);
        if (DobbyInstrument(g_rfAddr[i], RefreshPt)) { bad++; g_rfAddr[i] = NULL; }
    }
    if (g_logf) { fprintf(g_logf, "postfx: landscape refresh timing: %d of %d points\n", (int)N_REFRESH - bad, (int)N_REFRESH); fflush(g_logf); }
}
// The world update (0x6DA83C "Updating World", every frame, called at 0x6D63E7) has the same structure: its stages, logged (with
// `frames on`) in a refresh frame or when it took > 15 ms.
static const struct { uint32_t at; const char* name; } kWorldPts[] = {
    { 0x006DA83C, "start" }, { 0x006DA85C, "CheckRefreshNeeded" }, { 0x006DA870, "Sun" }, { 0x006DA884, "Sky" }, { 0x006DA898, "Land" },
    { 0x006DA8AC, "Thermals" }, { 0x006DA8C0, "CloudFog" }, { 0x006DA8D4, "Turbulence" }, { 0x006DA8E8, "HighClouds" },
    { 0x006DA8FC, "GroundObjs" }, { 0x006DA910, "TaskHelpers" }, { 0x006D63EC, "Airports" } };
#define N_WORLD (sizeof kWorldPts / sizeof kWorldPts[0])
static void* g_wuAddr[N_WORLD]; static double g_wuT[N_WORLD];
static unsigned g_thCalls, g_thSlowN; static double g_thAllMs, g_thMax;
static const struct { uint32_t at; const char* name; } kThPts[] = {               // inside Thermals.Update 0x75CC2C
    { 0x0075CC2C, "start" }, { 0x0075CCDF, "remove" }, { 0x0075CD1A, "update" }, { 0x0075CE02, "keys" }, { 0x0075CE4F, "sort" },
    { 0x0075CE5F, "near" }, { 0x0075CE70, "75C768" } };
#define N_TH (sizeof kThPts / sizeof kThPts[0])
static void* g_tpAddr[N_TH]; static double g_tpT[N_TH];
static void ThPt(void* address, DobbyRegisterContext* rc) {
    int i; (void)rc;
    for (i = 0; i < (int)N_TH; i++) if (g_tpAddr[i] == address) { g_tpT[i] = PNow(); break; }
}
static void WorldPt(void* address, DobbyRegisterContext* rc) {
    int i; (void)rc;
    for (i = 0; i < (int)N_WORLD; i++) if (g_wuAddr[i] == address) break;
    if (i == (int)N_WORLD) return;
    static FILETIME c0, e0, k0, u0; static IO_COUNTERS io0; static PROCESS_MEMORY_COUNTERS pm0;
    g_wuT[i] = PNow();
    if (i == 0) {
        g_thCalls = g_thSlowN = 0; g_thAllMs = g_thMax = 0;
        if (g_diag) { GetThreadTimes(GetCurrentThread(), &c0, &e0, &k0, &u0); GetProcessIoCounters(GetCurrentProcess(), &io0); pm0.cb = sizeof pm0; GetProcessMemoryInfo(GetCurrentProcess(), &pm0, sizeof pm0); }
    }
    if (i == (int)N_WORLD - 1 && g_logf && g_diag && g_wuT[0] > 0 && (g_rfPending || g_wuT[i] - g_wuT[0] > 15)) {
        char s[1200]; int o = 0, k; FILETIME c1, e1, k1, u1; IO_COUNTERS io1; PROCESS_MEMORY_COUNTERS pm1;
        GetThreadTimes(GetCurrentThread(), &c1, &e1, &k1, &u1); GetProcessIoCounters(GetCurrentProcess(), &io1); pm1.cb = sizeof pm1; GetProcessMemoryInfo(GetCurrentProcess(), &pm1, sizeof pm1);
        #define FT64(f) (((uint64_t)(f).dwHighDateTime << 32) | (f).dwLowDateTime)
        o += _snprintf(s + o, sizeof s - o, "  world update %.1f ms (thread user %.1f kernel %.1f ms; process reads %u, %.1f KB; page faults %u):", g_wuT[i] - g_wuT[0],
                       (FT64(u1) - FT64(u0)) / 1e4, (FT64(k1) - FT64(k0)) / 1e4, (unsigned)(io1.ReadOperationCount - io0.ReadOperationCount),
                       (io1.ReadTransferCount - io0.ReadTransferCount) / 1024.0, (unsigned)(pm1.PageFaultCount - pm0.PageFaultCount));
        for (k = 1; k < (int)N_WORLD; k++) if (g_wuT[k] >= g_wuT[k - 1] && g_wuT[k] - g_wuT[k - 1] >= 0.3)
            o += _snprintf(s + o, sizeof s - o, " %s %.1f;", kWorldPts[k].name, g_wuT[k] - g_wuT[k - 1]);
        o += _snprintf(s + o, sizeof s - o, " (thermal updates %u, %.1f ms, %u over 0.1 ms, slowest %.2f) [", g_thCalls, g_thAllMs, g_thSlowN, g_thMax);
        for (k = 1; k < (int)N_TH; k++) if (g_tpT[k] >= g_tpT[k - 1])
            o += _snprintf(s + o, sizeof s - o, " %s %.1f", kThPts[k].name, g_tpT[k] - g_tpT[k - 1]);
        o += _snprintf(s + o, sizeof s - o, " ]");
        fprintf(g_logf, "%s\n", s); fflush(g_logf);
    }
}
static void InstallWorldPts(void) {
    int i, bad = 0;
    for (i = 0; i < (int)N_WORLD; i++) {
        g_wuAddr[i] = IdaAddrToRuntime(kWorldPts[i].at);
        if (DobbyInstrument(g_wuAddr[i], WorldPt)) { bad++; g_wuAddr[i] = NULL; }
    }
    for (i = 0; i < (int)N_TH; i++) {
        g_tpAddr[i] = IdaAddrToRuntime(kThPts[i].at);
        if (DobbyInstrument(g_tpAddr[i], ThPt)) { bad++; g_tpAddr[i] = NULL; }
    }
    if (g_logf) { fprintf(g_logf, "postfx: world update timing: %d of %d points\n", (int)(N_WORLD + N_TH) - bad, (int)(N_WORLD + N_TH)); fflush(g_logf); }
}
// ---- faster System.Move ------------------------------------------------------------------------------------------
// The game's System.Move (0x40335C; EAX = source, EDX = dest, ECX = count, overlapping allowed, count <= 0 = nothing) copies 8 bytes
// at a time through the x87 FPU (fild/fistp). The landscape refresh copies the per-tile arrays with Copy() (FUN_00407614 ->
// Move): ~10 ms of every refresh. Replaced by the C runtime's memmove (same meaning); the original is never called.
void* g_c3hMoveOrig;
__asm__(".text\n"
        ".globl _C3hMoveThunk\n"
        "_C3hMoveThunk:\n"
        "    testl %ecx, %ecx\n"
        "    jle 1f\n"
        "    addl %ecx, _g_mvBytes\n    incl _g_mvCalls\n"        // (statistics; racy, only for the refresh log line)
        "    pushl %ecx\n    pushl %eax\n    pushl %edx\n"    // memmove(dest, src, n)
        "    call _memmove\n"
        "    addl $12, %esp\n"
        "1:  ret\n");
void C3hMoveThunk(void);
static void InstallMoveFix(void) {
    int r = DobbyHook(IdaAddrToRuntime(0x0040335C), (dobby_dummy_func_t)C3hMoveThunk, (dobby_dummy_func_t*)&g_c3hMoveOrig);
    if (g_logf) { fprintf(g_logf, "postfx: fast System.Move %s (%d)\n", r ? "NOT installed" : "installed", r); fflush(g_logf); }
}
// Land.Refresh (0x75EF8C) gives each of the 400 render tiles a copy of its cache tile's ~260 float arrays (the loop at 0x75F09A:
// renderTile.arr[k] := Copy(cacheTile.arr[k]), dynamic arrays of Single, typeinfo 0x4AC7BC): ~105 000 Copy() calls and 118 MB
// per refresh, each one allocating a new array and freeing the old one. When the old array has the same length and is not shared
// (reference count 1), copying into it gives the same result without the allocation and the free (only the array's address stays
// the old one). From that call site only; anything else (other length, shared, empty) runs the original Copy.
static unsigned g_dacFast, g_dacSlow;
__attribute__((cdecl)) int C3hDynCopyFast(const uint8_t* src, const void* ti, uint8_t** pdest, uintptr_t ret) {
    static uintptr_t site; static const void* tiFloat; uint8_t* d;
    if (!site) { site = (uintptr_t)IdaAddrToRuntime(0x0075F0C1); tiFloat = IdaAddrToRuntime(0x004AC7BC); }
    if (ret != site) return 0;
    if (ti != tiFloat || !src || !pdest || !(d = *pdest)) { g_dacSlow++; return 0; }
    if (*(const int32_t*)(d - 8) != 1 || *(const int32_t*)(d - 4) != *(const int32_t*)(src - 4)) { g_dacSlow++; return 0; }
    // (Measured: every refresh copies from the same source arrays as the refresh before, but about a quarter of them changed in
    // place in between, so the copy cannot be skipped by comparing pointers.)
    memmove(d, src, (size_t)*(const int32_t*)(src - 4) * 4);
    g_dacFast++;
    return 1;
}
void* g_dacOrig;
__asm__(".text\n.globl _C3hDynCopyThunk\n_C3hDynCopyThunk:\n"            // EAX = source array, EDX = typeinfo, ECX = &dest
        "    pushl %eax\n    pushl %ecx\n    pushl %edx\n"
        "    pushl 12(%esp)\n    pushl %ecx\n    pushl %edx\n    pushl %eax\n"   // (src, ti, pdest, caller)
        "    call _C3hDynCopyFast\n    addl $16, %esp\n"
        "    testl %eax, %eax\n"
        "    popl %edx\n    popl %ecx\n    popl %eax\n"
        "    jz 1f\n"
        "    ret\n"
        "1:  jmp *_g_dacOrig\n");
void C3hDynCopyThunk(void);
static void InstallDynCopyFix(void) {                         // redirect that one call (0x75F0BC: call 0x407614) to the thunk
    uint8_t* at = (uint8_t*)IdaAddrToRuntime(0x0075F0BC); DWORD old; int r = -1;
    g_dacOrig = IdaAddrToRuntime(0x00407614);
    if (at[0] == 0xE8 && (uint8_t*)at + 5 + *(int32_t*)(at + 1) == (uint8_t*)g_dacOrig && VirtualProtect(at, 5, PAGE_EXECUTE_READWRITE, &old)) {
        *(int32_t*)(at + 1) = (int32_t)((uint8_t*)C3hDynCopyThunk - (at + 5));
        VirtualProtect(at, 5, old, &old); FlushInstructionCache(GetCurrentProcess(), at, 5); r = 0;
    }
    if (g_logf) { fprintf(g_logf, "postfx: terrain tile array copy in place %s\n", r ? "NOT installed" : "installed"); fflush(g_logf); }
}
// Thermals.AfterTesselate (0x75CA74) runs in every landscape refresh. For each new thermal source it asks 0x75BA60 whether a
// thermal of that source already exists: a linear scan of the thermal list [obj+0xA0] (TList: +4 items, +8 count) comparing
// item[+0x34] with *(uint32*)source, so the refresh costs sources x thermals (10-20 ms). Replaced by a hash set of the item ids,
// built on the first query of each AfterTesselate run (invalidated at its entry) and extended when the game appends thermals
// (it only appends during the run). Same answers as the scan; any other list change (smaller count, other list) rebuilds.
static struct { const void* list; int n, cap; uint32_t* key; } g_th;
static void ThInvalidate(void* address, DobbyRegisterContext* rc) { (void)address; (void)rc; g_th.list = NULL; g_th.n = 0; }
static void ThInsert(uint32_t k) {
    uint32_t h = (k * 0x9E3779B1u) & (g_th.cap - 1);
    while (g_th.key[h] != 0xFFFFFFFFu) { if (g_th.key[h] == k) return; h = (h + 1) & (g_th.cap - 1); }
    g_th.key[h] = k;
}
__attribute__((cdecl)) uint8_t C3hThermalContains(const uint8_t* obj, const uint32_t* source) {
    const uint8_t* list = *(const uint8_t* const*)(obj + 0xA0);
    void* const* items = *(void* const* const*)(list + 4); int n = *(const int*)(list + 8), i;
    uint32_t k = *source, h;
    if (n <= 0) return 0;
    if (list != g_th.list || n < g_th.n || n * 2 > g_th.cap) {  // (re)build
        if (n * 2 > g_th.cap) {
            int c = 1024; while (c < n * 4) c <<= 1;
            free(g_th.key); g_th.key = (uint32_t*)malloc(c * sizeof(uint32_t)); g_th.cap = g_th.key ? c : 0;
        }
        g_th.list = list; g_th.n = 0;
        if (g_th.key) memset(g_th.key, 0xFF, g_th.cap * sizeof(uint32_t));
    }
    if (!g_th.key) {                                            // no memory: the original scan
        for (i = 0; i < n; i++) if (*(const uint32_t*)((const uint8_t*)items[i] + 0x34) == k) return 1;
        return 0;
    }
    for (; g_th.n < n; g_th.n++) ThInsert(*(const uint32_t*)((const uint8_t*)items[g_th.n] + 0x34));
    if (k == 0xFFFFFFFFu) {                                     // the empty marker itself: scan
        for (i = 0; i < n; i++) if (*(const uint32_t*)((const uint8_t*)items[i] + 0x34) == k) return 1;
        return 0;
    }
    h = (k * 0x9E3779B1u) & (g_th.cap - 1);
    while (g_th.key[h] != 0xFFFFFFFFu) { if (g_th.key[h] == k) return 1; h = (h + 1) & (g_th.cap - 1); }
    return 0;
}
void* g_c3hThOrig;
__asm__(".text\n"
        ".globl _C3hThermalThunk\n"
        "_C3hThermalThunk:\n"                                    // Delphi register: EAX = obj, EDX = source; returns AL
        "    pushl %ecx\n    pushl %edx\n    pushl %eax\n"
        "    call _C3hThermalContains\n"
        "    addl $8, %esp\n    popl %ecx\n"
        "    movzbl %al, %eax\n"
        "    ret\n");
void C3hThermalThunk(void);
static void InstallThermalFix(void) {
    int r1 = DobbyInstrument(IdaAddrToRuntime(0x0075CA74), ThInvalidate);
    int r2 = r1 ? -1 : DobbyHook(IdaAddrToRuntime(0x0075BA60), (dobby_dummy_func_t)C3hThermalThunk, (dobby_dummy_func_t*)&g_c3hThOrig);
    if (g_logf) { fprintf(g_logf, "postfx: thermal lookup hash %s (%d %d)\n", r1 || r2 ? "NOT installed" : "installed", r1, r2); fflush(g_logf); }
}
// Cumulus creation budget. A thermal's update (0x75A154) creates its cloud (TCloud.Create 0x76D4D4: loads the .c3d model and
// builds it, ~0.3 ms) when the thermal is in range and has none yet ([thermal+0xE0] = nil); a nil cloud is a normal state there
// (the update then skips the cloud part and tries again next frame). After a landscape refresh 25-80 new thermals each create
// their cloud in the same frame: 7-25 ms. From these two call sites the creations of one frame are limited to ~2 ms of work (at
// least one per frame); the others return nil and so are created in the next frames (the clouds of new thermals, at the edge of
// the refreshed area, appear a few frames later). Other callers of TCloud.Create are not affected.
// Also timing (diagnostics): k 0 = TCloud.Create, 1 = the .c3d model load 0x771B98 (4 stack args).
#define CLOUD_BUDGET_MS 2.0
static double g_tmT0[2], g_tmMs[2], g_cloudSpent; static unsigned g_tmN[2], g_cloudFrame, g_cloudDeferred;
void* g_tmOrig[2];
__attribute__((cdecl)) void C3hTimePre(int k) { g_tmT0[k] = PNow(); }
__attribute__((cdecl)) void C3hTimePost(int k) { double d = PNow() - g_tmT0[k]; g_tmMs[k] += d; g_tmN[k]++; if (k == 0) g_cloudSpent += d; }
static double g_thSpent, g_thT0; static unsigned g_thDeferred, g_thFirst; static int g_thTimed, g_budgetOff;
static int BudgetNewFrame(void) {                               // 1 when a new frame began since the last call (resets the budgets)
    static DWORD tFrame; DWORD now = GetTickCount();            // (the time only as a fallback, should the HUD hook not run)
    if (g_cloudFrame != g_hudTicks || now - tFrame > 40) { g_cloudFrame = g_hudTicks; tFrame = now; g_cloudSpent = g_thSpent = 0; return 1; }
    return 0;
}
__attribute__((cdecl)) int C3hCloudAllow(uintptr_t ret) {
    static uintptr_t site1, site2;
    if (!site1) { site1 = (uintptr_t)IdaAddrToRuntime(0x0075A791); site2 = (uintptr_t)IdaAddrToRuntime(0x0075A7B3); }
    if (!BudgetNewFrame() && !g_budgetOff && (ret == site1 || ret == site2) && g_cloudSpent >= CLOUD_BUDGET_MS) { g_cloudDeferred++; return 0; }
    g_tmT0[0] = PNow();
    return 1;
}
// The first update of a new thermal (0x75A154, EAX = thermal, EDX, one stack argument; its only caller is the thermals' update
// loop 0x75CD11) is a full one (later ones of far thermals run only every few seconds, the game's own level of detail: every
// 0.72 ms of game time per metre of distance beyond 3 km). A never updated thermal has [+0xAC] = -1.0 (constructor 0x7596C4).
// After a landscape refresh all its new thermals get that first update in the same frame (10+ ms); here at most ~2 ms of first
// updates run per frame, the others keep their "never updated" state and are updated in the next frames. They have no cloud
// before (the cloud is created by the update), so nothing visible changes except that it appears a few frames later.
// The same for the forced updates after a refresh: the refresh sets the byte 0x7D971C (cleared after the world update; only the
// thermal update reads it, at 0x75A171), which makes every thermal (~3 000) do a full update instead of the distance based one:
// ~15 ms in the refresh frame. Here a thermal whose forced update does not fit into ~2 ms of that frame sees the byte cleared (so
// it does its usual update) and is remembered; in the next frames the remembered ones get their forced update (the byte set
// around their call) within the same budget.
#define THERMAL_BUDGET_MS 2.0
static unsigned g_thCalls, g_thSlowN; static double g_thAllMs, g_thMax;     // all thermal updates of the frame (diagnostics)
static const uint8_t* g_thCur; static void* g_thCloud0; static float g_thDist0; static double g_thMs0;
static struct { const void** key; int cap, n; } g_fu;          // thermals with a pending forced update (open addressing set)
static unsigned g_fuDone, g_fuDeferred; static int g_fuSet;    // (g_fuSet: the byte was changed around this call: 1 set, 2 cleared)
static uint8_t* g_fuFlag;
static int FuSlot(const void* p) { uint32_t h = ((uint32_t)(uintptr_t)p >> 4) * 0x9E3779B1u; int i = (int)(h & (uint32_t)(g_fu.cap - 1));
    while (g_fu.key[i] && g_fu.key[i] != p) i = (i + 1) & (g_fu.cap - 1); return i; }
static void FuAdd(const void* p) {
    int i;
    if (!g_fu.key) { g_fu.cap = 16384; g_fu.key = (const void**)calloc(g_fu.cap, sizeof(void*)); if (!g_fu.key) { g_fu.cap = 0; return; } }
    if (g_fu.n * 2 >= g_fu.cap) return;                         // (full: that one keeps its usual update)
    i = FuSlot(p); if (!g_fu.key[i]) { g_fu.key[i] = p; g_fu.n++; }
}
static int FuTake(const void* p) {                             // remove p if present (backward shift deletion); 1 when it was there
    int i, j, k;
    if (!g_fu.n) return 0;
    i = FuSlot(p); if (!g_fu.key[i]) return 0;
    g_fu.key[i] = NULL; g_fu.n--;
    for (j = (i + 1) & (g_fu.cap - 1); g_fu.key[j]; j = (j + 1) & (g_fu.cap - 1)) {
        k = (int)((((uint32_t)(uintptr_t)g_fu.key[j] >> 4) * 0x9E3779B1u) & (uint32_t)(g_fu.cap - 1));
        if ((j > i && (k <= i || k > j)) || (j < i && (k <= i && k > j))) { g_fu.key[i] = g_fu.key[j]; g_fu.key[j] = NULL; i = j; }
    }
    return 1;
}
__attribute__((cdecl)) int C3hThermalUpdAllow(const uint8_t* th) {
    int nf = BudgetNewFrame();
    if (!g_fuFlag) g_fuFlag = (uint8_t*)IdaAddrToRuntime(0x007D971C);
    g_thTimed = 2; g_thCalls++; g_fuSet = 0;
    if (*(const uint32_t*)(th + 0xAC) == 0xBF800000u) {                                                   // a first update
        if (!nf && !g_budgetOff && g_thSpent >= THERMAL_BUDGET_MS) { g_thDeferred++; g_thTimed = 0; return 0; }
        g_thTimed = 1; g_thFirst++;
    } else if (*g_fuFlag) {                                                                                // forced (refresh frame)
        static unsigned clearedAt;
        if (clearedAt != g_hudTicks && g_fu.n) { memset(g_fu.key, 0, g_fu.cap * sizeof(void*)); g_fu.n = 0; }  // a new refresh: all again
        clearedAt = g_hudTicks;
        if (g_thSpent >= THERMAL_BUDGET_MS && !g_budgetOff) { *g_fuFlag = 0; g_fuSet = 2; FuAdd(th); g_fuDeferred++; }
        else g_thTimed = 1;
    } else if (g_fu.n && g_thSpent < THERMAL_BUDGET_MS && FuTake(th)) { *g_fuFlag = 1; g_fuSet = 1; g_thTimed = 1; g_fuDone++; }
    if (g_thTimed == 2 && !g_diag) { g_thTimed = 0; return 1; }  // an ordinary update: timed only for the statistics
    g_thCur = th; g_thCloud0 = *(void* const*)(th + 0xE0); g_thDist0 = *(const float*)(th + 0x78); g_thMs0 = g_tmMs[0];
    g_thT0 = PNow();
    return 1;
}
__attribute__((cdecl)) void C3hThermalUpdPost(void) {
    double d;
    if (g_fuSet) { *g_fuFlag = g_fuSet == 2; g_fuSet = 0; }    // restore the byte
    if (!g_thTimed) return;
    d = PNow() - g_thT0;
    if (g_thTimed == 1) g_thSpent += d;
    g_thAllMs += d; if (d > 0.1) g_thSlowN++; if (d > g_thMax) g_thMax = d;
    if (d > 5 && g_logf && g_diag)
        fprintf(g_logf, "  slow thermal update %.1f ms: thermal %p first %d, cloud %p -> %p (creation %.1f ms), distance %.0f -> %.0f m, age %.3f\n", d,
                (void*)g_thCur, g_thTimed == 1, g_thCloud0, *(void* const*)(g_thCur + 0xE0), g_tmMs[0] - g_thMs0, g_thDist0,
                *(const float*)(g_thCur + 0x78), *(const float*)(g_thCur + 0x14));
    g_thTimed = 0;
}
void* g_thUpdOrig; int g_thAllow;
__asm__(".text\n.globl _C3hThermalUpdThunk\n_C3hThermalUpdThunk:\n"
        "    pushl %eax\n    pushl %ecx\n    pushl %edx\n"
        "    pushl %eax\n    call _C3hThermalUpdAllow\n    addl $4, %esp\n"
        "    movl %eax, _g_thAllow\n"
        "    popl %edx\n    popl %ecx\n    popl %eax\n"
        "    cmpl $0, _g_thAllow\n"
        "    je 1f\n"
        "    pushl 4(%esp)\n"                                                     // the stack argument again
        "    call *_g_thUpdOrig\n"
        "    pushl %eax\n    pushl %edx\n    call _C3hThermalUpdPost\n    popl %edx\n    popl %eax\n"
        "1:  ret $4\n");
void C3hThermalUpdThunk(void);
__asm__(".text\n.globl _C3hCloudCreateThunk\n_C3hCloudCreateThunk:\n"
        "    pushl %eax\n    pushl %ecx\n    pushl %edx\n"
        "    pushl 12(%esp)\n    call _C3hCloudAllow\n    addl $4, %esp\n"     // the caller's return address
        "    testl %eax, %eax\n"
        "    popl %edx\n    popl %ecx\n    popl %eax\n"
        "    jz 1f\n"
        "    pushl 8(%esp)\n    pushl 8(%esp)\n"                                  // the two stack arguments again
        "    call *_g_tmOrig\n"
        "    pushl %eax\n    pushl %edx\n    pushl $0\n    call _C3hTimePost\n"
        "    addl $4, %esp\n    popl %edx\n    popl %eax\n"
        "    ret $8\n"
        "1:  xorl %eax, %eax\n"                                                   // deferred: no cloud this frame
        "    ret $8\n");
void C3hCloudCreateThunk(void);
#define TIMED_THUNK(name, k, nargs)                                                                             \
    __asm__(".text\n.globl _" #name "\n_" #name ":\n"                                                       \
            "    pushl %eax\n    pushl %ecx\n    pushl %edx\n    pushl $" #k "\n    call _C3hTimePre\n"      \
            "    addl $4, %esp\n    popl %edx\n    popl %ecx\n    popl %eax\n"                                \
            "    .rept " #nargs "\n    pushl (4*" #nargs ")(%esp)\n    .endr\n"                                 \
            "    call *_g_tmOrig+(4*" #k ")\n"                                                                  \
            "    pushl %eax\n    pushl %edx\n    pushl $" #k "\n    call _C3hTimePost\n"                        \
            "    addl $4, %esp\n    popl %edx\n    popl %eax\n"                                                 \
            "    ret $(4*" #nargs ")\n");                                                                       \
    void name(void);
TIMED_THUNK(C3hModelLoadThunk, 1, 4)
static void InstallTimers(void) {
    int r1 = DobbyHook(IdaAddrToRuntime(0x0076D4D4), (dobby_dummy_func_t)C3hCloudCreateThunk, (dobby_dummy_func_t*)&g_tmOrig[0]);
    int r2 = DobbyHook(IdaAddrToRuntime(0x00771B98), (dobby_dummy_func_t)C3hModelLoadThunk, (dobby_dummy_func_t*)&g_tmOrig[1]);
    int r3 = DobbyHook(IdaAddrToRuntime(0x0075A154), (dobby_dummy_func_t)C3hThermalUpdThunk, (dobby_dummy_func_t*)&g_thUpdOrig);
    if (g_logf) { fprintf(g_logf, "postfx: cloud / new thermal budgets %d %d %d\n", r1, r2, r3); fflush(g_logf); }
}
// MiddleClouds refresh (0x73CBF8, in every landscape refresh): copies a cloud bitmap row by row (for each row TBitmap.ScanLine of
// the source and of the destination, then Move) and uploads it with UpdateSubresource. TBitmap.ScanLine (0x43B9E4) calls GdiFlush
// every time (a system call that flushes this thread's batched GDI drawing): 2 per row, thousands per refresh, ~6 ms. Nothing draws
// with GDI inside that function, so after its first GdiFlush the others have nothing to flush: they are skipped there (the import
// slot 0x7DC4EC is only used by ScanLine; everywhere else GdiFlush runs as before).
static BOOL (WINAPI* g_origGdiFlush)(void); static volatile int g_mcIn, g_mcFlushed; static DWORD g_mcTid; static unsigned g_mcSkipped;
static BOOL WINAPI GdiFlushHook(void) {
    if (g_mcIn && GetCurrentThreadId() == g_mcTid) { if (g_mcFlushed) { g_mcSkipped++; return TRUE; } g_mcFlushed = 1; }
    return g_origGdiFlush();
}
__attribute__((cdecl)) void C3hMcEnter(void) { g_mcTid = GetCurrentThreadId(); g_mcFlushed = 0; g_mcIn = 1; }
__attribute__((cdecl)) void C3hMcLeave(void) { g_mcIn = 0; }
void* g_mcOrig;
__asm__(".text\n.globl _C3hMcThunk\n_C3hMcThunk:\n"                         // EAX = self (the only argument)
        "    pushl %eax\n    call _C3hMcEnter\n    popl %eax\n"
        "    call *_g_mcOrig\n"
        "    pushl %eax\n    call _C3hMcLeave\n    popl %eax\n"
        "    ret\n");
void C3hMcThunk(void);
static void InstallGdiFlushFix(void) {
    void** slot = (void**)IdaAddrToRuntime(0x007DC4EC); DWORD old; int r = -1;
    void* gf = (void*)GetProcAddress(GetModuleHandleA("gdi32.dll"), "GdiFlush");
    if (!IsBadReadPtr(slot, 4) && *slot && gf && VirtualProtect(slot, 4, PAGE_READWRITE, &old)) {
        r = DobbyHook(IdaAddrToRuntime(0x0073CBF8), (dobby_dummy_func_t)C3hMcThunk, (dobby_dummy_func_t*)&g_mcOrig);
        if (r == 0) { g_origGdiFlush = (BOOL (WINAPI*)(void))*slot; *slot = (void*)GdiFlushHook; }
        VirtualProtect(slot, 4, old, &old);
    }
    if (g_logf) { fprintf(g_logf, "postfx: GdiFlush skip in MiddleClouds %s (%d)\n", r == 0 ? "installed" : "NOT installed", r); fflush(g_logf); }
}
// Texture loads of the game's models (0x5C434C -> import D3DX11CreateShaderResourceViewFromFileA, IAT slot 0x7DCAA0). Airport
// models come with big uncompressed DDS textures without mip maps (Kaneohe: a 2176x1920 32-bit ground texture), for which D3DX
// computes the whole mip chain on the CPU: ~150 ms of a ~290 ms hitch when the airport comes into range. Such a file (DDS,
// default load info, uncompressed 32 bit with A8R8G8B8 / X8R8G8B8 / A8B8G8R8 masks, one mip level, 2D) is loaded here instead:
// the top level uploaded and the mip chain made on the GPU (GenerateMips). Same size and format as D3DX gives, all levels; the
// smaller levels are box filtered by the GPU instead of D3DX's CPU filter. Everything else goes to D3DX as before.
// Timed; with `frames on` a load over 5 ms is logged with the file's DDS header.
typedef HRESULT (WINAPI* SrvFromFileFn)(void* dev, const char* file, void* loadInfo, void* pump, void** srv, HRESULT* hr);
typedef HRESULT (WINAPI* SrvFromMemFn)(void* dev, const void* data, SIZE_T n, void* loadInfo, void* pump, void** srv, HRESULT* hr);
static SrvFromFileFn g_origSrvFromFile; static SrvFromMemFn g_srvFromMem; static double g_txMs; static unsigned g_txN, g_txFast, g_txMem;
static DXGI_FORMAT DdsGpuMipFormat(const uint32_t* hd, size_t size) {   // the DDS files the GPU mip path takes (else UNKNOWN)
    // hd: 0 magic, 1 header size, 3 height, 4 width, 7 mip count, 20 pf flags, 22 bits, 23..26 R G B A masks, 28 caps2
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    if (size < 128 || hd[0] != 0x20534444 || hd[1] != 124) return fmt;
    if ((hd[20] & 0x44) == 0x40 && hd[22] == 32 && hd[7] <= 1 && !(hd[28] & 0xFE00) && hd[3] && hd[4] && hd[3] <= 16384 && hd[4] <= 16384
        && size >= 128 + (size_t)hd[3] * hd[4] * 4) {
        int alpha = (hd[20] & 1) && hd[26] == 0xFF000000u;
        if (hd[23] == 0x00FF0000u && hd[24] == 0x0000FF00u && hd[25] == 0x000000FFu) fmt = alpha ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_B8G8R8X8_UNORM;
        else if (hd[23] == 0x000000FFu && hd[24] == 0x0000FF00u && hd[25] == 0x00FF0000u && alpha) fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
    }
    return fmt;
}
static HRESULT GpuMipSrv(ID3D11Device* dev, DXGI_FORMAT fmt, uint32_t w, uint32_t h, const uint8_t* px, ID3D11ShaderResourceView** out) {
    ID3D11Texture2D* tex = NULL; ID3D11ShaderResourceView* srv = NULL; ID3D11DeviceContext* ctx = NULL; UINT fs = 0; HRESULT hr;
    D3D11_TEXTURE2D_DESC td;
    if (FAILED(ID3D11Device_CheckFormatSupport(dev, fmt, &fs)) || !(fs & D3D11_FORMAT_SUPPORT_MIP_AUTOGEN)) return E_NOTIMPL;
    memset(&td, 0, sizeof td);
    td.Width = w; td.Height = h; td.MipLevels = 0; td.ArraySize = 1; td.Format = fmt; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET; td.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
    hr = ID3D11Device_CreateTexture2D(dev, &td, NULL, &tex);
    if (SUCCEEDED(hr)) hr = ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource*)tex, NULL, &srv);
    if (SUCCEEDED(hr)) {
        ID3D11Device_GetImmediateContext(dev, &ctx);
        ID3D11DeviceContext_UpdateSubresource(ctx, (ID3D11Resource*)tex, 0, NULL, px, w * 4, 0);
        ID3D11DeviceContext_GenerateMips(ctx, srv);
        ID3D11DeviceContext_Release(ctx);
        *out = srv; srv = NULL; g_txFast++;
    }
    if (srv) ID3D11ShaderResourceView_Release(srv);
    if (tex) ID3D11Texture2D_Release(tex);
    return FAILED(hr) ? E_NOTIMPL : S_OK;
}
static HRESULT FastDdsFile(ID3D11Device* dev, const char* file, ID3D11ShaderResourceView** out) {
    HANDLE f; uint32_t hd[32]; DWORD got = 0, size; uint8_t* px; DXGI_FORMAT fmt; HRESULT hr = E_NOTIMPL;
    const char* dot = file ? strrchr(file, '.') : NULL;
    if (!dot || _stricmp(dot, ".dds")) return E_NOTIMPL;
    f = CreateFileA(file, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return E_NOTIMPL;
    size = GetFileSize(f, NULL);
    if (!ReadFile(f, hd, sizeof hd, &got, NULL) || got != sizeof hd || (fmt = DdsGpuMipFormat(hd, size)) == DXGI_FORMAT_UNKNOWN) { CloseHandle(f); return E_NOTIMPL; }
    px = (uint8_t*)malloc((size_t)hd[3] * hd[4] * 4);
    if (px && SetFilePointer(f, 128, NULL, FILE_BEGIN) == 128 && ReadFile(f, px, hd[3] * hd[4] * 4, &got, NULL) && got == hd[3] * hd[4] * 4)
        hr = GpuMipSrv(dev, fmt, hd[4], hd[3], px, out);
    free(px); CloseHandle(f);
    return hr;
}
// The airport textures of the landscape, kept in memory (see AirportPrefetch): relative path as the game asks for it, data.
typedef struct { char path[MAX_PATH]; uint8_t* data; uint32_t size; } ApTex;
static ApTex* g_apTex; static volatile LONG g_apN; static int g_apCap;
static const ApTex* ApFind(const char* file) {
    LONG n = g_apN, i; const char* f = file;
    char exe[MAX_PATH]; size_t el;
    if (!n || !file) return NULL;
    GetModuleFileNameA(NULL, exe, sizeof exe); { char* bs = strrchr(exe, '\\'); if (bs) bs[1] = 0; }
    el = strlen(exe); if (!_strnicmp(f, exe, el)) f += el;   // (absolute path below the game folder: compare the relative part)
    for (i = 0; i < n; i++) if (!_stricmp(g_apTex[i].path, f)) return &g_apTex[i];
    return NULL;
}
static HRESULT WINAPI SrvFromFileHook(void* dev, const char* file, void* loadInfo, void* pump, void** srv, HRESULT* phr) {
    double t = PNow(), d; HRESULT r = E_NOTIMPL; const ApTex* ap = NULL;
    // Only on the render thread: the fast path uses the immediate context (UpdateSubresource, GenerateMips), which belongs to it;
    // the game's cache threads load textures through the same function.
    if (!loadInfo && !pump && dev && srv && GetCurrentThreadId() == g_renderTid) {
        ap = ApFind(file);
        if (ap && !g_srvFromMem) { HMODULE dx = GetModuleHandleA("d3dx11_43.dll"); if (dx) g_srvFromMem = (SrvFromMemFn)GetProcAddress(dx, "D3DX11CreateShaderResourceViewFromMemory"); }
        if (ap) {                                                // in memory: no disk access at all
            DXGI_FORMAT fmt = DdsGpuMipFormat((const uint32_t*)ap->data, ap->size);
            if (fmt != DXGI_FORMAT_UNKNOWN) r = GpuMipSrv((ID3D11Device*)dev, fmt, ((const uint32_t*)ap->data)[4], ((const uint32_t*)ap->data)[3], ap->data + 128, (ID3D11ShaderResourceView**)srv);
            if (r == E_NOTIMPL && g_srvFromMem && FAILED(r = g_srvFromMem(dev, ap->data, ap->size, NULL, NULL, srv, phr))) r = E_NOTIMPL;
            if (r != E_NOTIMPL) g_txMem++;
        } else r = FastDdsFile((ID3D11Device*)dev, file, (ID3D11ShaderResourceView**)srv);
    }
    if (r == E_NOTIMPL) r = g_origSrvFromFile(dev, file, loadInfo, pump, srv, phr);
    else if (phr) *phr = r;
    d = PNow() - t; g_txMs += d; g_txN++;
    if (d > 5 && g_logf && g_diag) {
        uint32_t hd[32] = {0}; DWORD got = 0; HANDLE f = CreateFileA(file, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
        if (f != INVALID_HANDLE_VALUE) { ReadFile(f, hd, sizeof hd, &got, NULL); CloseHandle(f); }
        fprintf(g_logf, "  texture load %.1f ms: %s (%s; loadinfo %p; %s %ux%u, %u mips, fourcc %.4s, bits %u, flags %08x)\n", d, file ? file : "?",
                ap ? "from memory" : "from disk", loadInfo, hd[0] == 0x20534444 ? "DDS" : "not DDS", hd[4], hd[3], hd[7], (const char*)&hd[21], hd[22], hd[20]);
        fflush(g_logf);
    }
    return r;
}
// Airport textures are read from disk by the main thread when an airport comes into range (Kaneohe: 4 files, 22 MB). On a hard disk
// that is ~100-200 ms of waiting, and Windows' file cache did not keep them (gone again within minutes while the autogen helper
// streams). So at the first landscape refresh of a flight a background thread (low CPU and I/O priority, the game's own reads go
// first) reads all of the landscape's Landscapes\<name>\Airports\Textures into memory, if they are at most 64 MB together (Oahu:
// 12 files, 33 MB; big landscapes with hundreds of airports are left as they are). The texture loads above then use these bytes:
// the GPU mip path, or D3DX11CreateShaderResourceViewFromMemory (the same D3DX loader, just without the file).
#define AP_MEM_MAX (64u << 20)
static char g_apfLs[64]; static volatile LONG g_apBusy;      // (g_apBusy: a prefetch thread runs)
typedef struct { char root[MAX_PATH]; char rel[MAX_PATH]; } ApJob;
static DWORD WINAPI AirportPrefetchThread(LPVOID arg) {
    enum { MAXD = 512 };
    ApJob* job = (ApJob*)arg; char (*dirs)[MAX_PATH] = malloc(MAXD * MAX_PATH); int nd = 1, di; unsigned nf = 0; unsigned long long total = 0, done = 0;
    double t0 = PNow();
    typedef BOOL (WINAPI* SetFileInfoFn)(HANDLE, int, LPVOID, DWORD);
    SetFileInfoFn setInfo = (SetFileInfoFn)GetProcAddress(GetModuleHandleA("kernel32.dll"), "SetFileInformationByHandle");
    if (!dirs) { free(job); g_apBusy = 0; return 0; }
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
    strcpy(dirs[0], job->rel);                                 // relative to the game folder (as the game names the files)
    for (di = 0; di < nd; di++) {                               // pass 1: size (and the subfolders, one per airport)
        WIN32_FIND_DATAA fd; char pat[MAX_PATH]; HANDLE h;
        _snprintf(pat, sizeof pat, "%s\\%s\\*", job->root, dirs[di]);
        if ((h = FindFirstFileA(pat, &fd)) == INVALID_HANDLE_VALUE) continue;
        do {
            if (fd.cFileName[0] == '.') continue;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) { if (nd < MAXD) _snprintf(dirs[nd++], MAX_PATH, "%s\\%s", dirs[di], fd.cFileName); else total = ~0ull >> 1; }
            else { total += ((unsigned long long)fd.nFileSizeHigh << 32) | fd.nFileSizeLow; nf++; }
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    if (!nf || total > AP_MEM_MAX || (int)nf > g_apCap) {
        if (g_logf) { fprintf(g_logf, "postfx: airport textures %s: %u files, %.0f MB, not kept in memory\n", job->rel, nf, total / 1048576.0); fflush(g_logf); }
        free(dirs); free(job); g_apBusy = 0; return 0;
    }
    for (di = 0; di < nd; di++) {                               // pass 2: read them
        WIN32_FIND_DATAA fd; char pat[MAX_PATH], fn[MAX_PATH]; HANDLE h, f; DWORD got;
        _snprintf(pat, sizeof pat, "%s\\%s\\*", job->root, dirs[di]);
        if ((h = FindFirstFileA(pat, &fd)) == INVALID_HANDLE_VALUE) continue;
        do {
            ApTex* e; DWORD size;
            if (fd.cFileName[0] == '.' || (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || g_apN >= g_apCap) continue;
            _snprintf(fn, sizeof fn, "%s\\%s\\%s", job->root, dirs[di], fd.cFileName);
            f = CreateFileA(fn, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
            if (f == INVALID_HANDLE_VALUE) continue;
            if (setInfo) { int hint = 0; setInfo(f, 12, &hint, sizeof hint); }  // FileIoPriorityHintInfo: IoPriorityHintVeryLow
            size = GetFileSize(f, NULL);
            e = &g_apTex[g_apN];
            e->data = (size && size <= AP_MEM_MAX) ? (uint8_t*)malloc(size) : NULL;
            if (e->data && ReadFile(f, e->data, size, &got, NULL) && got == size) {
                _snprintf(e->path, MAX_PATH, "%s\\%s", dirs[di], fd.cFileName); e->size = size; done += size;
                InterlockedIncrement(&g_apN);                   // published (the main thread only looks at entries below g_apN)
            } else { free(e->data); e->data = NULL; }
            CloseHandle(f);
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    free(dirs);
    if (g_logf) { fprintf(g_logf, "postfx: airport textures %s: %ld files, %.0f MB kept in memory (read in %.1f s)\n", job->rel, g_apN, done / 1048576.0, (PNow() - t0) / 1000); fflush(g_logf); }
    free(job); g_apBusy = 0;
    return 0;
}
void AirportPrefetch(void) {                                   // main thread, at a landscape refresh
    uint32_t p; const uint8_t* nm; char name[64], *bs; int n; LONG i; ApJob* job;
    p = *(const uint32_t*)IdaAddrToRuntime(0x00793584);        // the landscape object (its name: short string at +0xDC)
    if (!p || IsBadReadPtr((void*)(uintptr_t)(p + 0xDC), 64)) return;
    nm = (const uint8_t*)(uintptr_t)(p + 0xDC); n = nm[0] < 63 ? nm[0] : 63;
    if (!n) return;
    memcpy(name, nm + 1, n); name[n] = 0;
    if (!_stricmp(name, g_apfLs)) return;                       // already done for this landscape
    if (g_apBusy) return;                                       // (the previous landscape's thread still runs: next refresh)
    strcpy(g_apfLs, name);
    for (i = 0; i < g_apN; i++) free(g_apTex[i].data);          // another landscape: the previous one's textures go
    g_apN = 0;
    if (!g_apTex) { g_apCap = 1024; g_apTex = (ApTex*)calloc(g_apCap, sizeof(ApTex)); if (!g_apTex) { g_apCap = 0; return; } }
    job = (ApJob*)malloc(sizeof *job);
    if (!job) return;
    GetModuleFileNameA(NULL, job->root, sizeof job->root); bs = strrchr(job->root, '\\'); if (bs) *bs = 0;
    _snprintf(job->rel, sizeof job->rel, "Landscapes\\%s\\Airports\\Textures", name);
    g_apBusy = 1;
    { HANDLE th = CreateThread(NULL, 0, AirportPrefetchThread, job, 0, NULL); if (th) CloseHandle(th); else { free(job); g_apBusy = 0; } }
}
static void InstallTexLoadTimer(void) {
    void** slot = (void**)IdaAddrToRuntime(0x007DCAA0); DWORD old; int r = -1;
    if (!IsBadReadPtr(slot, 4) && *slot && VirtualProtect(slot, 4, PAGE_READWRITE, &old)) {
        g_origSrvFromFile = (SrvFromFileFn)*slot; *slot = (void*)SrvFromFileHook; r = 0;
        VirtualProtect(slot, 4, old, &old);
    }
    if (g_logf) { fprintf(g_logf, "postfx: model texture load timing %s\n", r ? "NOT installed" : "installed"); fflush(g_logf); }
}
static void SortReport(char* s, size_t n) { _snprintf(s, n, "; sorts %u (%u fast) of %u items", g_srtCalls, g_srtFast, g_srtItems); }
static void SortReset(void) { g_srtCalls = g_srtItems = g_srtFast = 0; }
static void FrameParts(double b, double e) {
    if (g_rfPending && g_logf) {                                // the frame of a landscape refresh: update before / after it
        g_rfPending = 0;
        if (g_fpPrevEnd && g_rfT[0] > g_fpPrevEnd && g_fpSceneSeen)
            { fprintf(g_logf, "  refresh frame %.1f ms: update before the refresh %.1f, refresh %.1f, update after it %.1f, scene %.1f, hud+present %.1f;"
                      " clouds created %u (%.1f ms), models loaded %u (%.1f ms), deferred %u; new thermals updated %u, deferred %u;"
                      " forced thermal updates deferred %u\n",
                      e - g_fpPrevEnd, g_rfT[0] - g_fpPrevEnd, g_rfT[N_REFRESH - 1] - g_rfT[0], g_fpScene - g_rfT[N_REFRESH - 1], b - g_fpScene, e - b,
                      g_tmN[0], g_tmMs[0], g_tmN[1], g_tmMs[1], g_cloudDeferred, g_thFirst, g_thDeferred, g_fuDeferred); fflush(g_logf); }
    }
    else if (g_logf && g_diag && (g_tmN[0] || g_thFirst || g_fuDone) && (g_cloudDeferred || g_thDeferred || g_fuDone || e - g_fpPrevEnd > 25)) {  // other frames
        fprintf(g_logf, "  clouds created %u (%.1f ms), deferred %u; new thermals updated %u, deferred %u; forced thermal updates %u (%d pending); in frame %.1f ms\n",
                g_tmN[0], g_tmMs[0], g_cloudDeferred, g_thFirst, g_thDeferred, g_fuDone, g_fu.n, e - g_fpPrevEnd);
        fflush(g_logf);
    }
    g_tmN[0] = g_tmN[1] = 0; g_tmMs[0] = g_tmMs[1] = 0; g_cloudDeferred = g_thFirst = g_thDeferred = g_fuDone = g_fuDeferred = 0;
    if (g_fpPrevEnd && g_fpSceneSeen && g_fpHudSeen && g_fpScene >= g_fpPrevEnd && g_fpHud >= g_fpScene && b >= g_fpHud) {
        double p[5]; int k;
        p[0] = e - g_fpPrevEnd; p[1] = g_fpScene - g_fpPrevEnd; p[2] = g_fpHud - g_fpScene; p[3] = b - g_fpHud; p[4] = e - b;
        if (p[0] < 5000) {
            g_fpN++; for (k = 0; k < 5; k++) g_fpSum[k] += p[k];
            g_fpPartsSum += g_fpParts; if (g_fpParts > g_fpPartsMax) g_fpPartsMax = g_fpParts;
            g_dcSum += g_dcFrame; if (g_dcFrame > g_dcFrameMax) g_dcFrameMax = g_dcFrame;
            if (p[0] > 30) {
                g_fpSlowN++; for (k = 0; k < 5; k++) g_fpSlowSum[k] += p[k];
                if (g_logf && g_diag && g_fpLog++ < 2000) { char so[600]; SortReport(so, sizeof so);
                    fprintf(g_logf, "frame %.1f ms: update %.1f (physics %.1f), scene %.1f, hud %.1f, present %.1f; %u draw calls, %.1f ms in them (slowest %.1f)%s\n", p[0], p[1], g_fpPhys, p[2], p[3], p[4], g_dcFrame, g_dcMs, g_dcMaxMs, so); fflush(g_logf); }
            }
            if (g_diag) ProfReport(p[1], p[2]); else g_profN = 0;
        }
    }
    if (!g_fpT0) g_fpT0 = e;
    if (e - g_fpT0 > 10000 && g_fpN && g_logf && !g_diag) { g_fpN = g_fpSlowN = 0; memset(g_fpSum, 0, sizeof g_fpSum); memset(g_fpSlowSum, 0, sizeof g_fpSlowSum); g_fpT0 = e; g_dcSum = 0; g_dcFrameMax = 0; }
    if (e - g_fpT0 > 10000 && g_fpN && g_logf) {
        char vr[600]; VramLine(vr, 128);
        {   size_t l = strlen(vr); strcpy(vr + l, "; draw sites/frame"); l = strlen(vr); DcSites(vr + l, sizeof vr - l, g_fpN); }
        fprintf(g_logf, "frames 10 s: %u, avg ms update %.1f scene %.1f hud %.1f present %.1f; %u over 30 ms, their avg update %.1f scene %.1f hud %.1f present %.1f; draw calls avg %.0f max %u%s\n",
                g_fpN, g_fpSum[1] / g_fpN, g_fpSum[2] / g_fpN, g_fpSum[3] / g_fpN, g_fpSum[4] / g_fpN, g_fpSlowN,
                g_fpSlowN ? g_fpSlowSum[1] / g_fpSlowN : 0, g_fpSlowN ? g_fpSlowSum[2] / g_fpSlowN : 0, g_fpSlowN ? g_fpSlowSum[3] / g_fpSlowN : 0, g_fpSlowN ? g_fpSlowSum[4] / g_fpSlowN : 0,
                g_dcSum / g_fpN, g_dcFrameMax, vr);
        fflush(g_logf);
        g_fpN = g_fpSlowN = 0; memset(g_fpSum, 0, sizeof g_fpSum); memset(g_fpSlowSum, 0, sizeof g_fpSlowSum); g_fpT0 = e;
        g_fpPartsSum = 0; g_fpPartsMax = 0; g_dcSum = 0; g_dcFrameMax = 0;
    }
    g_fpPrevEnd = e; g_fpSceneSeen = g_fpHudSeen = 0; g_fpPhys = 0; g_dcFrame = 0; g_dcMs = g_dcMaxMs = 0; SortReset();
}
static HRESULT STDMETHODCALLTYPE PresentHook(void* sc, UINT sync, UINT flags) {
    double b = PNow(), e; HRESULT hr;
    if (g_diag && !g_profThread) ProfStart();
    g_inPresent = 1;
    PerfOv_Present(sc);                                          // performance overlay (Ctrl+Shift+R): frame time, hotkey, drawing
    hr = g_origPresent(sc, sync, flags);
    e = PNow(); FrameParts(b, e);
    g_inPresent = 0;
    return hr;
}
// draw calls per frame by call site: ID3D11DeviceContext::DrawIndexed (12) and DrawIndexedInstanced (20) detoured (native Windows),
// counted by the return address (= the game's draw code). Slow frames log their total; the 10 s summary the top call sites.
typedef void (STDMETHODCALLTYPE* DrawIdxFn)(void* ctx, UINT n, UINT start, INT base);
typedef void (STDMETHODCALLTYPE* DrawIdxInstFn)(void* ctx, UINT n, UINT inst, UINT start, INT base, UINT sinst);
static DrawIdxFn g_origDrawIdx; static DrawIdxInstFn g_origDrawIdxInst; static int g_drawHooked;
static struct { uintptr_t ret; unsigned n; } g_dcSite[48]; static int g_dcSites;
static void DcCount(uintptr_t ret) {
    int i; g_dcFrame++;
    for (i = 0; i < g_dcSites; i++) if (g_dcSite[i].ret == ret) { g_dcSite[i].n++; return; }
    if (g_dcSites < 48) { g_dcSite[g_dcSites].ret = ret; g_dcSite[g_dcSites].n = 1; g_dcSites++; }
}
static void STDMETHODCALLTYPE DrawIdxHook(void* ctx, UINT n, UINT start, INT base) {
    double t = PNow(), d;
    DcCount((uintptr_t)__builtin_return_address(0)); g_origDrawIdx(ctx, n, start, base);
    d = PNow() - t; g_dcMs += d; if (d > g_dcMaxMs) g_dcMaxMs = d;
}
static void STDMETHODCALLTYPE DrawIdxInstHook(void* ctx, UINT n, UINT inst, UINT start, INT base, UINT sinst) {
    double t = PNow(), d;
    DcCount((uintptr_t)__builtin_return_address(0) | 1); g_origDrawIdxInst(ctx, n, inst, start, base, sinst);   // odd = instanced
    d = PNow() - t; g_dcMs += d; if (d > g_dcMaxMs) g_dcMaxMs = d;
}
static void DcSites(char* s, size_t n, unsigned frames) {      // top call sites (IDA addresses), calls per frame
    int i, j, o = 0; uintptr_t exe0 = (uintptr_t)IdaAddrToRuntime(0x400000);
    s[0] = 0;
    for (j = 0; j < 8; j++) {                                   // 8 largest
        int best = -1;
        for (i = 0; i < g_dcSites; i++) if (g_dcSite[i].n && (best < 0 || g_dcSite[i].n > g_dcSite[best].n)) best = i;
        if (best < 0 || o > (int)n - 40) break;
        o += _snprintf(s + o, n - o, " %06lx%s:%.0f", (unsigned long)((g_dcSite[best].ret & ~1u) - exe0 + 0x400000), g_dcSite[best].ret & 1 ? "i" : "",
                       frames ? (double)g_dcSite[best].n / frames : 0);
        g_dcSite[best].n = 0;
    }
    for (i = 0; i < g_dcSites; i++) g_dcSite[i].n = 0;
}
static int IsWine(void);
static void HookDraws(ID3D11DeviceContext* ctx) {
    void** vt; int r1, r2;
    if (g_drawHooked || !ctx) return;
    g_drawHooked = 1;
    vt = *(void***)ctx;
    if (IsWine() || Chpe_IsNativeCode(vt[12])) return;
    r1 = DobbyHook(vt[12], (dobby_dummy_func_t)DrawIdxHook, (dobby_dummy_func_t*)&g_origDrawIdx);
    r2 = DobbyHook(vt[20], (dobby_dummy_func_t)DrawIdxInstHook, (dobby_dummy_func_t*)&g_origDrawIdxInst);
    if (g_logf) { fprintf(g_logf, "postfx: frame phases: draw call hooks %d %d\n", r1, r2); fflush(g_logf); }
}
static void HookPresent(void* swapChain) {                     // inline detour of the swap chain's Present (native Windows only)
    void* target; int r;
    if (g_presentHooked || !swapChain || IsBadReadPtr(swapChain, 4)) return;
    g_presentHooked = 1;
    target = (*(void***)swapChain)[8];
    if (IsWine() || Chpe_IsNativeCode(target)) { if (g_logf) { fprintf(g_logf, "postfx: frame phases: Present not hooked (Wine / ARM)\n"); fflush(g_logf); } return; }
    r = DobbyHook(target, (dobby_dummy_func_t)PresentHook, (dobby_dummy_func_t*)&g_origPresent);
    if (g_logf) { fprintf(g_logf, "postfx: frame phases: Present hook %s (%p)\n", r == 0 && g_origPresent ? "OK" : "FAILED", target); fflush(g_logf); }
}
static void STDMETHODCALLTYPE ClearDsvHook(ID3D11DeviceContext* self, ID3D11DepthStencilView* dsv, UINT flags, FLOAT d, UINT8 st) {
    long outer = g_clearPass;
    if (!g_fpSceneSeen) { g_fpScene = PNow(); g_fpSceneSeen = 1; g_profRf = 0; }
    g_clearPass = 1;
    ClearDsvHookBody(self, dsv, flags, d, st);
    g_clearPass = outer;
}


// ---- engine atmosphere constants -----------------------------------------------------------------------------
// The engine uploads the terrain effect's per-frame constant buffer (416 bytes) with UpdateSubresource every frame.
// Layout (cbChangesEveryFrame of EffectLand): View 0, Projection 64, 3x ViewProjLight 128..320, CameraPos 320,
// FogColor 336, SunPos 352, SunColor 368, AmbientColor 384, Time 400. We copy the interesting parts.
typedef struct { float view[16]; float camPos[3]; float fog[4]; float sun[3]; float sunColor[4]; float amb[4]; unsigned frame; int valid; } AtmoData;
static AtmoData g_atmo;
// ---- terrain effect access through Effects11 ---------------------------------------------------------------------
// The engine builds every effect with D3DX11CreateEffectFromMemory from d3dx11Effects_JSB.dll (plain Effects11 layout,
// verified against the engine's own call sites). We hook that export, recognise EffectLand by its variable ModP0 and then
//   (a) set the live parameters ModP0..4 (shadow strength, hemisphere ambient, sun gain, ambient gain, cloud shadow) and
//   (b) read View / CameraPos / FogColor / SunPos / SunColor / AmbientColor back from the effect's CPU-side copy.
// No D3D11 context hooks are involved: on Windows the runtime rewrites the context's method table while the game runs,
// so vtable hooks on UpdateSubresource / Map / ClearDepthStencilView stop working after the first frames.
#define FX_VT(obj, idx) (((void**)(*(void***)(obj)))[idx])
typedef unsigned char (__stdcall *FxIsValidFn)(void*);
typedef void*         (__stdcall *FxGetByNameFn)(void*, const char*);
typedef void*         (__stdcall *FxAsFn)(void*);
typedef long          (__stdcall *FxSetFloatFn)(void*, float);
typedef long          (__stdcall *FxGetFloatFn)(void*, float*);
typedef long          (__stdcall *FxSetPtrFn)(void*, const float*);
typedef long          (__stdcall *FxGetPtrFn)(void*, float*);
typedef unsigned long (__stdcall *FxRefFn)(void*);
enum {
    FXE_GETVARIABLEBYNAME = 9,                                    // ID3DX11Effect
    FXV_ISVALID = 0, FXV_ASSCALAR = 10, FXV_ASVECTOR = 11, FXV_ASMATRIX = 12,   // ID3DX11EffectVariable
    FXS_SETFLOAT = 28, FXS_GETFLOAT = 29,                         // ID3DX11EffectScalarVariable
    FXVEC_SETFLOATVECTOR = 30, FXVEC_GETFLOATVECTOR = 33,         // ID3DX11EffectVectorVariable
    FXM_SETMATRIX = 28, FXM_GETMATRIX = 29                        // ID3DX11EffectMatrixVariable
};
typedef struct { void* effect; void* modp[5]; void* view; void* camPos; void* fog; void* sunPos; void* sunColor; void* amb; int selfTest; } FxLand;
static FxLand g_fx;
static int    g_fxHookState = 0;     // 0 = not installed yet, 1 = installed, <0 = failed
typedef HRESULT (__stdcall *CreateFxFn)(const void*, SIZE_T, UINT, void*, void**);
static CreateFxFn g_origCreateFx = NULL;

static void* FxVar(void* effect, const char* name, int asIdx) {
    void* v = ((FxGetByNameFn)FX_VT(effect, FXE_GETVARIABLEBYNAME))(effect, name);
    void* r;
    if (!v || !((FxIsValidFn)FX_VT(v, FXV_ISVALID))(v)) return NULL;
    if (!asIdx) return v;
    r = ((FxAsFn)FX_VT(v, asIdx))(v);
    if (!r || !((FxIsValidFn)FX_VT(r, FXV_ISVALID))(r)) return NULL;
    return r;
}

// Round trip through the Set/Get slots we rely on: proves the vtable offsets before anything else uses them.
static int FxSelfTest(const FxLand* n) {
    float a = 0.4321f, b = -1.0f, vin[4] = { 0.25f, 0.5f, 0.75f, 1.0f }, vout[4] = { 0, 0, 0, 0 }, min[16], mout[16];
    int i, ok = 1;
    ((FxSetFloatFn)FX_VT(n->modp[0], FXS_SETFLOAT))(n->modp[0], a);
    ((FxGetFloatFn)FX_VT(n->modp[0], FXS_GETFLOAT))(n->modp[0], &b);
    if (fabsf(a - b) > 1e-6f) ok = 0;
    if (n->fog) {
        ((FxSetPtrFn)FX_VT(n->fog, FXVEC_SETFLOATVECTOR))(n->fog, vin);
        ((FxGetPtrFn)FX_VT(n->fog, FXVEC_GETFLOATVECTOR))(n->fog, vout);
        for (i = 0; i < 4; i++) if (fabsf(vin[i] - vout[i]) > 1e-6f) ok = 0;
    }
    if (n->view) {
        for (i = 0; i < 16; i++) { min[i] = (float)(i + 1); mout[i] = 0; }
        ((FxSetPtrFn)FX_VT(n->view, FXM_SETMATRIX))(n->view, min);
        ((FxGetPtrFn)FX_VT(n->view, FXM_GETMATRIX))(n->view, mout);
        for (i = 0; i < 16; i++) if (fabsf(min[i] - mout[i]) > 1e-6f) ok = 0;
    }
    return ok;
}

static void FxCapture(void* effect) {
    FxLand n; int i; char nm[8]; void* old;
    if (!effect) return;
    memset(&n, 0, sizeof n);
    n.modp[0] = FxVar(effect, "ModP0", FXV_ASSCALAR);
    if (!n.modp[0]) return;                                       // not the terrain effect
    for (i = 1; i < 5; i++) { _snprintf(nm, sizeof nm, "ModP%d", i); n.modp[i] = FxVar(effect, nm, FXV_ASSCALAR); }
    n.view = FxVar(effect, "View", FXV_ASMATRIX);
    n.camPos = FxVar(effect, "CameraPos", FXV_ASVECTOR);
    n.fog = FxVar(effect, "FogColor", FXV_ASVECTOR);
    n.sunPos = FxVar(effect, "SunPos", FXV_ASVECTOR);
    n.sunColor = FxVar(effect, "SunColor", FXV_ASVECTOR);
    n.amb = FxVar(effect, "AmbientColor", FXV_ASVECTOR);
    n.selfTest = (FxVar(effect, "ZzNoSuchVariable", 0) == NULL) && FxSelfTest(&n);
    if (g_logf) {
        fprintf(g_logf, "postfx: terrain effect %p: ModP %p %p %p %p %p view %p camPos %p fog %p sunPos %p sunColor %p amb %p selfTest %d\n",
                effect, n.modp[0], n.modp[1], n.modp[2], n.modp[3], n.modp[4], n.view, n.camPos, n.fog, n.sunPos, n.sunColor, n.amb, n.selfTest);
        fflush(g_logf);
    }
    if (!n.selfTest) return;                                      // unexpected vtable layout: leave the effect alone
    ((FxRefFn)FX_VT(effect, 1))(effect);                          // AddRef: keep the effect (and our variable pointers) alive
    n.effect = effect;
    old = g_fx.effect;
    g_fx = n;
    if (old) ((FxRefFn)FX_VT(old, 2))(old);                       // Release the previous one
}

static HRESULT __stdcall CreateFxHook(const void* data, SIZE_T len, UINT flags, void* dev, void** ppEffect) {
    HRESULT hr = g_origCreateFx(data, len, flags, dev, ppEffect);
    if (SUCCEEDED(hr) && ppEffect && *ppEffect) FxCapture(*ppEffect);
    return hr;
}

static int InstallFxHook(void) {
    HMODULE h = GetModuleHandleA("d3dx11Effects_JSB.dll");
    void* p;
    if (!h) return 0;
    p = (void*)GetProcAddress(h, "D3DX11CreateEffectFromMemory");
    if (!p) return -1;
    return DobbyHook(p, (dobby_dummy_func_t)CreateFxHook, (dobby_dummy_func_t*)&g_origCreateFx) == 0 ? 1 : -2;
}

// once per frame (HudPre): push the live parameters into the terrain effect and read the atmosphere back
static void FxFrame(void) {
    static const int   slot[5] = { 40, 41, 42, 43, 44 };
    static const float def[5]  = { 0.75f, 0.80f, 1.20f, 0.60f, 0.75f };
    void* e = g_fx.effect;
    float m[16], c[4], sp[4], sc[4], am[4], fg[4], l;
    int i, j;
    if (!e) return;
    for (i = 0; i < 5; i++) if (g_fx.modp[i]) ((FxSetFloatFn)FX_VT(g_fx.modp[i], FXS_SETFLOAT))(g_fx.modp[i], PfxCore_GetTune(g_core, slot[i], def[i]));
    if (!g_fx.view || !g_fx.camPos || !g_fx.fog || !g_fx.sunPos || !g_fx.sunColor || !g_fx.amb) return;
    memset(m, 0, sizeof m); memset(c, 0, sizeof c); memset(sp, 0, sizeof sp); memset(sc, 0, sizeof sc); memset(am, 0, sizeof am); memset(fg, 0, sizeof fg);
    ((FxGetPtrFn)FX_VT(g_fx.view, FXM_GETMATRIX))(g_fx.view, m);
    ((FxGetPtrFn)FX_VT(g_fx.camPos, FXVEC_GETFLOATVECTOR))(g_fx.camPos, c);
    ((FxGetPtrFn)FX_VT(g_fx.fog, FXVEC_GETFLOATVECTOR))(g_fx.fog, fg);
    ((FxGetPtrFn)FX_VT(g_fx.sunPos, FXVEC_GETFLOATVECTOR))(g_fx.sunPos, sp);
    ((FxGetPtrFn)FX_VT(g_fx.sunColor, FXVEC_GETFLOATVECTOR))(g_fx.sunColor, sc);
    ((FxGetPtrFn)FX_VT(g_fx.amb, FXVEC_GETFLOATVECTOR))(g_fx.amb, am);
    l = sqrtf(sp[0] * sp[0] + sp[1] * sp[1] + sp[2] * sp[2]);
    if (fabsf(l - 1.0f) >= 0.02f) return;                         // the engine has not filled the per-frame values yet
    // GetMatrix returns the application (row-major) matrix; the shader constant buffer holds its transpose
    for (i = 0; i < 4; i++) for (j = 0; j < 4; j++) g_atmo.view[i * 4 + j] = m[j * 4 + i];
    memcpy(g_atmo.camPos, c, 12); memcpy(g_atmo.fog, fg, 16); memcpy(g_atmo.sun, sp, 12);
    memcpy(g_atmo.sunColor, sc, 16); memcpy(g_atmo.amb, am, 16);
    g_atmo.frame = g_frames; g_atmo.valid = 1;
    {
        static int once = 0;
        if (!once && g_logf) {
            once = 1;
            fprintf(g_logf, "postfx: atmosphere from effect: view[12..15] %.3f %.3f %.3f %.3f (expect 0 0 0 1) sunDir %.3f %.3f %.3f camPos %.1f %.1f %.1f\n",
                    g_atmo.view[12], g_atmo.view[13], g_atmo.view[14], g_atmo.view[15], sp[0], sp[1], sp[2], c[0], c[1], c[2]);
            fflush(g_logf);
        }
    }
}

// ---- Diagnostics for the Windows-on-ARM crash (PR #1) ----
// What is at the ClearDepthStencilView entry before we hook it? Logs the first bytes, the module that contains it and, if that
// module is a CHPE image (x86 DLL with built-in ARM64 code, as Windows on ARM ships them in SyChpe32), whether the address lies
// in one of its native ARM64 code ranges. Behaviour is unchanged; this only writes to postfx.log.
static void DiagHost(void) {
    typedef BOOL (WINAPI *IsWow64Process2_t)(HANDLE, USHORT*, USHORT*);
    HMODULE k = GetModuleHandleA("kernel32.dll");
    IsWow64Process2_t f = k ? (IsWow64Process2_t)GetProcAddress(k, "IsWow64Process2") : NULL;
    USHORT proc = 0, native = 0;
    if (!g_logf) return;
    if (f && f(GetCurrentProcess(), &proc, &native))
        fprintf(g_logf, "postfx: diag host: process machine 0x%04x, native machine 0x%04x (0xaa64 = ARM64, 0x8664 = x64)\n", proc, native);
    else
        fprintf(g_logf, "postfx: diag host: IsWow64Process2 not available\n");
}

static void DiagChpe(HMODULE mod, uintptr_t addr) {
    const BYTE* base = (const BYTE*)mod;
    const IMAGE_DOS_HEADER* dos = (const IMAGE_DOS_HEADER*)base;
    const IMAGE_NT_HEADERS32* nt;
    const IMAGE_DATA_DIRECTORY* dd;
    const BYTE* lc;
    const DWORD* meta;
    const DWORD* range;
    DWORD rva = (DWORD)(addr - (uintptr_t)base), lcSize, chpeVa, cnt, i;
    int found = 0;
    if (IsBadReadPtr(dos, sizeof *dos) || dos->e_magic != IMAGE_DOS_SIGNATURE) return;
    nt = (const IMAGE_NT_HEADERS32*)(base + dos->e_lfanew);
    if (IsBadReadPtr(nt, sizeof *nt) || nt->Signature != IMAGE_NT_SIGNATURE) return;
    fprintf(g_logf, "  pe: machine 0x%04x, timestamp 0x%08lx, size 0x%lx\n", nt->FileHeader.Machine,
            (unsigned long)nt->FileHeader.TimeDateStamp, (unsigned long)nt->OptionalHeader.SizeOfImage);
    dd = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_LOAD_CONFIG];
    if (!dd->VirtualAddress || dd->Size < 4) { fprintf(g_logf, "  no load config -> not a CHPE image\n"); return; }
    lc = base + dd->VirtualAddress;
    if (IsBadReadPtr(lc, 4)) return;
    lcSize = *(const DWORD*)lc;
    // IMAGE_LOAD_CONFIG_DIRECTORY32.CHPEMetadataPointer is at offset 124 (a VA, not an RVA)
    if (lcSize < 128 || IsBadReadPtr(lc, 128)) { fprintf(g_logf, "  load config size %lu, no CHPE field -> not a CHPE image\n", (unsigned long)lcSize); return; }
    chpeVa = *(const DWORD*)(lc + 124);
    if (!chpeVa) { fprintf(g_logf, "  load config size %lu, CHPEMetadataPointer 0 -> not a CHPE image (plain x86)\n", (unsigned long)lcSize); return; }
    // IMAGE_CHPE_METADATA_X86: Version, CHPECodeAddressRangeOffset (RVA), CHPECodeAddressRangeCount, ...
    meta = (const DWORD*)(uintptr_t)chpeVa;
    if (IsBadReadPtr(meta, 12)) { fprintf(g_logf, "  CHPE metadata at 0x%08lx unreadable\n", (unsigned long)chpeVa); return; }
    cnt = meta[2];
    fprintf(g_logf, "  CHPE image: metadata v%lu at 0x%08lx, %lu code ranges at rva 0x%lx\n",
            (unsigned long)meta[0], (unsigned long)chpeVa, (unsigned long)cnt, (unsigned long)meta[1]);
    range = (const DWORD*)(base + meta[1]);
    if (cnt > 65536 || IsBadReadPtr(range, cnt * 8)) { fprintf(g_logf, "  code range table unreadable\n"); return; }
    // IMAGE_CHPE_RANGE_ENTRY: StartOffset (bit 0 = NativeCode, rest = RVA), Length
    for (i = 0; i < cnt; i++) {
        DWORD start = range[2 * i] & ~1u, len = range[2 * i + 1], nat = range[2 * i] & 1u;
        if (i < 12) fprintf(g_logf, "    range %lu: rva 0x%08lx..0x%08lx %s\n", (unsigned long)i, (unsigned long)start, (unsigned long)(start + len), nat ? "ARM64" : "x86");
        if (rva >= start && rva < start + len) {
            found = 1;
            fprintf(g_logf, "  -> rva 0x%lx is in range %lu (0x%08lx..0x%08lx): %s code\n", (unsigned long)rva, (unsigned long)i,
                    (unsigned long)start, (unsigned long)(start + len), nat ? "NATIVE ARM64" : "x86");
        }
    }
    if (!found) fprintf(g_logf, "  -> rva 0x%lx is in none of the code ranges\n", (unsigned long)rva);
}

static void DiagCodeAddr(const char* what, const void* p, int depth) {
    HMODULE mod = NULL;
    char path[MAX_PATH] = "?";
    char hex[3 * 32 + 1];
    const BYTE* b = (const BYTE*)p;
    const void* next = NULL;
    int i, n = 0;
    if (!g_logf || !p) return;
    hex[0] = 0;
    if (!IsBadReadPtr(p, 32)) for (i = 0; i < 32; i++) n += sprintf(hex + n, "%02x ", b[i]);
    else strcpy(hex, "(unreadable)");
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)p, &mod) && mod)
        GetModuleFileNameA(mod, path, sizeof path);
    else
        mod = NULL;
    fprintf(g_logf, "postfx: diag %s %p in %s (base %p, rva 0x%lx)\n  bytes: %s\n", what, p, mod ? path : "(no module)", (void*)mod,
            mod ? (unsigned long)((uintptr_t)p - (uintptr_t)mod) : 0UL, hex);
    if (mod) DiagChpe(mod, (uintptr_t)p);
    // follow one x86 jump at the entry (stub that forwards elsewhere)
    if (n && b[0] == 0xE9) next = b + 5 + *(const int32_t*)(b + 1);
    else if (n && b[0] == 0x8B && b[1] == 0xFF && b[2] == 0xE9) next = b + 7 + *(const int32_t*)(b + 3);   // mov edi,edi; jmp
    else if (n && b[0] == 0xFF && b[1] == 0x25) { const void* const* slot = *(const void* const* const*)(b + 2); if (!IsBadReadPtr(slot, 4)) next = *slot; }
    fflush(g_logf);
    if (next && depth < 2) DiagCodeAddr("-> jump target", next, depth + 1);
}

static int g_clearHooked = 0;
static int IsWine(void) {
    HMODULE n = GetModuleHandleA("ntdll.dll");
    return n && GetProcAddress(n, "wine_get_version") != NULL;
}
static void HookClear(ID3D11DeviceContext* ctx) {
    void** vt; DWORD old; int inl = 0;
    if (g_clearHooked || !ctx) return;
    g_clearHooked = 1;
    vt = *(void***)ctx;
    g_clearTarget = vt[VT_CLEAR_DSV];
    DiagHost();
    DiagCodeAddr("ClearDepthStencilView entry", g_clearTarget, 0);
    if (!IsWine() && Chpe_IsNativeCode(g_clearTarget)) {
        // Windows on ARM: d3d11.dll is a CHPE image (SyChpe32) and the function is native ARM64 code, so an x86 detour
        // cannot work there. Hook it in ARM64 instead (chpe_hook.c); the original is called through its own address.
        char msg[320];
        int r;
        g_origClear = (ClearDsvFn)g_clearTarget;              // set before the hook goes live
        r = Chpe_HookStdcall5(g_clearTarget, (void*)ClearDsvHook, &g_clearPass, msg, sizeof msg);
        inl = (r == 0);
        if (g_logf) { fprintf(g_logf, "postfx: ClearDepthStencilView %s%s\n", inl ? "" : "CHPE inline hook FAILED: ", msg); fflush(g_logf); }
        if (inl) DiagCodeAddr("entry after CHPE hook", g_clearTarget, 2);
    } else if (!IsWine()) {
        // native Windows: the D3D11 runtime rewrites the context's method table while the game runs, so a vtable patch
        // only survives the first frames. Detour the function itself instead.
        int r;
        g_origClear = NULL;
        r = DobbyHook(g_clearTarget, (dobby_dummy_func_t)ClearDsvHook, (dobby_dummy_func_t*)&g_origClear);
        inl = (r == 0 && g_origClear != NULL);
        if (g_logf) { fprintf(g_logf, "postfx: ClearDepthStencilView inline hook %s (target %p, trampoline %p, vtable %p, r=%d)\n", inl ? "OK" : "FAILED", g_clearTarget, (void*)g_origClear, (void*)vt, r); fflush(g_logf); }
        if (inl) {   // what Dobby wrote over the entry and what it copied into the trampoline (depth 2: do not follow jumps)
            DiagCodeAddr("entry after DobbyHook", g_clearTarget, 2);
            DiagCodeAddr("Dobby trampoline", (const void*)g_origClear, 2);
        }
    }
    if (!inl) {
        if (!VirtualProtect(&vt[VT_CLEAR_DSV], sizeof(void*), PAGE_READWRITE, &old)) { if (g_logf) { fprintf(g_logf, "postfx: VirtualProtect failed\n"); fflush(g_logf); } return; }
        g_origClear = (ClearDsvFn)vt[VT_CLEAR_DSV];
        vt[VT_CLEAR_DSV] = (void*)ClearDsvHook;
        VirtualProtect(&vt[VT_CLEAR_DSV], sizeof(void*), old, &old);
        if (g_logf) { fprintf(g_logf, "postfx: ClearDepthStencilView hooked via vtable (vtable %p, orig %p)\n", (void*)vt, (void*)g_origClear); fflush(g_logf); }
    }
}
// current content of vtable slot 53 (diagnostics: does the runtime put the same function back?)
static void* CurClearEntry(uint32_t ctx) {
    void** vt;
    if (!ctx || IsBadReadPtr((void*)(uintptr_t)ctx, 4)) return NULL;
    vt = *(void***)(uintptr_t)ctx;
    if (!vt || IsBadReadPtr(&vt[VT_CLEAR_DSV], 4)) return NULL;
    return vt[VT_CLEAR_DSV];
}


static void Diag(const char* fmt, ...) {
    static int n = 0;
    va_list ap;
    if (!g_logf || n >= 40 || (g_frames % 120) != 1) return;
    n++;
    va_start(ap, fmt); vfprintf(g_logf, fmt, ap); va_end(ap);
    fputc('\n', g_logf); fflush(g_logf);
}

static BOOL Rd32(uintptr_t addr, uint32_t* out) {
    if (!addr || IsBadReadPtr((const void*)addr, 4)) return FALSE;
    *out = *(volatile const uint32_t*)addr;
    return TRUE;
}

static void Key(int vk, int* prev, int* edge) {
    int down = (GetAsyncKeyState(vk) & 0x8000) != 0;
    *edge = down && !*prev;
    *prev = down;
}

static int ReadProjection(PfxCamera* cam) {
    uint32_t camMgr = 0;
    const float* m;
    if (!Rd32((uintptr_t)IdaAddrToRuntime(ADDR_CAMMGR_VAR), &camMgr) || !camMgr) { Diag("postfx: camera manager unreadable"); return 0; }
    m = (const float*)(uintptr_t)(camMgr + CAM_OFF_PROJ);
    if (IsBadReadPtr(m, 64)) { Diag("postfx: projection unreadable (cam=%08x)", camMgr); return 0; }
    cam->m00 = m[0]; cam->m11 = m[5]; cam->m22 = m[10]; cam->m32 = m[14];
    Diag("postfx: cam=%08x proj m00=%g m11=%g m22=%g m32=%g", camMgr, m[0], m[5], m[10], m[14]);
    if (!(cam->m00 > 0.05f && cam->m00 < 50.f && cam->m11 > 0.05f && cam->m11 < 50.f)) return 0;
    if (!(fabsf(cam->m32) > 1e-6f) || !(fabsf(cam->m22) < 2.0f)) return 0;   // forward (m32<0) or reversed (m32>0) Z
    return 1;
}

static void FreezeFrame(void);
static void DoAp(const char* line); static volatile int g_apOn, g_apReset = 1;   // autopilot (see "speed + autopilot")
static void ApKeys(void);                                                         // autopilot keys (keys.txt)
static void DoDump(const char* name);
// ---- yaw string: translucent overlay layer ----------------------------------------------------------------
// Avion.Panel.DrawYawstring (FUN_006face8) draws the yaw string after the cockpit depth clear with the engine's global
// "depth disabled" state (*[0x793008]: DepthEnable = FALSE, so no depth test and no depth write), alpha blended over
// whatever is behind it. It leaves no depth, and it is translucent: its soft edges are mostly the world behind it.
// Whatever depth rule the postfx uses, a pixel that is part string, part world gets one treatment for both, e.g. the
// world part of the edges loses its haze below the horizon and the string looks thicker there.
// So the string is handled as a layer: both calls of FUN_00717304 (0x6fb543 and 0x6fb673, `CALL rel32`) go through
// YawDraw, which runs the original draw unchanged and then draws the string again into two private targets cleared to
// black and to white. The final pass gets C = ovB + (1 - a) * W, a = 1 - (ovW - ovB), and grades the string and the
// world behind it separately.
#define FN_YAW_DRAW 0x717304
#define YAW_CALL1 0x6fb543
#define YAW_CALL2 0x6fb673
#define REL(p) do { if (p) { (p)->lpVtbl->Release(p); (p) = NULL; } } while (0)
// With MSAA on (Windows setups usually; MSAACount in Setup.ini) the game's colour target and depth buffer are multisampled. The
// string is then drawn into multisampled targets of the same sample count and quality (they are bound together with the game's
// depth view, which must match) and resolved into the single-sampled textures the final pass reads, like the scene colour itself.
// The layer formula is linear, so resolving (averaging the samples) keeps it exact at the string's antialiased edges.
typedef struct { ID3D11Texture2D* tex; ID3D11RenderTargetView* rtv; ID3D11ShaderResourceView* srv; ID3D11Texture2D* msTex; ID3D11RenderTargetView* msRtv; } OvTarget;
static OvTarget g_ov[2];               // 0 = black, 1 = white
static UINT g_ovW = 0, g_ovH = 0, g_ovSamples = 0, g_ovQuality = 0;
static int g_ovDrawn = 0;              // set by YawDraw, consumed by HudPre
static int g_yawState = 0;             // 1 = call sites patched, <0 = unexpected code
static volatile int g_yawLayer = 1;    // debug: cmd yawlayer on|off

static void OvRelease(void) { int i; for (i = 0; i < 2; i++) { REL(g_ov[i].msRtv); REL(g_ov[i].msTex); REL(g_ov[i].srv); REL(g_ov[i].rtv); REL(g_ov[i].tex); } g_ovW = g_ovH = g_ovSamples = g_ovQuality = 0; }
static int OvEnsure(ID3D11Device* dev, UINT w, UINT h, DXGI_SAMPLE_DESC sd) {
    D3D11_TEXTURE2D_DESC d;
    int i;
    static UINT bad[4];                                          // shape that could not be created: not again every frame
    if (g_ov[0].tex && g_ovW == w && g_ovH == h && g_ovSamples == sd.Count && g_ovQuality == sd.Quality) return 1;
    if (bad[0] == w && bad[1] == h && bad[2] == sd.Count && bad[3] == sd.Quality) return 0;
    bad[0] = w; bad[1] = h; bad[2] = sd.Count; bad[3] = sd.Quality;            // cleared below on success
    OvRelease();
    memset(&d, 0, sizeof d);
    d.Width = w; d.Height = h; d.MipLevels = 1; d.ArraySize = 1; d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    for (i = 0; i < 2; i++) {
        if (FAILED(ID3D11Device_CreateTexture2D(dev, &d, NULL, &g_ov[i].tex)) ||
            FAILED(ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource*)g_ov[i].tex, NULL, &g_ov[i].rtv)) ||
            FAILED(ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource*)g_ov[i].tex, NULL, &g_ov[i].srv))) { OvRelease(); return 0; }
    }
    if (sd.Count > 1) {
        d.SampleDesc = sd; d.BindFlags = D3D11_BIND_RENDER_TARGET;
        for (i = 0; i < 2; i++) {
            if (FAILED(ID3D11Device_CreateTexture2D(dev, &d, NULL, &g_ov[i].msTex)) ||
                FAILED(ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource*)g_ov[i].msTex, NULL, &g_ov[i].msRtv))) {
                if (g_logf) { fprintf(g_logf, "postfx: yaw string layer: no %ux%u target with %u samples (quality %u)\n", w, h, sd.Count, sd.Quality); fflush(g_logf); }
                OvRelease(); return 0;
            }
        }
    }
    g_ovW = w; g_ovH = h; g_ovSamples = sd.Count; g_ovQuality = sd.Quality; memset(bad, 0, sizeof bad);
    if (g_logf) { fprintf(g_logf, "postfx: yaw string layer targets %ux%u, %u samples\n", w, h, sd.Count); fflush(g_logf); }
    return 1;
}

// ---- one D3D11 device per flight ------------------------------------------------------------------------------
// The game destroys its device at the end of a flight and creates a new one for the next ("Destroying DirectX 11 framework" /
// "Created D3D11 Device" in Logs\Logfile.txt). Everything we create (effect core, yaw string layer, world depth copy) belongs to
// one device; used with the next flight's context, native D3D11 crashed in the next draw ("Draw thermals: Access violation in
// d3d11.dll", the game shut down; DXVK tolerated it). So: when the game's device is not the one our objects were made on, they are
// all released and made again on demand. Our objects hold references to the old device, so the new one never has its address.
static ID3D11Device* g_objDev = NULL;      // device of our objects (not referenced; only compared)
static void DssCloneRelease(void);
static int DeviceCheck(ID3D11Device* dev) {   // render thread; 1 = changed (everything released)
    if (!dev || dev == g_objDev) return 0;
    if (!g_objDev) { g_objDev = dev; return 0; }
    if (g_logf) { fprintf(g_logf, "postfx: new D3D11 device %p (was %p): our objects released, made again\n", (void*)dev, (void*)g_objDev); fflush(g_logf); }
    if (g_core) { PfxCore_Destroy(g_core); g_core = NULL; }
    OvRelease(); g_ovDrawn = 0; DssCloneRelease();
    if (g_worldCopy) { ID3D11Texture2D_Release(g_worldCopy); g_worldCopy = NULL; }
    g_mainDepth = NULL; g_worldValid = 0; g_clearsThisFrame = 0; g_copiesThisFrame = 0;
    g_objDev = dev;
    return 1;
}

static uint32_t DelphiCall(uintptr_t fn, uint32_t a, uint32_t d, uint32_t c);
// Called instead of FUN_00717304 (Delphi register convention: object in EAX = regparm(1)).
static void __attribute__((regparm(1), used, noinline)) YawDraw(uint32_t obj) {
    uintptr_t fn = (uintptr_t)IdaAddrToRuntime(FN_YAW_DRAW);
    uint32_t ctxp = 0;
    ID3D11DeviceContext* x;
    ID3D11RenderTargetView* rtv[8] = { 0 };
    ID3D11DepthStencilView* dsv = NULL;
    ID3D11Device* dev = NULL;
    ID3D11Resource* res = NULL;
    D3D11_TEXTURE2D_DESC cd;
    int i;

    DelphiCall(fn, obj, 0, 0);                                   // the game's own draw, unchanged
    if (!g_yawLayer || !g_enabled || g_dead || !Rd32((uintptr_t)IdaAddrToRuntime(ADDR_CONTEXT_VAR), &ctxp) || !ctxp) return;
    x = (ID3D11DeviceContext*)(uintptr_t)ctxp;
    ID3D11DeviceContext_OMGetRenderTargets(x, 8, rtv, &dsv);
    if (rtv[0]) {
        ID3D11RenderTargetView_GetResource(rtv[0], &res);
        if (res) {
            ID3D11Texture2D_GetDesc((ID3D11Texture2D*)res, &cd);
            ID3D11DeviceContext_GetDevice(x, &dev);
            if (dev) DeviceCheck(dev);
            if (dev && OvEnsure(dev, cd.Width, cd.Height, cd.SampleDesc)) {
                static const FLOAT clr[2][4] = { { 0, 0, 0, 0 }, { 1, 1, 1, 1 } };
                for (i = 0; i < 2; i++) {
                    ID3D11RenderTargetView* t = g_ov[i].msRtv ? g_ov[i].msRtv : g_ov[i].rtv;
                    ID3D11DeviceContext_ClearRenderTargetView(x, t, clr[i]);
                    ID3D11DeviceContext_OMSetRenderTargets(x, 1, &t, dsv);
                    DelphiCall(fn, obj, 0, 0);
                    if (g_ov[i].msTex) ID3D11DeviceContext_ResolveSubresource(x, (ID3D11Resource*)g_ov[i].tex, 0, (ID3D11Resource*)g_ov[i].msTex, 0, DXGI_FORMAT_R8G8B8A8_UNORM);
                }
                ID3D11DeviceContext_OMSetRenderTargets(x, 8, rtv, dsv);
                g_ovDrawn = 1;
            }
            REL(dev);
            ID3D11Resource_Release(res);
        }
    }
    for (i = 0; i < 8; i++) REL(rtv[i]);
    REL(dsv);
}

static int YawPatchCall(uintptr_t ida) {
    uint8_t* a = (uint8_t*)IdaAddrToRuntime(ida);
    uintptr_t orig = (uintptr_t)IdaAddrToRuntime(FN_YAW_DRAW);
    int32_t rel;
    DWORD old;
    if (IsBadReadPtr(a, 5) || a[0] != 0xE8 || (uintptr_t)(a + 5) + *(int32_t*)(a + 1) != orig) return 0;
    rel = (int32_t)((uintptr_t)YawDraw - (uintptr_t)(a + 5));
    if (!VirtualProtect(a, 5, PAGE_EXECUTE_READWRITE, &old)) return 0;
    *(int32_t*)(a + 1) = rel;
    VirtualProtect(a, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), a, 5);
    return 1;
}
// ---- translucent cockpit parts: no depth ------------------------------------------------------------------------
// The model draw FUN_00772688 draws a model's opaque parts, then (local pass = 1, from 0x772929) its translucent parts (material
// alpha < 1, part+0x144) with the alpha blend state but the depth state unchanged: in the cockpit pass that is the default state
// with depth writes on. So glass like the clear-view window ("DV Panel", alpha 0.2) and the PDA glass write cockpit depth, the
// final pass takes the landscape seen through them for cockpit interior and grades it without haze, sky and AO. In the cockpit
// pass (after the cockpit depth clear) and while the effect is on, their loop runs with a copy of the bound depth state without
// depth writes (the depth test stays: glass behind cockpit parts stays hidden); the game's state is put back when the function
// returns (0x772e85). Not in the world pass: there a canopy without depth would let clouds drawn later appear in front of it.
// Only for the glider's own geometry (Discus2aIE.c3d etc.: canopy, clear-view window, PDA glass), drawn through the wrapper
// FUN_00762104 (return address 0x762126). The instruments are separate models (Gauges\*.c3d) whose "Glass" part (alpha 0.1)
// must keep writing depth: the panel drawn after them relies on it, without it the panel covered the dials (only the needles
// stayed in front).
#define ADDR_MODEL_TRANSLUCENT 0x772929
#define ADDR_MODEL_DRAW_EXIT   0x772e85
#define ADDR_GEOMETRY_DRAW_RET 0x762126   // FUN_00762104: geometry->model (+8) through FUN_00772688
typedef struct { ID3D11DepthStencilState* src; ID3D11DepthStencilState* noWrite; } DssClone;
static DssClone g_dssClone[8]; static int g_nDssClone;
static ID3D11DepthStencilState* g_dssSaved; static UINT g_dssSavedRef; static int g_dssSwapped;
static void DssCloneRelease(void) { int i; for (i = 0; i < g_nDssClone; i++) { REL(g_dssClone[i].noWrite); REL(g_dssClone[i].src); } g_nDssClone = 0; }
static void TranslucentPre(void* address, DobbyRegisterContext* rc) {
    uint32_t ctxp = 0; ID3D11DeviceContext* x; ID3D11DepthStencilState* cur = NULL; ID3D11DepthStencilState* nw = NULL; UINT ref = 0; int i;
    (void)address;
    if (g_dssSwapped || !g_enabled || g_dead || g_clearsThisFrame < 2) return;       // cockpit pass only (2nd clear of the main depth)
    {   uint32_t ret = 0;                                                           // FUN_00772688 has an EBP frame: [ebp+4] = its caller
        if (!Rd32(rc->general.regs.ebp + 4, &ret) || ret != (uint32_t)(uintptr_t)IdaAddrToRuntime(ADDR_GEOMETRY_DRAW_RET)) return; }
    if (!Rd32((uintptr_t)IdaAddrToRuntime(ADDR_CONTEXT_VAR), &ctxp) || !ctxp) return;
    x = (ID3D11DeviceContext*)(uintptr_t)ctxp;
    ID3D11DeviceContext_OMGetDepthStencilState(x, &cur, &ref);
    if (!cur) return;
    for (i = 0; i < g_nDssClone && !nw; i++) if (g_dssClone[i].src == cur) nw = g_dssClone[i].noWrite;
    if (!nw && i == g_nDssClone) {
        D3D11_DEPTH_STENCIL_DESC dd; ID3D11Device* dev = NULL;
        ID3D11DepthStencilState_GetDesc(cur, &dd);
        if (dd.DepthEnable && dd.DepthWriteMask != D3D11_DEPTH_WRITE_MASK_ZERO && g_nDssClone < 8) {
            ID3D11DeviceContext_GetDevice(x, &dev);
            dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
            if (dev && SUCCEEDED(ID3D11Device_CreateDepthStencilState(dev, &dd, &nw))) {
                ID3D11DepthStencilState_AddRef(cur);
                g_dssClone[g_nDssClone].src = cur; g_dssClone[g_nDssClone].noWrite = nw; g_nDssClone++;
                if (g_logf) { fprintf(g_logf, "postfx: translucent cockpit parts: depth state %p without depth writes\n", (void*)cur); fflush(g_logf); }
            }
            REL(dev);
        }
    }
    if (!nw) { ID3D11DepthStencilState_Release(cur); return; }                    // depth writes off already, or no copy
    g_dssSaved = cur; g_dssSavedRef = ref; g_dssSwapped = 1;                        // keeps the reference from OMGet
    ID3D11DeviceContext_OMSetDepthStencilState(x, nw, ref);
}
static void ModelDrawExitPre(void* address, DobbyRegisterContext* rc) {
    uint32_t ctxp = 0;
    (void)address; (void)rc;
    if (!g_dssSwapped) return;
    if (Rd32((uintptr_t)IdaAddrToRuntime(ADDR_CONTEXT_VAR), &ctxp) && ctxp)
        ID3D11DeviceContext_OMSetDepthStencilState((ID3D11DeviceContext*)(uintptr_t)ctxp, g_dssSaved, g_dssSavedRef);
    REL(g_dssSaved); g_dssSwapped = 0;
}
static int g_translucentHooks;
static void YawInstall(void) {
    if (g_yawState) return;
    if (!g_translucentHooks) {
        const uint8_t* a = (const uint8_t*)IdaAddrToRuntime(ADDR_MODEL_TRANSLUCENT); const uint8_t* e = (const uint8_t*)IdaAddrToRuntime(ADDR_MODEL_DRAW_EXIT);
        int r1 = -9, r2 = -9;
        // expected code: push -1; mov eax,[0x793580] ... / pop edi; pop esi; pop ebx; mov esp,ebp; pop ebp; ret 0xc
        if (!IsBadReadPtr(a, 7) && !IsBadReadPtr(e, 9) && a[0] == 0x6A && a[1] == 0xFF && a[2] == 0xA1 && !memcmp(e, "\x5F\x5E\x5B\x8B\xE5\x5D\xC2\x0C\x00", 9)) {
            r1 = DobbyInstrument((void*)a, TranslucentPre);
            r2 = DobbyInstrument((void*)e, ModelDrawExitPre);
        }
        g_translucentHooks = 1;
        if (g_logf) { fprintf(g_logf, "postfx: translucent cockpit parts without depth writes: hooks %d %d (0 = ok)\n", r1, r2); fflush(g_logf); }
    }
    g_yawState = (YawPatchCall(YAW_CALL1) & YawPatchCall(YAW_CALL2)) ? 1 : -1;
    if (g_logf) { fprintf(g_logf, "postfx: yaw string overlay layer %s\n", g_yawState == 1 ? "installed" : "NOT installed (unexpected code)"); fflush(g_logf); }
}

static void GotoApply(void); static volatile int g_gotoPending;
static void HudPre(void* address, DobbyRegisterContext* rc) {
    static int kF8, kF9, kF10;
    int e8, e9, e10;
    uint32_t dev = 0, ctx = 0, p1 = 0, mgr = 0, idx = 0, arr = 0, item = 0, color = 0, depth = 0, rtv = 0;
    PfxCamera cam;
    (void)address; (void)rc;

    int ovDrawn = g_ovDrawn;
    g_ovDrawn = 0;
    if (!g_fpHudSeen) { g_fpHud = PNow(); g_fpHudSeen = 1; }
    g_hudTicks++;                                               // (cloud budget frames)
    if (!g_renderTid) g_renderTid = GetCurrentThreadId();
    g_mcIn = 0;                                                 // (MiddleClouds GdiFlush skip: never past the frame)
    if (g_dead) return;
    g_frames++;
    FreezeFrame();                       // Ctrl+Shift+F freeze toggle, pending `att` (main thread)
#ifdef ENABLE_AGSTREAM
    { void AgStream_FrameTick(void); AgStream_FrameTick(); }
#endif

    Key(VK_F8, &kF8, &e8); Key(VK_F9, &kF9, &e9); Key(VK_F10, &kF10, &e10);
    if (e9) { g_enabled = !g_enabled; DBGLOG("postfx: %s", g_enabled ? "on" : "off"); if (g_logf) { fprintf(g_logf, "postfx: %s\n", g_enabled ? "on" : "off"); fflush(g_logf); } }
    // live parameters for the terrain shader + atmosphere read-back: independent of F9 and of the lookups below
    FxFrame();
    if (!g_enabled) return;

    if (!Rd32((uintptr_t)IdaAddrToRuntime(ADDR_DEVICE_VAR), &dev) || !dev) { Diag("postfx: no device"); return; }
    if (!Rd32((uintptr_t)IdaAddrToRuntime(ADDR_CONTEXT_VAR), &ctx) || !ctx) { Diag("postfx: no context"); return; }
    DeviceCheck((ID3D11Device*)(uintptr_t)dev);
    YawInstall();

    if (!Rd32((uintptr_t)IdaAddrToRuntime(ADDR_SWAPMGR_PTR), &p1) || !Rd32(p1, &mgr) || !mgr) { Diag("postfx: no swap manager (p1=%08x)", p1); return; }
    if (!Rd32(mgr + MGR_OFF_INDEX, &idx) || !Rd32(mgr + MGR_OFF_ITEMS, &arr) || !arr) { Diag("postfx: manager layout (mgr=%08x)", mgr); return; }
    if (!Rd32(arr + idx * 4, &item) || !item) { Diag("postfx: no item (arr=%08x idx=%u)", arr, idx); return; }
    if (!Rd32(item + ITEM_OFF_COLOR, &color) || !Rd32(item + ITEM_OFF_DEPTH, &depth) || !Rd32(item + ITEM_OFF_RTV, &rtv)) return;
    if (!g_presentHooked) { uint32_t sc = 0; if (Rd32(item + 0x14, &sc) && sc) HookPresent((void*)(uintptr_t)sc); }
    Diag("postfx: dev=%08x ctx=%08x item=%08x color=%08x depth=%08x rtv=%08x", dev, ctx, item, color, depth, rtv);
    if (!color || !depth || !rtv) return;
    g_mainDepth = (ID3D11Texture2D*)(uintptr_t)depth;
    HookClear((ID3D11DeviceContext*)(uintptr_t)ctx);
    {   static int cbHooked; void** vt = *(void***)(uintptr_t)dev;
        if (!cbHooked) { int r = -1; cbHooked = 1;
            if (!IsWine() && !Chpe_IsNativeCode(vt[3])) r = DobbyHook(vt[3], (dobby_dummy_func_t)CreateBufferHook, (dobby_dummy_func_t*)&g_origCreateBuffer);
            if (r == 0 && g_origCreateBuffer) { g_tbRetVb = (uintptr_t)IdaAddrToRuntime(0x0075E04A); g_tbRetIb = (uintptr_t)IdaAddrToRuntime(0x0075E09D); }
            if (g_logf) { fprintf(g_logf, "postfx: terrain buffer recycling %s\n", g_tbRetVb ? "on" : "off (CreateBuffer not hooked)"); fflush(g_logf); } } }
    if (g_diag) HookDraws((ID3D11DeviceContext*)(uintptr_t)ctx);
    if (!ReadProjection(&cam)) { Diag("postfx: projection rejected"); return; }
    cam.time = (float)(GetTickCount() % 3600000u) / 1000.0f;
    memset(cam.view, 0, sizeof cam.view);
    cam.camPos[0] = cam.camPos[1] = cam.camPos[2] = cam.camPos[3] = 0;
    if (g_atmo.valid && g_frames - g_atmo.frame < 10) {
        memcpy(cam.view, g_atmo.view, sizeof cam.view);
        memcpy(cam.camPos, g_atmo.camPos, 12); cam.camPos[3] = 1.0f;
        memcpy(cam.fog, g_atmo.fog, 16); memcpy(cam.sunDir, g_atmo.sun, 12); cam.sunDir[3] = 0;
        memcpy(cam.sunColor, g_atmo.sunColor, 16); memcpy(cam.amb, g_atmo.amb, 16);
    }

    if (!g_core) {
        char hlsl[MAX_PATH];
        _snprintf(hlsl, sizeof hlsl, "%s\\postfx.hlsl", g_dir);
        g_core = PfxCore_Create((ID3D11Device*)(uintptr_t)dev, hlsl);
        if (!g_core) { g_dead = 1; return; }
    }
    if (e8) PfxCore_RequestReload(g_core);
    if (g_shot[0]) { PfxCore_RequestCapture(g_core, g_shot); g_shot[0] = 0; }
    if (e10 || g_frames == 600) {      // F10, or automatically once ~10 s after start (diagnostics)
        char path[MAX_PATH];
        _snprintf(path, sizeof path, "%s\\capture.bin", g_dir);
        PfxCore_RequestCapture(g_core, path);
    }

    {   // diagnostics: log every change of the per-frame inputs (engine atmosphere valid? depth clears / world copies per frame)
        static int lastOk = -1, budget = 400; static unsigned lastCopies = 99, lastClears = 99;
        int ok = (g_atmo.valid && g_frames - g_atmo.frame < 10);
        if (g_logf && budget > 0 && (ok != lastOk || g_copiesThisFrame != lastCopies || g_clearsThisFrame != lastClears)) {
            budget--;
            fprintf(g_logf, "postfx: frame %u atmoOk=%d (age %u) clears=%u copies=%u worldValid=%u\n", g_frames, ok, g_frames - g_atmo.frame, g_clearsThisFrame, g_copiesThisFrame, g_worldValid);
            fflush(g_logf);
        }
        lastOk = ok; lastCopies = g_copiesThisFrame; lastClears = g_clearsThisFrame;
    }
    PfxCore_SetOverlay(g_core, ovDrawn ? g_ov[0].srv : NULL, ovDrawn ? g_ov[1].srv : NULL);
    if (PfxCore_Run(g_core, (ID3D11DeviceContext*)(uintptr_t)ctx, (ID3D11Texture2D*)(uintptr_t)color,
                    (ID3D11RenderTargetView*)(uintptr_t)rtv, (ID3D11Texture2D*)(uintptr_t)depth,
                    (g_worldCopy && g_worldValid && g_copiesThisFrame >= 2) ? g_worldCopy : NULL, &cam)) {   // 1 clear/frame (external view, no cockpit pass): the copy is last frame's depth, the live depth already is the world
        g_fails = 0;
        if (g_logf && (g_frames % 300) == 2) { fprintf(g_logf, "postfx: frame %u: %u clears, %u world copies, clearCalls %u, vt53 %p (hooked target %p)\n", g_frames, g_clearsThisFrame, g_copiesThisFrame, g_clearCalls, CurClearEntry(ctx), g_clearTarget); fflush(g_logf); }
    } else if (++g_fails > 600) {
        g_dead = 1;     // e.g. unsupported formats: stop trying, the game keeps running unmodified
        if (g_logf) { fprintf(g_logf, "postfx: giving up after repeated failures\n"); fflush(g_logf); }
    }
    g_worldValid = 0; g_clearsThisFrame = 0; g_copiesThisFrame = 0;
}


// ---- remote control (for automated testing) ---------------------------------------------------------------
// A thread inside the game polls <exedir>\postfx\cmd.txt once per 200 ms. Every line is a command, the file is
// deleted after it was read, results go to postfx.log. Clicks/keys are posted as window messages to the game
// window, so no macOS accessibility permission is needed.
//   windows                 list the game's windows (handle, title, client size, screen position)
//   click X Y               left click at client coordinates (of the main window)
//   key NAME|0xVK [n]       key press (NAME: enter esc space tab up down left right f1..f12 a..z 0..9), n times
//   keydown/keyup NAME      hold / release (e.g. for camera or controls)
//   post on|off             post-processing on/off
//   yawlayer on|off         debug: the yaw string overlay layer (extra draws for the final pass) on/off
//   freeze on|off|toggle    stop / restart the glider's physics without pausing (hotkey Ctrl+Shift+F); move/att still work
//   att [PITCH ROLL YAW]    print / set the glider's attitude in degrees (yaw = compass heading of the nose, pitch = nose up,
//                           roll = right wing down); the velocity turns with the glider
//   dump [NAME]             append "NAME x y z pitch roll yaw" to postfx\positions.txt (hotkey Ctrl+Shift+D)
//   goto NAME | goto X Y Z [PITCH ROLL YAW]   absolute position (+ attitude); NAME = last line of that name in positions.txt
//   move DX DY DZ           offset the glider position (metres, x west, y north, z up)
//   speed KMH               set the indicated airspeed (direction through the air kept)
//   ap on [KMH] | off | straight [HDG] | circle BANK | speed KMH   autopilot (stick: pitch holds speed, bank holds heading /
//                           circle, + = right); hotkey Ctrl+Shift+A; keys 5-9, Shift+7/8/9 (keys.txt);  stick AIL ELE | stick off
//   wait MS                 pause the script
#include <ctype.h>
static HWND g_main = NULL;
#define ADDR_STATUS_TEXT 0x007D96A4      // Delphi AnsiString: current loading/status message of the game
static volatile int g_wantOff = 0;
static void RLog(const char* fmt, ...) {
    va_list ap;
    if (!g_logf) return;
    va_start(ap, fmt); vfprintf(g_logf, fmt, ap); va_end(ap);
    fputc('\n', g_logf); fflush(g_logf);
}
static BOOL CALLBACK EnumW(HWND h, LPARAM lp) {
    DWORD pid; char t[128]; RECT r; POINT o = {0, 0};
    GetWindowThreadProcessId(h, &pid);
    if (pid != GetCurrentProcessId() || !IsWindowVisible(h)) return TRUE;
    GetWindowTextA(h, t, sizeof t);
    GetClientRect(h, &r); ClientToScreen(h, &o);
    if (lp) RLog("window %p '%s' client %ldx%ld at screen %ld,%ld", (void*)h, t, r.right, r.bottom, o.x, o.y);
    if (strncmp(t, "Condor", 6) == 0 && r.right > 200) g_main = h;   // the big game/menu window
    return TRUE;
}
static int KeyVk(const char* n) {
    static const struct { const char* n; int vk; } t[] = {
        {"enter",VK_RETURN},{"esc",VK_ESCAPE},{"space",VK_SPACE},{"tab",VK_TAB},{"up",VK_UP},{"down",VK_DOWN},
        {"left",VK_LEFT},{"right",VK_RIGHT},{"pgup",VK_PRIOR},{"pgdn",VK_NEXT},{"home",VK_HOME},{"end",VK_END},
        {"pause",VK_PAUSE},{"back",VK_BACK},{"plus",VK_ADD},{"minus",VK_SUBTRACT}};
    unsigned i;
    if (n[0] == '0' && (n[1] == 'x' || n[1] == 'X')) return (int)strtol(n, NULL, 16);
    for (i = 0; i < sizeof t / sizeof t[0]; i++) if (!_stricmp(n, t[i].n)) return t[i].vk;
    if ((n[0] == 'f' || n[0] == 'F') && isdigit((unsigned char)n[1])) return VK_F1 + atoi(n + 1) - 1;
    if (n[1] == 0) return toupper((unsigned char)n[0]);
    return 0;
}
static void KeyMsg(int vk, int down) {
    UINT sc = MapVirtualKeyA(vk, 0);
    LPARAM lp = 1 | (sc << 16) | (down ? 0 : (3u << 30));
    HWND h = GetForegroundWindow(); DWORD pid = 0;
    if (h) GetWindowThreadProcessId(h, &pid);
    if (pid != GetCurrentProcessId()) h = g_main;
    PostMessageA(h, down ? WM_KEYDOWN : WM_KEYUP, (WPARAM)vk, lp);
}
static void DoClick(int x, int y) {
    HWND h = g_main, c;
    POINT p; LPARAM lp;
    if (!h) return;
    // deepest child window at that point
    p.x = x; p.y = y;
    for (;;) {
        c = ChildWindowFromPointEx(h, p, CWP_SKIPINVISIBLE | CWP_SKIPTRANSPARENT);
        if (!c || c == h) break;
        MapWindowPoints(h, c, &p, 1);
        h = c;
    }
    lp = MAKELPARAM(p.x, p.y);
    PostMessageA(h, WM_MOUSEMOVE, 0, lp);
    PostMessageA(h, WM_LBUTTONDOWN, MK_LBUTTON, lp);
    Sleep(60);
    PostMessageA(h, WM_LBUTTONUP, 0, lp);
    RLog("clicked %d,%d on window %p", x, y, (void*)h);
}


// ---- free camera ---------------------------------------------------------------------------------------------
// The camera manager (*(0x7D96F8)) holds the view matrix at +0x108 (D3DX, left handed) and its inverse at +0x148
// (rows: right, up, forward, position). World: z is up. We overwrite both right at the start of the scene pass.
#define ADDR_SCENE_DRAW 0x0073B59C
#define CAM_OFF_VIEW    0x108
#define CAM_OFF_WORLD   0x148
static volatile int g_camFree = 0;
static float g_camPos[3], g_camYaw = 0, g_camPitch = 0;      // yaw: degrees, 0 = world +y, clockwise seen from above; pitch: up positive
static volatile int g_camLatch = 0;                          // request: copy the engine camera into g_cam*

static void ScenePre(void* address, DobbyRegisterContext* rc) {
    uint32_t mgr = 0; float* view; float* world;
    (void)address; (void)rc;
    if (!g_camFree && !g_camLatch) return;
    if (!Rd32((uintptr_t)IdaAddrToRuntime(ADDR_CAMMGR_VAR), &mgr) || !mgr) return;
    view = (float*)(uintptr_t)(mgr + CAM_OFF_VIEW); world = (float*)(uintptr_t)(mgr + CAM_OFF_WORLD);
    if (IsBadReadPtr(view, 64) || IsBadReadPtr(world, 64) || IsBadWritePtr(view, 64) || IsBadWritePtr(world, 64)) return;
    if (g_camLatch) {       // read pos/orientation from the engine's own world matrix
        float fx = world[8], fy = world[9], fz = world[10];
        g_camPos[0] = world[12]; g_camPos[1] = world[13]; g_camPos[2] = world[14];
        g_camPitch = asinf(fz) * 57.29578f; g_camYaw = atan2f(fx, fy) * 57.29578f;
        g_camLatch = 0;
        RLog("cam latched: pos %.1f %.1f %.1f yaw %.1f pitch %.1f", g_camPos[0], g_camPos[1], g_camPos[2], g_camYaw, g_camPitch);
        if (!g_camFree) return;
    }
    {
        float y = g_camYaw * 0.0174533f, t = g_camPitch * 0.0174533f;
        float f[3] = { sinf(y) * cosf(t), cosf(y) * cosf(t), sinf(t) };
        float r[3] = { f[1], -f[0], 0 };                 // up0 x forward, up0 = (0,0,1)
        float rl = sqrtf(r[0] * r[0] + r[1] * r[1]), u[3]; int i;
        if (rl < 1e-6f) { r[0] = 1; r[1] = 0; rl = 1; }
        r[0] /= rl; r[1] /= rl;
        u[0] = f[1] * r[2] - f[2] * r[1]; u[1] = f[2] * r[0] - f[0] * r[2]; u[2] = f[0] * r[1] - f[1] * r[0];
        for (i = 0; i < 3; i++) {
            world[i] = r[i]; world[4 + i] = u[i]; world[8 + i] = f[i]; world[12 + i] = g_camPos[i];
            view[i * 4 + 0] = r[i]; view[i * 4 + 1] = u[i]; view[i * 4 + 2] = f[i]; view[i * 4 + 3] = 0;
        }
        view[12] = -(g_camPos[0] * r[0] + g_camPos[1] * r[1] + g_camPos[2] * r[2]);
        view[13] = -(g_camPos[0] * u[0] + g_camPos[1] * u[1] + g_camPos[2] * u[2]);
        view[14] = -(g_camPos[0] * f[0] + g_camPos[1] * f[1] + g_camPos[2] * f[2]);
        view[15] = 1; world[3] = world[7] = world[11] = 0; world[15] = 1;
    }
}

// peek/poke: EXPR = [*]ADDR[+OFF]; ADDR hex, "i:" prefix = Condor.exe (IDA/Ghidra) address; leading '*' = read the 32 bit
// value at ADDR first (follow a pointer), then add OFF.
static uintptr_t ResolveExpr(const char* e) {
    uintptr_t base; int deref = 0; unsigned long off = 0; const char* plus;
    if (*e == '*') { deref = 1; e++; }
    if (e[0] == 'i' && e[1] == ':') { e += 2; base = (uintptr_t)IdaAddrToRuntime((uintptr_t)strtoul(e, NULL, 16)); }
    else base = (uintptr_t)strtoul(e, NULL, 16);
    plus = strchr(e, '+'); if (plus) off = strtoul(plus + 1, NULL, 16);
    if (deref) { uint32_t v = 0; if (!Rd32(base, &v)) return 0; base = v; }
    return base + off;
}
static void DoPeek(const char* expr, int len) {
    uintptr_t a = ResolveExpr(expr); int i;
    if (!a || len < 4 || len > 4096 || IsBadReadPtr((void*)a, len)) { RLog("peek %s: unreadable (%p)", expr, (void*)a); return; }
    RLog("peek %s = %p", expr, (void*)a);
    for (i = 0; i < len; i += 16) {
        const float* f = (const float*)(a + i); const uint32_t* u = (const uint32_t*)(a + i);
        int n = (len - i >= 16) ? 4 : (len - i) / 4;
        char line[200]; int o = _snprintf(line, sizeof line, "  +%03x:", i), k;
        for (k = 0; k < n; k++) {
            float v = f[k];
            if (u[k] != 0 && fabsf(v) > 1e-6f && fabsf(v) < 1e7f) o += _snprintf(line + o, sizeof line - o, " %12.5g", v);
            else o += _snprintf(line + o, sizeof line - o, " %12s", u[k] ? "." : "0");
            o += _snprintf(line + o, sizeof line - o, "(%08x)", u[k]);
        }
        RLog("%s", line);
    }
}
static void DoPoke(const char* expr, float v) {
    uintptr_t a = ResolveExpr(expr);
    if (!a || IsBadWritePtr((void*)a, 4)) { RLog("poke %s: not writable", expr); return; }
    *(volatile float*)a = v; RLog("poke %s = %g", expr, v);
}

// move DX DY DZ: offset the glider's world position (doubles at obj+0x6d8/0x6e0/0x6e8, integrated by FUN_00706988).
static void DoMove(double dx, double dy, double dz) {
    uint32_t pp = 0, obj = 0; double* p; double d[3]; d[0] = dx; d[1] = dy; d[2] = dz;
    if (!Rd32((uintptr_t)IdaAddrToRuntime(0x792a64), &pp) || !pp || !Rd32(pp, &obj) || !obj) { RLog("move: no glider object"); return; }
    p = (double*)(obj + 0x6d8);
    if (IsBadWritePtr(p, 24)) { RLog("move: bad ptr"); return; }
    p[0] += d[0]; p[1] += d[1]; p[2] += d[2];
    RLog("move: obj %08x pos now %.2f %.2f %.2f", obj, p[0], p[1], p[2]);
}

// ---- freeze + attitude ------------------------------------------------------------------------------------------
// Avion update (0x6F921C, "Avion.Physics") calls the physics step FUN_00706988 (no arguments, uses the glider [[0x792a64]]).
// It integrates position (doubles +0x6d8), velocity (floats +0x6f0) and the orientation matrix +0x5cc (4x4 floats, rows = nose,
// side, up in world axes x west / y north / z up; the world frame is mirrored, so a raised row-1 tip shows as a RIGHT bank [G]), then derives +0x60c (inverse, FUN_0047FA60) and +0x6c0 (position relative to
// the floating origin, FUN_0076107C). Frozen: we skip the step and only derive +0x60c / +0x6c0, like the game's own replay branch.
// So the glider stays where it is while the sim keeps running (no pause), and `move` / `att` place it freely.
#define FN_PHYSICS  0x00706988
#define FN_MAT_INV  0x0047FA60      // EAX = dst (+0x60c), EDX = src (+0x5cc)
#define FN_LS_POS   0x0076107C      // EAX = landscape, EDX = dst (+0x6c0), ECX = src (+0x6d8)
#define FN_MAT_QUAT 0x004B0018      // EAX = matrix (+0x5cc), EDX = quaternion (+0x6a4)
static volatile int g_freeze = 0;
static void (*g_origPhysics)(void);
static volatile int g_attPending = 0; static float g_attSet[3];      // pitch, roll, yaw (degrees), applied on the main thread
static uint32_t DelphiCall(uintptr_t fn, uint32_t a, uint32_t d, uint32_t c) {
    __asm__ volatile("call *%3" : "+a"(a), "+d"(d), "+c"(c) : "r"(fn) : "memory", "cc");
    return a;
}
static uint32_t GliderObj(void) {
    uint32_t pp = 0, obj = 0;
    if (!Rd32((uintptr_t)IdaAddrToRuntime(0x792a64), &pp) || !pp || !Rd32(pp, &obj) || !obj || IsBadWritePtr((void*)(uintptr_t)(obj + 0x5cc), 0x130)) return 0;
    return obj;
}
static uint32_t LandscapeObj(void) {
    uint32_t p = 0, w = 0, l = 0;
    if (!Rd32((uintptr_t)IdaAddrToRuntime(0x792fd0), &p) || !p || !Rd32(p, &w) || !w || !Rd32(w + 0x44, &l)) return 0;
    return l;
}
static void DeriveFromState(uint32_t o) {           // what the game computes from +0x5cc / +0x6d8 after a physics step
    uint32_t L = LandscapeObj();
    DelphiCall((uintptr_t)IdaAddrToRuntime(FN_MAT_INV), o + 0x60c, o + 0x5cc, 0);
    if (L) DelphiCall((uintptr_t)IdaAddrToRuntime(FN_LS_POS), L, o + 0x6c0, o + 0x6d8);
}
static void ApBeforePhysics(uint32_t o, int frozen);           // speed / autopilot (below)
static void PhysicsHook(void) {
    uint32_t o = GliderObj();
    if (o) ApBeforePhysics(o, g_freeze);
    if (!g_freeze) { double t = PNow(); g_origPhysics(); g_fpPhys += PNow() - t; return; }
    if (o) DeriveFromState(o);
}
// current attitude from the matrix rows (degrees): yaw = compass heading of the nose, pitch = nose up, roll = right wing down
static void AttGet(const float* m, float* pitch, float* roll, float* yaw) {
    const float *f = m, *r = m + 4; float th, ps, rl[3], ul[3];
    th = asinf(fmaxf(-1.0f, fminf(1.0f, f[2])));
    ps = atan2f(-f[0], f[1]);
    rl[0] = -cosf(ps); rl[1] = -sinf(ps); rl[2] = 0;
    ul[0] = sinf(th) * sinf(ps); ul[1] = -sinf(th) * cosf(ps); ul[2] = cosf(th);
    *pitch = th * 57.29578f; *yaw = ps * 57.29578f; if (*yaw < 0) *yaw += 360.0f;
    *roll = atan2f(r[0] * ul[0] + r[1] * ul[1] + r[2] * ul[2], r[0] * rl[0] + r[1] * rl[1] + r[2] * rl[2]) * 57.29578f;
}
static void AttApply(uint32_t o, float pitchD, float rollD, float yawD) {    // main thread
    float* m = (float*)(uintptr_t)(o + 0x5cc); float* v = (float*)(uintptr_t)(o + 0x6f0);
    float th = pitchD * 0.0174533f, ph = rollD * 0.0174533f, ps = yawD * 0.0174533f;
    float f[3], rl[3], ul[3], r[3], u[3], vb[3]; int i;
    for (i = 0; i < 3; i++) vb[i] = v[0] * m[i * 4] + v[1] * m[i * 4 + 1] + v[2] * m[i * 4 + 2];   // velocity in the old body frame
    f[0] = -sinf(ps) * cosf(th); f[1] = cosf(ps) * cosf(th); f[2] = sinf(th);
    rl[0] = -cosf(ps); rl[1] = -sinf(ps); rl[2] = 0;
    ul[0] = sinf(th) * sinf(ps); ul[1] = -sinf(th) * cosf(ps); ul[2] = cosf(th);
    for (i = 0; i < 3; i++) { r[i] = rl[i] * cosf(ph) + ul[i] * sinf(ph); u[i] = ul[i] * cosf(ph) - rl[i] * sinf(ph); }
    for (i = 0; i < 3; i++) { m[i] = f[i]; m[4 + i] = r[i]; m[8 + i] = u[i]; v[i] = vb[0] * f[i] + vb[1] * r[i] + vb[2] * u[i]; }
    m[3] = m[7] = m[11] = 0; m[12] = m[13] = m[14] = 0; m[15] = 1;
    DeriveFromState(o);
    DelphiCall((uintptr_t)IdaAddrToRuntime(FN_MAT_QUAT), o + 0x5cc, o + 0x6a4, 0);
}
int PostFx_Frozen(void) { return g_freeze; }                   // for the frame pacing statistics (agstream.c)
static void FreezeSet(int on) {
    g_freeze = on;
    RLog("freeze: %s (physics %s)", on ? "on" : "off", on ? "stopped, glider holds its place" : "running");
}
// once per frame on the main thread (HUD hook): hotkey Ctrl+Shift+F, pending attitude
static void FreezeFrame(void) {
    static int prev;
    int down = (GetAsyncKeyState('F') & 0x8000) && (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_SHIFT) & 0x8000);
    if (down && !prev) FreezeSet(!g_freeze);
    prev = down;
    {   static int prevD;
        int d = (GetAsyncKeyState('D') & 0x8000) && (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_SHIFT) & 0x8000);
        if (d && !prevD) DoDump(NULL);
        prevD = d; }
    {   static int prevA;                                         // Ctrl+Shift+A: autopilot on (straight, current speed) / off
        int d = (GetAsyncKeyState('A') & 0x8000) && (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_SHIFT) & 0x8000);
        if (d && !prevA) DoAp(g_apOn ? "ap off" : "ap on");
        prevA = d; }
    ApKeys();
    if (g_gotoPending) GotoApply();
    if (g_attPending) {
        uint32_t o = GliderObj(); float p, r, y;
        g_attPending = 0;
        if (!o) { RLog("att: no glider object"); return; }
        AttApply(o, g_attSet[0], g_attSet[1], g_attSet[2]); g_apReset = 1;
        AttGet((float*)(uintptr_t)(o + 0x5cc), &p, &r, &y);
        RLog("att: set pitch %.2f roll %.2f yaw %.2f%s", p, r, y, g_freeze ? "" : " (not frozen: physics continues from here)");
    }
}
static void DoAtt(const char* line) {
    float a[3]; uint32_t o = GliderObj();
    if (sscanf(line, "%*s %f %f %f", &a[0], &a[1], &a[2]) == 3) { memcpy(g_attSet, a, sizeof a); g_attPending = 1; return; }
    if (!o) { RLog("att: no glider object"); return; }
    {   float p, r, y; double* pos = (double*)(uintptr_t)(o + 0x6d8); float* v = (float*)(uintptr_t)(o + 0x6f0);
        AttGet((float*)(uintptr_t)(o + 0x5cc), &p, &r, &y);
        RLog("att: pitch %.2f roll %.2f yaw %.2f pos %.2f %.2f %.2f speed %.1f m/s frozen %d", p, r, y, pos[0], pos[1], pos[2],
             sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]), g_freeze); }
}

// ---- speed + autopilot ------------------------------------------------------------------------------------------
// Condor (RE): the forces of the physics step (0x7003D4, once per substep) read the cockpit stick object S = [[glider+0x9bc]+0x70]:
// S+0x61c aileron, S+0x620 elevator (final values -1..1, the elevator including trim; made each frame from the raw axes S+0x614 /
// S+0x618 by the stick update 0x70F4FC with the nonlinearity/ratio settings). After the step, Avion.ComputeCommands (0x6F8864)
// copies them to glider+0x880 for the cockpit animation. The glider: +0x720 wind at the glider (world), +0x72c true airspeed,
// +0x734 indicated airspeed (m/s, what the stick code and the ASI use), +0x6f0 velocity (world).
// So the autopilot writes S+0x61c / S+0x620 right before the physics step (all substeps use them; the stick in the cockpit moves
// with them). The next frame's stick update writes the real joystick again, so `ap off` hands back control at once. No rudder:
// Condor's auto-rudder (if on) does that. Runs on the game thread inside the physics hook; cmd.txt only sets the targets.
static volatile int   g_apMode;                                 // mode 0 = hold heading g_apHdg, 1 = constant bank g_apBank
static volatile float g_apHdg, g_apBank, g_apKmh;               // targets: heading (deg), bank (deg, + = right), IAS (km/h)
static volatile int   g_stickOn;                                // `stick` test mode (g_apReset: restart the controller state)
static volatile float g_stickSet[2];                             // `stick AIL ELE`
static volatile float g_speedSet = -1;                           // `speed KMH`, applied before the next physics step
static float g_apIe, g_apIv, g_apIb, g_apPrevP, g_apPrevR, g_apPrevY, g_apOut[2], g_apRate[3]; static LARGE_INTEGER g_apT;
static float g_apTurnRate;                                       // heading change (deg/s), smoothed, for the log
// Bank here is + = right wing down = -(AttGet roll): flown with AttGet roll +30 the heading went DOWN at 10 deg/s (= a coordinated
// 30 deg turn at 110 km/h), i.e. AttGet's + roll is a left bank (the world frame is mirrored). Heading = compass (checked against
// the track). Measured stick effects: aileron +0.3 for 1.5 s = bank +14 deg (right), elevator +0.3 for 1.5 s = nose up 14 deg.
#define AP_AIL_SIGN  1.0f
#define AP_ELE_SIGN  1.0f
static float Wrap180(float a) { while (a > 180) a -= 360; while (a < -180) a += 360; return a; }
static float Clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }
static float* StickObj(uint32_t o) {
    uint32_t c = 0, s = 0;
    if (!Rd32(o + 0x9bc, &c) || !c || !Rd32(c + 0x70, &s) || !s || IsBadWritePtr((void*)(uintptr_t)(s + 0x614), 0x10)) return NULL;
    return (float*)(uintptr_t)(s + 0x614);                       // [0] raw ail, [1] raw ele, [2] aileron, [3] elevator
}
static float IasKmh(uint32_t o) { return *(float*)(uintptr_t)(o + 0x734) * 3.6f; }
static void SpeedApply(uint32_t o) {                             // set the airspeed, keep the direction of flight relative to the air
    float* v = (float*)(uintptr_t)(o + 0x6f0); const float* w = (const float*)(uintptr_t)(o + 0x720);
    const float* m = (const float*)(uintptr_t)(o + 0x5cc);
    float tas = *(float*)(uintptr_t)(o + 0x72c), ias = *(float*)(uintptr_t)(o + 0x734), rel[3], n, k, t, was = IasKmh(o); int i;
    for (i = 0; i < 3; i++) rel[i] = v[i] - w[i];
    n = sqrtf(rel[0] * rel[0] + rel[1] * rel[1] + rel[2] * rel[2]);
    k = (ias > 5 && tas > 5) ? tas / ias : 1.0f;                 // indicated -> true at this height
    t = g_speedSet / 3.6f * k;
    for (i = 0; i < 3; i++) v[i] = w[i] + (n > 1 ? rel[i] / n : m[i]) * t;
    RLog("speed: %.0f -> %.0f km/h (indicated; true %.0f km/h)", was, g_speedSet, t * 3.6f);
    g_speedSet = -1; g_apReset = 1;
}
static void ApBeforePhysics(uint32_t o, int frozen) {
    float *st, p, r, y, dt, tp, e, ail, ele, bank, ias; LARGE_INTEGER now, fq; static DWORD lastLog;
    if (g_speedSet > 0) SpeedApply(o);
    if (frozen || (!g_apOn && !g_stickOn)) { g_apReset = 1; return; }
    if (!(st = StickObj(o))) return;
    if (g_stickOn) { st[2] = g_stickSet[0]; st[3] = g_stickSet[1]; return; }
    QueryPerformanceCounter(&now); QueryPerformanceFrequency(&fq);
    AttGet((float*)(uintptr_t)(o + 0x5cc), &p, &r, &y); r = -r;     // bank: + = right wing down
    ias = IasKmh(o);
    dt = (float)(now.QuadPart - g_apT.QuadPart) / (float)fq.QuadPart; g_apT = now;
    if (g_apReset || dt <= 0 || dt > 0.5f) {                     // (re)start: take over smoothly from the current stick / attitude
        g_apIe = st[3]; g_apIv = p; g_apIb = 0; g_apRate[0] = g_apRate[1] = g_apRate[2] = 0; g_apTurnRate = 0;
        g_apPrevP = p; g_apPrevR = r; g_apPrevY = y; g_apReset = 0; return;
    }
    if (dt < 1e-4f) return;
    {   float a = Clampf(dt / 0.08f, 0, 1);                       // rates from the attitude, lightly smoothed
        g_apRate[0] += (Wrap180(p - g_apPrevP) / dt - g_apRate[0]) * a;
        g_apRate[1] += (Wrap180(r - g_apPrevR) / dt - g_apRate[1]) * a;
        g_apTurnRate += (Wrap180(y - g_apPrevY) / dt - g_apTurnRate) * Clampf(dt / 1.0f, 0, 1);
        g_apPrevP = p; g_apPrevR = r; g_apPrevY = y; }
    // roll: bank target (heading hold: bank toward the heading, 1 deg per deg, at most 25), PID on bank. The integral (only near
    // the target, so a new bank target does not wind it up) takes out the steady error in turns (the glider's own roll tendency)
    bank = g_apMode == 1 ? g_apBank : Clampf(Wrap180(g_apHdg - y) * 1.0f, -25, 25);
    if (fabsf(bank - r) < 6) g_apIb = Clampf(g_apIb + 0.012f * (bank - r) * dt, -0.15f, 0.15f);
    ail = AP_AIL_SIGN * (0.03f * (bank - r) + g_apIb - 0.012f * g_apRate[1]);
    ail = Clampf(ail, -0.7f, 0.7f);
    // speed -> pitch target: too fast = nose up. The integral finds the glide pitch for this speed and bank.
    e = ias - g_apKmh;
    g_apIv = Clampf(g_apIv + 0.06f * e * dt, -30, 15);
    tp = Clampf(g_apIv + 0.3f * e, -35, 20);
    // pitch: PID on the pitch angle; the integral is the elevator trim
    g_apIe = Clampf(g_apIe + AP_ELE_SIGN * 0.04f * (tp - p) * dt, -0.9f, 0.9f);
    ele = g_apIe + AP_ELE_SIGN * (0.06f * (tp - p) - 0.03f * g_apRate[0]);
    ele = Clampf(ele, -0.9f, 0.9f);
    st[2] = ail; st[3] = ele; g_apOut[0] = ail; g_apOut[1] = ele;
    if (GetTickCount() - lastLog >= 2000) {
        lastLog = GetTickCount();
        RLog("ap: ias %.0f/%.0f km/h, pitch %.1f/%.1f, bank %.1f/%.1f, heading %.0f%s (turn %.1f deg/s), stick ail %.2f ele %.2f, alt %.0f m",
             ias, g_apKmh, p, tp, r, bank, y, g_apMode == 0 ? " (heading hold)" : " (bank hold)", g_apTurnRate, ail, ele, *(double*)(uintptr_t)(o + 0x6e8));
    }
}
// ap on [KMH] | off | straight [HDG] | circle BANK | speed KMH | (nothing: status);  stick AIL ELE | stick off;  speed KMH
static void DoAp(const char* line) {
    char c[16] = "", a[32] = ""; float v = 0; int n = sscanf(line, "%*s %15s %f", c, &v); uint32_t o = GliderObj();
    float p = 0, r = 0, y = 0;
    (void)a;
    if (o) { AttGet((float*)(uintptr_t)(o + 0x5cc), &p, &r, &y); r = -r; }     // bank + = right
    if (n < 1) {
        RLog("ap: %s, %s, speed %.0f km/h; now ias %.0f km/h, pitch %.1f, bank %.1f, heading %.0f, stick %.2f %.2f",
             g_apOn ? "on" : "off", g_apMode == 1 ? "circling" : "straight", g_apKmh, o ? IasKmh(o) : 0, p, r, y, g_apOut[0], g_apOut[1]);
        return;
    }
    if (!_stricmp(c, "off")) { g_apOn = 0; RLog("ap: off (the stick is yours)"); return; }
    if (!o) { RLog("ap: no glider object"); return; }
    if (!_stricmp(c, "on")) {
        g_apKmh = n >= 2 && v > 30 ? v : g_apOn ? g_apKmh : g_speedSet > 0 ? g_speedSet : IasKmh(o) > 50 ? IasKmh(o) : 100.0f;
        if (!g_apOn) { g_apMode = 0; g_apHdg = y; }
        g_apReset = 1; g_stickOn = 0; g_apOn = 1;
    }
    else if (!_stricmp(c, "straight") || !_stricmp(c, "heading")) { g_apMode = 0; g_apHdg = n >= 2 ? fmodf(v + 360.0f, 360.0f) : y; }
    else if (!_stricmp(c, "circle")) { g_apMode = 1; g_apBank = Clampf(n >= 2 ? v : 30.0f, -60, 60); }
    else if (!_stricmp(c, "speed")) { if (v > 30) g_apKmh = v; }
    else { RLog("ap: usage ap on [KMH] | off | straight [HEADING] | circle BANK (+ right, - left) | speed KMH"); return; }
    if (!g_apOn && _stricmp(c, "on")) {                           // e.g. `ap circle 30` while off: switch on, keep the current speed
        if (_stricmp(c, "speed")) g_apKmh = g_speedSet > 0 ? g_speedSet : IasKmh(o) > 50 ? IasKmh(o) : 100.0f;
        if (!_stricmp(c, "speed") || !_stricmp(c, "circle")) g_apHdg = y;
        if (!_stricmp(c, "speed")) g_apMode = 0;
        g_apReset = 1; g_stickOn = 0; g_apOn = 1;
    }
    RLog("ap: on, %s, speed %.0f km/h (now ias %.0f, pitch %.1f, bank %.1f, heading %.0f)",
         g_apMode == 1 ? "circling" : "straight", g_apKmh, IasKmh(o), p, r, y);
    if (g_apMode == 1) RLog("ap: circling with bank %.0f (%s)", g_apBank, g_apBank >= 0 ? "right" : "left");
    else RLog("ap: holding heading %.0f", g_apHdg);
}
static void DoStick(const char* line) {
    char c[16] = ""; float a = 0, e = 0;
    if (sscanf(line, "%*s %15s", c) == 1 && !_stricmp(c, "off")) { g_stickOn = 0; RLog("stick: off"); return; }
    if (sscanf(line, "%*s %f %f", &a, &e) != 2) { RLog("stick: usage stick AIL ELE (-1..1) | stick off"); return; }
    g_stickSet[0] = Clampf(a, -1, 1); g_stickSet[1] = Clampf(e, -1, 1); g_apOn = 0; g_stickOn = 1;
    RLog("stick: aileron %.2f elevator %.2f (held until stick off / ap on)", g_stickSet[0], g_stickSet[1]);
}

// ---- autopilot keys (postfx\keys.txt) ---------------------------------------------------------------------------
// Single keys while flying: autopilot on wings level / holding the current bank (both at the current speed), bank and speed in
// steps, off, status line hidden / shown. Condor reads the keyboard itself (DirectInput) and also sees these keys, so the defaults
// are keys its default assignments (controls.ini) leave free: 5 6 7 8 9, with Shift for the speed (Shift+7 / Shift+8) and the
// status line (Shift+9); keys.txt changes them. A key without "shift+" acts only with Shift up, one with it only with Shift down,
// and only when the key itself goes down (pressing Shift while holding 7 does nothing). Only while a Condor window has the focus
// and Ctrl and Alt are up (Ctrl+Shift+R is the performance overlay). Bank / speed keys repeat while held.
enum { AK_LEVEL, AK_BANK, AK_LEFT, AK_RIGHT, AK_SLOWER, AK_FASTER, AK_OFF, AK_SHOW, AK_N };
#define AK_SHIFT 0x100                                            // in g_akVk: with Shift
static const struct { const char* name; const char* def; const char* help; } kApKey[AK_N] = {
    {"ap_level",  "5",       "autopilot on: wings level at the current speed (when on: level the wings, keep the speed)"},
    {"ap_bank",   "6",       "autopilot on: hold the bank and speed the glider has now"},
    {"ap_left",   "7",       "bank one step more to the left (from wings level: left turn; banked right: shallower)"},
    {"ap_right",  "8",       "bank one step more to the right"},
    {"ap_slower", "shift+7", "target speed one step lower"},
    {"ap_faster", "shift+8", "target speed one step higher"},
    {"ap_off",    "9",       "autopilot off (the stick is yours)"},
    {"ap_show",   "shift+9", "hide / show the autopilot line (bottom left), e.g. for screenshots"},
};
static int g_akVk[AK_N]; static float g_akBankStep = 5, g_akSpeedStep = 5; static DWORD g_apOffTick; static int g_apShow = 1;
static int AkParse(const char* v) {                               // "7", "shift+7", "none" -> vk (| AK_SHIFT), 0 = none / unknown
    int sh = !_strnicmp(v, "shift+", 6), vk;
    if (!_stricmp(v, "none")) return 0;
    vk = KeyVk(sh ? v + 6 : v);
    return vk ? vk | (sh ? AK_SHIFT : 0) : 0;
}
#define KEYS_TXT_TAG "keys.txt v2"
static void ApKeysWrite(const char* path) {
    FILE* f = fopen(path, "w"); int i;
    if (!f) return;
    fprintf(f, "# " KEYS_TXT_TAG " - autopilot keys of the Condor 3 mod. One \"action key\" per line, # starts a comment. Changes are\n"
               "# used within a few seconds; delete the file to get the defaults back.\n"
               "# Keys: a..z, 0..9, f1..f12, up down left right pgup pgdn home end enter space tab back pause plus minus (numpad + -),\n"
               "# 0xNN (a Windows virtual-key code), none; \"shift+\" in front = with Shift (without it: only with Shift up). Condor reads\n"
               "# the keyboard itself and also sees these keys: use keys that have no function in your Condor controls (Setup >\n"
               "# Controls). They work only while Ctrl and Alt are up.\n\n");
    for (i = 0; i < AK_N; i++) fprintf(f, "%-11s %-8s # %s\n", kApKey[i].name, kApKey[i].def, kApKey[i].help);
    fprintf(f, "bank_step   5        # degrees per press of ap_left / ap_right\nspeed_step  5        # km/h per press of ap_slower / ap_faster\n");
    fclose(f);
}
static void ApKeysLoad(void) {                                    // keys.txt: read, or written with the defaults when missing
    char path[MAX_PATH], line[256], k[32], v[32]; FILE* f; int i, first = 1;
    for (i = 0; i < AK_N; i++) g_akVk[i] = AkParse(kApKey[i].def);
    g_akBankStep = 5; g_akSpeedStep = 5;
    _snprintf(path, sizeof path, "%s\\keys.txt", g_dir);
    if (!(f = fopen(path, "r"))) { ApKeysWrite(path); return; }
    while (fgets(line, sizeof line, f)) {
        char* h;
        if (first) {                                              // the first version (R / U for the speed): replaced by the defaults
            first = 0;
            if (!strncmp(line, "# keys.txt - autopilot keys", 27)) { fclose(f); ApKeysWrite(path); RLog("keys.txt: first version replaced by the defaults"); return; }
        }
        if ((h = strchr(line, '#'))) *h = 0;
        if (sscanf(line, "%31s %31s", k, v) != 2) continue;
        if (!_stricmp(k, "bank_step")) { float s = (float)atof(v); if (s >= 1 && s <= 30) g_akBankStep = s; continue; }
        if (!_stricmp(k, "speed_step")) { float s = (float)atof(v); if (s >= 1 && s <= 50) g_akSpeedStep = s; continue; }
        for (i = 0; i < AK_N; i++) if (!_stricmp(k, kApKey[i].name)) {
            g_akVk[i] = AkParse(v);
            if (!g_akVk[i] && _stricmp(v, "none")) RLog("keys.txt: unknown key '%s' for %s", v, k);
        }
    }
    fclose(f);
}
static float ApNowBank(uint32_t o) { float p, r, y; AttGet((float*)(uintptr_t)(o + 0x5cc), &p, &r, &y); return -r; }   // + = right
static void ApEngage(uint32_t o) {                                // switch on with the current speed as the target (if off)
    if (g_apOn) return;
    g_apKmh = IasKmh(o) > 50 ? floorf(IasKmh(o) + 0.5f) : 100.0f;
    g_apMode = 1; g_apBank = 0; g_apReset = 1; g_stickOn = 0; g_apOn = 1;
}
static void ApKeyAction(int a) {
    uint32_t o = GliderObj(); float b;
    if (a == AK_OFF) { if (g_apOn) { g_apOn = 0; RLog("ap: off (key)"); } return; }
    if (a == AK_SHOW) { g_apShow = !g_apShow; RLog("ap: status line %s", g_apShow ? "shown" : "hidden"); return; }
    if (!o) return;
    switch (a) {
    case AK_LEVEL: ApEngage(o); g_apMode = 1; g_apBank = 0; break;
    case AK_BANK:  b = ApNowBank(o); ApEngage(o); g_apMode = 1; g_apBank = Clampf(floorf(b + 0.5f), -60, 60); break;
    case AK_LEFT: case AK_RIGHT:                                  // from the bank target (heading hold or just switched on: the bank now),
        b = g_apOn && g_apMode == 1 ? g_apBank : ApNowBank(o);    // to the next multiple of the step
        ApEngage(o);
        b = a == AK_RIGHT ? (floorf(b / g_akBankStep + 1e-3f) + 1) * g_akBankStep : (ceilf(b / g_akBankStep - 1e-3f) - 1) * g_akBankStep;
        g_apMode = 1; g_apBank = Clampf(b, -60, 60); break;
    case AK_SLOWER: case AK_FASTER:
        if (!g_apOn) return;
        b = a == AK_FASTER ? (floorf(g_apKmh / g_akSpeedStep + 1e-3f) + 1) * g_akSpeedStep : (ceilf(g_apKmh / g_akSpeedStep - 1e-3f) - 1) * g_akSpeedStep;
        g_apKmh = Clampf(b, 50, 300); break;
    }
    RLog("ap: key %s -> bank %.0f, speed %.0f km/h (now ias %.0f, bank %.1f)", kApKey[a].name, g_apBank, g_apKmh, IasKmh(o), ApNowBank(o));
}
static void ApKeys(void) {                                        // once per frame (main thread)
    static int loaded, prevRaw[AK_N], prevAct[AK_N], wasOn; static DWORD lastCheck, nextRep[AK_N]; static FILETIME ft;
    DWORD now = GetTickCount(); HWND fg = GetForegroundWindow(); DWORD pid = 0; int i, ok, shift;
    if (!loaded || now - lastCheck > 2000) {                      // keys.txt changed?
        char path[MAX_PATH]; WIN32_FILE_ATTRIBUTE_DATA fa; lastCheck = now;
        _snprintf(path, sizeof path, "%s\\keys.txt", g_dir);
        if (!loaded || !GetFileAttributesExA(path, GetFileExInfoStandard, &fa) || CompareFileTime(&fa.ftLastWriteTime, &ft)) {
            ApKeysLoad(); loaded = 1;
            if (GetFileAttributesExA(path, GetFileExInfoStandard, &fa)) ft = fa.ftLastWriteTime;
        }
    }
    if (fg) GetWindowThreadProcessId(fg, &pid);
    ok = pid == GetCurrentProcessId() && !(GetAsyncKeyState(VK_CONTROL) & 0x8000) && !(GetAsyncKeyState(VK_MENU) & 0x8000);
    shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
    for (i = 0; i < AK_N; i++) {                                  // raw: the key itself; act: with the right Shift state
        int vk = g_akVk[i] & 0xff, raw = ok && vk && (GetAsyncKeyState(vk) & 0x8000), act = raw && shift == ((g_akVk[i] & AK_SHIFT) != 0);
        if (act && !prevRaw[i]) { ApKeyAction(i); nextRep[i] = now + 500; }
        else if (act && prevAct[i] && i >= AK_LEFT && i <= AK_FASTER && (int)(now - nextRep[i]) >= 0) { ApKeyAction(i); nextRep[i] = now + 200; }
        prevRaw[i] = raw; prevAct[i] = act;
    }
    if (wasOn && !g_apOn) g_apOffTick = now;                      // (by key, Ctrl+Shift+A or cmd.txt)
    wasOn = g_apOn;
    {   // status line (bottom left; it disappears when no frame refreshes it)
        char s[128] = "";
        if (!g_apShow) ;
        else if (g_apOn && g_stickOn == 0) {
            if (g_apMode == 0) _snprintf(s, sizeof s, "AP  heading %03.0f\xB0   %.0f km/h", g_apHdg, g_apKmh);
            else if (fabsf(g_apBank) < 0.5f) _snprintf(s, sizeof s, "AP  wings level   %.0f km/h", g_apKmh);
            else _snprintf(s, sizeof s, "AP  bank %.0f\xB0 %s   %.0f km/h", fabsf(g_apBank), g_apBank > 0 ? "right" : "left", g_apKmh);
        } else if (g_apOffTick && now - g_apOffTick < 3000) strcpy(s, "AP  off");
        PerfOv_Status(s);
    }
}

// dump [NAME]: append "NAME x y z pitch roll yaw" to <game>\postfx\positions.txt (same columns as a views file for viewshots.sh /
// flytest.sh, plus the attitude). Hotkey Ctrl+Shift+D. Default name: pos_HHMMSS.
static void DoDump(const char* name) {
    char path[MAX_PATH], nm[64]; uint32_t o = GliderObj(); FILE* f; int isNew; float p, r, y; double* pos;
    if (!o) { RLog("dump: no glider object"); return; }
    if (name && name[0]) { strncpy(nm, name, sizeof nm - 1); nm[sizeof nm - 1] = 0; }
    else { SYSTEMTIME t; GetLocalTime(&t); _snprintf(nm, sizeof nm, "pos_%02d%02d%02d", t.wHour, t.wMinute, t.wSecond); }
    pos = (double*)(uintptr_t)(o + 0x6d8);
    AttGet((float*)(uintptr_t)(o + 0x5cc), &p, &r, &y);
    _snprintf(path, sizeof path, "%s\\positions.txt", g_dir);
    isNew = GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES;
    f = fopen(path, "a");
    if (!f) { RLog("dump: cannot write %s", path); return; }
    if (isNew) fprintf(f, "# name  x(west) y(north) z(alt) pitch roll yaw  [camera: x y z pitch roll yaw]   (glider, then the rendered camera;"
                          " metres / degrees; usable as a views file for scripts/viewshots.sh)\n");
    {   // the camera the game renders with: camera manager *(0x7D96F8) +0x148 = rows right, up, forward, position (render frame =
        // world minus the floating origin at landscape +0x1c9 / +0x1cd, see FUN_00761014)
        uint32_t cm = 0, L = LandscapeObj(); const float* w; float cam[16], cp, cr, cy, ox = 0, oy = 0;
        if (Rd32((uintptr_t)IdaAddrToRuntime(0x7D96F8), &cm) && cm && !IsBadReadPtr((void*)(uintptr_t)(cm + 0x148), 64)) {
            w = (const float*)(uintptr_t)(cm + 0x148);
            if (L && !IsBadReadPtr((void*)(uintptr_t)(L + 0x1c9), 8)) { memcpy(&ox, (void*)(uintptr_t)(L + 0x1c9), 4); memcpy(&oy, (void*)(uintptr_t)(L + 0x1cd), 4); }
            memset(cam, 0, sizeof cam);
            memcpy(cam, w + 8, 12); memcpy(cam + 4, w, 12); memcpy(cam + 8, w + 4, 12);        // nose = forward, side = right, up
            AttGet(cam, &cp, &cr, &cy);
            fprintf(f, "%s %.2f %.2f %.2f %.2f %.2f %.2f  %.2f %.2f %.2f %.2f %.2f %.2f\n", nm, pos[0], pos[1], pos[2], p, r, y,
                    w[12] + ox, w[13] + oy, w[14], cp, cr, cy);
        } else fprintf(f, "%s %.2f %.2f %.2f %.2f %.2f %.2f\n", nm, pos[0], pos[1], pos[2], p, r, y);
    }
    fclose(f);
    RLog("dump: %s %.2f %.2f %.2f %.2f %.2f %.2f -> positions.txt", nm, pos[0], pos[1], pos[2], p, r, y);
}

// goto NAME | goto X Y Z [PITCH ROLL YAW]: absolute position (+ attitude). NAME = the last line with that name in positions.txt.
// Applied on the main thread with the next rendered frame. Best used frozen (a paused game may not redraw).
static double g_gotoPos[3]; static float g_gotoAtt[3]; static int g_gotoHasAtt; static char g_gotoName[64];
static void DoGoto(const char* line) {
    char nm[64] = "", path[MAX_PATH], buf[256]; double p[3]; float a[3] = {0, 0, 0}; int n;
    n = sscanf(line, "%*s %lf %lf %lf %f %f %f", &p[0], &p[1], &p[2], &a[0], &a[1], &a[2]);
    if (n >= 3) strcpy(nm, "(numbers)");
    else {
        FILE* f; int found = 0;
        sscanf(line, "%*s %63s", nm);
        if (!nm[0]) { RLog("goto: usage goto NAME | goto X Y Z [PITCH ROLL YAW]"); return; }
        _snprintf(path, sizeof path, "%s\\positions.txt", g_dir);
        f = fopen(path, "r");
        if (!f) { RLog("goto: no %s", path); return; }
        while (fgets(buf, sizeof buf, f)) {
            char k[64]; double q[3]; float b[3]; int m;
            if (buf[0] == '#') continue;
            m = sscanf(buf, "%63s %lf %lf %lf %f %f %f", k, &q[0], &q[1], &q[2], &b[0], &b[1], &b[2]);
            if (m >= 4 && !strcmp(k, nm)) { memcpy(p, q, sizeof p); n = m - 1; if (m >= 7) memcpy(a, b, sizeof a); found = 1; }
        }
        fclose(f);
        if (!found) { RLog("goto: '%s' not in positions.txt", nm); return; }
    }
    memcpy(g_gotoPos, p, sizeof p); memcpy(g_gotoAtt, a, sizeof a); g_gotoHasAtt = n >= 6; strcpy(g_gotoName, nm);
    g_gotoPending = 1;
}
static void GotoApply(void) {                                   // main thread
    uint32_t o = GliderObj(); double* pos;
    g_gotoPending = 0;
    if (!o) { RLog("goto: no glider object"); return; }
    pos = (double*)(uintptr_t)(o + 0x6d8);
    pos[0] = g_gotoPos[0]; pos[1] = g_gotoPos[1]; pos[2] = g_gotoPos[2];
    if (g_gotoHasAtt) AttApply(o, g_gotoAtt[0], g_gotoAtt[1], g_gotoAtt[2]); else DeriveFromState(o);
    g_apReset = 1;                                              // the autopilot starts over from the new attitude
    RLog("goto %s: pos %.2f %.2f %.2f%s", g_gotoName, pos[0], pos[1], pos[2], g_gotoHasAtt ? " + attitude" : "");
}

// scan X Y Z [TOL]: find three consecutive floats near X,Y,Z in the process' writable memory (to find object positions)
static void DoScan(float x, float y, float z, float tol) {
    MEMORY_BASIC_INFORMATION mbi; uintptr_t a = 0x10000; int hits = 0;
    while (a < 0x7ff00000 && hits < 40) {
        if (!VirtualQuery((void*)a, &mbi, sizeof mbi)) break;
        if (mbi.State == MEM_COMMIT && (mbi.Protect & (PAGE_READWRITE | PAGE_WRITECOPY)) && !(mbi.Protect & PAGE_GUARD)) {
            const float* f = (const float*)mbi.BaseAddress; size_t n = mbi.RegionSize / 4, i;
            for (i = 0; i + 2 < n && hits < 40; i++)
                if (fabsf(f[i] - x) < tol && fabsf(f[i + 1] - y) < tol && fabsf(f[i + 2] - z) < tol) {
                    RLog("scan hit %p: %.3f %.3f %.3f", (void*)&f[i], f[i], f[i + 1], f[i + 2]); hits++;
                }
        }
        a = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
    }
    RLog("scan done, %d hits", hits);
}

// scand X Y Z [TOL]: same as scan, for three consecutive doubles
static void DoScanD(double x, double y, double z, double tol) {
    MEMORY_BASIC_INFORMATION mbi; uintptr_t a = 0x10000; int hits = 0;
    while (a < 0x7ff00000 && hits < 40) {
        if (!VirtualQuery((void*)a, &mbi, sizeof mbi)) break;
        if (mbi.State == MEM_COMMIT && (mbi.Protect & (PAGE_READWRITE | PAGE_WRITECOPY)) && !(mbi.Protect & PAGE_GUARD)) {
            const double* f = (const double*)mbi.BaseAddress; size_t n = mbi.RegionSize / 8, i;
            for (i = 0; i + 2 < n && hits < 40; i++)
                if (fabs(f[i] - x) < tol && fabs(f[i + 1] - y) < tol && fabs(f[i + 2] - z) < tol) {
                    RLog("scand hit %p: %.4f %.4f %.4f", (void*)&f[i], f[i], f[i + 1], f[i + 2]); hits++;
                }
        }
        a = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
    }
    RLog("scand done, %d hits", hits);
}

// real (injected) keyboard / mouse-look: keybd_event reaches the game like a physical key press
static void InjKey(int vk, int down) {
    keybd_event((BYTE)vk, (BYTE)MapVirtualKeyA(vk, 0), down ? 0 : KEYEVENTF_KEYUP, 0);
}
static void DoMouseDrag(int dx, int dy) {      // hold the left button in the middle of the game window and move by dx,dy
    POINT o = {0, 0}; RECT r; int i, cx, cy;
    if (!g_main) return;
    GetClientRect(g_main, &r); ClientToScreen(g_main, &o);
    cx = o.x + r.right / 2; cy = o.y + r.bottom / 2;
    SetCursorPos(cx, cy); Sleep(100);
    mouse_event(MOUSEEVENTF_LEFTDOWN, 0, 0, 0, 0); Sleep(100);
    for (i = 1; i <= 20; i++) { SetCursorPos(cx + dx * i / 20, cy + dy * i / 20); Sleep(25); }
    Sleep(100); mouse_event(MOUSEEVENTF_LEFTUP, 0, 0, 0, 0);
    RLog("mouse drag %d,%d", dx, dy);
}

// ---- software write watchpoint (PAGE_GUARD + vectored exception handler) --------------------------------------
// watch ADDR LEN: logs the code address (EIP) of every write into [ADDR, ADDR+LEN) until `unwatch`. Used to find the engine code
// that computes a value (e.g. the glider's world matrix).
static volatile uintptr_t g_wAddr = 0, g_wLen = 0, g_wPage = 0; static volatile int g_wRearm = 0;
static uintptr_t g_wSeen[64]; static int g_wSeenN = 0; static volatile long g_wHits = 0;
static LONG CALLBACK WatchVeh(EXCEPTION_POINTERS* ep) {
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code == STATUS_GUARD_PAGE_VIOLATION && g_wPage) {
        uintptr_t a = (uintptr_t)ep->ExceptionRecord->ExceptionInformation[1], eip = (uintptr_t)ep->ContextRecord->Eip;
        if ((a & ~0xFFFu) == g_wPage) {
            if (ep->ExceptionRecord->ExceptionInformation[0] == 1 && a >= g_wAddr && a < g_wAddr + g_wLen) {
                int i, seen = 0;
                InterlockedIncrement(&g_wHits);
                for (i = 0; i < g_wSeenN; i++) if (g_wSeen[i] == eip) seen = 1;
                if (!seen && g_wSeenN < 64) { g_wSeen[g_wSeenN++] = eip; RLog("watch: write to %p from code %p (ida %p) esp=%p", (void*)a, (void*)eip, (void*)(eip - (uintptr_t)IdaAddrToRuntime(0x400000) + 0x400000), (void*)ep->ContextRecord->Esp); }
            }
            g_wRearm = 1; ep->ContextRecord->EFlags |= 0x100;     // single step, then re-arm
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    if (code == EXCEPTION_SINGLE_STEP && g_wRearm) {
        DWORD old; g_wRearm = 0;
        if (g_wPage) VirtualProtect((void*)g_wPage, 0x1000, PAGE_READWRITE | PAGE_GUARD, &old);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
static void DoWatch(uintptr_t addr, int len) {
    static int vehAdded = 0; DWORD old;
    if (!vehAdded) { AddVectoredExceptionHandler(1, WatchVeh); vehAdded = 1; }
    g_wSeenN = 0; g_wHits = 0; g_wAddr = addr; g_wLen = len; g_wPage = addr & ~0xFFFu;
    VirtualProtect((void*)g_wPage, 0x1000, PAGE_READWRITE | PAGE_GUARD, &old);
    RLog("watch armed on page %p for [%p, +%d)", (void*)g_wPage, (void*)addr, len);
}
static void DoUnwatch(void) {
    DWORD old; uintptr_t pg = g_wPage; g_wPage = 0;
    if (pg) VirtualProtect((void*)pg, 0x1000, PAGE_READWRITE, &old);
    RLog("watch off, %ld writes seen, %d distinct writers", g_wHits, g_wSeenN);
}
static void LogState(void) {
    uint32_t sp = 0, len = 0; char txt[128] = "";
    static unsigned lastFrames = 0; unsigned f = g_frames;
    if (Rd32((uintptr_t)IdaAddrToRuntime(ADDR_STATUS_TEXT), &sp) && sp && Rd32(sp - 4, &len) && len < 100 && !IsBadReadPtr((void*)(uintptr_t)sp, len + 1)) {
        memcpy(txt, (void*)(uintptr_t)sp, len); txt[len] = 0;
    }
    Sleep(500);   // is the frame hook still running?  (flight / rendering active)
    RLog("state: status='%s' flying=%d frames=%u postfx=%s core=%s", txt, g_frames != f, g_frames, g_enabled ? "on" : "off", g_core ? "ready" : "none");
    (void)lastFrames;
    g_main = NULL; EnumWindows(EnumW, 1);
}
// vm: summary of the 32-bit address space (committed by type, reserved, free, largest free block)
static void DoVmStat(const char* tag) {
    MEMORY_BASIC_INFORMATION mbi; uintptr_t a = 0x10000;
    unsigned long long img = 0, map = 0, priv = 0, res = 0, freeb = 0, big = 0;
    while (a < 0xFFFF0000u) {
        if (!VirtualQuery((void*)a, &mbi, sizeof mbi)) break;
        if (mbi.State == MEM_FREE) { freeb += mbi.RegionSize; if (mbi.RegionSize > big) big = mbi.RegionSize; }
        else if (mbi.State == MEM_RESERVE) res += mbi.RegionSize;
        else if (mbi.Type == MEM_IMAGE) img += mbi.RegionSize;
        else if (mbi.Type == MEM_MAPPED) map += mbi.RegionSize;
        else priv += mbi.RegionSize;
        if ((uintptr_t)mbi.BaseAddress + mbi.RegionSize <= a) break;
        a = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
    }
    RLog("vm %s: frame %u commit private %llu MB, mapped %llu MB, image %llu MB, reserved %llu MB, free %llu MB (largest %llu MB)",
         tag, g_frames, priv >> 20, map >> 20, img >> 20, res >> 20, freeb >> 20, big >> 20);
    if (!strcmp(tag, "cmd")) {   // committed private memory by allocation (region group) size: big DXVK chunks vs heap blocks
        static const unsigned long long lim[6] = { 1ull << 20, 4ull << 20, 16ull << 20, 64ull << 20, 256ull << 20, ~0ull };
        unsigned long long sum[6] = {0}; unsigned cnt[6] = {0}; uintptr_t base = 0, cur = 0x10000; unsigned long long asz = 0;
        for (;;) {
            int k; int done = !VirtualQuery((void*)cur, &mbi, sizeof mbi) || (uintptr_t)mbi.BaseAddress + mbi.RegionSize <= cur || cur >= 0xFFFF0000u;
            if (done || (uintptr_t)mbi.AllocationBase != base) {          // close the previous allocation
                if (base && asz) { for (k = 0; asz > lim[k]; k++); sum[k] += asz; cnt[k]++; }
                if (done) break;
                base = (uintptr_t)mbi.AllocationBase; asz = 0;
            }
            if (mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE) asz += mbi.RegionSize;
            cur = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
        }
        RLog("vm sizes (allocations: count/MB): <1M %u/%llu, <4M %u/%llu, <16M %u/%llu, <64M %u/%llu, <256M %u/%llu, more %u/%llu",
             cnt[0], sum[0] >> 20, cnt[1], sum[1] >> 20, cnt[2], sum[2] >> 20, cnt[3], sum[3] >> 20, cnt[4], sum[4] >> 20, cnt[5], sum[5] >> 20);
    }
}
static void DoMouseClick(int x, int y) {   // real (injected) input at client coordinates of the main window
    POINT o = {0, 0};
    if (!g_main) { RLog("mclick: no main window"); return; }
    ClientToScreen(g_main, &o);
    SetCursorPos(o.x + x, o.y + y);
    Sleep(80);
    mouse_event(MOUSEEVENTF_LEFTDOWN, 0, 0, 0, 0);
    Sleep(80);
    mouse_event(MOUSEEVENTF_LEFTUP, 0, 0, 0, 0);
    RLog("mouse click at screen %ld,%ld", o.x + x, o.y + y);
}
static volatile int g_vmAuto;
static DWORD WINAPI RemoteThread(LPVOID unused) {
    char path[MAX_PATH], line[256];
    (void)unused;
    _snprintf(path, sizeof path, "%s\\cmd.txt", g_dir);
    for (;;) {
        FILE* f; char* lines[64]; int n = 0, i;
        static unsigned tick = 0;
        Sleep(200);
        if (g_vmAuto && ++tick % 50 == 0) DoVmStat("auto");         // every ~10 s, only when switched on (`vm auto on`): walking the
                                                                    // address space takes Wine's memory lock

        if (g_fxHookState == 0) {                                   // Effects11 DLL was not loaded when we started: retry
            g_fxHookState = InstallFxHook();
            if (g_fxHookState != 0 && g_logf) { fprintf(g_logf, "postfx: Effects11 hook state %d (retry)\n", g_fxHookState); fflush(g_logf); }
        }
        f = fopen(path, "r");
        if (!f) continue;
        while (n < 64 && fgets(line, sizeof line, f)) { lines[n] = _strdup(line); n++; }
        fclose(f);
        DeleteFileA(path);
        g_main = NULL; EnumWindows(EnumW, 0);
        for (i = 0; i < n; i++) {
            char c[32] = {0}, a[64] = {0}; int x = 0, y = 0, cnt = 1, k;
            sscanf(lines[i], "%31s %63s %d", c, a, &cnt);
            RLog("cmd: %s", lines[i]);
            if (!_stricmp(c, "windows")) { g_main = NULL; EnumWindows(EnumW, 1); }
            else if (!_stricmp(c, "click")) { sscanf(lines[i], "%*s %d %d", &x, &y); DoClick(x, y); }
            else if (!_stricmp(c, "atmo")) {
                int q;
                RLog("atmo: valid=%d frame=%u (now %u)", g_atmo.valid, g_atmo.frame, g_frames);
                RLog("  effects hook %d, terrain effect %p, selfTest %d", g_fxHookState, g_fx.effect, g_fx.selfTest);
                RLog("  view row0 %.4f %.4f %.4f %.4f", g_atmo.view[0], g_atmo.view[1], g_atmo.view[2], g_atmo.view[3]);
                RLog("  camPos %.1f %.1f %.1f  fog %.3f %.3f %.3f %.3f", g_atmo.camPos[0], g_atmo.camPos[1], g_atmo.camPos[2], g_atmo.fog[0], g_atmo.fog[1], g_atmo.fog[2], g_atmo.fog[3]);
                RLog("  sunDir %.4f %.4f %.4f  sunCol %.3f %.3f %.3f %.3f  amb %.3f %.3f %.3f %.3f", g_atmo.sun[0], g_atmo.sun[1], g_atmo.sun[2], g_atmo.sunColor[0], g_atmo.sunColor[1], g_atmo.sunColor[2], g_atmo.sunColor[3], g_atmo.amb[0], g_atmo.amb[1], g_atmo.amb[2], g_atmo.amb[3]);
            }
            else if (!_stricmp(c, "state")) LogState();
            else if (!_stricmp(c, "vm")) { if (!_stricmp(a, "auto")) { g_vmAuto = cnt != 0; RLog("vm auto %s", g_vmAuto ? "on" : "off"); } else DoVmStat("cmd"); }
            else if (!_stricmp(c, "vmbig")) {   // every committed private allocation >= 4 MB: base, size, first bytes (who owns it?)
                MEMORY_BASIC_INFORMATION mb; uintptr_t cur = 0x10000, base = 0, first = 0; unsigned long long asz = 0; int nb = 0;
                for (;;) {
                    int done = !VirtualQuery((void*)cur, &mb, sizeof mb) || (uintptr_t)mb.BaseAddress + mb.RegionSize <= cur || cur >= 0xFFFF0000u;
                    if (done || (uintptr_t)mb.AllocationBase != base) {
                        if (base && asz >= (4u << 20) && first && nb < 80) {
                            const unsigned char* q = (const unsigned char*)first; char hx[100]; int o = 0, t;
                            for (t = 0; t < 24; t++) o += _snprintf(hx + o, sizeof hx - o, "%02x", q[t]);
                            RLog("big %p %llu KB: %s", (void*)base, asz >> 10, hx); nb++;
                        }
                        if (done) break;
                        base = (uintptr_t)mb.AllocationBase; asz = 0; first = 0;
                    }
                    if (mb.State == MEM_COMMIT && mb.Type == MEM_PRIVATE) { asz += mb.RegionSize; if (!first && !(mb.Protect & (PAGE_GUARD | PAGE_NOACCESS))) first = (uintptr_t)mb.BaseAddress; }
                    cur = (uintptr_t)mb.BaseAddress + mb.RegionSize;
                }
            }
#ifdef ENABLE_AGSTREAM
            else if (!_stricmp(c, "ag")) { void AgStream_Stats(void (*)(const char*, ...)); AgStream_Stats(RLog); }
#endif
            else if (!_stricmp(c, "cam")) {     // cam off | here | X Y Z YAW PITCH
                float v[5] = {0}; int nn;
                if (!_stricmp(a, "off")) { g_camFree = 0; RLog("cam: engine camera"); }
                else if (!_stricmp(a, "here")) { g_camLatch = 1; g_camFree = 1; Sleep(300); }
                else if ((nn = sscanf(lines[i], "%*s %f %f %f %f %f", &v[0], &v[1], &v[2], &v[3], &v[4])) >= 3) {
                    if (!g_camFree) { g_camLatch = 1; Sleep(300); g_camFree = 1; }
                    g_camPos[0] = v[0]; g_camPos[1] = v[1]; g_camPos[2] = v[2]; if (nn >= 4) g_camYaw = v[3]; if (nn >= 5) g_camPitch = v[4];
                    RLog("cam: pos %.1f %.1f %.1f yaw %.1f pitch %.1f", g_camPos[0], g_camPos[1], g_camPos[2], g_camYaw, g_camPitch);
                }
            }
            else if (!_stricmp(c, "camrel")) {  // camrel FWD RIGHT UP DYAW DPITCH (metres / degrees, relative to the current free camera)
                float v[5] = {0}, y; sscanf(lines[i], "%*s %f %f %f %f %f", &v[0], &v[1], &v[2], &v[3], &v[4]);
                if (!g_camFree) { g_camLatch = 1; Sleep(300); g_camFree = 1; }
                y = g_camYaw * 0.0174533f;
                g_camPos[0] += sinf(y) * v[0] + cosf(y) * v[1]; g_camPos[1] += cosf(y) * v[0] - sinf(y) * v[1]; g_camPos[2] += v[2];
                g_camYaw += v[3]; g_camPitch += v[4];
                RLog("cam: pos %.1f %.1f %.1f yaw %.1f pitch %.1f", g_camPos[0], g_camPos[1], g_camPos[2], g_camYaw, g_camPitch);
            }
            else if (!_stricmp(c, "scan")) { float v[4] = {0, 0, 0, 2.0f}; sscanf(lines[i], "%*s %f %f %f %f", &v[0], &v[1], &v[2], &v[3]); DoScan(v[0], v[1], v[2], v[3]); }
            else if (!_stricmp(c, "scand")) { float v[4] = {0, 0, 0, 2.0f}; sscanf(lines[i], "%*s %f %f %f %f", &v[0], &v[1], &v[2], &v[3]); DoScanD(v[0], v[1], v[2], v[3]); }
            else if (!_stricmp(c, "kkey")) { int vk = KeyVk(a); if (cnt < 1) cnt = 1; for (k = 0; k < cnt; k++) { InjKey(vk, 1); Sleep(80); InjKey(vk, 0); Sleep(150); } RLog("injected key %s", a); }
            else if (!_stricmp(c, "kdown")) InjKey(KeyVk(a), 1);
            else if (!_stricmp(c, "kup")) InjKey(KeyVk(a), 0);
            else if (!_stricmp(c, "mdrag")) { sscanf(lines[i], "%*s %d %d", &x, &y); DoMouseDrag(x, y); }
            else if (!_stricmp(c, "watch")) DoWatch(ResolveExpr(a), cnt > 1 ? cnt : 64);
            else if (!_stricmp(c, "unwatch")) DoUnwatch();
            else if (!_stricmp(c, "peek")) DoPeek(a, cnt > 0 && cnt != 1 ? cnt : 64);
            else if (!_stricmp(c, "freeze")) FreezeSet(!_stricmp(a, "on") ? 1 : !_stricmp(a, "off") ? 0 : !g_freeze);
            else if (!_stricmp(c, "att")) DoAtt(lines[i]);
            else if (!_stricmp(c, "perf")) PerfOv_Set(!_stricmp(a, "on") ? 1 : !_stricmp(a, "off") ? 0 : -1);
            else if (!_stricmp(c, "prof")) { g_profOff = !_stricmp(a, "off"); RLog("prof: sampling profiler %s (with frames on)", g_profOff ? "off" : "on"); }
            else if (!_stricmp(c, "budget")) { g_budgetOff = !_stricmp(a, "off"); RLog("budget: cloud / new thermal budgets %s", g_budgetOff ? "off" : "on"); }
            else if (!_stricmp(c, "frames")) { g_diag = _stricmp(a, "off") != 0; RLog("frames: statistics %s (postfx.log: every 10 s a summary, each frame over 30 ms with its phases and a profile)", g_diag ? "on" : "off"); }
            else if (!_stricmp(c, "ap")) DoAp(lines[i]);
            else if (!_stricmp(c, "stick")) DoStick(lines[i]);
            else if (!_stricmp(c, "speed")) { float kmh = 0; sscanf(lines[i], "%*s %f", &kmh); if (kmh > 0 && kmh < 400) { g_speedSet = kmh; if (g_apOn) g_apKmh = kmh; } else RLog("speed: usage speed KMH (indicated airspeed)"); }
            else if (!_stricmp(c, "dump")) DoDump(a);
            else if (!_stricmp(c, "goto")) DoGoto(lines[i]);
            else if (!_stricmp(c, "move")) { double m[3] = {0, 0, 0}; sscanf(lines[i], "%*s %lf %lf %lf", &m[0], &m[1], &m[2]); DoMove(m[0], m[1], m[2]); }
            else if (!_stricmp(c, "poke")) { float fv = 0; sscanf(lines[i], "%*s %*s %f", &fv); DoPoke(a, fv); }
            else if (!_stricmp(c, "shot")) { CreateDirectoryA(g_dir, NULL); { char d2[MAX_PATH]; _snprintf(d2, sizeof d2, "%s\\shots", g_dir); CreateDirectoryA(d2, NULL); _snprintf(g_shot, sizeof g_shot, "%s\\%s.bin", d2, a); } RLog("shot requested: %s", g_shot); }
            else if (!_stricmp(c, "mclick")) { sscanf(lines[i], "%*s %d %d", &x, &y); DoMouseClick(x, y); }
            else if (!_stricmp(c, "key")) { int vk = KeyVk(a); if (cnt < 1) cnt = 1; for (k = 0; k < cnt; k++) { KeyMsg(vk, 1); Sleep(60); KeyMsg(vk, 0); Sleep(120); } }
            else if (!_stricmp(c, "keydown")) KeyMsg(KeyVk(a), 1);
            else if (!_stricmp(c, "keyup")) KeyMsg(KeyVk(a), 0);
            else if (!_stricmp(c, "yawlayer")) { g_yawLayer = _stricmp(a, "off") != 0; RLog("yawlayer: %s", g_yawLayer ? "on" : "off"); }
            else if (!_stricmp(c, "post")) { g_enabled = _stricmp(a, "off") != 0; RLog("postfx: %s", g_enabled ? "on" : "off"); }
            else if (!_stricmp(c, "wait")) Sleep(atoi(a));
            free(lines[i]);
        }
    }
    return 0;
}

void InstallPostFX(void) {
    char exe[MAX_PATH], logp[MAX_PATH];
    char* slash;
    void* target;
    int r;

    GetModuleFileNameA(NULL, exe, MAX_PATH);
    slash = strrchr(exe, '\\');
    if (slash) *slash = 0;
    _snprintf(g_dir, sizeof g_dir, "%s\\postfx", exe);
    _snprintf(logp, sizeof logp, "%s\\postfx.log", g_dir);
    g_logf = fopen(logp, "w");
    if (g_logf) PfxSetLog(g_logf);

    g_fxHookState = InstallFxHook();
    if (g_logf) { fprintf(g_logf, "postfx: Effects11 hook state %d (1 = installed, 0 = DLL not loaded yet)\n", g_fxHookState); fflush(g_logf); }

    target = IdaAddrToRuntime(ADDR_HUD_DRAW);
    r = DobbyInstrument(target, HudPre);
    DBGLOG("postfx: hook on HUD draw (%p) -> %s (%d)", target, r == 0 ? "OK" : "FAILED", r);
    if (g_logf) { fprintf(g_logf, "postfx: hook on HUD draw %p -> %d\n", target, r); fflush(g_logf); }
    (void)r; (void)target;
    r = DobbyHook(IdaAddrToRuntime(FN_PHYSICS), (dobby_dummy_func_t)PhysicsHook, (dobby_dummy_func_t*)&g_origPhysics);
    if (g_logf) { fprintf(g_logf, "postfx: physics hook (freeze) -> %d\n", r); fflush(g_logf); }
    PerfOv_SetLog(g_logf);
    InstallSortFix();
    InstallMoveFix();
    InstallDynCopyFix();
    InstallThermalFix();
    InstallTimers();
    InstallGdiFlushFix();
    InstallTexLoadTimer();
    InstallRefreshPts();
    InstallWorldPts();
    // ScenePre is not installed: instrumenting 0x73B59C crashes the game while loading a flight (see git log)
    CreateThread(NULL, 0, RemoteThread, NULL, 0, NULL);
}
