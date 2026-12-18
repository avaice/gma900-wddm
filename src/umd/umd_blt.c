/*
 * umd_blt.c - Blt, ColorFill, DepthFill, Clear, BufBlt/TexBlt/VolBlt,
 * GenerateMipSubLevels and Present.
 *
 * Video memory to video memory copies and fills go to the 2D blitter
 * (XY_SRC_COPY_BLT / XY_COLOR_BLT). Anything the blitter cannot do here
 * (system memory on either side, stretching, mirroring, colour keys,
 * format conversion, block-compressed formats) is done on the CPU through
 * a lock of the allocation. CDD in Basic mode only needs the simple cases,
 * which all stay on the GPU or are plain row copies.
 *
 * Blitter encodings: Mesa src/gallium/drivers/i915/i915_blit.c and
 * i915_reg.h (BR13 = ROP << 16 | colour depth << 24 | pitch).
 *
 * Copyright (c) 2026 the gma9 authors. MIT license (see LICENSE).
 */
#include "gma9umd.h"
#include "i915_reg.h"

#define BLT_NONE    0xFFFFFFFFu
#define ROP_COPY    0xCCu
#define ROP_PATCOPY 0xF0u

/* ------------------------------------------------------------------ */
/* Pixel conversion (CPU path)                                         */
/* ------------------------------------------------------------------ */
static BOOL fmt_convertible(D3DDDIFORMAT f)
{
    switch (f) {
    case D3DDDIFMT_A8R8G8B8: case D3DDDIFMT_X8R8G8B8:
    case D3DDDIFMT_A8B8G8R8: case D3DDDIFMT_X8B8G8R8:
    case D3DDDIFMT_R5G6B5:   case D3DDDIFMT_X1R5G5B5:
    case D3DDDIFMT_A1R5G5B5: case D3DDDIFMT_A4R4G4B4:
    case D3DDDIFMT_A8:       case D3DDDIFMT_L8:
    case D3DDDIFMT_A8L8:
        return TRUE;
    default:
        return FALSE;
    }
}

static UINT expand(UINT v, UINT bits)
{
    /* replicate the high bits into the low ones: 5 -> 8 bits etc. */
    v <<= 8 - bits;
    return v | (v >> bits);
}

static D3DCOLOR read_px(D3DDDIFORMAT f, const BYTE *p)
{
    UINT v, a, r, g, b;
    switch (f) {
    case D3DDDIFMT_A8R8G8B8: memcpy(&v, p, 4); return v;
    case D3DDDIFMT_X8R8G8B8: memcpy(&v, p, 4); return v | 0xFF000000u;
    case D3DDDIFMT_A8B8G8R8:
        memcpy(&v, p, 4);
        return (v & 0xFF00FF00u) | ((v & 0xFF) << 16) | ((v >> 16) & 0xFF);
    case D3DDDIFMT_X8B8G8R8:
        memcpy(&v, p, 4);
        return 0xFF000000u | (v & 0x0000FF00u) | ((v & 0xFF) << 16) | ((v >> 16) & 0xFF);
    case D3DDDIFMT_R5G6B5:
        v = p[0] | (p[1] << 8);
        r = expand((v >> 11) & 31, 5); g = expand((v >> 5) & 63, 6); b = expand(v & 31, 5);
        return 0xFF000000u | (r << 16) | (g << 8) | b;
    case D3DDDIFMT_X1R5G5B5:
    case D3DDDIFMT_A1R5G5B5:
        v = p[0] | (p[1] << 8);
        a = (f == D3DDDIFMT_X1R5G5B5 || (v & 0x8000)) ? 255 : 0;
        r = expand((v >> 10) & 31, 5); g = expand((v >> 5) & 31, 5); b = expand(v & 31, 5);
        return (a << 24) | (r << 16) | (g << 8) | b;
    case D3DDDIFMT_A4R4G4B4:
        v = p[0] | (p[1] << 8);
        a = ((v >> 12) & 15) * 17; r = ((v >> 8) & 15) * 17; g = ((v >> 4) & 15) * 17; b = (v & 15) * 17;
        return (a << 24) | (r << 16) | (g << 8) | b;
    case D3DDDIFMT_A8:
        return (UINT)p[0] << 24;
    case D3DDDIFMT_L8:
        return 0xFF000000u | (p[0] * 0x010101u);
    case D3DDDIFMT_A8L8:
        return ((UINT)p[1] << 24) | (p[0] * 0x010101u);
    default:
        return 0;
    }
}

UINT gma9_pack_color(D3DDDIFORMAT f, D3DCOLOR c)
{
    UINT a = c >> 24, r = (c >> 16) & 255, g = (c >> 8) & 255, b = c & 255;
    switch (f) {
    case D3DDDIFMT_A8R8G8B8: case D3DDDIFMT_X8R8G8B8: return c;
    case D3DDDIFMT_A8B8G8R8: case D3DDDIFMT_X8B8G8R8: return (a << 24) | (b << 16) | (g << 8) | r;
    case D3DDDIFMT_R5G6B5:   return ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3);
    case D3DDDIFMT_X1R5G5B5: return 0x8000u | ((r >> 3) << 10) | ((g >> 3) << 5) | (b >> 3);
    case D3DDDIFMT_A1R5G5B5: return ((a >> 7) << 15) | ((r >> 3) << 10) | ((g >> 3) << 5) | (b >> 3);
    case D3DDDIFMT_A4R4G4B4: return ((a >> 4) << 12) | ((r >> 4) << 8) | ((g >> 4) << 4) | (b >> 4);
    case D3DDDIFMT_A8:       return a;
    case D3DDDIFMT_L8:       return (r * 77 + g * 150 + b * 29) >> 8;
    case D3DDDIFMT_A8L8:     return (a << 8) | ((r * 77 + g * 150 + b * 29) >> 8);
    case D3DDDIFMT_L16:      return ((r * 77 + g * 150 + b * 29) >> 8) * 0x101u;
    default:                 return c;
    }
}

static void write_px(D3DDDIFORMAT f, UINT bytes, BYTE *p, D3DCOLOR c)
{
    UINT v = gma9_pack_color(f, c);
    memcpy(p, &v, bytes);       /* little endian: low bytes first */
}

/* ------------------------------------------------------------------ */
/* Blitter helpers                                                     */
/* ------------------------------------------------------------------ */
/* Splits a subresource's byte offset into a row-aligned base and an x
 * offset in pixels (cube faces can start mid-row). */
static void sub_base(const GMA9_RESOURCE *r, UINT sub, UINT *base, int *xoff)
{
    const GMA9_SUBRES *s = &r->Sub[sub];
    UINT rem = s->Offset % s->Pitch;
    *base = s->Offset - rem;
    *xoff = (int)(rem / r->Fmt->BlockBytes);
}

static UINT br13_depth(const GMA9_RESOURCE *r)
{
    return r->Fmt->BltDepth;
}

static BOOL gpu_ok(const GMA9_RESOURCE *r)
{
    return r && !r->CpuOnly && r->NumAllocs && r->Fmt->BlockDim == 1 && r->Fmt->BltDepth != BLT_NONE;
}

static void emit_src_copy(GMA9_DEVICE *dev, GMA9_RESOURCE *dst, UINT dsub, int dx, int dy,
                          GMA9_RESOURCE *src, UINT ssub, int sx, int sy, int w, int h)
{
    UINT dbase, sbase, cmd;
    int dxo, sxo;
    GMA9_ALLOC *da = gma9_sub_alloc(dst, dsub), *sa = gma9_sub_alloc(src, ssub);

    sub_base(dst, dsub, &dbase, &dxo);
    sub_base(src, ssub, &sbase, &sxo);
    dx += dxo;
    sx += sxo;
    if (!gma9_cmd_space(dev, 8 + 2, 2, 2))
        return;
    gma9_cmd_engine(dev, GMA9_ENGINE_2D);
    cmd = XY_SRC_COPY_BLT_CMD;
    if (dst->Fmt->Bpp == 32)
        cmd |= XY_SRC_COPY_BLT_WRITE_ALPHA | XY_SRC_COPY_BLT_WRITE_RGB;
    gma9_cmd_dword(dev, cmd);
    gma9_cmd_dword(dev, (ROP_COPY << 16) | br13_depth(dst) | dst->Sub[dsub].Pitch);
    gma9_cmd_dword(dev, ((UINT)dy << 16) | (UINT)dx);
    gma9_cmd_dword(dev, ((UINT)(dy + h) << 16) | (UINT)(dx + w));
    gma9_cmd_reloc(dev, da, dbase, TRUE);
    gma9_cmd_dword(dev, ((UINT)sy << 16) | (UINT)sx);
    gma9_cmd_dword(dev, src->Sub[ssub].Pitch);
    gma9_cmd_reloc(dev, sa, sbase, FALSE);
}

HRESULT gma9_ColorFillRect(GMA9_DEVICE *dev, GMA9_RESOURCE *res, UINT sub, const RECT *rc,
                           UINT value, BOOL writeRgb, BOOL writeAlpha)
{
    const GMA9_SUBRES *s;
    RECT r = *rc;

    if (!res || sub >= res->NumSub)
        return E_INVALIDARG;
    s = &res->Sub[sub];
    if (r.left < 0) r.left = 0;
    if (r.top < 0) r.top = 0;
    if (r.right > (LONG)s->Width) r.right = (LONG)s->Width;
    if (r.bottom > (LONG)s->Height) r.bottom = (LONG)s->Height;
    if (r.right <= r.left || r.bottom <= r.top)
        return S_OK;

    if (gpu_ok(res)) {
        UINT base, cmd;
        int xo;
        sub_base(res, sub, &base, &xo);
        if (!gma9_cmd_space(dev, 6 + 2, 1, 1))
            return E_OUTOFMEMORY;
        gma9_cmd_engine(dev, GMA9_ENGINE_2D);
        cmd = XY_COLOR_BLT_CMD;
        if (res->Fmt->Bpp == 32) {
            if (writeRgb)
                cmd |= XY_COLOR_BLT_WRITE_RGB;
            if (writeAlpha)
                cmd |= XY_COLOR_BLT_WRITE_ALPHA;
        }
        gma9_cmd_dword(dev, cmd);
        gma9_cmd_dword(dev, (ROP_PATCOPY << 16) | br13_depth(res) | s->Pitch);
        gma9_cmd_dword(dev, ((UINT)r.top << 16) | (UINT)(r.left + xo));
        gma9_cmd_dword(dev, ((UINT)r.bottom << 16) | (UINT)(r.right + xo));
        gma9_cmd_reloc(dev, gma9_sub_alloc(res, sub), base, TRUE);
        gma9_cmd_dword(dev, value);
        if (res->Type == GMA9_ALLOC_TEXTURE)
            dev->NeedMapFlush = TRUE;
        return S_OK;
    } else {
        /* CPU: system memory or a format the blitter cannot fill */
        BYTE *p;
        UINT bpp = res->Fmt->BlockBytes, mask = 0xFFFFFFFFu;
        int x, y;
        HRESULT hr;
        if (res->Fmt->BlockDim != 1)
            return E_NOTIMPL;
        if (bpp == 4) {
            mask = (writeRgb ? 0x00FFFFFFu : 0) | (writeAlpha ? 0xFF000000u : 0);
        }
        hr = gma9_map_sub(dev, res, sub, FALSE, &p);
        if (FAILED(hr))
            return hr;
        for (y = r.top; y < r.bottom; y++) {
            BYTE *row = p + (UINT)y * s->Pitch + (UINT)r.left * bpp;
            for (x = r.left; x < r.right; x++, row += bpp) {
                if (bpp == 4) {
                    UINT old;
                    memcpy(&old, row, 4);
                    old = (old & ~mask) | (value & mask);
                    memcpy(row, &old, 4);
                } else {
                    memcpy(row, &value, bpp);
                }
            }
        }
        gma9_unmap_sub(dev, res, sub);
        return S_OK;
    }
}

/* ------------------------------------------------------------------ */
/* CPU blit                                                            */
/* ------------------------------------------------------------------ */
/* ------------------------------------------------------------------ */
/* Video formats (0.4.0): YUY2/UYVY/NV12/YV12 plain surfaces           */
/* ------------------------------------------------------------------ */
static BYTE clamp8(int v)
{
    return (BYTE)(v < 0 ? 0 : v > 255 ? 255 : v);
}

/* BT.601, studio range, as the D3D9 reference rasterizer converts */
static D3DCOLOR yuv_to_rgb(int y, int u, int v)
{
    int c = y - 16, d = u - 128, e = v - 128;
    UINT r = clamp8((298 * c + 409 * e + 128) >> 8);
    UINT g = clamp8((298 * c - 100 * d - 208 * e + 128) >> 8);
    UINT b = clamp8((298 * c + 516 * d + 128) >> 8);
    return 0xFF000000u | (r << 16) | (g << 8) | b;
}

static void rgb_to_yuv(D3DCOLOR c, BYTE *y, BYTE *u, BYTE *v)
{
    int r = (c >> 16) & 255, g = (c >> 8) & 255, b = c & 255;
    *y = clamp8(((66 * r + 129 * g + 25 * b + 128) >> 8) + 16);
    *u = clamp8(((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128);
    *v = clamp8(((112 * r - 94 * g - 18 * b + 128) >> 8) + 128);
}

/* One pixel of a video surface. base is the start of the surface (the Y
 * plane for planar formats); h is its height in rows. */
static D3DCOLOR yuv_read(D3DDDIFORMAT f, const BYTE *base, UINT pitch, UINT h, UINT x, UINT y)
{
    const BYTE *p;
    if (f == GMA9FMT_YUY2) {
        p = base + (size_t)y * pitch + (x & ~1u) * 2;
        return yuv_to_rgb(p[(x & 1) * 2], p[1], p[3]);
    }
    if (f == GMA9FMT_UYVY) {
        p = base + (size_t)y * pitch + (x & ~1u) * 2;
        return yuv_to_rgb(p[1 + (x & 1) * 2], p[0], p[2]);
    }
    if (f == GMA9FMT_NV12) {
        const BYTE *uv = base + (size_t)h * pitch + (size_t)(y / 2) * pitch + (x & ~1u);
        return yuv_to_rgb(base[(size_t)y * pitch + x], uv[0], uv[1]);
    }
    {   /* YV12: Y, then V (pitch/2), then U (pitch/2) */
        UINT cp = pitch / 2;
        const BYTE *vp = base + (size_t)h * pitch;
        const BYTE *up = vp + (size_t)((h + 1) / 2) * cp;
        size_t o = (size_t)(y / 2) * cp + x / 2;
        return yuv_to_rgb(base[(size_t)y * pitch + x], up[o], vp[o]);
    }
}

/* Fill a rectangle of a video surface with one colour (EVR clears its
 * surfaces to black before the first frame). */
static HRESULT yuv_fill(GMA9_DEVICE *dev, GMA9_RESOURCE *r, UINT sub, const RECT *rc, D3DCOLOR c)
{
    const GMA9_SUBRES *s = &r->Sub[sub];
    BYTE *base, Y, U, V;
    UINT x, y, x0, y0, x1, y1;
    HRESULT hr;

    x0 = rc->left < 0 ? 0 : (UINT)rc->left;
    y0 = rc->top < 0 ? 0 : (UINT)rc->top;
    x1 = (UINT)rc->right > s->Width ? s->Width : (UINT)rc->right;
    y1 = (UINT)rc->bottom > s->Height ? s->Height : (UINT)rc->bottom;
    if (x1 <= x0 || y1 <= y0)
        return S_OK;
    hr = gma9_map_sub(dev, r, sub, FALSE, &base);
    if (FAILED(hr))
        return hr;
    rgb_to_yuv(c, &Y, &U, &V);
    for (y = y0; y < y1; y++) {
        BYTE *row = base + (size_t)y * s->Pitch;
        for (x = x0; x < x1; x++) {
            if (r->Format == GMA9FMT_YUY2) {
                BYTE *p = row + (x & ~1u) * 2;
                p[(x & 1) * 2] = Y; p[1] = U; p[3] = V;
            } else if (r->Format == GMA9FMT_UYVY) {
                BYTE *p = row + (x & ~1u) * 2;
                p[1 + (x & 1) * 2] = Y; p[0] = U; p[2] = V;
            } else {
                row[x] = Y;
            }
        }
    }
    if (r->Format == GMA9FMT_NV12) {
        BYTE *uv = base + (size_t)s->Height * s->Pitch;
        for (y = y0 / 2; y < (y1 + 1) / 2; y++)
            for (x = x0 & ~1u; x < x1; x += 2) {
                uv[(size_t)y * s->Pitch + x] = U;
                uv[(size_t)y * s->Pitch + x + 1] = V;
            }
    } else if (r->Format == GMA9FMT_YV12) {
        UINT cp = s->Pitch / 2;
        BYTE *vp = base + (size_t)s->Height * s->Pitch;
        BYTE *up = vp + (size_t)((s->Height + 1) / 2) * cp;
        for (y = y0 / 2; y < (y1 + 1) / 2; y++)
            for (x = x0 / 2; x < (x1 + 1) / 2; x++) {
                vp[(size_t)y * cp + x] = V;
                up[(size_t)y * cp + x] = U;
            }
    }
    gma9_unmap_sub(dev, r, sub);
    return S_OK;
}

static void write_px(D3DDDIFORMAT f, UINT bytes, BYTE *p, D3DCOLOR c);

/* Video surface -> RGB (StretchRect from the decoder's surface to the
 * render target), nearest sampling; or a same-format copy. */
static HRESULT yuv_blt(GMA9_DEVICE *dev, GMA9_RESOURCE *src, UINT ssub, const RECT *sr,
                       GMA9_RESOURCE *dst, UINT dsub, const RECT *dr, const D3DDDI_BLTFLAGS *fl)
{
    const GMA9_SUBRES *ss = &src->Sub[ssub], *ds = &dst->Sub[dsub];
    int sw = sr->right - sr->left, sh = sr->bottom - sr->top;
    int dw = dr->right - dr->left, dh = dr->bottom - dr->top;
    BYTE *sp = NULL, *dp = NULL;
    UINT db = dst->Fmt->BlockBytes;
    int x, y;
    HRESULT hr;

    if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0 || src == dst)
        return S_OK;
    if (sr->left < 0 || sr->top < 0 || (UINT)sr->right > ss->Width || (UINT)sr->bottom > ss->Height ||
        dr->left < 0 || dr->top < 0 || (UINT)dr->right > ds->Width || (UINT)dr->bottom > ds->Height)
        return E_INVALIDARG;
    if (src->Format == dst->Format) {
        /* whole planes are copied: video surfaces are copied whole */
        UINT rows = ss->Height + (GMA9_IS_PLANAR(src->Format) ? (ss->Height + 1) / 2 : 0);
        UINT bytes = gma9_format_bytes_per_row(src->Fmt, ss->Width), i;
        hr = gma9_map_sub(dev, src, ssub, TRUE, &sp);
        if (FAILED(hr))
            return hr;
        hr = gma9_map_sub(dev, dst, dsub, FALSE, &dp);
        if (FAILED(hr)) {
            gma9_unmap_sub(dev, src, ssub);
            return hr;
        }
        if (ss->Width == ds->Width && ss->Height == ds->Height) {
            for (i = 0; i < rows; i++) {
                UINT sb = (GMA9_IS_PLANAR(src->Format) && i >= ss->Height && src->Format == GMA9FMT_YV12) ? bytes / 2 : bytes;
                UINT sp2 = (src->Format == GMA9FMT_YV12 && i >= ss->Height) ? ss->Pitch / 2 : ss->Pitch;
                UINT dp2 = (src->Format == GMA9FMT_YV12 && i >= ss->Height) ? ds->Pitch / 2 : ds->Pitch;
                if (src->Format == GMA9FMT_YV12 && i >= ss->Height) {
                    /* two half-pitch chroma planes: copy them row by row */
                    UINT k = i - ss->Height;
                    const BYTE *s0 = sp + (size_t)ss->Height * ss->Pitch;
                    BYTE *d0 = dp + (size_t)ds->Height * ds->Pitch;
                    memcpy(d0 + (size_t)k * dp2, s0 + (size_t)k * sp2, sb);
                    memcpy(d0 + (size_t)((ds->Height + 1) / 2) * dp2 + (size_t)k * dp2,
                           s0 + (size_t)((ss->Height + 1) / 2) * sp2 + (size_t)k * sp2, sb);
                } else {
                    memcpy(dp + (size_t)i * ds->Pitch, sp + (size_t)i * ss->Pitch, sb);
                }
            }
        }
        gma9_unmap_sub(dev, dst, dsub);
        gma9_unmap_sub(dev, src, ssub);
        return S_OK;
    }
    if (!fmt_convertible(dst->Format))
        return E_NOTIMPL;
    hr = gma9_map_sub(dev, src, ssub, TRUE, &sp);
    if (FAILED(hr))
        return hr;
    hr = gma9_map_sub(dev, dst, dsub, FALSE, &dp);
    if (FAILED(hr)) {
        gma9_unmap_sub(dev, src, ssub);
        return hr;
    }
    for (y = 0; y < dh; y++) {
        int syy = (int)(((LONGLONG)y * sh * 2 + sh) / (dh * 2));
        BYTE *drow = dp + (size_t)(dr->top + y) * ds->Pitch + (size_t)dr->left * db;
        if (fl->MirrorUpDown)
            syy = sh - 1 - syy;
        for (x = 0; x < dw; x++, drow += db) {
            int sxx = (int)(((LONGLONG)x * sw * 2 + sw) / (dw * 2));
            if (fl->MirrorLeftRight)
                sxx = sw - 1 - sxx;
            write_px(dst->Format, db, drow,
                     yuv_read(src->Format, sp, ss->Pitch, ss->Height,
                              (UINT)(sr->left + sxx), (UINT)(sr->top + syy)));
        }
    }
    gma9_unmap_sub(dev, dst, dsub);
    gma9_unmap_sub(dev, src, ssub);
    if (dst->Type == GMA9_ALLOC_TEXTURE)
        dev->NeedMapFlush = TRUE;
    return S_OK;
}

static HRESULT cpu_blt(GMA9_DEVICE *dev, GMA9_RESOURCE *src, UINT ssub, const RECT *sr,
                       GMA9_RESOURCE *dst, UINT dsub, const RECT *dr, const D3DDDI_BLTFLAGS *fl,
                       UINT colorKey)
{
    BYTE *sp = NULL, *dp = NULL;
    const GMA9_SUBRES *ss = &src->Sub[ssub], *ds = &dst->Sub[dsub];
    const GMA9_FORMATINFO *sf = src->Fmt, *df = dst->Fmt;
    int sw = sr->right - sr->left, sh = sr->bottom - sr->top;
    int dw = dr->right - dr->left, dh = dr->bottom - dr->top;
    int x, y;
    BOOL same = (src->Format == dst->Format) ||
                (sf->BlockBytes == df->BlockBytes && sf->BlockDim == df->BlockDim &&
                 !fmt_convertible(src->Format) && !fmt_convertible(dst->Format));
    BOOL simple = same && sw == dw && sh == dh && !fl->MirrorLeftRight && !fl->MirrorUpDown &&
                  !fl->SrcColorKey && !fl->DstColorKey;
    BOOL aliased = (src == dst && ssub == dsub);
    BYTE *tmp = NULL;
    HRESULT hr;

    if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0)
        return S_OK;
    if (!simple && (!fmt_convertible(src->Format) || !fmt_convertible(dst->Format))) {
        GMA9_LOG_ONCE(("Blt: unsupported CPU conversion %u -> %u", (UINT)src->Format, (UINT)dst->Format));
        return E_NOTIMPL;
    }

    hr = gma9_map_sub(dev, src, ssub, !aliased, &sp);
    if (FAILED(hr))
        return hr;
    if (aliased) {
        dp = sp;
    } else {
        hr = gma9_map_sub(dev, dst, dsub, FALSE, &dp);
        if (FAILED(hr)) {
            gma9_unmap_sub(dev, src, ssub);
            return hr;
        }
    }

    if (simple) {
        /* row copy, in block units for DXTn */
        UINT rows = gma9_format_rows(sf, (UINT)sh);
        UINT rowBytes = gma9_format_bytes_per_row(sf, (UINT)sw);
        UINT sx = (UINT)sr->left / sf->BlockDim * sf->BlockBytes, sy = (UINT)sr->top / sf->BlockDim;
        UINT dx = (UINT)dr->left / df->BlockDim * df->BlockBytes, dy = (UINT)dr->top / df->BlockDim;
        UINT i;
        if (aliased && dy > sy) {
            for (i = rows; i-- > 0;)
                memmove(dp + (dy + i) * ds->Pitch + dx, sp + (sy + i) * ss->Pitch + sx, rowBytes);
        } else {
            for (i = 0; i < rows; i++)
                memmove(dp + (dy + i) * ds->Pitch + dx, sp + (sy + i) * ss->Pitch + sx, rowBytes);
        }
    } else {
        UINT sb = sf->BlockBytes, db = df->BlockBytes;
        UINT keyNative = colorKey;
        const BYTE *srcBase = sp;
        UINT srcPitch = ss->Pitch;
        if (aliased) {
            /* stretch within one surface: work from a copy of the source */
            UINT n;
            srcPitch = (UINT)sw * sb;
            tmp = (BYTE *)malloc(srcPitch * (UINT)sh);
            if (!tmp) {
                hr = E_OUTOFMEMORY;
                goto done;
            }
            for (n = 0; n < (UINT)sh; n++)
                memcpy(tmp + n * srcPitch, sp + ((UINT)sr->top + n) * ss->Pitch + (UINT)sr->left * sb, srcPitch);
            srcBase = tmp;
        }
        for (y = 0; y < dh; y++) {
            int syy = (int)(((LONGLONG)y * sh * 2 + sh) / (dh * 2));   /* nearest, centre sampled */
            const BYTE *srow;
            BYTE *drow = dp + ((UINT)(dr->top + y)) * ds->Pitch + (UINT)dr->left * db;
            if (fl->MirrorUpDown)
                syy = sh - 1 - syy;
            srow = aliased ? srcBase + (UINT)syy * srcPitch
                           : srcBase + ((UINT)(sr->top + syy)) * srcPitch + (UINT)sr->left * sb;
            for (x = 0; x < dw; x++, drow += db) {
                int sxx = (int)(((LONGLONG)x * sw * 2 + sw) / (dw * 2));
                const BYTE *spx;
                D3DCOLOR c;
                if (fl->MirrorLeftRight)
                    sxx = sw - 1 - sxx;
                spx = srow + (UINT)sxx * sb;
                if (fl->SrcColorKey) {
                    UINT v = 0;
                    memcpy(&v, spx, sb);
                    if (v == keyNative)
                        continue;
                }
                if (fl->DstColorKey) {
                    UINT v = 0;
                    memcpy(&v, drow, db);
                    if (v != keyNative)
                        continue;
                }
                if (same) {
                    memcpy(drow, spx, db);
                } else {
                    c = read_px(src->Format, spx);
                    write_px(dst->Format, db, drow, c);
                }
            }
        }
        /* TODO: Flags.Linear asks for a filtered stretch; nearest is used. */
    }
    hr = S_OK;
done:
    free(tmp);
    if (!aliased)
        gma9_unmap_sub(dev, dst, dsub);
    gma9_unmap_sub(dev, src, ssub);
    return hr;
}

/* GPU copy that handles overlap within one surface. */
static void gpu_copy(GMA9_DEVICE *dev, GMA9_RESOURCE *src, UINT ssub, const RECT *sr,
                     GMA9_RESOURCE *dst, UINT dsub, int dx, int dy)
{
    int w = sr->right - sr->left, h = sr->bottom - sr->top;
    int sx = sr->left, sy = sr->top;
    BOOL overlap = (src == dst && ssub == dsub &&
                    dx < sx + w && sx < dx + w && dy < sy + h && sy < dy + h);

    if (!overlap) {
        emit_src_copy(dev, dst, dsub, dx, dy, src, ssub, sx, sy, w, h);
        return;
    }
    /* The blitter copies top-to-bottom, left-to-right with no overlap
     * handling, so move the rectangle in pieces that never read what an
     * earlier piece wrote. UNTESTED */
    if (dy != sy) {
        int band = dy > sy ? dy - sy : sy - dy, y;
        if (dy > sy) {
            for (y = h; y > 0; y -= band) {
                int bh = GMA9_MIN(band, y);
                emit_src_copy(dev, dst, dsub, dx, dy + y - bh, src, ssub, sx, sy + y - bh, w, bh);
                gma9_cmd_flush_caches(dev, FALSE);
            }
        } else {
            for (y = 0; y < h; y += band) {
                int bh = GMA9_MIN(band, h - y);
                emit_src_copy(dev, dst, dsub, dx, dy + y, src, ssub, sx, sy + y, w, bh);
                gma9_cmd_flush_caches(dev, FALSE);
            }
        }
    } else {
        int strip = dx > sx ? dx - sx : sx - dx, x;
        if (dx > sx) {
            for (x = w; x > 0; x -= strip) {
                int bw = GMA9_MIN(strip, x);
                emit_src_copy(dev, dst, dsub, dx + x - bw, dy, src, ssub, sx + x - bw, sy, bw, h);
                gma9_cmd_flush_caches(dev, FALSE);
            }
        } else {
            for (x = 0; x < w; x += strip) {
                int bw = GMA9_MIN(strip, w - x);
                emit_src_copy(dev, dst, dsub, dx + x, dy, src, ssub, sx + x, sy, bw, h);
                gma9_cmd_flush_caches(dev, FALSE);
            }
        }
    }
}

static BOOL formats_gpu_copyable(const GMA9_RESOURCE *s, const GMA9_RESOURCE *d)
{
    if (s->Format == d->Format)
        return TRUE;
    if (s->Fmt->Bpp != d->Fmt->Bpp)
        return FALSE;
    /* the alpha/X variants of one layout differ only in the alpha byte */
    if ((s->Format == D3DDDIFMT_A8R8G8B8 || s->Format == D3DDDIFMT_X8R8G8B8) &&
        (d->Format == D3DDDIFMT_A8R8G8B8 || d->Format == D3DDDIFMT_X8R8G8B8))
        return TRUE;
    if ((s->Format == D3DDDIFMT_A1R5G5B5 || s->Format == D3DDDIFMT_X1R5G5B5) &&
        (d->Format == D3DDDIFMT_A1R5G5B5 || d->Format == D3DDDIFMT_X1R5G5B5))
        return TRUE;
    return FALSE;
}

HRESULT APIENTRY gma9_Blt(HANDLE hDevice, CONST D3DDDIARG_BLT *p)
{
    GMA9_DEVICE *dev = GMA9_DEV(hDevice);
    GMA9_RESOURCE *src = GMA9_RES(p->hSrcResource), *dst = GMA9_RES(p->hDstResource);
    int sw, sh, dw, dh;

    if (!src || !dst || p->SrcSubResourceIndex >= src->NumSub || p->DstSubResourceIndex >= dst->NumSub)
        return E_INVALIDARG;
    sw = p->SrcRect.right - p->SrcRect.left;
    sh = p->SrcRect.bottom - p->SrcRect.top;
    dw = p->DstRect.right - p->DstRect.left;
    dh = p->DstRect.bottom - p->DstRect.top;
    if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0)
        return S_OK;

    if (gpu_ok(src) && gpu_ok(dst) && sw == dw && sh == dh &&
        !p->Flags.MirrorLeftRight && !p->Flags.MirrorUpDown && !p->Flags.SrcColorKey &&
        !p->Flags.DstColorKey && !p->Flags.Rotate && formats_gpu_copyable(src, dst)) {
        gpu_copy(dev, src, p->SrcSubResourceIndex, &p->SrcRect, dst, p->DstSubResourceIndex,
                 p->DstRect.left, p->DstRect.top);
        /* X8 -> A8: the copied X byte is undefined, D3D wants opaque alpha */
        if (dst->Format == D3DDDIFMT_A8R8G8B8 && src->Format == D3DDDIFMT_X8R8G8B8)
            gma9_ColorFillRect(dev, dst, p->DstSubResourceIndex, &p->DstRect, 0xFF000000u, FALSE, TRUE);
        if (dst->Type == GMA9_ALLOC_TEXTURE)
            dev->NeedMapFlush = TRUE;
        return S_OK;
    }
    if (p->Flags.Rotate)
        GMA9_LOG_ONCE(("Blt: Rotate flag ignored"));
    if (GMA9_IS_YUV(src->Format))
        return yuv_blt(dev, src, p->SrcSubResourceIndex, &p->SrcRect, dst, p->DstSubResourceIndex,
                       &p->DstRect, &p->Flags);
    return cpu_blt(dev, src, p->SrcSubResourceIndex, &p->SrcRect, dst, p->DstSubResourceIndex,
                   &p->DstRect, &p->Flags, p->ColorKey);
}

HRESULT APIENTRY gma9_ColorFill(HANDLE hDevice, CONST D3DDDIARG_COLORFILL *p)
{
    GMA9_DEVICE *dev = GMA9_DEV(hDevice);
    GMA9_RESOURCE *r = GMA9_RES(p->hResource);
    if (!r)
        return E_INVALIDARG;
    if (GMA9_IS_YUV(r->Format))
        return yuv_fill(dev, r, p->SubResourceIndex, &p->DstRect, p->Color);
    if (!fmt_convertible(r->Format)) {
        GMA9_LOG_ONCE(("ColorFill: format %u not fillable", (UINT)r->Format));
        return E_NOTIMPL;
    }
    return gma9_ColorFillRect(dev, r, p->SubResourceIndex, &p->DstRect,
                              gma9_pack_color(r->Format, p->Color), TRUE, TRUE);
}

/* D3D9 D24S8 keeps depth in bits 31:8; Gen3 keeps it in 23:0 with the
 * stencil byte on top. UNTESTED: whether DepthFill's native value is in
 * D3D's or the hardware's layout. */
static UINT depth_native_to_hw(D3DDDIFORMAT f, UINT v)
{
    if (f == D3DDDIFMT_D24S8 || f == D3DDDIFMT_D24X8)
        return (v >> 8) | (v << 24);
    return v;
}

HRESULT APIENTRY gma9_DepthFill(HANDLE hDevice, CONST D3DDDIARG_DEPTHFILL *p)
{
    GMA9_DEVICE *dev = GMA9_DEV(hDevice);
    GMA9_RESOURCE *r = GMA9_RES(p->hResource);
    if (!r)
        return E_INVALIDARG;
    return gma9_ColorFillRect(dev, r, p->SubResourceIndex, &p->DstRect,
                              depth_native_to_hw(r->Format, p->Depth), TRUE, TRUE);
}

static BOOL intersect(RECT *a, const RECT *b)
{
    if (a->left < b->left) a->left = b->left;
    if (a->top < b->top) a->top = b->top;
    if (a->right > b->right) a->right = b->right;
    if (a->bottom > b->bottom) a->bottom = b->bottom;
    return a->right > a->left && a->bottom > a->top;
}

HRESULT APIENTRY gma9_Clear(HANDLE hDevice, CONST D3DDDIARG_CLEAR *p, UINT NumRect, CONST RECT *pRect)
{
    GMA9_DEVICE *dev = GMA9_DEV(hDevice);
    RECT clip, one;
    UINT i, n = NumRect ? NumRect : 1;
    UINT zval = 0;
    BOOL zrgb = FALSE, zalpha = FALSE;

    clip.left = (LONG)dev->Vp.X;
    clip.top = (LONG)dev->Vp.Y;
    clip.right = (LONG)(dev->Vp.X + dev->Vp.Width);
    clip.bottom = (LONG)(dev->Vp.Y + dev->Vp.Height);
    if (dev->Rs[D3DDDIRS_SCISSORTESTENABLE])
        intersect(&clip, &dev->Scissor);

    if ((p->Flags & (D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL)) && dev->Ds) {
        float z = p->FillDepth < 0.0f ? 0.0f : (p->FillDepth > 1.0f ? 1.0f : p->FillDepth);
        if (dev->Ds->Fmt->Bpp == 16) {
            zval = (UINT)(z * 65535.0f + 0.5f);
            zrgb = (p->Flags & D3DCLEAR_ZBUFFER) != 0;
            zalpha = zrgb;
        } else {
            zval = ((UINT)((double)z * 16777215.0 + 0.5) & 0xFFFFFFu) | ((p->FillStencil & 0xFF) << 24);
            zrgb = (p->Flags & D3DCLEAR_ZBUFFER) != 0;
            /* D24X8: the X byte may as well be written with the depth */
            zalpha = (p->Flags & D3DCLEAR_STENCIL) != 0 || dev->Ds->Format == D3DDDIFMT_D24X8;
        }
    }

    for (i = 0; i < n; i++) {
        one = NumRect ? pRect[i] : clip;
        if (!intersect(&one, &clip))
            continue;
        if ((p->Flags & D3DCLEAR_TARGET) && dev->Rt)
            gma9_ColorFillRect(dev, dev->Rt, dev->RtSub, &one,
                               gma9_pack_color(dev->Rt->Format, p->FillColor), TRUE, TRUE);
        if ((zrgb || zalpha) && dev->Ds)
            gma9_ColorFillRect(dev, dev->Ds, 0, &one, zval, zrgb, zalpha);
    }
    return S_OK;
}

/* ------------------------------------------------------------------ */
/* Buffer / texture / volume copies (UpdateSurface, UpdateTexture)     */
/* ------------------------------------------------------------------ */
HRESULT APIENTRY gma9_BufBlt(HANDLE hDevice, CONST D3DDDIARG_BUFFERBLT *p)
{
    GMA9_DEVICE *dev = GMA9_DEV(hDevice);
    GMA9_RESOURCE *src = GMA9_RES(p->hSrcResource), *dst = GMA9_RES(p->hDstResource);
    BYTE *sp, *dp;
    HRESULT hr;

    if (!src || !dst)
        return E_INVALIDARG;
    hr = gma9_map_sub(dev, src, 0, TRUE, &sp);
    if (FAILED(hr))
        return hr;
    hr = gma9_map_sub(dev, dst, 0, FALSE, &dp);
    if (SUCCEEDED(hr)) {
        memmove(dp + p->Offset, sp + p->SrcRange.Offset, p->SrcRange.Size);
        gma9_unmap_sub(dev, dst, 0);
    }
    gma9_unmap_sub(dev, src, 0);
    return hr;
}

HRESULT APIENTRY gma9_TexBlt(HANDLE hDevice, CONST D3DDDIARG_TEXBLT *p)
{
    GMA9_DEVICE *dev = GMA9_DEV(hDevice);
    GMA9_RESOURCE *src = GMA9_RES(p->hSrcResource), *dst = GMA9_RES(p->hDstResource);
    D3DDDI_BLTFLAGS fl;
    UINT sl, dl, levels;
    HRESULT hr = S_OK;

    if (!src || !dst)
        return E_INVALIDARG;
    fl.Value = 0;
    /* The source may have more levels than the destination: matching
     * starts at the level whose size equals the destination's top level. */
    sl = 0;
    while (sl + 1 < src->MipLevels && (src->Sub[sl].Width > dst->Sub[0].Width ||
                                       src->Sub[sl].Height > dst->Sub[0].Height))
        sl++;
    levels = GMA9_MIN(src->MipLevels - sl, dst->MipLevels);
    for (dl = 0; dl < levels && SUCCEEDED(hr); dl++, sl++) {
        UINT ss = p->CubeMapFace * src->MipLevels + sl;
        UINT ds = p->CubeMapFace * dst->MipLevels + dl;
        RECT sr, dr;
        UINT sh = dl, w, h;
        if (ss >= src->NumSub || ds >= dst->NumSub)
            break;
        /* scale the rectangle down per level, keeping blocks whole */
        sr.left = p->SrcRect.left >> sh;
        sr.top = p->SrcRect.top >> sh;
        sr.right = GMA9_MAX((p->SrcRect.right + (1 << sh) - 1) >> sh, sr.left + 1);
        sr.bottom = GMA9_MAX((p->SrcRect.bottom + (1 << sh) - 1) >> sh, sr.top + 1);
        if (sr.right > (LONG)src->Sub[ss].Width) sr.right = (LONG)src->Sub[ss].Width;
        if (sr.bottom > (LONG)src->Sub[ss].Height) sr.bottom = (LONG)src->Sub[ss].Height;
        w = (UINT)(sr.right - sr.left);
        h = (UINT)(sr.bottom - sr.top);
        dr.left = p->DstPoint.x >> sh;
        dr.top = p->DstPoint.y >> sh;
        dr.right = dr.left + (LONG)w;
        dr.bottom = dr.top + (LONG)h;
        if (dr.right > (LONG)dst->Sub[ds].Width) dr.right = (LONG)dst->Sub[ds].Width;
        if (dr.bottom > (LONG)dst->Sub[ds].Height) dr.bottom = (LONG)dst->Sub[ds].Height;
        sr.right = sr.left + (dr.right - dr.left);
        sr.bottom = sr.top + (dr.bottom - dr.top);
        if (dr.right <= dr.left || dr.bottom <= dr.top)
            continue;
        if (gpu_ok(src) && gpu_ok(dst) && formats_gpu_copyable(src, dst))
            gpu_copy(dev, src, ss, &sr, dst, ds, dr.left, dr.top);
        else
            hr = cpu_blt(dev, src, ss, &sr, dst, ds, &dr, &fl, 0);
    }
    if (dst->Type == GMA9_ALLOC_TEXTURE)
        dev->NeedMapFlush = TRUE;
    return hr;
}

HRESULT APIENTRY gma9_VolBlt(HANDLE hDevice, CONST D3DDDIARG_VOLUMEBLT *p)
{
    GMA9_DEVICE *dev = GMA9_DEV(hDevice);
    GMA9_RESOURCE *src = GMA9_RES(p->hSrcResource), *dst = GMA9_RES(p->hDstResource);
    const GMA9_SUBRES *ss, *ds;
    BYTE *sp, *dp;
    UINT z, y, rowBytes, rows;
    HRESULT hr;

    if (!src || !dst)
        return E_INVALIDARG;
    ss = &src->Sub[0];
    ds = &dst->Sub[0];
    rowBytes = gma9_format_bytes_per_row(src->Fmt, p->SrcBox.Right - p->SrcBox.Left);
    rows = gma9_format_rows(src->Fmt, p->SrcBox.Bottom - p->SrcBox.Top);
    hr = gma9_map_sub(dev, src, 0, TRUE, &sp);
    if (FAILED(hr))
        return hr;
    hr = gma9_map_sub(dev, dst, 0, FALSE, &dp);
    if (SUCCEEDED(hr)) {
        for (z = 0; z < p->SrcBox.Back - p->SrcBox.Front; z++)
            for (y = 0; y < rows; y++)
                memcpy(dp + (p->DstZ + z) * ds->SlicePitch +
                            (p->DstY / dst->Fmt->BlockDim + y) * ds->Pitch +
                            p->DstX / dst->Fmt->BlockDim * dst->Fmt->BlockBytes,
                       sp + (p->SrcBox.Front + z) * ss->SlicePitch +
                            (p->SrcBox.Top / src->Fmt->BlockDim + y) * ss->Pitch +
                            p->SrcBox.Left / src->Fmt->BlockDim * src->Fmt->BlockBytes,
                       rowBytes);
        gma9_unmap_sub(dev, dst, 0);
    }
    gma9_unmap_sub(dev, src, 0);
    if (dst->Type == GMA9_ALLOC_TEXTURE)
        dev->NeedMapFlush = TRUE;
    return hr;
}

/* ------------------------------------------------------------------ */
/* Autogen mipmaps: 2x2 box filter on the CPU                          */
/* ------------------------------------------------------------------ */
HRESULT APIENTRY gma9_GenerateMipSubLevels(HANDLE hDevice, CONST D3DDDIARG_GENERATEMIPSUBLEVELS *p)
{
    GMA9_DEVICE *dev = GMA9_DEV(hDevice);
    GMA9_RESOURCE *r = GMA9_RES(p->hResource);
    UINT face, l;

    if (!r)
        return E_INVALIDARG;
    if (!fmt_convertible(r->Format) || r->Flags.Volume) {
        GMA9_LOG_ONCE(("GenerateMipSubLevels: format %u not supported", (UINT)r->Format));
        return S_OK;
    }
    for (face = 0; face < r->Faces; face++) {
        for (l = 1; l < r->MipLevels; l++) {
            UINT si = face * r->MipLevels + l - 1, di = si + 1, x, y, bpp = r->Fmt->BlockBytes;
            const GMA9_SUBRES *s = &r->Sub[si], *d = &r->Sub[di];
            BYTE *sp, *dp;
            if (FAILED(gma9_map_sub(dev, r, si, FALSE, &sp)))
                return E_FAIL;
            if (FAILED(gma9_map_sub(dev, r, di, FALSE, &dp))) {
                gma9_unmap_sub(dev, r, si);
                return E_FAIL;
            }
            for (y = 0; y < d->Height; y++) {
                UINT y0 = GMA9_MIN(y * 2, s->Height - 1), y1 = GMA9_MIN(y * 2 + 1, s->Height - 1);
                for (x = 0; x < d->Width; x++) {
                    UINT x0 = GMA9_MIN(x * 2, s->Width - 1), x1 = GMA9_MIN(x * 2 + 1, s->Width - 1);
                    D3DCOLOR c[4];
                    UINT sum[4] = { 0, 0, 0, 0 }, k, ch, out = 0;
                    c[0] = read_px(r->Format, sp + y0 * s->Pitch + x0 * bpp);
                    c[1] = read_px(r->Format, sp + y0 * s->Pitch + x1 * bpp);
                    c[2] = read_px(r->Format, sp + y1 * s->Pitch + x0 * bpp);
                    c[3] = read_px(r->Format, sp + y1 * s->Pitch + x1 * bpp);
                    for (k = 0; k < 4; k++)
                        for (ch = 0; ch < 4; ch++)
                            sum[ch] += (c[k] >> (ch * 8)) & 255;
                    for (ch = 0; ch < 4; ch++)
                        out |= ((sum[ch] + 2) >> 2) << (ch * 8);
                    write_px(r->Format, bpp, dp + y * d->Pitch + x * bpp, out);
                }
            }
            gma9_unmap_sub(dev, r, di);
            gma9_unmap_sub(dev, r, si);
        }
    }
    (void)p->Filter;
    return S_OK;
}

/* ------------------------------------------------------------------ */
/* Present                                                             */
/* ------------------------------------------------------------------ */
HRESULT APIENTRY gma9_Present(HANDLE hDevice, CONST D3DDDIARG_PRESENT *p)
{
    GMA9_DEVICE *dev = GMA9_DEV(hDevice);
    GMA9_RESOURCE *src = GMA9_RES(p->hSrcResource), *dst = GMA9_RES(p->hDstResource);
    D3DDDICB_PRESENT pr;
    HRESULT hr;

    if (!src || p->SrcSubResourceIndex >= src->NumSub)
        return E_INVALIDARG;
    if (src->CpuOnly) {
        /* The KMD can only present from video memory. */
        GMA9_LOG_ONCE(("Present from a system memory surface is not supported"));
        return E_INVALIDARG;
    }
    /* Everything rendered so far must be queued before the present. */
    hr = gma9_cmd_flush(dev);
    if (FAILED(hr))
        return hr;

    memset(&pr, 0, sizeof(pr));
    pr.hSrcAllocation = gma9_sub_alloc(src, p->SrcSubResourceIndex)->hAlloc;
    if (dst && !dst->CpuOnly && p->DstSubResourceIndex < dst->NumSub)
        pr.hDstAllocation = gma9_sub_alloc(dst, p->DstSubResourceIndex)->hAlloc;
    pr.hContext = dev->hContext;
    hr = dev->Cb.pfnPresentCb(dev->hRTDevice, &pr);
    if (FAILED(hr))
        gma9_log("pfnPresentCb failed 0x%08x: flags 0x%x interval %u src fmt %u %ux%u type %u primary %u "
                 "vidpn %u sub %u, dst %s fmt %u type %u",
                 (UINT)hr, p->Flags.Value, (UINT)p->FlipInterval, (UINT)src->Format, src->Width,
                 src->Height, src->Type, (UINT)src->Flags.Primary, src->VidPnSourceId,
                 p->SrcSubResourceIndex, dst ? "yes" : "none", dst ? (UINT)dst->Format : 0,
                 dst ? dst->Type : 0);
    return hr;
}
