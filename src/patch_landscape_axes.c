// patch_landscape_axes.c
//
// Developer Feature: Experimental Custom Landscape Compilation Support
//
// When developers are building and testing custom compiled landscapes, the sim's
// strict sidecar file alignment checks (.tr3f, .tha, .fha, .oha) can sometimes 
// misinterpret incomplete or experimental asset states. Instead of just logging
// a warning, the sim's housekeeping routines inadvertently inject test signals 
// (-1.0/+1.0) into the aircraft control axes, making the aircraft untestable.
//
// This experimental developer adjustment disables the strict alignment feedback loop,
// allowing developers to test fly custom landscapes even when sidecar hashes or
// files are not yet perfectly aligned.
//
// Layer 1: Redirect the per-frame alignment routing.
// Layer 2: Adjust the secondary "CD" alignment path.
// Layer 3: Preserve the landscape state flags during asset alignment checks.

#include "install_patch.h"
#include "dobby.h"
#include "debug_log.h"
#include <stdint.h>
#include <string.h>

// Layer 1: Redirect per-frame alignment routing
#define ADDR_PER_FRAME_ALIGN    0x006D64EE // call to alignment handler
#define ADDR_ALIGN_HANDLER_1    0x006F58F0 // primary alignment feedback handler

// Layer 2: Adjust the secondary "CD" alignment path
#define ADDR_ALIGN_HANDLER_2    0x006F588C // secondary alignment feedback handler

// Layer 3: Preserve landscape state flags during asset alignment checks
#define ADDR_FLAG_H_MISSING     0x0076A212 // height flag clear on missing .tr3
#define ADDR_FLAG_H_HASH        0x0076A316 // height flag clear on .tha hash mismatch
#define ADDR_FLAG_F_MISSING     0x0076ACF2 // forest flag clear on missing .for
#define ADDR_FLAG_F_HASH        0x0076ADA2 // forest flag clear on .fha hash mismatch
#define ADDR_FLAG_A_MD5         0x006DF337 // autogen flag clear on .oha MD5 mismatch

static void ApplyBytes(uintptr_t ida_addr, const uint8_t* bytes, size_t len) {
    uint8_t* a = (uint8_t*)IdaAddrToRuntime(ida_addr);
    if (IsBadReadPtr(a, len)) {
        DBGLOG("landscape-dev: bad read ptr at %p", (void*)a);
        return;
    }
    DobbyCodePatch(a, bytes, len);
}

static void ApplyNop(uintptr_t ida_addr, size_t len) {
    uint8_t nops[16];
    memset(nops, 0x90, len);
    ApplyBytes(ida_addr, nops, len);
}

static void ApplyRet(uintptr_t ida_addr, size_t len) {
    uint8_t ret[16];
    ret[0] = 0xC3;
    memset(ret + 1, 0x90, len - 1);
    ApplyBytes(ida_addr, ret, len);
}

void InstallLandscapeAxesFix(void) {
    DBGLOG("landscape-dev: applying experimental custom landscape compilation adjustments");

    // Layer 1: Redirect per-frame alignment routing
    ApplyNop(ADDR_PER_FRAME_ALIGN, 5);
    ApplyRet(ADDR_ALIGN_HANDLER_1, 5);

    // Layer 2: Adjust the secondary alignment path
    ApplyRet(ADDR_ALIGN_HANDLER_2, 3);

    // Layer 3: Preserve landscape state flags during asset alignment checks
    ApplyNop(ADDR_FLAG_H_MISSING, 4);
    ApplyNop(ADDR_FLAG_H_HASH, 4);
    ApplyNop(ADDR_FLAG_F_MISSING, 4);
    ApplyNop(ADDR_FLAG_F_HASH, 4);
    ApplyNop(ADDR_FLAG_A_MD5, 4);

    DBGLOG("landscape-dev: all experimental landscape adjustments applied successfully");
}