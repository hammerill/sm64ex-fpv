#ifndef GFX_FPV_D3D11_H
#define GFX_FPV_D3D11_H

// Direct3D 11 drawing for the FPV drone, gfx_fpv_gl.h's twin for RENDER_API=D3D11: the
// lens/analog-video post-process on the 3D scene, libfpv's video feed
// (docs/renderers/fpv_video_d3d11.h) and its OSD and overlay draw lists. Every function
// draws into the game's back buffer and restores the context state the game's renderer
// relies on (it caches what it bound).

#include <stdbool.h>
#include <libfpv.h>

#ifdef __cplusplus
extern "C" {
#endif

// distorts the back buffer contents (width x height pixels) in place; lost (0..1) fades
// the picture to the static of a receiver with no signal
void gfx_fpv_d3d11_postprocess(int width, int height, float k1, float k2, float zoom, float noise,
                               float breakup, float analog, float lost, float time);
// the goggles from frame->video_feed, the OSD included; false (nothing drawn) when the
// renderer can't run
bool gfx_fpv_d3d11_video(const fpv_frame *frame, int width, int height);
// draws libfpv draw data (positions in display_size units) over the width x height back buffer
void gfx_fpv_d3d11_draw(const fpv_draw_data *data, int width, int height);
// test helper: writes the back buffer as a 24-bit BMP
void gfx_fpv_d3d11_save_bmp(const char *path, int width, int height);

#ifdef __cplusplus
}

#include <d3d11.h>
// from gfx_direct3d11.cpp: the device, its context and the views the game draws into
void gfx_d3d11_fpv_targets(ID3D11Device **device, ID3D11DeviceContext **context, ID3D11RenderTargetView **backbuffer,
                           ID3D11DepthStencilView **depth);
#endif

#endif
