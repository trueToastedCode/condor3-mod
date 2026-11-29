// Inline hooks on native ARM64 code inside CHPE images (see chpe_hook.c).
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// 1 if addr lies in a native ARM64 code range of the CHPE image that contains it, 0 otherwise (plain x86 code, no module,
// not a CHPE image). On native x86/x64 Windows and under Wine this is always 0.
int Chpe_IsNativeCode(const void* addr);

// Hook the native ARM64 function `target` with the x86 __stdcall function `x86Hook`, whose arguments must be exactly
// (uint32, uint32, uint32, float, uint32) like ID3D11DeviceContext::ClearDepthStencilView (this, dsv, flags, depth, stencil).
// While *passFlag is non-zero, calls to target run the original function instead of x86Hook: x86Hook sets it before it
// calls the original through `target` itself and clears it afterwards.
// Returns 0 on success; on failure nothing has been changed and msg says why. msg always gets a one-line description.
int Chpe_HookStdcall5(void* target, void* x86Hook, volatile long* passFlag, char* msg, size_t msgSize);

#ifdef __cplusplus
}
#endif
