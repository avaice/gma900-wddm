/*
 * umd_device.c - CreateDevice / DestroyDevice, the device function table,
 * Flush, event queries, display mode and the DDIs this driver does not
 * implement.
 *
 * Every entry of D3DDDI_DEVICEFUNCS is filled: the runtime calls some of
 * them without checking the caps, and a NULL entry would crash it.
 *
 * Copyright (c) 2026 the gma9 authors. MIT license (see LICENSE).
 */
#include "gma9umd.h"
#include <stdio.h>
#include "i915_reg.h"

#define GMA9_STUB_SLOTS 224

/* ------------------------------------------------------------------ */
/* Stubs                                                               */
/* ------------------------------------------------------------------ */
/* All entries with two pointer-sized arguments share these. On x86
 * stdcall the callee pops 8 bytes for any (HANDLE, pointer/handle) pair,
 * so the cast to each PFND3DDDI_* type is ABI safe. */
static HRESULT APIENTRY stub_notimpl(HANDLE hDevice, void *p)
{
    (void)hDevice; (void)p;
    return E_NOTIMPL;
}

static HRESULT APIENTRY stub_ok(HANDLE hDevice, void *p)
{
    (void)hDevice; (void)p;
    return S_OK;
}

/* One stub per table slot, so the log says which unimplemented DDI the
 * runtime called (slot = index of the pointer in D3DDDI_DEVICEFUNCS, Win7
 * d3dumddi.h order). Every slot left at a stub takes (HANDLE, pointer), as
 * above. */
static void stub_report(UINT slot)
{
    static unsigned char seen[GMA9_STUB_SLOTS];  /* a race only repeats a line */
    if (slot < GMA9_STUB_SLOTS && !seen[slot]) {
        seen[slot] = 1;
        gma9_log("unimplemented DDI slot %u called (E_NOTIMPL)", slot);
    }
}
#define GMA9_STUB(n) static HRESULT APIENTRY stub_##n(HANDLE h, void *p) \
    { (void)h; (void)p; stub_report(n); return E_NOTIMPL; }
GMA9_STUB(0) GMA9_STUB(1) GMA9_STUB(2) GMA9_STUB(3) GMA9_STUB(4) GMA9_STUB(5) GMA9_STUB(6) GMA9_STUB(7)
GMA9_STUB(8) GMA9_STUB(9) GMA9_STUB(10) GMA9_STUB(11) GMA9_STUB(12) GMA9_STUB(13) GMA9_STUB(14) GMA9_STUB(15)
GMA9_STUB(16) GMA9_STUB(17) GMA9_STUB(18) GMA9_STUB(19) GMA9_STUB(20) GMA9_STUB(21) GMA9_STUB(22) GMA9_STUB(23)
GMA9_STUB(24) GMA9_STUB(25) GMA9_STUB(26) GMA9_STUB(27) GMA9_STUB(28) GMA9_STUB(29) GMA9_STUB(30) GMA9_STUB(31)
GMA9_STUB(32) GMA9_STUB(33) GMA9_STUB(34) GMA9_STUB(35) GMA9_STUB(36) GMA9_STUB(37) GMA9_STUB(38) GMA9_STUB(39)
GMA9_STUB(40) GMA9_STUB(41) GMA9_STUB(42) GMA9_STUB(43) GMA9_STUB(44) GMA9_STUB(45) GMA9_STUB(46) GMA9_STUB(47)
GMA9_STUB(48) GMA9_STUB(49) GMA9_STUB(50) GMA9_STUB(51) GMA9_STUB(52) GMA9_STUB(53) GMA9_STUB(54) GMA9_STUB(55)
GMA9_STUB(56) GMA9_STUB(57) GMA9_STUB(58) GMA9_STUB(59) GMA9_STUB(60) GMA9_STUB(61) GMA9_STUB(62) GMA9_STUB(63)
GMA9_STUB(64) GMA9_STUB(65) GMA9_STUB(66) GMA9_STUB(67) GMA9_STUB(68) GMA9_STUB(69) GMA9_STUB(70) GMA9_STUB(71)
GMA9_STUB(72) GMA9_STUB(73) GMA9_STUB(74) GMA9_STUB(75) GMA9_STUB(76) GMA9_STUB(77) GMA9_STUB(78) GMA9_STUB(79)
GMA9_STUB(80) GMA9_STUB(81) GMA9_STUB(82) GMA9_STUB(83) GMA9_STUB(84) GMA9_STUB(85) GMA9_STUB(86) GMA9_STUB(87)
GMA9_STUB(88) GMA9_STUB(89) GMA9_STUB(90) GMA9_STUB(91) GMA9_STUB(92) GMA9_STUB(93) GMA9_STUB(94) GMA9_STUB(95)
GMA9_STUB(96) GMA9_STUB(97) GMA9_STUB(98) GMA9_STUB(99) GMA9_STUB(100) GMA9_STUB(101) GMA9_STUB(102) GMA9_STUB(103)
GMA9_STUB(104) GMA9_STUB(105) GMA9_STUB(106) GMA9_STUB(107) GMA9_STUB(108) GMA9_STUB(109) GMA9_STUB(110) GMA9_STUB(111)
GMA9_STUB(112) GMA9_STUB(113) GMA9_STUB(114) GMA9_STUB(115) GMA9_STUB(116) GMA9_STUB(117) GMA9_STUB(118) GMA9_STUB(119)
GMA9_STUB(120) GMA9_STUB(121) GMA9_STUB(122) GMA9_STUB(123) GMA9_STUB(124) GMA9_STUB(125) GMA9_STUB(126) GMA9_STUB(127)
GMA9_STUB(128) GMA9_STUB(129) GMA9_STUB(130) GMA9_STUB(131) GMA9_STUB(132) GMA9_STUB(133) GMA9_STUB(134) GMA9_STUB(135)
GMA9_STUB(136) GMA9_STUB(137) GMA9_STUB(138) GMA9_STUB(139) GMA9_STUB(140) GMA9_STUB(141) GMA9_STUB(142) GMA9_STUB(143)
GMA9_STUB(144) GMA9_STUB(145) GMA9_STUB(146) GMA9_STUB(147) GMA9_STUB(148) GMA9_STUB(149) GMA9_STUB(150) GMA9_STUB(151)
GMA9_STUB(152) GMA9_STUB(153) GMA9_STUB(154) GMA9_STUB(155) GMA9_STUB(156) GMA9_STUB(157) GMA9_STUB(158) GMA9_STUB(159)
GMA9_STUB(160) GMA9_STUB(161) GMA9_STUB(162) GMA9_STUB(163) GMA9_STUB(164) GMA9_STUB(165) GMA9_STUB(166) GMA9_STUB(167)
GMA9_STUB(168) GMA9_STUB(169) GMA9_STUB(170) GMA9_STUB(171) GMA9_STUB(172) GMA9_STUB(173) GMA9_STUB(174) GMA9_STUB(175)
GMA9_STUB(176) GMA9_STUB(177) GMA9_STUB(178) GMA9_STUB(179) GMA9_STUB(180) GMA9_STUB(181) GMA9_STUB(182) GMA9_STUB(183)
GMA9_STUB(184) GMA9_STUB(185) GMA9_STUB(186) GMA9_STUB(187) GMA9_STUB(188) GMA9_STUB(189) GMA9_STUB(190) GMA9_STUB(191)
GMA9_STUB(192) GMA9_STUB(193) GMA9_STUB(194) GMA9_STUB(195) GMA9_STUB(196) GMA9_STUB(197) GMA9_STUB(198) GMA9_STUB(199)
GMA9_STUB(200) GMA9_STUB(201) GMA9_STUB(202) GMA9_STUB(203) GMA9_STUB(204) GMA9_STUB(205) GMA9_STUB(206) GMA9_STUB(207)
GMA9_STUB(208) GMA9_STUB(209) GMA9_STUB(210) GMA9_STUB(211) GMA9_STUB(212) GMA9_STUB(213) GMA9_STUB(214) GMA9_STUB(215)
GMA9_STUB(216) GMA9_STUB(217) GMA9_STUB(218) GMA9_STUB(219) GMA9_STUB(220) GMA9_STUB(221) GMA9_STUB(222) GMA9_STUB(223)
static void *const g_stubs[GMA9_STUB_SLOTS] = {
    (void *)stub_0, (void *)stub_1, (void *)stub_2, (void *)stub_3, (void *)stub_4, (void *)stub_5,
    (void *)stub_6, (void *)stub_7, (void *)stub_8, (void *)stub_9, (void *)stub_10, (void *)stub_11,
    (void *)stub_12, (void *)stub_13, (void *)stub_14, (void *)stub_15, (void *)stub_16, (void *)stub_17,
    (void *)stub_18, (void *)stub_19, (void *)stub_20, (void *)stub_21, (void *)stub_22, (void *)stub_23,
    (void *)stub_24, (void *)stub_25, (void *)stub_26, (void *)stub_27, (void *)stub_28, (void *)stub_29,
    (void *)stub_30, (void *)stub_31, (void *)stub_32, (void *)stub_33, (void *)stub_34, (void *)stub_35,
    (void *)stub_36, (void *)stub_37, (void *)stub_38, (void *)stub_39, (void *)stub_40, (void *)stub_41,
    (void *)stub_42, (void *)stub_43, (void *)stub_44, (void *)stub_45, (void *)stub_46, (void *)stub_47,
    (void *)stub_48, (void *)stub_49, (void *)stub_50, (void *)stub_51, (void *)stub_52, (void *)stub_53,
    (void *)stub_54, (void *)stub_55, (void *)stub_56, (void *)stub_57, (void *)stub_58, (void *)stub_59,
    (void *)stub_60, (void *)stub_61, (void *)stub_62, (void *)stub_63, (void *)stub_64, (void *)stub_65,
    (void *)stub_66, (void *)stub_67, (void *)stub_68, (void *)stub_69, (void *)stub_70, (void *)stub_71,
    (void *)stub_72, (void *)stub_73, (void *)stub_74, (void *)stub_75, (void *)stub_76, (void *)stub_77,
    (void *)stub_78, (void *)stub_79, (void *)stub_80, (void *)stub_81, (void *)stub_82, (void *)stub_83,
    (void *)stub_84, (void *)stub_85, (void *)stub_86, (void *)stub_87, (void *)stub_88, (void *)stub_89,
    (void *)stub_90, (void *)stub_91, (void *)stub_92, (void *)stub_93, (void *)stub_94, (void *)stub_95,
    (void *)stub_96, (void *)stub_97, (void *)stub_98, (void *)stub_99, (void *)stub_100, (void *)stub_101,
    (void *)stub_102, (void *)stub_103, (void *)stub_104, (void *)stub_105, (void *)stub_106, (void *)stub_107,
    (void *)stub_108, (void *)stub_109, (void *)stub_110, (void *)stub_111, (void *)stub_112, (void *)stub_113,
    (void *)stub_114, (void *)stub_115, (void *)stub_116, (void *)stub_117, (void *)stub_118, (void *)stub_119,
    (void *)stub_120, (void *)stub_121, (void *)stub_122, (void *)stub_123, (void *)stub_124, (void *)stub_125,
    (void *)stub_126, (void *)stub_127, (void *)stub_128, (void *)stub_129, (void *)stub_130, (void *)stub_131,
    (void *)stub_132, (void *)stub_133, (void *)stub_134, (void *)stub_135, (void *)stub_136, (void *)stub_137,
    (void *)stub_138, (void *)stub_139, (void *)stub_140, (void *)stub_141, (void *)stub_142, (void *)stub_143,
    (void *)stub_144, (void *)stub_145, (void *)stub_146, (void *)stub_147, (void *)stub_148, (void *)stub_149,
    (void *)stub_150, (void *)stub_151, (void *)stub_152, (void *)stub_153, (void *)stub_154, (void *)stub_155,
    (void *)stub_156, (void *)stub_157, (void *)stub_158, (void *)stub_159, (void *)stub_160, (void *)stub_161,
    (void *)stub_162, (void *)stub_163, (void *)stub_164, (void *)stub_165, (void *)stub_166, (void *)stub_167,
    (void *)stub_168, (void *)stub_169, (void *)stub_170, (void *)stub_171, (void *)stub_172, (void *)stub_173,
    (void *)stub_174, (void *)stub_175, (void *)stub_176, (void *)stub_177, (void *)stub_178, (void *)stub_179,
    (void *)stub_180, (void *)stub_181, (void *)stub_182, (void *)stub_183, (void *)stub_184, (void *)stub_185,
    (void *)stub_186, (void *)stub_187, (void *)stub_188, (void *)stub_189, (void *)stub_190, (void *)stub_191,
    (void *)stub_192, (void *)stub_193, (void *)stub_194, (void *)stub_195, (void *)stub_196, (void *)stub_197,
    (void *)stub_198, (void *)stub_199, (void *)stub_200, (void *)stub_201, (void *)stub_202, (void *)stub_203,
    (void *)stub_204, (void *)stub_205, (void *)stub_206, (void *)stub_207, (void *)stub_208, (void *)stub_209,
    (void *)stub_210, (void *)stub_211, (void *)stub_212, (void *)stub_213, (void *)stub_214, (void *)stub_215,
    (void *)stub_216, (void *)stub_217, (void *)stub_218, (void *)stub_219, (void *)stub_220, (void *)stub_221,
    (void *)stub_222, (void *)stub_223,
};

static HRESULT APIENTRY stub_DrawRectPatch(HANDLE h, CONST D3DDDIARG_DRAWRECTPATCH *a,
                                           CONST D3DDDIRECTPATCH_INFO *b, CONST FLOAT *c)
{
    (void)h; (void)a; (void)b; (void)c;
    GMA9_LOG_ONCE(("DrawRectPatch not supported"));
    return E_NOTIMPL;
}

static HRESULT APIENTRY stub_DrawTriPatch(HANDLE h, CONST D3DDDIARG_DRAWTRIPATCH *a,
                                          CONST D3DDDITRIPATCH_INFO *b, CONST FLOAT *c)
{
    (void)h; (void)a; (void)b; (void)c;
    GMA9_LOG_ONCE(("DrawTriPatch not supported"));
    return E_NOTIMPL;
}

static HRESULT APIENTRY stub_UpdatePalette(HANDLE h, CONST D3DDDIARG_UPDATEPALETTE *a,
                                           CONST PALETTEENTRY *b)
{
    (void)h; (void)a; (void)b;
    return S_OK;        /* no palettized formats are exposed */
}

static HRESULT APIENTRY dev_GetInfo(HANDLE h, UINT id, VOID *p, UINT size)
{
    (void)h; (void)id;
    if (p && size)
        memset(p, 0, size);
    return E_FAIL;      /* no device info ids are supported */
}

/* ------------------------------------------------------------------ */
/* Simple device entries                                               */
/* ------------------------------------------------------------------ */
static HRESULT APIENTRY dev_Flush(HANDLE hDevice)
{
    return gma9_cmd_flush(GMA9_DEV(hDevice));
}

static HRESULT APIENTRY dev_SetPriority(HANDLE hDevice, CONST D3DDDIARG_SETPRIORITY *p)
{
    (void)hDevice; (void)p;
    return S_OK;        /* eviction priority is only a hint */
}

static HRESULT APIENTRY dev_QueryResourceResidency(HANDLE hDevice, CONST D3DDDIARG_QUERYRESOURCERESIDENCY *p)
{
    (void)hDevice; (void)p;
    return S_OK;
}

static HRESULT APIENTRY dev_SetDisplayMode(HANDLE hDevice, CONST D3DDDIARG_SETDISPLAYMODE *p)
{
    GMA9_DEVICE *dev = GMA9_DEV(hDevice);
    GMA9_RESOURCE *r = GMA9_RES(p->hResource);
    D3DDDICB_SETDISPLAYMODE m;
    HRESULT hr;

    if (!r || r->CpuOnly || p->SubResourceIndex >= r->NumSub)
        return E_INVALIDARG;
    hr = gma9_cmd_flush(dev);
    if (FAILED(hr))
        return hr;
    memset(&m, 0, sizeof(m));
    m.hPrimaryAllocation = gma9_sub_alloc(r, p->SubResourceIndex)->hAlloc;
    m.PrivateDriverFormatAttribute = 0;
    hr = dev->Cb.pfnSetDisplayModeCb(dev->hRTDevice, &m);
    if (FAILED(hr))
        gma9_log("pfnSetDisplayModeCb failed 0x%08x", (UINT)hr);
    return hr;
}

static HRESULT APIENTRY dev_StateSet(HANDLE hDevice, D3DDDIARG_STATESET *p)
{
    /* ASSUMPTION: the D3D9 runtime records and replays state blocks itself
     * for a device that does not report D3DDEVCAPS_PUREDEVICE, so nothing
     * needs to be kept here. */
    (void)hDevice; (void)p;
    return S_OK;
}

static HRESULT APIENTRY dev_ValidateDevice(HANDLE hDevice, D3DDDIARG_VALIDATETEXTURESTAGESTATE *p)
{
    (void)hDevice;
    p->NumPasses = 1;
    return S_OK;
}

static HRESULT APIENTRY dev_ResolveSharedResource(HANDLE hDevice, CONST D3DDDIARG_RESOLVESHAREDRESOURCE *p)
{
    /* Nothing is cached per process; shared surfaces are always coherent
     * once the producer's batch is submitted. */
    (void)p;
    return gma9_cmd_flush(GMA9_DEV(hDevice));
}

/* ------------------------------------------------------------------ */
/* Queries                                                             */
/* ------------------------------------------------------------------ */
/* An event query is a 4 KiB allocation that a 1x1 colour fill writes when
 * the query is issued. It is then busy until the GPU has run every command
 * before that fill, which a non-waiting lock reports. */
static HRESULT APIENTRY dev_CreateQuery(HANDLE hDevice, D3DDDIARG_CREATEQUERY *p)
{
    GMA9_DEVICE *dev = GMA9_DEV(hDevice);
    GMA9_QUERY *q;
    D3DDDI_ALLOCATIONINFO ai;
    D3DDDICB_ALLOCATE a;
    HRESULT hr;

    if (p->QueryType != D3DDDIQUERYTYPE_EVENT) {
        GMA9_LOG_ONCE(("CreateQuery: type %u not supported", (UINT)p->QueryType));
        return D3DERR_NOTAVAILABLE;
    }
    q = (GMA9_QUERY *)calloc(1, sizeof(*q));
    if (!q)
        return E_OUTOFMEMORY;
    q->Type = p->QueryType;
    q->hRTQuery = p->hQuery;
    q->Alloc.Size = 4096;
    q->Alloc.Info.Version = GMA9_PRIVATE_VERSION;
    q->Alloc.Info.Type = GMA9_ALLOC_STAGING;
    q->Alloc.Info.Flags = GMA9_ALLOC_FLAG_CPU_VISIBLE;
    q->Alloc.Info.Format = D3DDDIFMT_A8R8G8B8;
    q->Alloc.Info.Width = 1024;
    q->Alloc.Info.Height = 1;
    q->Alloc.Info.Depth = 1;
    q->Alloc.Info.MipLevels = 1;
    q->Alloc.Info.Pitch = 4096;
    q->Alloc.Info.Bpp = 32;
    q->Alloc.Info.Size = 4096;

    memset(&ai, 0, sizeof(ai));
    ai.pPrivateDriverData = &q->Alloc.Info;
    ai.PrivateDriverDataSize = sizeof(GMA9_ALLOCINFO);
    memset(&a, 0, sizeof(a));
    a.NumAllocations = 1;
    a.pAllocationInfo = &ai;
    hr = dev->Cb.pfnAllocateCb(dev->hRTDevice, &a);
    if (FAILED(hr)) {
        gma9_log("CreateQuery: pfnAllocateCb failed 0x%08x", (UINT)hr);
        free(q);
        return hr;
    }
    q->Alloc.hAlloc = ai.hAllocation;
    p->hQuery = (HANDLE)q;
    return S_OK;
}

static HRESULT APIENTRY dev_DestroyQuery(HANDLE hDevice, CONST HANDLE hQuery)
{
    GMA9_DEVICE *dev = GMA9_DEV(hDevice);
    GMA9_QUERY *q = (GMA9_QUERY *)hQuery;
    D3DDDICB_DEALLOCATE d;

    if (!q)
        return S_OK;
    if (gma9_cmd_alloc_pending(dev, &q->Alloc))
        gma9_cmd_flush(dev);
    memset(&d, 0, sizeof(d));
    d.NumAllocations = 1;
    d.HandleList = &q->Alloc.hAlloc;
    dev->Cb.pfnDeallocateCb(dev->hRTDevice, &d);
    free(q);
    return S_OK;
}

static HRESULT APIENTRY dev_IssueQuery(HANDLE hDevice, CONST D3DDDIARG_ISSUEQUERY *p)
{
    GMA9_DEVICE *dev = GMA9_DEV(hDevice);
    GMA9_QUERY *q = (GMA9_QUERY *)p->hQuery;

    if (!q)
        return E_INVALIDARG;
    if (!p->Flags.End)
        return S_OK;    /* events only have an end */
    if (!gma9_cmd_space(dev, 6 + 2, 1, 1))
        return E_OUTOFMEMORY;
    if (++q->Counter == 0) ++q->Counter; /* 0 means never issued */
    gma9_cmd_engine(dev, GMA9_ENGINE_2D);
    gma9_cmd_dword(dev, XY_COLOR_BLT_CMD | XY_COLOR_BLT_WRITE_ALPHA | XY_COLOR_BLT_WRITE_RGB);
    gma9_cmd_dword(dev, (0xF0u << 16) | (3u << 24) | q->Alloc.Info.Pitch);
    gma9_cmd_dword(dev, 0);
    gma9_cmd_dword(dev, (1u << 16) | 1u);
    gma9_cmd_reloc(dev, &q->Alloc, 0, TRUE);
    gma9_cmd_dword(dev, q->Counter);
    q->Issued = q->Counter;
    q->Batch = dev->BatchId;
    q->Signaled = FALSE;
    return S_OK;
}

static HRESULT APIENTRY dev_GetQueryData(HANDLE hDevice, CONST D3DDDIARG_GETQUERYDATA *p)
{
    GMA9_DEVICE *dev = GMA9_DEV(hDevice);
    GMA9_QUERY *q = (GMA9_QUERY *)p->hQuery;
    D3DDDICB_LOCK l;
    D3DDDICB_UNLOCK u;
    HRESULT hr;

    if (!q)
        return E_INVALIDARG;
    if (q->Issued && !q->Signaled) {
        /* The marker must be submitted before the GPU can ever reach it. */
        if (gma9_cmd_alloc_pending(dev, &q->Alloc)) {
            hr = gma9_cmd_flush(dev);
            if (FAILED(hr))
                return hr;
            if (gma9_cmd_alloc_pending(dev, &q->Alloc))
                return S_FALSE;
        }
        memset(&l, 0, sizeof(l));
        l.hAllocation = q->Alloc.hAlloc;
        l.Flags.ReadOnly = 1;
        l.Flags.DonotWait = 1;
        hr = dev->Cb.pfnLockCb(dev->hRTDevice, &l);
        /* GetQueryData signals a pending event with S_FALSE. A nonblocking
         * lock's busy HRESULT is not a device failure. Leave pData untouched. */
        if (hr == D3DERR_WASSTILLDRAWING || hr == S_FALSE)
            return S_FALSE;
        if (FAILED(hr))
            return hr;
        memset(&u, 0, sizeof(u));
        u.NumAllocations = 1;
        u.phAllocations = &q->Alloc.hAlloc;
        hr = dev->Cb.pfnUnlockCb(dev->hRTDevice, &u);
        if (FAILED(hr)) return hr;
        q->Signaled = TRUE;
    }
    /* A query that was never issued reports as signaled, as on Windows. */
    if (p->pData)
        *(BOOL *)p->pData = TRUE;
    return S_OK;
}

/* ------------------------------------------------------------------ */
/* Device creation                                                     */
/* ------------------------------------------------------------------ */
static HRESULT APIENTRY dev_DestroyDevice(HANDLE hDevice)
{
    GMA9_DEVICE *dev = GMA9_DEV(hDevice);
    D3DDDICB_DESTROYCONTEXT dc;

    gma9_log("DestroyDevice %p after %u batches", (void *)dev, dev ? dev->BatchId - 1 : 0);

    gma9_cmd_flush(dev);
    if (dev->DummyTex) {
        gma9_DestroyResource((HANDLE)dev, (HANDLE)dev->DummyTex);
        dev->DummyTex = NULL;
    }
    gma9_draw_free(dev);
    if (dev->hContext) {
        memset(&dc, 0, sizeof(dc));
        dc.hContext = dev->hContext;
        dev->Cb.pfnDestroyContextCb(dev->hRTDevice, &dc);
    }
    free(dev);
    return S_OK;
}

/* ------------------------------------------------------------------ */
/* Failure logging for the DDIs DWM depends on                         */
/* ------------------------------------------------------------------ */
/* Each wrapper has exactly the prototype of the function it wraps. Busy
 * results are normal and not logged; at most 200 lines per process. */
static void log_fail(const char *name, HRESULT hr)
{
    static int lines;
    if (FAILED(hr) && hr != D3DERR_WASSTILLDRAWING && lines < 200) {
        ++lines;
        gma9_log("%s failed 0x%08x", name, (UINT)hr);
    }
}
#define GMA9_WRAP(name, T) static HRESULT APIENTRY w_##name(HANDLE h, T p) \
    { HRESULT hr = name(h, p); log_fail(#name, hr); return hr; }
/* Per-resource budget: the first few operations on each resource are
 * logged, so copies into window textures are not crowded out by the
 * desktop and taskbar ones. */
static BOOL log_budget(const void *key, UINT per)
{
    static const void *keys[128];
    static UINT counts[128], used, total;
    UINT i;
    if (!key || total >= 600)
        return FALSE;
    for (i = 0; i < used; i++)
        if (keys[i] == key)
            break;
    if (i == used) {
        if (used >= 128)
            return FALSE;
        keys[used] = key;
        counts[used++] = 0;
    }
    if (counts[i] >= per)
        return FALSE;
    counts[i]++;
    total++;
    return TRUE;
}
static HRESULT APIENTRY w_gma9_CreateResource(HANDLE h, D3DDDIARG_CREATERESOURCE *p)
{
    static int lines;
    UINT sysPitch = (p->SurfCount && p->pSurfList) ? p->pSurfList[0].SysMemPitch : 0;
    const void *sysMem = (p->SurfCount && p->pSurfList) ? p->pSurfList[0].pSysMem : NULL;
    HRESULT hr = gma9_CreateResource(h, p);
    if (lines < 160 && !p->Flags.VertexBuffer && !p->Flags.IndexBuffer &&
        p->Format != D3DDDIFMT_VERTEXDATA && p->Format != D3DDDIFMT_INDEX16 &&
        p->Format != D3DDDIFMT_INDEX32) {
        GMA9_RESOURCE *r = SUCCEEDED(hr) ? GMA9_RES(p->hResource) : NULL;
        lines++;
        gma9_log("CreateResource hr %08x res %p fmt %u %ux%u pool %u flags %08x surfs %u mips %u sys %p syspitch %u -> t%u pitch %u cpu%u",
                 (UINT)hr, (void *)r, (UINT)p->Format,
                 (p->SurfCount && p->pSurfList) ? p->pSurfList[0].Width : 0,
                 (p->SurfCount && p->pSurfList) ? p->pSurfList[0].Height : 0,
                 (UINT)p->Pool, p->Flags.Value, p->SurfCount, p->MipLevels, sysMem, sysPitch,
                 r ? r->Type : 0, (r && r->NumSub) ? r->Sub[0].Pitch : 0, r ? (UINT)r->CpuOnly : 0);
    }
    log_fail("gma9_CreateResource", hr);
    return hr;
}
static HRESULT APIENTRY w_gma9_OpenResource(HANDLE h, D3DDDIARG_OPENRESOURCE *p)
{
    static int lines;
    HRESULT hr = gma9_OpenResource(h, p);
    if (SUCCEEDED(hr) && lines < 96) {
        GMA9_RESOURCE *r = GMA9_RES(p->hResource);
        lines++;
        if (r)
            gma9_log("OpenResource %p t%u fmt %u %ux%u pitch %u allocs %u", (void *)r, r->Type, (UINT)r->Format,
                     r->Width, r->Height, r->TexPitch, r->NumAllocs);
    }
    log_fail("gma9_OpenResource", hr);
    return hr;
}
static HRESULT APIENTRY w_gma9_Lock(HANDLE h, D3DDDIARG_LOCK *p)
{
    HRESULT hr = gma9_Lock(h, p);
    GMA9_RESOURCE *r = GMA9_RES(p->hResource);
    if (r && r->Type != GMA9_ALLOC_VERTEXBUFFER && r->Type != GMA9_ALLOC_INDEXBUFFER &&
        log_budget(r, 4)) {
        gma9_log("Lock hr %08x res %p t%u %ux%u sub %u cpu%u flags %08x area %d (%d,%d)-(%d,%d) -> ptr %p pitch %u",
                 (UINT)hr, (void *)r, r->Type, r->Width, r->Height, p->SubResourceIndex,
                 (UINT)r->CpuOnly, p->Flags.Value, (int)p->Flags.AreaValid,
                 p->Area.left, p->Area.top, p->Area.right, p->Area.bottom,
                 SUCCEEDED(hr) ? p->pSurfData : NULL, SUCCEEDED(hr) ? p->Pitch : 0);
    }
    log_fail("gma9_Lock", hr);
    return hr;
}
GMA9_WRAP(gma9_Unlock, CONST D3DDDIARG_UNLOCK *)
static HRESULT APIENTRY w_gma9_Blt(HANDLE h, CONST D3DDDIARG_BLT *p)
{
    static int lines;
    HRESULT hr = gma9_Blt(h, p);
    GMA9_RESOURCE *s = GMA9_RES(p->hSrcResource), *d = GMA9_RES(p->hDstResource);
    (void)lines;
    if (s && d && log_budget(d, 3)) {
        gma9_log("Blt hr %08x src %p t%u fmt %u %ux%u p%u cpu%u sub %u (%d,%d)-(%d,%d) -> dst %p t%u fmt %u %ux%u p%u cpu%u sub %u (%d,%d)-(%d,%d) flags %x",
                 (UINT)hr, (void *)s, s->Type, (UINT)s->Format, s->Width, s->Height,
                 p->SrcSubResourceIndex < s->NumSub ? s->Sub[p->SrcSubResourceIndex].Pitch : 0, (UINT)s->CpuOnly,
                 p->SrcSubResourceIndex, p->SrcRect.left, p->SrcRect.top, p->SrcRect.right, p->SrcRect.bottom,
                 (void *)d, d->Type, (UINT)d->Format, d->Width, d->Height,
                 p->DstSubResourceIndex < d->NumSub ? d->Sub[p->DstSubResourceIndex].Pitch : 0, (UINT)d->CpuOnly,
                 p->DstSubResourceIndex, p->DstRect.left, p->DstRect.top, p->DstRect.right, p->DstRect.bottom,
                 p->Flags.Value);
    }
    log_fail("gma9_Blt", hr);
    return hr;
}
GMA9_WRAP(gma9_ColorFill, CONST D3DDDIARG_COLORFILL *)
/* 0.3.13: write a 32bpp surface as a top-down BMP into
 * %ProgramData%\gma9dump, to compare what DWM uploaded (the system memory
 * source) with what ended up in video memory (read back through a lock). */
static void dump_bmp(GMA9_DEVICE *dev, GMA9_RESOURCE *r, const char *tag, UINT seq)
{
    char dir[MAX_PATH], path[MAX_PATH];
    BYTE hdr[54];
    BYTE *bits = NULL;
    UINT w, hgt, pitch, y, size;
    HANDLE f;
    DWORD wr;
#if !GMA9_UMD_LOG
    (void)dev; (void)r; (void)tag; (void)seq; (void)dir; (void)path; (void)hdr; (void)bits;
    (void)w; (void)hgt; (void)pitch; (void)y; (void)size; (void)f; (void)wr;
    return;
#endif
    if (!r || !r->NumSub || !r->Fmt || r->Fmt->BlockBytes != 4 || r->Fmt->BlockDim != 1)
        return;
    w = r->Sub[0].Width;
    hgt = r->Sub[0].Height;
    pitch = r->Sub[0].Pitch;
    if (!w || !hgt || pitch < w * 4)
        return;
    if (FAILED(gma9_map_sub(dev, r, 0, TRUE, &bits)) || !bits)
        return;
    if (!ExpandEnvironmentStringsA("%ProgramData%\\gma9dump", dir, sizeof(dir)) || dir[0] == '%')
        lstrcpynA(dir, "C:\\ProgramData\\gma9dump", sizeof(dir));
    CreateDirectoryA(dir, NULL);
    _snprintf(path, sizeof(path) - 1, "%s\\%02u_%s_%ux%u_p%u.bmp", dir, seq, tag, w, hgt, pitch);
    path[sizeof(path) - 1] = 0;
    f = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f != INVALID_HANDLE_VALUE) {
        size = w * 4 * hgt;
        memset(hdr, 0, sizeof(hdr));
        hdr[0] = 'B'; hdr[1] = 'M';
        *(UINT *)(hdr + 2) = 54 + size;
        *(UINT *)(hdr + 10) = 54;
        *(UINT *)(hdr + 14) = 40;
        *(INT *)(hdr + 18) = (INT)w;
        *(INT *)(hdr + 22) = -(INT)hgt;     /* top-down */
        *(WORD *)(hdr + 26) = 1;
        *(WORD *)(hdr + 28) = 32;
        *(UINT *)(hdr + 34) = size;
        WriteFile(f, hdr, sizeof(hdr), &wr, NULL);
        for (y = 0; y < hgt; y++)
            WriteFile(f, bits + (size_t)y * pitch, w * 4, &wr, NULL);
        CloseHandle(f);
        gma9_log("dumped %s", path);
    }
    gma9_unmap_sub(dev, r, 0);
}

static HRESULT APIENTRY w_gma9_TexBlt(HANDLE h, CONST D3DDDIARG_TEXBLT *p)
{
    static int lines;
    HRESULT hr = gma9_TexBlt(h, p);
    GMA9_RESOURCE *s = GMA9_RES(p->hSrcResource), *d = GMA9_RES(p->hDstResource);
    (void)lines;
    if (s && d && log_budget(d, 3)) {
        gma9_log("TexBlt hr %08x src %p t%u fmt %u %ux%u p%u cpu%u -> dst %p t%u fmt %u %ux%u p%u cpu%u at (%d,%d) rect (%d,%d)-(%d,%d)",
                 (UINT)hr, (void *)s, s->Type, (UINT)s->Format, s->Width, s->Height, s->NumSub ? s->Sub[0].Pitch : 0,
                 (UINT)s->CpuOnly, (void *)d, d->Type, (UINT)d->Format, d->Width, d->Height, d->NumSub ? d->Sub[0].Pitch : 0,
                 (UINT)d->CpuOnly, p->DstPoint.x, p->DstPoint.y, p->SrcRect.left, p->SrcRect.top,
                 p->SrcRect.right, p->SrcRect.bottom);
    }
    /* dump the first few window-sized uploads: source and result */
    {
        static UINT dumps;
        if (SUCCEEDED(hr) && s && d && dumps < 6 && s->CpuOnly && !d->CpuOnly &&
            d->Width >= 128 && d->Height >= 128 && d->Width != 1024 &&
            p->SrcRect.right - p->SrcRect.left >= 64 && p->SrcRect.bottom - p->SrcRect.top >= 64) {
            dumps++;
            dump_bmp(GMA9_DEV(h), s, "src", dumps);
            dump_bmp(GMA9_DEV(h), d, "vid", dumps);
        }
    }
    log_fail("gma9_TexBlt", hr);
    return hr;
}
GMA9_WRAP(gma9_Present, CONST D3DDDIARG_PRESENT *)
GMA9_WRAP(gma9_DrawPrimitive2, CONST D3DDDIARG_DRAWPRIMITIVE2 *)
GMA9_WRAP(gma9_DrawIndexedPrimitive, CONST D3DDDIARG_DRAWINDEXEDPRIMITIVE *)
GMA9_WRAP(gma9_GenerateMipSubLevels, CONST D3DDDIARG_GENERATEMIPSUBLEVELS *)
GMA9_WRAP(dev_CreateQuery, D3DDDIARG_CREATEQUERY *)
GMA9_WRAP(dev_IssueQuery, CONST D3DDDIARG_ISSUEQUERY *)
GMA9_WRAP(dev_GetQueryData, CONST D3DDDIARG_GETQUERYDATA *)
GMA9_WRAP(dev_SetDisplayMode, CONST D3DDDIARG_SETDISPLAYMODE *)

static HRESULT APIENTRY w_dev_Flush(HANDLE h)
{
    HRESULT hr = dev_Flush(h);
    log_fail("dev_Flush", hr);
    return hr;
}

static HRESULT APIENTRY w_gma9_DrawPrimitive(HANDLE h, CONST D3DDDIARG_DRAWPRIMITIVE *p, CONST UINT *f)
{
    HRESULT hr = gma9_DrawPrimitive(h, p, f);
    log_fail("gma9_DrawPrimitive", hr);
    return hr;
}

static HRESULT APIENTRY w_gma9_DrawIndexedPrimitive2(HANDLE h, CONST D3DDDIARG_DRAWINDEXEDPRIMITIVE2 *p,
                                                     UINT size, CONST VOID *ib, CONST UINT *f)
{
    HRESULT hr = gma9_DrawIndexedPrimitive2(h, p, size, ib, f);
    log_fail("gma9_DrawIndexedPrimitive2", hr);
    return hr;
}

static HRESULT APIENTRY w_gma9_Clear(HANDLE h, CONST D3DDDIARG_CLEAR *p, UINT n, CONST RECT *r)
{
    HRESULT hr = gma9_Clear(h, p, n, r);
    log_fail("gma9_Clear", hr);
    return hr;
}

/* State DDIs live in umd_state.c; keep the pointer it installed. */
typedef HRESULT (APIENTRY *GMA9_PFN_SETRT)(HANDLE, CONST D3DDDIARG_SETRENDERTARGET *);
typedef HRESULT (APIENTRY *GMA9_PFN_CREATEPS)(HANDLE, D3DDDIARG_CREATEPIXELSHADER *, CONST UINT *);
typedef HRESULT (APIENTRY *GMA9_PFN_CREATEVSF)(HANDLE, D3DDDIARG_CREATEVERTEXSHADERFUNC *, CONST UINT *);
typedef HRESULT (APIENTRY *GMA9_PFN_CREATEDECL)(HANDLE, D3DDDIARG_CREATEVERTEXSHADERDECL *,
                                                CONST D3DDDIVERTEXELEMENT *);
static GMA9_PFN_SETRT g_SetRenderTarget;
static GMA9_PFN_CREATEPS g_CreatePixelShader;
static GMA9_PFN_CREATEVSF g_CreateVertexShaderFunc;
static GMA9_PFN_CREATEDECL g_CreateVertexShaderDecl;

static HRESULT APIENTRY w_SetRenderTarget(HANDLE h, CONST D3DDDIARG_SETRENDERTARGET *p)
{
    HRESULT hr = g_SetRenderTarget(h, p);
    log_fail("SetRenderTarget", hr);
    return hr;
}

/* 0.3.10: keep a copy of every shader DWM creates, so the translation can
 * be replayed on the host: %ProgramData%\gma9shaders\<vs|ps>_<hash>.bin */
static void dump_shader(const char *kind, CONST UINT *code)
{
    char dir[MAX_PATH], path[MAX_PATH];
    UINT n = 0, h = 2166136261u, i;
    HANDLE f;
    DWORD done;
#if !GMA9_UMD_LOG
    (void)kind; (void)code; (void)n; (void)h; (void)i; (void)dir; (void)path; (void)f; (void)done;
    return;
#endif
    if (!code)
        return;
    while (n < 16384 && code[n] != 0x0000FFFFu)
        n++;
    if (n >= 16384)
        return;
    n++;
    for (i = 0; i < n; i++)
        h = (h ^ code[i]) * 16777619u;
    if (!ExpandEnvironmentStringsA("%ProgramData%\\gma9shaders", dir, sizeof(dir)) || dir[0] == '%')
        lstrcpynA(dir, "C:\\ProgramData\\gma9shaders", sizeof(dir));
    CreateDirectoryA(dir, NULL);
    _snprintf(path, sizeof(path) - 1, "%s\\%s_%08x.bin", dir, kind, h);
    path[sizeof(path) - 1] = 0;
    f = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE)
        return;     /* already saved */
    WriteFile(f, code, n * 4, &done, NULL);
    CloseHandle(f);
    gma9_log("saved %s_%08x.bin (%u tokens)", kind, h, n);
}

static HRESULT APIENTRY w_CreatePixelShader(HANDLE h, D3DDDIARG_CREATEPIXELSHADER *p, CONST UINT *c)
{
    HRESULT hr = g_CreatePixelShader(h, p, c);
    dump_shader("ps", c);
    log_fail("CreatePixelShader", hr);
    return hr;
}

static HRESULT APIENTRY w_CreateVertexShaderFunc(HANDLE h, D3DDDIARG_CREATEVERTEXSHADERFUNC *p, CONST UINT *c)
{
    HRESULT hr = g_CreateVertexShaderFunc(h, p, c);
    dump_shader("vs", c);
    log_fail("CreateVertexShaderFunc", hr);
    return hr;
}

static HRESULT APIENTRY w_CreateVertexShaderDecl(HANDLE h, D3DDDIARG_CREATEVERTEXSHADERDECL *p,
                                                 CONST D3DDDIVERTEXELEMENT *e)
{
    HRESULT hr = g_CreateVertexShaderDecl(h, p, e);
    log_fail("CreateVertexShaderDecl", hr);
    return hr;
}

static void fill_funcs(D3DDDI_DEVICEFUNCS *f)
{
    /* start with everything stubbed so no entry is NULL */
    void **slot = (void **)f;
    UINT i, n = sizeof(*f) / sizeof(void *);
    for (i = 0; i < n; i++)
        slot[i] = i < GMA9_STUB_SLOTS ? g_stubs[i] : (void *)stub_notimpl;

    gma9_fill_state_funcs(f);       /* setters, shaders, decls, constants */

    f->pfnDrawPrimitive = w_gma9_DrawPrimitive;
    f->pfnDrawIndexedPrimitive = w_gma9_DrawIndexedPrimitive;
    f->pfnDrawPrimitive2 = w_gma9_DrawPrimitive2;
    f->pfnDrawIndexedPrimitive2 = w_gma9_DrawIndexedPrimitive2;
    f->pfnDrawRectPatch = stub_DrawRectPatch;
    f->pfnDrawTriPatch = stub_DrawTriPatch;

    f->pfnVolBlt = gma9_VolBlt;
    f->pfnBufBlt = gma9_BufBlt;
    f->pfnTexBlt = w_gma9_TexBlt;
    f->pfnBlt = w_gma9_Blt;
    f->pfnColorFill = w_gma9_ColorFill;
    f->pfnDepthFill = gma9_DepthFill;
    f->pfnClear = w_gma9_Clear;
    f->pfnPresent = w_gma9_Present;
    f->pfnGenerateMipSubLevels = w_gma9_GenerateMipSubLevels;

    f->pfnCreateResource = w_gma9_CreateResource;
    f->pfnDestroyResource = gma9_DestroyResource;
    f->pfnOpenResource = w_gma9_OpenResource;
    f->pfnLock = w_gma9_Lock;
    f->pfnUnlock = w_gma9_Unlock;
    f->pfnGetPitch = gma9_GetPitch;

    f->pfnFlush = w_dev_Flush;
    f->pfnDestroyDevice = dev_DestroyDevice;
    f->pfnSetPriority = dev_SetPriority;
    f->pfnQueryResourceResidency = dev_QueryResourceResidency;
    f->pfnSetDisplayMode = w_dev_SetDisplayMode;
    f->pfnStateSet = dev_StateSet;
    f->pfnValidateDevice = dev_ValidateDevice;
    f->pfnGetInfo = dev_GetInfo;
    f->pfnUpdatePalette = stub_UpdatePalette;
    f->pfnSetPalette = (PFND3DDDI_SETPALETTE)stub_ok;
    f->pfnResolveSharedResource = dev_ResolveSharedResource;

    f->pfnCreateQuery = w_dev_CreateQuery;
    f->pfnDestroyQuery = dev_DestroyQuery;
    f->pfnIssueQuery = w_dev_IssueQuery;
    f->pfnGetQueryData = w_dev_GetQueryData;

    /* Video, overlay, content protection, LockAsync/Rename, ComposeRects,
     * capture: not offered in the caps; they stay stub_notimpl. */
    f->pfnSetConvolutionKernelMono = (PFND3DDDI_SETCONVOLUTIONKERNELMONO)stub_ok;

    g_SetRenderTarget = f->pfnSetRenderTarget;
    g_CreatePixelShader = f->pfnCreatePixelShader;
    g_CreateVertexShaderFunc = f->pfnCreateVertexShaderFunc;
    g_CreateVertexShaderDecl = f->pfnCreateVertexShaderDecl;
    f->pfnSetRenderTarget = w_SetRenderTarget;
    f->pfnCreatePixelShader = w_CreatePixelShader;
    f->pfnCreateVertexShaderFunc = w_CreateVertexShaderFunc;
    f->pfnCreateVertexShaderDecl = w_CreateVertexShaderDecl;
}

HRESULT APIENTRY gma9_CreateDevice(HANDLE hAdapter, D3DDDIARG_CREATEDEVICE *p)
{
    GMA9_ADAPTER *ad = (GMA9_ADAPTER *)hAdapter;
    GMA9_DEVICE *dev;
    D3DDDICB_CREATECONTEXT cc;
    GMA9_CREATECONTEXT priv;
    HRESULT hr;

    dev = (GMA9_DEVICE *)calloc(1, sizeof(*dev));
    if (!dev)
        return E_OUTOFMEMORY;
    dev->Adapter = ad;
    dev->hRTDevice = p->hDevice;
    dev->Interface = p->Interface;
    dev->Cb = *p->pCallbacks;

    /* Own context on node 0 (the only engine); the KMD sizes its DMA
     * buffer and lists from gma9_shared.h. */
    memset(&priv, 0, sizeof(priv));
    priv.Version = GMA9_PRIVATE_VERSION;
    priv.Flags = ad->Enable3D ? GMA9_CONTEXT_FLAG_3D : 0;
    memset(&cc, 0, sizeof(cc));
    cc.NodeOrdinal = 0;
    cc.EngineAffinity = 0;
    cc.pPrivateDriverData = &priv;
    cc.PrivateDriverDataSize = sizeof(priv);
    hr = dev->Cb.pfnCreateContextCb(dev->hRTDevice, &cc);
    if (FAILED(hr)) {
        gma9_log("pfnCreateContextCb failed 0x%08x", (UINT)hr);
        free(dev);
        return hr;
    }
    dev->hContext = cc.hContext;
    gma9_cmd_init(dev, cc.pCommandBuffer, cc.CommandBufferSize,
                  cc.pAllocationList, cc.AllocationListSize,
                  cc.pPatchLocationList, cc.PatchLocationListSize);
    if (dev->CmdSizeDw < 256 || dev->AllocListSize < 4 || dev->PatchListSize < 16) {
        gma9_log("context buffers too small (%u dw, %u allocs, %u patches)",
                 dev->CmdSizeDw, dev->AllocListSize, dev->PatchListSize);
        dev_DestroyDevice((HANDLE)dev);
        return E_FAIL;
    }
    dev->BatchId = 1;
    dev->NeedMapFlush = TRUE;
    dev->HwValid = FALSE;

    gma9_state_init(dev);
    fill_funcs(p->pDeviceFuncs);
    p->hDevice = (HANDLE)dev;
    gma9_log("CreateDevice %p interface %u version %u, 3D %s",
             (void *)dev, p->Interface, p->Version, ad->Enable3D ? "on" : "off");
    return S_OK;
}
