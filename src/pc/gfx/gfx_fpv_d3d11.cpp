#if defined(FPV_DRONE) && defined(RAPI_D3D11)

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>

#include "gfx_fpv_d3d11.h"

// libfpv's video feed renderer for Direct3D 11 (docs/renderers): the analog noise, digital
// breakup and the camera's resolution and aspect the player turns on in F8 > Camera
static void video_log(const char *fmt, ...);
#define FPV_VIDEO_D3D11_LOG(...) video_log(__VA_ARGS__)
#define FPV_VIDEO_D3D11_IMPLEMENTATION
#include "fpv_video_d3d11.h"

// --- state save/restore ---------------------------------------------------------
// The game's renderer (gfx_direct3d11.cpp) binds its shaders, buffers, textures and states
// only when they change from what it last bound: everything ours touches goes back as it was.

struct SavedState {
    ID3D11InputLayout *layout;
    D3D11_PRIMITIVE_TOPOLOGY topology;
    ID3D11Buffer *vb;
    UINT vbStride, vbOffset;
    ID3D11Buffer *ib;
    DXGI_FORMAT ibFormat;
    UINT ibOffset;
    ID3D11VertexShader *vs;
    ID3D11PixelShader *ps;
    ID3D11Buffer *vsCb[2], *psCb[2];
    ID3D11ShaderResourceView *srv[5];
    ID3D11SamplerState *samplers[2];
    ID3D11RasterizerState *raster;
    UINT viewports, scissors;
    D3D11_VIEWPORT viewport[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    D3D11_RECT scissor[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    ID3D11BlendState *blend;
    FLOAT blendFactor[4];
    UINT sampleMask;
    ID3D11DepthStencilState *depth;
    UINT stencilRef;
    ID3D11RenderTargetView *rtv;
    ID3D11DepthStencilView *dsv;
};

template <class T> static void drop(T *&p) {
    if (p) p->Release();
    p = NULL;
}

static void save_state(ID3D11DeviceContext *ctx, SavedState *s) {
    memset(s, 0, sizeof *s);
    ctx->IAGetInputLayout(&s->layout);
    ctx->IAGetPrimitiveTopology(&s->topology);
    ctx->IAGetVertexBuffers(0, 1, &s->vb, &s->vbStride, &s->vbOffset);
    ctx->IAGetIndexBuffer(&s->ib, &s->ibFormat, &s->ibOffset);
    ctx->VSGetShader(&s->vs, NULL, NULL);
    ctx->PSGetShader(&s->ps, NULL, NULL);
    ctx->VSGetConstantBuffers(0, 2, s->vsCb);
    ctx->PSGetConstantBuffers(0, 2, s->psCb);
    ctx->PSGetShaderResources(0, 5, s->srv);
    ctx->PSGetSamplers(0, 2, s->samplers);
    ctx->RSGetState(&s->raster);
    s->viewports = s->scissors = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    ctx->RSGetViewports(&s->viewports, s->viewport);
    ctx->RSGetScissorRects(&s->scissors, s->scissor);
    ctx->OMGetBlendState(&s->blend, s->blendFactor, &s->sampleMask);
    ctx->OMGetDepthStencilState(&s->depth, &s->stencilRef);
    ctx->OMGetRenderTargets(1, &s->rtv, &s->dsv);
}

static void restore_state(ID3D11DeviceContext *ctx, SavedState *s) {
    ID3D11ShaderResourceView *none[5] = { NULL, NULL, NULL, NULL, NULL };
    ctx->PSSetShaderResources(0, 5, none); // before the targets: a view may be both
    ctx->OMSetRenderTargets(1, &s->rtv, s->dsv);
    ctx->IASetInputLayout(s->layout);
    ctx->IASetPrimitiveTopology(s->topology);
    ctx->IASetVertexBuffers(0, 1, &s->vb, &s->vbStride, &s->vbOffset);
    ctx->IASetIndexBuffer(s->ib, s->ibFormat, s->ibOffset);
    ctx->VSSetShader(s->vs, NULL, 0);
    ctx->PSSetShader(s->ps, NULL, 0);
    ctx->VSSetConstantBuffers(0, 2, s->vsCb);
    ctx->PSSetConstantBuffers(0, 2, s->psCb);
    ctx->PSSetShaderResources(0, 5, s->srv);
    ctx->PSSetSamplers(0, 2, s->samplers);
    ctx->RSSetState(s->raster);
    ctx->RSSetViewports(s->viewports, s->viewport);
    ctx->RSSetScissorRects(s->scissors, s->scissor);
    ctx->OMSetBlendState(s->blend, s->blendFactor, s->sampleMask);
    ctx->OMSetDepthStencilState(s->depth, s->stencilRef);
    drop(s->layout);
    drop(s->vb);
    drop(s->ib);
    drop(s->vs);
    drop(s->ps);
    for (int i = 0; i < 2; i++) {
        drop(s->vsCb[i]);
        drop(s->psCb[i]);
        drop(s->samplers[i]);
    }
    for (int i = 0; i < 5; i++) drop(s->srv[i]);
    drop(s->raster);
    drop(s->blend);
    drop(s->depth);
    drop(s->rtv);
    drop(s->dsv);
}

// --- shaders --------------------------------------------------------------------

static const char *sUiHlsl =
    "cbuffer U : register(b0) { float4 screen; };\n"
    "struct VI { float2 pos : POSITION; float2 uv : TEXCOORD; float4 col : COLOR; };\n"
    "struct VO { float4 pos : SV_Position; float2 uv : TEXCOORD; float4 col : COLOR; };\n"
    "VO vs(VI i) { VO o; o.pos = float4(i.pos.x / screen.x * 2.0 - 1.0, 1.0 - i.pos.y / screen.y * 2.0, 0.0, 1.0);\n"
    "  o.uv = i.uv; o.col = i.col; return o; }\n"
    "Texture2D tex : register(t0); SamplerState smp : register(s0);\n"
    "float4 ps(VO i) : SV_Target { return i.col * tex.Sample(smp, i.uv); }\n";

// Brown-Conrady lens distortion and analog video noise (libfpv docs/INTEGRATION.md),
// gfx_fpv_gl.c's lens shader in HLSL
static const char *sPostHlsl =
    "cbuffer P : register(b0) { float4 a; float4 b; };\n" // a: k1 k2 zoom aspect; b: noise breakup time analog
    "cbuffer L : register(b1) { float4 l; };\n"           // l.x: lost
    "Texture2D scene : register(t0); SamplerState smp : register(s0);\n"
    "float4 vs(uint id : SV_VertexID) : SV_Position {\n"
    "  float2 p = float2((id << 1) & 2, id & 2); return float4(p * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0); }\n"
    "float hash(float2 p) { return frac(sin(dot(p, float2(12.9898, 78.233))) * 43758.5453); }\n"
    "float4 ps(float4 pos : SV_Position) : SV_Target {\n"
    "  float2 k = a.xy; float zoom = a.z, aspect = a.w; float noise = b.x, breakup = b.y, time = b.z, analog = b.w;\n"
    "  float lost = l.x;\n"
    "  float2 sz; scene.GetDimensions(sz.x, sz.y);\n"
    "  float2 uv = float2(pos.x / sz.x, 1.0 - pos.y / sz.y);\n" // GL's: y up
    "  float2 scale = float2(aspect, 1.0) / (0.5 * sqrt(aspect * aspect + 1.0));\n"
    "  float2 c = (uv - 0.5) * scale;\n"
    "  float r2 = dot(c, c);\n"
    "  float2 d = c * (1.0 + k.x * r2 + k.y * r2 * r2) / zoom;\n"
    "  float2 suv = d / scale + 0.5;\n"
    "  if (breakup > 0.0) {\n"
    "    float tear = step(1.0 - breakup * 0.25, hash(float2(floor(uv.y * 120.0), floor(time * 20.0))));\n"
    "    suv.x += tear * (hash(float2(time, uv.y)) - 0.5) * 0.15;\n"
    "  }\n"
    "  float3 col = float3(0.0, 0.0, 0.0);\n"
    "  if (!(suv.x < 0.0 || suv.x > 1.0 || suv.y < 0.0 || suv.y > 1.0))\n"
    "    col = scene.SampleLevel(smp, float2(suv.x, 1.0 - suv.y), 0.0).rgb;\n"
    "  float n = hash(uv * 513.0 + time) - 0.5;\n"
    "  col += n * noise * 0.9 * analog;\n"
    "  col = lerp(col, dot(col, float3(0.3, 0.59, 0.11)).xxx, noise * 0.6 * analog);\n"
    "  col = lerp(col, (hash(floor(uv * float2(320.0, 240.0)) + frac(time) * 91.0) * 0.5).xxx, lost);\n"
    "  return float4(col, 1.0);\n"
    "}\n";

static bool sInited, sOk;
static ID3D11VertexShader *sUiVs, *sPostVs;
static ID3D11PixelShader *sUiPs, *sPostPs;
static ID3D11InputLayout *sUiLayout;
static ID3D11Buffer *sUiCb, *sPostCb, *sPostCb2, *sUiVb, *sUiIb;
static UINT sUiVbSize, sUiIbSize;
static ID3D11SamplerState *sLinear, *sPoint;
static ID3D11BlendState *sAlpha, *sOpaque;
static ID3D11RasterizerState *sScissorRaster, *sRaster;
static ID3D11DepthStencilState *sNoDepth;
static ID3D11Texture2D *sScene;
static ID3D11ShaderResourceView *sSceneSrv;
static UINT sSceneW, sSceneH;
static DXGI_FORMAT sSceneFormat;

struct FontTex {
    uint64_t id;
    ID3D11Texture2D *tex;
    ID3D11ShaderResourceView *srv;
    uint32_t revision;
    int w, h;
};
static FontTex sFonts[3] = { { FPV_TEXTURE_OVERLAY_FONT, NULL, NULL, 0, 0, 0 },
                             { FPV_TEXTURE_OSD_FONT, NULL, NULL, 0, 0, 0 },
                             { FPV_TEXTURE_OSD_FONT_HD, NULL, NULL, 0, 0, 0 } };
static const int FONT_COUNT = (int) (sizeof(sFonts) / sizeof(sFonts[0]));

static ID3DBlob *compile(const char *src, const char *entry, const char *target) {
    ID3DBlob *blob = NULL, *errors = NULL;
    HRESULT hr = D3DCompile(src, strlen(src), "fpv", NULL, NULL, entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob,
                            &errors);
    if (errors) {
        video_log("fpv: shader %s: %s", entry, (const char *) errors->GetBufferPointer());
        errors->Release();
    }
    if (FAILED(hr)) {
        drop(blob);
        return NULL;
    }
    return blob;
}

static ID3D11Buffer *dynamic_buffer(ID3D11Device *dev, UINT size, UINT bind) {
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = size;
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = bind;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    ID3D11Buffer *b = NULL;
    return SUCCEEDED(dev->CreateBuffer(&bd, NULL, &b)) ? b : NULL;
}

static bool create(ID3D11Device *dev) {
    ID3DBlob *uiVs = compile(sUiHlsl, "vs", "vs_4_0"), *uiPs = compile(sUiHlsl, "ps", "ps_4_0");
    ID3DBlob *postVs = compile(sPostHlsl, "vs", "vs_4_0"), *postPs = compile(sPostHlsl, "ps", "ps_4_0");
    bool ok = uiVs && uiPs && postVs && postPs;
    if (ok) {
        ok = SUCCEEDED(dev->CreateVertexShader(uiVs->GetBufferPointer(), uiVs->GetBufferSize(), NULL, &sUiVs)) &&
             SUCCEEDED(dev->CreatePixelShader(uiPs->GetBufferPointer(), uiPs->GetBufferSize(), NULL, &sUiPs)) &&
             SUCCEEDED(dev->CreateVertexShader(postVs->GetBufferPointer(), postVs->GetBufferSize(), NULL, &sPostVs)) &&
             SUCCEEDED(dev->CreatePixelShader(postPs->GetBufferPointer(), postPs->GetBufferSize(), NULL, &sPostPs));
    }
    if (ok) {
        const D3D11_INPUT_ELEMENT_DESC ied[] = {
            { "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, offsetof(fpv_draw_vertex, pos), D3D11_INPUT_PER_VERTEX_DATA, 0 },
            { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, offsetof(fpv_draw_vertex, uv), D3D11_INPUT_PER_VERTEX_DATA, 0 },
            { "COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, offsetof(fpv_draw_vertex, color), D3D11_INPUT_PER_VERTEX_DATA, 0 },
        };
        ok = SUCCEEDED(dev->CreateInputLayout(ied, 3, uiVs->GetBufferPointer(), uiVs->GetBufferSize(), &sUiLayout));
    }
    drop(uiVs);
    drop(uiPs);
    drop(postVs);
    drop(postPs);
    if (!ok) return false;
    sUiCb = dynamic_buffer(dev, 16, D3D11_BIND_CONSTANT_BUFFER);
    sPostCb = dynamic_buffer(dev, 32, D3D11_BIND_CONSTANT_BUFFER);
    sPostCb2 = dynamic_buffer(dev, 16, D3D11_BIND_CONSTANT_BUFFER);
    if (!sUiCb || !sPostCb || !sPostCb2) return false;

    D3D11_SAMPLER_DESC sd = {};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(dev->CreateSamplerState(&sd, &sLinear))) return false;
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    if (FAILED(dev->CreateSamplerState(&sd, &sPoint))) return false;

    D3D11_BLEND_DESC bl = {};
    bl.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(dev->CreateBlendState(&bl, &sOpaque))) return false;
    bl.RenderTarget[0].BlendEnable = TRUE;
    bl.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    bl.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    bl.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bl.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_SRC_ALPHA;
    bl.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    bl.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    if (FAILED(dev->CreateBlendState(&bl, &sAlpha))) return false;

    D3D11_RASTERIZER_DESC rd = {};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    if (FAILED(dev->CreateRasterizerState(&rd, &sRaster))) return false;
    rd.ScissorEnable = TRUE;
    if (FAILED(dev->CreateRasterizerState(&rd, &sScissorRaster))) return false;

    D3D11_DEPTH_STENCIL_DESC dd = {};
    dd.DepthFunc = D3D11_COMPARISON_ALWAYS;
    if (FAILED(dev->CreateDepthStencilState(&dd, &sNoDepth))) return false;
    return true;
}

// the device and the back buffer; false when the game's renderer has none yet
struct Targets {
    ID3D11Device *dev;
    ID3D11DeviceContext *ctx;
    ID3D11RenderTargetView *rtv;
    ID3D11DepthStencilView *dsv;
};

static bool begin(Targets *t, SavedState *st) {
    gfx_d3d11_fpv_targets(&t->dev, &t->ctx, &t->rtv, &t->dsv);
    if (!t->dev || !t->ctx || !t->rtv) return false;
    if (!sInited) {
        sInited = true;
        sOk = create(t->dev);
        if (!sOk) video_log("fpv: the Direct3D 11 FPV renderer failed: no lens, OSD or overlay");
    }
    if (!sOk) return false;
    save_state(t->ctx, st);
    return true;
}

// the back buffer (the 3D scene so far) into sScene
static bool capture_scene(const Targets *t) {
    ID3D11Resource *res = NULL;
    t->rtv->GetResource(&res);
    ID3D11Texture2D *bb = NULL;
    if (!res || FAILED(res->QueryInterface(__uuidof(ID3D11Texture2D), (void **) &bb))) {
        drop(res);
        return false;
    }
    drop(res);
    D3D11_TEXTURE2D_DESC bd;
    bb->GetDesc(&bd);
    if (!sScene || bd.Width != sSceneW || bd.Height != sSceneH || bd.Format != sSceneFormat) {
        drop(sSceneSrv);
        drop(sScene);
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = bd.Width, td.Height = bd.Height, td.MipLevels = 1, td.ArraySize = 1;
        td.Format = bd.Format;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(t->dev->CreateTexture2D(&td, NULL, &sScene)) ||
            FAILED(t->dev->CreateShaderResourceView(sScene, NULL, &sSceneSrv))) {
            drop(sSceneSrv);
            drop(sScene);
            drop(bb);
            return false;
        }
        sSceneW = bd.Width, sSceneH = bd.Height, sSceneFormat = bd.Format;
    }
    if (bd.SampleDesc.Count > 1) t->ctx->ResolveSubresource(sScene, 0, bb, 0, bd.Format);
    else t->ctx->CopyResource(sScene, bb);
    drop(bb);
    return true;
}

static void set_constants(ID3D11DeviceContext *ctx, ID3D11Buffer *cb, const void *data, size_t size) {
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(ctx->Map(cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        memcpy(m.pData, data, size);
        ctx->Unmap(cb, 0);
    }
}

extern "C" void gfx_fpv_d3d11_postprocess(int width, int height, float k1, float k2, float zoom, float noise,
                                          float breakup, float analog, float lost, float time) {
    if (width <= 0 || height <= 0) return;
    Targets t;
    SavedState st;
    if (!begin(&t, &st)) return;
    if (capture_scene(&t)) {
        ID3D11DeviceContext *ctx = t.ctx;
        float p[8] = { k1, k2, zoom > 0.0f ? zoom : 1.0f, (float) width / (float) height, noise, breakup, time, analog };
        float l[4] = { lost, 0, 0, 0 };
        set_constants(ctx, sPostCb, p, sizeof p);
        set_constants(ctx, sPostCb2, l, sizeof l);
        ID3D11ShaderResourceView *none[5] = { NULL, NULL, NULL, NULL, NULL };
        ctx->PSSetShaderResources(0, 5, none);
        ctx->OMSetRenderTargets(1, &t.rtv, NULL);
        D3D11_VIEWPORT vp = { 0, 0, (float) width, (float) height, 0, 1 };
        ctx->RSSetViewports(1, &vp);
        ctx->RSSetState(sRaster);
        ctx->OMSetBlendState(sOpaque, NULL, 0xffffffff);
        ctx->OMSetDepthStencilState(sNoDepth, 0);
        ctx->IASetInputLayout(NULL);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(sPostVs, NULL, 0);
        ctx->PSSetShader(sPostPs, NULL, 0);
        ID3D11Buffer *cbs[2] = { sPostCb, sPostCb2 };
        ctx->PSSetConstantBuffers(0, 2, cbs);
        ctx->PSSetShaderResources(0, 1, &sSceneSrv);
        ctx->PSSetSamplers(0, 1, &sLinear);
        ctx->Draw(3, 0);
    }
    restore_state(t.ctx, &st);
}

static ID3D11ShaderResourceView *font_texture(ID3D11Device *dev, ID3D11DeviceContext *ctx, uint64_t id) {
    for (int i = 0; i < FONT_COUNT; i++) {
        FontTex *f = &sFonts[i];
        if (f->id != id) continue;
        fpv_texture t;
        if (fpv_texture_get(id, &t) == FPV_OK && t.rgba && (!f->srv || t.revision != f->revision)) {
            if (!f->tex || f->w != (int) t.width || f->h != (int) t.height) {
                drop(f->srv);
                drop(f->tex);
                D3D11_TEXTURE2D_DESC td = {};
                td.Width = t.width, td.Height = t.height, td.MipLevels = 1, td.ArraySize = 1;
                td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                td.SampleDesc.Count = 1;
                td.Usage = D3D11_USAGE_DEFAULT;
                td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                if (FAILED(dev->CreateTexture2D(&td, NULL, &f->tex)) ||
                    FAILED(dev->CreateShaderResourceView(f->tex, NULL, &f->srv))) {
                    drop(f->srv);
                    drop(f->tex);
                    return NULL;
                }
                f->w = (int) t.width, f->h = (int) t.height;
            }
            ctx->UpdateSubresource(f->tex, 0, NULL, t.rgba, t.width * 4, 0);
            f->revision = t.revision;
        }
        return f->srv;
    }
    return NULL;
}

static void draw_lists(const Targets *t, const fpv_draw_data *data, int width, int height) {
    ID3D11DeviceContext *ctx = t->ctx;
    const float sx = (float) width / data->display_size[0];
    const float sy = (float) height / data->display_size[1];
    float screen[4] = { data->display_size[0], data->display_size[1], 0, 0 };
    set_constants(ctx, sUiCb, screen, sizeof screen);

    ID3D11ShaderResourceView *none[5] = { NULL, NULL, NULL, NULL, NULL };
    ctx->PSSetShaderResources(0, 5, none);
    ctx->OMSetRenderTargets(1, &t->rtv, NULL);
    D3D11_VIEWPORT vp = { 0, 0, (float) width, (float) height, 0, 1 };
    ctx->RSSetViewports(1, &vp);
    ctx->RSSetState(sScissorRaster);
    ctx->OMSetBlendState(sAlpha, NULL, 0xffffffff);
    ctx->OMSetDepthStencilState(sNoDepth, 0);
    ctx->IASetInputLayout(sUiLayout);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(sUiVs, NULL, 0);
    ctx->VSSetConstantBuffers(0, 1, &sUiCb);
    ctx->PSSetShader(sUiPs, NULL, 0);

    const UINT stride = sizeof(fpv_draw_vertex), offset = 0;
    for (uint32_t l = 0; l < data->list_count; l++) {
        const fpv_draw_list *list = &data->lists[l];
        if (list->vertex_count == 0 || list->index_count == 0) continue;
        UINT vbBytes = list->vertex_count * stride, ibBytes = list->index_count * (UINT) sizeof(uint32_t);
        if (vbBytes > sUiVbSize) {
            drop(sUiVb);
            sUiVbSize = vbBytes + vbBytes / 2;
            sUiVb = dynamic_buffer(t->dev, sUiVbSize, D3D11_BIND_VERTEX_BUFFER);
        }
        if (ibBytes > sUiIbSize) {
            drop(sUiIb);
            sUiIbSize = ibBytes + ibBytes / 2;
            sUiIb = dynamic_buffer(t->dev, sUiIbSize, D3D11_BIND_INDEX_BUFFER);
        }
        if (!sUiVb || !sUiIb) {
            sUiVbSize = sUiIbSize = 0;
            return;
        }
        set_constants(ctx, sUiVb, list->vertices, vbBytes);
        set_constants(ctx, sUiIb, list->indices, ibBytes);
        ctx->IASetVertexBuffers(0, 1, &sUiVb, &stride, &offset);
        ctx->IASetIndexBuffer(sUiIb, DXGI_FORMAT_R32_UINT, 0);
        for (uint32_t c = 0; c < list->command_count; c++) {
            const fpv_draw_cmd *cmd = &list->commands[c];
            if (cmd->index_count == 0) continue;
            const float *r = cmd->clip_rect;
            D3D11_RECT sc = { (LONG) (r[0] * sx), (LONG) (r[1] * sy), (LONG) (r[2] * sx), (LONG) (r[3] * sy) };
            if (sc.right <= sc.left || sc.bottom <= sc.top) continue;
            ctx->RSSetScissorRects(1, &sc);
            ID3D11ShaderResourceView *srv = font_texture(t->dev, ctx, cmd->texture_id);
            ctx->PSSetShaderResources(0, 1, &srv);
            // the analog OSD's font is pixel art (libfpv's fpv_render_gl3.h samples it nearest); the HD OSD's
            // font (FPV_TEXTURE_OSD_FONT_HD) is smooth, linear like the overlay's
            ctx->PSSetSamplers(0, 1, cmd->texture_id == FPV_TEXTURE_OSD_FONT ? &sPoint : &sLinear);
            ctx->DrawIndexed(cmd->index_count, cmd->index_offset, (INT) cmd->vertex_offset);
        }
    }
}

extern "C" void gfx_fpv_d3d11_draw(const fpv_draw_data *data, int width, int height) {
    if (!data || data->list_count == 0 || width <= 0 || height <= 0) return;
    if (data->display_size[0] <= 0.0f || data->display_size[1] <= 0.0f) return;
    Targets t;
    SavedState st;
    if (!begin(&t, &st)) return;
    draw_lists(&t, data, width, height);
    restore_state(t.ctx, &st);
}

static void video_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

extern "C" bool gfx_fpv_d3d11_video(const fpv_frame *frame, int width, int height) {
    static fpv_video_d3d11 video;
    static int state; // 0 not tried, 1 ready, -1 failed
    if (width <= 0 || height <= 0) return false;
    if (state == 0) {
        state = fpv_video_d3d11_compile(&video) ? 1 : -1;
        if (state < 0) video_log("fpv: the video feed renderer failed, drawing the lens only");
    }
    if (state < 0) return false;
    Targets t;
    SavedState st;
    if (!begin(&t, &st)) return false;
    bool drew = capture_scene(&t) &&
                fpv_video_d3d11_draw(&video, t.dev, t.ctx, frame, sSceneSrv, sSceneW, sSceneH, t.rtv, (unsigned) width,
                                     (unsigned) height, NULL, 1, 0);
    if (drew && !fpv_video_d3d11_osd_in_signal(&video)) {
        // the OSD over the picture (digital: the goggles draw it; or effects off)
        uint32_t fl = fpv_video_d3d11_flags(frame);
        fpv_osd_style style = fl ? (fpv_osd_style) frame->video_feed.osd_style : FPV_OSD_STYLE_ANALOG;
        const fpv_draw_data *dd = fpv_osd_draw_data(frame, (float) width, (float) height, style);
        if (dd && dd->list_count && dd->display_size[0] > 0.0f && dd->display_size[1] > 0.0f)
            draw_lists(&t, dd, width, height);
    }
    restore_state(t.ctx, &st);
    if (!drew) {
        // a resource failed: the lens only from now on, like the OpenGL renderer
        state = -1;
        video_log("fpv: the video feed renderer could not draw, drawing the lens only");
    }
    return drew;
}

extern "C" void gfx_fpv_d3d11_save_bmp(const char *path, int width, int height) {
    Targets t;
    gfx_d3d11_fpv_targets(&t.dev, &t.ctx, &t.rtv, &t.dsv);
    if (!t.dev || !t.ctx || !t.rtv || width <= 0 || height <= 0) return;
    ID3D11Resource *res = NULL;
    t.rtv->GetResource(&res);
    ID3D11Texture2D *bb = NULL;
    if (!res || FAILED(res->QueryInterface(__uuidof(ID3D11Texture2D), (void **) &bb))) {
        drop(res);
        return;
    }
    drop(res);
    D3D11_TEXTURE2D_DESC td;
    bb->GetDesc(&td);
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    td.MiscFlags = 0;
    td.SampleDesc.Count = 1, td.SampleDesc.Quality = 0;
    ID3D11Texture2D *staging = NULL;
    if (FAILED(t.dev->CreateTexture2D(&td, NULL, &staging))) {
        drop(bb);
        return;
    }
    t.ctx->CopyResource(staging, bb);
    drop(bb);
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(t.ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m))) {
        int w = width < (int) td.Width ? width : (int) td.Width, h = height < (int) td.Height ? height : (int) td.Height;
        int stride = (w * 3 + 3) & ~3;
        unsigned char *px = (unsigned char *) calloc((size_t) stride, h);
        bool bgra = td.Format == DXGI_FORMAT_B8G8R8A8_UNORM || td.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
        if (px) {
            for (int y = 0; y < h; y++) {
                const unsigned char *s = (const unsigned char *) m.pData + (size_t) (h - 1 - y) * m.RowPitch;
                unsigned char *d = px + (size_t) y * stride;
                for (int x = 0; x < w; x++, s += 4, d += 3) {
                    d[0] = bgra ? s[0] : s[2], d[1] = s[1], d[2] = bgra ? s[2] : s[0];
                }
            }
            FILE *f = fopen(path, "wb");
            if (f) {
                unsigned int size = 54 + stride * h;
                unsigned char hd[54] = { 'B', 'M' };
                hd[2] = size; hd[3] = size >> 8; hd[4] = size >> 16; hd[5] = size >> 24;
                hd[10] = 54; hd[14] = 40;
                hd[18] = w; hd[19] = w >> 8; hd[22] = h; hd[23] = h >> 8;
                hd[26] = 1; hd[28] = 24;
                fwrite(hd, 1, 54, f);
                fwrite(px, 1, (size_t) stride * h, f);
                fclose(f);
            }
            free(px);
        }
        t.ctx->Unmap(staging, 0);
    }
    drop(staging);
}

#endif
