// Inline hooks on native ARM64 code inside CHPE images.
//
// On Windows on ARM a 32-bit x86 process loads many system DLLs (d3d11.dll among them) from SyChpe32: x86 PE files whose
// code is mostly native ARM64 ("compiled hybrid PE"). The emulator runs x86 code; a call into one of the image's ARM64
// code ranges runs natively. An x86 detour (Dobby) written over such a function puts x86 bytes into ARM64 code and
// crashes with STATUS_ILLEGAL_INSTRUCTION. Here the hook is built in ARM64 instead, from how the image's own compiled code
// calls x86 code (worked out from SyChpe32\d3d11.dll of Windows 11 ARM64, CHPE metadata version 4):
//
//  - The target's first instruction is replaced by `b stub` (one aligned 4-byte store). The stub is allocated within
//    +-128 MB of the target:
//        stub:  ldr  w16, =passFlag
//               ldr  w16, [x16]
//               cbnz w16, pass
//               ldr  w9, =x86Hook
//               b    exitThunk
//        pass:  <the target's first instruction, relocated>
//               b    target+4
//  - exitThunk is one of the image's own compiler-generated exit thunks with the right signature, found by pattern. It
//    stores the argument registers as an x86 stack frame, links an x86 SEH record (x26 = x86 TEB, handler from the
//    ExceptionHandler slot), and calls the x86 function in x9 through the DispatchCall slot of the CHPE metadata. It has
//    to be the image's own thunk, not a copy: when the x86 function returns, the emulator continues natively only if
//    the return address lies in one of the image's ARM64 code ranges.
//  - The x86 hook calls the original through `target` itself, exactly like the game does; the emulator enters it via
//    the image's entry thunk, which lands on our `b stub`. While the hook runs, *passFlag is non-zero, so the stub runs
//    the original. No ARM64 code of ours is ever called from x86 code.
//
// Build with -DCHPE_HOOK_TEST for an offline test of the pattern search and the code generation on a host machine.
#include "chpe_hook.h"
#include <stdio.h>
#include <string.h>

#ifndef CHPE_HOOK_TEST
#include <windows.h>
#define READABLE(p, n) (!IsBadReadPtr((const void*)(p), (UINT_PTR)(n)))
#else
#define READABLE(p, n) 1
#endif

typedef struct {
    const uint8_t* mem;       // where the image can be read
    uint32_t va;              // address of the image in the (32-bit) process
    uint32_t size;            // SizeOfImage
    const uint32_t* meta;     // IMAGE_CHPE_METADATA_X86 as dwords
    const uint32_t* ranges;   // IMAGE_CHPE_RANGE_ENTRY[]: {StartOffset (bit 0 = native ARM64), Length}
    uint32_t nranges;
} ChpeImage;

// IMAGE_CHPE_METADATA_X86 fields (dword index); all slot fields are RVAs of pointer slots the loader fills in
enum { META_VERSION = 0, META_RANGES = 1, META_NRANGES = 2, META_EXCEPTION_HANDLER = 3, META_DISPATCH_CALL = 4,
       META_POSTCALL = 12 /* called after DispatchCall unless w5 bit 31 is set (version 4) */, META_MIN_DWORDS = 16 };

static uint32_t Rd32(const void* p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint16_t Rd16(const void* p) { uint16_t v; memcpy(&v, p, 2); return v; }

static int ChpeParse(const uint8_t* mem, uint32_t va, ChpeImage* im) {
    const uint8_t *nt, *opt, *lc;
    uint32_t lfanew, lcRva, metaRva;
    memset(im, 0, sizeof *im);
    if (!READABLE(mem, 0x40) || mem[0] != 'M' || mem[1] != 'Z') return 0;
    lfanew = Rd32(mem + 0x3c);
    if (lfanew > 0x1000) return 0;
    nt = mem + lfanew;
    if (!READABLE(nt, 24 + 96 + 16 * 8) || Rd32(nt) != 0x00004550 || Rd16(nt + 4) != 0x014c) return 0;   // PE, i386
    opt = nt + 24;
    if (Rd16(opt) != 0x10b) return 0;                                                                     // PE32
    im->size = Rd32(opt + 56);
    lcRva = Rd32(opt + 96 + 10 * 8);                                                 // IMAGE_DIRECTORY_ENTRY_LOAD_CONFIG
    if (!lcRva || lcRva + 128 > im->size) return 0;
    lc = mem + lcRva;
    if (!READABLE(lc, 128) || Rd32(lc) < 128) return 0;
    if (!Rd32(lc + 124)) return 0;                                    // IMAGE_LOAD_CONFIG_DIRECTORY32.CHPEMetadataPointer (VA)
    metaRva = Rd32(lc + 124) - va;
    if (metaRva + META_MIN_DWORDS * 4 > im->size || !READABLE(mem + metaRva, META_MIN_DWORDS * 4)) return 0;
    im->meta = (const uint32_t*)(mem + metaRva);
    im->nranges = im->meta[META_NRANGES];
    if (im->meta[META_RANGES] >= im->size || !im->nranges || im->nranges > 4096) return 0;
    im->ranges = (const uint32_t*)(mem + im->meta[META_RANGES]);
    if (!READABLE(im->ranges, im->nranges * 8)) return 0;
    im->mem = mem; im->va = va;
    return 1;
}

// the native ARM64 range [*start, *end) that contains rva, 0 if rva is not native code
static int ChpeNativeRange(const ChpeImage* im, uint32_t rva, uint32_t* start, uint32_t* end) {
    uint32_t i;
    for (i = 0; i < im->nranges; i++) {
        uint32_t s = im->ranges[2 * i] & ~1u, n = im->ranges[2 * i + 1];
        if ((im->ranges[2 * i] & 1u) && rva >= s && rva - s < n) { if (start) *start = s; if (end) *end = s + n; return 1; }
    }
    return 0;
}

// ---- ARM64 encoding -----------------------------------------------------------------------------------------------
static int64_t AdrpPage(uint32_t pc, uint32_t w) {
    int64_t imm = (int64_t)((((w >> 5) & 0x7FFFF) << 2) | ((w >> 29) & 3));
    if (imm & (1 << 20)) imm -= (int64_t)1 << 21;
    return (int64_t)(pc & ~0xFFFu) + imm * 4096;
}
static int EncB(uint32_t from, uint32_t to, uint32_t* out) {               // b to
    int64_t d = (int64_t)to - (int64_t)from;
    if ((d & 3) || d < -(1LL << 27) || d >= (1LL << 27)) return 0;
    *out = 0x14000000u | (uint32_t)((d >> 2) & 0x3FFFFFF);
    return 1;
}
static int EncLdrLitW(unsigned rt, uint32_t from, uint32_t to, uint32_t* out) {   // ldr wRt, to
    int64_t d = (int64_t)to - (int64_t)from;
    if ((d & 3) || d < -(1LL << 20) || d >= (1LL << 20)) return 0;
    *out = 0x18000000u | (uint32_t)(((d >> 2) & 0x7FFFF) << 5) | rt;
    return 1;
}
static int EncCbnzW(unsigned rt, uint32_t from, uint32_t to, uint32_t* out) {     // cbnz wRt, to
    int64_t d = (int64_t)to - (int64_t)from;
    if ((d & 3) || d < -(1LL << 20) || d >= (1LL << 20)) return 0;
    *out = 0x35000000u | (uint32_t)(((d >> 2) & 0x7FFFF) << 5) | rt;
    return 1;
}
// instructions that cannot simply be copied elsewhere: they use the PC, or they branch
static int IsPcRelative(uint32_t i) {
    if ((i & 0x1F000000u) == 0x10000000u) return 1;    // adr, adrp
    if ((i & 0x7C000000u) == 0x14000000u) return 1;    // b, bl
    if ((i & 0xFE000000u) == 0x54000000u) return 1;    // b.cond, bc.cond
    if ((i & 0x7E000000u) == 0x34000000u) return 1;    // cbz, cbnz
    if ((i & 0x7E000000u) == 0x36000000u) return 1;    // tbz, tbnz
    if ((i & 0x3B000000u) == 0x18000000u) return 1;    // ldr / ldrsw / prfm (literal), also SIMD
    if ((i & 0xFE000000u) == 0xD6000000u) return 1;    // br, blr, ret, eret ... (register branches)
    return 0;
}

// ---- the image's exit thunk for (u32, u32, u32, float, u32) __stdcall ------------------------------------------------
// From SyChpe32\d3d11.dll (rva 0x185e98). Words 9/10, 20/21 and 26/27 are adrp + ldr pairs that load the
// ExceptionHandler, DispatchCall and post-call slots; their immediates depend on where the thunk is, so they are
// compared without immediates and then resolved and checked against the metadata.
static const uint32_t kExitThunk5[40] = {
    0xa9bb53f3, 0xa9015bf5, 0xa90263f7, 0xa9036bf9, 0xa90473fb, 0x29be7bfd, 0x910003fd, 0xd10083ff,  //  0 save x19..x30, frame, sub sp,#0x20
    0xb940034a, 0xb0000d48, 0xb940150b, 0x910023a8, 0xbd000fe0, 0xb90013e3, 0xb9000be2, 0xb900010a,  //  8 ldr w10,[x26]; handler; s0 @+c, w3 @+10, w2 @+8
    0x910033a8, 0xb900010b, 0x910023a8, 0xb9000348, 0xb0000d48, 0xb9400910, 0x290007e0, 0xd63f0200,  // 16 SEH record -> fs:[0]; DispatchCall; w0,w1 @+0; blr
    0xd503201f, 0x37f80085, 0xb0000d50, 0xb9402a10, 0xd63f0200, 0x910023a8, 0xb9400108, 0xb9000348,  // 24 nop; tbnz w5,#31; post-call; unlink SEH
    0x910003bf, 0x28c27bfd, 0xa94473fb, 0xf9401bf9, 0xa94263f7, 0xa9415bf5, 0xa8c553f3, 0xd65f03c0,  // 32 restore, ret
};
static const unsigned kExitThunk5Adrp[3] = { 9, 20, 26 };                 // each followed by its ldr
static const unsigned kExitThunk5Slot[3] = { META_EXCEPTION_HANDLER, META_DISPATCH_CALL, META_POSTCALL };

static int MatchExitThunk5(const ChpeImage* im, uint32_t rva) {
    const uint8_t* p = im->mem + rva;
    unsigned k, j;
    for (k = 0; k < 40; k++) {
        uint32_t w = Rd32(p + 4 * k), m = 0xFFFFFFFFu;
        for (j = 0; j < 3; j++) {
            if (k == kExitThunk5Adrp[j]) m = 0x9F00001Fu;              // adrp: opcode + Rd
            else if (k == kExitThunk5Adrp[j] + 1) m = 0xFFC003FFu;     // ldr w, [x, #imm]: imm free
        }
        if ((w & m) != (kExitThunk5[k] & m)) return 0;
    }
    for (j = 0; j < 3; j++) {                                              // the slots must be the metadata's
        unsigned k2 = kExitThunk5Adrp[j];
        uint32_t a = Rd32(p + 4 * k2), l = Rd32(p + 4 * (k2 + 1));
        int64_t slot = AdrpPage(im->va + rva + 4 * k2, a) + ((l >> 10) & 0xFFF) * 4 - im->va;
        if (slot != (int64_t)im->meta[kExitThunk5Slot[j]]) return 0;
    }
    return 1;
}

// rva of the first matching exit thunk, 0 if none
static uint32_t FindExitThunk5(const ChpeImage* im) {
    uint32_t i, r;
    for (i = 0; i < im->nranges; i++) {
        uint32_t s = im->ranges[2 * i] & ~1u, n = im->ranges[2 * i + 1];
        if (!(im->ranges[2 * i] & 1u) || n < 160 || s + n > im->size) continue;
        if (!READABLE(im->mem + s, n)) continue;
        for (r = s; r + 160 <= s + n; r += 4)
            if (Rd32(im->mem + r) == kExitThunk5[0] && MatchExitThunk5(im, r)) return r;
    }
    return 0;
}

// everything except touching memory: checks and the stub's code (9 words) and the patch word for the target
static int Prepare(const ChpeImage* im, uint32_t target, uint32_t stubVa, uint32_t flagAddr, uint32_t hook,
                   uint32_t stub[9], uint32_t* patch, uint32_t* thunkRva, char* msg, size_t msgSize) {
    uint32_t trva = target - im->va, rs, re, orig, thunk;
    int ok = 1;
    if (im->meta[META_VERSION] < 4) { snprintf(msg, msgSize, "CHPE metadata version %u, need 4", im->meta[META_VERSION]); return -1; }
    if (target & 3) { snprintf(msg, msgSize, "target %08x not 4-byte aligned", target); return -1; }
    if (!ChpeNativeRange(im, trva, &rs, &re) || trva + 8 > re) { snprintf(msg, msgSize, "target %08x is not native ARM64 code", target); return -1; }
    orig = Rd32(im->mem + trva);
    if (IsPcRelative(orig)) { snprintf(msg, msgSize, "first instruction %08x of the target uses the PC, not relocatable", orig); return -1; }
    *thunkRva = FindExitThunk5(im);
    if (!*thunkRva) { snprintf(msg, msgSize, "no exit thunk for (u32,u32,u32,float,u32) found in the image"); return -1; }
    thunk = im->va + *thunkRva;
    ok &= EncLdrLitW(16, stubVa + 0, stubVa + 28, &stub[0]);     // ldr  w16, =passFlag
    stub[1] = 0xB9400210u;                                        // ldr  w16, [x16]
    ok &= EncCbnzW(16, stubVa + 8, stubVa + 20, &stub[2]);       // cbnz w16, pass
    ok &= EncLdrLitW(9, stubVa + 12, stubVa + 32, &stub[3]);     // ldr  w9, =x86Hook
    ok &= EncB(stubVa + 16, thunk, &stub[4]);                     // b    exitThunk
    stub[5] = orig;                                               // pass: first instruction of the target
    ok &= EncB(stubVa + 24, target + 4, &stub[6]);                // b    target+4
    stub[7] = flagAddr;
    stub[8] = hook;
    ok &= EncB(target, stubVa, patch);                            // target: b stub
    if (!ok) { snprintf(msg, msgSize, "stub at %08x out of branch range", stubVa); return -1; }
    return 0;
}

#ifndef CHPE_HOOK_TEST
static int GetImage(const void* addr, ChpeImage* im) {
    HMODULE mod = NULL;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)addr, &mod) || !mod) return 0;
    return ChpeParse((const uint8_t*)mod, (uint32_t)(uintptr_t)mod, im);
}

int Chpe_IsNativeCode(const void* addr) {
    ChpeImage im;
    if (!addr || !GetImage(addr, &im)) return 0;
    return ChpeNativeRange(&im, (uint32_t)(uintptr_t)addr - im.va, NULL, NULL);
}

// one committed RWX page within +-100 MB of a (branch range is +-128 MB)
static void* AllocNear(uint32_t a) {
    SYSTEM_INFO si;
    uint32_t g, base, d;
    int k;
    GetSystemInfo(&si);
    g = si.dwAllocationGranularity ? si.dwAllocationGranularity : 0x10000;
    base = a & ~(g - 1);
    for (d = g; d < (100u << 20); d += g) {
        for (k = 0; k < 2; k++) {
            MEMORY_BASIC_INFORMATION mbi;
            uint32_t p;
            if (k == 0) { if (d > base) continue; p = base - d; } else { if (base + d < base) continue; p = base + d; }
            if (!VirtualQuery((void*)(uintptr_t)p, &mbi, sizeof mbi) || mbi.State != MEM_FREE) continue;
            {
                void* r = VirtualAlloc((void*)(uintptr_t)p, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
                if (r) return r;
            }
        }
    }
    return NULL;
}

int Chpe_HookStdcall5(void* target, void* x86Hook, volatile long* passFlag, char* msg, size_t msgSize) {
    ChpeImage im;
    uint32_t t = (uint32_t)(uintptr_t)target, code[9], patch = 0, thunkRva = 0, orig, sva;
    uint32_t* stub;
    DWORD old;
    char path[MAX_PATH] = "?";
    unsigned j;
    if (!target || !x86Hook || !passFlag) { snprintf(msg, msgSize, "bad arguments"); return -1; }
    if (!GetImage(target, &im)) { snprintf(msg, msgSize, "target %08x is not in a CHPE image", t); return -1; }
    GetModuleFileNameA((HMODULE)(uintptr_t)im.va, path, sizeof path);
    for (j = 0; j < 3; j++) {                                   // the loader must have filled the emulator's slots
        uint32_t s = im.meta[kExitThunk5Slot[j]];
        if (!s || s + 4 > im.size || !Rd32(im.mem + s)) { snprintf(msg, msgSize, "CHPE slot %u (rva %x) of %s is empty", kExitThunk5Slot[j], s, path); return -1; }
    }
    stub = (uint32_t*)AllocNear(t);
    if (!stub) { snprintf(msg, msgSize, "no free memory within branch range of %08x", t); return -1; }
    sva = (uint32_t)(uintptr_t)stub;
    if (Prepare(&im, t, sva, (uint32_t)(uintptr_t)passFlag, (uint32_t)(uintptr_t)x86Hook, code, &patch, &thunkRva, msg, msgSize)) {
        VirtualFree(stub, 0, MEM_RELEASE);
        return -1;
    }
    orig = code[5];
    memcpy(stub, code, sizeof code);
    FlushInstructionCache(GetCurrentProcess(), stub, sizeof code);
    if (!VirtualProtect(target, 4, PAGE_EXECUTE_READWRITE, &old)) {
        snprintf(msg, msgSize, "VirtualProtect on %08x failed (%lu)", t, (unsigned long)GetLastError());
        VirtualFree(stub, 0, MEM_RELEASE);
        return -1;
    }
    if ((uint32_t)InterlockedCompareExchange((volatile LONG*)target, (LONG)patch, (LONG)orig) != orig) {
        VirtualProtect(target, 4, old, &old);
        VirtualFree(stub, 0, MEM_RELEASE);
        snprintf(msg, msgSize, "first instruction of %08x changed while hooking", t);
        return -1;
    }
    VirtualProtect(target, 4, old, &old);
    FlushInstructionCache(GetCurrentProcess(), target, 4);
    snprintf(msg, msgSize, "CHPE inline hook OK: target %08x (%s +0x%x), first instruction %08x -> %08x, stub %08x, exit thunk %08x (+0x%x)",
             t, path, t - im.va, orig, patch, sva, im.va + thunkRva, thunkRva);
    return 0;
}

#else   // CHPE_HOOK_TEST: run the search and code generation on an image file mapped flat at its preferred base
#include <stdlib.h>
int main(int argc, char** argv) {
    FILE* f; long n; uint8_t* img; ChpeImage im; uint32_t va, target, stubVa, code[9], patch, thunk; char msg[256]; int i;
    if (argc < 4) { fprintf(stderr, "usage: %s flat_image va target_rva\n", argv[0]); return 2; }
    f = fopen(argv[1], "rb"); if (!f) return 2;
    fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET);
    img = (uint8_t*)malloc(n); if (fread(img, 1, n, f) != (size_t)n) return 2; fclose(f);
    va = (uint32_t)strtoul(argv[2], NULL, 0);
    target = va + (uint32_t)strtoul(argv[3], NULL, 0);
    if (!ChpeParse(img, va, &im)) { printf("not a CHPE image\n"); return 1; }
    printf("CHPE v%u, %u ranges, target native: %d\n", im.meta[0], im.nranges, ChpeNativeRange(&im, target - va, NULL, NULL));
    stubVa = (va - 0x10000) & ~0xFFFu;
    if (Prepare(&im, target, stubVa, 0x0BADF1A6, 0x71c57180, code, &patch, &thunk, msg, sizeof msg)) { printf("FAILED: %s\n", msg); return 1; }
    printf("exit thunk rva %x, patch %08x at %08x, stub at %08x:\n", thunk, patch, target, stubVa);
    for (i = 0; i < 9; i++) printf("%08x\n", code[i]);
    return 0;
}
#endif
