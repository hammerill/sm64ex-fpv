#ifndef GFX_DXGI_FPV_H
#define GFX_DXGI_FPV_H

// The FPV drone's mouse in the DXGI (Win32) window, what SDL does for it in the other builds

#ifdef __cplusplus
extern "C" {
#endif

// shows or hides the cursor over the window
void gfx_dxgi_fpv_show_cursor(int show);
// relative mode: the cursor hidden and held in the window, raw motion as deltas (the replay's
// free camera looks around with it)
void gfx_dxgi_fpv_relative_mouse(int on);

#ifdef __cplusplus
}
#endif

#endif
