// Performance overlay (top left corner, toggled with Ctrl+Shift+R or the cmd.txt command `perf on|off`): frame rate, 1 % / 0.1 %
// lows, frame time with a graph of the last seconds, GPU (usage, temperature, clocks, power, VRAM) and CPU (usage, per core, clock,
// temperature, power). Drawn into the back buffer right before Present, so it is on top of everything (also of the post-processing).
#pragma once

void PerfOv_Present(void* swapChain);   // render thread, from the Present detour, before the real Present
void PerfOv_Set(int on);                // 1 on, 0 off, -1 toggle
int  PerfOv_On(void);
void PerfOv_SetLog(void* file);         // FILE* for its few log lines (postfx.log)
void PerfOv_Status(const char* text);   // one status line (the autopilot; Windows-1252), top left: alone, or below the panel. Call
                                        // every frame while it should show ("" = none); it disappears 0.5 s after the last call
