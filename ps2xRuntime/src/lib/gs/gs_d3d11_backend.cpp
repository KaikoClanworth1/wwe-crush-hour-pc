#include "runtime/gs/gs_d3d11_backend.h"
#include "runtime/ps2_prof.h"
#include "runtime/gs/ps2_gs_common.h"
#include "runtime/gs/ps2_gs_psmct16.h"
#include "runtime/gs/ps2_gs_psmct32.h"
#include "runtime/gs/ps2_gs_psmt4.h"
#include "runtime/gs/ps2_gs_psmt8.h"
#include "host/win32_host.h"
#include "runtime/gs/texture_mips.h"
#include "runtime/gs/texture_pack.h"
namespace ps2host
{
    void setPresentWide(bool wide); // win32_host.cpp: Widescreen=1 frame shown 16:9 (else 4:3 with bars)
}
#include "xbox_button_icons.inc"
#include "mod_button.inc"
#include "ladder_tile.inc"
extern "C" int ps2x_modmenu_button_state(); // mod_menu.cpp: the main menu's M plank, 0 normal / 1 highlighted
extern "C" int ps2x_ladder_tile_state();    // mod_menu.cpp: 1 while the arena chooser shows the ladder arena
#include "runtime/gs/ps2_gif_arbiter.h"
extern thread_local GifPathId g_gifCurrentPath;

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <nmmintrin.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <list>
#include <string>
#include <unordered_map>
#include <vector>
namespace ps2host { uint64_t d3dStateEpoch(); } // win32_host.cpp: bumped when the host draws
#include "key_caps.h"
#include "runtime/native_rw.h"

using Microsoft::WRL::ComPtr;
using namespace GSInternal;

namespace
{
    std::atomic<GSD3D11Backend::Impl *> g_activeImpl{nullptr};

    // ------------------------------------------------------------------ helpers
    bool isIndexed4(uint8_t psm) { return psm == GS_PSM_T4 || psm == GS_PSM_T4HL || psm == GS_PSM_T4HH; }
    bool isIndexed8(uint8_t psm) { return psm == GS_PSM_T8 || psm == GS_PSM_T8H; }
    bool isIndexed(uint8_t psm) { return isIndexed4(psm) || isIndexed8(psm); }
    bool is16(uint8_t psm) { return psm == GS_PSM_CT16 || psm == GS_PSM_CT16S || psm == GS_PSM_Z16 || psm == GS_PSM_Z16S; }
    bool is24(uint8_t psm) { return psm == GS_PSM_CT24 || psm == GS_PSM_Z24; }

    uint32_t swizzleClutIndexCSM1(uint32_t index)
    {
        // CSM1 stores entries 8..15 and 16..23 of every 32-entry group swapped.
        return (index & ~0x18u) | ((index & 0x08u) << 1u) | ((index & 0x10u) >> 1u);
    }

    void pageSize(uint8_t psm, uint32_t &pw, uint32_t &ph)
    {
        switch (bitsPerPixel(psm))
        {
        case 16: pw = 64; ph = 64; break;
        case 8: pw = 128; ph = 64; break;
        case 4: pw = 128; ph = 128; break;
        default: pw = 64; ph = 32; break;
        }
    }

    // Conservative page span [first, last] (8 KB pages) for a rectangle of a buffer.
    void pageSpan(uint32_t baseBlock, uint32_t bw, uint8_t psm, uint32_t y0, uint32_t h,
                  uint32_t &first, uint32_t &last)
    {
        uint32_t pw, ph;
        pageSize(psm, pw, ph);
        bw = std::max<uint32_t>(bw, 1u);
        const uint32_t pagesPerRow = std::max<uint32_t>(1u, (bw * 64u + pw - 1u) / pw);
        const uint32_t rowStart = y0 / ph;
        const uint32_t rowEnd = (y0 + std::max<uint32_t>(h, 1u) - 1u) / ph;
        first = baseBlock / 32u + rowStart * pagesPerRow;
        last = baseBlock / 32u + (rowEnd + 1u) * pagesPerRow - 1u + ((baseBlock & 31u) ? 1u : 0u);
        first = std::min<uint32_t>(first, 511u);
        last = std::min<uint32_t>(last, 511u);
    }

    bool spansOverlap(uint32_t a0, uint32_t a1, uint32_t b0, uint32_t b1) { return a0 <= b1 && b0 <= a1; }

    // Highest block index (0-31, within its page) a transfer rectangle touches, for the 16/32-bit formats whose
    // block tables we have; 31 (whole page) for anything else or when the rectangle leaves its first page.
    uint32_t maxBlockInRect(uint8_t psm, uint32_t x0, uint32_t y0, uint32_t w, uint32_t h)
    {
        uint32_t bwPx, bhPx, cols, rows;
        const uint8_t *table = nullptr;
        if (psm == 2u || psm == 10u)
        {
            bwPx = 16u; bhPx = 8u; cols = 4u; rows = 8u;
            table = psm == 2u ? &GSPSMCT16::blockTable16[0][0] : &GSPSMCT16::blockTable16S[0][0];
        }
        else if (psm == 0u || psm == 1u)
        {
            bwPx = 8u; bhPx = 8u; cols = 8u; rows = 4u;
            table = &GSPSMCT32::blockTable32[0][0];
        }
        else
            return 31u;
        const uint32_t pw = bwPx * cols, ph = bhPx * rows;
        if (w == 0u || h == 0u || x0 + w > pw || y0 + h > ph)
            return 31u;
        uint32_t best = 0u;
        for (uint32_t r = y0 / bhPx; r <= (y0 + h - 1u) / bhPx; ++r)
            for (uint32_t c = x0 / bwPx; c <= (x0 + w - 1u) / bwPx; ++c)
                best = std::max<uint32_t>(best, table[r * cols + c]);
        return best;
    }

    // pageSpan for a transfer rectangle: an unaligned base only spills into the following page when the
    // rectangle's blocks actually reach it (RenderWare packs small textures right before render targets).
    void pageSpanRect(uint32_t baseBlock, uint32_t bw, uint8_t psm, uint32_t x0, uint32_t y0, uint32_t w, uint32_t h,
                      uint32_t &first, uint32_t &last)
    {
        pageSpan(baseBlock, bw, psm, y0, h, first, last);
        if ((baseBlock & 31u) && last > first && (baseBlock & 31u) + maxBlockInRect(psm, x0, y0, w, h) < 32u)
            last -= 1u; // pageSpan's unconditional spill page is not reached
    }

    uint32_t expand16(uint32_t c, const GSTexaReg &texa, bool applyTexa)
    {
        const uint32_t r = c & 31u, g = (c >> 5) & 31u, b = (c >> 10) & 31u;
        uint32_t out = ((r << 3) | (r >> 2)) | (((g << 3) | (g >> 2)) << 8) | (((b << 3) | (b >> 2)) << 16);
        uint32_t a;
        if (!applyTexa)
            a = (c & 0x8000u) ? 0x80u : 0u;
        else if (c & 0x8000u)
            a = texa.ta1;
        else
            a = (texa.aem && (c & 0x7FFFu) == 0u) ? 0u : texa.ta0;
        return out | (a << 24);
    }

    uint32_t expand24(uint32_t c, const GSTexaReg &texa)
    {
        c &= 0x00FFFFFFu;
        const uint32_t a = (texa.aem && c == 0u) ? 0u : texa.ta0;
        return c | (a << 24);
    }

    uint32_t rd32ee(const uint8_t *ee, uint32_t a)
    {
        uint32_t v;
        std::memcpy(&v, ee + (a & 0x1FFFFFCu), 4);
        return v;
    }

    uint64_t fnv1a(const void *data, size_t n, uint64_t h = 1469598103934665603ull)
    {
        const uint8_t *p = static_cast<const uint8_t *>(data);
        for (size_t i = 0; i < n; ++i)
        {
            h ^= p[i];
            h *= 1099511628211ull;
        }
        return h;
    }

    // ------------------------------------------------------------------ shaders
    const char *kGsShader = R"(
cbuffer Draw : register(b0)
{
    float4 rtSize;      // native w, h; z: 2D-layer x scale for widescreen (1 = none), w: its centre x
    float4 texDims;     // GS texture w, h (TW/TH), storage w, h (for normalization)
    float4 fogColor;    // 0..255
    float4 p0;          // x tfx, y tcc, z tme, w fge
    float4 p1;          // x ate, y atst, z aref, w afail pass select (0 = keep passing, 1 = keep failing)
    float4 p2;          // x fst, y fba, z tex alpha scale (255 decoded / 128 render target), w dst alpha mode
    float4 region;      // minu, maxu, minv, maxv
    float4 p3;          // x wms, y wmt, z storage origin x, w storage origin y
};
Texture2D gsTex : register(t0);
SamplerState gsSamp : register(s0);

struct VsIn  { float4 pos : POSITION; float4 col : COLOR0; float4 tc : TEXCOORD0; };
struct PsIn  { float4 pos : SV_Position; noperspective float4 col : COLOR0; noperspective float4 tc : TEXCOORD0; };
struct PsOut { float4 c0 : SV_Target0; float4 c1 : SV_Target1; };

// Native RenderWare geometry (runtime/native_rw.h): the math of RenderWare's PS2All VU1 program.
cbuffer Native : register(b1)
{
    float4 nC0, nC1, nC2, nC3; // object -> screen columns (VU1 1008..1011 after the program's setup)
    float4 nOff;               // screen offset (VU1 1016 + 1017)
    float4 nMat;               // material colour scale (VU1 1019)
    float4 nMisc;              // x, y: XYOFFSET in pixels; z: Z format range; w: fog on (object flag bit 0)
    float4 nFog;               // x: fz, y: fw (VU1 1014.zw); z: light count
    float4 nLightCol[6];       // xyz: colour * surface coefficient, w: 1 ambient / 2 directional / 3 point
    float4 nLightDir[6];       // object-space direction (directional) or position + 1/radius (point)
    float4 nClip;              // clip variants: x, y = VU1 1021.z, 1022.z (clip z = x + y*w, kept within +-w); z: on
    float4 nEnvR;              // env map pass (PDS G3x Gem): object-space env right, w: coefficient
    float4 nEnvU;              // object-space env up, w: 1 = env pass
};
// GS-equivalent outputs plus the clip variants' near/far planes (VU1 CLIP of z against w).
struct NativeOut { float4 pos : SV_Position; noperspective float4 col : COLOR0; noperspective float4 tc : TEXCOORD0;
                   float2 cd : SV_ClipDistance0; };
struct NativeIn { float3 pos : POSITION; float2 uv : TEXCOORD0; uint4 col : COLOR0; int4 nrm : NORMAL; };
NativeOut vs_native(NativeIn v)
{
    const float4 clip = v.pos.x * nC0 + v.pos.y * nC1 + v.pos.z * nC2 + nC3;
    const float q = 1.0 / clip.w;
    const float3 scr = clip.xyz * q + nOff.xyz;
    const float2 xy = trunc(scr.xy * 16.0) / 16.0 - nMisc.xy; // FTOI4 -> GS 12.4 coordinates
    // FTOI4, then packed XYZF2 keeps bits 4..27 of the Z word.
    const float z = clamp(floor(max(trunc(scr.z * 16.0), 0.0) / 16.0), 0.0, min(nMisc.z, 16777215.0));
    NativeOut o;
    // Homogeneous output so D3D clips like the VU1 clip routines; behind the camera z stays linear in w.
    const float zn = clip.w > 0.0 ? z / nMisc.z : scr.z / nMisc.z;
    // Widescreen 2D layer: rtSize.z > 0 scales the whole draw, < 0 only vertices flagged in nrm.w (per triangle).
    const float hs = rtSize.z >= 0.0 ? rtSize.z : (v.nrm.w != 0 ? -rtSize.z : 1.0);
    const float hx = rtSize.w + (xy.x - rtSize.w) * hs;
    o.pos = float4(hx / rtSize.x * 2.0 - 1.0, 1.0 - xy.y / rtSize.y * 2.0, zn, 1.0) * clip.w;
    const float cz = nClip.x + nClip.y * clip.w;
    o.cd = nClip.z != 0.0 ? float2(clip.w - cz, clip.w + cz) : float2(clip.w, clip.w);
    float4 col = float4(v.col);
    const float3 n = float3(v.nrm.xyz) / 128.0;
    for (int li = 0; li < (int)nFog.z; ++li)
    {
        if (nLightCol[li].w == 1.0)
            col.rgb += nLightCol[li].rgb;
        else if (nLightCol[li].w == 2.0)
            col.rgb += nLightCol[li].rgb * max(0.0, dot(n, nLightDir[li].xyz));
        else
        {
            // Point: L * max(0, n.d) * max(0, 1/|d| - 1/R), d unnormalised (VU1 handler 0x658).
            const float3 d = nLightDir[li].xyz - v.pos;
            const float d2 = dot(d, d);
            const float inv = d2 > 0.0 ? rsqrt(d2) : 0.0;
            col.rgb += nLightCol[li].rgb * max(0.0, dot(n, d)) * max(0.0, inv - nLightDir[li].w);
        }
    }
    o.col = trunc(min(col, 255.0) * nMat);                     // FTOI0
    float2 uv = v.uv;
    if (nEnvU.w != 0.0)
    {
        // Env pass: UV from the normal against the env frame, colour scaled by the coefficient.
        uv = float2(dot(n, nEnvR.xyz), dot(n, nEnvU.xyz)) * 0.5 - 0.5;
        o.col = round(o.col * nEnvR.w);
    }
    // Fog routines: F = clamp(fz * clip.w, fz*fw, fz*fw + 255) - fz*fw  (XYZF2 F byte).
    const float lo = nFog.x * nFog.y;
    const float fog = nMisc.w != 0.0 ? trunc(clamp(clip.w * nFog.x, min(lo, lo + 255.0), max(lo, lo + 255.0)) - lo) : 255.0;
    o.tc = float4(uv * q, q, fog);                             // STQ + fog
    return o;
}

PsIn vs_main(VsIn v)
{
    PsIn o;
    const float hx = rtSize.w + (v.pos.x - rtSize.w) * abs(rtSize.z); // widescreen 2D layer (1 otherwise)
    o.pos = float4(hx / rtSize.x * 2.0 - 1.0, 1.0 - v.pos.y / rtSize.y * 2.0, v.pos.z, 1.0);
    o.col = v.col;
    o.tc = v.tc;
    return o;
}

float wrapCoord(float c, float size, float mode, float mn, float mx)
{
    if (mode == 0.0) return c;                                // repeat (sampler wraps)
    if (mode == 1.0) return clamp(c, 0.0, size - 0.001);      // clamp
    if (mode == 2.0) return clamp(c, mn, mx + 0.999);         // region clamp
    uint ic = (uint)floor(c);                                  // region repeat
    return (float)(((ic & (uint)mn) | (uint)mx)) + 0.5;
}

bool alphaTest(float a, float atst, float aref)
{
    if (atst == 0.0) return false;
    if (atst == 1.0) return true;
    if (atst == 2.0) return a < aref;
    if (atst == 3.0) return a <= aref;
    if (atst == 4.0) return a == aref;
    if (atst == 5.0) return a >= aref;
    if (atst == 6.0) return a > aref;
    return a != aref;
}

PsOut ps_main(PsIn i)
{
    float4 c = i.col;   // GS units 0..255, fog in w of tc? (fog packed in col? no: tc.w)
    float fog = i.tc.w;
    // Mip level / anisotropy from the texel coordinate before the GS wrap modes (no derivative spikes at seams);
    // textures without mipmaps always sample level 0. Taken outside the branch below (gradients in flow control).
    float2 texel = (p2.x != 0.0) ? i.tc.xy : (i.tc.xy / i.tc.z) * texDims.xy;
    const float2 uvGrad = texel / texDims.zw;
    const float2 dx = ddx(uvGrad), dy = ddy(uvGrad);
    if (p0.z != 0.0)
    {
        texel.x = wrapCoord(texel.x, texDims.x, p3.x, region.x, region.y);
        texel.y = wrapCoord(texel.y, texDims.y, p3.y, region.z, region.w);
        float2 uv = (texel + p3.zw) / texDims.zw;
        float4 t = gsTex.SampleGrad(gsSamp, uv, dx, dy);
        t.rgb *= 255.0;
        t.a *= p2.z;
        float tfx = p0.x;
        bool tcc = p0.y != 0.0;
        if (tfx == 0.0)
        {
            c.rgb = t.rgb * c.rgb / 128.0;
            c.a = tcc ? t.a * c.a / 128.0 : c.a;
        }
        else if (tfx == 1.0)
        {
            c.rgb = t.rgb;
            c.a = tcc ? t.a : c.a;
        }
        else if (tfx == 2.0)
        {
            c.rgb = t.rgb * c.rgb / 128.0 + c.a;
            c.a = tcc ? t.a + c.a : c.a;
        }
        else
        {
            c.rgb = t.rgb * c.rgb / 128.0 + c.a;
            c.a = tcc ? t.a : c.a;
        }
        c = min(floor(c), 255.0);
    }
    if (p0.w != 0.0)
        c.rgb = floor((fog * c.rgb + (255.0 - fog) * fogColor.rgb) / 256.0);

    if (p1.x != 0.0)
    {
        bool ok = alphaTest(floor(c.a), p1.y, p1.z);
        if (p1.w == 0.0 && !ok) discard;
        if (p1.w != 0.0 && ok) discard;
    }

    float outA = c.a;
    if (p2.y != 0.0) outA = max(outA, 128.0);
    PsOut o;
    o.c0 = float4(saturate(c.rgb / 255.0), saturate(outA / 128.0));
    o.c1 = float4(0, 0, 0, saturate(c.a / 128.0));
    return o;
}

// ---- utility passes (full-screen triangle) ----
struct BlitOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
BlitOut vs_blit(uint id : SV_VertexID)
{
    BlitOut o;
    float2 p = float2((id << 1) & 2, id & 2);
    o.pos = float4(p * float2(2, -2) + float2(-1, 1), 0, 1);
    o.uv = p;
    return o;
}
Texture2D blitTex : register(t0);
SamplerState blitSamp : register(s0);
cbuffer Blit : register(b0) { float4 blitRect; };  // uv offset xy, uv scale zw
float4 ps_blit(BlitOut i) : SV_Target
{
    return blitTex.SampleLevel(blitSamp, blitRect.xy + i.uv * blitRect.zw, 0);
}
)";

    struct Vtx
    {
        float x, y, z, w;
        float r, g, b, a;
        float s, t, q, fog;
    };

    struct DrawCB
    {
        float rtSize[4];
        float texDims[4];
        float fogColor[4];
        float p0[4];
        float p1[4];
        float p2[4];
        float region[4];
        float p3[4];
    };

    // Everything that changes how a batch of primitives is rendered.
    struct DrawKey
    {
        uint32_t fbp, fbw, fpsm, fbmsk;
        uint32_t zbp, zpsm, zmsk;
        uint32_t tbp0, tbw, tpsm, tw, th, tcc, tfx, cbp, cpsm, csm, csa;
        uint64_t clamp, alpha, test, tex1, fba;
        uint32_t tme, abe, fge, fst, line;
        uint32_t scx0, scx1, scy0, scy1;
        uint32_t fog;
        uint32_t texa;
        uint32_t clutVersion;
        uint32_t colclamp;
        uint32_t hud; // widescreen 2D-layer x scale (float bits; 0 = none)

        bool operator==(const DrawKey &o) const { return std::memcmp(this, &o, sizeof(DrawKey)) == 0; }
    };
}

struct GSD3D11Backend::Impl
{
    GSCpuBackend mem;
    uint8_t *vram = nullptr;
    uint32_t vramSize = 0;
    bool gpuReady = false;
    bool gpuFailed = false;
    uint32_t scale = 3;

    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<ID3D11VertexShader> vs, vsBlit;
    ComPtr<ID3D11PixelShader> ps, psBlit;
    ComPtr<ID3D11InputLayout> layout;
    ComPtr<ID3D11Buffer> vb, cb, blitCb;
    uint32_t vbCapacity = 0;
    uint32_t vbWriteOffset = 0; // append-only ring: NO_OVERWRITE maps, DISCARD on wrap
    // Native RenderWare geometry.
    ComPtr<ID3D11VertexShader> vsNative;
    ComPtr<ID3D11InputLayout> layoutNative;
    ComPtr<ID3D11Buffer> cbNative;
    struct NativeVtx
    {
        float pos[3];
        float uv[2];
        uint8_t col[4];
        int8_t nrm[4];
    };
    struct NativeSector
    {
        ComPtr<ID3D11Buffer> vb;
        uint32_t verts = 0, numVerts = 0;
        uint64_t key = 0; // array pointers + a sample of the data: sectors are freed and reallocated per arena
    };
    struct NativeMesh
    {
        ComPtr<ID3D11Buffer> ib;
        uint32_t indices = 0, numIndices = 0;
        uint64_t key = 0;
        bool strip = false;
    };
    // RwIm3D jobs: per-draw geometry from the snapshot ring in dynamic buffers (DISCARD on each write).
    NativeSector im3dSector;
    NativeMesh im3dMesh;
    uint32_t im3dVbCap = 0, im3dIbCap = 0;
    std::vector<NativeVtx> im3dVtx;
    std::vector<float> im3dX; // widescreen 2D layer: Im3D vertex screen x
    std::unordered_map<uint32_t, NativeSector> nativeSectors;
    std::unordered_map<uint32_t, NativeMesh> nativeMeshes;
    const nrw::MeshJob *nativeJob = nullptr;
    bool nativeEnvPass = false; // drawing the env map pass of nativeJob (texture = job.envTexture)
    uint32_t pendingRasterTex = 0; // screen-space native job (game particles): the pending batch samples this raster
    NativeSector *nativeSector = nullptr;
    NativeMesh *nativeMesh = nullptr;
    // Draw-state cache for flushPending. Anything else that changes context state (blit, present,
    // latch) bumps pipeGen so the next draw rebinds everything.
    uint64_t pipeGen = 1;
    struct BoundDrawState
    {
        uint64_t gen = 0;
        uint64_t hostEpoch = 0;
        ID3D11RenderTargetView *rtv = nullptr;
        ID3D11DepthStencilView *dsv = nullptr;
        D3D11_VIEWPORT vp{};
        D3D11_RECT sc{};
        ID3D11ShaderResourceView *srv = nullptr;
        ID3D11SamplerState *smp = nullptr;
        ID3D11BlendState *bs = nullptr;
        float bf[4]{};
        ID3D11DepthStencilState *ds = nullptr;
        bool cbValid = false;
        unsigned char cbData[256]{};
    } bound;
    ComPtr<ID3D11SamplerState> samplers[4]; // [linear][repeat]
    ComPtr<ID3D11SamplerState> anisoSamplers[2]; // [repeat]: linear draws of mipmapped textures (TextureFiltering >= 2)
    uint32_t textureFiltering = 0;              // [Display] TextureFiltering
    bool boundTexHasMips = false;               // set by rasterTexture: the texture it returned has a mip chain
    bool drawTexHasMips = false;                // the current draw samples such a texture
    ComPtr<ID3D11SamplerState> pointClamp, linearClamp;
    ComPtr<ID3D11RasterizerState> raster;
    std::unordered_map<uint64_t, ComPtr<ID3D11BlendState>> blendStates;
    std::unordered_map<uint32_t, ComPtr<ID3D11DepthStencilState>> depthStates;
    ComPtr<ID3D11BlendState> blendOpaque;
    ComPtr<ID3D11DepthStencilState> depthOff;

    struct RenderTarget
    {
        uint32_t fbpBlock = 0, fbw = 0;
        uint8_t psm = 0;
        uint32_t w = 0, h = 0; // native
        ComPtr<ID3D11Texture2D> tex;
        ComPtr<ID3D11RenderTargetView> rtv;
        ComPtr<ID3D11ShaderResourceView> srv;
        bool gpuDirty = false;
        bool needsUpload = false;
        bool skipNextSync = false; // the pending upload replaces this target's dirty rows: no readback
        // Native rows whose VRAM contents changed since the last upload (inclusive).
        uint32_t upY0 = 0xFFFFFFFFu, upY1 = 0u;
        // Native pixel rows written on the GPU since the last sync (inclusive range).
        uint32_t dirtyY0 = 0xFFFFFFFFu, dirtyY1 = 0u;
        // Native pixel columns written on the GPU since the last sync (inclusive range).
        uint32_t dirtyX0 = 0xFFFFFFFFu, dirtyX1 = 0u;
        uint64_t lastUse = 0;
    };
    std::list<RenderTarget> rts;

    struct DepthTarget
    {
        uint32_t zbpBlock = 0;
        uint32_t w = 0, h = 0;
        ComPtr<ID3D11Texture2D> tex;
        ComPtr<ID3D11DepthStencilView> dsv;
    };
    std::list<DepthTarget> depths;

    struct CachedTexture
    {
        ComPtr<ID3D11Texture2D> tex;
        ComPtr<ID3D11ShaderResourceView> srv;
        uint32_t w = 0, h = 0;
        uint64_t pageStamp = 0;
        uint64_t lastUse = 0;
    };
    std::unordered_map<uint64_t, CachedTexture> texCache;
    std::unordered_map<uint64_t, CachedTexture> contentCache; // keyed by texture params + VRAM page contents

    std::array<uint32_t, 512> pageVersion{};
    // PS2X_STALE_LOG: last host->local upload that touched each page (who overwrote a bound texture).
    struct PageWrite { uint32_t seq = 0, dbp = 0, dbw = 0, dpsm = 0, w = 0, h = 0, y = 0; };
    std::array<PageWrite, 512> pageHist{};
    uint32_t uploadSeq = 0;
    const bool staleLog = std::getenv("PS2X_STALE_LOG") != nullptr;
    // PS2X_CLOBBER_LOG=<n>: the last writer of every 256-byte GS block (host->local uploads, local->local copies,
    // render-target write-backs). A draw sampling a VRAM texture or CLUT whose blocks were last written by something
    // other than its own upload prints one line per (texture, writer) pair, up to n lines.
    struct BlockWriter { uint32_t seq = 0; char kind = 0; uint32_t base = 0, bw = 0, psm = 0, x = 0, y = 0, w = 0, h = 0; uint64_t frame = 0; };
    const int clobberLogInit = std::getenv("PS2X_CLOBBER_LOG") ? std::atoi(std::getenv("PS2X_CLOBBER_LOG")) : 0;
    int clobberLeft = clobberLogInit;
    std::vector<uint32_t> blockLast;     // per block: writer ring index + 1
    std::vector<BlockWriter> writers;    // ring
    uint32_t writerNext = 0;
    std::vector<uint64_t> clobberSeen;

    static uint32_t gsBlockOf(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y)
    {
        switch (psm)
        {
        case GS_PSM_T4: return (GSPSMT4::addrPSMT4(base, bw, x, y) >> 9) & 0x3FFFu;
        case GS_PSM_T8: return (GSPSMT8::addrPSMT8(base, bw, x, y) >> 8) & 0x3FFFu;
        case GS_PSM_CT16: case GS_PSM_CT16S: case GS_PSM_Z16: case GS_PSM_Z16S:
            return (GSPSMCT16::addrPSMCT16(base, bw, x, y) >> 8) & 0x3FFFu;
        default: return (GSPSMCT32::addrPSMCT32(base, bw, x, y) >> 8) & 0x3FFFu;
        }
    }
    template <class F>
    static void forEachGsBlock(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h, F f)
    {
        uint32_t cw = 8, ch = 8;
        switch (psm)
        {
        case GS_PSM_T4: cw = 32; ch = 16; break;
        case GS_PSM_T8: cw = 16; ch = 16; break;
        case GS_PSM_CT16: case GS_PSM_CT16S: case GS_PSM_Z16: case GS_PSM_Z16S: cw = 16; ch = 8; break;
        default: break;
        }
        if (w == 0u || h == 0u || w > 4096u || h > 4096u)
            return;
        for (uint32_t yy = y & ~(ch - 1u); yy < y + h; yy += ch)
            for (uint32_t xx = x & ~(cw - 1u); xx < x + w; xx += cw)
                f(gsBlockOf(psm, base, std::max<uint32_t>(bw, 1u), xx, yy));
    }
    void recordWriter(char kind, uint32_t base, uint32_t bw, uint32_t psm, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
    {
        if (clobberLogInit <= 0)
            return;
        if (blockLast.empty())
        {
            blockLast.assign(16384u, 0u);
            writers.resize(1u << 16);
        }
        const uint32_t idx = writerNext++ & ((1u << 16) - 1u);
        writers[idx] = {writerNext, kind, base, bw, psm, x, y, w, h, frameCounter};
        forEachGsBlock(psm, base, bw, x, y, w, h, [&](uint32_t b) { blockLast[b] = idx + 1u; });
    }
    void checkClobber(const char *what, uint32_t base, uint32_t bw, uint32_t psm, uint32_t w, uint32_t h, uint32_t tbp0)
    {
        if (clobberLeft <= 0 || blockLast.empty())
            return;
        const BlockWriter *bad = nullptr;
        uint32_t badBlock = 0;
        forEachGsBlock(psm, base, bw, 0, 0, w, h, [&](uint32_t b)
        {
            if (bad || !blockLast[b])
                return;
            const BlockWriter &wr = writers[blockLast[b] - 1u];
            // Uploads and copies are RenderWare's texture cache at work (it batches several textures and CLUTs into
            // one transfer). Suspect: a render-target write-back (this backend's own VRAM write) over a texture other
            // than the target itself.
            if (wr.kind != 'R' || wr.base == base || wr.base == tbp0)
                return;
            bad = &wr;
            badBlock = b;
        });
        if (!bad)
            return;
        const uint64_t key = (static_cast<uint64_t>(tbp0) << 40) ^ (static_cast<uint64_t>(base) << 20) ^
                             (static_cast<uint64_t>(bad->kind) << 56) ^ bad->base;
        if (std::find(clobberSeen.begin(), clobberSeen.end(), key) != clobberSeen.end())
            return;
        clobberSeen.push_back(key);
        --clobberLeft;
        std::printf("[clobber] frame=%llu %s base=%u bw=%u psm=%u %ux%u (tex tbp=%u): block %u last written by %c base=%u bw=%u psm=%u "
                    "rect=(%u,%u %ux%u) seq=%u frame=%llu (now seq %u)%c",
                    static_cast<unsigned long long>(frameCounter), what, base, bw, psm, w, h, tbp0, badBlock, bad->kind, bad->base,
                    bad->bw, bad->psm, bad->x, bad->y, bad->w, bad->h, bad->seq, static_cast<unsigned long long>(bad->frame),
                    writerNext, 10);
        std::fflush(stdout);
    }
    std::array<uint16_t, 512> clut{};
    std::array<uint32_t, 2> clutCbp{0xFFFFFFFFu, 0xFFFFFFFFu};
    uint32_t clutVersion = 0;

    std::vector<Vtx> pending;
    DrawKey pendingKey{};
    // Widescreen=1 (the 3D cameras get a 16:9 view window and the 4:3 frame is shown stretched to 16:9): the 2D
    // layer -- RwIm2D and parallel-projection (HUD camera) draws -- is drawn 3/4 as wide about the frame's centre,
    // so HUD, text and menu panels keep their proportions. Draws nearly as wide as the frame (fades, flashes,
    // the motion blur, full-screen backgrounds) stay full width. PS2X_WS_HUD=0 turns it off.
    float hudScale = 1.0f;
    static bool hudWidescreen()
    {
        static const bool s_on = []()
        {
            const char *v = std::getenv("PS2X_WS_HUD");
            return ps2host::config().widescreen && !(v && *v == '0');
        }();
        return s_on;
    }
    static constexpr float kHudScale = 0.75f;      // (4/3) / (16/9)
    static constexpr float kHudFullWidth = 576.0f; // 90% of the 640-pixel frame
    // Frames without a 3D scene (movies, loading and text screens) are shown 4:3 with side bars instead, their 2D
    // untouched: a frame is "wide" when the previous one drew perspective world / object meshes into the frame;
    // the 2D correction and the presentation aspect use the same flag (latched with the frame in Present).
    bool frame3D = false;     // this frame drew perspective sectors / atomics into a frame-sized target
    bool hudOn = false;       // this frame's 2D correction (hudWidescreen() && the previous frame had 3D)
    bool displayWide = true;  // the latched frame: 16:9 (or 4:3 with bars)
    // The latch follows drawn frames only: a present with no draws since the last one is the same game frame shown
    // again (the game below the display's rate) and says nothing about 3D. Going back to 4:3 also waits for
    // kNarrowAfter drawn frames without 3D, so a frame or two without world draws (a load hitch, a cut) does not
    // flash the bars; a movie or loading screen still turns 4:3 within half a second.
    uint64_t latchDraws = 0;
    uint32_t framesWithout3D = 0;
    static constexpr uint32_t kNarrowAfter = 30;
    GSDrawState pendingState{};
    bool hasPending = false;
    uint64_t frameCounter = 0;

    // Feedback copy (texture == render target).
    ComPtr<ID3D11Texture2D> feedbackTex;
    ComPtr<ID3D11ShaderResourceView> feedbackSrv;

    // Latched display frame.
    ComPtr<ID3D11Texture2D> displayTex;
    ComPtr<ID3D11ShaderResourceView> displaySrv;
    uint32_t displayW = 0, displayH = 0;
    float displayU = 1.0f, displayV = 1.0f;
    bool hasDisplay = false;

    uint32_t lastUploadDbp = 0;
    // Page span of the host->local transfer in progress (pixel data arrives after BeginTransfer).
    uint32_t uploadFirst = 1u, uploadLast = 0u;
    uint64_t statNativeDraws = 0;
    uint64_t statDraws = 0, statSyncs = 0, statUploads = 0, statTexDecodes = 0, statTexContentHits = 0, statSkippedSyncs = 0;
    const bool statsEnabled = std::getenv("PS2X_GS_STATS") != nullptr;
    std::unordered_map<uint64_t, uint32_t> decodeHist; // PS2X_GS_STATS: decodes per tbp/psm/size since last report
    std::vector<uint32_t> rawScratch;                  // decodedTexture: raw texels of the texture being looked up
    uint64_t contentEvictFrame = 0;
    const char *syncReason = "?";
    char syncDetail[96] = "";
    const bool syncLogEnabled = std::getenv("PS2X_SYNC_LOG") != nullptr;
    struct ClutCacheEntry
    {
        uint64_t stamp = 0;
        std::array<uint32_t, 256> raw{};
    };
    std::unordered_map<uint64_t, ClutCacheEntry> clutCache;
    // A texture that lies inside a render target (screen-grab effects: the burning-car heat haze samples
    // 256x256 of the frame buffer every frame) is sampled straight from the GPU target. The VRAM path meant
    // a full GPU->CPU readback per such draw (two per frame, match fps 5-20 while cars burn). The stale
    // green car reflections this was once blamed for came from the sceGszbufaddr VRAM-layout bug.
    // PS2X_NO_RT_SUBTEX=1 restores the readback path.
    const bool disableRtSubTex = std::getenv("PS2X_NO_RT_SUBTEX") != nullptr;
    char lastPresent[160] = "none";
    std::unordered_map<std::string, uint64_t> syncReasons;
    std::unordered_map<uint32_t, uint64_t> fmtStats;

    // ---------------------------------------------------------------- setup
    bool initGpu()
    {
        if (gpuReady)
            return true;
        if (gpuFailed || !ps2host::isReady() || !ps2host::device())
            return false;
        gpuFailed = true; // cleared on success
        dev = ps2host::device();
        ctx = ps2host::context();

        auto compile = [&](const char *entry, const char *target, ComPtr<ID3DBlob> &out) -> bool
        {
            ComPtr<ID3DBlob> err;
            if (FAILED(D3DCompile(kGsShader, std::strlen(kGsShader), "gs_d3d11", nullptr, nullptr, entry, target,
                                  D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &out, &err)))
            {
                std::fprintf(stderr, "[gs-d3d11] shader %s failed: %s\n", entry,
                             err ? static_cast<const char *>(err->GetBufferPointer()) : "?");
                return false;
            }
            return true;
        };
        ComPtr<ID3DBlob> vsb, psb, vsbb, psbb, vsnb;
        if (!compile("vs_main", "vs_5_0", vsb) || !compile("ps_main", "ps_5_0", psb) ||
            !compile("vs_blit", "vs_5_0", vsbb) || !compile("ps_blit", "ps_5_0", psbb) ||
            !compile("vs_native", "vs_5_0", vsnb))
            return false;
        dev->CreateVertexShader(vsnb->GetBufferPointer(), vsnb->GetBufferSize(), nullptr, &vsNative);
        {
            const D3D11_INPUT_ELEMENT_DESC nil[] = {
                {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
                {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0},
                {"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UINT, 0, 20, D3D11_INPUT_PER_VERTEX_DATA, 0},
                {"NORMAL", 0, DXGI_FORMAT_R8G8B8A8_SINT, 0, 24, D3D11_INPUT_PER_VERTEX_DATA, 0},
            };
            dev->CreateInputLayout(nil, 4, vsnb->GetBufferPointer(), vsnb->GetBufferSize(), &layoutNative);
        }
        dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs);
        dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps);
        dev->CreateVertexShader(vsbb->GetBufferPointer(), vsbb->GetBufferSize(), nullptr, &vsBlit);
        dev->CreatePixelShader(psbb->GetBufferPointer(), psbb->GetBufferSize(), nullptr, &psBlit);

        const D3D11_INPUT_ELEMENT_DESC il[] = {
            {"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
            {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0},
            {"TEXCOORD", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 32, D3D11_INPUT_PER_VERTEX_DATA, 0},
        };
        dev->CreateInputLayout(il, 3, vsb->GetBufferPointer(), vsb->GetBufferSize(), &layout);

        D3D11_BUFFER_DESC cbd{};
        cbd.ByteWidth = sizeof(DrawCB);
        cbd.Usage = D3D11_USAGE_DYNAMIC;
        cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        dev->CreateBuffer(&cbd, nullptr, &cb);
        cbd.ByteWidth = 16;
        dev->CreateBuffer(&cbd, nullptr, &blitCb);
        cbd.ByteWidth = 23 * 16;
        dev->CreateBuffer(&cbd, nullptr, &cbNative);

        for (int lin = 0; lin < 2; ++lin)
            for (int rep = 0; rep < 2; ++rep)
            {
                D3D11_SAMPLER_DESC sd{};
                sd.Filter = lin ? D3D11_FILTER_MIN_MAG_MIP_LINEAR : D3D11_FILTER_MIN_MAG_MIP_POINT;
                sd.AddressU = sd.AddressV = sd.AddressW = rep ? D3D11_TEXTURE_ADDRESS_WRAP : D3D11_TEXTURE_ADDRESS_CLAMP;
                sd.MaxLOD = D3D11_FLOAT32_MAX;
                dev->CreateSamplerState(&sd, &samplers[lin * 2 + rep]);
            }
        pointClamp = samplers[0];
        linearClamp = samplers[2];
        textureFiltering = ps2host::config().textureFiltering;
        if (const char *v = std::getenv("PS2X_TEXTURE_FILTERING"); v && *v)
            textureFiltering = static_cast<uint32_t>(std::clamp(std::atoi(v), 0, 16));
        if (textureFiltering >= 2u)
            for (int rep = 0; rep < 2; ++rep)
            {
                D3D11_SAMPLER_DESC sd{};
                sd.Filter = D3D11_FILTER_ANISOTROPIC;
                sd.MaxAnisotropy = textureFiltering;
                sd.AddressU = sd.AddressV = sd.AddressW = rep ? D3D11_TEXTURE_ADDRESS_WRAP : D3D11_TEXTURE_ADDRESS_CLAMP;
                sd.MaxLOD = D3D11_FLOAT32_MAX;
                dev->CreateSamplerState(&sd, &anisoSamplers[rep]);
            }

        D3D11_RASTERIZER_DESC rd{};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.ScissorEnable = TRUE;
        rd.DepthClipEnable = FALSE;
        dev->CreateRasterizerState(&rd, &raster);

        D3D11_BLEND_DESC bd{};
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        dev->CreateBlendState(&bd, &blendOpaque);
        D3D11_DEPTH_STENCIL_DESC dd{};
        dd.DepthEnable = FALSE;
        dev->CreateDepthStencilState(&dd, &depthOff);

        gpuReady = true;
        gpuFailed = false;
        std::printf("[gs-d3d11] hardware GS renderer ready (internal scale %ux)\n", scale);
        return true;
    }

    // ---------------------------------------------------------------- VRAM <-> RT
    void markPagesDirty(uint32_t first, uint32_t last)
    {
        for (uint32_t p = first; p <= last && p < 512u; ++p)
            ++pageVersion[p];
    }

    void rtPageSpan(const RenderTarget &rt, uint32_t &first, uint32_t &last) const
    {
        pageSpan(rt.fbpBlock, rt.fbw, rt.psm, 0, rt.h, first, last);
    }

    bool createTexture(uint32_t w, uint32_t h, UINT bind, ComPtr<ID3D11Texture2D> &tex,
                       DXGI_FORMAT fmt = DXGI_FORMAT_R8G8B8A8_UNORM, uint32_t mipLevels = 1)
    {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = std::max<uint32_t>(w, 1u);
        td.Height = std::max<uint32_t>(h, 1u);
        td.MipLevels = std::max<uint32_t>(mipLevels, 1u);
        td.ArraySize = 1;
        td.Format = fmt;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = bind;
        return SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &tex));
    }

    void blit(ID3D11ShaderResourceView *src, ID3D11RenderTargetView *dst, float dstW, float dstH,
              float u0, float v0, float us, float vs_, bool linear, float dstX = 0.0f, float dstY = 0.0f)
    {
        ++pipeGen;
        D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(ctx->Map(blitCb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
        {
            const float r[4] = {u0, v0, us, vs_};
            std::memcpy(m.pData, r, sizeof(r));
            ctx->Unmap(blitCb.Get(), 0);
        }
        D3D11_VIEWPORT vp{dstX, dstY, dstW, dstH, 0, 1};
        ctx->RSSetViewports(1, &vp);
        D3D11_RECT sc{static_cast<LONG>(dstX), static_cast<LONG>(dstY), static_cast<LONG>(dstX + dstW), static_cast<LONG>(dstY + dstH)};
        ctx->RSSetScissorRects(1, &sc);
        ctx->RSSetState(raster.Get());
        ctx->OMSetRenderTargets(1, &dst, nullptr);
        ctx->OMSetBlendState(blendOpaque.Get(), nullptr, 0xFFFFFFFFu);
        ctx->OMSetDepthStencilState(depthOff.Get(), 0);
        ctx->IASetInputLayout(nullptr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(vsBlit.Get(), nullptr, 0);
        ctx->PSSetShader(psBlit.Get(), nullptr, 0);
        ID3D11Buffer *b = blitCb.Get();
        ctx->PSSetConstantBuffers(0, 1, &b);
        ctx->PSSetShaderResources(0, 1, &src);
        ID3D11SamplerState *s = linear ? linearClamp.Get() : pointClamp.Get();
        ctx->PSSetSamplers(0, 1, &s);
        ctx->Draw(3, 0);
        ID3D11ShaderResourceView *nullSrv = nullptr;
        ctx->PSSetShaderResources(0, 1, &nullSrv);
        ID3D11RenderTargetView *nullRtv = nullptr;
        ctx->OMSetRenderTargets(1, &nullRtv, nullptr);
    }

    // Decode a frame-buffer region of local memory to RGBA8 (alpha normalized as a/128).
    void decodeFrame(uint32_t fbpBlock, uint32_t fbw, uint8_t psm, uint32_t w, uint32_t h, std::vector<uint32_t> &out,
                     uint32_t y0 = 0u)
    {
        out.assign(static_cast<size_t>(w) * h, 0u);
        const uint32_t readPsm = is16(psm) ? psm : (is24(psm) ? GS_PSM_CT24 : GS_PSM_CT32);
        mem.ReadVramRect(readPsm, fbpBlock, fbw, 0u, y0, w, h, out.data());
        for (uint32_t y = 0; y < h; ++y)
            for (uint32_t x = 0; x < w; ++x)
            {
                uint32_t c = out[static_cast<size_t>(y) * w + x];
                uint32_t a;
                if (is16(psm))
                {
                    c = expand16(c, GSTexaReg{}, false);
                    a = c >> 24;
                }
                else if (is24(psm))
                    a = 0x80u;
                else
                    a = c >> 24;
                const uint32_t an = std::min<uint32_t>(255u, (a * 255u + 64u) / 128u);
                out[static_cast<size_t>(y) * w + x] = (c & 0x00FFFFFFu) | (an << 24);
            }
    }

    void uploadRtFromVram(RenderTarget &rt)
    {
        // Only the rows invalidated since the last upload (whole target for a fresh one).
        uint32_t y0 = 0u, y1 = rt.h - 1u;
        if (rt.needsUpload && rt.upY0 != 0xFFFFFFFFu)
        {
            y0 = std::min(rt.upY0, rt.h - 1u);
            y1 = std::min(rt.upY1, rt.h - 1u);
        }
        const uint32_t hh = y1 - y0 + 1u;
        {
            static int s_log = std::getenv("PS2X_RT_UPLOAD_LOG") ? 200 : 0;
            if (s_log > 0)
            {
                --s_log;
                std::printf("[rt-upload] fbp=%u fbw=%u psm=%u %ux%u rows=%u-%u reason=%s lastUpload=%u\n", rt.fbpBlock, rt.fbw, rt.psm,
                            rt.w, rt.h, y0, y1, syncReason ? syncReason : "?", lastUploadDbp);
                std::fflush(stdout);
            }
        }
        std::vector<uint32_t> pixels;
        decodeFrame(rt.fbpBlock, rt.fbw, rt.psm, rt.w, hh, pixels, y0);
        ComPtr<ID3D11Texture2D> staging;
        if (!createTexture(rt.w, hh, D3D11_BIND_SHADER_RESOURCE, staging))
            return;
        ctx->UpdateSubresource(staging.Get(), 0, nullptr, pixels.data(), rt.w * 4u, 0);
        ComPtr<ID3D11ShaderResourceView> srv;
        dev->CreateShaderResourceView(staging.Get(), nullptr, &srv);
        blit(srv.Get(), rt.rtv.Get(), static_cast<float>(rt.w * scale), static_cast<float>(hh * scale),
             0, 0, 1, 1, false, 0.0f, static_cast<float>(y0 * scale));
        rt.needsUpload = false;
        rt.upY0 = 0xFFFFFFFFu;
        rt.upY1 = 0u;
        ++statUploads;
    }

    // Write GPU render-target contents back to local memory (point-sampled down to native).
    void syncRtToVram(RenderTarget &rt)
    {
        if (!rt.gpuDirty)
            return;
        {
            // PS2X_SYNC_LOG=<sec>: log readbacks starting that many seconds after the first one.
            static const char *s_logEnv = std::getenv("PS2X_SYNC_LOG");
            static const double s_logSec = s_logEnv ? std::atof(s_logEnv) : 0.0;
            static const auto s_logBoot = std::chrono::steady_clock::now();
            static int s_logged = 0;
            if (s_logEnv && s_logged < 400 &&
                std::chrono::duration<double>(std::chrono::steady_clock::now() - s_logBoot).count() >= s_logSec)
            {
                ++s_logged;
                std::printf("[sync] reason=%s fbp=%u (block %u) fbw=%u psm=%u %ux%u dirtyRows=%u-%u frame=%llu %s\n", syncReason,
                            rt.fbpBlock / 32u, rt.fbpBlock, rt.fbw, rt.psm, rt.w, rt.h, rt.dirtyY0, rt.dirtyY1,
                            static_cast<unsigned long long>(frameCounter), syncDetail);
            }
        }
        flushPending();
        ComPtr<ID3D11Texture2D> nativeTex;
        if (!createTexture(rt.w, rt.h, D3D11_BIND_RENDER_TARGET, nativeTex))
            return;
        ComPtr<ID3D11RenderTargetView> nativeRtv;
        dev->CreateRenderTargetView(nativeTex.Get(), nullptr, &nativeRtv);
        const float half = 0.5f / static_cast<float>(scale);
        blit(rt.srv.Get(), nativeRtv.Get(), static_cast<float>(rt.w), static_cast<float>(rt.h),
             0.0f, 0.0f, 1.0f, 1.0f, false);
        (void)half;

        D3D11_TEXTURE2D_DESC td{};
        nativeTex->GetDesc(&td);
        td.Usage = D3D11_USAGE_STAGING;
        td.BindFlags = 0;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> staging;
        if (FAILED(dev->CreateTexture2D(&td, nullptr, &staging)))
            return;
        ctx->CopyResource(staging.Get(), nativeTex.Get());
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m)))
            return;
        // Only the rows the GPU drew. The rest of the target merely overlaps VRAM (e.g. a 256x288 env-map
        // raster runs 32 rows into the next allocation) and holds what was there when the target was
        // created; writing it back stamped stale copies over textures uploaded since (green car / HUD
        // garbage on texture-heavy arenas). PS2X_SYNC_ALL_ROWS=1 restores the old behaviour.
        static const bool s_allRows = std::getenv("PS2X_SYNC_ALL_ROWS") != nullptr;
        // Same for columns: an effect drawn into a corner of a wide target must not write back the rest
        // of its rows (stale textures over the HUD during the car-destroyed sequence).
        const uint32_t yFirst = s_allRows ? 0u : rt.dirtyY0;
        const uint32_t yEnd = s_allRows ? rt.h : std::min(rt.h, rt.dirtyY1 + 1u);
        const uint32_t xFirst = (s_allRows || rt.dirtyX0 == 0xFFFFFFFFu) ? 0u : std::min(rt.dirtyX0, rt.w);
        const uint32_t xEnd = (s_allRows || rt.dirtyX0 == 0xFFFFFFFFu) ? rt.w : std::min(rt.w, rt.dirtyX1 + 1u);
        for (uint32_t y = yFirst; y < yEnd; ++y)
        {
            const uint32_t *row = reinterpret_cast<const uint32_t *>(static_cast<const uint8_t *>(m.pData) + y * m.RowPitch);
            for (uint32_t x = xFirst; x < xEnd; ++x)
            {
                const uint32_t c = row[x];
                const uint32_t aRaw = ((c >> 24) * 128u + 127u) / 255u;
                if (is16(rt.psm))
                {
                    const uint32_t r = (c & 0xFFu) >> 3, g = ((c >> 8) & 0xFFu) >> 3, b = ((c >> 16) & 0xFFu) >> 3;
                    const uint32_t v = r | (g << 5) | (b << 10) | (aRaw >= 0x40u ? 0x8000u : 0u);
                    mem.WriteVram(rt.psm, rt.fbpBlock, rt.fbw, x, y, v);
                }
                else if (is24(rt.psm))
                    mem.WriteVram(GS_PSM_CT24, rt.fbpBlock, rt.fbw, x, y, c & 0x00FFFFFFu);
                else
                    mem.WriteVram(GS_PSM_CT32, rt.fbpBlock, rt.fbw, x, y, (c & 0x00FFFFFFu) | (aRaw << 24));
            }
        }
        ctx->Unmap(staging.Get(), 0);
        if (yEnd > yFirst && xEnd > xFirst)
            recordWriter('R', rt.fbpBlock, rt.fbw, rt.psm, xFirst, yFirst, xEnd - xFirst, yEnd - yFirst);
        rt.gpuDirty = false;
        rt.dirtyY0 = 0xFFFFFFFFu;
        rt.dirtyY1 = 0u;
        rt.dirtyX0 = 0xFFFFFFFFu;
        rt.dirtyX1 = 0u;
        uint32_t first, last;
        rtPageSpan(rt, first, last);
        markPagesDirty(first, last);
        ++statSyncs;
        ++syncReasons[syncReason];
    }

    void syncOverlapping(uint32_t first, uint32_t last)
    {
        for (auto &rt : rts)
        {
            if (rt.skipNextSync)
            {
                rt.skipNextSync = false; // BeginTransfer: this upload rewrites the rows it would read back
                continue;
            }
            if (!rt.gpuDirty)
                continue;
            uint32_t a, b;
            rtPageSpan(rt, a, b);
            if (!spansOverlap(first, last, a, b))
                continue;
            // Only sync when the requested pages intersect rows the GPU actually wrote. Games keep
            // CLUTs and small textures in the unused lines below the visible framebuffer.
            uint32_t pw, ph;
            pageSize(rt.psm, pw, ph);
            const uint32_t pagesPerRow = std::max<uint32_t>(1u, (rt.fbw * 64u + pw - 1u) / pw);
            const uint32_t basePage = rt.fbpBlock / 32u;
            const uint32_t lo = std::max(first, basePage) - basePage;
            const uint32_t hi = std::min(last, b) - basePage;
            const uint32_t rowY0 = (lo / pagesPerRow) * ph;
            const uint32_t rowY1 = (hi / pagesPerRow + 1u) * ph - 1u;
            if (rt.dirtyY0 != 0xFFFFFFFFu && (rowY1 < rt.dirtyY0 || rowY0 > rt.dirtyY1))
                continue;
            syncRtToVram(rt);
        }
    }

    void invalidateOverlapping(uint32_t first, uint32_t last)
    {
        for (auto &rt : rts)
        {
            uint32_t a, b;
            rtPageSpan(rt, a, b);
            if (!spansOverlap(first, last, a, b))
                continue;
            uint32_t pw, ph;
            pageSize(rt.psm, pw, ph);
            const uint32_t pagesPerRow = std::max<uint32_t>(1u, (rt.fbw * 64u + pw - 1u) / pw);
            const uint32_t basePage = rt.fbpBlock / 32u;
            const uint32_t lo = std::max(first, basePage) - basePage;
            const uint32_t hi = std::min(last, b) - basePage;
            const uint32_t rowY0 = (lo / pagesPerRow) * ph;
            const uint32_t rowY1 = (hi / pagesPerRow + 1u) * ph - 1u;
            if (rowY0 >= rt.h)
                continue;
            rt.needsUpload = true;
            rt.upY0 = std::min(rt.upY0, rowY0);
            rt.upY1 = std::max(rt.upY1, std::min(rowY1, rt.h - 1u));
        }
    }

    RenderTarget *findRt(uint32_t fbpBlock)
    {
        for (auto &rt : rts)
            if (rt.fbpBlock == fbpBlock)
                return &rt;
        return nullptr;
    }

    RenderTarget *getRt(uint32_t fbpBlock, uint32_t fbw, uint8_t psm, uint32_t minH)
    {
        fbw = std::max<uint32_t>(fbw, 1u);
        if (psm == GS_PSM_Z32 || psm == GS_PSM_Z24 || psm == GS_PSM_Z16 || psm == GS_PSM_Z16S)
            psm = (psm == GS_PSM_Z16 || psm == GS_PSM_Z16S) ? GS_PSM_CT16 : GS_PSM_CT32;
        const uint32_t w = std::min<uint32_t>(fbw * 64u, 2048u);
        uint32_t h = std::max<uint32_t>(minH, 256u);
        h = std::min<uint32_t>((h + 31u) & ~31u, 2048u);

        RenderTarget *rt = findRt(fbpBlock);
        if (rt && rt->fbw == fbw && bitsPerPixel(rt->psm) == bitsPerPixel(psm) && rt->h >= h)
        {
            rt->psm = psm;
            if (rt->needsUpload)
                uploadRtFromVram(*rt);
            rt->lastUse = frameCounter;
            return rt;
        }
        uint32_t keepH = h;
        if (rt)
        {
            // Format / width / height change: write the old contents back, then rebuild.
            syncReason = "rt-realloc";
            syncRtToVram(*rt);
            if (rt->fbw == fbw)
                keepH = std::max(keepH, rt->h);
            for (auto it = rts.begin(); it != rts.end(); ++it)
                if (&*it == rt)
                {
                    rts.erase(it);
                    break;
                }
        }
        {
            static const bool s_log = std::getenv("PS2X_RT_NEW_LOG") != nullptr;
            static const auto s_t0 = std::chrono::steady_clock::now();
            if (s_log)
            {
                std::printf("[rt-new] t=%.1f fbp=%u fbw=%u psm=%u h=%u rts=%zu frame=%llu\n",
                            std::chrono::duration<double>(std::chrono::steady_clock::now() - s_t0).count(), fbpBlock, fbw,
                            psm, keepH, rts.size(), static_cast<unsigned long long>(frameCounter));
                std::fflush(stdout);
            }
        }
        RenderTarget nrt;
        nrt.fbpBlock = fbpBlock;
        nrt.fbw = fbw;
        nrt.psm = psm;
        nrt.w = w;
        nrt.h = keepH;
        if (!createTexture(w * scale, keepH * scale, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, nrt.tex))
            return nullptr;
        dev->CreateRenderTargetView(nrt.tex.Get(), nullptr, &nrt.rtv);
        dev->CreateShaderResourceView(nrt.tex.Get(), nullptr, &nrt.srv);
        rts.push_back(std::move(nrt));
        RenderTarget &out = rts.back();
        uploadRtFromVram(out);
        out.lastUse = frameCounter;
        return &out;
    }

    DepthTarget *getDepth(uint32_t zbpBlock, uint32_t w, uint32_t h)
    {
        for (auto &d : depths)
            if (d.zbpBlock == zbpBlock)
            {
                if (d.w == w && d.h == h)
                    return &d;
                d.tex.Reset();
                d.dsv.Reset();
                d.w = w;
                d.h = h;
                if (!createTexture(w * scale, h * scale, D3D11_BIND_DEPTH_STENCIL, d.tex, DXGI_FORMAT_D32_FLOAT))
                    return nullptr;
                dev->CreateDepthStencilView(d.tex.Get(), nullptr, &d.dsv);
                ctx->ClearDepthStencilView(d.dsv.Get(), D3D11_CLEAR_DEPTH, 0.0f, 0);
                return &d;
            }
        DepthTarget d;
        d.zbpBlock = zbpBlock;
        d.w = w;
        d.h = h;
        if (!createTexture(w * scale, h * scale, D3D11_BIND_DEPTH_STENCIL, d.tex, DXGI_FORMAT_D32_FLOAT))
            return nullptr;
        dev->CreateDepthStencilView(d.tex.Get(), nullptr, &d.dsv);
        ctx->ClearDepthStencilView(d.dsv.Get(), D3D11_CLEAR_DEPTH, 0.0f, 0);
        depths.push_back(std::move(d));
        return &depths.back();
    }

    // ---------------------------------------------------------------- textures
    void loadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
    {
        if (!isIndexed(tex0.psm))
            return;
        switch (tex0.cld)
        {
        case 1: break;
        case 2: clutCbp[0] = tex0.cbp; break;
        case 3: clutCbp[1] = tex0.cbp; break;
        case 4:
            if (clutCbp[0] == tex0.cbp) return;
            clutCbp[0] = tex0.cbp;
            break;
        case 5:
            if (clutCbp[1] == tex0.cbp) return;
            clutCbp[1] = tex0.cbp;
            break;
        default:
            return;
        }
        // The CLUT source may live in a render target that has only been drawn on the GPU.
        uint32_t first, last;
        if (tex0.csm == 0u)
        {
            // CSM1 palettes are tiny: T8 = 16x16 (4 CT32 / 2 CT16 blocks), T4 = 8x2 (1 block). A 64-wide page
            // span reaches into the next page, which is often a camera-texture render target.
            const bool c16c = tex0.cpsm == GS_PSM_CT16 || tex0.cpsm == GS_PSM_CT16S;
            const uint32_t nblocks = isIndexed4(tex0.psm) ? 1u : (c16c ? 2u : 4u);
            first = tex0.cbp / 32u;
            last = (tex0.cbp + nblocks - 1u) / 32u;
        }
        else
            pageSpan(tex0.cbp, 1, tex0.cpsm, 0, 16, first, last);
        syncReason = "clut";
        if (syncLogEnabled)
            if (syncLogEnabled) std::snprintf(syncDetail, sizeof(syncDetail), "cbp=%u cpsm=%u csm=%u tex psm=%u tbp=%u pages=%u-%u", tex0.cbp, tex0.cpsm,
                          tex0.csm, tex0.psm, tex0.tbp0, first, last);
        syncOverlapping(first, last);
        syncDetail[0] = 0;

        const bool four = isIndexed4(tex0.psm);
        const bool c16 = tex0.cpsm == GS_PSM_CT16 || tex0.cpsm == GS_PSM_CT16S;
        const bool c32 = tex0.cpsm == GS_PSM_CT32 || tex0.cpsm == GS_PSM_CT24;
        if (!c16 && !c32)
            return;
        const uint32_t count = four ? 16u : 256u;
        const uint32_t csaMask = c16 ? 0x1Fu : 0x0Fu;
        const uint32_t dstBase = (static_cast<uint32_t>(tex0.csa) & csaMask) << 4u;
        const bool csm1Suffix = tex0.csm == 0u && c32 && !four;
        const uint32_t firstEntry = csm1Suffix ? dstBase : 0u;
        // Palette loads happen on most TEX0 writes; reading 256 swizzled entries each time was ~8% of a
        // match frame. Reuse the raw entries while the source pages are unchanged.
        uint64_t ckey = fnv1a(&tex0.cbp, sizeof(tex0.cbp));
        {
            const uint32_t k[] = {tex0.cpsm, tex0.csm, tex0.csa, four ? 1u : 0u, texclut.cbw, texclut.cou, texclut.cov};
            ckey = fnv1a(k, sizeof(k), ckey);
        }
        const uint64_t cstamp = texturePageStamp(first, last);
        ClutCacheEntry *cached = nullptr;
        {
            auto it = clutCache.find(ckey);
            if (it != clutCache.end() && it->second.stamp == cstamp)
                cached = &it->second;
        }
        ClutCacheEntry fresh{};
        for (uint32_t e = firstEntry; e < count; ++e)
        {
            uint32_t raw;
            if (cached)
                raw = cached->raw[e];
            else
            {
            uint32_t sx, sy, sw = 1u;
            if (tex0.csm == 0u)
            {
                const uint32_t si = swizzleClutIndexCSM1(e);
                sx = si & 0x0Fu;
                sy = si >> 4u;
            }
            else
            {
                sw = texclut.cbw ? texclut.cbw : 1u;
                sx = (static_cast<uint32_t>(texclut.cou) << 4u) + e;
                sy = texclut.cov;
            }
            raw = mem.ReadVram(tex0.cpsm, tex0.cbp, sw, sx, sy);
            fresh.raw[e] = raw;
            }
            const uint32_t d = (csm1Suffix ? e : dstBase + e) & (c16 ? 0x1FFu : 0xFFu);
            if (c16)
                clut[d] = static_cast<uint16_t>(raw);
            else
            {
                clut[d] = static_cast<uint16_t>(raw & 0xFFFFu);
                clut[d + 256u] = static_cast<uint16_t>(raw >> 16u);
            }
        }
        if (!cached)
        {
            if (clutCache.size() > 4096u)
                clutCache.clear();
            fresh.stamp = cstamp;
            clutCache[ckey] = fresh;
        }
        ++clutVersion;
    }

    uint32_t clutColor(const GSTex0Reg &tex0, const GSTexaReg &texa, uint32_t index)
    {
        const bool c16 = tex0.cpsm == GS_PSM_CT16 || tex0.cpsm == GS_PSM_CT16S;
        const uint32_t base = (static_cast<uint32_t>(tex0.csa) & (c16 ? 0x1Fu : 0x0Fu)) << 4u;
        const uint32_t si = isIndexed4(tex0.psm) ? (index & 0x0Fu) : index;
        uint32_t ci = (base + si) & (c16 ? 0x1FFu : 0xFFu);
        if (!c16 && tex0.csm == 0u && isIndexed8(tex0.psm))
            ci = std::min<uint32_t>((si & 0xF0u) + base, 240u) + (si & 0x0Fu);
        if (c16)
            return expand16(clut[ci], texa, true);
        const uint32_t raw = static_cast<uint32_t>(clut[ci]) | (static_cast<uint32_t>(clut[ci + 256u]) << 16u);
        return tex0.cpsm == GS_PSM_CT24 ? expand24(raw, texa) : raw;
    }

    // ---- Textures straight from RenderWare rasters (native draws) -----------------------------------
    // A RenderWare PS2 texture raster keeps a prebuilt DMA chain at originalPixels + 16 (VIF DIRECT ->
    // GIF BITBLTBUF/TRXPOS/TRXREG/TRXDIR + IMAGE) that uploads its pixels, mip levels and palette relative
    // to the raster's GS base; RenderWare's texture cache relocates it and re-uploads it whenever the
    // texture is used while not resident. Native draws replay the chain once into a private GS memory at
    // base 0 and decode level 0 there (palette at the raster's palOffset): no residency in the emulated
    // VRAM, no per-frame uploads. TEX0 in the raster extension holds the last cache placement, so only its
    // format fields are used. PS2X_NRW_RASTERTEX=0 decodes from VRAM again, =verify compares both.
    struct RasterTex
    {
        ComPtr<ID3D11Texture2D> tex;
        ComPtr<ID3D11ShaderResourceView> srv;
        uint64_t key = 0;
        uint32_t w = 0, h = 0;          // the game texture's size (texel space of the draw)
        uint32_t texW = 0, texH = 0;    // the D3D texture's size (larger for a replacement)
        uint32_t levels = 0;            // mip levels of the D3D texture
        uint64_t lastUse = 0;
        bool verified = false;
    };
    std::unordered_map<uint32_t, RasterTex> rasterTex;
    GSCpuBackend rasterMem;
    std::vector<uint8_t> rasterVram;
    struct RasterXfer
    {
        GSTransferCommand cmd;
        uint32_t data = 0, bytes = 0;
    };
    std::vector<RasterXfer> rasterXfers;
    std::vector<uint32_t> rasterPx, rasterRaw;
    uint64_t statRasterDecodes = 0, statRasterFallbacks = 0;

    static int rasterTexMode()
    {
        static const int s_mode = []()
        {
            const char *v = std::getenv("PS2X_NRW_RASTERTEX");
            if (v && *v == '0')
                return 0;
            if (v && std::strcmp(v, "verify") == 0)
                return 2;
            return 1;
        }();
        return s_mode;
    }

    // Walk a raster's upload chain into rasterXfers; false when it has none or an unexpected layout.
    bool rasterChain(const uint8_t *ee, uint32_t raster)
    {
        constexpr uint32_t kRam = 0x2000000u;
        auto inRam = [&](uint32_t p, uint64_t bytes) { p &= 0x1FFFFFFFu; return p != 0u && p < kRam && p + bytes <= kRam; };
        auto rd64 = [&](uint32_t a) { uint64_t v; std::memcpy(&v, ee + (a & 0x1FFFFF8u), 8); return v; };
        rasterXfers.clear();
        uint32_t orig;
        std::memcpy(&orig, ee + ((raster + 36u) & 0x1FFFFFCu), 4);
        if (!inRam(orig, 32u) || (orig & 15u))
            return false;
        uint32_t a = orig + 16u, firstRef = 0;
        GSTransferCommand cur{};
        cur.direction = 0;
        for (int n = 0; n < 64; ++n)
        {
            if (!inRam(a, 16u) || (firstRef && a == firstRef))
                break;
            const uint64_t lo = rd64(a), hi = rd64(a + 8u);
            const uint32_t qwc = static_cast<uint32_t>(lo & 0xFFFFu), id = static_cast<uint32_t>((lo >> 28) & 7u);
            const uint32_t addr = static_cast<uint32_t>((lo >> 32) & 0x7FFFFFF0u);
            const uint32_t vif1 = static_cast<uint32_t>(hi >> 32);
            if ((id != 1u && id != 3u) || ((vif1 >> 24) & 0x7Fu) != 0x50u)
                break; // NEXT / END / anything else ends the raster's chain
            const uint32_t data = id == 1u ? a + 16u : addr;
            if (id == 3u && !firstRef)
                firstRef = addr;
            if (!inRam(data, qwc * 16ull))
                return false;
            uint32_t o = data;
            const uint32_t end = data + qwc * 16u;
            while (o + 16u <= end)
            {
                const uint64_t gt = rd64(o), regs = rd64(o + 8u);
                const uint32_t nloop = static_cast<uint32_t>(gt & 0x7FFFu), flg = static_cast<uint32_t>((gt >> 58) & 3u);
                const uint32_t nreg = static_cast<uint32_t>((gt >> 60) & 0xFu);
                o += 16u;
                if (flg == 0u)
                {
                    if (nreg != 1u || (regs & 0xFu) != 0xEu || o + nloop * 16u > end)
                        return false; // RenderWare writes these registers as A+D only
                    for (uint32_t i = 0; i < nloop; ++i, o += 16u)
                    {
                        const uint64_t v = rd64(o);
                        switch (rd64(o + 8u) & 0xFFu)
                        {
                        case 0x50:
                            cur.bitbltbuf.sbp = static_cast<uint32_t>(v & 0x3FFFu);
                            cur.bitbltbuf.sbw = static_cast<uint8_t>((v >> 16) & 0x3Fu);
                            cur.bitbltbuf.spsm = static_cast<uint8_t>((v >> 24) & 0x3Fu);
                            cur.bitbltbuf.dbp = static_cast<uint32_t>((v >> 32) & 0x3FFFu);
                            cur.bitbltbuf.dbw = static_cast<uint8_t>((v >> 48) & 0x3Fu);
                            cur.bitbltbuf.dpsm = static_cast<uint8_t>((v >> 56) & 0x3Fu);
                            break;
                        case 0x51:
                            cur.trxpos.ssax = static_cast<uint16_t>(v & 0x7FFu);
                            cur.trxpos.ssay = static_cast<uint16_t>((v >> 16) & 0x7FFu);
                            cur.trxpos.dsax = static_cast<uint16_t>((v >> 32) & 0x7FFu);
                            cur.trxpos.dsay = static_cast<uint16_t>((v >> 48) & 0x7FFu);
                            cur.trxpos.dir = static_cast<uint8_t>((v >> 59) & 3u);
                            break;
                        case 0x52:
                            cur.trxreg.rrw = static_cast<uint16_t>(v & 0xFFFu);
                            cur.trxreg.rrh = static_cast<uint16_t>((v >> 32) & 0xFFFu);
                            break;
                        default: break; // TRXDIR (always host -> local here), TEXFLUSH
                        }
                    }
                }
                else if (flg == 2u)
                {
                    if (o + nloop * 16u > end)
                        return false;
                    rasterXfers.push_back({cur, o, nloop * 16u});
                    o += nloop * 16u;
                }
                else
                    return false;
            }
            a = id == 1u ? a + 16u + qwc * 16u : a + 16u;
        }
        return !rasterXfers.empty();
    }

    // Native texture for an RwTexture: decoded level 0 of its raster, or nullptr (caller decodes from VRAM).
    ID3D11ShaderResourceView *rasterTexture(uint32_t rwTexture, const GSDrawState &st, uint32_t &outW, uint32_t &outH)
    {
        const uint8_t *ee = nrw::rdram();
        if (!ee || !rwTexture)
            return nullptr;
        auto rd32 = [&](uint32_t a) { uint32_t v; std::memcpy(&v, ee + (a & 0x1FFFFFCu), 4); return v; };
        const uint32_t raster = rd32(rwTexture);
        if (raster < 0x100000u || raster >= 0x2000000u || (raster & 3u))
            return nullptr;
        const uint8_t cType = ee[(raster + 32u) & 0x1FFFFFFu];
        const uint32_t ext = raster + 52u;
        const uint32_t lsb = rd32(ext + 8u), msb = rd32(ext + 12u), palOffset = rd32(ext + 16u);
        if ((cType & 7u) != 4u) // rwRASTERTYPETEXTURE; camera textures live in render targets
        {
            ++statRasterFallbacks;
            return nullptr;
        }
        if (!rasterChain(ee, raster))
        {
            ++statRasterFallbacks;
            return nullptr;
        }
        GSTex0Reg t{};
        t.tbp0 = 0;
        t.tbw = static_cast<uint8_t>((lsb >> 14) & 0x3Fu);
        t.psm = static_cast<uint8_t>((lsb >> 20) & 0x3Fu);
        t.tw = static_cast<uint8_t>((lsb >> 26) & 0xFu);
        t.th = static_cast<uint8_t>(((lsb >> 30) & 3u) | ((msb & 3u) << 2));
        t.tcc = static_cast<uint8_t>((msb >> 2) & 1u);
        t.tfx = static_cast<uint8_t>((msb >> 3) & 3u);
        t.cbp = palOffset;
        t.cpsm = static_cast<uint8_t>((msb >> 19) & 0xFu);
        t.csm = static_cast<uint8_t>((msb >> 23) & 1u);
        t.csa = static_cast<uint8_t>((msb >> 24) & 0x1Fu);
        if (t.tw > 10u || t.th > 10u || (isIndexed(t.psm) && t.csm != 0u))
        {
            ++statRasterFallbacks;
            return nullptr; // CSM2 palettes need TEXCLUT state RenderWare never sets
        }
        const uint32_t tw = 1u << t.tw, th = 1u << t.th;
        // Cache key: raster header + chain layout + a sampled hash of the image data (video textures
        // rewrite their pixels in place) + TEXA (16-bit palette alpha expansion). TEX0's TBP0/CBP fields
        // change whenever RenderWare's cache relocates the raster, so they are masked out.
        const uint32_t lsbFmt = lsb & ~0x3FFFu, msbFmt = msb & ~(0x3FFFu << 5);
        uint64_t key = fnv1a(&lsbFmt, 4);
        {
            const uint32_t k[] = {msbFmt, palOffset, tw, th, st.texa.ta0, st.texa.ta1, st.texa.aem ? 1u : 0u};
            key = fnv1a(k, sizeof(k), key);
        }
        for (const RasterXfer &x : rasterXfers)
        {
            const uint32_t k[] = {x.data, x.bytes, x.cmd.bitbltbuf.dbp, x.cmd.bitbltbuf.dbw, x.cmd.bitbltbuf.dpsm,
                                  x.cmd.trxpos.dsax, x.cmd.trxpos.dsay, x.cmd.trxreg.rrw, x.cmd.trxreg.rrh};
            key = fnv1a(k, sizeof(k), key);
            uint64_t c = key;
            const uint32_t step = std::max<uint32_t>(64u, (x.bytes / 8u) & ~63u);
            for (uint32_t off = 0; off + 64u <= x.bytes; off += step)
            {
                const uint64_t *w = reinterpret_cast<const uint64_t *>(ee + ((x.data + off) & 0x1FFFFFFu));
                for (int i = 0; i < 8; ++i)
                    c = _mm_crc32_u64(c, w[i]);
            }
            key ^= c * 0x9E3779B97F4A7C15ull;
        }
        if (tw == 512u && th == 512u)
            key ^= 0x4D6F644D656E75ull * static_cast<uint64_t>(2 + ps2x_modmenu_button_state()); // the M plank's variant
        else if (tw == 512u && th == 256u)
            key ^= 0x4C6164646572ull * static_cast<uint64_t>(2 + ps2x_ladder_tile_state()) ^ // the ladder arena's tile
                   0x4B6579436170ull * static_cast<uint64_t>(1 + ps2gs::keycaps::state());   // key cap prompts
        RasterTex &rt = rasterTex[raster];
        const bool verify = rasterTexMode() == 2;
        if (rt.srv && rt.key == key && !(verify && !rt.verified))
        {
            rt.lastUse = frameCounter;
            outW = rt.w;
            outH = rt.h;
            boundTexHasMips = rt.levels > 1u;
            return rt.srv.Get();
        }
        // Replay the chain into the private GS memory and decode level 0 like decodedTexture does.
        if (rasterVram.empty())
        {
            rasterVram.assign(4u * 1024u * 1024u, 0u);
            rasterMem.Initialize(rasterVram.data(), static_cast<uint32_t>(rasterVram.size()));
        }
        for (const RasterXfer &x : rasterXfers)
        {
            rasterMem.BeginTransfer(x.cmd);
            rasterMem.UploadImage(ee + (x.data & 0x1FFFFFFu), x.bytes);
        }
        rasterRaw.resize(static_cast<size_t>(tw) * th);
        rasterMem.ReadVramRect(t.psm, 0u, std::max<uint32_t>(t.tbw, 1u), 0u, 0u, tw, th, rasterRaw.data());
        uint16_t pal[512] = {};
        if (isIndexed(t.psm))
        {
            const bool c16 = t.cpsm == GS_PSM_CT16 || t.cpsm == GS_PSM_CT16S;
            const uint32_t count = isIndexed4(t.psm) ? 16u : 256u;
            const uint32_t dstBase = (static_cast<uint32_t>(t.csa) & (c16 ? 0x1Fu : 0x0Fu)) << 4u;
            const bool csm1Suffix = !c16 && !isIndexed4(t.psm);
            for (uint32_t e = 0; e < count; ++e)
            {
                const uint32_t si = swizzleClutIndexCSM1(e);
                const uint32_t raw = rasterMem.ReadVram(t.cpsm, t.cbp, 1u, si & 0x0Fu, si >> 4u);
                const uint32_t d = (csm1Suffix ? e : dstBase + e) & (c16 ? 0x1FFu : 0xFFu);
                if (c16)
                    pal[d] = static_cast<uint16_t>(raw);
                else
                {
                    pal[d] = static_cast<uint16_t>(raw & 0xFFFFu);
                    pal[d + 256u] = static_cast<uint16_t>(raw >> 16u);
                }
            }
        }
        rasterPx.resize(static_cast<size_t>(tw) * th);
        for (size_t i = 0; i < rasterPx.size(); ++i)
        {
            const uint32_t v = rasterRaw[i];
            uint32_t c;
            if (isIndexed(t.psm))
            {
                const bool c16 = t.cpsm == GS_PSM_CT16 || t.cpsm == GS_PSM_CT16S;
                const uint32_t base = (static_cast<uint32_t>(t.csa) & (c16 ? 0x1Fu : 0x0Fu)) << 4u;
                const uint32_t si = isIndexed4(t.psm) ? (v & 0x0Fu) : v;
                uint32_t ci = (base + si) & (c16 ? 0x1FFu : 0xFFu);
                if (!c16 && isIndexed8(t.psm))
                    ci = std::min<uint32_t>((si & 0xF0u) + base, 240u) + (si & 0x0Fu);
                if (c16)
                    c = expand16(pal[ci], st.texa, true);
                else
                {
                    const uint32_t raw = static_cast<uint32_t>(pal[ci]) | (static_cast<uint32_t>(pal[ci + 256u]) << 16u);
                    c = t.cpsm == GS_PSM_CT24 ? expand24(raw, st.texa) : raw;
                }
            }
            else if (is16(t.psm))
                c = expand16(v, st.texa, true);
            else if (is24(t.psm))
                c = expand24(v, st.texa);
            else
                c = v;
            rasterPx[i] = c;
        }
        ++statRasterDecodes;
        if (verify && !rt.verified)
        {
            // Compare with the VRAM copy RenderWare's texture cache uploaded for this draw (bridge state).
            rt.verified = true;
            const GSTex0Reg &vt = st.context.tex0;
            static int s_reports = 0;
            if (vt.psm == t.psm && st.textureWidth == tw && st.textureHeight == th)
            {
                std::vector<uint32_t> vraw(static_cast<size_t>(tw) * th);
                mem.ReadVramRect(vt.psm, vt.tbp0, std::max<uint32_t>(vt.tbw, 1u), 0u, 0u, tw, th, vraw.data());
                uint32_t bad = 0, firstBad = 0xFFFFFFFFu;
                for (size_t i = 0; i < vraw.size(); ++i)
                {
                    uint32_t c = vraw[i];
                    if (isIndexed(vt.psm))
                        c = clutColor(vt, st.texa, c);
                    else if (is16(vt.psm))
                        c = expand16(c, st.texa, true);
                    else if (is24(vt.psm))
                        c = expand24(c, st.texa);
                    if (c != rasterPx[i])
                    {
                        if (!bad)
                            firstBad = static_cast<uint32_t>(i);
                        ++bad;
                    }
                }
                char name[33] = {};
                std::memcpy(name, ee + ((rwTexture + 16u) & 0x1FFFFFFu), 32);
                if (s_reports < 300 && (bad || s_reports < 40))
                {
                    ++s_reports;
                    std::printf("[nrw-tex] %-20s raster=%08x %ux%u psm=%u cpsm=%u xfers=%zu mismatch=%u/%u",
                                name, raster, tw, th, t.psm, t.cpsm, rasterXfers.size(), bad, tw * th);
                    if (bad)
                        std::printf(" first@%u,%u vram=%08x raster=%08x", firstBad % tw, firstBad / tw,
                                    isIndexed(vt.psm) ? clutColor(vt, st.texa, vraw[firstBad]) : vraw[firstBad], rasterPx[firstBad]);
                    std::printf("\n");
                    std::fflush(stdout);
                }
            }
            else if (s_reports < 300)
            {
                ++s_reports;
                std::printf("[nrw-tex] raster=%08x format differs from bridge state: raster psm=%u %ux%u, draw psm=%u %ux%u\n", raster,
                            t.psm, tw, th, vt.psm, st.textureWidth, st.textureHeight);
            }
        }
        // Texture pack (Textures/<content id>.png) and dump; the id is taken before the port's own patches.
        const bool ps2Alpha = ps2gs::alphaReference(rasterPx) == 0x40u;
        const uint64_t contentId = ps2gs::textureContentId(rasterPx.data(), tw, th);
        ps2gs::pack::dump(contentId, rasterPx.data(), tw, th, ps2Alpha);
        const ps2gs::pack::Image *replacement = ps2gs::pack::find(contentId, ps2Alpha);
        if (!replacement)
            applyTexturePatches(rasterPx, tw, th);
        const uint32_t *texPx = replacement ? replacement->px.data() : rasterPx.data();
        const uint32_t texW = replacement ? replacement->w : tw, texH = replacement ? replacement->h : th;
        // Mipmaps (TextureFiltering >= 1): built here once per decode, cut-out alpha coverage preserved.
        const std::vector<ps2gs::MipLevel> mips =
            textureFiltering > 0u ? ps2gs::buildMipChain(texPx, texW, texH) : std::vector<ps2gs::MipLevel>{};
        const uint32_t levels = 1u + static_cast<uint32_t>(mips.size());
        if (!rt.tex || rt.texW != texW || rt.texH != texH || rt.levels != levels)
        {
            rt.tex.Reset();
            rt.srv.Reset();
            if (!createTexture(texW, texH, D3D11_BIND_SHADER_RESOURCE, rt.tex, DXGI_FORMAT_R8G8B8A8_UNORM, levels))
                return nullptr;
            dev->CreateShaderResourceView(rt.tex.Get(), nullptr, &rt.srv);
            rt.texW = texW;
            rt.texH = texH;
            rt.levels = levels;
        }
        {
            // PS2X_RASTER_DUMP=<dir>: every native raster texture once per (raster, contents), RGBA (PS2 alpha).
            static const char *s_rasterDump = std::getenv("PS2X_RASTER_DUMP");
            static std::vector<uint64_t> s_dumped;
            if (s_rasterDump && s_dumped.size() < 4000u &&
                std::find(s_dumped.begin(), s_dumped.end(), key ^ raster) == s_dumped.end())
            {
                s_dumped.push_back(key ^ raster);
                char path[600];
                std::snprintf(path, sizeof(path), "%s/raster_%08x_%016llx_psm%u_%ux%u.rgba", s_rasterDump, raster,
                              static_cast<unsigned long long>(key), t.psm, tw, th);
                if (FILE *f = std::fopen(path, "wb"))
                {
                    std::fwrite(rasterPx.data(), 4, rasterPx.size(), f);
                    std::fclose(f);
                }
            }
        }
        ctx->UpdateSubresource(rt.tex.Get(), 0, nullptr, texPx, texW * 4u, 0);
        for (size_t level = 0; level < mips.size(); ++level)
            ctx->UpdateSubresource(rt.tex.Get(), static_cast<UINT>(level + 1u), nullptr, mips[level].px.data(),
                                   mips[level].w * 4u, 0);
        boundTexHasMips = levels > 1u;
        rt.key = key;
        rt.w = tw;
        rt.h = th;
        rt.lastUse = frameCounter;
        outW = tw;
        outH = th;
        return rt.srv.Get();
    }

    uint64_t texturePageStamp(uint32_t first, uint32_t last) const
    {
        uint64_t s = 0;
        for (uint32_t p = first; p <= last; ++p)
            s = s * 1315423911ull + pageVersion[p];
        return s;
    }

    ID3D11ShaderResourceView *decodedTexture(const GSDrawState &st, uint32_t &outW, uint32_t &outH)
    {
        const GSTex0Reg &t = st.context.tex0;
        const uint32_t tw = st.textureWidth, th = st.textureHeight;
        uint32_t first, last;
        pageSpan(t.tbp0, t.tbw, t.psm, 0, th, first, last);
        syncReason = "texture";
        if (syncLogEnabled)
            if (syncLogEnabled) std::snprintf(syncDetail, sizeof(syncDetail), "tbp=%u tbw=%u psm=%u %ux%u pages=%u-%u", t.tbp0, t.tbw, t.psm, tw, th,
                          first, last);
        syncOverlapping(first, last);
        syncDetail[0] = 0;

        uint64_t key = fnv1a(&t.tbp0, sizeof(t.tbp0));
        const uint32_t k2[] = {t.tbw, t.psm, tw, th};
        key = fnv1a(k2, sizeof(k2), key);
        if (tw == 512u && th == 512u)
            key ^= 0x4D6F644D656E75ull * static_cast<uint64_t>(2 + ps2x_modmenu_button_state()); // the M plank's variant
        else if (tw == 512u && th == 256u)
            key ^= 0x4C6164646572ull * static_cast<uint64_t>(2 + ps2x_ladder_tile_state()) ^ // the ladder arena's tile
                   0x4B6579436170ull * static_cast<uint64_t>(1 + ps2gs::keycaps::state());   // key cap prompts
        if (isIndexed(t.psm))
        {
            const uint32_t k3[] = {t.cpsm, t.csa, t.csm};
            key = fnv1a(k3, sizeof(k3), key);
            const bool c16 = t.cpsm == GS_PSM_CT16 || t.cpsm == GS_PSM_CT16S;
            key = fnv1a(clut.data(), c16 ? 512u * 2u : 512u * 2u, key);
        }
        if (is16(t.psm) || is24(t.psm) || (isIndexed(t.psm) && t.cpsm != GS_PSM_CT32))
        {
            const uint32_t k4[] = {st.texa.ta0, st.texa.ta1, st.texa.aem ? 1u : 0u};
            key = fnv1a(k4, sizeof(k4), key);
        }
        // A texture wider than its buffer width spills into the next page row (GS page index is
        // (y/ph)*bufferPages + x/pw), past the span computed from the rows alone.
        {
            uint32_t pw, ph;
            pageSize(t.psm, pw, ph);
            const uint32_t bwp = std::max<uint32_t>(1u, (std::max<uint32_t>(t.tbw, 1u) * 64u + pw - 1u) / pw);
            const uint32_t widest = t.tbp0 / 32u + ((th - 1u) / ph) * bwp + (tw - 1u) / pw + ((t.tbp0 & 31u) ? 1u : 0u);
            last = std::max(last, std::min<uint32_t>(widest, 511u));
        }
        static const bool s_noCache = std::getenv("PS2X_TEX_NOCACHE") != nullptr; // debug: decode every lookup
        const uint64_t stamp = texturePageStamp(first, last);
        auto it = texCache.find(key);
        if (!s_noCache && it != texCache.end() && it->second.pageStamp == stamp)
        {
            it->second.lastUse = frameCounter;
            outW = it->second.w;
            outH = it->second.h;
            return it->second.srv.Get();
        }

        // RenderWare re-streams the same texture bytes into a shared VRAM area every frame, which
        // bumps the page versions. Reuse an earlier decode of identical contents, in two levels:
        // 1) a cheap linear hash of the whole pages (the steady state: same bytes re-streamed);
        // 2) a hash of the texture's own texels. Menu textures share pages, so a neighbour's upload
        //    changes the page hash although this texture is unchanged; without level 2 every texture
        //    in the page was re-decoded (thousands per menu transition).
        const uint32_t tbw = std::max<uint32_t>(t.tbw, 1u);
        std::vector<uint32_t> &raw = rawScratch;
        bool rawRead = false;
        uint64_t contentKey = key;
        uint64_t texelKey = 0;
        if (vram)
        {
            // Hardware CRC32 over four independent lanes (pages are 8 KB, so words is a multiple of 4):
            // this runs on every page-stamp miss, i.e. for most textures every frame.
            const uint64_t *w = reinterpret_cast<const uint64_t *>(vram + static_cast<size_t>(first) * 8192u);
            const size_t words = static_cast<size_t>(last - first + 1u) * 8192u / 8u;
            uint64_t c0 = contentKey, c1 = contentKey >> 16, c2 = contentKey >> 32, c3 = ~contentKey;
            for (size_t i = 0; i < words; i += 4)
            {
                c0 = _mm_crc32_u64(c0, w[i]);
                c1 = _mm_crc32_u64(c1, w[i + 1]);
                c2 = _mm_crc32_u64(c2, w[i + 2]);
                c3 = _mm_crc32_u64(c3, w[i + 3]);
            }
            contentKey = ((c0 << 32) | c1) ^ (((c2 << 32) | c3) * 0x9E3779B97F4A7C15ull) ^ key;
            auto cit = contentCache.find(contentKey);
            if (cit == contentCache.end())
            {
                raw.resize(static_cast<size_t>(tw) * th);
                mem.ReadVramRect(t.psm, t.tbp0, tbw, 0u, 0u, tw, th, raw.data());
                rawRead = true;
                uint64_t th2 = key ^ 0xC2B2AE3D27D4EB4Full;
                for (const uint32_t v : raw)
                {
                    th2 = (th2 ^ v) * 0x100000001B3ull;
                    th2 ^= th2 >> 29;
                }
                texelKey = th2;
                cit = contentCache.find(texelKey);
                if (cit != contentCache.end())
                {
                    contentCache[contentKey] = cit->second; // later page-hash lookups hit level 1
                    cit = contentCache.find(contentKey);
                }
            }
            if (!s_noCache && cit != contentCache.end())
            {
                cit->second.lastUse = frameCounter;
                CachedTexture shared = cit->second;
                shared.pageStamp = stamp;
                texCache[key] = shared;
                outW = shared.w;
                outH = shared.h;
                ++statTexContentHits;
                return shared.srv.Get();
            }
        }

        if (!rawRead)
        {
            raw.resize(static_cast<size_t>(tw) * th);
            mem.ReadVramRect(t.psm, t.tbp0, tbw, 0u, 0u, tw, th, raw.data());
        }
        std::vector<uint32_t> px(static_cast<size_t>(tw) * th);
        for (uint32_t y = 0; y < th; ++y)
            for (uint32_t x = 0; x < tw; ++x)
            {
                const uint32_t v = raw[static_cast<size_t>(y) * tw + x];
                uint32_t c;
                if (isIndexed(t.psm))
                    c = clutColor(t, st.texa, v);
                else if (is16(t.psm))
                    c = expand16(v, st.texa, true);
                else if (is24(t.psm))
                    c = expand24(v, st.texa);
                else
                    c = v;
                px[static_cast<size_t>(y) * tw + x] = c;
            }
        // Always a fresh texture: entries may be shared with contentCache.
        CachedTexture ct;
        if (!createTexture(tw, th, D3D11_BIND_SHADER_RESOURCE, ct.tex))
            return nullptr;
        static const char *s_texDumpDir = std::getenv("PS2X_TEX_DUMP");
        if (const char *dumpDir = s_texDumpDir)
        {
            static int s_texDumps = 0;
            static const long s_skipTbp = std::getenv("PS2X_TEX_DUMP_SKIP") ? std::atol(std::getenv("PS2X_TEX_DUMP_SKIP")) : -1;
            static const uint64_t s_dumpFrame = std::getenv("PS2X_TEX_DUMP_FRAME") ? std::strtoull(std::getenv("PS2X_TEX_DUMP_FRAME"), nullptr, 10) : 0;
            static const long s_onlyTbp = std::getenv("PS2X_TEX_DUMP_TBP") ? std::atol(std::getenv("PS2X_TEX_DUMP_TBP")) : -1;
            static const double s_dumpSec = std::getenv("PS2X_TEX_DUMP_SEC") ? std::atof(std::getenv("PS2X_TEX_DUMP_SEC")) : 0.0;
            static const auto s_dumpBoot = std::chrono::steady_clock::now();
            const bool dumpTimeOk = std::chrono::duration<double>(std::chrono::steady_clock::now() - s_dumpBoot).count() >= s_dumpSec;
            if (s_texDumps < 1500 && static_cast<long>(t.tbp0) != s_skipTbp && frameCounter >= s_dumpFrame && dumpTimeOk &&
                tw * th >= 1024u && (s_onlyTbp < 0 || static_cast<long>(t.tbp0) == s_onlyTbp))
            {
                char path[512];
                std::snprintf(path, sizeof(path), "%s/tex_%04d_tbp%u_psm%u_cpsm%u_%ux%u.rgba", dumpDir, s_texDumps++,
                              t.tbp0, t.psm, t.cpsm, tw, th);
                if (FILE *f = std::fopen(path, "wb"))
                {
                    std::fwrite(px.data(), 4, px.size(), f);
                    std::fclose(f);
                }
            }
        }
        applyTexturePatches(px, tw, th);
        ctx->UpdateSubresource(ct.tex.Get(), 0, nullptr, px.data(), tw * 4u, 0);
        if (!ct.srv)
            dev->CreateShaderResourceView(ct.tex.Get(), nullptr, &ct.srv);
        ct.w = tw;
        ct.h = th;
        ct.pageStamp = stamp;
        ct.lastUse = frameCounter;
        texCache[key] = ct;
        if (vram)
        {
            // Evict idle entries at most once a second: during a menu transition every entry is recent,
            // and a full scan on each insert made texture streaming quadratic.
            if (contentCache.size() > 6000u && frameCounter >= contentEvictFrame + 60u)
            {
                contentEvictFrame = frameCounter;
                for (auto ci = contentCache.begin(); ci != contentCache.end();)
                    ci = (ci->second.lastUse + 300u < frameCounter) ? contentCache.erase(ci) : std::next(ci);
            }
            contentCache[contentKey] = ct;
            if (rawRead)
                contentCache[texelKey] = ct;
        }
        ++statTexDecodes;
        if (statsEnabled)
            ++decodeHist[(static_cast<uint64_t>(t.tbp0) << 40) | (static_cast<uint64_t>(t.psm) << 32) | (tw << 16) | th];
        outW = tw;
        outH = th;
        return texCache[key].srv.Get();
    }

    // ---------------------------------------------------------------- state objects
    ID3D11BlendState *blendState(const GSDrawState &st, bool afailRgbOnly, bool colorOff, float blendFactor[4])
    {
        const auto &c = st.context;
        uint32_t mask = D3D11_COLOR_WRITE_ENABLE_ALL;
        const uint32_t fbmsk = c.frame.fbmsk;
        if ((fbmsk & 0x000000FFu) == 0x000000FFu) mask &= ~D3D11_COLOR_WRITE_ENABLE_RED;
        if ((fbmsk & 0x0000FF00u) == 0x0000FF00u) mask &= ~D3D11_COLOR_WRITE_ENABLE_GREEN;
        if ((fbmsk & 0x00FF0000u) == 0x00FF0000u) mask &= ~D3D11_COLOR_WRITE_ENABLE_BLUE;
        if ((fbmsk & 0xFF000000u) == 0xFF000000u || is24(c.frame.psm) || afailRgbOnly)
            mask &= ~D3D11_COLOR_WRITE_ENABLE_ALPHA;
        if (colorOff)
            mask = 0;

        const bool abe = st.prim.abe;
        const uint32_t a = static_cast<uint32_t>(c.alpha & 3u), b = static_cast<uint32_t>((c.alpha >> 2) & 3u);
        const uint32_t cs = static_cast<uint32_t>((c.alpha >> 4) & 3u), d = static_cast<uint32_t>((c.alpha >> 6) & 3u);
        const uint32_t fix = static_cast<uint32_t>((c.alpha >> 32) & 0xFFu);
        const float f = std::min(1.0f, static_cast<float>(fix) / 128.0f);
        blendFactor[0] = blendFactor[1] = blendFactor[2] = blendFactor[3] = f;

        const uint64_t key = (abe ? 1ull : 0ull) | (static_cast<uint64_t>(a) << 1) | (static_cast<uint64_t>(b) << 3) |
                             (static_cast<uint64_t>(cs) << 5) | (static_cast<uint64_t>(d) << 7) |
                             (static_cast<uint64_t>(mask) << 9);
        auto it = blendStates.find(key);
        if (it != blendStates.end())
            return it->second.Get();

        D3D11_BLEND_DESC bd{};
        auto &rt = bd.RenderTarget[0];
        rt.RenderTargetWriteMask = static_cast<UINT8>(mask);
        if (abe)
        {
            // Result = (A - B) * C + D with A,B,D in {Cs, Cd, 0}; express as k*src (+|-) m*dst.
            auto coef = [&](uint32_t which, int &k1, int &k0)
            {
                k1 = (a == which ? 1 : 0) - (b == which ? 1 : 0);
                k0 = (d == which ? 1 : 0);
            };
            int s1, s0, d1, d0;
            coef(0, s1, s0);
            coef(1, d1, d0);
            const D3D11_BLEND cf = cs == 0 ? D3D11_BLEND_SRC1_ALPHA : cs == 1 ? D3D11_BLEND_DEST_ALPHA : D3D11_BLEND_BLEND_FACTOR;
            const D3D11_BLEND icf = cs == 0 ? D3D11_BLEND_INV_SRC1_ALPHA : cs == 1 ? D3D11_BLEND_INV_DEST_ALPHA : D3D11_BLEND_INV_BLEND_FACTOR;
            auto factor = [&](int k1, int k0, bool &negative) -> D3D11_BLEND
            {
                negative = false;
                if (k1 == 0) return k0 ? D3D11_BLEND_ONE : D3D11_BLEND_ZERO;
                if (k1 == 1) return k0 ? D3D11_BLEND_ONE : cf; // 1 + C approximated as ONE
                if (k0 == 1) return icf;                         // 1 - C
                negative = true;                                 // -C
                return cf;
            };
            bool sneg, dneg;
            rt.SrcBlend = factor(s1, s0, sneg);
            rt.DestBlend = factor(d1, d0, dneg);
            rt.BlendOp = D3D11_BLEND_OP_ADD;
            if (sneg && !dneg)
                rt.BlendOp = D3D11_BLEND_OP_REV_SUBTRACT;
            else if (dneg && !sneg)
                rt.BlendOp = D3D11_BLEND_OP_SUBTRACT;
            rt.BlendEnable = TRUE;
            rt.SrcBlendAlpha = D3D11_BLEND_ONE;
            rt.DestBlendAlpha = D3D11_BLEND_ZERO;
            rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
        }
        ComPtr<ID3D11BlendState> bs;
        dev->CreateBlendState(&bd, &bs);
        blendStates[key] = bs;
        return bs.Get();
    }

    ID3D11DepthStencilState *depthState(bool enable, uint32_t func, bool write)
    {
        const uint32_t key = (enable ? 1u : 0u) | (func << 1) | (write ? 8u : 0u);
        auto it = depthStates.find(key);
        if (it != depthStates.end())
            return it->second.Get();
        D3D11_DEPTH_STENCIL_DESC dd{};
        dd.DepthEnable = enable ? TRUE : FALSE;
        dd.DepthWriteMask = write ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
        static const D3D11_COMPARISON_FUNC funcs[4] = {D3D11_COMPARISON_NEVER, D3D11_COMPARISON_ALWAYS,
                                                       D3D11_COMPARISON_GREATER_EQUAL, D3D11_COMPARISON_GREATER};
        dd.DepthFunc = funcs[func & 3u];
        ComPtr<ID3D11DepthStencilState> ds;
        dev->CreateDepthStencilState(&dd, &ds);
        depthStates[key] = ds;
        return ds.Get();
    }

    // ---------------------------------------------------------------- batching
    DrawKey makeKey(const GSDrawState &st) const
    {
        DrawKey k{};
        const auto &c = st.context;
        k.fbp = c.frame.fbp;
        k.fbw = c.frame.fbw;
        k.fpsm = c.frame.psm;
        k.fbmsk = c.frame.fbmsk;
        k.zbp = c.zbuf.zbp;
        k.zpsm = c.zbuf.psm;
        k.zmsk = c.zbuf.zmask ? 1u : 0u;
        k.tme = st.prim.tme ? 1u : 0u;
        if (k.tme)
        {
            k.tbp0 = c.tex0.tbp0;
            k.tbw = c.tex0.tbw;
            k.tpsm = c.tex0.psm;
            k.tw = c.tex0.tw;
            k.th = c.tex0.th;
            k.tcc = c.tex0.tcc;
            k.tfx = c.tex0.tfx;
            k.cbp = c.tex0.cbp;
            k.cpsm = c.tex0.cpsm;
            k.csm = c.tex0.csm;
            k.csa = c.tex0.csa;
            k.clamp = c.clamp;
            k.tex1 = c.tex1;
            k.fst = st.prim.fst ? 1u : 0u;
            k.texa = st.texa.ta0 | (st.texa.ta1 << 8) | (st.texa.aem ? 0x10000u : 0u);
            k.clutVersion = isIndexed(c.tex0.psm) ? clutVersion : 0u;
        }
        k.abe = st.prim.abe ? 1u : 0u;
        if (k.abe)
            k.alpha = c.alpha;
        k.test = c.test;
        k.fba = c.fba;
        k.fge = st.prim.fge ? 1u : 0u;
        if (k.fge)
            k.fog = st.fogR | (st.fogG << 8) | (st.fogB << 16);
        k.line = (st.prim.type == GS_PRIM_LINE || st.prim.type == GS_PRIM_LINESTRIP) ? 1u : 0u;
        k.scx0 = c.scissor.x0;
        k.scx1 = c.scissor.x1;
        k.scy0 = c.scissor.y0;
        k.scy1 = c.scissor.y1;
        if (hudScale != 1.0f)
            std::memcpy(&k.hud, &hudScale, 4);
        return k;
    }

    static float zNorm(double z, uint8_t zpsm)
    {
        double maxz = 4294967296.0;
        if (zpsm == GS_PSM_Z24) maxz = 16777216.0;
        else if (zpsm == GS_PSM_Z16 || zpsm == GS_PSM_Z16S) maxz = 65536.0;
        return static_cast<float>(std::clamp(z / maxz, 0.0, 1.0));
    }

    void submit(const GSPrimitiveBatch &batch)
    {
        const GSDrawState &st = batch.state;
        if (st.prim.type == GS_PRIM_POINT)
            return;
        const DrawKey key = makeKey(st);
        if (hasPending && !(key == pendingKey))
            flushPending();
        if (!hasPending)
        {
            pendingKey = key;
            pendingState = st;
            hasPending = true;
        }

        const auto &c = st.context;
        const float ofx = static_cast<float>(c.xyoffset.ofx) / 16.0f;
        const float ofy = static_cast<float>(c.xyoffset.ofy) / 16.0f;
        const uint8_t zpsm = c.zbuf.psm;
        auto mk = [&](const GSVertex &v, const GSVertex &colorSrc) -> Vtx
        {
            Vtx o{};
            o.x = v.x - ofx;
            o.y = v.y - ofy;
            o.z = zNorm(v.z, zpsm);
            o.w = 1.0f;
            o.r = colorSrc.r;
            o.g = colorSrc.g;
            o.b = colorSrc.b;
            o.a = colorSrc.a;
            if (st.prim.fst)
            {
                o.s = static_cast<float>(v.u) / 16.0f;
                o.t = static_cast<float>(v.v) / 16.0f;
                o.q = 1.0f;
            }
            else
            {
                o.s = v.s;
                o.t = v.t;
                o.q = (v.q == 0.0f) ? 1.0f : v.q;
            }
            o.fog = st.prim.fge ? static_cast<float>(colorSrc.fog) : 255.0f;
            return o;
        };

        switch (st.prim.type)
        {
        case GS_PRIM_SPRITE:
        {
            const GSVertex &v0 = batch.vertices[0], &v1 = batch.vertices[1];
            Vtx a = mk(v0, v1), b = mk(v1, v1);
            a.z = b.z;
            if (!st.prim.fst)
            {
                // Sprites interpolate S/Q and T/Q per corner; resolve to affine texels.
                a.s /= a.q; a.t /= a.q; a.q = 1.0f;
                b.s /= b.q; b.t /= b.q; b.q = 1.0f;
            }
            Vtx tr = a, bl = a;
            tr.x = b.x; tr.s = b.s;
            bl.y = b.y; bl.t = b.t;
            pending.push_back(a);
            pending.push_back(tr);
            pending.push_back(bl);
            pending.push_back(tr);
            pending.push_back(b);
            pending.push_back(bl);
            break;
        }
        case GS_PRIM_TRIANGLE:
        case GS_PRIM_TRISTRIP:
        case GS_PRIM_TRIFAN:
        {
            const GSVertex &flat = batch.vertices[2];
            for (int i = 0; i < 3; ++i)
                pending.push_back(mk(batch.vertices[i], st.prim.iip ? batch.vertices[i] : flat));
            break;
        }
        case GS_PRIM_LINE:
        case GS_PRIM_LINESTRIP:
        {
            // Lines become thin quads (one native pixel wide).
            const GSVertex &flat = batch.vertices[1];
            Vtx a = mk(batch.vertices[0], st.prim.iip ? batch.vertices[0] : flat);
            Vtx b = mk(batch.vertices[1], flat);
            const float dx = b.x - a.x, dy = b.y - a.y;
            const float len = std::max(0.001f, std::sqrt(dx * dx + dy * dy));
            const float nx = -dy / len * 0.5f, ny = dx / len * 0.5f;
            Vtx a0 = a, a1 = a, b0 = b, b1 = b;
            a0.x += nx; a0.y += ny; a1.x -= nx; a1.y -= ny;
            b0.x += nx; b0.y += ny; b1.x -= nx; b1.y -= ny;
            pending.push_back(a0); pending.push_back(b0); pending.push_back(a1);
            pending.push_back(b0); pending.push_back(b1); pending.push_back(a1);
            break;
        }
        default:
            break;
        }
        if (pending.size() > 60000)
            flushPending();
    }

    // Vertex / index buffers for a RenderWare world sector mesh, built once from EE memory.
    // Upload n bytes into a dynamic buffer, growing it as needed.
    bool uploadDynamic(ComPtr<ID3D11Buffer> &buf, uint32_t &cap, UINT bind, const void *data, uint32_t bytes)
    {
        if (!buf || cap < bytes)
        {
            D3D11_BUFFER_DESC bd{};
            bd.ByteWidth = std::max<uint32_t>(bytes, 256u << 10);
            bd.Usage = D3D11_USAGE_DYNAMIC;
            bd.BindFlags = bind;
            bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            buf.Reset();
            if (FAILED(dev->CreateBuffer(&bd, nullptr, &buf)))
                return false;
            cap = bd.ByteWidth;
        }
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(ctx->Map(buf.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
            return false;
        std::memcpy(m.pData, data, bytes);
        ctx->Unmap(buf.Get(), 0);
        return true;
    }

    // RwIm3D job: RxObjSpace3DVertex {pos, RGBA, normal, u, v} and indices from the snapshot ring (unlit: no normals).
    bool prepareIm3D(const nrw::MeshJob &job)
    {
        const uint8_t *ring = nrw::ring();
        if (!ring || job.numVerts == 0u || job.numIndices < 3u)
            return false;
        im3dVtx.resize(job.numVerts);
        const uint8_t *src = ring + job.verts;
        for (uint32_t i = 0; i < job.numVerts; ++i, src += nrw::kIm3DVertexStride)
        {
            NativeVtx &o = im3dVtx[i];
            std::memcpy(o.pos, src, 12);
            std::memcpy(o.col, src + 12, 4);
            std::memcpy(o.uv, src + 28, 8);
            // RxObjSpace3DVertex normal (floats): packed like an atomic's normal for the lit native programs
            // (skinned objects; plain Im3D has no lights).
            float nf[3];
            std::memcpy(nf, src + 16, 12);
            for (int k = 0; k < 3; ++k)
            {
                const float v = nf[k] * 128.0f;
                o.nrm[k] = static_cast<int8_t>(v >= 127.0f ? 127 : (v <= -128.0f ? -128 : static_cast<int>(v)));
            }
            o.nrm[3] = 0;
        }
        if ((job.transType & 8u) != 0u && hudOn)
        {
            // Widescreen 2D layer, per triangle: sprite batches mix HUD pieces with full-width quads (fades).
            // Vertices of triangles narrower than the frame get nrm.w = 1 (the shader scales those).
            auto vu = [&](uint32_t a) { return job.vu[nrw::vuIndex(a)]; };
            const float c0 = vu(1008u)[0], c1 = vu(1009u)[0], c2 = vu(1010u)[0], c3 = vu(1011u)[0] - 0.5f;
            const float sx = vu(1015u)[0];
            im3dX.resize(job.numVerts);
            for (uint32_t i = 0; i < job.numVerts; ++i)
            {
                const float *p = im3dVtx[i].pos;
                im3dX[i] = sx * (c0 * p[0] + c1 * p[1] + c2 * p[2] + c3);
            }
            const uint16_t *ix = reinterpret_cast<const uint16_t *>(ring + job.ringIndices);
            const bool strip = (job.meshHeaderFlags & 1u) != 0u;
            const uint32_t tris = strip ? job.numIndices - 2u : job.numIndices / 3u;
            for (uint32_t t = 0; t < tris; ++t)
            {
                const uint32_t a = strip ? t : t * 3u;
                const uint16_t i0 = ix[a] % job.numVerts, i1 = ix[a + 1u] % job.numVerts, i2 = ix[a + 2u] % job.numVerts;
                const float x0 = std::min({im3dX[i0], im3dX[i1], im3dX[i2]}), x1 = std::max({im3dX[i0], im3dX[i1], im3dX[i2]});
                if (x1 - x0 < kHudFullWidth)
                    im3dVtx[i0].nrm[3] = im3dVtx[i1].nrm[3] = im3dVtx[i2].nrm[3] = 1;
            }
        }
        if (!uploadDynamic(im3dSector.vb, im3dVbCap, D3D11_BIND_VERTEX_BUFFER, im3dVtx.data(),
                           job.numVerts * static_cast<uint32_t>(sizeof(NativeVtx))) ||
            !uploadDynamic(im3dMesh.ib, im3dIbCap, D3D11_BIND_INDEX_BUFFER, ring + job.ringIndices, job.numIndices * 2u))
            return false;
        im3dMesh.numIndices = job.numIndices;
        im3dMesh.strip = (job.meshHeaderFlags & 1u) != 0u;
        nativeSector = &im3dSector;
        nativeMesh = &im3dMesh;
        return true;
    }

    bool prepareNative(const nrw::MeshJob &job)
    {
        if (job.kind == nrw::kIm3DMesh)
            return prepareIm3D(job);
        const uint8_t *ee = nrw::rdram();
        if (!ee)
            return false;
        constexpr uint32_t kRam = 0x2000000u;
        auto rd32 = [&](uint32_t a) { uint32_t v; std::memcpy(&v, ee + (a & 0x1FFFFFCu), 4); return v; };
        auto rd16 = [&](uint32_t a) { uint16_t v; std::memcpy(&v, ee + (a & 0x1FFFFFEu), 2); return v; };
        // Array [p, p + bytes) inside EE RAM. A job can outlive its sector (freed while an arena loads),
        // so nothing read from it is trusted.
        auto inRam = [&](uint32_t p, uint64_t bytes) { p &= 0x1FFFFFFFu; return p != 0u && p < kRam && p + bytes <= kRam; };
        auto sample = [&](uint64_t h, uint32_t p, uint32_t bytes)
        {
            for (uint32_t i = 0; i < bytes; i += 4u)
                h = (h ^ rd32(p + i)) * 0x100000001B3ull;
            return h;
        };
        const uint32_t sec = job.object; // sector or atomic: vertex buffers are cached per object
        const uint32_t verts = job.verts, normals = job.normals, uvs = job.uvs, prelit = job.prelit;
        const uint32_t numVerts = job.numVerts;
        const bool atomicNormals = job.kind == nrw::kAtomicMesh; // RwV3d floats, sectors pack RwInt8 x4
        (void)rd16;
        if (!numVerts || !inRam(verts, numVerts * 12ull) || (uvs && !inRam(uvs, numVerts * 8ull)) ||
            (prelit && !inRam(prelit, numVerts * 4ull)) || (normals && !inRam(normals, numVerts * (atomicNormals ? 12ull : 4ull))))
            return false;
        uint64_t key = 0xCBF29CE484222325ull;
        key = (key ^ uvs) * 0x100000001B3ull;
        key = (key ^ prelit) * 0x100000001B3ull;
        key = (key ^ normals) * 0x100000001B3ull;
        key = (key ^ job.reserved) * 0x100000001B3ull; // geometry edit generation (native node path)
        key = sample(key, verts, std::min<uint32_t>(numVerts * 12u, 192u));
        key = sample(key, verts + (numVerts - 1u) * 12u, 12u);
        NativeSector &ns = nativeSectors[sec];
        if (!ns.vb || ns.verts != verts || ns.numVerts != numVerts || ns.key != key)
        {
            std::vector<NativeVtx> vtx(numVerts);
            for (uint32_t i = 0; i < numVerts; ++i)
            {
                NativeVtx &o = vtx[i];
                std::memcpy(o.pos, ee + ((verts + i * 12u) & 0x1FFFFFFu), 12);
                if (uvs)
                    std::memcpy(o.uv, ee + ((uvs + i * 8u) & 0x1FFFFFFu), 8);
                else
                    o.uv[0] = o.uv[1] = 0.0f;
                if (prelit)
                    std::memcpy(o.col, ee + ((prelit + i * 4u) & 0x1FFFFFFu), 4);
                else
                {
                    // No pre-lit colours: sectors start white, atomics start black (lights add on top).
                    const uint8_t base = atomicNormals ? 0u : 255u;
                    o.col[0] = o.col[1] = o.col[2] = base;
                    o.col[3] = 255;
                }
                if (normals)
                    nrw::readNormal(ee, normals, i, atomicNormals, o.nrm);
                else
                    o.nrm[0] = o.nrm[1] = o.nrm[2] = o.nrm[3] = 0;
            }
            D3D11_BUFFER_DESC bd{};
            bd.ByteWidth = static_cast<UINT>(vtx.size() * sizeof(NativeVtx));
            bd.Usage = D3D11_USAGE_IMMUTABLE;
            bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
            D3D11_SUBRESOURCE_DATA sd{vtx.data(), 0, 0};
            ns.vb.Reset();
            if (FAILED(dev->CreateBuffer(&bd, &sd, &ns.vb)))
                return false;
            ns.verts = verts;
            ns.numVerts = numVerts;
            ns.key = key;
        }
        const uint32_t indices = rd32(job.mesh + 0x0), numIndices = rd32(job.mesh + 0x4);
        if (numIndices < 3u || numIndices > (1u << 20) || !inRam(indices, numIndices * 2ull))
            return false;
        const uint64_t ikey = sample(0xCBF29CE484222325ull, indices, std::min<uint32_t>(numIndices * 2u, 64u) & ~3u);
        NativeMesh &nm = nativeMeshes[job.mesh];
        const bool strip = (job.meshHeaderFlags & 1u) != 0u;
        if (!nm.ib || nm.indices != indices || nm.numIndices != numIndices || nm.strip != strip || nm.key != ikey)
        {
            std::vector<uint16_t> idx(numIndices);
            std::memcpy(idx.data(), ee + (indices & 0x1FFFFFFu), numIndices * 2u); // range checked above
            for (uint16_t &i : idx)
                if (i >= numVerts)
                    i = 0;
            D3D11_BUFFER_DESC bd{};
            bd.ByteWidth = numIndices * 2u;
            bd.Usage = D3D11_USAGE_IMMUTABLE;
            bd.BindFlags = D3D11_BIND_INDEX_BUFFER;
            D3D11_SUBRESOURCE_DATA sd{idx.data(), 0, 0};
            nm.ib.Reset();
            if (FAILED(dev->CreateBuffer(&bd, &sd, &nm.ib)))
                return false;
            nm.indices = indices;
            nm.numIndices = numIndices;
            nm.key = ikey;
            nm.strip = strip;
        }
        nativeSector = &ns;
        nativeMesh = &nm;
        return true;
    }

    // Bind the native pipeline over the standard one (flushPending rebinds everything afterwards).
    void bindNative(const nrw::MeshJob &job, const GSDrawState &st)
    {
        auto vu = [&](uint32_t a) { return job.vu[nrw::vuIndex(a)]; };
        float cols[4][4];
        for (int i = 0; i < 4; ++i)
            std::memcpy(cols[i], vu(1008u + static_cast<uint32_t>(i)), 16);
        const float *scale = vu(1015);
        const bool iso = (job.transType & 8u) != 0u;
        if (iso)
        {
            // Parallel projection (RenderWare's ISO VU1 programs): screen = C.v + offset without a divide; the
            // translation column alone is shifted by half a pixel, every column's xyz is scaled. w = 1 keeps the
            // shader's divide a no-op.
            cols[3][0] -= 0.5f;
            cols[3][1] -= 0.5f;
            for (int i = 0; i < 4; ++i)
            {
                for (int k = 0; k < 3; ++k)
                    cols[i][k] *= scale[k];
                cols[i][3] = i == 3 ? 1.0f : 0.0f;
            }
        }
        else
        {
            // VU1 setup: z lane from C3 only (= 1), shift x/y by half w, then scale by VU1 1015.
            for (int i = 0; i < 3; ++i)
                cols[i][2] = 0.0f;
            cols[3][2] = 1.0f;
            for (int i = 0; i < 4; ++i)
            {
                cols[i][0] = (cols[i][0] - 0.5f * cols[i][3]) * scale[0];
                cols[i][1] = (cols[i][1] - 0.5f * cols[i][3]) * scale[1];
            }
            cols[3][2] *= scale[2];
        }
        float cbv[23][4] = {};
        std::memcpy(cbv, cols, sizeof(cols));
        const float *off = vu(1016), *off2 = vu(1017);
        cbv[4][0] = off[0] + off2[0];
        cbv[4][1] = off[1] + off2[1];
        cbv[4][2] = off[2];
        cbv[4][3] = 0.0f;
        std::memcpy(cbv[5], vu(1019), 16);
        const auto &c = st.context;
        cbv[6][0] = static_cast<float>(c.xyoffset.ofx) / 16.0f;
        cbv[6][1] = static_cast<float>(c.xyoffset.ofy) / 16.0f;
        double maxz = 4294967296.0;
        if (c.zbuf.psm == GS_PSM_Z24) maxz = 16777216.0;
        else if (c.zbuf.psm == GS_PSM_Z16 || c.zbuf.psm == GS_PSM_Z16S) maxz = 65536.0;
        cbv[6][2] = static_cast<float>(maxz);
        uint32_t objFlags;
        std::memcpy(&objFlags, vu(1023), 4);
        cbv[6][3] = (objFlags & 1u) && !iso ? 1.0f : 0.0f; // native_rw keeps fogged ISO objects on RenderWare
        cbv[7][0] = vu(1014)[2];
        cbv[7][1] = vu(1014)[3];
        cbv[7][3] = 0.0f;
        cbv[7][2] = static_cast<float>(nrw::parseLights(job, &cbv[8][0], &cbv[14][0], 6));
        cbv[20][0] = vu(1021)[2];
        cbv[20][1] = vu(1022)[2];
        cbv[20][2] = (objFlags & 2u) && !iso ? 1.0f : 0.0f;
        if (nativeEnvPass)
        {
            std::memcpy(cbv[21], job.envR, 12);
            cbv[21][3] = job.envCoef;
            std::memcpy(cbv[22], job.envU, 12);
            cbv[22][3] = 1.0f;
        }
        D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(ctx->Map(cbNative.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
        {
            std::memcpy(m.pData, cbv, sizeof(cbv));
            ctx->Unmap(cbNative.Get(), 0);
        }
        ID3D11Buffer *cbn = cbNative.Get();
        ctx->VSSetConstantBuffers(1, 1, &cbn);
        ctx->VSSetShader(vsNative.Get(), nullptr, 0);
        ctx->IASetInputLayout(layoutNative.Get());
        UINT stride = sizeof(NativeVtx), offset = 0;
        ID3D11Buffer *vbn = nativeSector->vb.Get();
        ctx->IASetVertexBuffers(0, 1, &vbn, &stride, &offset);
        ctx->IASetIndexBuffer(nativeMesh->ib.Get(), DXGI_FORMAT_R16_UINT, 0);
        ctx->IASetPrimitiveTopology(nativeMesh->strip ? D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP
                                                      : D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ++pipeGen; // the next ordinary draw rebinds the standard pipeline
    }

    // Texture patches applied to decoded textures before the upload, a texture identified by a hash of a fixed
    // region (512x256: rows 122..159, columns 72..219; 512x512: rows 403..471, columns 112..391).
    //  - Xbox button prompts (PS2X_XBOX_ICONS=0: the PS2 ones): the menu font (prompt glyphs) and the Controller
    //    Options panel get the Xbox 360 glyphs of WWE SmackDown vs Raw 2011 (port/tools/make_xbox_icons.py); while
    //    the keyboard is in use, key caps with the player's keys (key_caps.cpp).
    //  - The mod menu's "m" plank on the main menu sign, right of "options", normal or highlighted
    //    (port/tools/make_mod_button.py, mod_menu.cpp; PS2X_MODMENU=0: none).
    //  - The restored ladder arena's tile in the arena chooser, over the Survivor Series tile while the chooser shows
    //    the ladder arena (port/tools/make_ladder_tile.py, mod_menu.cpp).
    // PS2X_ICON_LOG=<dir> writes every other texture of those sizes there once (icon_<w>x<h>_<hash>.rgba: input for
    // the tools).
    void applyTexturePatches(std::vector<uint32_t> &pixels, uint32_t tw, uint32_t th)
    {
        static const bool s_icons = []()
        {
            const char *v = std::getenv("PS2X_XBOX_ICONS");
            if (v && *v)
                return *v != '0';
            // RecompLauncher names the controller plugged in: with a PlayStation pad the game keeps its own prompts.
            const char *pad = std::getenv("RECOMPLAUNCHER_PAD");
            return !(pad && std::strcmp(pad, "playstation") == 0);
        }();
        if (tw != 512u || (th != 256u && th != 512u) || pixels.size() < static_cast<size_t>(tw) * th)
            return;
        const bool tall = th == 512u;
        const uint32_t y0 = tall ? 403u : 122u, y1 = tall ? 472u : 160u, x0 = tall ? 112u : 72u, x1 = tall ? 392u : 220u;
        uint64_t h = 1469598103934665603ull;
        for (uint32_t y = y0; y < y1; ++y)
            h = fnv1a(&pixels[y * 512u + x0], (x1 - x0) * 4u, h);
        bool known = false;
        if (!tall)
        {
            // Keyboard players get key caps instead (key_caps.cpp).
            const bool keyCaps = ps2gs::keycaps::apply(h, pixels.data());
            for (const XboxIconPatch &p : kXboxIconPatches)
            {
                if (p.texture != h)
                    continue;
                known = true;
                if (s_icons && !keyCaps)
                    for (uint32_t y = 0; y < p.h; ++y)
                        std::memcpy(&pixels[(p.y + y) * 512u + p.x], p.texels + y * p.w, p.w * 4u);
            }
            if (h == kLadderTile.texture)
            {
                known = true;
                if (ps2x_ladder_tile_state() == 1)
                    for (uint32_t y = 0; y < kLadderTile.h; ++y)
                        for (uint32_t x = 0; x < kLadderTile.w; ++x)
                            pixels[(kLadderTile.y + y) * 512u + kLadderTile.x + x] =
                                kLadderTile.palette[kLadderTile.indices[y * kLadderTile.w + x]];
            }
        }
        else
        {
            const int state = ps2x_modmenu_button_state();
            for (const ModButtonPatch &p : kModButtonPatches)
            {
                if (!p.texels || p.texture != h)
                    continue;
                known = true;
                if (state >= 0 && p.variant == state)
                    for (uint32_t y = 0; y < p.h; ++y)
                        std::memcpy(&pixels[(p.y + y) * 512u + p.x], p.texels + y * p.w, p.w * 4u);
            }
        }
        static const char *s_log = std::getenv("PS2X_ICON_LOG");
        static std::vector<uint64_t> s_seen;
        if (!known && s_log && s_seen.size() < 128u && std::find(s_seen.begin(), s_seen.end(), h) == s_seen.end())
        {
            s_seen.push_back(h);
            std::printf("[tex-patch] %ux%u texture %016llx (no patch)%c", tw, th, static_cast<unsigned long long>(h), 10);
            std::fflush(stdout);
            char path[600];
            std::snprintf(path, sizeof(path), "%s/icon_%ux%u_%016llx.rgba", s_log, tw, th, static_cast<unsigned long long>(h));
            if (FILE *f = std::fopen(path, "wb"))
            {
                std::fwrite(pixels.data(), 4, static_cast<size_t>(tw) * th, f);
                std::fclose(f);
            }
        }
    }

    // Widescreen 2D layer: the x extent (GS pixels, XYOFFSET included) of a parallel-projection job, with
    // bindNative's ISO math (screen = scale * (C.v - 0.5) + offset, no divide). Vertices: the Im3D ring or the
    // atomic / sector position array in EE memory.
    bool isoExtentX(const nrw::MeshJob &job, float &x0, float &x1) const
    {
        auto vu = [&](uint32_t a) { return job.vu[nrw::vuIndex(a)]; };
        const float c0 = vu(1008u)[0], c1 = vu(1009u)[0], c2 = vu(1010u)[0], c3 = vu(1011u)[0] - 0.5f;
        const float sx = vu(1015u)[0], off = vu(1016u)[0] + vu(1017u)[0];
        const uint8_t *src = nullptr;
        uint32_t stride = 12u;
        if (job.kind == nrw::kIm3DMesh)
        {
            const uint8_t *ring = nrw::ring();
            src = ring ? ring + job.verts : nullptr;
            stride = nrw::kIm3DVertexStride;
        }
        else if (const uint8_t *ee = nrw::rdram())
        {
            const uint32_t p = job.verts & 0x1FFFFFFFu;
            if (p && p < 0x2000000u && p + job.numVerts * 12ull <= 0x2000000u)
                src = ee + p;
        }
        if (!src || job.numVerts == 0u)
            return false;
        x0 = 1e30f;
        x1 = -1e30f;
        for (uint32_t i = 0; i < job.numVerts; ++i, src += stride)
        {
            float pos[3];
            std::memcpy(pos, src, 12);
            const float x = sx * (c0 * pos[0] + c1 * pos[1] + c2 * pos[2] + c3) + off;
            x0 = std::min(x0, x);
            x1 = std::max(x1, x);
        }
        return true;
    }

    // RwIm2D drawn natively (nrw::im2d): the screen-space triangles RenderWare's Im2D VU1 program would have kicked,
    // through the standard GS-vertex path with the register state and the job's PRIM (TRIANGLE).
    void submitIm2D(const GSDrawState &st, const nrw::MeshJob &job)
    {
        const uint8_t *ring = nrw::ring();
        if (!ring || job.numIndices < 3u || job.numVerts == 0u)
            return;
        const auto *vs = reinterpret_cast<const nrw::Im2DVertex *>(ring + job.verts);
        const auto *ix = reinterpret_cast<const uint16_t *>(ring + job.ringIndices);
        GSPrimitiveBatch b{};
        b.state = st;
        if (job.pad[0] & 0x80000000u)
        {
            // A scissor the job carries (native_rw.cpp pgenMarker: the half a split-screen particle copy belongs to).
            GSScissorReg &sc = b.state.context.scissor;
            sc.x0 = static_cast<uint16_t>(job.pad[0] & 0x7FFu);
            sc.x1 = static_cast<uint16_t>((job.pad[0] >> 11) & 0x7FFu);
            sc.y0 = static_cast<uint16_t>(job.pad[1] & 0x7FFu);
            sc.y1 = static_cast<uint16_t>((job.pad[1] >> 11) & 0x7FFu);
        }
        b.vertexCount = 3;
        const bool rasterState = (job.stateFlags & nrw::kStateNative) != 0u && job.texture != 0u;
        // RwIm2D (screen space) is the 2D layer: with widescreen, triangles narrower than the frame are drawn 3/4 as
        // wide about its centre (GS window x: XYOFFSET + half the frame width); full-width ones (fades) stay.
        const bool hud2d = !(job.stateFlags & nrw::kStateNative) && hudOn &&
                           std::max<uint32_t>(st.context.frame.fbw, 1u) * 64u >= 640u;
        const float hudCx = static_cast<float>(st.context.xyoffset.ofx) / 16.0f +
                            0.5f * static_cast<float>(std::max<uint32_t>(st.context.frame.fbw, 1u) * 64u);
        if (rasterState)
        {
            // Game particles: no RenderWare bridge ran, so its GS state is applied here and the texture is decoded
            // from the raster in EE memory (never VRAM). Blending and the frame come from the registers.
            flushPending();
            GSDrawState &s = b.state;
            s.context.test = job.gsTest;
            s.context.tex1 = job.gsTex1;
            s.context.clamp = job.gsClamp;
            const uint32_t mmag = static_cast<uint32_t>((job.gsTex1 >> 5) & 1u), mmin = static_cast<uint32_t>((job.gsTex1 >> 6) & 7u);
            s.linearFilter = mmag != 0u || mmin == 1u || (mmin & 4u) != 0u;
            rasterTex0(s, job.texture);
            if (job.envAlpha)
                s.context.alpha = job.envAlpha; // the job's own ALPHA (the crowd's setup sets ALPHA_2)
            pendingRasterTex = job.texture;
        }
        for (uint32_t i = 0; i + 2u < job.numIndices; i += 3u)
        {
            for (uint32_t k = 0; k < 3u; ++k)
            {
                const nrw::Im2DVertex &v = vs[ix[i + k] % job.numVerts];
                GSVertex &o = b.vertices[k];
                o.x = v.x;
                o.y = v.y;
                o.z = v.z;
                o.r = v.rgba[0];
                o.g = v.rgba[1];
                o.b = v.rgba[2];
                o.a = v.rgba[3];
                o.s = v.s;
                o.t = v.t;
                o.q = v.q;
                o.u = o.v = 0;
                o.fog = 255;
            }
            if (hud2d)
            {
                const float x0 = std::min({b.vertices[0].x, b.vertices[1].x, b.vertices[2].x});
                const float x1 = std::max({b.vertices[0].x, b.vertices[1].x, b.vertices[2].x});
                if (x1 - x0 < kHudFullWidth)
                    for (uint32_t k = 0; k < 3u; ++k)
                        b.vertices[k].x = hudCx + (b.vertices[k].x - hudCx) * kHudScale;
            }
            submit(b);
        }
        if (rasterState)
        {
            flushPending();
            pendingRasterTex = 0;
        }
        hudScale = 1.0f; // the pending batch keeps its scale in its key
    }

    void submitNative(const GSDrawState &st, const nrw::MeshJob &job)
    {
        if (job.kind == nrw::kIm2DMesh)
        {
            submitIm2D(st, job);
            return;
        }
        {
            static const bool s_log = std::getenv("PS2X_NRW_ENVLOG") != nullptr;
            static uint64_t s_n = 0, s_nat = 0, s_env = 0;
            if (s_log)
            {
                ++s_n;
                s_nat += (job.stateFlags & nrw::kStateNative) ? 1u : 0u;
                s_env += job.envTexture ? 1u : 0u;
                if ((s_n % 20000u) == 0u)
                {
                    std::printf("[nrw-jobs] total=%llu nativeState=%llu env=%llu prepared=%d\n", (unsigned long long)s_n,
                                (unsigned long long)s_nat, (unsigned long long)s_env, prepareNative(job) ? 1 : 0);
                    std::fflush(stdout);
                }
            }
        }
        flushPending();
        if (!prepareNative(job))
            return;
        pending.clear();
        pendingState = st;
        hudScale = 1.0f;
        if ((job.kind == nrw::kWorldSectorMesh || job.kind == nrw::kAtomicMesh) && (job.transType & 8u) == 0u &&
            std::max<uint32_t>(st.context.frame.fbw, 1u) * 64u >= 640u)
            frame3D = true;
        if ((job.transType & 8u) != 0u && hudOn)
        {
            // Parallel projection (HUD / 2D cameras): the 2D layer. Im3D per triangle (prepareIm3D flagged the
            // vertices), other objects as a whole unless they span (nearly) the whole frame.
            float x0 = 0.0f, x1 = 0.0f;
            if (job.kind == nrw::kIm3DMesh)
                hudScale = -kHudScale;
            else if (isoExtentX(job, x0, x1) && (x1 - x0) < kHudFullWidth)
                hudScale = kHudScale;
        }
        if (job.stateFlags & nrw::kStateNative)
        {
            // RenderWare's mesh bridge did not run (native node path): apply the GS state it would have set to
            // this draw only. The texture comes from the raster (rasterTexture), so TEX0 carries its format.
            GSDrawState &s = pendingState;
            s.context.test = job.gsTest;
            s.context.tex1 = job.gsTex1;
            s.context.clamp = job.gsClamp;
            const uint32_t mmag = static_cast<uint32_t>((job.gsTex1 >> 5) & 1u), mmin = static_cast<uint32_t>((job.gsTex1 >> 6) & 7u);
            s.linearFilter = mmag != 0u || mmin == 1u || (mmin & 4u) != 0u;
            rasterTex0(s, job.texture, (job.envFlags & nrw::kBaseRenderTarget) != 0u);
        }
        hasPending = true;
        nativeJob = &job;
        flushPending();
        if ((job.stateFlags & nrw::kStateNative) && job.envTexture)
        {
            // Env map pass (PDS G3x Gem): same geometry, env raster, additive blend, fog to black.
            GSDrawState es = pendingState;
            auto &c = es.context;
            c.alpha = job.envAlpha;
            c.test = 0x50002u;
            c.clamp = 0u;
            c.tex1 = job.envTex1;
            const uint32_t mmag = static_cast<uint32_t>((job.envTex1 >> 5) & 1u), mmin = static_cast<uint32_t>((job.envTex1 >> 6) & 7u);
            es.linearFilter = mmag != 0u || mmin == 1u || (mmin & 4u) != 0u;
            es.prim.abe = true;
            es.prim.tme = true;
            es.prim.iip = true;
            es.prim.fst = false;
            es.prim.fge = (job.transType & 1u) != 0u;
            es.fogR = es.fogG = es.fogB = 0;
            rasterTex0(es, job.envTexture, (job.envFlags & nrw::kEnvRenderTarget) != 0u);
            static int s_envLog = std::getenv("PS2X_NRW_ENVLOG") ? 40 : 0;
            if (s_envLog > 0)
            {
                --s_envLog;
                const auto &bc = pendingState.context;
                std::printf("[nrw-env] obj=%08x rt=%u base fbp=%u fbw=%u psm=%u zbp=%u zmsk=%d sc=%u,%u-%u,%u tex tbp=%u psm=%u %ux%u | env tbp=%u tbw=%u psm=%u %ux%u tfx=%u tcc=%u alpha=%llx coef=%.3f\n",
                              job.object, job.envFlags, bc.frame.fbp, bc.frame.fbw, bc.frame.psm, bc.zbuf.zbp, bc.zbuf.zmask ? 1 : 0,
                              bc.scissor.x0, bc.scissor.y0, bc.scissor.x1, bc.scissor.y1, bc.tex0.tbp0, bc.tex0.psm,
                              pendingState.textureWidth, pendingState.textureHeight, c.tex0.tbp0, c.tex0.tbw, c.tex0.psm,
                              es.textureWidth, es.textureHeight, c.tex0.tfx, c.tex0.tcc, (unsigned long long)c.alpha, job.envCoef);
                std::fflush(stdout);
            }
            if (prepareNative(job))
            {
                pendingState = es;
                hasPending = true;
                nativeEnvPass = true;
                flushPending();
                nativeEnvPass = false;
            }
        }
        nativeJob = nullptr;
        nativeSector = nullptr;
        nativeMesh = nullptr;
        hudScale = 1.0f;
        ++statNativeDraws;
    }

    // TEX0 of a native draw from its RenderWare raster (sky raster extension lsb/msb; TBP/CBP are not used, the
    // texture comes from the raster itself via rasterTexture).
    // inVram: a camera texture -- keep its VRAM placement (TBP0) so the draw samples its render target.
    void rasterTex0(GSDrawState &s, uint32_t texture, bool inVram = false)
    {
        const uint8_t *ee = nrw::rdram();
        const uint32_t raster = (ee && texture) ? rd32ee(ee, texture) : 0u;
        if (!raster)
            return;
        const uint32_t lsb = rd32ee(ee, raster + 52u + 8u), msb = rd32ee(ee, raster + 52u + 12u);
        GSTex0Reg &t = s.context.tex0;
        t.tbp0 = inVram ? (lsb & 0x3FFFu) : 0u;
        t.tbw = static_cast<uint8_t>((lsb >> 14) & 0x3Fu);
        t.psm = static_cast<uint8_t>((lsb >> 20) & 0x3Fu);
        t.tw = static_cast<uint8_t>((lsb >> 26) & 0xFu);
        t.th = static_cast<uint8_t>(((lsb >> 30) & 3u) | ((msb & 3u) << 2));
        t.tcc = static_cast<uint8_t>((msb >> 2) & 1u);
        t.tfx = static_cast<uint8_t>((msb >> 3) & 3u);
        t.cbp = rd32ee(ee, raster + 52u + 16u);
        t.cpsm = static_cast<uint8_t>((msb >> 19) & 0xFu);
        t.csm = static_cast<uint8_t>((msb >> 23) & 1u);
        t.csa = static_cast<uint8_t>((msb >> 24) & 0x1Fu);
        s.textureWidth = static_cast<uint16_t>(1u << std::min<uint32_t>(t.tw, 10u));
        s.textureHeight = static_cast<uint16_t>(1u << std::min<uint32_t>(t.th, 10u));
    }

    void flushPending()
    {
        if (!hasPending)
            return;
        ps2prof::Scope profScope(ps2prof::kGsFlush);
        hasPending = false;
        if ((pending.empty() && !nativeJob) || !gpuReady)
        {
            pending.clear();
            return;
        }
        const GSDrawState &st = pendingState;
        const auto &c = st.context;

        const uint32_t fbpBlock = framePageBaseToBlock(c.frame.fbp);
        // Size by what is actually drawn: a full-VRAM scissor would otherwise grow the frame buffer
        // over the texture area, and every texture upload then forces an RT re-upload.
        float maxY = nativeJob ? static_cast<float>(pendingState.context.scissor.y1) : 0.0f;
        for (const Vtx &v : pending)
            maxY = std::max(maxY, v.y);
        const uint32_t drawnH = static_cast<uint32_t>(std::max(0.0f, std::ceil(maxY))) + 1u;
        const uint32_t needH = std::min<uint32_t>({2048u, static_cast<uint32_t>(c.scissor.y1) + 1u, drawnH});
        RenderTarget *rt = getRt(fbpBlock, c.frame.fbw, c.frame.psm, needH);
        if (!rt)
        {
            pending.clear();
            return;
        }

        // ---- texture
        ID3D11ShaderResourceView *texSrv = nullptr;
        drawTexHasMips = false;
        bool texFromRt = false;
        float texDims[4] = {1, 1, 1, 1};
        float origin[2] = {0, 0};
        float alphaScale = 255.0f;
        if (st.prim.tme)
        {
            const auto &t = c.tex0;
            texDims[0] = static_cast<float>(st.textureWidth);
            texDims[1] = static_cast<float>(st.textureHeight);
            // Native-state draws (native node path) always sample their raster texture, never a render target.
            // (except an env pass whose env raster is a camera texture: that one is a render target).
            const bool envRt = nativeJob && (nativeEnvPass ? (nativeJob->envFlags & nrw::kEnvRenderTarget) != 0u
                                                           : (nativeJob->envFlags & nrw::kBaseRenderTarget) != 0u);
            const bool nativeState = (nativeJob && (nativeJob->stateFlags & nrw::kStateNative) != 0u && !envRt) || pendingRasterTex != 0u;
            RenderTarget *srcRt = (!isIndexed(t.psm) && !nativeState) ? findRt(t.tbp0) : nullptr;
            if (!srcRt && !isIndexed(t.psm) && !disableRtSubTex && !nativeState)
            {
                // Texture at a page-aligned offset inside a render target (e.g. a screen effect sampling
                // part of the frame buffer): sample the GPU target with an origin instead of reading back.
                for (auto &r : rts)
                {
                    if (t.tbp0 <= r.fbpBlock || ((t.tbp0 - r.fbpBlock) & 31u) != 0u || r.fbw != std::max<uint32_t>(t.tbw, 1u) ||
                        bitsPerPixel(r.psm) != bitsPerPixel(t.psm) || r.needsUpload)
                        continue;
                    uint32_t pw, ph;
                    pageSize(r.psm, pw, ph);
                    const uint32_t pagesPerRow = std::max<uint32_t>(1u, (r.fbw * 64u + pw - 1u) / pw);
                    const uint32_t page = (t.tbp0 - r.fbpBlock) / 32u;
                    const uint32_t ox = (page % pagesPerRow) * pw, oy = (page / pagesPerRow) * ph;
                    if (oy >= r.h || ox + st.textureWidth > r.w || oy + st.textureHeight > r.h)
                        continue;
                    srcRt = &r;
                    origin[0] = static_cast<float>(ox);
                    origin[1] = static_cast<float>(oy);
                    break;
                }
            }
            {
                static const bool s_count = std::getenv("PS2X_RTTEX_LOG") != nullptr;
                if (s_count)
                {
                    static uint64_t s_into = 0, s_from = 0, s_fromRt = 0;
                    static auto s_last = std::chrono::steady_clock::now();
                    if (framePageBaseToBlock(c.frame.fbp) == 14336u)
                        ++s_into;
                    if (t.tbp0 == 14336u)
                    {
                        ++s_from;
                        if (srcRt)
                            ++s_fromRt;
                    }
                    if (std::chrono::steady_clock::now() - s_last > std::chrono::seconds(2))
                    {
                        s_last = std::chrono::steady_clock::now();
                        std::printf("[rt14336] drawsInto=%llu samples=%llu samplesFromRt=%llu\n", (unsigned long long)s_into,
                                    (unsigned long long)s_from, (unsigned long long)s_fromRt);
                        std::fflush(stdout);
                        s_into = s_from = s_fromRt = 0;
                    }
                }
                static int s_any = std::getenv("PS2X_RTTEX_LOG") ? 5 : 0;
                if (s_any > 0 && t.tbp0 >= 14000u && t.tbp0 < 15000u && t.psm == 0u)
                {
                    --s_any;
                    std::printf("[rt-tex-any] tbp=%u psm=%u srcRt=%p rts=%zu\n", t.tbp0, t.psm, (void *)srcRt, rts.size());
                    std::fflush(stdout);
                }
                static int s_rtTexLog = std::getenv("PS2X_RTTEX_LOG") ? 40 : 0;
                if (s_rtTexLog > 0 && !srcRt && t.tbp0 == 14336u)
                {
                    --s_rtTexLog;
                    std::printf("[rt-tex] tbp=%u: no RT; rts:", t.tbp0);
                    for (const auto &r : rts)
                        std::printf(" [fbp=%u fbw=%u psm=%u %ux%u]", r.fbpBlock, r.fbw, r.psm, r.w, r.h);
                    std::printf("\n");
                    std::fflush(stdout);
                }
                if (s_rtTexLog > 0 && srcRt && t.tbp0 == 14336u)
                {
                    --s_rtTexLog;
                    std::printf("[rt-tex] tbp=%u tbw=%u psm=%u -> rt fbw=%u psm=%u %ux%u needsUpload=%d gpuDirty=%d target=%u\n", t.tbp0,
                                t.tbw, t.psm, srcRt->fbw, srcRt->psm, srcRt->w, srcRt->h, srcRt->needsUpload ? 1 : 0,
                                srcRt->gpuDirty ? 1 : 0, rt ? rt->fbpBlock : 0u);
                    std::fflush(stdout);
                }
            }
            {
                // PS2X_RTFALLBACK_LOG=<n>: a texture at a render target's address that is decoded from VRAM instead.
                static int s_fbLog = std::getenv("PS2X_RTFALLBACK_LOG") ? std::atoi(std::getenv("PS2X_RTFALLBACK_LOG")) : 0;
                if (s_fbLog > 0 && srcRt &&
                    !(srcRt->fbw == std::max<uint32_t>(t.tbw, 1u) && bitsPerPixel(srcRt->psm) == bitsPerPixel(t.psm) && !srcRt->needsUpload))
                {
                    --s_fbLog;
                    std::printf("[rt-fallback] frame=%llu tex tbp=%u tbw=%u psm=%u %ux%u -> rt fbw=%u psm=%u %ux%u needsUpload=%d up=%u-%u%c",
                                static_cast<unsigned long long>(frameCounter), t.tbp0, t.tbw, t.psm, st.textureWidth, st.textureHeight,
                                srcRt->fbw, srcRt->psm, srcRt->w, srcRt->h, srcRt->needsUpload ? 1 : 0, srcRt->upY0, srcRt->upY1, 10);
                    std::fflush(stdout);
                }
            }
            if (srcRt && srcRt->fbw == std::max<uint32_t>(t.tbw, 1u) && bitsPerPixel(srcRt->psm) == bitsPerPixel(t.psm) && !srcRt->needsUpload)
            {
                texDims[2] = static_cast<float>(srcRt->w);
                texDims[3] = static_cast<float>(srcRt->h);
                alphaScale = 128.0f;
                if (srcRt == rt)
                {
                    // Reading the target being drawn: sample a snapshot copy.
                    D3D11_TEXTURE2D_DESC td{};
                    rt->tex->GetDesc(&td);
                    D3D11_TEXTURE2D_DESC fd{};
                    if (feedbackTex)
                        feedbackTex->GetDesc(&fd);
                    if (!feedbackTex || fd.Width != td.Width || fd.Height != td.Height)
                    {
                        feedbackTex.Reset();
                        feedbackSrv.Reset();
                        createTexture(td.Width, td.Height, D3D11_BIND_SHADER_RESOURCE, feedbackTex);
                        dev->CreateShaderResourceView(feedbackTex.Get(), nullptr, &feedbackSrv);
                    }
                    ctx->CopyResource(feedbackTex.Get(), rt->tex.Get());
                    texSrv = feedbackSrv.Get();
                    texFromRt = true;
                }
                else
                    texSrv = srcRt->srv.Get();
                    texFromRt = true;
            }
            else
            {
                uint32_t w = 1, h = 1;
                texSrv = nullptr;
                const uint32_t nativeTex = (nativeJob && !envRt) ? (nativeEnvPass ? nativeJob->envTexture : nativeJob->texture) : pendingRasterTex;
                if (nativeTex && rasterTexMode() != 0)
                {
                    uint32_t rw = 1, rh = 1;
                    ID3D11ShaderResourceView *rs = rasterTexture(nativeTex, st, rw, rh);
                    if (rs && rasterTexMode() == 1)
                    {
                        texSrv = rs;
                        w = rw;
                        h = rh;
                        drawTexHasMips = boundTexHasMips;
                    }
                }
                if (!texSrv && !nativeState)
                {
                    texSrv = decodedTexture(st, w, h);
                    if (clobberLeft > 0)
                    {
                        const uint32_t cw = std::min<uint32_t>(st.textureWidth, std::max<uint32_t>(t.tbw, 1u) * 64u);
                        checkClobber("texture", t.tbp0, t.tbw, t.psm, cw, st.textureHeight, t.tbp0);
                        if (isIndexed(t.psm))
                            checkClobber("clut", t.cbp, 1u, t.cpsm, isIndexed8(t.psm) ? 16u : 8u, isIndexed8(t.psm) ? 16u : 2u, t.tbp0);
                    }
                }
                static const long s_staleTbp = std::getenv("PS2X_STALE_TBP") ? std::atol(std::getenv("PS2X_STALE_TBP")) : -1;
                if (staleLog && (t.psm == 10u || t.psm == 2u || static_cast<long>(t.tbp0) == s_staleTbp))
                {
                    // 16-bit textures are uploaded natively, so the last writer of their first page should be
                    // a same-format upload starting at TBP0; anything else means the draw reads another texture.
                    // PS2X_STALE_TBP=<tbp> reports every new writer state for that texture address.
                    static int s_left = 80;
                    static uint32_t s_lastSeqForTbp = ~0u;
                    const uint32_t page = std::min<uint32_t>(511u, t.tbp0 / 32u);
                    const PageWrite &pw = pageHist[page];
                    const bool watched = static_cast<long>(t.tbp0) == s_staleTbp && pw.seq != s_lastSeqForTbp;
                    if (watched)
                        s_lastSeqForTbp = pw.seq;
                    if (s_left > 0 && (watched || (t.psm == 10u || t.psm == 2u) && (pw.seq == 0u || pw.dpsm != t.psm || pw.dbp != t.tbp0)))
                    {
                        --s_left;
                        std::printf("[stale] draw tbp=%u tbw=%u psm=%u %ux%u <- page %u last upload #%u (now #%u): dbp=%u dbw=%u dpsm=%u %ux%u y=%u\n",
                                    t.tbp0, t.tbw, t.psm, w, h, page, pw.seq, uploadSeq, pw.dbp, pw.dbw, pw.dpsm, pw.w, pw.h, pw.y);
                        std::fflush(stdout);
                    }
                }
                texDims[2] = static_cast<float>(w);
                texDims[3] = static_cast<float>(h);
            }
        }

        // ---- depth
        const uint32_t ztest = static_cast<uint32_t>((c.test >> 16) & 1u);
        const uint32_t ztst = static_cast<uint32_t>((c.test >> 17) & 3u);
        const bool depthNeeded = !(ztest && ztst == 1u && c.zbuf.zmask) && !(!ztest && c.zbuf.zmask);
        DepthTarget *dt = nullptr;
        if (depthNeeded)
            dt = getDepth(framePageBaseToBlock(c.zbuf.zbp), rt->w, rt->h);
        const uint32_t zfunc = ztest ? ztst : 1u;

        // ---- constants
        DrawCB cbd{};
        cbd.rtSize[0] = static_cast<float>(rt->w);
        cbd.rtSize[1] = static_cast<float>(rt->h);
        {
            float hs = 1.0f;
            if (nativeJob)
                hs = hudScale;
            else if (pendingKey.hud)
                std::memcpy(&hs, &pendingKey.hud, 4);
            if (std::max<uint32_t>(c.frame.fbw, 1u) * 64u < 640u)
                hs = 1.0f; // a camera texture (the menu panels' 512x256 raster, the arena screen's feed), not the frame
            cbd.rtSize[2] = hs;
            cbd.rtSize[3] = 0.5f * static_cast<float>(std::min<uint32_t>(rt->w, std::max<uint32_t>(c.frame.fbw, 1u) * 64u));
        }
        std::memcpy(cbd.texDims, texDims, sizeof(texDims));
        cbd.fogColor[0] = st.fogR;
        cbd.fogColor[1] = st.fogG;
        cbd.fogColor[2] = st.fogB;
        cbd.p0[0] = static_cast<float>(c.tex0.tfx);
        cbd.p0[1] = static_cast<float>(c.tex0.tcc);
        cbd.p0[2] = (st.prim.tme && texSrv) ? 1.0f : 0.0f;
        cbd.p0[3] = st.prim.fge ? 1.0f : 0.0f;
        const uint32_t ate = static_cast<uint32_t>(c.test & 1u);
        const uint32_t atst = static_cast<uint32_t>((c.test >> 1) & 7u);
        const uint32_t aref = static_cast<uint32_t>((c.test >> 4) & 0xFFu);
        const uint32_t afail = static_cast<uint32_t>((c.test >> 12) & 3u);
        cbd.p1[0] = ate ? 1.0f : 0.0f;
        cbd.p1[1] = static_cast<float>(atst);
        cbd.p1[2] = static_cast<float>(aref);
        cbd.p2[0] = st.prim.fst ? 1.0f : 0.0f;
        cbd.p2[1] = (c.fba & 1u) ? 1.0f : 0.0f;
        cbd.p2[2] = alphaScale;
        const uint32_t wms = static_cast<uint32_t>(c.clamp & 3u), wmt = static_cast<uint32_t>((c.clamp >> 2) & 3u);
        cbd.region[0] = static_cast<float>((c.clamp >> 4) & 0x3FFu);
        cbd.region[1] = static_cast<float>((c.clamp >> 14) & 0x3FFu);
        cbd.region[2] = static_cast<float>((c.clamp >> 24) & 0x3FFu);
        cbd.region[3] = static_cast<float>((c.clamp >> 34) & 0x3FFu);
        cbd.p3[0] = static_cast<float>(wms);
        cbd.p3[1] = static_cast<float>(wmt);
        cbd.p3[2] = origin[0];
        cbd.p3[3] = origin[1];

        // ---- vertex upload
        const uint32_t bytes = static_cast<uint32_t>(pending.size() * sizeof(Vtx));
        UINT firstVertex = 0;
        if (!nativeJob)
        {
        if (bytes > vbCapacity)
        {
            vb.Reset();
            ++pipeGen; // new buffer must be bound
            vbWriteOffset = 0;
            D3D11_BUFFER_DESC bd{};
            bd.ByteWidth = std::max<uint32_t>(bytes, 8u << 20);
            bd.Usage = D3D11_USAGE_DYNAMIC;
            bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
            bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            if (FAILED(dev->CreateBuffer(&bd, nullptr, &vb)))
            {
                pending.clear();
                return;
            }
            vbCapacity = bd.ByteWidth;
        }
        D3D11_MAPPED_SUBRESOURCE m{};
        D3D11_MAP mapType = D3D11_MAP_WRITE_NO_OVERWRITE;
        if (vbWriteOffset + bytes > vbCapacity)
        {
            mapType = D3D11_MAP_WRITE_DISCARD;
            vbWriteOffset = 0;
        }
        if (FAILED(ctx->Map(vb.Get(), 0, mapType, 0, &m)))
        {
            pending.clear();
            return;
        }
        std::memcpy(static_cast<uint8_t *>(m.pData) + vbWriteOffset, pending.data(), bytes);
        ctx->Unmap(vb.Get(), 0);
        firstVertex = vbWriteOffset / static_cast<UINT>(sizeof(Vtx));
        vbWriteOffset += bytes;
        }

        // ---- pipeline
        const uint64_t hostEpoch = ps2host::d3dStateEpoch();
        if (bound.gen != pipeGen || bound.hostEpoch != hostEpoch)
        {
            bound = BoundDrawState{};
            bound.gen = pipeGen;
            bound.hostEpoch = hostEpoch;
            bound.vp.Width = -1.0f; // force
            bound.sc.right = -1;
            ctx->RSSetState(raster.Get());
            ctx->IASetInputLayout(layout.Get());
            ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            UINT stride = sizeof(Vtx), offset = 0;
            ID3D11Buffer *vbp = vb.Get();
            ctx->IASetVertexBuffers(0, 1, &vbp, &stride, &offset);
            ctx->VSSetShader(vs.Get(), nullptr, 0);
            ctx->PSSetShader(ps.Get(), nullptr, 0);
            ctx->GSSetShader(nullptr, nullptr, 0);
            ID3D11Buffer *cbp = cb.Get();
            ctx->VSSetConstantBuffers(0, 1, &cbp);
            ctx->PSSetConstantBuffers(0, 1, &cbp);
            ID3D11ShaderResourceView *nullSrv0 = nullptr;
            ctx->PSSetShaderResources(0, 1, &nullSrv0);
            ctx->OMSetRenderTargets(0, nullptr, nullptr);
        }
        ID3D11RenderTargetView *rtv = rt->rtv.Get();
        ID3D11DepthStencilView *dsv = dt ? dt->dsv.Get() : nullptr;
        if (rtv != bound.rtv || dsv != bound.dsv)
        {
            ctx->OMSetRenderTargets(1, &rtv, dsv);
            bound.rtv = rtv;
            bound.dsv = dsv;
        }
        D3D11_VIEWPORT vp{0, 0, static_cast<float>(rt->w * scale), static_cast<float>(rt->h * scale), 0, 1};
        if (std::memcmp(&vp, &bound.vp, sizeof(vp)) != 0)
        {
            ctx->RSSetViewports(1, &vp);
            bound.vp = vp;
        }
        D3D11_RECT sc{static_cast<LONG>(c.scissor.x0 * scale), static_cast<LONG>(c.scissor.y0 * scale),
                      static_cast<LONG>((c.scissor.x1 + 1u) * scale), static_cast<LONG>((c.scissor.y1 + 1u) * scale)};
        if (std::memcmp(&sc, &bound.sc, sizeof(sc)) != 0)
        {
            ctx->RSSetScissorRects(1, &sc);
            bound.sc = sc;
        }
        if (texSrv != bound.srv)
        {
            ctx->PSSetShaderResources(0, 1, &texSrv);
            bound.srv = texSrv;
        }
        const bool linear = st.linearFilter;
        const bool repeat = (wms == 0 && wmt == 0);
        ID3D11SamplerState *smp = samplers[(linear ? 2 : 0) + (repeat ? 1 : 0)].Get();
        if (linear && drawTexHasMips && anisoSamplers[repeat ? 1 : 0])
            smp = anisoSamplers[repeat ? 1 : 0].Get();
        if (smp != bound.smp)
        {
            ctx->PSSetSamplers(0, 1, &smp);
            bound.smp = smp;
        }
        if (nativeJob)
            bindNative(*nativeJob, st);

        auto drawPass = [&](float afailSelect, bool depthWrite, bool rgbOnly, bool colorOff)
        {
            cbd.p1[3] = afailSelect;
            static_assert(sizeof(cbd) <= sizeof(bound.cbData), "constant buffer cache too small");
            if (!bound.cbValid || std::memcmp(bound.cbData, &cbd, sizeof(cbd)) != 0)
            {
                D3D11_MAPPED_SUBRESOURCE cm{};
                if (SUCCEEDED(ctx->Map(cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &cm)))
                {
                    std::memcpy(cm.pData, &cbd, sizeof(cbd));
                    ctx->Unmap(cb.Get(), 0);
                    std::memcpy(bound.cbData, &cbd, sizeof(cbd));
                    bound.cbValid = true;
                }
            }
            float bf[4];
            ID3D11BlendState *bs = blendState(st, rgbOnly, colorOff, bf);
            if (bs != bound.bs || std::memcmp(bf, bound.bf, sizeof(bf)) != 0)
            {
                ctx->OMSetBlendState(bs, bf, 0xFFFFFFFFu);
                bound.bs = bs;
                std::memcpy(bound.bf, bf, sizeof(bf));
            }
            ID3D11DepthStencilState *ds = dt ? depthState(true, zfunc, depthWrite) : depthOff.Get();
            if (ds != bound.ds)
            {
                ctx->OMSetDepthStencilState(ds, 0);
                bound.ds = ds;
            }
            if (nativeJob)
                ctx->DrawIndexed(nativeMesh->numIndices, 0, 0);
            else
                ctx->Draw(static_cast<UINT>(pending.size()), firstVertex);
        };

        static const int s_traceLimit = std::getenv("PS2X_GS_TRACE") ? std::atoi(std::getenv("PS2X_GS_TRACE")) : 0;
        static int s_traced = 0;
        static const uint64_t s_traceFrame = std::getenv("PS2X_GS_TRACE_FRAME") ? std::strtoull(std::getenv("PS2X_GS_TRACE_FRAME"), nullptr, 10) : 0;
        // PS2X_GS_TRACE_SEC: start tracing this many seconds after the first draw (frame counts vary per run).
        static const double s_traceSec = std::getenv("PS2X_GS_TRACE_SEC") ? std::atof(std::getenv("PS2X_GS_TRACE_SEC")) : 0.0;
        static const auto s_firstDraw = std::chrono::steady_clock::now();
        // PS2X_GS_TRACE_BANK1=<sec>: start that many seconds after the arena sound bank loaded (match start),
        // which does not drift with menu/load timing the way wall-clock windows do.
        static const double s_traceBank1 = std::getenv("PS2X_GS_TRACE_BANK1") ? std::atof(std::getenv("PS2X_GS_TRACE_BANK1")) : -1.0;
        extern std::atomic<double> g_ps2xBank1LoadedAt;
        extern std::atomic<double> g_ps2xTraceAnchorAt;
        // PS2X_GS_TRACE_ANCHOR=<sec>: count from the first call of PS2X_TRACE_ANCHOR_PC (see ps2_runtime.cpp).
        static const double s_traceAnchor = std::getenv("PS2X_GS_TRACE_ANCHOR") ? std::atof(std::getenv("PS2X_GS_TRACE_ANCHOR")) : -1.0;
        const double bank1At = g_ps2xBank1LoadedAt.load();
        const double anchorAt = g_ps2xTraceAnchorAt.load();
        const bool traceTimeOk = s_traceAnchor >= 0.0 ? (anchorAt >= 0.0 && ps2host::timeSeconds() - anchorAt >= s_traceAnchor)
                                 : s_traceBank1 >= 0.0
                                     ? (bank1At >= 0.0 && ps2host::timeSeconds() - bank1At >= s_traceBank1)
                                     : (s_traceSec <= 0.0 ||
                                        std::chrono::duration<double>(std::chrono::steady_clock::now() - s_firstDraw).count() >= s_traceSec);
        // PS2X_GS_TRACE_TBP=<tbp>: only draws sampling that texture address count (e.g. a locked env map).
        static const long s_traceTbp = std::getenv("PS2X_GS_TRACE_TBP") ? std::atol(std::getenv("PS2X_GS_TRACE_TBP")) : -1;
        // PS2X_GS_TRACE_GSONLY=1: skip native jobs that carry their own state (meshes, particles, crowd).
        static const bool s_traceGsOnly = std::getenv("PS2X_GS_TRACE_GSONLY") != nullptr;
        const bool traceTexOk = (s_traceTbp < 0 || (pendingState.prim.tme && static_cast<long>(pendingState.context.tex0.tbp0) == s_traceTbp)) &&
                                !(s_traceGsOnly && ((nativeJob && (nativeJob->stateFlags & nrw::kStateNative) != 0u) || pendingRasterTex != 0u));
        if (s_traced < s_traceLimit && frameCounter >= s_traceFrame && traceTimeOk && traceTexOk && !pending.empty())
        {
            if (s_traced == 0)
                std::printf("[gs-trace] start at frame %llu\n", static_cast<unsigned long long>(frameCounter));
            ++s_traced;
            const Vtx &v0 = pending[0];
            float bx0 = 1e9f, by0 = 1e9f, bx1 = -1e9f, by1 = -1e9f;
            for (const Vtx &v : pending)
            {
                bx0 = std::min(bx0, v.x);
                by0 = std::min(by0, v.y);
                bx1 = std::max(bx1, v.x);
                by1 = std::max(by1, v.y);
            }
            float cmin = 1e9f, cmax = -1e9f;
            for (const Vtx &v : pending)
            {
                cmin = std::min({cmin, v.r, v.g, v.b});
                cmax = std::max({cmax, v.r, v.g, v.b});
            }
            std::printf("[gs-bbox] %.0f,%.0f-%.0f,%.0f col=%.0f..%.0f ", bx0, by0, bx1, by1, cmin, cmax);
            // PS2X_GS_TRACE_VERTS=1: the first vertices of each traced draw (collapsed vs merely tiny meshes).
            static const bool s_traceVerts = std::getenv("PS2X_GS_TRACE_VERTS") != nullptr;
            if (s_traceVerts)
            {
                std::printf("[gs-verts]");
                for (size_t i = 0; i < pending.size() && i < 8; ++i)
                    std::printf(" (%.2f,%.2f,%.6f)", pending[i].x, pending[i].y, pending[i].z);
                std::printf(" ");
            }
            std::printf("[gs-trace] #%llu n=%zu fbp=%u psm=%u fbmsk=%08x tme=%d tex=%u/%u psm=%u %ux%u tfx=%u tcc=%u abe=%d alpha=%llx test=%llx "
                        "sc=%u,%u-%u,%u v0=(%.1f,%.1f z=%.4f rgba=%.0f,%.0f,%.0f,%.0f st=%.3f,%.3f,%.3f) zte=%u ztst=%u zmsk=%d zbp=%u zpsm=%u "
                        "clut=%u/%u csm=%u csa=%u fst=%d\n",
                        static_cast<unsigned long long>(statDraws), pending.size(), c.frame.fbp, c.frame.psm, c.frame.fbmsk,
                        st.prim.tme ? 1 : 0, c.tex0.tbp0, c.tex0.tbw, c.tex0.psm, st.textureWidth, st.textureHeight,
                        c.tex0.tfx, c.tex0.tcc, st.prim.abe ? 1 : 0, static_cast<unsigned long long>(c.alpha),
                        static_cast<unsigned long long>(c.test), c.scissor.x0, c.scissor.y0, c.scissor.x1, c.scissor.y1,
                        v0.x, v0.y, v0.z, v0.r, v0.g, v0.b, v0.a, v0.s, v0.t, v0.q, ztest, ztst, c.zbuf.zmask ? 1 : 0, static_cast<unsigned>(c.zbuf.zbp), static_cast<unsigned>(c.zbuf.psm),
                        static_cast<unsigned>(c.tex0.cbp), static_cast<unsigned>(c.tex0.cpsm), static_cast<unsigned>(c.tex0.csm),
                        static_cast<unsigned>(c.tex0.csa), st.prim.fst ? 1 : 0);
        }

        // Debug: PS2X_SKIP_CYCLE="tbp:psm,tbp:psm,..." hides one textured draw class at a time (4 s each,
        // starting once the frame counter reaches PS2X_SKIP_CYCLE_FRAME), to find which draws make up a surface.
        {
            static const char *s_cycle = std::getenv("PS2X_SKIP_CYCLE");
            if (s_cycle && st.prim.tme)
            {
                static std::vector<std::pair<uint32_t, uint32_t>> s_list = []()
                {
                    std::vector<std::pair<uint32_t, uint32_t>> l;
                    const char *p = std::getenv("PS2X_SKIP_CYCLE");
                    while (p && *p)
                    {
                        unsigned a = 0, b = 0;
                        if (std::sscanf(p, "%u:%u", &a, &b) == 2)
                            l.emplace_back(a, b);
                        p = std::strchr(p, ',');
                        if (p)
                            ++p;
                    }
                    return l;
                }();
                static const uint64_t s_startFrame = std::getenv("PS2X_SKIP_CYCLE_FRAME") ? std::strtoull(std::getenv("PS2X_SKIP_CYCLE_FRAME"), nullptr, 10) : 0;
                static auto s_t0 = std::chrono::steady_clock::time_point{};
                static int s_lastIdx = -2;
                static const double s_startSec = std::getenv("PS2X_SKIP_CYCLE_SEC") ? std::atof(std::getenv("PS2X_SKIP_CYCLE_SEC")) : 0.0;
                static const auto s_cycleBoot = std::chrono::steady_clock::now();
                const bool secOk = std::chrono::duration<double>(std::chrono::steady_clock::now() - s_cycleBoot).count() >= s_startSec;
                if (frameCounter >= s_startFrame && secOk && !s_list.empty())
                {
                    const auto now = std::chrono::steady_clock::now();
                    if (s_t0 == std::chrono::steady_clock::time_point{})
                        s_t0 = now;
                    static const int s_slotSec = std::getenv("PS2X_SKIP_CYCLE_SLOT") ? std::max(1, std::atoi(std::getenv("PS2X_SKIP_CYCLE_SLOT"))) : 4;
                    const int slot = static_cast<int>(std::chrono::duration_cast<std::chrono::seconds>(now - s_t0).count() / s_slotSec);
                    const int idx = slot % static_cast<int>(s_list.size() + 1) - 1; // -1 = nothing skipped
                    if (idx != s_lastIdx)
                    {
                        s_lastIdx = idx;
                        std::printf("[skip-cycle] t=%lld idx=%d tbp=%u psm=%u\n",
                                    (long long)std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count(), idx,
                                    idx >= 0 ? s_list[idx].first : 0u, idx >= 0 ? s_list[idx].second : 0u);
                        std::fflush(stdout);
                    }
                    if (idx >= 0 && c.tex0.tbp0 == s_list[idx].first && c.tex0.psm == s_list[idx].second)
                    {
                        pending.clear();
                        return;
                    }
                }
            }
        }

        const bool zwrite = dt && !c.zbuf.zmask;
        if (ate && atst != 1u && afail != 0u)
        {
            drawPass(0.0f, zwrite, false, false);
            if (afail == 1u)      // FB_ONLY: failing pixels still update color
                drawPass(1.0f, false, false, false);
            else if (afail == 2u) // ZB_ONLY: failing pixels update depth only
            {
                if (zwrite)
                    drawPass(1.0f, true, false, true);
            }
            else                  // RGB_ONLY: failing pixels update rgb, no alpha/depth
                drawPass(1.0f, false, true, false);
        }
        else
            drawPass(0.0f, zwrite, false, false);

        if (texFromRt)
        {
            ID3D11ShaderResourceView *nullSrv = nullptr;
            ctx->PSSetShaderResources(0, 1, &nullSrv);
            bound.srv = nullptr;
        }
        rt->gpuDirty = true;
        {
            float minY = 1e9f, maxY = -1e9f, minX = 1e9f, maxX = -1e9f;
            for (const Vtx &v : pending)
            {
                minY = std::min(minY, v.y);
                maxY = std::max(maxY, v.y);
                minX = std::min(minX, v.x);
                maxX = std::max(maxX, v.x);
            }
            if (nativeJob)
            {
                minY = static_cast<float>(c.scissor.y0);
                maxY = static_cast<float>(c.scissor.y1) + 1.0f;
                minX = static_cast<float>(c.scissor.x0);
                maxX = static_cast<float>(c.scissor.x1) + 1.0f;
            }
            {
                const int xL = std::max<int>(static_cast<int>(c.scissor.x0), static_cast<int>(std::floor(minX)));
                const int xR = std::min<int>({static_cast<int>(c.scissor.x1), static_cast<int>(std::ceil(maxX)), static_cast<int>(rt->w) - 1});
                if (xR >= xL)
                {
                    rt->dirtyX0 = std::min<uint32_t>(rt->dirtyX0, static_cast<uint32_t>(std::max(0, xL)));
                    rt->dirtyX1 = std::max<uint32_t>(rt->dirtyX1, static_cast<uint32_t>(xR));
                }
            }
            // Rows whose pixel centres lie in [minY, maxY): a full 256-line sprite ends at y=256 but
            // only touches rows 0..255 (counting row 256 forced readbacks for CLUTs stored below).
            const int yTop = static_cast<int>(std::floor(minY));
            const int yBottom = std::max(yTop, static_cast<int>(std::ceil(maxY)) - 1);
            const int y0 = std::max<int>(static_cast<int>(c.scissor.y0), yTop);
            const int y1 = std::min<int>({static_cast<int>(c.scissor.y1), yBottom, static_cast<int>(rt->h) - 1});
            if (y1 >= y0)
            {
                rt->dirtyY0 = std::min<uint32_t>(rt->dirtyY0, static_cast<uint32_t>(std::max(0, y0)));
                rt->dirtyY1 = std::max<uint32_t>(rt->dirtyY1, static_cast<uint32_t>(y1));
            }
        }
        ++statDraws;
        if (st.prim.tme)
        {
            const uint32_t k = (static_cast<uint32_t>(c.tex0.psm) << 16) | (static_cast<uint32_t>(c.tex0.cpsm) << 8) | c.tex0.csm;
            ++fmtStats[k];
        }
        pending.clear();
    }

    // ---------------------------------------------------------------- presentation
    void latchDisplay(ID3D11Texture2D *src, uint32_t sx, uint32_t sy, uint32_t w, uint32_t h, bool scaled)
    {
        ++pipeGen;
        const uint32_t s = scaled ? scale : 1u;
        const uint32_t dw = w * s, dh = h * s;
        D3D11_TEXTURE2D_DESC td{};
        if (displayTex)
            displayTex->GetDesc(&td);
        if (!displayTex || td.Width != dw || td.Height != dh)
        {
            displayTex.Reset();
            displaySrv.Reset();
            if (!createTexture(dw, dh, D3D11_BIND_SHADER_RESOURCE, displayTex))
                return;
            dev->CreateShaderResourceView(displayTex.Get(), nullptr, &displaySrv);
        }
        D3D11_TEXTURE2D_DESC sd{};
        src->GetDesc(&sd);
        D3D11_BOX box{sx * s, sy * s, 0, std::min(sd.Width, (sx + w) * s), std::min(sd.Height, (sy + h) * s), 1};
        ctx->CopySubresourceRegion(displayTex.Get(), 0, 0, 0, 0, src, 0, &box);
        displayW = dw;
        displayH = dh;
        hasDisplay = true;
    }

    static bool validCircuit(uint64_t fb, uint64_t disp)
    {
        return ((fb >> 9) & 0x3Fu) != 0u && ((disp >> 32) & 0xFFFu) != 0u && ((disp >> 44) & 0x7FFu) != 0u;
    }
    static bool displayEnabled(const GSPresentationRequest &req)
    {
        return ((req.pmode & 1u) != 0u && validCircuit(req.dispfb1, req.display1)) ||
               ((req.pmode & 2u) != 0u && validCircuit(req.dispfb2, req.display2));
    }

    bool presentRequest(const GSPresentationRequest &req)
    {
        ++pipeGen;
        auto valid = validCircuit;
        const bool en1 = (req.pmode & 1u) != 0u && valid(req.dispfb1, req.display1);
        const bool en2 = (req.pmode & 2u) != 0u && valid(req.dispfb2, req.display2);
        if (!en1 && !en2)
            return false;
        const uint64_t dispfb = en1 ? req.dispfb1 : req.dispfb2;
        const uint64_t display = en1 ? req.display1 : req.display2;
        const uint32_t fbp = static_cast<uint32_t>(dispfb & 0x1FFu);
        const uint32_t fbw = static_cast<uint32_t>((dispfb >> 9) & 0x3Fu);
        const uint32_t dbx = static_cast<uint32_t>((dispfb >> 32) & 0x7FFu);
        const uint32_t dby = static_cast<uint32_t>((dispfb >> 43) & 0x7FFu);
        const uint32_t magh = static_cast<uint32_t>((display >> 23) & 0xFu);
        const uint32_t magv = static_cast<uint32_t>((display >> 27) & 0x3u);
        const uint32_t dw = static_cast<uint32_t>((display >> 32) & 0xFFFu);
        const uint32_t dh = static_cast<uint32_t>((display >> 44) & 0x7FFu);
        uint32_t w = (dw + 1u) / (magh + 1u);
        uint32_t h = (dh + 1u) / (magv + 1u);
        const bool interlaced = (req.smode2 & 1u) != 0u;
        const bool fieldMode = (req.smode2 & 2u) != 0u;
        if (interlaced && fieldMode)
            h /= 2u;
        if (w == 0u || h == 0u || fbw == 0u)
            return false;

        RenderTarget *rt = findRt(framePageBaseToBlock(fbp));
        std::snprintf(lastPresent, sizeof(lastPresent), "circuit=%d fbp=%u fbw=%u dbx=%u dby=%u w=%u h=%u rt=%s",
                      en1 ? 1 : 2, fbp, fbw, dbx, dby, w, h, rt ? "yes" : "no");
        if (!rt || rt->fbw != fbw)
            return false;
        if (rt->needsUpload)
            uploadRtFromVram(*rt);
        w = std::min(w, rt->w - std::min(rt->w, dbx));
        h = std::min(h, rt->h - std::min(rt->h, dby));
        if (w == 0u || h == 0u)
            return false;
        latchDisplay(rt->tex.Get(), dbx, dby, w, h, true);
        return true;
    }

};

// =====================================================================================

GSD3D11Backend::GSD3D11Backend() : m_impl(std::make_unique<Impl>())
{
}

GSD3D11Backend::~GSD3D11Backend()
{
    Impl *expected = m_impl.get();
    g_activeImpl.compare_exchange_strong(expected, nullptr);
}

void GSD3D11Backend::Initialize(uint8_t *vram, uint32_t vramSize)
{
    std::lock_guard lock(ps2host::d3dLock());
    m_impl->vram = vram;
    m_impl->vramSize = vramSize;
    m_impl->mem.Initialize(vram, vramSize);
    if (const char *s = std::getenv("PS2X_GS_SCALE"))
        m_impl->scale = std::clamp(std::atoi(s), 1, 6);
    m_impl->initGpu();
    g_activeImpl.store(m_impl.get());
}

void GSD3D11Backend::Reset()
{
    std::lock_guard lock(ps2host::d3dLock());
    m_impl->pending.clear();
    m_impl->hasPending = false;
    m_impl->rts.clear();
    m_impl->depths.clear();
    m_impl->texCache.clear();
    m_impl->hasDisplay = false;
    m_impl->mem.Reset();
}

void GSD3D11Backend::SubmitNative(const GSDrawState &state, const void *job, uint32_t jobSize)
{
    std::lock_guard<std::recursive_mutex> lock(ps2host::d3dLock());
    if (!job || jobSize != sizeof(nrw::MeshJob) || !m_impl->initGpu())
        return;
    m_impl->submitNative(state, *static_cast<const nrw::MeshJob *>(job));
}

void GSD3D11Backend::Submit(const GSPrimitiveBatch &batch)
{
    // Called per primitive batch (~500k/s): no timing scopes here, they cost more than the work.
    std::lock_guard<std::recursive_mutex> lock(ps2host::d3dLock());
    if (!m_impl->initGpu() || batch.vertexCount == 0u)
        return;
    m_impl->submit(batch);
}

void GSD3D11Backend::LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
{
    std::lock_guard lock(ps2host::d3dLock());
    m_impl->flushPending();
    m_impl->loadClut(tex0, texclut);
    m_impl->mem.LoadClut(tex0, texclut);
}

void GSD3D11Backend::BeginTransfer(const GSTransferCommand &command)
{
    std::lock_guard lock(ps2host::d3dLock());
    Impl &d = *m_impl;
    d.flushPending();
    const auto &bb = command.bitbltbuf;
    const auto &tp = command.trxpos;
    const auto &tr = command.trxreg;
    uint32_t sf = 0, sl = 0, df = 0, dl = 0;
    pageSpanRect(bb.dbp, bb.dbw, bb.dpsm, tp.dsax, tp.dsay, tr.rrw, tr.rrh, df, dl);
    pageSpanRect(bb.sbp, bb.sbw, bb.spsm, tp.ssax, tp.ssay, tr.rrw, tr.rrh, sf, sl);
    {
        static int s_xferTrace = std::getenv("PS2X_XFER_TRACE") ? std::atoi(std::getenv("PS2X_XFER_TRACE")) : 0;
        if (s_xferTrace > 0)
        {
            --s_xferTrace;
            std::printf("[xfer] path=%u dir=%u dbp=%u dbw=%u dpsm=%u sbp=%u sbw=%u spsm=%u rect=%ux%u src=(%u,%u) dst=(%u,%u)\n",
                        static_cast<unsigned>(g_gifCurrentPath), command.direction, bb.dbp, bb.dbw, bb.dpsm, bb.sbp, bb.sbw, bb.spsm, tr.rrw, tr.rrh,
                        tp.ssax, tp.ssay, tp.dsax, tp.dsay);
        }
    }
    {
        // Diagnostics: an image upload that is replaced before all its pixels arrived means data was lost.
        static const bool s_checkXfer = std::getenv("PS2X_XFER_CHECK") != nullptr;
        if (s_checkXfer)
        {
            const GSTransferSnapshot prev = d.mem.GetTransferSnapshot();
            if (prev.direction == 0u && prev.totalPixels != 0u && prev.copiedPixels < prev.totalPixels)
                std::printf("[xfer-check] incomplete upload: %u/%u pixels before new transfer (dbp=%u)\n",
                            prev.copiedPixels, prev.totalPixels, bb.dbp);
        }
    }
    d.lastUploadDbp = bb.dbp;
    d.syncReason = command.direction == 0u ? "upload" : command.direction == 1u ? "readback" : "copy";
    if (d.syncLogEnabled)
        std::snprintf(d.syncDetail, sizeof(d.syncDetail), "xfer dbp=%u dbw=%u dpsm=%u dst=(%u,%u) %ux%u", bb.dbp, bb.dbw, bb.dpsm,
                      tp.dsax, tp.dsay, tr.rrw, tr.rrh);
    d.uploadFirst = 1u;
    d.uploadLast = 0u;
    if (command.direction == 0u)
    {
        // An upload that covers every row the GPU wrote in a live render target replaces that content
        // (RenderWare's texture cache re-uploads an unlocked env-map raster every frame): skip the GPU
        // readback that syncOverlapping would do just to have the upload overwrite it.
        // The upload usually arrives as row chunks, so trim the target's GPU-dirty row range by the rows this
        // chunk rewrites; rows the GPU still owns stay dirty and keep their readback.
        for (auto &rt : d.rts)
        {
            if (!rt.gpuDirty || rt.dirtyY0 == 0xFFFFFFFFu || bb.dbp != rt.fbpBlock || bb.dbw != rt.fbw ||
                bitsPerPixel(bb.dpsm) != bitsPerPixel(rt.psm) || tp.dsax != 0u || tr.rrw < rt.w || tr.rrh == 0u)
                continue;
            const uint32_t y0 = tp.dsay, y1 = tp.dsay + tr.rrh - 1u; // rows this upload replaces (inclusive)
            if (y0 > rt.dirtyY1 || y1 < rt.dirtyY0)
                continue; // no overlap with the dirty rows: syncOverlapping skips it anyway
            if (y0 <= rt.dirtyY0 && y1 >= rt.dirtyY1)
            {
                rt.gpuDirty = false;
                rt.dirtyY0 = 0xFFFFFFFFu;
                rt.dirtyY1 = 0u;
                rt.dirtyX0 = 0xFFFFFFFFu;
                rt.dirtyX1 = 0u;
            }
            else if (y0 <= rt.dirtyY0)
                rt.dirtyY0 = y1 + 1u; // chunk at the top of the dirty range
            else if (y1 >= rt.dirtyY1)
                rt.dirtyY1 = y0 - 1u; // chunk at the bottom
            else
                continue;              // chunk in the middle: keep the readback
            rt.skipNextSync = true;
            ++d.statSkippedSyncs;
        }
        d.syncOverlapping(df, dl);
        d.recordWriter('U', bb.dbp, bb.dbw, bb.dpsm, tp.dsax, tp.dsay, tr.rrw, tr.rrh);
        d.invalidateOverlapping(df, dl);
        d.markPagesDirty(df, dl);
        d.uploadFirst = df;
        d.uploadLast = dl;
        if (d.staleLog)
        {
            ++d.uploadSeq;
            for (uint32_t p = df; p <= dl && p < 512u; ++p)
                d.pageHist[p] = {d.uploadSeq, bb.dbp, bb.dbw, bb.dpsm, tr.rrw, tr.rrh, tp.dsay};
        }
    }
    else if (command.direction == 1u)
    {
        d.syncOverlapping(sf, sl);
    }
    else if (command.direction == 2u)
    {
        d.syncOverlapping(sf, sl);
        d.syncOverlapping(df, dl);
        d.recordWriter('C', bb.dbp, bb.dbw, bb.dpsm, tp.dsax, tp.dsay, tr.rrw, tr.rrh);
        d.invalidateOverlapping(df, dl);
        d.markPagesDirty(df, dl);
    }
    d.mem.BeginTransfer(command);
}

void GSD3D11Backend::UploadImage(const uint8_t *data, uint32_t sizeBytes)
{
    static const char *s_uploadDumpDir = std::getenv("PS2X_UPLOAD_DUMP"); // per packet: no getenv here
    if (const char *dumpDir = s_uploadDumpDir)
    {
        // Append every host->local payload to one file per destination pointer (diagnostics).
        static int s_files = 0;
        // PS2X_UPLOAD_DUMP_SEC=<s> starts the dump later; PS2X_UPLOAD_DUMP_MIN=<pixels> keeps only big transfers.
        static const double s_dumpSec = std::getenv("PS2X_UPLOAD_DUMP_SEC") ? std::atof(std::getenv("PS2X_UPLOAD_DUMP_SEC")) : 0.0;
        static const uint32_t s_dumpMin = std::getenv("PS2X_UPLOAD_DUMP_MIN") ? static_cast<uint32_t>(std::atol(std::getenv("PS2X_UPLOAD_DUMP_MIN"))) : 0u;
        static const auto s_dumpBoot = std::chrono::steady_clock::now();
        const GSTransferSnapshot snap = m_impl->mem.GetTransferSnapshot();
        if (snap.direction == 0u && s_files < 64 && sizeBytes >= 64u && m_impl->lastUploadDbp != 15008u &&
            snap.totalPixels >= s_dumpMin &&
            std::chrono::duration<double>(std::chrono::steady_clock::now() - s_dumpBoot).count() >= s_dumpSec)
        {
            char path[512];
            std::snprintf(path, sizeof(path), "%s/upload_%03d_dbp%u.bin", dumpDir, s_files, m_impl->lastUploadDbp);
            if (snap.copiedPixels == 0u)
                ++s_files;
            if (FILE *f = std::fopen(path, "ab"))
            {
                std::fwrite(data, 1, sizeBytes, f);
                std::fclose(f);
            }
        }
    }
    std::lock_guard lock(ps2host::d3dLock());
    Impl &d = *m_impl;
    d.mem.UploadImage(data, sizeBytes);
    // Texture/CLUT decodes cached from these pages (possibly taken mid-transfer) are now stale.
    if (d.uploadFirst <= d.uploadLast)
    {
        d.invalidateOverlapping(d.uploadFirst, d.uploadLast);
        d.markPagesDirty(d.uploadFirst, d.uploadLast);
    }
}

void GSD3D11Backend::Flush()
{
    std::lock_guard lock(ps2host::d3dLock());
    m_impl->flushPending();
}

void GSD3D11Backend::TextureFlush()
{
    m_impl->mem.TextureFlush();
}

void GSD3D11Backend::Sync(GSSyncReason reason)
{
    std::lock_guard lock(ps2host::d3dLock());
    m_impl->flushPending();
    if (reason == GSSyncReason::DebugReadback)
        for (auto &rt : m_impl->rts)
            m_impl->syncRtToVram(rt);
}

PresentationFrame GSD3D11Backend::Present(const GSPresentationRequest &request)
{
    ps2prof::Scope profScope(ps2prof::kGsPresent);
    std::lock_guard lock(ps2host::d3dLock());
    Impl &d = *m_impl;
    d.flushPending();
    ++d.frameCounter;
    {
        // Widescreen: this frame's aspect is the one its 2D was drawn for; the next frame decides from this one.
        static const bool s_hud = Impl::hudWidescreen();
        const uint64_t draws = d.statDraws + d.statNativeDraws;
        if (draws != d.latchDraws)
        {
            d.latchDraws = draws;
            d.displayWide = !s_hud || d.hudOn;
            d.framesWithout3D = d.frame3D ? 0u : d.framesWithout3D + 1u;
            d.hudOn = s_hud && (d.frame3D || (d.hudOn && d.framesWithout3D < Impl::kNarrowAfter));
            d.frame3D = false;
        }
    }
    PresentationFrame result{};
    if (d.gpuReady && d.presentRequest(request))
    {
        result.pixels.assign(4u, 0u);
        result.width = 1u;
        result.height = 1u;
    }
    else if (!Impl::displayEnabled(request))
    {
        // Display not set up yet (e.g. DISPFB 0 around a scene change): nothing to show, and reading
        // every render target back for the CPU path took long enough to stall the frame.
    }
    else
    {
        // No GPU render target is being displayed (FMV / direct uploads): use local memory.
        d.syncReason = "cpu-present";
        for (auto &rt : d.rts)
            d.syncRtToVram(rt);
        result = d.mem.Present(request);
        if (d.gpuReady && result)
        {
            // CPU frames use a 640-wide host stride.
            ComPtr<ID3D11Texture2D> tmp;
            if (d.createTexture(result.width, result.height, D3D11_BIND_SHADER_RESOURCE, tmp))
            {
                d.ctx->UpdateSubresource(tmp.Get(), 0, nullptr, result.pixels.data(), 640u * 4u, 0);
                d.latchDisplay(tmp.Get(), 0, 0, result.width, result.height, false);
            }
        }
    }

    // Evict idle GPU resources.
    if ((d.frameCounter & 255u) == 0u)
    {
        for (auto it = d.texCache.begin(); it != d.texCache.end();)
        {
            if (d.frameCounter - it->second.lastUse > 600u)
                it = d.texCache.erase(it);
            else
                ++it;
        }
        if (std::getenv("PS2X_GS_STATS"))
            std::printf("[gs-d3d11] draws=%llu syncs=%llu skippedSyncs=%llu uploads=%llu texDecodes=%llu rts=%zu tex=%zu "
                        "rasterDecodes=%llu rasterFallbacks=%llu rasterTex=%zu\n",
                        static_cast<unsigned long long>(d.statDraws), static_cast<unsigned long long>(d.statSyncs),
                        static_cast<unsigned long long>(d.statSkippedSyncs), static_cast<unsigned long long>(d.statUploads),
                        static_cast<unsigned long long>(d.statTexDecodes), d.rts.size(), d.texCache.size(),
                        static_cast<unsigned long long>(d.statRasterDecodes), static_cast<unsigned long long>(d.statRasterFallbacks),
                        d.rasterTex.size());
        if (std::getenv("PS2X_GS_STATS"))
        {
            std::printf("[gs-d3d11]   present: %s\n", d.lastPresent);
            for (const auto &rt : d.rts)
                std::printf("[gs-d3d11]   rt fbp=%u(page %u) fbw=%u psm=%u %ux%u dirty=%d\n", rt.fbpBlock, rt.fbpBlock / 32u,
                            rt.fbw, rt.psm, rt.w, rt.h, rt.gpuDirty ? 1 : 0);
        }
        if (std::getenv("PS2X_GS_STATS"))
            for (const auto &[k, n] : d.fmtStats)
                std::printf("[gs-d3d11]   tex psm=%u cpsm=%u csm=%u draws=%llu\n", k >> 16, (k >> 8) & 0xFF, k & 0xFF,
                            static_cast<unsigned long long>(n));
        if (d.statsEnabled && !d.decodeHist.empty())
        {
            std::vector<std::pair<uint32_t, uint64_t>> top;
            for (const auto &[k, n] : d.decodeHist)
                top.emplace_back(n, k);
            std::sort(top.rbegin(), top.rend());
            for (size_t i = 0; i < top.size() && i < 6u; ++i)
                std::printf("[gs-d3d11]   decodes tbp=%llu psm=%llu %llux%llu: %u\n", (unsigned long long)(top[i].second >> 40),
                            (unsigned long long)((top[i].second >> 32) & 0xFF), (unsigned long long)((top[i].second >> 16) & 0xFFFF),
                            (unsigned long long)(top[i].second & 0xFFFF), top[i].first);
            std::printf("[gs-d3d11]   decode keys: %zu\n", d.decodeHist.size());
            d.decodeHist.clear();
        }
        if (std::getenv("PS2X_GS_STATS"))
            for (const auto &[r, n] : d.syncReasons)
                std::printf("[gs-d3d11]   sync %s: %llu\n", r.c_str(), static_cast<unsigned long long>(n));
    }
    return result;
}

bool GSD3D11Backend::ClearFramebuffer(const GSContext &context, uint32_t rgba)
{
    std::lock_guard lock(ps2host::d3dLock());
    Impl &d = *m_impl;
    d.flushPending();
    Impl::RenderTarget *rt = d.findRt(framePageBaseToBlock(context.frame.fbp));
    if (rt && d.gpuReady)
    {
        const float a = std::min(1.0f, static_cast<float>((rgba >> 24) & 0xFFu) / 128.0f);
        const float col[4] = {(rgba & 0xFFu) / 255.0f, ((rgba >> 8) & 0xFFu) / 255.0f, ((rgba >> 16) & 0xFFu) / 255.0f, a};
        d.ctx->ClearRenderTargetView(rt->rtv.Get(), col);
        rt->gpuDirty = true;
        rt->dirtyY0 = 0u;
        rt->dirtyY1 = rt->h ? rt->h - 1u : 0u;
        rt->dirtyX0 = 0u;
        rt->dirtyX1 = rt->w ? rt->w - 1u : 0u;
        return true;
    }
    return d.mem.ClearFramebuffer(context, rgba);
}

uint32_t GSD3D11Backend::ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes)
{
    return m_impl->mem.ConsumeLocalToHostBytes(dst, maxBytes);
}

uint32_t GSD3D11Backend::ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
{
    return m_impl->mem.ReadVram(psm, base, bw, x, y);
}

void GSD3D11Backend::WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    m_impl->mem.WriteVram(psm, base, bw, x, y, value);
}

void GSD3D11Backend::SnapshotVram(std::vector<uint8_t> &out) const
{
    m_impl->mem.SnapshotVram(out);
}

GSTransferSnapshot GSD3D11Backend::GetTransferSnapshot() const
{
    return m_impl->mem.GetTransferSnapshot();
}

bool GSD3D11Backend::IsActive()
{
    return g_activeImpl.load() != nullptr;
}

bool GSD3D11Backend::PresentLatchedToHost()
{
    Impl *d = g_activeImpl.load();
    if (!d)
        return false;
    ps2host::beginFrame();
    ps2prof::Scope profScope(ps2prof::kHostPresent);
    std::lock_guard lock(ps2host::d3dLock());
    if (!d->hasDisplay || !d->displaySrv)
        return false;
    ps2host::setPresentWide(d->displayWide);
    ps2host::presentTexture(d->displaySrv.Get(), d->displayW, d->displayH, 1.0f, 1.0f);
    return true;
}
