// Performance overlay, see perf_overlay.h.
//
// Threads: the render thread (Present detour) records the time between two Presents, reads the hotkey and draws the overlay
// texture; a stats thread (only while the overlay is on) samples the sensors twice a second, computes the frame statistics and
// renders the text with GDI into a 32-bit bitmap, which the render thread uploads into the texture when a new one is ready.
// Sources:
//   frames  Present-to-Present times (QueryPerformanceCounter), last 30 s for average / lows, last 0.5 s for "now"
//   GPU     AMD: ADL Overdrive PM log (atiadlxy.dll, the 32-bit ADL of the driver): usage, clocks, temperature, power.
//           Any GPU: usage from the Windows counters "GPU Engine" (3D engines), VRAM in use from "GPU Adapter Memory",
//           the game's own VRAM and the total from DXGI.
//   CPU     usage total / per core: NtQuerySystemInformation; clock: "Processor Information\% Processor Performance" x
//           "Processor Frequency" (what Task Manager shows). Temperature and power need a kernel driver, which the mod does not
//           install: they come from HWiNFO's shared memory when HWiNFO runs with "Shared Memory Support" (else "--"); HWiNFO
//           also fills in GPU values ADL does not give (other GPU makers).
//   RAM     in use / total / available: GlobalMemoryStatusEx; Condor's private memory: GetProcessMemoryInfo; the 64-bit helper's:
//           reported by the helper itself (32-bit calls stop at 4 GB); read from disk: "Memory\Pages Input/sec" x 4 KB.
#define COBJMACROS
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <pdh.h>
#define PSAPI_VERSION 2                                           // K32GetProcessMemoryInfo from kernel32
#include <psapi.h>
#ifndef PDH_CSTATUS_VALID_DATA
#define PDH_CSTATUS_VALID_DATA 0x00000000L
#define PDH_CSTATUS_NEW_DATA   0x00000001L
#endif
#define VP_MAX D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <wchar.h>
#include <math.h>
#include "perf_overlay.h"

static FILE* g_log;
void PerfOv_SetLog(void* file) { g_log = (FILE*)file; }
static void OLog(const char* fmt, ...) {
    va_list ap; if (!g_log) return;
    va_start(ap, fmt); vfprintf(g_log, fmt, ap); va_end(ap); fputc('\n', g_log); fflush(g_log);
}
static double Now(void) { static LARGE_INTEGER f; LARGE_INTEGER c; if (!f.QuadPart) QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c); return (double)c.QuadPart * 1000.0 / (double)f.QuadPart; }

static volatile int g_on;
static HANDLE g_thread, g_wake;                                   // g_wake: render now (status line changed, overlay switched)
static CRITICAL_SECTION g_lock; static int g_lockInit;
// status line (the autopilot): shown with the panel or alone, while the game refreshes it every frame
static wchar_t g_status[128]; static volatile LONG g_statusSeq; static volatile DWORD g_statusTick;
static int StatusShown(void) { return g_status[0] && GetTickCount() - g_statusTick < 500; }

// ---- frame times (render thread writes, stats thread reads) -----------------------------------------------------------------
#define FT_N 8192                                                 // ~2 min at 60 fps, 57 s at 144
static float g_ft[FT_N]; static volatile LONG g_ftW;              // ring of frame times (ms), g_ftW = frames written
static double g_lastPresent;

// ---- calling ADL whatever its calling convention (cdecl in the SDK samples; the stack pointer is restored either way) --------
__asm__(".text\n.globl _PerfOvCall\n_PerfOvCall:\n"               // int PerfOvCall(void* fn, int n, const uint32_t* args)
        "    pushl %ebp\n    movl %esp, %ebp\n    pushl %esi\n    pushl %edi\n"
        "    movl %esp, %esi\n    movl 12(%ebp), %ecx\n    movl 16(%ebp), %edi\n"
        "1:  testl %ecx, %ecx\n    jz 2f\n    decl %ecx\n    pushl (%edi,%ecx,4)\n    jmp 1b\n"
        "2:  call *8(%ebp)\n"
        "    movl %esi, %esp\n    popl %edi\n    popl %esi\n    popl %ebp\n    ret\n");
int PerfOvCall(void* fn, int n, const uint32_t* args);

// ---- AMD ADL --------------------------------------------------------------------------------------------------------------
enum { PM_GFXCLK = 1, PM_MEMCLK = 2, PM_TEMP_EDGE = 8, PM_TEMP_MEM = 9, PM_FAN_RPM = 14, PM_ACT_GFX = 19, PM_ASIC_POWER = 23,
       PM_TEMP_HOTSPOT = 27, PM_BOARD_POWER = 52, PM_MAX = 256 };
typedef struct { int supported, value; } AdlSensor;
typedef struct { int size; AdlSensor s[PM_MAX]; } AdlPmLog;
static void* g_adlCtx; static int g_adlIdx = -1, g_adlState;      // 0 not tried, 1 ok, -1 none
static void* g_adlPm;
static void* WINAPI AdlAlloc(int n) { return malloc(n > 0 ? n : 1); }
static void AdlInit(void) {
    HMODULE h = LoadLibraryA("atiadlxy.dll");                     // 32-bit ADL (a 32-bit process cannot use atiadlxx.dll)
    void *create, *num, *active; int n = 0, i; uint32_t a[3];
    g_adlState = -1;
    if (!h) { OLog("perf overlay: no AMD ADL (atiadlxy.dll): GPU clocks/temperature/power only from HWiNFO"); return; }
    create = (void*)GetProcAddress(h, "ADL2_Main_Control_Create"); num = (void*)GetProcAddress(h, "ADL2_Adapter_NumberOfAdapters_Get");
    active = (void*)GetProcAddress(h, "ADL2_Adapter_Active_Get"); g_adlPm = (void*)GetProcAddress(h, "ADL2_New_QueryPMLogData_Get");
    if (!create || !num || !active || !g_adlPm) { OLog("perf overlay: ADL without the PM log functions"); return; }
    a[0] = (uint32_t)(uintptr_t)AdlAlloc; a[1] = 1; a[2] = (uint32_t)(uintptr_t)&g_adlCtx;
    if (PerfOvCall(create, 3, a) != 0 || !g_adlCtx) { OLog("perf overlay: ADL2_Main_Control_Create failed"); return; }
    a[0] = (uint32_t)(uintptr_t)g_adlCtx; a[1] = (uint32_t)(uintptr_t)&n;
    if (PerfOvCall(num, 2, a) != 0) n = 0;
    for (i = 0; i < n && i < 64; i++) {                           // the first active adapter that has a PM log
        int st = 0; static AdlPmLog pm;
        a[0] = (uint32_t)(uintptr_t)g_adlCtx; a[1] = (uint32_t)i; a[2] = (uint32_t)(uintptr_t)&st;
        if (PerfOvCall(active, 3, a) != 0 || !st) continue;
        memset(&pm, 0, sizeof pm); pm.size = sizeof pm;
        a[2] = (uint32_t)(uintptr_t)&pm;
        if (PerfOvCall(g_adlPm, 3, a) == 0 && pm.s[PM_GFXCLK].supported) {
            char line[1400]; int o = 0, k;
            g_adlIdx = i; g_adlState = 1;
            for (k = 0; k < PM_MAX && o < (int)sizeof line - 24; k++) if (pm.s[k].supported) o += _snprintf(line + o, sizeof line - o, " %d=%d", k, pm.s[k].value);
            OLog("perf overlay: ADL adapter %d of %d, PM log sensors (id=value):%s", i, n, line);
            return;
        }
    }
    OLog("perf overlay: ADL found no adapter with a PM log (%d adapters)", n);
}
static int AdlRead(AdlPmLog* pm) {
    uint32_t a[3];
    if (g_adlState != 1) return 0;
    memset(pm, 0, sizeof *pm); pm->size = sizeof *pm;
    a[0] = (uint32_t)(uintptr_t)g_adlCtx; a[1] = (uint32_t)g_adlIdx; a[2] = (uint32_t)(uintptr_t)pm;
    return PerfOvCall(g_adlPm, 3, a) == 0;
}

// ---- Windows performance counters (pdh.dll, loaded at run time) ---------------------------------------------------------------
typedef PDH_STATUS (WINAPI* PdhOpenQueryAFn)(LPCSTR, DWORD_PTR, PDH_HQUERY*);
typedef PDH_STATUS (WINAPI* PdhAddEnglishCounterAFn)(PDH_HQUERY, LPCSTR, DWORD_PTR, PDH_HCOUNTER*);
typedef PDH_STATUS (WINAPI* PdhCollectQueryDataFn)(PDH_HQUERY);
typedef PDH_STATUS (WINAPI* PdhGetFormattedCounterValueFn)(PDH_HCOUNTER, DWORD, LPDWORD, PPDH_FMT_COUNTERVALUE);
typedef PDH_STATUS (WINAPI* PdhGetFormattedCounterArrayAFn)(PDH_HCOUNTER, DWORD, LPDWORD, LPDWORD, PPDH_FMT_COUNTERVALUE_ITEM_A);
static PdhCollectQueryDataFn pCollect; static PdhGetFormattedCounterValueFn pValue; static PdhGetFormattedCounterArrayAFn pArray;
static PDH_HQUERY g_q; static PDH_HCOUNTER g_cGpu, g_cVram, g_cPerf, g_cFreq, g_cPaging;
static void PdhInit(void) {
    HMODULE h = LoadLibraryA("pdh.dll"); PdhOpenQueryAFn pOpen; PdhAddEnglishCounterAFn pAdd;
    if (!h) return;
    pOpen = (PdhOpenQueryAFn)GetProcAddress(h, "PdhOpenQueryA"); pAdd = (PdhAddEnglishCounterAFn)GetProcAddress(h, "PdhAddEnglishCounterA");
    pCollect = (PdhCollectQueryDataFn)GetProcAddress(h, "PdhCollectQueryData");
    pValue = (PdhGetFormattedCounterValueFn)GetProcAddress(h, "PdhGetFormattedCounterValue");
    pArray = (PdhGetFormattedCounterArrayAFn)GetProcAddress(h, "PdhGetFormattedCounterArrayA");
    if (!pOpen || !pAdd || !pCollect || !pValue || !pArray || pOpen(NULL, 0, &g_q) != ERROR_SUCCESS) { g_q = NULL; return; }
    if (pAdd(g_q, "\\GPU Engine(*engtype_3D)\\Utilization Percentage", 0, &g_cGpu) != ERROR_SUCCESS) g_cGpu = NULL;
    if (pAdd(g_q, "\\GPU Adapter Memory(*)\\Dedicated Usage", 0, &g_cVram) != ERROR_SUCCESS) g_cVram = NULL;
    if (pAdd(g_q, "\\Processor Information(_Total)\\% Processor Performance", 0, &g_cPerf) != ERROR_SUCCESS) g_cPerf = NULL;
    if (pAdd(g_q, "\\Processor Information(_Total)\\Processor Frequency", 0, &g_cFreq) != ERROR_SUCCESS) g_cFreq = NULL;
    if (pAdd(g_q, "\\Memory\\Pages Input/sec", 0, &g_cPaging) != ERROR_SUCCESS) g_cPaging = NULL;   // pages read from disk (page file, mapped files)
    pCollect(g_q);
    OLog("perf overlay: performance counters: GPU engines %s, GPU memory %s, CPU clock %s", g_cGpu ? "yes" : "no", g_cVram ? "yes" : "no",
         g_cPerf && g_cFreq ? "yes" : "no");
}
static double PdhArray(PDH_HCOUNTER c, int max) {                 // sum (max = 0) or largest value (max = 1) of a wildcard counter
    static uint8_t buf[256 * 1024]; DWORD size = sizeof buf, n = 0, i; double r = -1;
    PDH_FMT_COUNTERVALUE_ITEM_A* it = (PDH_FMT_COUNTERVALUE_ITEM_A*)buf;
    if (!c || pArray(c, PDH_FMT_DOUBLE | PDH_FMT_NOCAP100, &size, &n, it) != ERROR_SUCCESS) return -1;
    for (i = 0; i < n; i++) {
        double v; if (it[i].FmtValue.CStatus != PDH_CSTATUS_VALID_DATA && it[i].FmtValue.CStatus != PDH_CSTATUS_NEW_DATA) continue;
        v = it[i].FmtValue.doubleValue;
        if (r < 0) r = 0;
        if (max) { if (v > r) r = v; } else r += v;
    }
    return r;
}
static double PdhOne(PDH_HCOUNTER c) {
    PDH_FMT_COUNTERVALUE v;
    if (!c || pValue(c, PDH_FMT_DOUBLE | PDH_FMT_NOCAP100, NULL, &v) != ERROR_SUCCESS || (v.CStatus != PDH_CSTATUS_VALID_DATA && v.CStatus != PDH_CSTATUS_NEW_DATA)) return -1;
    return v.doubleValue;
}

// ---- CPU usage per core (NtQuerySystemInformation, SystemProcessorPerformanceInformation) ----------------------------------------
typedef struct { LARGE_INTEGER idle, kernel, user, r1, r2; ULONG r3; } CpuPerf;
typedef LONG (WINAPI* NtQsiFn)(int, void*, ULONG, ULONG*);
static NtQsiFn pNtQsi;
#define MAXCPU 64
static CpuPerf g_cpuPrev[MAXCPU]; static int g_ncpu;
static int CpuUsage(double* total, double* core) {                // percentages since the last call; returns the number of cores
    CpuPerf now[MAXCPU]; ULONG got = 0; int n, i; double bt = 0, tt = 0;
    if (!pNtQsi) pNtQsi = (NtQsiFn)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQuerySystemInformation");
    if (!pNtQsi || pNtQsi(8, now, sizeof now, &got) != 0) return 0;
    n = (int)(got / sizeof(CpuPerf)); if (n > MAXCPU) n = MAXCPU;
    for (i = 0; i < n; i++) {
        double id = (double)(now[i].idle.QuadPart - g_cpuPrev[i].idle.QuadPart);
        double all = (double)(now[i].kernel.QuadPart - g_cpuPrev[i].kernel.QuadPart) + (double)(now[i].user.QuadPart - g_cpuPrev[i].user.QuadPart);
        core[i] = all > 0 ? 100.0 * (all - id) / all : 0; if (core[i] < 0) core[i] = 0;
        bt += all - id; tt += all;
    }
    *total = tt > 0 ? 100.0 * bt / tt : 0;
    memcpy(g_cpuPrev, now, n * sizeof(CpuPerf));
    if (g_ncpu != n) { g_ncpu = n; return 0; }                    // (the first call has no previous sample)
    return n;
}

// ---- the autogen helper's private memory ------------------------------------------------------------------------------------
// c3helper.exe is 64-bit and holds more than 4 GB: every way to ask from this 32-bit process (GetProcessMemoryInfo, the "Process"
// counters, NtQueryInformationProcess through WOW64) stops at 4 GB, so the helper reports its own in the shared header.
#ifdef ENABLE_AGSTREAM
int AgStream_HelperMemMB(void);
static double HelperPrivate(void) { int mb = AgStream_HelperMemMB(); return mb > 0 ? mb * 1048576.0 : -1; }   // bytes, -1 = none
#else
static double HelperPrivate(void) { return -1; }
#endif

// ---- HWiNFO shared memory ("Shared Memory Support" in HWiNFO's settings) ---------------------------------------------------------
#pragma pack(push, 1)
typedef struct { DWORD sig, ver, rev; int64_t poll; DWORD offSensor, sizeSensor, numSensor, offReading, sizeReading, numReading; } HwiHeader;
typedef struct { DWORD type, sensor, id; char label[128], labelUser[128], unit[16]; double value, vmin, vmax, vavg; } HwiReading;
#pragma pack(pop)
typedef struct { double cpuTemp, cpuPower, gpuTemp, gpuHot, gpuClock, gpuMemClock, gpuPower, gpuLoad; } HwiValues;
static int HwiRead(HwiValues* v) {                                // 1 = HWiNFO's shared memory is there (values < 0: not found)
    HANDLE m = OpenFileMappingA(FILE_MAP_READ, FALSE, "Global\\HWiNFO_SENS_SM2"); const uint8_t* p; const HwiHeader* h; DWORD i;
    v->cpuTemp = v->cpuPower = v->gpuTemp = v->gpuHot = v->gpuClock = v->gpuMemClock = v->gpuPower = v->gpuLoad = -1;
    if (!m) return 0;
    p = (const uint8_t*)MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0);
    if (!p) { CloseHandle(m); return 0; }
    h = (const HwiHeader*)p;
    if (h->sig == 0x53695748 && h->sizeReading >= sizeof(HwiReading) - 24) {   // 'HWiS' (the min/max/avg are not needed)
        for (i = 0; i < h->numReading && i < 4096; i++) {
            const HwiReading* r = (const HwiReading*)(p + h->offReading + (size_t)i * h->sizeReading);
            const char* l = r->label;
            if (r->type == 1) {                                   // temperatures
                if (v->cpuTemp < 0 && (!strcmp(l, "CPU Package") || !strcmp(l, "CPU (Tctl/Tdie)") || !strcmp(l, "CPU Die (average)"))) v->cpuTemp = r->value;
                else if (v->gpuTemp < 0 && !strcmp(l, "GPU Temperature")) v->gpuTemp = r->value;
                else if (v->gpuHot < 0 && (!strcmp(l, "GPU Hot Spot Temperature") || !strcmp(l, "GPU Hotspot Temperature"))) v->gpuHot = r->value;
            } else if (r->type == 5) {                            // power
                if (v->cpuPower < 0 && (!strcmp(l, "CPU Package Power") || !strcmp(l, "CPU PPT"))) v->cpuPower = r->value;
                else if (v->gpuPower < 0 && (!strcmp(l, "GPU Power") || !strcmp(l, "GPU ASIC Power") || !strcmp(l, "Total Graphics Power (TGP)") || !strcmp(l, "Total Board Power (TBP)"))) v->gpuPower = r->value;
            } else if (r->type == 6) {                            // clocks
                if (v->gpuClock < 0 && !strcmp(l, "GPU Clock")) v->gpuClock = r->value;
                else if (v->gpuMemClock < 0 && !strcmp(l, "GPU Memory Clock")) v->gpuMemClock = r->value;
            } else if (r->type == 7) {
                if (v->gpuLoad < 0 && (!strcmp(l, "GPU Core Load") || !strcmp(l, "GPU Utilization"))) v->gpuLoad = r->value;
            }
        }
    }
    UnmapViewOfFile(p); CloseHandle(m);
    return 1;
}

// ---- statistics -------------------------------------------------------------------------------------------------------------
static IDXGIAdapter3* volatile g_ad3;                             // set by the render thread (for the game's own VRAM use)
static volatile uint64_t g_vramTotal;                             // dedicated VRAM of the adapter (DXGI)
static volatile int g_bbW, g_bbH;                                 // back buffer size (font size follows the height)
typedef struct {
    double fpsNow, fpsAvg, low1, low01, ftNow, ftMax;
    double gpuUse, gpuTemp, gpuHot, gpuClk, gpuMem, gpuPow, vramUsed, vramTotal, vramGame;
    double cpuUse, cpuGHz, cpuTemp, cpuPow, core[MAXCPU]; int ncore;
    double ramUsed, ramTotal, ramAvail, ramGame, ramHelper, pagingMBs;
} Stats;
static int CmpDesc(const void* a, const void* b) { float x = *(const float*)a, y = *(const float*)b; return x < y ? 1 : x > y ? -1 : 0; }
static void FrameStats(Stats* s, float* col, int ncol, double colMs) {   // col: per graph column the longest frame (newest right)
    static float tmp[FT_N]; LONG w = g_ftW; int n = 0, nNow = 0, i, k; double sum = 0, sumNow = 0, t = 0, mx = 0;
    for (i = 0; i < ncol; i++) col[i] = 0;
    for (i = 1; i <= FT_N && i <= w; i++) {
        float f = g_ft[(w - i) & (FT_N - 1)];
        if (t >= 30000) break;
        if (t < 500) { sumNow += f; nNow++; if (f > mx) mx = f; }
        k = ncol - 1 - (int)(t / colMs); if (k >= 0 && f > col[k]) col[k] = f;
        t += f; sum += f; tmp[n++] = f;
    }
    s->fpsNow = sumNow > 0 ? 1000.0 * nNow / sumNow : -1; s->ftNow = nNow ? sumNow / nNow : -1; s->ftMax = nNow ? mx : -1;
    s->fpsAvg = sum > 0 ? 1000.0 * n / sum : -1; s->low1 = s->low01 = -1;
    if (n >= 10) {                                                // lows: average frame rate of the slowest 1 % / 0.1 % of the frames
        int k1 = n / 100 > 0 ? n / 100 : 1, k01 = n / 1000 > 0 ? n / 1000 : 1; double a = 0;
        qsort(tmp, n, sizeof(float), CmpDesc);
        for (i = 0; i < k1; i++) { a += tmp[i]; if (i + 1 == k01) s->low01 = 1000.0 * k01 / a; }
        s->low1 = 1000.0 * k1 / a;
    }
}
static void SensorStats(Stats* s) {
    AdlPmLog pm; HwiValues hw; double v;
    s->gpuUse = s->gpuTemp = s->gpuHot = s->gpuClk = s->gpuMem = s->gpuPow = s->vramUsed = s->vramGame = -1;
    s->cpuUse = s->cpuGHz = s->cpuTemp = s->cpuPow = -1; s->ncore = 0;
    s->ramUsed = s->ramTotal = s->ramAvail = s->ramGame = s->ramHelper = s->pagingMBs = -1;
    {   MEMORYSTATUSEX ms; PROCESS_MEMORY_COUNTERS_EX pc; ms.dwLength = sizeof ms;
        if (GlobalMemoryStatusEx(&ms)) { s->ramTotal = (double)ms.ullTotalPhys; s->ramAvail = (double)ms.ullAvailPhys; s->ramUsed = s->ramTotal - s->ramAvail; }
        pc.cb = sizeof pc;
        if (K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pc, sizeof pc)) s->ramGame = (double)pc.PrivateUsage;
        s->ramHelper = HelperPrivate(); }
    if (g_q && pCollect(g_q) == ERROR_SUCCESS) {
        if ((v = PdhArray(g_cGpu, 0)) >= 0) s->gpuUse = v > 100 ? 100 : v;
        if ((v = PdhArray(g_cVram, 1)) >= 0) s->vramUsed = v;
        { double perf = PdhOne(g_cPerf), freq = PdhOne(g_cFreq); if (perf > 0 && freq > 0) s->cpuGHz = freq * perf / 100.0 / 1000.0; }
        if ((v = PdhOne(g_cPaging)) >= 0) s->pagingMBs = v * 4096.0 / 1048576.0;
    }
    if (AdlRead(&pm)) {                                           // AMD: from the driver
        if (pm.s[PM_ACT_GFX].supported) s->gpuUse = pm.s[PM_ACT_GFX].value;
        if (pm.s[PM_GFXCLK].supported) s->gpuClk = pm.s[PM_GFXCLK].value;
        if (pm.s[PM_MEMCLK].supported) s->gpuMem = pm.s[PM_MEMCLK].value;
        if (pm.s[PM_TEMP_EDGE].supported) s->gpuTemp = pm.s[PM_TEMP_EDGE].value;
        if (pm.s[PM_TEMP_HOTSPOT].supported) s->gpuHot = pm.s[PM_TEMP_HOTSPOT].value;
        if (pm.s[PM_ASIC_POWER].supported) s->gpuPow = pm.s[PM_ASIC_POWER].value;
        else if (pm.s[PM_BOARD_POWER].supported) s->gpuPow = pm.s[PM_BOARD_POWER].value;
    }
    if (HwiRead(&hw)) {                                           // HWiNFO: CPU temperature / power, GPU values ADL did not give
        s->cpuTemp = hw.cpuTemp; s->cpuPow = hw.cpuPower;
        if (s->gpuTemp < 0) s->gpuTemp = hw.gpuTemp;
        if (s->gpuHot < 0) s->gpuHot = hw.gpuHot;
        if (s->gpuClk < 0) s->gpuClk = hw.gpuClock;
        if (s->gpuMem < 0) s->gpuMem = hw.gpuMemClock;
        if (s->gpuPow < 0) s->gpuPow = hw.gpuPower;
        if (hw.gpuLoad >= 0 && g_adlState != 1) s->gpuUse = hw.gpuLoad;
    }
    s->vramTotal = g_vramTotal ? (double)g_vramTotal : -1;
    if (g_ad3) { DXGI_QUERY_VIDEO_MEMORY_INFO li; if (SUCCEEDED(IDXGIAdapter3_QueryVideoMemoryInfo(g_ad3, 0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &li))) s->vramGame = (double)li.CurrentUsage; }
    s->ncore = CpuUsage(&s->cpuUse, s->core); if (!s->ncore) s->cpuUse = -1;
}

// ---- the picture (GDI, stats thread) -------------------------------------------------------------------------------------------
// Two pictures (g_lock): 0 = the panel (top left), 1 = the status line (bottom left). Premultiplied BGRA, top down.
typedef struct { uint8_t* pix; int w, h; volatile LONG seq; volatile LONG statusSeq; } Pic;
static Pic g_pic[2];
static void Publish(int k, const void* bits, int w, int h, LONG statusSeq) {   // coverage -> alpha on a half transparent dark panel
    Pic* q = &g_pic[k]; int i;
    for (i = 0; i < w * h; i++) {
        uint8_t* c = (uint8_t*)bits + (size_t)i * 4; int a = c[0] > c[1] ? c[0] : c[1]; if (c[2] > a) a = c[2];
        c[3] = (uint8_t)(a + (255 - a) * 150 / 255);
    }
    EnterCriticalSection(&g_lock);
    if (q->w != w || q->h != h) { free(q->pix); q->pix = (uint8_t*)malloc((size_t)w * h * 4); q->w = q->pix ? w : 0; q->h = q->pix ? h : 0; }
    if (q->pix) { memcpy(q->pix, bits, (size_t)w * h * 4); q->statusSeq = statusSeq; q->seq++; }
    LeaveCriticalSection(&g_lock);
}
static HFONT OvFont(int px) {                                     // the overlay font at this pixel size (one per size, kept)
    static HFONT f[32];
    if (px < 13) px = 13; if (px > 30) px = 30;
    if (!f[px]) f[px] = CreateFontW(-px, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                                    FIXED_PITCH | FF_MODERN, L"Consolas");
    return f[px];
}
static const wchar_t* Num(wchar_t* b, double v, const wchar_t* fmt) { if (v < 0) wcscpy(b, L"--"); else _snwprintf(b, 32, fmt, v); return b; }
typedef struct { HDC dc; int x, y, lh; } Pen;
static void Seg(Pen* p, COLORREF c, const wchar_t* s) {           // a piece of text, continuing the line
    SIZE sz; SetTextColor(p->dc, c); TextOutW(p->dc, p->x, p->y, s, (int)wcslen(s));
    GetTextExtentPoint32W(p->dc, s, (int)wcslen(s), &sz); p->x += sz.cx;
}
#define C_HEAD_F RGB(255, 210, 90)
#define C_HEAD_G RGB(120, 230, 120)
#define C_HEAD_C RGB(110, 200, 255)
#define C_HEAD_R RGB(210, 150, 255)
#define C_TEXT   RGB(235, 235, 235)
#define C_DIM    RGB(150, 150, 150)
#define C_HEAD_AP RGB(90, 230, 230)
// the status line alone (bottom left): "AP  bank 20° right   95 km/h", the first word as a heading
static void RenderStatus(void) {
    static HDC dc; static HBITMAP bmp; static void* bits; static int bw, bh;
    wchar_t st[128]; const wchar_t* sp; Pen p; SIZE ch, sz; int w, h, pad; LONG seq;
    EnterCriticalSection(&g_lock); wcscpy(st, g_status); seq = g_statusSeq; LeaveCriticalSection(&g_lock);
    if (!st[0]) return;
    if (!dc) dc = CreateCompatibleDC(NULL);
    SelectObject(dc, OvFont(g_bbH > 0 ? g_bbH / 60 : 16));
    GetTextExtentPoint32W(dc, L"0", 1, &ch); GetTextExtentPoint32W(dc, st, (int)wcslen(st), &sz);
    pad = ch.cx; w = sz.cx + 2 * pad; h = ch.cy + pad;
    if (w != bw || h != bh) {
        BITMAPINFO bi; memset(&bi, 0, sizeof bi);
        bi.bmiHeader.biSize = sizeof bi.bmiHeader; bi.bmiHeader.biWidth = w; bi.bmiHeader.biHeight = -h; bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
        if (bmp) DeleteObject(bmp);
        bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
        if (!bmp) { bw = bh = 0; return; }
        SelectObject(dc, bmp); bw = w; bh = h;
    }
    memset(bits, 0, (size_t)w * h * 4);
    SetBkMode(dc, TRANSPARENT);
    p.dc = dc; p.lh = ch.cy; p.x = pad; p.y = pad / 2;
    sp = wcschr(st, L' ');
    if (sp) { wchar_t head[32]; int n = (int)(sp - st) < 31 ? (int)(sp - st) : 31; wcsncpy(head, st, n); head[n] = 0; Seg(&p, C_HEAD_AP, head); Seg(&p, C_TEXT, sp); }
    else Seg(&p, C_TEXT, st);
    Publish(1, bits, w, h, seq);
}
static void Render(void) {
    static HDC dc; static HBITMAP bmp; static void* bits; static int bw, bh;
    Stats s; float col[1024]; wchar_t b1[32], b2[32], b3[32], b4[32], b5[32], line[256]; Pen p; SIZE ch;
    int w, h, gh, gw, i, nl = 8, x0, y0, pad;
    if (!dc) dc = CreateCompatibleDC(NULL);
    SelectObject(dc, OvFont(g_bbH > 0 ? g_bbH / 60 : 16));
    GetTextExtentPoint32W(dc, L"0", 1, &ch);
    pad = ch.cx; w = ch.cx * 64 + 2 * pad; gh = ch.cy * 3; gw = w - 2 * pad; if (gw > 1024) gw = 1024;
    h = pad + ch.cy * nl + gh + pad / 2 + pad;
    if (w != bw || h != bh) {
        BITMAPINFO bi; memset(&bi, 0, sizeof bi);
        bi.bmiHeader.biSize = sizeof bi.bmiHeader; bi.bmiHeader.biWidth = w; bi.bmiHeader.biHeight = -h; bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
        if (bmp) DeleteObject(bmp);
        bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
        if (!bmp) { bw = bh = 0; return; }
        SelectObject(dc, bmp); bw = w; bh = h;
    }
    memset(bits, 0, (size_t)w * h * 4);
    SetBkMode(dc, TRANSPARENT);
    p.dc = dc; p.lh = ch.cy; x0 = pad; y0 = pad / 2;
    FrameStats(&s, col, gw, 5000.0 / gw);
    SensorStats(&s);
    // frames
    p.x = x0; p.y = y0;
    Seg(&p, C_HEAD_F, L"FPS "); Seg(&p, C_TEXT, Num(b1, s.fpsNow, L"%.0f"));
    Seg(&p, C_DIM, L"   avg "); Seg(&p, C_TEXT, Num(b2, s.fpsAvg, L"%.0f"));
    Seg(&p, C_DIM, L"   1% low "); Seg(&p, C_TEXT, Num(b3, s.low1, L"%.0f"));
    Seg(&p, C_DIM, L"   0.1% low "); Seg(&p, C_TEXT, Num(b4, s.low01, L"%.0f"));
    p.x = x0; p.y += p.lh;
    Seg(&p, C_HEAD_F, L"Frame "); Seg(&p, C_TEXT, Num(b1, s.ftNow, L"%.1f ms"));
    Seg(&p, C_DIM, L"   max "); Seg(&p, C_TEXT, Num(b2, s.ftMax, L"%.1f ms"));
    Seg(&p, C_DIM, L"   (lows: last 30 s)");
    p.y += p.lh;
    {   // frame time graph, last 5 s: one column per pixel, the longest frame in it; lines at 16.7 and 33.3 ms, top = 50 ms
        int gy = p.y + 2, gb = gy + gh - 4;
        HPEN ln = CreatePen(PS_SOLID, 1, RGB(70, 70, 70)), old = (HPEN)SelectObject(dc, ln);
        MoveToEx(dc, x0, gb - (int)((gh - 4) * 16.7 / 50), NULL); LineTo(dc, x0 + gw, gb - (int)((gh - 4) * 16.7 / 50));
        MoveToEx(dc, x0, gb - (int)((gh - 4) * 33.3 / 50), NULL); LineTo(dc, x0 + gw, gb - (int)((gh - 4) * 33.3 / 50));
        SelectObject(dc, old); DeleteObject(ln);
        for (i = 0; i < gw; i++) if (col[i] > 0) {
            double f = col[i] > 50 ? 50 : col[i]; int top = gb - (int)((gh - 4) * f / 50);
            COLORREF c = col[i] <= 20 ? RGB(90, 220, 90) : col[i] <= 34 ? RGB(240, 200, 60) : RGB(255, 70, 60);
            uint32_t* row; int y;
            for (y = top; y <= gb; y++) { row = (uint32_t*)bits + (size_t)y * w; row[x0 + i] = ((uint32_t)GetRValue(c) << 16) | ((uint32_t)GetGValue(c) << 8) | GetBValue(c); }
        }
        p.y += gh;
    }
    // GPU
    p.x = x0;
    Seg(&p, C_HEAD_G, L"GPU "); Seg(&p, C_TEXT, Num(b1, s.gpuUse, L"%.0f %%"));
    Seg(&p, C_DIM, L"  "); Seg(&p, C_TEXT, Num(b2, s.gpuTemp, L"%.0f \x00B0" L"C"));
    if (s.gpuHot >= 0) { Seg(&p, C_DIM, L" (hot spot "); Seg(&p, C_TEXT, Num(b3, s.gpuHot, L"%.0f\x00B0" L"C")); Seg(&p, C_DIM, L")"); }
    Seg(&p, C_DIM, L"  "); Seg(&p, C_TEXT, Num(b4, s.gpuPow, L"%.0f W"));
    p.x = x0; p.y += p.lh;
    Seg(&p, C_HEAD_G, L"    "); Seg(&p, C_TEXT, Num(b1, s.gpuClk, L"%.0f MHz"));
    Seg(&p, C_DIM, L"  memory "); Seg(&p, C_TEXT, Num(b2, s.gpuMem, L"%.0f MHz"));
    Seg(&p, C_DIM, L"   VRAM "); Seg(&p, C_TEXT, Num(b3, s.vramUsed >= 0 ? s.vramUsed / 1073741824.0 : -1, L"%.1f"));
    Seg(&p, C_DIM, L" / "); Seg(&p, C_TEXT, Num(b4, s.vramTotal >= 0 ? s.vramTotal / 1073741824.0 : -1, L"%.1f GB"));
    if (s.vramGame >= 0) { Seg(&p, C_DIM, L" (Condor "); Seg(&p, C_TEXT, Num(b5, s.vramGame / 1073741824.0, L"%.1f")); Seg(&p, C_DIM, L")"); }
    p.x = x0; p.y += p.lh;
    // CPU
    Seg(&p, C_HEAD_C, L"CPU "); Seg(&p, C_TEXT, Num(b1, s.cpuUse, L"%.0f %%"));
    Seg(&p, C_DIM, L"  "); Seg(&p, C_TEXT, Num(b2, s.cpuGHz, L"%.2f GHz"));
    Seg(&p, C_DIM, L"  "); Seg(&p, C_TEXT, Num(b3, s.cpuTemp, L"%.0f \x00B0" L"C"));
    Seg(&p, C_DIM, L"  "); Seg(&p, C_TEXT, Num(b4, s.cpuPow, L"%.0f W"));
    if (s.cpuTemp < 0 && s.cpuPow < 0) Seg(&p, C_DIM, L"  (\x00B0" L"C and W need HWiNFO)");
    p.x = x0; p.y += p.lh;
    Seg(&p, C_HEAD_C, L"    "); Seg(&p, C_DIM, L"cores");
    for (i = 0; i < s.ncore && i < 32; i++) { _snwprintf(line, 16, L" %3.0f", s.core[i]); Seg(&p, s.core[i] >= 90 ? RGB(255, 120, 90) : C_TEXT, line); }
    if (!s.ncore) Seg(&p, C_TEXT, L" --");
    // RAM: in use / total, available (free memory + Windows' file cache: what mem_keep_gb in agstream.txt keeps), Condor and the
    // autogen helper (private memory), and how much is read back from disk into memory (page file, mapped files)
    p.x = x0; p.y += p.lh;
    Seg(&p, C_HEAD_R, L"RAM "); Seg(&p, C_TEXT, Num(b1, s.ramUsed >= 0 ? s.ramUsed / 1073741824.0 : -1, L"%.1f"));
    Seg(&p, C_DIM, L" / "); Seg(&p, C_TEXT, Num(b2, s.ramTotal >= 0 ? s.ramTotal / 1073741824.0 : -1, L"%.1f GB"));
    Seg(&p, C_DIM, L"   available "); Seg(&p, s.ramAvail >= 0 && s.ramAvail < 1073741824.0 ? RGB(255, 120, 90) : C_TEXT, Num(b3, s.ramAvail >= 0 ? s.ramAvail / 1073741824.0 : -1, L"%.1f GB"));
    p.x = x0; p.y += p.lh;
    Seg(&p, C_HEAD_R, L"    "); Seg(&p, C_DIM, L"Condor "); Seg(&p, C_TEXT, Num(b1, s.ramGame >= 0 ? s.ramGame / 1073741824.0 : -1, L"%.1f GB"));
    Seg(&p, C_DIM, L"   helper "); Seg(&p, C_TEXT, Num(b2, s.ramHelper >= 0 ? s.ramHelper / 1073741824.0 : -1, L"%.1f GB"));
    Seg(&p, C_DIM, L"   read from disk "); Seg(&p, s.pagingMBs > 1 ? RGB(255, 120, 90) : C_TEXT, Num(b3, s.pagingMBs, L"%.1f MB/s"));
    Publish(0, bits, w, h, 0);
}
static DWORD WINAPI StatsThread(LPVOID unused) {
    double next = 0; (void)unused;
    PdhInit(); AdlInit();
    { double t, c[MAXCPU]; CpuUsage(&t, c); }
    for (;;) {                                                    // the panel twice a second, the status line when it changes
        double now = Now(); DWORD wait = 200;
        if (g_status[0] && g_pic[1].statusSeq != g_statusSeq) RenderStatus();
        if (g_on) {
            if (now >= next) { Render(); next = now + 500; }
            wait = (DWORD)(next - now > 1 ? next - now : 1);
        }
        WaitForSingleObject(g_wake, wait);
    }
    return 0;
}
static void EnsureThread(void) {
    if (!g_lockInit) { InitializeCriticalSection(&g_lock); g_lockInit = 1; }
    if (!g_wake) g_wake = CreateEventA(NULL, FALSE, FALSE, NULL);
    if (!g_thread) g_thread = CreateThread(NULL, 0, StatsThread, NULL, 0, NULL);
}

// ---- drawing (render thread) ------------------------------------------------------------------------------------------------
static const GUID kIidDevice = {0xdb6f6ddb, 0xac77, 0x4e88, {0x82, 0x53, 0x81, 0x9d, 0xf9, 0xbb, 0xf1, 0x40}};
static const GUID kIidTex2D = {0x6f15aaf2, 0xd208, 0x4e89, {0x9a, 0xb4, 0x48, 0x95, 0x35, 0xd3, 0x4f, 0x9c}};
static const GUID kIidDxgiDevice = {0x54ec77fa, 0x1377, 0x44e6, {0x8c, 0x32, 0x88, 0xfd, 0x5f, 0x44, 0xc8, 0x4c}};
static const GUID kIidAdapter3 = {0x645967a4, 0x1392, 0x4310, {0xa7, 0x98, 0x80, 0x53, 0xce, 0x3e, 0x93, 0xfd}};
static const char kHlsl[] =
    "cbuffer C : register(b0) { float4 rect; };\n"
    "Texture2D T : register(t0); SamplerState S : register(s0);\n"
    "struct V { float4 p : SV_Position; float2 t : TEXCOORD0; };\n"
    "V vs(uint id : SV_VertexID) { float2 u = float2(id & 1, id >> 1); V o;\n"
    "  o.p = float4(lerp(rect.x, rect.z, u.x), lerp(rect.y, rect.w, u.y), 0, 1); o.t = u; return o; }\n"
    "float4 ps(V i) : SV_Target { return T.Sample(S, i.t); }\n";
typedef HRESULT (WINAPI* CompileFn)(const void*, SIZE_T, const char*, const void*, void*, const char*, const char*, UINT, UINT, ID3DBlob**, ID3DBlob**);
static struct {
    ID3D11Device* dev; int failed;
    ID3D11VertexShader* vs; ID3D11PixelShader* ps; ID3D11Buffer* cb; ID3D11SamplerState* smp; ID3D11BlendState* bs;
    ID3D11RasterizerState* rs; ID3D11DepthStencilState* ds;
    struct { ID3D11Texture2D* tex; ID3D11ShaderResourceView* srv; int tw, th; LONG seq; } t[2];   // the two pictures
} R;
static void Release(IUnknown** p) { if (*p) { IUnknown_Release(*p); *p = NULL; } }
static void ResFree(void) {
    int k;
    Release((IUnknown**)&R.vs); Release((IUnknown**)&R.ps); Release((IUnknown**)&R.cb); Release((IUnknown**)&R.smp); Release((IUnknown**)&R.bs);
    Release((IUnknown**)&R.rs); Release((IUnknown**)&R.ds);
    for (k = 0; k < 2; k++) { Release((IUnknown**)&R.t[k].srv); Release((IUnknown**)&R.t[k].tex); R.t[k].tw = R.t[k].th = 0; R.t[k].seq = 0; }
}
static int ResInit(ID3D11Device* dev) {
    HMODULE hc = LoadLibraryA("d3dcompiler_47.dll"); CompileFn compile; ID3DBlob *bv = NULL, *bp = NULL, *err = NULL; int ok = 0;
    if (!hc) hc = LoadLibraryA("D3DCompiler_43.dll");
    compile = hc ? (CompileFn)GetProcAddress(hc, "D3DCompile") : NULL;
    ResFree(); R.dev = dev;
    if (!compile) { OLog("perf overlay: no D3DCompile"); return 0; }
    if (SUCCEEDED(compile(kHlsl, sizeof kHlsl - 1, "perf", NULL, NULL, "vs", "vs_4_0", 0, 0, &bv, &err)) &&
        SUCCEEDED(compile(kHlsl, sizeof kHlsl - 1, "perf", NULL, NULL, "ps", "ps_4_0", 0, 0, &bp, &err))) {
        D3D11_BUFFER_DESC bd; D3D11_SAMPLER_DESC sd; D3D11_BLEND_DESC bl; D3D11_RASTERIZER_DESC rd; D3D11_DEPTH_STENCIL_DESC dd;
        memset(&bd, 0, sizeof bd); bd.ByteWidth = 16; bd.Usage = D3D11_USAGE_DEFAULT; bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        memset(&sd, 0, sizeof sd); sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT; sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP; sd.MaxLOD = D3D11_FLOAT32_MAX;
        memset(&bl, 0, sizeof bl); bl.RenderTarget[0].BlendEnable = TRUE; bl.RenderTarget[0].SrcBlend = bl.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        bl.RenderTarget[0].DestBlend = bl.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        bl.RenderTarget[0].BlendOp = bl.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD; bl.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        memset(&rd, 0, sizeof rd); rd.FillMode = D3D11_FILL_SOLID; rd.CullMode = D3D11_CULL_NONE; rd.DepthClipEnable = TRUE;
        memset(&dd, 0, sizeof dd); dd.DepthEnable = FALSE; dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO; dd.DepthFunc = D3D11_COMPARISON_ALWAYS;
        ok = SUCCEEDED(ID3D11Device_CreateVertexShader(dev, ID3D10Blob_GetBufferPointer(bv), ID3D10Blob_GetBufferSize(bv), NULL, &R.vs)) &&
             SUCCEEDED(ID3D11Device_CreatePixelShader(dev, ID3D10Blob_GetBufferPointer(bp), ID3D10Blob_GetBufferSize(bp), NULL, &R.ps)) &&
             SUCCEEDED(ID3D11Device_CreateBuffer(dev, &bd, NULL, &R.cb)) && SUCCEEDED(ID3D11Device_CreateSamplerState(dev, &sd, &R.smp)) &&
             SUCCEEDED(ID3D11Device_CreateBlendState(dev, &bl, &R.bs)) && SUCCEEDED(ID3D11Device_CreateRasterizerState(dev, &rd, &R.rs)) &&
             SUCCEEDED(ID3D11Device_CreateDepthStencilState(dev, &dd, &R.ds));
    } else OLog("perf overlay: shader compile failed: %s", err ? (const char*)ID3D10Blob_GetBufferPointer(err) : "?");
    if (bv) ID3D10Blob_Release(bv); if (bp) ID3D10Blob_Release(bp); if (err) ID3D10Blob_Release(err);
    if (!ok) { ResFree(); OLog("perf overlay: could not create its D3D11 objects"); }
    {   IDXGIDevice* dd = NULL; IDXGIAdapter* ad = NULL; IDXGIAdapter3* a3 = NULL; DXGI_ADAPTER_DESC desc;   // VRAM: total, the game's own
        if (SUCCEEDED(ID3D11Device_QueryInterface(dev, &kIidDxgiDevice, (void**)&dd)) && SUCCEEDED(IDXGIDevice_GetAdapter(dd, &ad))) {
            if (SUCCEEDED(IDXGIAdapter_GetDesc(ad, &desc))) g_vramTotal = desc.DedicatedVideoMemory;
            {   // (a 32-bit process gets DedicatedVideoMemory as a 32-bit SIZE_T, capped below 4 GB: the size the driver wrote into the
                //  registry is used when it is larger; HardwareInformation.qwMemorySize of the display adapters, the largest)
                HKEY cls, sub; char name[16]; DWORD i2, n2; uint64_t q, best = 0;
                if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e968-e325-11ce-bfc1-08002be10318}", 0, KEY_READ, &cls) == ERROR_SUCCESS) {
                    for (i2 = 0; n2 = sizeof name, RegEnumKeyExA(cls, i2, name, &n2, NULL, NULL, NULL, NULL) == ERROR_SUCCESS; i2++) {
                        DWORD sz = sizeof q, type = 0; q = 0;
                        if (RegOpenKeyExA(cls, name, 0, KEY_READ, &sub) != ERROR_SUCCESS) continue;
                        if (RegQueryValueExA(sub, "HardwareInformation.qwMemorySize", NULL, &type, (BYTE*)&q, &sz) == ERROR_SUCCESS && type == REG_QWORD && q > best) best = q;
                        RegCloseKey(sub);
                    }
                    RegCloseKey(cls);
                }
                if (best > g_vramTotal) g_vramTotal = best;
            }
            if (!g_ad3 && SUCCEEDED(IDXGIAdapter_QueryInterface(ad, &kIidAdapter3, (void**)&a3))) g_ad3 = a3;   // (kept)
        }
        if (ad) IDXGIAdapter_Release(ad); if (dd) IDXGIDevice_Release(dd); }
    return ok;
}
static void Draw(IDXGISwapChain* sc, int showPanel, int showStatus) {
    ID3D11Device* dev = NULL; ID3D11DeviceContext* x = NULL; ID3D11Texture2D* bb = NULL; ID3D11RenderTargetView* rtv = NULL;
    D3D11_TEXTURE2D_DESC td; float rect[4]; D3D11_VIEWPORT vp; int k, show[2];
    // saved state
    ID3D11RenderTargetView* oRtv[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]; ID3D11DepthStencilView* oDsv; ID3D11BlendState* oBs; FLOAT oBf[4]; UINT oMask;
    ID3D11DepthStencilState* oDs; UINT oRef; ID3D11RasterizerState* oRs; D3D11_VIEWPORT oVp[VP_MAX]; UINT oNvp;
    ID3D11InputLayout* oIl; D3D11_PRIMITIVE_TOPOLOGY oTop; ID3D11VertexShader* oVs; ID3D11PixelShader* oPs; ID3D11GeometryShader* oGs;
    ID3D11HullShader* oHs; ID3D11DomainShader* oDsh; ID3D11Buffer* oCb; ID3D11ShaderResourceView* oSrv; ID3D11SamplerState* oSmp;
    ID3D11ClassInstance* ci[1]; UINT nci; int i;
    if (FAILED(IDXGISwapChain_GetDevice(sc, &kIidDevice, (void**)&dev)) || !dev) return;
    if (dev != R.dev && !R.failed && !ResInit(dev)) R.failed = 1;
    if (!R.vs || FAILED(IDXGISwapChain_GetBuffer(sc, 0, &kIidTex2D, (void**)&bb)) || !bb) { ID3D11Device_Release(dev); return; }
    ID3D11Texture2D_GetDesc(bb, &td); g_bbW = (int)td.Width; g_bbH = (int)td.Height;
    if (FAILED(ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource*)bb, NULL, &rtv))) rtv = NULL;   // (made and released every frame:
    ID3D11Texture2D_Release(bb);                                                                         //  no reference kept, resizing works)
    ID3D11Device_GetImmediateContext(dev, &x);
    show[0] = showPanel; show[1] = showStatus;
    if (rtv && x) {
        EnterCriticalSection(&g_lock);                           // new pictures from the stats thread: upload
        for (k = 0; k < 2; k++) {
            Pic* q = &g_pic[k];
            if (!show[k] || !q->pix || q->seq == R.t[k].seq) continue;
            if (R.t[k].tw != q->w || R.t[k].th != q->h) {
                D3D11_TEXTURE2D_DESC d; memset(&d, 0, sizeof d);
                Release((IUnknown**)&R.t[k].srv); Release((IUnknown**)&R.t[k].tex);
                d.Width = q->w; d.Height = q->h; d.MipLevels = 1; d.ArraySize = 1; d.Format = DXGI_FORMAT_B8G8R8A8_UNORM; d.SampleDesc.Count = 1;
                d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                if (SUCCEEDED(ID3D11Device_CreateTexture2D(dev, &d, NULL, &R.t[k].tex)) && SUCCEEDED(ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource*)R.t[k].tex, NULL, &R.t[k].srv)))
                    { R.t[k].tw = q->w; R.t[k].th = q->h; }
                else { Release((IUnknown**)&R.t[k].srv); Release((IUnknown**)&R.t[k].tex); R.t[k].tw = R.t[k].th = 0; }
            }
            if (R.t[k].tex) ID3D11DeviceContext_UpdateSubresource(x, (ID3D11Resource*)R.t[k].tex, 0, NULL, q->pix, q->w * 4, 0);
            R.t[k].seq = q->seq;
        }
        LeaveCriticalSection(&g_lock);
    }
    for (k = 0; k < 2; k++) if (!R.t[k].srv) show[k] = 0;
    if (rtv && x && (show[0] || show[1])) {
        int m = g_bbH / 90 > 4 ? g_bbH / 90 : 4;
        // save what is changed
        ID3D11DeviceContext_OMGetRenderTargets(x, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, oRtv, &oDsv);
        ID3D11DeviceContext_OMGetBlendState(x, &oBs, oBf, &oMask); ID3D11DeviceContext_OMGetDepthStencilState(x, &oDs, &oRef);
        ID3D11DeviceContext_RSGetState(x, &oRs); oNvp = VP_MAX; ID3D11DeviceContext_RSGetViewports(x, &oNvp, oVp);
        ID3D11DeviceContext_IAGetInputLayout(x, &oIl); ID3D11DeviceContext_IAGetPrimitiveTopology(x, &oTop);
        nci = 0; ID3D11DeviceContext_VSGetShader(x, &oVs, NULL, &nci); nci = 0; ID3D11DeviceContext_PSGetShader(x, &oPs, NULL, &nci);
        nci = 0; ID3D11DeviceContext_GSGetShader(x, &oGs, NULL, &nci); nci = 0; ID3D11DeviceContext_HSGetShader(x, &oHs, NULL, &nci);
        nci = 0; ID3D11DeviceContext_DSGetShader(x, &oDsh, NULL, &nci);
        ID3D11DeviceContext_VSGetConstantBuffers(x, 0, 1, &oCb); ID3D11DeviceContext_PSGetShaderResources(x, 0, 1, &oSrv); ID3D11DeviceContext_PSGetSamplers(x, 0, 1, &oSmp);
        // draw
        vp.TopLeftX = vp.TopLeftY = 0; vp.Width = (float)td.Width; vp.Height = (float)td.Height; vp.MinDepth = 0; vp.MaxDepth = 1;
        ID3D11DeviceContext_OMSetRenderTargets(x, 1, &rtv, NULL);
        ID3D11DeviceContext_OMSetBlendState(x, R.bs, NULL, 0xffffffff); ID3D11DeviceContext_OMSetDepthStencilState(x, R.ds, 0);
        ID3D11DeviceContext_RSSetState(x, R.rs); ID3D11DeviceContext_RSSetViewports(x, 1, &vp);
        ID3D11DeviceContext_IASetInputLayout(x, NULL); ID3D11DeviceContext_IASetPrimitiveTopology(x, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        ID3D11DeviceContext_VSSetShader(x, R.vs, NULL, 0); ID3D11DeviceContext_PSSetShader(x, R.ps, NULL, 0);
        ID3D11DeviceContext_GSSetShader(x, NULL, NULL, 0); ID3D11DeviceContext_HSSetShader(x, NULL, NULL, 0); ID3D11DeviceContext_DSSetShader(x, NULL, NULL, 0);
        ID3D11DeviceContext_VSSetConstantBuffers(x, 0, 1, &R.cb); ID3D11DeviceContext_PSSetSamplers(x, 0, 1, &R.smp);
        for (k = 0; k < 2; k++) if (show[k]) {                   // the panel top left, the status line bottom left
            int tw = R.t[k].tw < (int)td.Width - m ? R.t[k].tw : (int)td.Width - m, th = R.t[k].th < (int)td.Height - m ? R.t[k].th : (int)td.Height - m;
            int top = k == 0 ? m : (int)td.Height - m - th;
            rect[0] = -1.0f + 2.0f * m / td.Width; rect[1] = 1.0f - 2.0f * top / td.Height;
            rect[2] = -1.0f + 2.0f * (m + tw) / td.Width; rect[3] = 1.0f - 2.0f * (top + th) / td.Height;
            ID3D11DeviceContext_UpdateSubresource(x, (ID3D11Resource*)R.cb, 0, NULL, rect, 0, 0);
            ID3D11DeviceContext_PSSetShaderResources(x, 0, 1, &R.t[k].srv);
            ID3D11DeviceContext_Draw(x, 4, 0);
        }
        // restore
        ID3D11DeviceContext_OMSetRenderTargets(x, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, oRtv, oDsv);
        ID3D11DeviceContext_OMSetBlendState(x, oBs, oBf, oMask); ID3D11DeviceContext_OMSetDepthStencilState(x, oDs, oRef);
        ID3D11DeviceContext_RSSetState(x, oRs); ID3D11DeviceContext_RSSetViewports(x, oNvp, oVp);
        ID3D11DeviceContext_IASetInputLayout(x, oIl); ID3D11DeviceContext_IASetPrimitiveTopology(x, oTop);
        ID3D11DeviceContext_VSSetShader(x, oVs, NULL, 0); ID3D11DeviceContext_PSSetShader(x, oPs, NULL, 0); ID3D11DeviceContext_GSSetShader(x, oGs, NULL, 0);
        ID3D11DeviceContext_HSSetShader(x, oHs, NULL, 0); ID3D11DeviceContext_DSSetShader(x, oDsh, NULL, 0);
        ID3D11DeviceContext_VSSetConstantBuffers(x, 0, 1, &oCb); ID3D11DeviceContext_PSSetShaderResources(x, 0, 1, &oSrv); ID3D11DeviceContext_PSSetSamplers(x, 0, 1, &oSmp);
        for (i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; i++) if (oRtv[i]) ID3D11RenderTargetView_Release(oRtv[i]);
        if (oDsv) ID3D11DepthStencilView_Release(oDsv); if (oBs) ID3D11BlendState_Release(oBs); if (oDs) ID3D11DepthStencilState_Release(oDs);
        if (oRs) ID3D11RasterizerState_Release(oRs); if (oIl) ID3D11InputLayout_Release(oIl); if (oVs) ID3D11VertexShader_Release(oVs);
        if (oPs) ID3D11PixelShader_Release(oPs); if (oGs) ID3D11GeometryShader_Release(oGs); if (oHs) ID3D11HullShader_Release(oHs);
        if (oDsh) ID3D11DomainShader_Release(oDsh); if (oCb) ID3D11Buffer_Release(oCb); if (oSrv) ID3D11ShaderResourceView_Release(oSrv);
        if (oSmp) ID3D11SamplerState_Release(oSmp);
        (void)ci;
    }
    if (rtv) ID3D11RenderTargetView_Release(rtv);
    if (x) ID3D11DeviceContext_Release(x);
    ID3D11Device_Release(dev);
}

// ---- public -----------------------------------------------------------------------------------------------------------------
void PerfOv_Set(int on) {
    if (!g_lockInit) { InitializeCriticalSection(&g_lock); g_lockInit = 1; }
    g_on = on < 0 ? !g_on : on != 0;
    if (g_on) EnsureThread();
    if (g_wake) SetEvent(g_wake);
    OLog("perf overlay: %s", g_on ? "on" : "off");
}
int PerfOv_On(void) { return g_on; }
void PerfOv_Status(const char* text) {
    wchar_t w[128]; int n;
    if (!text || !text[0]) { g_status[0] = 0; return; }          // (a single store: nothing to tear)
    n = MultiByteToWideChar(1252, 0, text, -1, w, 128); if (n <= 0) return; w[127] = 0;
    g_statusTick = GetTickCount();
    if (!wcscmp(w, g_status)) return;
    EnsureThread();
    EnterCriticalSection(&g_lock); wcscpy(g_status, w); InterlockedIncrement(&g_statusSeq); LeaveCriticalSection(&g_lock);
    SetEvent(g_wake);
}
void PerfOv_Present(void* swapChain) {
    static int prevKey; double now = Now(); int key;
    if (g_lastPresent > 0 && now - g_lastPresent < 5000) { g_ft[g_ftW & (FT_N - 1)] = (float)(now - g_lastPresent); InterlockedIncrement(&g_ftW); }
    g_lastPresent = now;
    // Condor reads the keyboard raw (DirectInput), so Ctrl+Shift do not keep it from acting on the letter too (Ctrl+Shift+P paused
    // the game): R is a letter Condor's default key assignments (controls.ini) do not use.
    key = (GetAsyncKeyState('R') & 0x8000) && (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_SHIFT) & 0x8000);
    if (key && !prevKey) PerfOv_Set(-1);
    prevKey = key;
    // the panel; the status line once its picture shows the current text (not an older line)
    {   int st = StatusShown() && g_pic[1].statusSeq == g_statusSeq;
        if (swapChain && (g_on || st)) Draw((IDXGISwapChain*)swapChain, g_on, st); }
}
