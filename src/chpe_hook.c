// Inline hooks on native ARM64 code inside CHPE images.
//
// On Windows on ARM a 32-bit x86 process loads many system DLLs (d3d11.dll among them) from SyChpe32: x86 PE files whose
// code is mostly native ARM64 ("compiled hybrid PE"). The emulator runs x86 code; a call into one of the image's ARM64
// code ranges runs natively. An x86 detour (Dobby) written over such a function puts x86 bytes into ARM64 code and
// crashes with STATUS_ILLEGAL_INSTRUCTION. Here the hook is built in ARM64 instead, following the convention the image's
// own compiled code uses to call x86 code (worked out from SyChpe32\d3d11.dll of Windows 11 ARM64, CHPE metadata v4):
//
//  - The target's first three instructions are replaced (each an aligned 4-byte store):
//        target+0:  b    stub
//        target+4:  blr  x16          ; the DispatchCall of the stub, made from inside the image
//        target+8:  b    stub.back
//    The stub is allocated within branch range of the target. It first decides between hook and original:
//        ldr w16, =passFlag ; ldr w16, [x16] ; cbnz w16, pass ; ldr w9, =x86Hook
//    then calls x86Hook like the image's compiled exit thunks do: it saves x19..x30, stores the argument registers as
//    the x86 stack frame, links an x86 SEH record (x26 = x86 TEB, handler from the ExceptionHandler slot), loads the
//    DispatchCall slot into x16 and jumps to target+4. back: it calls the post-call slot unless w5 bit 31 is set,
//    unlinks the SEH record and returns to the target's caller.
//        pass: <the target's first three instructions, relocated> ; b target+12
//  - Why the call is made from target+4: when the x86 function returns, the emulator continues natively only for a
//    proper return site. A return to padding outside every function (but inside an ARM64 code range) was executed as
//    x86 code. target+8 is what compiled code has: inside a function listed in .pdata, right after a `blr`.
//  - The x86 hook calls the original through `target` itself, exactly like the game does; the emulator enters it via
//    the function's entry thunk, which lands on our `b stub`. While the hook runs, *passFlag is non-zero, so the stub
//    runs the original. No ARM64 code of ours is ever called from x86 code.
//  - Conditions checked before anything is written: target is the start of a function in .pdata that is at least 12
//    bytes long, its first three instructions do not use the PC, and no direct branch in the image's ARM64 code goes to
//    target+4 or target+8.
//
// Build with -DCHPE_HOOK_TEST for an offline test of the code generation on a host machine.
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
    const uint32_t* pdata;    // ARM64 RUNTIME_FUNCTION[]: {BeginAddress, UnwindData}, sorted by BeginAddress
    uint32_t npdata;
} ChpeImage;

// IMAGE_CHPE_METADATA_X86 fields (dword index); the slot fields are RVAs of pointer slots the loader fills in
enum { META_VERSION = 0, META_RANGES = 1, META_NRANGES = 2, META_EXCEPTION_HANDLER = 3, META_DISPATCH_CALL = 4,
       META_POSTCALL = 12 /* called after DispatchCall unless w5 bit 31 is set (version 4) */, META_MIN_DWORDS = 16 };

static uint32_t Rd32(const void* p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint16_t Rd16(const void* p) { uint16_t v; memcpy(&v, p, 2); return v; }

static int ChpeParse(const uint8_t* mem, uint32_t va, ChpeImage* im) {
    const uint8_t *nt, *opt, *lc;
    uint32_t lfanew, lcRva, metaRva, pdRva, pdSize;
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
    pdRva = Rd32(opt + 96 + 3 * 8); pdSize = Rd32(opt + 96 + 3 * 8 + 4);              // IMAGE_DIRECTORY_ENTRY_EXCEPTION
    if (pdRva && pdSize >= 8 && pdRva + pdSize <= im->size && READABLE(mem + pdRva, pdSize)) {
        im->pdata = (const uint32_t*)(mem + pdRva);
        im->npdata = pdSize / 8;
    }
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

// end (rva) of the ARM64 function that starts at rva `begin` according to .pdata; 0 if there is no such entry
static uint32_t FunctionEnd(const ChpeImage* im, uint32_t begin) {
    uint32_t lo = 0, hi = im->npdata, unwind;
    while (lo < hi) {                                                     // entries are sorted by BeginAddress
        uint32_t mid = (lo + hi) / 2;
        if (im->pdata[2 * mid] < begin) lo = mid + 1; else hi = mid;
    }
    if (lo >= im->npdata || im->pdata[2 * lo] != begin) return 0;
    unwind = im->pdata[2 * lo + 1];
    if (unwind & 3) return begin + ((unwind >> 2) & 0x7FF) * 4;          // packed unwind data: FunctionLength in bits 2..12
    if (unwind + 4 > im->size || !READABLE(im->mem + unwind, 4)) return 0;
    return begin + (Rd32(im->mem + unwind) & 0x3FFFF) * 4;                // .xdata header: FunctionLength in bits 0..17
}

// ---- ARM64 encoding -----------------------------------------------------------------------------------------------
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
static int64_t SignExt(uint32_t v, unsigned bits) { return (v & (1u << (bits - 1))) ? (int64_t)v - ((int64_t)1 << bits) : (int64_t)v; }
// destination (rva) of a direct branch or adr at rva pc; 0 if the instruction is none of those
static int BranchDest(uint32_t i, uint32_t pc, int64_t* dst) {
    if ((i & 0x7C000000u) == 0x14000000u) { *dst = pc + SignExt(i & 0x3FFFFFF, 26) * 4; return 1; }               // b, bl
    if ((i & 0xFF000010u) == 0x54000000u || (i & 0x7E000000u) == 0x34000000u) {                                    // b.cond, cbz, cbnz
        *dst = pc + SignExt((i >> 5) & 0x7FFFF, 19) * 4; return 1; }
    if ((i & 0x7E000000u) == 0x36000000u) { *dst = pc + SignExt((i >> 5) & 0x3FFF, 14) * 4; return 1; }           // tbz, tbnz
    if ((i & 0x9F000000u) == 0x10000000u) { *dst = pc + SignExt((((i >> 5) & 0x7FFFF) << 2) | ((i >> 29) & 3), 21); return 1; } // adr
    return 0;
}
// 1 if a direct branch (or adr) anywhere in the image's ARM64 code goes to rva a or rva b
static int AnyBranchTo(const ChpeImage* im, uint32_t a, uint32_t b) {
    uint32_t i, r;
    for (i = 0; i < im->nranges; i++) {
        uint32_t s = im->ranges[2 * i] & ~1u, n = im->ranges[2 * i + 1];
        if (!(im->ranges[2 * i] & 1u) || s + n > im->size || !READABLE(im->mem + s, n)) continue;
        for (r = s; r + 4 <= s + n; r += 4) {
            int64_t d;
            if (BranchDest(Rd32(im->mem + r), r, &d) && (d == a || d == b)) return 1;
        }
    }
    return 0;
}

// ---- the stub -------------------------------------------------------------------------------------------------------
// 0 marks words that are filled in by Prepare (literal loads, branches, the relocated instructions, data).
enum { S_LDR_FLAG = 0, S_CBNZ = 2, S_LDR_HOOK = 3, S_LDR_EH = 13, S_LDR_DC = 24, S_B_CALL = 27, S_BACK = 28,
       S_LDR_POST = 30, S_PASS = 44, S_B_TARGET = 47,
       D_FLAG = 48, D_HOOK = 49, D_EH = 50, D_DC = 51, D_POST = 52, STUB_WORDS = 53, NREL = 3 };
static const uint32_t kStub[STUB_WORDS] = {
    0,          0xb9400210, 0,          0,             //  0 ldr w16,=flag; ldr w16,[x16]; cbnz w16,pass; ldr w9,=hook
    // exit thunk for (u32, u32, u32, float, u32) __stdcall, as the image's compiled thunks do it
    0xa9bb53f3, 0xa9015bf5, 0xa90263f7, 0xa9036bf9,    //  4 stp x19,x20,[sp,#-0x50]!; stp x21,x22 / x23,x24 / x25,x26
    0xa90473fb, 0x29be7bfd, 0x910003fd, 0xd10083ff,    //  8 stp x27,x28; stp w29,w30,[sp,#-0x10]!; mov x29,sp; sub sp,sp,#0x20
    0xb940034a, 0,          0xb940016b, 0x910023a8,    // 12 ldr w10,[x26]; ldr w11,=ehSlot; ldr w11,[x11]; add x8,x29,#8
    0xbd000fe0, 0xb90013e3, 0xb9000be2, 0xb900010a,    // 16 str s0,[sp,#0xc]; str w3,[sp,#0x10]; str w2,[sp,#8]; str w10,[x8]
    0x910033a8, 0xb900010b, 0x910023a8, 0xb9000348,    // 20 add x8,x29,#0xc; str w11,[x8]; add x8,x29,#8; str w8,[x26]  (SEH record -> fs:[0])
    0,          0xb9400210, 0x290007e0, 0,             // 24 ldr w16,=dcSlot; ldr w16,[x16]; stp w0,w1,[sp]; b target+4 (blr x16; b back)
    0xd503201f, 0x37f80085, 0,          0xb9400210,    // 28 back: nop; tbnz w5,#31,skip; ldr w16,=postSlot; ldr w16,[x16]
    0xd63f0200, 0x910023a8, 0xb9400108, 0xb9000348,    // 32 blr x16; skip: add x8,x29,#8; ldr w8,[x8]; str w8,[x26] (unlink SEH)
    0x910003bf, 0x28c27bfd, 0xa94473fb, 0xf9401bf9,    // 36 mov sp,x29; ldp w29,w30,[sp],#0x10; ldp x27,x28; ldr x25
    0xa94263f7, 0xa9415bf5, 0xa8c553f3, 0xd65f03c0,    // 40 ldp x23,x24; ldp x21,x22; ldp x19,x20,[sp],#0x50; ret
    0,          0,          0,          0,             // 44 pass: <first three instructions>; b target+12
    0, 0, 0, 0, 0,                                     // 48 data: flag addr, hook, ehSlot, dcSlot, postSlot
};

// everything except touching memory: checks, the stub's code and the three words for the target
static int Prepare(const ChpeImage* im, uint32_t target, uint32_t stubVa, uint32_t flagAddr, uint32_t hook,
                   uint32_t stub[STUB_WORDS], uint32_t orig[NREL], uint32_t patch[NREL], char* msg, size_t msgSize) {
    uint32_t trva = target - im->va, rs, re, fend, k;
#define AT(i) (stubVa + 4 * (i))
    int ok = 1;
    if (im->meta[META_VERSION] < 4) { snprintf(msg, msgSize, "CHPE metadata version %u, need 4", im->meta[META_VERSION]); return -1; }
    if (target & 3) { snprintf(msg, msgSize, "target %08x not 4-byte aligned", target); return -1; }
    if (!ChpeNativeRange(im, trva, &rs, &re) || trva + 4 * NREL > re) { snprintf(msg, msgSize, "target %08x is not native ARM64 code", target); return -1; }
    if (!im->pdata) { snprintf(msg, msgSize, "image has no .pdata"); return -1; }
    fend = FunctionEnd(im, trva);
    if (!fend) { snprintf(msg, msgSize, "target %08x is not the start of a function in .pdata", target); return -1; }
    if (fend < trva + 4 * NREL) { snprintf(msg, msgSize, "function at %08x is only %u bytes", target, fend - trva); return -1; }
    for (k = 0; k < NREL; k++) {
        orig[k] = Rd32(im->mem + trva + 4 * k);
        if (IsPcRelative(orig[k])) { snprintf(msg, msgSize, "instruction %u (%08x) of the target uses the PC, not relocatable", k, orig[k]); return -1; }
    }
    if (AnyBranchTo(im, trva + 4, trva + 8)) { snprintf(msg, msgSize, "a branch in the image goes to target+4 or target+8"); return -1; }
    memcpy(stub, kStub, sizeof kStub);
    ok &= EncLdrLitW(16, AT(S_LDR_FLAG), AT(D_FLAG), &stub[S_LDR_FLAG]);
    ok &= EncCbnzW(16, AT(S_CBNZ), AT(S_PASS), &stub[S_CBNZ]);
    ok &= EncLdrLitW(9, AT(S_LDR_HOOK), AT(D_HOOK), &stub[S_LDR_HOOK]);
    ok &= EncLdrLitW(11, AT(S_LDR_EH), AT(D_EH), &stub[S_LDR_EH]);
    ok &= EncLdrLitW(16, AT(S_LDR_DC), AT(D_DC), &stub[S_LDR_DC]);
    ok &= EncB(AT(S_B_CALL), target + 4, &stub[S_B_CALL]);
    ok &= EncLdrLitW(16, AT(S_LDR_POST), AT(D_POST), &stub[S_LDR_POST]);
    for (k = 0; k < NREL; k++) stub[S_PASS + k] = orig[k];
    ok &= EncB(AT(S_B_TARGET), target + 4 * NREL, &stub[S_B_TARGET]);
    stub[D_FLAG] = flagAddr;
    stub[D_HOOK] = hook;
    stub[D_EH] = im->va + im->meta[META_EXCEPTION_HANDLER];
    stub[D_DC] = im->va + im->meta[META_DISPATCH_CALL];
    stub[D_POST] = im->va + im->meta[META_POSTCALL];
    ok &= EncB(target, stubVa, &patch[0]);                        // target+0: b stub
    patch[1] = 0xd63f0200u;                                       // target+4: blr x16
    ok &= EncB(target + 8, AT(S_BACK), &patch[2]);                // target+8: b back
#undef AT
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

// replace one aligned code word (expected to hold `expect`) and flush; 0 on success
static int PatchWord(uint32_t va, uint32_t expect, uint32_t value) {
    DWORD old;
    int ok;
    if (!VirtualProtect((void*)(uintptr_t)va, 4, PAGE_EXECUTE_READWRITE, &old)) return -1;
    ok = (uint32_t)InterlockedCompareExchange((volatile LONG*)(uintptr_t)va, (LONG)value, (LONG)expect) == expect;
    VirtualProtect((void*)(uintptr_t)va, 4, old, &old);
    FlushInstructionCache(GetCurrentProcess(), (void*)(uintptr_t)va, 4);
    return ok ? 0 : -2;
}

int Chpe_HookStdcall5(void* target, void* x86Hook, volatile long* passFlag, char* msg, size_t msgSize) {
    ChpeImage im;
    uint32_t t = (uint32_t)(uintptr_t)target, code[STUB_WORDS], orig[NREL], patch[NREL], sva;
    uint32_t* stub;
    char path[MAX_PATH] = "?";
    static const unsigned slots[3] = { META_EXCEPTION_HANDLER, META_DISPATCH_CALL, META_POSTCALL };
    unsigned j;
    if (!target || !x86Hook || !passFlag) { snprintf(msg, msgSize, "bad arguments"); return -1; }
    if (!GetImage(target, &im)) { snprintf(msg, msgSize, "target %08x is not in a CHPE image", t); return -1; }
    GetModuleFileNameA((HMODULE)(uintptr_t)im.va, path, sizeof path);
    for (j = 0; j < 3; j++) {                                   // the loader must have filled the emulator's slots
        uint32_t s = im.meta[slots[j]];
        if (!s || s + 4 > im.size || !Rd32(im.mem + s)) { snprintf(msg, msgSize, "CHPE slot %u (rva %x) of %s is empty", slots[j], s, path); return -1; }
    }
    stub = (uint32_t*)AllocNear(t);
    if (!stub) { snprintf(msg, msgSize, "no free memory within branch range of %08x", t); return -1; }
    sva = (uint32_t)(uintptr_t)stub;
    if (Prepare(&im, t, sva, (uint32_t)(uintptr_t)passFlag, (uint32_t)(uintptr_t)x86Hook, code, orig, patch, msg, msgSize)) {
        VirtualFree(stub, 0, MEM_RELEASE);
        return -1;
    }
    memcpy(stub, code, sizeof code);
    FlushInstructionCache(GetCurrentProcess(), stub, sizeof code);
    // +4 and +8 first, +0 last: until +0 is written nobody reaches +4/+8 (callers always enter at +0; the hook is
    // installed from the render thread, which is the one that calls this function)
    for (j = 2; j >= 1; j--) {
        if (PatchWord(t + 4 * j, orig[j], patch[j])) {
            if (j == 1) PatchWord(t + 8, patch[2], orig[2]);
            VirtualFree(stub, 0, MEM_RELEASE);
            snprintf(msg, msgSize, "could not write instruction %u of %08x", j, t);
            return -1;
        }
    }
    if (PatchWord(t, orig[0], patch[0])) {
        PatchWord(t + 4, patch[1], orig[1]);
        PatchWord(t + 8, patch[2], orig[2]);
        VirtualFree(stub, 0, MEM_RELEASE);
        snprintf(msg, msgSize, "could not write the first instruction of %08x (changed while hooking?)", t);
        return -1;
    }
    snprintf(msg, msgSize, "CHPE inline hook OK: target %08x (%s +0x%x), %08x %08x %08x -> %08x %08x %08x, stub %08x",
             t, path, t - im.va, orig[0], orig[1], orig[2], patch[0], patch[1], patch[2], sva);
    return 0;
}

#else   // CHPE_HOOK_TEST: run the code generation on an image file mapped flat at its preferred base
#include <stdlib.h>
int main(int argc, char** argv) {
    FILE* f; long n; uint8_t* img; ChpeImage im; uint32_t va, target, stubVa, code[STUB_WORDS], orig[NREL], patch[NREL]; char msg[256]; int i;
    if (argc < 4) { fprintf(stderr, "usage: %s flat_image va target_rva\n", argv[0]); return 2; }
    f = fopen(argv[1], "rb"); if (!f) return 2;
    fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET);
    img = (uint8_t*)malloc(n); if (fread(img, 1, n, f) != (size_t)n) return 2; fclose(f);
    va = (uint32_t)strtoul(argv[2], NULL, 0);
    target = va + (uint32_t)strtoul(argv[3], NULL, 0);
    if (!ChpeParse(img, va, &im)) { printf("not a CHPE image\n"); return 1; }
    printf("CHPE v%u, %u ranges, %u pdata entries, target native: %d, function end rva %x\n", im.meta[0], im.nranges, im.npdata,
           ChpeNativeRange(&im, target - va, NULL, NULL), FunctionEnd(&im, target - va));
    stubVa = (va - 0x10000) & ~0xFFFu;
    if (Prepare(&im, target, stubVa, 0x0BADF1A0, 0x71c57180, code, orig, patch, msg, sizeof msg)) { printf("FAILED: %s\n", msg); return 1; }
    printf("target %08x stub %08x patch %08x %08x %08x\n", target, stubVa, patch[0], patch[1], patch[2]);
    for (i = 0; i < STUB_WORDS; i++) printf("%08x\n", code[i]);
    return 0;
}
#endif
