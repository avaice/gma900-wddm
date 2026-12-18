/*
 * gma9_memory.c - allocations and paging (DxgkDdiBuildPagingBuffer).
 *
 * Segments (gma9_shared.h):
 *   1 LOCAL     KMD-owned pages bound permanently into the GTT
 *   2 APERTURE  GTT range that VidMm maps system pages into
 * Fills and copies use the 2D blitter on the render ring. Copies to or
 * from plain system memory (an MDL) go through a "paging window": a few
 * MB at the top of the aperture that we map the MDL pages into, one
 * 256 KB chunk at a time, tagged with the fence of the paging buffer that
 * uses it.
 *
 * Copyright (c) 2026 the gma9 authors. MIT license.
 */
#include "gma9kmd.h"

#pragma alloc_text(PAGE, Gma9CreateAllocation)
#pragma alloc_text(PAGE, Gma9DestroyAllocation)
#pragma alloc_text(PAGE, Gma9DescribeAllocation)
#pragma alloc_text(PAGE, Gma9GetStandardAllocationDriverData)
#pragma alloc_text(PAGE, Gma9OpenAllocation)
#pragma alloc_text(PAGE, Gma9CloseAllocation)
#pragma alloc_text(PAGE, Gma9BuildPagingBuffer)

#define GMA9_SEGSET_LOCAL   (1u << (GMA9_SEGMENT_LOCAL - 1))
#define GMA9_SEGSET_ALL     ((1u << (GMA9_SEGMENT_LOCAL - 1)) | (1u << (GMA9_SEGMENT_APERTURE - 1)))
#define GMA9_MAX_ALLOC_SIZE (64u * 1024 * 1024)

/* ------------------------------------------------------------------ */
/* Formats                                                              */
/* ------------------------------------------------------------------ */

ULONG Gma9FormatBpp(D3DDDIFORMAT fmt)
{
    switch (fmt) {
    case D3DDDIFMT_A8R8G8B8:
    case D3DDDIFMT_X8R8G8B8:
    case D3DDDIFMT_A8B8G8R8:
    case D3DDDIFMT_X8B8G8R8:
    case D3DDDIFMT_D24S8:
    case D3DDDIFMT_D24X8:
    case D3DDDIFMT_V16U16:
    case D3DDDIFMT_Q8W8V8U8:
    case D3DDDIFMT_R32F:
    case D3DDDIFMT_G16R16:
    case D3DDDIFMT_A2R10G10B10:
        return 32;
    case D3DDDIFMT_R5G6B5:
    case D3DDDIFMT_X1R5G5B5:
    case D3DDDIFMT_A1R5G5B5:
    case D3DDDIFMT_A4R4G4B4:
    case D3DDDIFMT_D16:
    case D3DDDIFMT_A8L8:
    case D3DDDIFMT_D16_LOCKABLE:
    case D3DDDIFMT_L16:
    case D3DDDIFMT_V8U8:
    case D3DDDIFMT_R16F:
        return 16;
    case D3DDDIFMT_A8:
    case D3DDDIFMT_L8:
    case D3DDDIFMT_P8:
        return 8;
    case D3DDDIFMT_A16B16G16R16F:
        return 64;
    case D3DDDIFMT_DXT1:
        return 4;
    case D3DDDIFMT_DXT2:
    case D3DDDIFMT_DXT3:
    case D3DDDIFMT_DXT4:
    case D3DDDIFMT_DXT5:
        return 8;
    default:
        return 0;
    }
}

ULONG Gma9ComputePitch(ULONG width, ULONG bpp, D3DDDIFORMAT fmt)
{
    ULONG bytes;
    if (fmt == D3DDDIFMT_DXT1 || fmt == D3DDDIFMT_DXT2 || fmt == D3DDDIFMT_DXT3 ||
        fmt == D3DDDIFMT_DXT4 || fmt == D3DDDIFMT_DXT5) {
        /* pitch of one row of 4x4 blocks */
        bytes = ((width + 3) / 4) * (bpp * 16 / 8);
    } else {
        bytes = width * (bpp / 8);
    }
    return GMA9_ALIGN(bytes, GMA9_PITCH_ALIGN);
}

/* ------------------------------------------------------------------ */
/* Allocations                                                          */
/* ------------------------------------------------------------------ */

/* Checks and completes the UMD's description; returns the byte size. */
static NTSTATUS Gma9ValidateAllocInfo(GMA9_ALLOCINFO *info)
{
    ULONG minPitch, minSize, h;

    if (info->Version != GMA9_PRIVATE_VERSION ||
        info->Type <= GMA9_ALLOC_UNKNOWN || info->Type >= GMA9_ALLOC_TYPE_MAX) {
        return STATUS_INVALID_PARAMETER;
    }
    if (info->Type == GMA9_ALLOC_VERTEXBUFFER || info->Type == GMA9_ALLOC_INDEXBUFFER) {
        /* Buffers: Size is what counts. */
        if (info->Size == 0 || info->Size > GMA9_MAX_ALLOC_SIZE) {
            return STATUS_INVALID_PARAMETER;
        }
        info->Size = GMA9_ALIGN(info->Size, GMA9_SIZE_ALIGN);
        return STATUS_SUCCESS;
    }
    if (info->Width == 0 || info->Height == 0 ||
        info->Width > GMA9_MAX_SURFACE_DIM || info->Height > GMA9_MAX_SURFACE_DIM) {
        return STATUS_INVALID_PARAMETER;
    }
    if (info->Bpp == 0) {
        info->Bpp = Gma9FormatBpp(info->Format);
    }
    if (info->Bpp == 0) {
        return STATUS_INVALID_PARAMETER;
    }
    minPitch = Gma9ComputePitch(info->Width, info->Bpp, info->Format);
    if (info->Pitch == 0) {
        info->Pitch = minPitch;
    }
    if (info->Pitch < minPitch || (info->Pitch & (GMA9_PITCH_ALIGN - 1)) != 0 ||
        info->Pitch > GMA9_BLT_MAX_PITCH) {
        return STATUS_INVALID_PARAMETER;
    }
    h = GMA9_ALIGN(info->Height, GMA9_HEIGHT_ALIGN);
    minSize = info->Pitch * h;
    if (info->Size < minSize) {
        /* Mipmaps, cube faces and volumes are laid out by the UMD, which
         * then sends the total; a single level is all we can check. */
        info->Size = minSize;
    }
    if (info->Size > GMA9_MAX_ALLOC_SIZE) {
        return STATUS_INVALID_PARAMETER;
    }
    info->Size = GMA9_ALIGN(info->Size, GMA9_SIZE_ALIGN);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY Gma9CreateAllocation(CONST HANDLE hAdapter, DXGKARG_CREATEALLOCATION *arg)
{
    UINT i;
    NTSTATUS status = STATUS_SUCCESS;

    UNREFERENCED_PARAMETER(hAdapter);
    PAGED_CODE();
    GMA9_INFO("ddi CreateAllocation\n");

    for (i = 0; i < arg->NumAllocations; i++) {
        DXGK_ALLOCATIONINFO *ai = &arg->pAllocationInfo[i];
        PGMA9_ALLOCATION alloc;
        GMA9_ALLOCINFO info;
        BOOLEAN primary;

        if (ai->pPrivateDriverData == NULL || ai->PrivateDriverDataSize != sizeof(GMA9_ALLOCINFO)) {
            GMA9_ERR("allocation %u: bad private data size %u\n", i, ai->PrivateDriverDataSize);
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        RtlCopyMemory(&info, ai->pPrivateDriverData, sizeof(info));
        status = Gma9ValidateAllocInfo(&info);
        if (!NT_SUCCESS(status)) {
            GMA9_ERR("allocation %u: rejected (type %u %ux%u fmt %u pitch %u size %u)\n", i,
                     info.Type, info.Width, info.Height, info.Format, info.Pitch, info.Size);
            break;
        }
        /* The UMD reads the pitch back from its own copy. */
        RtlCopyMemory(ai->pPrivateDriverData, &info, sizeof(info));

        alloc = (PGMA9_ALLOCATION)Gma9AllocNonPaged(sizeof(*alloc));
        if (alloc == NULL) {
            status = STATUS_NO_MEMORY;
            break;
        }
        alloc->Magic = GMA9_ALLOCATION_MAGIC;
        alloc->Info = info;
        alloc->Pitch = info.Pitch;
        alloc->Size = info.Size;
        alloc->Bpp = info.Bpp;

        primary = info.Type == GMA9_ALLOC_PRIMARY || (info.Flags & GMA9_ALLOC_FLAG_PRIMARY);
        ai->hAllocation = alloc;
        ai->Size = info.Size;
        ai->PitchAlignedSize = 0;
        /* Primaries: 64 KB alignment is more than the 915 plane needs
         * (4 KB), but keeps them away from small allocations. */
        ai->Alignment = primary ? 64 * 1024 : GMA9_PAGE_SIZE;
        ai->HintedBank.Value = 0;
        ai->PreferredSegment.Value = 0;
        /* Win7 checks every writable segment for a shared primary.
         * Only LOCAL advertises CpuVisible. A local preference alone
         * does not exclude the non-CPU-visible aperture from VidMm. */
        if (primary) {
            ai->PreferredSegment.SegmentId0 = GMA9_SEGMENT_LOCAL;
        } else if (info.Type == GMA9_ALLOC_VERTEXBUFFER || info.Type == GMA9_ALLOC_INDEXBUFFER ||
            info.Type == GMA9_ALLOC_STAGING || (info.Flags & GMA9_ALLOC_FLAG_SYSMEM_ONLY)) {
            ai->PreferredSegment.SegmentId0 = GMA9_SEGMENT_APERTURE;
            ai->PreferredSegment.SegmentId1 = GMA9_SEGMENT_LOCAL;
        } else {
            ai->PreferredSegment.SegmentId0 = GMA9_SEGMENT_LOCAL;
            ai->PreferredSegment.SegmentId1 = GMA9_SEGMENT_APERTURE;
        }
        ai->SupportedReadSegmentSet = primary ? GMA9_SEGSET_LOCAL : GMA9_SEGSET_ALL;
        ai->SupportedWriteSegmentSet = ai->SupportedReadSegmentSet;
        if (primary) {
            GMA9_INFO("primary %ux%u pitch=%u bytes=%u read=%x write=%x\n",
                      info.Width, info.Height, info.Pitch, info.Size,
                      ai->SupportedReadSegmentSet, ai->SupportedWriteSegmentSet);
        }
        ai->EvictionSegmentSet = 0;
        ai->MaximumRenamingListLength = 0;
        ai->Flags.Value = 0;
        ai->Flags.CpuVisible = 1;
        ai->pAllocationUsageHint = NULL;
        /* A zero initial priority is invalid, including for CDD surfaces. */
        ai->AllocationPriority = D3DDDI_ALLOCATIONPRIORITY_NORMAL;

        GMA9_TRACE("create alloc %p type %u %ux%u pitch %u size %u\n", alloc, info.Type,
                   info.Width, info.Height, info.Pitch, info.Size);
    }

    if (!NT_SUCCESS(status)) {
        UINT j;
        for (j = 0; j < i; j++) {
            if (arg->pAllocationInfo[j].hAllocation != NULL) {
                Gma9Free(arg->pAllocationInfo[j].hAllocation);
                arg->pAllocationInfo[j].hAllocation = NULL;
            }
        }
    }
    return status;
}

NTSTATUS APIENTRY Gma9DestroyAllocation(CONST HANDLE hAdapter, CONST DXGKARG_DESTROYALLOCATION *arg)
{
    UINT i;
    UNREFERENCED_PARAMETER(hAdapter);
    PAGED_CODE();
    GMA9_INFO("ddi DestroyAllocation\n");
    for (i = 0; i < arg->NumAllocations; i++) {
        PGMA9_ALLOCATION alloc = (PGMA9_ALLOCATION)arg->pAllocationList[i];
        if (alloc != NULL && alloc->Magic == GMA9_ALLOCATION_MAGIC) {
            alloc->Magic = 0;
            Gma9Free(alloc);
        }
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY Gma9DescribeAllocation(CONST HANDLE hAdapter, DXGKARG_DESCRIBEALLOCATION *arg)
{
    PGMA9_ALLOCATION alloc = (PGMA9_ALLOCATION)arg->hAllocation;
    PAGED_CODE();
    GMA9_INFO("ddi DescribeAllocation\n");
    if (alloc == NULL || alloc->Magic != GMA9_ALLOCATION_MAGIC) {
        return STATUS_INVALID_PARAMETER;
    }
    arg->Width = alloc->Info.Width;
    arg->Height = alloc->Info.Height;
    arg->Format = alloc->Info.Format;
    RtlZeroMemory(&arg->MultisampleMethod, sizeof(arg->MultisampleMethod));
    arg->RefreshRate.Numerator = alloc->Info.RefreshRateNum;
    arg->RefreshRate.Denominator = alloc->Info.RefreshRateDen;
    /* 0.3.7: DWM's flip was refused (E_FAIL) right after this call. Its
     * primary carries the runtime's rounded rate (60/1) while the target
     * mode says 65000000/1083264. Describe primaries with the mode's own
     * rate, so the flip compatibility check compares equal values. */
    if (alloc->Info.Type == GMA9_ALLOC_PRIMARY || (alloc->Info.Flags & GMA9_ALLOC_FLAG_PRIMARY)) {
        static LONG lines;
        ULONG num = 0, den = 0;
        Gma9ModeRefresh((PGMA9_ADAPTER)hAdapter, &num, &den);
        if (InterlockedIncrement(&lines) <= 24) {
            GMA9_INFO("describe primary %ux%u fmt %u rate %u/%u -> %u/%u\n", arg->Width, arg->Height,
                      (ULONG)arg->Format, alloc->Info.RefreshRateNum, alloc->Info.RefreshRateDen, num, den);
        }
        ((PGMA9_ADAPTER)hAdapter)->TraceDescNum = alloc->Info.RefreshRateNum;
        ((PGMA9_ADAPTER)hAdapter)->TraceDescDen = alloc->Info.RefreshRateDen;
        ((PGMA9_ADAPTER)hAdapter)->TraceModeNum = num;
        ((PGMA9_ADAPTER)hAdapter)->TraceModeDen = den;
        if (num && den) {
            arg->RefreshRate.Numerator = num;
            arg->RefreshRate.Denominator = den;
        }
    }
    arg->PrivateDriverFormatAttribute = 0;
    return STATUS_SUCCESS;
}

static VOID Gma9FillStdInfo(GMA9_ALLOCINFO *info, ULONG type, ULONG flags, D3DDDIFORMAT fmt,
                            ULONG w, ULONG h)
{
    RtlZeroMemory(info, sizeof(*info));
    info->Version = GMA9_PRIVATE_VERSION;
    info->Type = type;
    info->Flags = flags;
    info->Format = fmt;
    info->Width = w;
    info->Height = h;
    info->Depth = 1;
    info->MipLevels = 1;
    info->Bpp = Gma9FormatBpp(fmt);
    info->Pitch = Gma9ComputePitch(w, info->Bpp, fmt);
    info->Size = GMA9_ALIGN(info->Pitch * GMA9_ALIGN(h, GMA9_HEIGHT_ALIGN), GMA9_SIZE_ALIGN);
}

NTSTATUS APIENTRY Gma9GetStandardAllocationDriverData(CONST HANDLE hAdapter,
                                                      DXGKARG_GETSTANDARDALLOCATIONDRIVERDATA *arg)
{
    GMA9_ALLOCINFO *info = (GMA9_ALLOCINFO *)arg->pAllocationPrivateDriverData;

    UNREFERENCED_PARAMETER(hAdapter);
    PAGED_CODE();
    GMA9_INFO("standard type=%u fill=%u\n", (UINT)arg->StandardAllocationType,
              (UINT)(info != NULL));

    /* First call (NULL buffer) asks for the sizes. */
    if (info == NULL) {
        arg->AllocationPrivateDriverDataSize = sizeof(GMA9_ALLOCINFO);
        arg->ResourcePrivateDriverDataSize = 0;
        return STATUS_SUCCESS;
    }
    if (arg->AllocationPrivateDriverDataSize < sizeof(GMA9_ALLOCINFO)) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    arg->ResourcePrivateDriverDataSize = 0;

    switch (arg->StandardAllocationType) {
    case D3DKMDT_STANDARDALLOCATION_SHAREDPRIMARYSURFACE: {
        D3DKMDT_SHAREDPRIMARYSURFACEDATA *d = arg->pCreateSharedPrimarySurfaceData;
        if (Gma9FormatBpp(d->Format) != 32) {
            return STATUS_INVALID_PARAMETER;
        }
        Gma9FillStdInfo(info, GMA9_ALLOC_PRIMARY,
                        GMA9_ALLOC_FLAG_PRIMARY | GMA9_ALLOC_FLAG_SHARED | GMA9_ALLOC_FLAG_CPU_VISIBLE,
                        d->Format, d->Width, d->Height);
        info->VidPnSourceId = d->VidPnSourceId;
        info->RefreshRateNum = d->RefreshRate.Numerator;
        info->RefreshRateDen = d->RefreshRate.Denominator;
        break;
    }
    case D3DKMDT_STANDARDALLOCATION_SHADOWSURFACE: {
        D3DKMDT_SHADOWSURFACEDATA *d = arg->pCreateShadowSurfaceData;
        if (Gma9FormatBpp(d->Format) == 0) {
            return STATUS_INVALID_PARAMETER;
        }
        Gma9FillStdInfo(info, GMA9_ALLOC_SHADOW, GMA9_ALLOC_FLAG_CPU_VISIBLE,
                        d->Format, d->Width, d->Height);
        d->Pitch = info->Pitch;
        break;
    }
    case D3DKMDT_STANDARDALLOCATION_STAGINGSURFACE: {
        D3DKMDT_STAGINGSURFACEDATA *d = arg->pCreateStagingSurfaceData;
        Gma9FillStdInfo(info, GMA9_ALLOC_STAGING, GMA9_ALLOC_FLAG_CPU_VISIBLE,
                        D3DDDIFMT_A8R8G8B8, d->Width, d->Height);
        d->Pitch = info->Pitch;
        break;
    }
    default:
        /* GDI surfaces are only asked for when GDI hardware
         * acceleration is advertised, which we do not. */
        return STATUS_NOT_SUPPORTED;
    }
    if (info->Width > GMA9_MAX_SURFACE_DIM || info->Height > GMA9_MAX_SURFACE_DIM) {
        return STATUS_INVALID_PARAMETER;
    }
    GMA9_INFO("standard ok type=%u %ux%u fmt=%u pitch=%u bytes=%u\n",
              (UINT)arg->StandardAllocationType, info->Width, info->Height,
              info->Format, info->Pitch, info->Size);
    arg->AllocationPrivateDriverDataSize = sizeof(GMA9_ALLOCINFO);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY Gma9OpenAllocation(CONST HANDLE hDevice, CONST DXGKARG_OPENALLOCATION *arg)
{
    PGMA9_DEVICE dev = (PGMA9_DEVICE)hDevice;
    UINT i;
    NTSTATUS status = STATUS_SUCCESS;

    PAGED_CODE();
    GMA9_INFO("ddi OpenAllocation\n");

    for (i = 0; i < arg->NumAllocations; i++) {
        DXGK_OPENALLOCATIONINFO *oi = &arg->pOpenAllocation[i];
        DXGKARGCB_GETHANDLEDATA gh;
        PGMA9_ALLOCATION alloc;
        PGMA9_OPENED_ALLOCATION o;

        RtlZeroMemory(&gh, sizeof(gh));
        gh.hObject = oi->hAllocation;
        gh.Type = DXGK_HANDLE_ALLOCATION;
        alloc = (PGMA9_ALLOCATION)dev->Adapter->Dxgk.DxgkCbGetHandleData(&gh);
        if (alloc == NULL || alloc->Magic != GMA9_ALLOCATION_MAGIC) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        o = (PGMA9_OPENED_ALLOCATION)Gma9AllocNonPaged(sizeof(*o));
        if (o == NULL) {
            status = STATUS_NO_MEMORY;
            break;
        }
        o->Magic = GMA9_OPENED_MAGIC;
        o->Allocation = alloc;
        o->Device = dev;
        oi->hDeviceSpecificAllocation = o;
        if (dev->Flags.GdiDevice) {
            GMA9_INFO("GDI open ok type=%u pitch=%u bytes=%u\n",
                      alloc->Info.Type, alloc->Pitch, alloc->Size);
        }
    }
    if (!NT_SUCCESS(status)) {
        UINT j;
        GMA9_ERR("open allocation index=%u ret=%08x\n", i, status);
        for (j = 0; j < i; j++) {
            Gma9Free(arg->pOpenAllocation[j].hDeviceSpecificAllocation);
            arg->pOpenAllocation[j].hDeviceSpecificAllocation = NULL;
        }
    }
    return status;
}

NTSTATUS APIENTRY Gma9CloseAllocation(CONST HANDLE hDevice, CONST DXGKARG_CLOSEALLOCATION *arg)
{
    UINT i;
    UNREFERENCED_PARAMETER(hDevice);
    PAGED_CODE();
    GMA9_INFO("ddi CloseAllocation\n");
    for (i = 0; i < arg->NumAllocations; i++) {
        PGMA9_OPENED_ALLOCATION o = (PGMA9_OPENED_ALLOCATION)arg->pOpenHandleList[i];
        if (o != NULL && o->Magic == GMA9_OPENED_MAGIC) {
            o->Magic = 0;
            Gma9Free(o);
        }
    }
    return STATUS_SUCCESS;
}

PGMA9_ALLOCATION Gma9AllocationFromListEntry(const DXGK_ALLOCATIONLIST *e)
{
    PGMA9_OPENED_ALLOCATION o;
    if (e == NULL) {
        return NULL;
    }
    o = (PGMA9_OPENED_ALLOCATION)e->hDeviceSpecificAllocation;
    if (o == NULL || o->Magic != GMA9_OPENED_MAGIC) {
        return NULL;
    }
    return o->Allocation;
}

/* ------------------------------------------------------------------ */
/* Paging window                                                         */
/* ------------------------------------------------------------------ */

/* PASSIVE_LEVEL wait that gives the CPU away (BuildPagingBuffer runs in
 * VidMm's worker thread). */
static VOID Gma9SleepMs(ULONG ms)
{
    LARGE_INTEGER d;
    d.QuadPart = -10000 * (LONGLONG)ms;
    KeDelayExecutionThread(KernelMode, FALSE, &d);
}

static BOOLEAN Gma9FenceDone(PGMA9_ADAPTER a, ULONG fence)
{
    return (LONG)(Gma9HwCompletedFence(a) - fence) >= 0;
}

/* Paging buffer bookkeeping lives in its DMA private data (written by
 * BuildPagingBuffer, never advanced, so every operation of one paging
 * buffer and its SubmitCommand see the same structure):
 *   Reserved[0]  bit mask of window chunks this buffer maps
 *   Reserved[1]  1 once the buffer holds GPU commands
 * SubmitCommand clears Version, so when VidMm reuses the private data
 * for a new paging buffer it starts from zero. */
#define GMA9_PAGING_CHUNKS(p)   ((p)->Reserved[0])
#define GMA9_PAGING_HASGPU(p)   ((p)->Reserved[1])

static GMA9_DMA_PRIVATE *Gma9PagingPrivate(VOID *p, UINT size)
{
    GMA9_DMA_PRIVATE *priv = (GMA9_DMA_PRIVATE *)p;
    if (priv == NULL || size < sizeof(*priv)) {
        return NULL;
    }
    if (priv->Version != GMA9_PRIVATE_VERSION || priv->Type != GMA9_DMA_PAGING) {
        RtlZeroMemory(priv, sizeof(*priv));
        priv->Version = GMA9_PRIVATE_VERSION;
        priv->Type = GMA9_DMA_PAGING;
    }
    return priv;
}

/* Called from SubmitCommand (DISPATCH_LEVEL) for paging buffers: the
 * chunks this buffer maps are now owned by 'fence'. */
VOID Gma9WindowOnPagingSubmit(PGMA9_ADAPTER a, ULONG fence, const VOID *p, UINT size)
{
    GMA9_DMA_PRIVATE *priv = (GMA9_DMA_PRIVATE *)p;
    KIRQL irql;
    ULONG i;

    if (priv == NULL || size < sizeof(*priv) || priv->Version != GMA9_PRIVATE_VERSION ||
        priv->Type != GMA9_DMA_PAGING) {
        return;
    }
    KeAcquireSpinLock(&a->WindowLock, &irql);
    for (i = 0; i < GMA9_WINDOW_CHUNKS; i++) {
        if ((GMA9_PAGING_CHUNKS(priv) & (1u << i)) && a->Window[i].InUse) {
            a->Window[i].Submitted = TRUE;
            a->Window[i].Fence = fence;
        }
    }
    KeReleaseSpinLock(&a->WindowLock, irql);
    if (GMA9_PAGING_HASGPU(priv)) {
        InterlockedIncrement(&a->PagingSubmitted);
    }
    priv->Version = 0;      /* consumed */
}

/* After a GPU reset: nothing is in flight any more. */
VOID Gma9WindowReset(PGMA9_ADAPTER a)
{
    KIRQL irql;
    KeAcquireSpinLock(&a->WindowLock, &irql);
    RtlZeroMemory(a->Window, sizeof(a->Window));
    a->WindowCursor = 0;
    KeReleaseSpinLock(&a->WindowLock, irql);
    InterlockedExchange(&a->PagingSubmitted, a->PagingBuilt);
}

/* Returns a free chunk index, waiting (PASSIVE) for other paging buffers
 * if needed; -1 if the only busy chunks belong to the paging buffer being
 * built (the caller then lets VidMm submit it); -2 on timeout. */
static LONG Gma9WindowAcquire(PGMA9_ADAPTER a, ULONG ownMask)
{
    ULONG tries, i, idx;
    KIRQL irql;

    for (tries = 0; tries < 2000; tries++) {
        KeAcquireSpinLock(&a->WindowLock, &irql);
        for (i = 0; i < GMA9_WINDOW_CHUNKS; i++) {
            GMA9_WINDOW_CHUNK *c;
            idx = (a->WindowCursor + i) % GMA9_WINDOW_CHUNKS;
            c = &a->Window[idx];
            if (!c->InUse || (c->Submitted && Gma9FenceDone(a, c->Fence))) {
                c->InUse = TRUE;
                c->Submitted = FALSE;
                a->WindowCursor = (idx + 1) % GMA9_WINDOW_CHUNKS;
                KeReleaseSpinLock(&a->WindowLock, irql);
                return (LONG)idx;
            }
        }
        KeReleaseSpinLock(&a->WindowLock, irql);
        if (ownMask != 0) {
            return -1;
        }
        if (a->RingHung) {
            return -2;
        }
        Gma9SleepMs(1);
    }
    GMA9_ERR("paging window: no chunk came free\n");
    return -2;
}

static ULONG Gma9WindowMap(PGMA9_ADAPTER a, LONG chunk, PMDL mdl, ULONG firstPage, ULONG pages)
{
    PPFN_NUMBER pfn = MmGetMdlPfnArray(mdl);
    ULONG gpu = a->WindowGpu + (ULONG)chunk * GMA9_WINDOW_CHUNK_PAGES * GMA9_PAGE_SIZE;
    ULONG i;
    for (i = 0; i < pages; i++) {
        Gma9GttWrite(a, gpu + i * GMA9_PAGE_SIZE,
                     GMA9_PTE((ULONG)pfn[firstPage + i] << PAGE_SHIFT));
    }
    Gma9GttFlush(a);
    return gpu;
}

/* ------------------------------------------------------------------ */
/* Linear fill/copy with the blitter                                     */
/* ------------------------------------------------------------------ */

/* Treat memory as a 32 bpp surface 1024 pixels (4 KB) wide. */
#define GMA9_LIN_PITCH      4096u
#define GMA9_LIN_MAX_ROWS   8192u

static ULONG Gma9EmitLinearFill(ULONG *cs, ULONG room, ULONG dst, ULONG bytes, ULONG pattern)
{
    ULONG used = 0, n, rows;
    while (bytes >= GMA9_LIN_PITCH) {
        rows = bytes / GMA9_LIN_PITCH;
        if (rows > GMA9_LIN_MAX_ROWS) {
            rows = GMA9_LIN_MAX_ROWS;
        }
        n = Gma9EmitColorBlt(cs + used, room - used, dst, GMA9_LIN_PITCH, GMA9_BR13_8888,
                             0, 0, GMA9_LIN_PITCH / 4, rows, pattern);
        if (n == 0) {
            return 0;
        }
        used += n;
        dst += rows * GMA9_LIN_PITCH;
        bytes -= rows * GMA9_LIN_PITCH;
    }
    if (bytes >= 4) {
        n = Gma9EmitColorBlt(cs + used, room - used, dst, GMA9_LIN_PITCH, GMA9_BR13_8888,
                             0, 0, bytes / 4, 1, pattern);
        if (n == 0) {
            return 0;
        }
        used += n;
    }
    return used;
}

static ULONG Gma9EmitLinearCopy(ULONG *cs, ULONG room, ULONG dst, ULONG src, ULONG bytes)
{
    ULONG used = 0, n, rows;
    while (bytes >= GMA9_LIN_PITCH) {
        rows = bytes / GMA9_LIN_PITCH;
        if (rows > GMA9_LIN_MAX_ROWS) {
            rows = GMA9_LIN_MAX_ROWS;
        }
        n = Gma9EmitCopyBlt(cs + used, room - used, dst, GMA9_LIN_PITCH, src, GMA9_LIN_PITCH,
                            GMA9_BR13_8888, 0, 0, 0, 0, GMA9_LIN_PITCH / 4, rows);
        if (n == 0) {
            return 0;
        }
        used += n;
        dst += rows * GMA9_LIN_PITCH;
        src += rows * GMA9_LIN_PITCH;
        bytes -= rows * GMA9_LIN_PITCH;
    }
    if (bytes >= 4) {
        n = Gma9EmitCopyBlt(cs + used, room - used, dst, GMA9_LIN_PITCH, src, GMA9_LIN_PITCH,
                            GMA9_BR13_8888, 0, 0, 0, 0, bytes / 4, 1);
        if (n == 0) {
            return 0;
        }
        used += n;
    }
    return used;
}

/* Worst case of one linear op of up to one window chunk: 2 blits. */
#define GMA9_LIN_OP_DWORDS  16u

/* ------------------------------------------------------------------ */
/* BuildPagingBuffer                                                     */
/* ------------------------------------------------------------------ */

/* VidMm can be mapping the paging buffer itself. In that case there
 * is no DMA buffer or private data yet. The DDI guarantees that the
 * indicated aperture range is not being accessed during MMIO updates.
 * Other ranges may still be busy. Do not wait for unrelated fences. */
static NTSTATUS Gma9UpdateAperture(PGMA9_ADAPTER a, DXGKARG_BUILDPAGINGBUFFER *arg)
{
    ULONG segment, first, pages, i, gpu, mdlFirst = 0, dummy = 0;
    ULONG capacity = a->ApertureSegSize / GMA9_PAGE_SIZE;
    PPFN_NUMBER pfn = NULL;
    BOOLEAN map = (arg->Operation == DXGK_OPERATION_MAP_APERTURE_SEGMENT);

    if (map) {
        segment = arg->MapApertureSegment.SegmentId;
        first = (ULONG)arg->MapApertureSegment.OffsetInPages;
        pages = (ULONG)arg->MapApertureSegment.NumberOfPages;
        mdlFirst = arg->MapApertureSegment.MdlOffset;
    } else {
        segment = arg->UnmapApertureSegment.SegmentId;
        first = (ULONG)arg->UnmapApertureSegment.OffsetInPages;
        pages = (ULONG)arg->UnmapApertureSegment.NumberOfPages;
        dummy = GMA9_PTE(arg->UnmapApertureSegment.DummyPage.LowPart);
    }

    /* Do not touch firmware, the local segment or the reserved tail. */
    if (segment != GMA9_SEGMENT_APERTURE || first > capacity ||
        pages > capacity - first || (map && pages && !arg->MapApertureSegment.pMdl)) {
        GMA9_ERR("invalid GTT request seg=%u first=%u pages=%u\n", segment, first, pages);
        return STATUS_INVALID_PARAMETER;
    }
    if (!pages) {
        return STATUS_SUCCESS;
    }
    if (map) {
        pfn = MmGetMdlPfnArray(arg->MapApertureSegment.pMdl);
    }
    gpu = a->ApertureSegBase + first * GMA9_PAGE_SIZE;
    for (i = 0; i < pages; ++i) {
        ULONG pte = map ? GMA9_PTE((ULONG)pfn[mdlFirst + i] << PAGE_SHIFT) : dummy;
        Gma9GttWrite(a, gpu + i * GMA9_PAGE_SIZE, pte);
        if (a->ApertureShadow != NULL) {
            a->ApertureShadow[first + i] = pte;
        }
    }
    Gma9GttFlush(a);
    if (map) {
        InterlockedIncrement(&a->TraceMap);
    } else {
        InterlockedIncrement(&a->TraceUnmap);
    }
    GMA9_INFO("GTT op=%u seg=%u first=%u pages=%u ok\n",
              (ULONG)arg->Operation, segment, first, pages);
    return STATUS_SUCCESS;
}

static NTSTATUS Gma9PagingTransfer(PGMA9_ADAPTER a, DXGKARG_BUILDPAGINGBUFFER *arg,
                                   GMA9_DMA_PRIVATE *priv, ULONG *cs, ULONG room,
                                   ULONG *usedOut)
{
    ULONG total = (ULONG)arg->Transfer.TransferSize;
    ULONG done = arg->MultipassOffset;   /* bytes finished in earlier passes */
    ULONG used = 0;
    BOOLEAN srcMdl = arg->Transfer.Source.SegmentId == 0;
    BOOLEAN dstMdl = arg->Transfer.Destination.SegmentId == 0;
    ULONG srcBase = 0, dstBase = 0;

    if (srcMdl && dstMdl) {
        return STATUS_INVALID_PARAMETER;   /* VidMm never asks for this */
    }
    if (!srcMdl) {
        srcBase = arg->Transfer.Source.SegmentAddress.LowPart + arg->Transfer.TransferOffset;
    }
    if (!dstMdl) {
        dstBase = arg->Transfer.Destination.SegmentAddress.LowPart + arg->Transfer.TransferOffset;
    }

    cs[used++] = GMA9_MI_FLUSH;           /* earlier rendering must land first */

    while (done < total) {
        ULONG piece = total - done;
        ULONG src, dst, n;

        if (room - used < GMA9_LIN_OP_DWORDS) {
            break;
        }
        if (srcMdl || dstMdl) {
            LONG chunk;
            ULONG firstPage, pages;
            if (piece > GMA9_WINDOW_CHUNK_PAGES * GMA9_PAGE_SIZE) {
                piece = GMA9_WINDOW_CHUNK_PAGES * GMA9_PAGE_SIZE;
            }
            chunk = Gma9WindowAcquire(a, GMA9_PAGING_CHUNKS(priv));
            if (chunk == -2) {
                *usedOut = used;
                return STATUS_UNSUCCESSFUL;
            }
            if (chunk < 0) {
                break;
            }
            GMA9_PAGING_CHUNKS(priv) |= 1u << chunk;
            /* MdlOffset is in pages and the transfer offset does not
             * apply to the MDL side (WDK DXGKARG_BUILDPAGINGBUFFER). */
            firstPage = arg->Transfer.MdlOffset + done / GMA9_PAGE_SIZE;
            pages = (piece + GMA9_PAGE_SIZE - 1) / GMA9_PAGE_SIZE;
            if (srcMdl) {
                src = Gma9WindowMap(a, chunk, arg->Transfer.Source.pMdl, firstPage, pages);
                dst = dstBase + done;
            } else {
                src = srcBase + done;
                dst = Gma9WindowMap(a, chunk, arg->Transfer.Destination.pMdl, firstPage, pages);
            }
        } else {
            if (piece > GMA9_LIN_MAX_ROWS * GMA9_LIN_PITCH) {
                piece = GMA9_LIN_MAX_ROWS * GMA9_LIN_PITCH;
            }
            src = srcBase + done;
            dst = dstBase + done;
        }
        n = Gma9EmitLinearCopy(cs + used, room - used, dst, src, piece);
        if (n == 0) {
            break;      /* cannot happen given the check above */
        }
        used += n;
        done += piece;
    }

    *usedOut = used;
    if (done < total) {
        arg->MultipassOffset = done;
        return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY Gma9BuildPagingBuffer(CONST HANDLE hAdapter, DXGKARG_BUILDPAGINGBUFFER *arg)
{
    PGMA9_ADAPTER a = (PGMA9_ADAPTER)hAdapter;
    ULONG *cs = (ULONG *)arg->pDmaBuffer;
    ULONG room, used = 0;
    NTSTATUS status = STATUS_SUCCESS;
    GMA9_DMA_PRIVATE *priv;

    PAGED_CODE();
    a->TraceLastOp = (ULONG)arg->Operation;
    GMA9_INFO("ddi BuildPagingBuffer op=%u bytes=%u priv=%u\n",
              (ULONG)arg->Operation, arg->DmaSize, arg->DmaBufferPrivateDataSize);

    /* Operations below do not emit a batch or consume private data. */
    switch (arg->Operation) {
    case DXGK_OPERATION_MAP_APERTURE_SEGMENT:
    case DXGK_OPERATION_UNMAP_APERTURE_SEGMENT:
        return Gma9UpdateAperture(a, arg);
    case DXGK_OPERATION_DISCARD_CONTENT:
    case DXGK_OPERATION_READ_PHYSICAL:
    case DXGK_OPERATION_WRITE_PHYSICAL:
        return STATUS_SUCCESS;
    default:
        break;
    }

    priv = Gma9PagingPrivate(arg->pDmaBufferPrivateData, arg->DmaBufferPrivateDataSize);
    if (priv == NULL) {
        GMA9_ERR("paging buffer without private data\n");
        return STATUS_INVALID_PARAMETER;
    }

    if (arg->DmaSize < GMA9_DMA_TAIL_RESERVE + 4 * (1 + GMA9_LIN_OP_DWORDS)) {
        return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
    }
    room = (arg->DmaSize - GMA9_DMA_TAIL_RESERVE) / 4;

    switch (arg->Operation) {
    case DXGK_OPERATION_TRANSFER:
        status = Gma9PagingTransfer(a, arg, priv, cs, room, &used);
        break;

    case DXGK_OPERATION_FILL: {
        ULONG dst = arg->Fill.Destination.SegmentAddress.LowPart;
        ULONG size = (ULONG)arg->Fill.FillSize;
        ULONG done = arg->MultipassOffset;
        cs[used++] = GMA9_MI_FLUSH;
        while (done < size) {
            ULONG piece = size - done, n;
            if (piece > GMA9_LIN_MAX_ROWS * GMA9_LIN_PITCH) {
                piece = GMA9_LIN_MAX_ROWS * GMA9_LIN_PITCH;
            }
            if (room - used < GMA9_LIN_OP_DWORDS) {
                break;
            }
            n = Gma9EmitLinearFill(cs + used, room - used, dst + done, piece, arg->Fill.FillPattern);
            if (n == 0) {
                break;
            }
            used += n;
            done += piece;
        }
        if (done < size) {
            arg->MultipassOffset = done;
            status = STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
        }
        break;
    }

    default:
        GMA9_ERR("paging operation %u not supported\n", arg->Operation);
        return STATUS_NOT_SUPPORTED;
    }

    /* Each operation owns its trailer. Patch terminates only the last
     * operation of each submission, even when another one follows it. */
    if (used != 0) {
        used += Gma9EmitTail(cs, room + GMA9_DMA_TAIL_RESERVE / 4, used);
        arg->pDmaBuffer = (PUCHAR)arg->pDmaBuffer + used * 4;
        if (!GMA9_PAGING_HASGPU(priv)) {
            GMA9_PAGING_HASGPU(priv) = 1;
            InterlockedIncrement(&a->PagingBuilt);
        }
    }
    return status;
}
