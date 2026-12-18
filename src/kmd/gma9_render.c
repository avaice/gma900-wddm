/*
 * gma9_render.c - devices, contexts, Render, Patch and Present.
 *
 * Command protocol (gma9_shared.h): the UMD writes raw Gen3 commands with
 * every graphics address written as 0 and described by a patch entry.
 * Render copies whole commands into the DMA buffer (refusing MI commands
 * other than MI_NOOP/MI_FLUSH), prepatch resolves resident addresses, and every
 * DMA buffer ends with MI_FLUSH + MI_BATCH_BUFFER_END within the bytes
 * reported to VidMm. SubmitCommand starts it as a non-secure batch.
 *
 * Command lengths follow the Gen3 encodings as used by Mesa's i915 driver
 * and its batch decoder (intel_decode.c) and the "Intel 915G/915GM
 * Graphics Programmer's Reference" (Volume 1, 2D and 3D instruction
 * formats); see each case below.
 *
 * Copyright (c) 2026 the gma9 authors. MIT license.
 */
#include "gma9kmd.h"

#pragma alloc_text(PAGE, Gma9CreateDevice)
#pragma alloc_text(PAGE, Gma9DestroyDevice)
#pragma alloc_text(PAGE, Gma9CreateContext)
#pragma alloc_text(PAGE, Gma9DestroyContext)
#pragma alloc_text(PAGE, Gma9Render)
#pragma alloc_text(PAGE, Gma9Present)

/* ------------------------------------------------------------------ */
/* Emit helpers (nonpaged: also used by BuildPagingBuffer callers)      */
/* ------------------------------------------------------------------ */

static ULONG Gma9BltCmdFlags(ULONG br13Depth)
{
    /* With 32 bpp the blitter must be told to write all channels
     * (Mesa intel_blit.c does the same for cpp == 4). */
    return br13Depth == GMA9_BR13_8888 ? (GMA9_XY_BLT_WRITE_ALPHA | GMA9_XY_BLT_WRITE_RGB) : 0;
}

ULONG Gma9EmitColorBlt(ULONG *cs, ULONG room, ULONG dstAddr, ULONG pitch,
                       ULONG br13Depth, ULONG x1, ULONG y1, ULONG x2, ULONG y2,
                       ULONG color)
{
    if (room < 6) {
        return 0;
    }
    cs[0] = GMA9_XY_COLOR_BLT | Gma9BltCmdFlags(br13Depth);
    cs[1] = br13Depth | GMA9_ROP_PATCOPY | (pitch & 0xffff);
    cs[2] = (y1 << 16) | (x1 & 0xffff);
    cs[3] = (y2 << 16) | (x2 & 0xffff);     /* exclusive */
    cs[4] = dstAddr;
    cs[5] = color;
    return 6;
}

ULONG Gma9EmitCopyBlt(ULONG *cs, ULONG room, ULONG dstAddr, ULONG dstPitch,
                      ULONG srcAddr, ULONG srcPitch, ULONG br13Depth,
                      ULONG dx, ULONG dy, ULONG sx, ULONG sy, ULONG w, ULONG h)
{
    if (room < 8) {
        return 0;
    }
    cs[0] = GMA9_XY_SRC_COPY_BLT | Gma9BltCmdFlags(br13Depth);
    cs[1] = br13Depth | GMA9_ROP_SRCCOPY | (dstPitch & 0xffff);
    cs[2] = (dy << 16) | (dx & 0xffff);
    cs[3] = ((dy + h) << 16) | ((dx + w) & 0xffff);
    cs[4] = dstAddr;
    cs[5] = (sy << 16) | (sx & 0xffff);
    cs[6] = srcPitch & 0xffff;
    cs[7] = srcAddr;
    return 8;
}

/* Count this trailer in the submitted length. Patch turns the final
 * NOOP into END for the requested interval only. */
ULONG Gma9EmitTail(ULONG *cs, ULONG room, ULONG usedDwords)
{
    if (usedDwords > room || room - usedDwords < 2) {
        return 0;
    }
    cs[usedDwords] = GMA9_MI_FLUSH;
    cs[usedDwords + 1] = GMA9_MI_NOOP;
    return 2;
}

static VOID Gma9WriteDmaPrivate(VOID *p, UINT size, ULONG type)
{
    GMA9_DMA_PRIVATE *priv = (GMA9_DMA_PRIVATE *)p;
    if (priv == NULL || size < sizeof(*priv)) {
        return;
    }
    RtlZeroMemory(priv, sizeof(*priv));
    priv->Version = GMA9_PRIVATE_VERSION;
    priv->Type = type;
}

/* ------------------------------------------------------------------ */
/* Devices and contexts                                                  */
/* ------------------------------------------------------------------ */

NTSTATUS APIENTRY Gma9CreateDevice(CONST HANDLE hAdapter, DXGKARG_CREATEDEVICE *arg)
{
    PGMA9_DEVICE dev;
    PAGED_CODE();
    GMA9_INFO("ddi CreateDevice system=%u gdi=%u\n",
              (ULONG)arg->Flags.SystemDevice, (ULONG)arg->Flags.GdiDevice);

    dev = (PGMA9_DEVICE)Gma9AllocNonPaged(sizeof(*dev));
    if (dev == NULL) {
        return STATUS_NO_MEMORY;
    }
    dev->Magic = GMA9_DEVICE_MAGIC;
    dev->Adapter = (PGMA9_ADAPTER)hAdapter;
    dev->hRtDevice = arg->hDevice;
    dev->Flags = arg->Flags;
    /* SchedulingCaps.MultiEngineAware selects Flags, not pInfo. */
    InterlockedIncrement(&dev->Adapter->TraceDevice);
    arg->hDevice = dev;
    GMA9_TRACE("create device %p flags 0x%x\n", dev, dev->Flags.Value);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY Gma9DestroyDevice(CONST HANDLE hDevice)
{
    PGMA9_DEVICE dev = (PGMA9_DEVICE)hDevice;
    PAGED_CODE();
    GMA9_INFO("ddi DestroyDevice\n");
    if (dev != NULL && dev->Magic == GMA9_DEVICE_MAGIC) {
        dev->Magic = 0;
        Gma9Free(dev);
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY Gma9CreateContext(CONST HANDLE hDevice, DXGKARG_CREATECONTEXT *arg)
{
    PGMA9_DEVICE dev = (PGMA9_DEVICE)hDevice;
    PGMA9_CONTEXT ctx;
    ULONG flags = 0;

    PAGED_CODE();
    GMA9_INFO("ddi CreateContext node=%u system=%u private=%u\n",
              arg->NodeOrdinal, (ULONG)arg->Flags.SystemContext, arg->PrivateDriverDataSize);

    if (dev == NULL || dev->Magic != GMA9_DEVICE_MAGIC || arg->NodeOrdinal != 0 ||
        (arg->PrivateDriverDataSize != 0 && arg->pPrivateDriverData == NULL)) {
        GMA9_ERR("context: invalid device, node or private buffer\n");
        return STATUS_INVALID_PARAMETER;
    }
    if (arg->pPrivateDriverData != NULL && arg->PrivateDriverDataSize != 0) {
        GMA9_CREATECONTEXT *cc = (GMA9_CREATECONTEXT *)arg->pPrivateDriverData;
        if (arg->PrivateDriverDataSize != sizeof(*cc) || cc->Version != GMA9_PRIVATE_VERSION) {
            GMA9_ERR("create context: bad private data (%u bytes)\n", arg->PrivateDriverDataSize);
            return STATUS_INVALID_PARAMETER;
        }
        flags = cc->Flags;
    }
    if ((flags & GMA9_CONTEXT_FLAG_3D) && (!dev->Adapter->Enable3D || dev->Adapter->Quarantine3D)) {
        flags &= ~GMA9_CONTEXT_FLAG_3D;     /* Render will refuse 3D commands */
    }

    ctx = (PGMA9_CONTEXT)Gma9AllocNonPaged(sizeof(*ctx));
    if (ctx == NULL) {
        GMA9_ERR("context: allocation failed\n");
        return STATUS_NO_MEMORY;
    }
    ctx->Magic = GMA9_CONTEXT_MAGIC;
    ctx->Device = dev;
    ctx->NodeOrdinal = arg->NodeOrdinal;
    ctx->RtFlags = arg->Flags;
    ctx->Flags = flags;
    if (flags & GMA9_CONTEXT_FLAG_3D) InterlockedIncrement(&dev->Adapter->TraceCtx3D);

    RtlZeroMemory(&arg->ContextInfo, sizeof(arg->ContextInfo));
    arg->ContextInfo.DmaBufferSize = GMA9_DMA_BUFFER_SIZE;
    arg->ContextInfo.DmaBufferSegmentSet = 1u << (GMA9_SEGMENT_APERTURE - 1);
    arg->ContextInfo.DmaBufferPrivateDataSize = sizeof(GMA9_DMA_PRIVATE);
    arg->ContextInfo.AllocationListSize = GMA9_ALLOCATION_LIST_SIZE;
    arg->ContextInfo.PatchLocationListSize = GMA9_PATCH_LIST_SIZE;
    InterlockedIncrement(&dev->Adapter->TraceContext);
    arg->hContext = ctx;
    GMA9_INFO("context ok dma=%u set=%x alloc=%u patch=%u\n",
              arg->ContextInfo.DmaBufferSize, arg->ContextInfo.DmaBufferSegmentSet,
              arg->ContextInfo.AllocationListSize, arg->ContextInfo.PatchLocationListSize);
    GMA9_TRACE("create context %p (system %u, flags 0x%x)\n", ctx,
               arg->Flags.SystemContext, flags);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY Gma9DestroyContext(CONST HANDLE hContext)
{
    PGMA9_CONTEXT ctx = (PGMA9_CONTEXT)hContext;
    PAGED_CODE();
    GMA9_INFO("ddi DestroyContext\n");
    if (ctx != NULL && ctx->Magic == GMA9_CONTEXT_MAGIC) {
        ctx->Magic = 0;
        Gma9Free(ctx);
    }
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Render                                                                */
/* ------------------------------------------------------------------ */

/* Length in dwords of the command at p[0], or 0 if it is not allowed.
 * allow3D: context was created with 3D enabled. */
static ULONG Gma9CmdLength(const ULONG *p, ULONG avail, BOOLEAN allow3D)
{
    ULONG dw = p[0];
    ULONG len;

    switch (GMA9_CMD_TYPE(dw)) {
    case GMA9_CMD_TYPE_MI:
        /* Only MI_NOOP and MI_FLUSH: everything else is either privileged
         * or the KMD's job (batch start/end, interrupts, stores). */
        if (GMA9_MI_OPCODE(dw) == 0x00 || GMA9_MI_OPCODE(dw) == 0x04) {
            len = 1;
        } else {
            return 0;
        }
        break;

    case GMA9_CMD_TYPE_2D:
        /* 2D client: dword length - 2 in bits 7:0. */
        len = (dw & 0xff) + 2;
        break;

    case GMA9_CMD_TYPE_3D: {
        ULONG sub = (dw >> 24) & 0x1f;
        if (!allow3D) {
            return 0;
        }
        if (sub == 0x1f) {
            /* 3DPRIMITIVE. Inline: vertex dwords - 1 in bits 15:0.
             * Indirect (bit 23): sequential takes one more dword (the
             * start vertex); indexed (bit 17) is followed by the 16-bit
             * indices, two per dword (Mesa i915 render path).
             * TODO(hw-verify): checked against Mesa only. */
            ULONG count = dw & 0xffff;
            if (dw & (1u << 23)) {
                len = (dw & (1u << 17)) ? 1 + (count + 1) / 2 : 2;
            } else {
                len = count + 2;
            }
        } else if (sub == 0x1d) {
            /* 3DSTATE with dword length - 2 in the low bits; the field is
             * 4 bits for LOAD_STATE_IMMEDIATE_1 (flags above it), 9 bits
             * for PIXEL_SHADER_PROGRAM, 8 bits otherwise. */
            ULONG op = (dw >> 16) & 0xff;
            if (op == 0x04) {
                len = (dw & 0xf) + 2;
            } else if (op == 0x05) {
                len = (dw & 0x1ff) + 2;
            } else {
                len = (dw & 0xff) + 2;
            }
        } else if (sub <= 0x1c) {
            len = 1;    /* single-dword state (modes, AA, fog colour...) */
        } else {
            return 0;
        }
        break;
    }

    default:
        return 0;
    }
    return len <= avail ? len : 0;
}

/* WDDM 1.0: a nonzero SegmentId is a request to resolve the reference
 * NOW. VidMm need not call Patch for an unchanged allocation. Keep every
 * output entry so a later migration can still replace the address. */
static BOOLEAN Gma9Prepatch(PGMA9_ADAPTER a, ULONG *dma, ULONG words,
                            const DXGK_ALLOCATIONLIST *list,
                            const D3DDDI_PATCHLOCATIONLIST *patch, ULONG count,
                            BOOLEAN present)
{
    ULONG i, known = 0, src = 0, dst = 0;
    for (i = 0; i < count; ++i) {
        const D3DDDI_PATCHLOCATIONLIST *p = &patch[i];
        const DXGK_ALLOCATIONLIST *al = &list[p->AllocationIndex];
        ULONG base, size, addr;
        if ((p->PatchOffset & 3) || p->PatchOffset / 4 >= words) return FALSE;
        if (!al->SegmentId) {
            dma[p->PatchOffset / 4] = 0;
            continue;
        }
        if (al->SegmentId == GMA9_SEGMENT_LOCAL) {
            base = a->LocalBase;
            size = a->LocalSize;
        } else if (al->SegmentId == GMA9_SEGMENT_APERTURE) {
            base = a->ApertureSegBase;
            size = a->ApertureSegSize;
        } else return FALSE;
        addr = al->PhysicalAddress.LowPart;
        if (al->PhysicalAddress.HighPart || addr < base || addr - base >= size ||
            p->AllocationOffset >= size - (addr - base)) return FALSE;
        dma[p->PatchOffset / 4] = addr + p->AllocationOffset;
        if (p->AllocationIndex == DXGK_PRESENT_SOURCE_INDEX) src = addr;
        if (p->AllocationIndex == DXGK_PRESENT_DESTINATION_INDEX) dst = addr;
        ++known;
    }
    if (present && count) {
        a->TracePreSrc = src;
        a->TracePreDst = dst;
        if (known == count) InterlockedIncrement(&a->TracePreReady);
        else InterlockedIncrement(&a->TracePreDeferred);
    }
    return TRUE;
}

NTSTATUS APIENTRY Gma9Render(CONST HANDLE hContext, DXGKARG_RENDER *arg)
{
    PGMA9_CONTEXT ctx = (PGMA9_CONTEXT)hContext;
    const ULONG *cmd = (const ULONG *)arg->pCommand;
    ULONG *dma = (ULONG *)arg->pDmaBuffer;
    ULONG total, startDw, pos, room, outDw = 0, len, i, nPatch = 0;
    ULONG endByte, split = 0, nextPatch = 0;
    BOOLEAN haveBlt = FALSE, has3D = FALSE, hasDraw = FALSE;
    BOOLEAN allow3D;

    PAGED_CODE();
    GMA9_INFO("ddi Render\n");

    if (ctx == NULL || ctx->Magic != GMA9_CONTEXT_MAGIC) {
        return STATUS_INVALID_PARAMETER;
    }
    allow3D = (ctx->Flags & GMA9_CONTEXT_FLAG_3D) != 0;

    if ((arg->CommandLength & 3) != 0 || (arg->MultipassOffset & 3) != 0 ||
        arg->MultipassOffset > arg->CommandLength) {
        return STATUS_INVALID_PARAMETER;
    }
    if (arg->DmaSize < GMA9_DMA_TAIL_RESERVE + 4) {
        return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
    }
    total = arg->CommandLength / 4;
    startDw = arg->MultipassOffset / 4;
    room = (arg->DmaSize - GMA9_DMA_TAIL_RESERVE) / 4;

    /* This UMD emits relocations in command order. Discard caller split
     * hints: only the KMD knows the locations of the reserved trailers. */
    if ((total && (!cmd || !dma)) || (arg->PatchLocationListInSize &&
        (!arg->pPatchLocationListIn || !arg->pPatchLocationListOut || !arg->pAllocationList)))
        return STATUS_INVALID_PARAMETER;
    for (i = 0; i < arg->PatchLocationListInSize; ++i) {
        ULONG off = arg->pPatchLocationListIn[i].PatchOffset;
        if ((off & 3) || off >= arg->CommandLength ||
            (i && off <= arg->pPatchLocationListIn[i-1].PatchOffset))
            return STATUS_INVALID_PARAMETER;
        if (off < arg->MultipassOffset) ++nextPatch;
    }
    /* Take whole commands while they fit. */
    pos = startDw;
    while (pos < total) {
        BOOLEAN blt = !allow3D && GMA9_CMD_TYPE(cmd[pos]) == GMA9_CMD_TYPE_2D;
        ULONG extra = (blt && haveBlt) ? 2 + (outDw & 1) : 0;
        len = Gma9CmdLength(cmd + pos, total - pos, allow3D);
        if (len == 0) {
            ctx->Device->Adapter->TraceBadCmd = cmd[pos];
            InterlockedIncrement(&ctx->Device->Adapter->TraceRejected);
            GMA9_ERR("render: refused command 0x%08x at byte %u\n", cmd[pos], pos * 4);
            return STATUS_ILLEGAL_INSTRUCTION;
        }
        if (len + extra > room - outDw) break;
        if (extra) {
            if (outDw & 1) dma[outDw++] = GMA9_MI_NOOP;
            outDw += Gma9EmitTail(dma, room, outDw);
            split = outDw * 4;
        }
        if (GMA9_CMD_TYPE(cmd[pos]) == GMA9_CMD_TYPE_3D) {
            has3D = TRUE;
            if (((cmd[pos] >> 24) & 0x1f) == 0x1f) hasDraw = TRUE;
        }
        if (blt) haveBlt = TRUE;
        RtlCopyMemory(dma + outDw, cmd + pos, len * 4);
        while (nextPatch < arg->PatchLocationListInSize &&
               arg->pPatchLocationListIn[nextPatch].PatchOffset / 4 < pos + len) {
            const D3DDDI_PATCHLOCATIONLIST *in = &arg->pPatchLocationListIn[nextPatch++];
            PGMA9_ALLOCATION alloc;
            if (in->PatchOffset / 4 <= pos || in->AllocationIndex >= arg->AllocationListSize ||
                nPatch >= arg->PatchLocationListOutSize) return STATUS_INVALID_PARAMETER;
            alloc = Gma9AllocationFromListEntry(&arg->pAllocationList[in->AllocationIndex]);
            if (!alloc || in->AllocationOffset >= alloc->Size) return STATUS_INVALID_PARAMETER;
            arg->pPatchLocationListOut[nPatch] = *in;
            arg->pPatchLocationListOut[nPatch].PatchOffset = (outDw + in->PatchOffset/4 - pos) * 4;
            arg->pPatchLocationListOut[nPatch].SplitOffset = split;
            ++nPatch;
        }
        outDw += len;
        pos += len;
    }
    if (pos == startDw && pos < total) {
        GMA9_ERR("render: command at byte %u larger than the DMA buffer\n", pos * 4);
        return STATUS_INVALID_PARAMETER;
    }
    if (!Gma9Prepatch(ctx->Device->Adapter, dma, outDw, arg->pAllocationList,
                      arg->pPatchLocationListOut, nPatch, FALSE)) return STATUS_INVALID_PARAMETER;
    if (has3D) InterlockedIncrement(&ctx->Device->Adapter->TraceBatch3D);
    if (hasDraw) InterlockedIncrement(&ctx->Device->Adapter->TraceDrawBatches);
    endByte = pos * 4;
    outDw += Gma9EmitTail(dma, room + GMA9_DMA_TAIL_RESERVE / 4, outDw);
    dma[outDw - 1] = GMA9_MI_BATCH_BUFFER_END;
    Gma9WriteDmaPrivate(arg->pDmaBufferPrivateData, arg->DmaBufferPrivateDataSize, GMA9_DMA_RENDER);

    arg->pDmaBuffer = dma + outDw;
    arg->pPatchLocationListOut += nPatch;

    if (pos < total) {
        arg->MultipassOffset = endByte;
        return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
    }
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Patch (nonpaged: VidMm may call it from its scheduler thread with     */
/* locks held; SAL says PASSIVE, but it is cheap to be safe)             */
/* ------------------------------------------------------------------ */

/* Both Patch and Submit must return success on Win7. Quarantine a broken
 * stream until the scheduler resets it. Never manufacture a GPU completion. */
static BOOLEAN Gma9PatchRange(PGMA9_ADAPTER a, CONST DXGKARG_PATCH *arg)
{
    ULONG *dma = (ULONG *)arg->pDmaBuffer;
    ULONG lo = arg->DmaBufferSubmissionStartOffset;
    ULONG hi = arg->DmaBufferSubmissionEndOffset;
    UINT first = arg->PatchLocationListSubmissionStart;
    UINT count = arg->PatchLocationListSubmissionLength;
    UINT i, end;

    if (arg->Flags.NullRendering) return TRUE;
    if (first > arg->PatchLocationListSize || count > arg->PatchLocationListSize - first ||
        lo > hi || hi > arg->DmaBufferSize || ((hi | lo) & 3)) return FALSE;
    if (lo == hi) return count == 0;
    if (!dma || hi - lo < 8 || (count && (!arg->pPatchLocationList || !arg->pAllocationList)))
        return FALSE;
    if (dma[hi/4-2] != GMA9_MI_FLUSH ||
        (dma[hi/4-1] != GMA9_MI_NOOP && dma[hi/4-1] != GMA9_MI_BATCH_BUFFER_END))
        return FALSE;

    /* Validate the complete active list before modifying a single address.
     * The input list can also contain allocations for other submissions. */
    end = first + count;
    for (i = first; i < end; ++i) {
        const D3DDDI_PATCHLOCATIONLIST *p = &arg->pPatchLocationList[i];
        const DXGK_ALLOCATIONLIST *al;
        ULONG base, size, addr;
        if (p->AllocationIndex >= arg->AllocationListSize || (p->PatchOffset & 3) ||
            p->PatchOffset < lo || p->PatchOffset >= hi - 8 ||
            p->SplitOffset < lo || p->SplitOffset > p->PatchOffset || (p->SplitOffset & 7))
            return FALSE;
        if (p->SplitOffset > lo) {
            ULONG j = p->SplitOffset / 4;
            if (p->SplitOffset - lo < 8 || dma[j-2] != GMA9_MI_FLUSH ||
                (dma[j-1] != GMA9_MI_NOOP && dma[j-1] != GMA9_MI_BATCH_BUFFER_END))
                return FALSE;
        }
        al = &arg->pAllocationList[p->AllocationIndex];
        if (al->SegmentId == GMA9_SEGMENT_LOCAL) {
            base = a->LocalBase;
            size = a->LocalSize;
        } else if (al->SegmentId == GMA9_SEGMENT_APERTURE) {
            base = a->ApertureSegBase;
            size = a->ApertureSegSize;
        } else return FALSE;
        addr = al->PhysicalAddress.LowPart;
        if (al->PhysicalAddress.HighPart || addr < base || addr - base >= size ||
            p->AllocationOffset >= size - (addr - base)) return FALSE;
    }
    for (i = first; i < end; ++i) {
        const D3DDDI_PATCHLOCATIONLIST *p = &arg->pPatchLocationList[i];
        const DXGK_ALLOCATIONLIST *al = &arg->pAllocationList[p->AllocationIndex];
        if (p->SplitOffset > lo) dma[p->SplitOffset/4-1] = GMA9_MI_NOOP;
        dma[p->PatchOffset/4] = al->PhysicalAddress.LowPart + p->AllocationOffset;
    }
    if (arg->Flags.Present && count) {
        const GMA9_DMA_PRIVATE *priv = (const GMA9_DMA_PRIVATE *)arg->pDmaBufferPrivateData;
        ULONG src = 0, dst = 0;
        for (i = first; i < end; ++i) {
            const D3DDDI_PATCHLOCATIONLIST *p = &arg->pPatchLocationList[i];
            if (p->AllocationIndex == DXGK_PRESENT_SOURCE_INDEX)
                src = arg->pAllocationList[p->AllocationIndex].PhysicalAddress.LowPart;
            if (p->AllocationIndex == DXGK_PRESENT_DESTINATION_INDEX)
                dst = arg->pAllocationList[p->AllocationIndex].PhysicalAddress.LowPart;
        }
        /* Pair the two addresses only for an identity shadow-to-primary
         * present. Dirty rectangles can leave intentional differences.
         * Do not use this diagnostic to redirect or overwrite pixels. */
        InterlockedIncrement(&a->TraceCopySeq);
        a->TraceCopyPitch = 0;
        if (priv && arg->DmaBufferPrivateDataSize >= sizeof(*priv) &&
            priv->Version == GMA9_PRIVATE_VERSION && priv->Type == GMA9_DMA_PRESENT &&
            priv->Reserved[0] && src != dst &&
            arg->AllocationListSize > DXGK_PRESENT_DESTINATION_INDEX &&
            arg->pAllocationList[DXGK_PRESENT_SOURCE_INDEX].SegmentId == GMA9_SEGMENT_LOCAL &&
            arg->pAllocationList[DXGK_PRESENT_DESTINATION_INDEX].SegmentId == GMA9_SEGMENT_LOCAL) {
            a->TraceCopySrc = src;
            a->TraceCopyDst = dst;
            a->TraceCopyFence = arg->SubmissionFenceId;
            a->TraceCopyPitch = priv->Reserved[0];
        }
        InterlockedIncrement(&a->TraceCopySeq);
        a->TraceBltSrc = src;
        a->TraceBltDst = dst;
        InterlockedIncrement(&a->TracePresentPatch);
    }
    dma[hi/4-1] = GMA9_MI_BATCH_BUFFER_END;
    return TRUE;
}

NTSTATUS APIENTRY Gma9Patch(CONST HANDLE hAdapter, CONST DXGKARG_PATCH *arg)
{
    PGMA9_ADAPTER a = (PGMA9_ADAPTER)hAdapter;
    KIRQL irql;
    if (!Gma9PatchRange(a, arg)) {
        KeAcquireSpinLock(&a->RingLock, &irql);
        a->RingHung = TRUE;
        KeReleaseSpinLock(&a->RingLock, irql);
        GMA9_ERR("patch blocked fence=%u range=%u..%u size=%u list=%u+%u/%u\n",
                 arg->SubmissionFenceId, arg->DmaBufferSubmissionStartOffset,
                 arg->DmaBufferSubmissionEndOffset, arg->DmaBufferSize,
                 arg->PatchLocationListSubmissionStart, arg->PatchLocationListSubmissionLength,
                 arg->PatchLocationListSize);
    }
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Present                                                               */
/* ------------------------------------------------------------------ */

static ULONG Gma9Br13ForBpp(ULONG bpp)
{
    switch (bpp) {
    case 32: return GMA9_BR13_8888;
    case 16: return GMA9_BR13_565;
    case 8:  return GMA9_BR13_8BPP;
    default: return 0xffffffff;
    }
}

static VOID Gma9AddPatch(D3DDDI_PATCHLOCATIONLIST *out, UINT index, ULONG offset)
{
    RtlZeroMemory(out, sizeof(*out));
    out->AllocationIndex = index;
    out->AllocationOffset = 0;
    out->PatchOffset = offset;
}

/* Clips r to the surface; returns FALSE if nothing is left. */
static BOOLEAN Gma9ClipRect(RECT *r, PGMA9_ALLOCATION s)
{
    if (r->left < 0) r->left = 0;
    if (r->top < 0) r->top = 0;
    if (r->right > (LONG)s->Info.Width) r->right = (LONG)s->Info.Width;
    if (r->bottom > (LONG)s->Info.Height) r->bottom = (LONG)s->Info.Height;
    return r->right > r->left && r->bottom > r->top;
}

/* Point sampling on the 2D engine. Each tile is self-contained on the
 * single ring. Copy columns into private scratch, then rows to the target.
 * Never keep scratch contents across submissions or preemption. */
static NTSTATUS Gma9Stretch(PGMA9_CONTEXT ctx, DXGKARG_PRESENT *arg,
                            PGMA9_ALLOCATION src, PGMA9_ALLOCATION dst, ULONG br13)
{
    PGMA9_ADAPTER a;
    RECT s = arg->SrcRect, d = arg->DstRect, clip;
    ULONG sw, sh, dw, dh, num, k, x, y, w, h, sy, last, i, tmp;
    ULONG *dma = (ULONG *)arg->pDmaBuffer;
    ULONG used = 0, np = 0, token = arg->MultipassOffset;
    ULONG rect = token >> 16, tile = token & 65535;
    if (!ctx || ctx->Magic != GMA9_CONTEXT_MAGIC || src == dst || !dma ||
        !arg->pPatchLocationListOut || (arg->SubRectCnt && !arg->pDstSubRects))
        return STATUS_NOT_SUPPORTED;
    a = ctx->Device->Adapter;
    if (!a->StretchMdl || s.left < 0 || s.top < 0 || s.right <= s.left || s.bottom <= s.top ||
        (ULONG)s.right > src->Info.Width || (ULONG)s.bottom > src->Info.Height ||
        s.right > 32767 || s.bottom > 32767 || d.left < 0 || d.top < 0 ||
        d.right <= d.left || d.bottom <= d.top || d.right > 32767 || d.bottom > 32767 ||
        src->Pitch > GMA9_BLT_MAX_PITCH || dst->Pitch > GMA9_BLT_MAX_PITCH ||
        arg->SubRectCnt > 65535) return STATUS_NOT_SUPPORTED;
    tmp = a->ReservedBase + GMA9_STRETCH_OFFSET;
    sw = s.right - s.left;
    sh = s.bottom - s.top;
    dw = d.right - d.left;
    dh = d.bottom - d.top;
    if (sh > 4 * dh) return STATUS_NOT_SUPPORTED;
    num = arg->SubRectCnt ? arg->SubRectCnt : 1;
    for (; rect < num; ++rect, tile = 0) {
        ULONG cols, rows;
        clip = arg->SubRectCnt ? arg->pDstSubRects[rect] : d;
        if (clip.left < d.left) clip.left = d.left;
        if (clip.top < d.top) clip.top = d.top;
        if (clip.right > d.right) clip.right = d.right;
        if (clip.bottom > d.bottom) clip.bottom = d.bottom;
        if (!Gma9ClipRect(&clip, dst)) continue;
        cols = (clip.right - clip.left + 191) / 192;
        rows = (clip.bottom - clip.top + 255) / 256;
        for (k = tile; k < cols * rows; ++k) {
            x = clip.left + (k % cols) * 192;
            y = clip.top + (k / cols) * 256;
            w = clip.right - x;
            h = clip.bottom - y;
            if (w > 192) w = 192;
            if (h > 256) h = 256;
            if (arg->PatchLocationListOutSize - np < w + h ||
                arg->DmaSize / 4 - used < 4 + 8 * (w + h)) {
                if (!used) return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
                arg->MultipassOffset = (rect << 16) | k;
                goto finish;
            }
            sy = (y - d.top) * sh / dh;
            last = (y + h - 1 - d.top) * sh / dh;
            dma[used++] = GMA9_MI_FLUSH;
            for (i = 0; i < w; ++i) {
                ULONG sx = s.left + (x + i - d.left) * sw / dw;
                Gma9AddPatch(&arg->pPatchLocationListOut[np++], DXGK_PRESENT_SOURCE_INDEX, (used+7)*4);
                used += Gma9EmitCopyBlt(dma + used, 8, tmp, 768, 0, src->Pitch, br13,
                                        i, 0, sx, s.top + sy, 1, last - sy + 1);
            }
            dma[used++] = GMA9_MI_FLUSH;
            for (i = 0; i < h; ++i) {
                ULONG row = (y + i - d.top) * sh / dh - sy;
                Gma9AddPatch(&arg->pPatchLocationListOut[np++], DXGK_PRESENT_DESTINATION_INDEX, (used+4)*4);
                used += Gma9EmitCopyBlt(dma + used, 8, 0, dst->Pitch, tmp, 768, br13,
                                        x, y+i, 0, row, w, 1);
            }
        }
    }
finish:
    if (!Gma9Prepatch(a, dma, used, arg->pAllocationList, arg->pPatchLocationListOut,
                      np, TRUE)) return STATUS_INVALID_PARAMETER;
    used += Gma9EmitTail(dma, arg->DmaSize / 4, used);
    dma[used-1] = GMA9_MI_BATCH_BUFFER_END;
    Gma9WriteDmaPrivate(arg->pDmaBufferPrivateData, arg->DmaBufferPrivateDataSize, GMA9_DMA_PRESENT);
    arg->pDmaBuffer = dma + used;
    arg->pPatchLocationListOut += np;
    return rect < num ? STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER : STATUS_SUCCESS;
}

static NTSTATUS Gma9PresentImpl(CONST HANDLE hContext, DXGKARG_PRESENT *arg);

/* Log every present that is a flip or fails, so a refused DWM present
 * shows up in LastLog (at most 64 lines per boot). */
NTSTATUS APIENTRY Gma9Present(CONST HANDLE hContext, DXGKARG_PRESENT *arg)
{
    static LONG lines;
    PGMA9_ALLOCATION s, d;
    ULONG flags = arg->Flags.Value, n = arg->SubRectCnt, dmaSize = arg->DmaSize;
    NTSTATUS st;
    PAGED_CODE();
    s = arg->pAllocationList ? Gma9AllocationFromListEntry(&arg->pAllocationList[DXGK_PRESENT_SOURCE_INDEX]) : NULL;
    /* A flip may come without a destination entry: read only the source. */
    d = (arg->pAllocationList && !arg->Flags.Flip) ?
        Gma9AllocationFromListEntry(&arg->pAllocationList[DXGK_PRESENT_DESTINATION_INDEX]) : NULL;
    st = Gma9PresentImpl(hContext, arg);
    {
        PGMA9_CONTEXT c = (PGMA9_CONTEXT)hContext;
        if (c && c->Magic == GMA9_CONTEXT_MAGIC && c->Device && c->Device->Adapter) {
            c->Device->Adapter->TracePresentRet = (ULONG)st;
            c->Device->Adapter->TracePresentFlags = flags;
            c->Device->Adapter->TracePresentDma = dmaSize;
        }
    }
    if (!arg->Flags.Flip && d && s && (d->Info.Type == GMA9_ALLOC_TEXTURE || s->Info.Type == GMA9_ALLOC_TEXTURE)) {
        static LONG texLines;
        if (InterlockedIncrement(&texLines) <= 48) {
            GMA9_INFO("present blt ret=%08x src t%u %ux%u p%u b%u rect %d,%d-%d,%d -> dst t%u %ux%u p%u b%u rect %d,%d-%d,%d sub %u\n",
                      st, s->Info.Type, s->Info.Width, s->Info.Height, s->Pitch, s->Bpp,
                      arg->SrcRect.left, arg->SrcRect.top, arg->SrcRect.right, arg->SrcRect.bottom,
                      d->Info.Type, d->Info.Width, d->Info.Height, d->Pitch, d->Bpp,
                      arg->DstRect.left, arg->DstRect.top, arg->DstRect.right, arg->DstRect.bottom, n);
        }
    }
    if ((!NT_SUCCESS(st) && st != STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER) || arg->Flags.Flip) {
        if (InterlockedIncrement(&lines) <= 64) {
            GMA9_INFO("present ret=%08x flags=%08x rects=%u dma=%u src=%u:%ux%u/%u dst=%u:%ux%u/%u\n",
                      st, flags, n, dmaSize,
                      s ? s->Info.Type : 0, s ? s->Info.Width : 0, s ? s->Info.Height : 0, s ? s->Bpp : 0,
                      d ? d->Info.Type : 0, d ? d->Info.Width : 0, d ? d->Info.Height : 0, d ? d->Bpp : 0);
        }
    }
    return st;
}

static NTSTATUS Gma9PresentImpl(CONST HANDLE hContext, DXGKARG_PRESENT *arg)
{
    ULONG *dma = (ULONG *)arg->pDmaBuffer;
    PGMA9_CONTEXT ctx = (PGMA9_CONTEXT)hContext;
    ULONG room, used = 0, n, nRects, rectIndex;
    UINT nPatch = 0;
    PGMA9_ALLOCATION src = NULL, dst = NULL;
    ULONG br13;
    const RECT *rects;
    LONG ox = 0, oy = 0;

    PAGED_CODE();
    GMA9_TRACE("ddi Present\n");
    if (ctx && ctx->Magic == GMA9_CONTEXT_MAGIC && ctx->Device &&
        ctx->Device->Adapter && (ctx->Flags & GMA9_CONTEXT_FLAG_3D)) {
        InterlockedIncrement(&ctx->Device->Adapter->TracePresent3D);
        if (arg->Flags.Flip) InterlockedIncrement(&ctx->Device->Adapter->TraceFlip3D);
    }

    if (arg->Flags.Flip) {
        /* Nothing to do on the GPU: VidSch calls SetVidPnSourceAddress
         * (FlipOnVSyncMmIo) once this buffer has run. dxgkrnl passes
         * DmaSize 0 for flips; asking for a larger buffer made every DWM
         * flip fail with E_FAIL (0.3.5-0.3.8). Check flips first. */
        Gma9WriteDmaPrivate(arg->pDmaBufferPrivateData, arg->DmaBufferPrivateDataSize, GMA9_DMA_PRESENT);
        return STATUS_SUCCESS;
    }
    if (arg->DmaSize < GMA9_DMA_TAIL_RESERVE + 64) {
        return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
    }
    room = (arg->DmaSize - GMA9_DMA_TAIL_RESERVE) / 4;
    if (!arg->Flags.Blt && !arg->Flags.ColorFill) {
        return STATUS_NOT_SUPPORTED;
    }
    if (arg->Flags.Rotate || arg->Flags.SrcColorKey || arg->Flags.DstColorKey ||
        arg->Flags.LinearToSrgb) {
        GMA9_WARN("present: unsupported flags 0x%x\n", arg->Flags.Value);
        return STATUS_NOT_SUPPORTED;
    }

    if (!ctx || ctx->Magic != GMA9_CONTEXT_MAGIC || !ctx->Device ||
        !dma || !arg->pAllocationList || !arg->pPatchLocationListOut ||
        (arg->SubRectCnt && !arg->pDstSubRects)) return STATUS_INVALID_PARAMETER;
    dst = Gma9AllocationFromListEntry(&arg->pAllocationList[DXGK_PRESENT_DESTINATION_INDEX]);
    if (arg->Flags.Blt) {
        src = Gma9AllocationFromListEntry(&arg->pAllocationList[DXGK_PRESENT_SOURCE_INDEX]);
        if (src == NULL || dst == NULL) {
            return STATUS_INVALID_PARAMETER;
        }
        if (src->Bpp != dst->Bpp) {
            GMA9_WARN("present: format conversion %u->%u bpp not supported\n", src->Bpp, dst->Bpp);
            return STATUS_NOT_SUPPORTED;
        }
        if (arg->SrcRect.left < -32767 || arg->SrcRect.top < -32767 ||
            arg->DstRect.left < -32767 || arg->DstRect.top < -32767 ||
            arg->SrcRect.right > 32767 || arg->SrcRect.bottom > 32767 ||
            arg->DstRect.right > 32767 || arg->DstRect.bottom > 32767 ||
            arg->SrcRect.right <= arg->SrcRect.left || arg->SrcRect.bottom <= arg->SrcRect.top ||
            arg->DstRect.right <= arg->DstRect.left || arg->DstRect.bottom <= arg->DstRect.top)
            return STATUS_INVALID_PARAMETER;
        if ((arg->SrcRect.right - arg->SrcRect.left) != (arg->DstRect.right - arg->DstRect.left) ||
            (arg->SrcRect.bottom - arg->SrcRect.top) != (arg->DstRect.bottom - arg->DstRect.top)) {
            br13 = Gma9Br13ForBpp(dst->Bpp);
            if (br13 == 0xffffffff) return STATUS_NOT_SUPPORTED;
            return Gma9Stretch((PGMA9_CONTEXT)hContext, arg, src, dst, br13);
        }
        ox = arg->SrcRect.left - arg->DstRect.left;
        oy = arg->SrcRect.top - arg->DstRect.top;
    } else {
        if (dst == NULL) {
            /* Colour fills may come with only the source slot filled. */
            dst = Gma9AllocationFromListEntry(&arg->pAllocationList[DXGK_PRESENT_SOURCE_INDEX]);
            if (dst == NULL) {
                return STATUS_INVALID_PARAMETER;
            }
        }
    }
    br13 = Gma9Br13ForBpp(dst->Bpp);
    if (br13 == 0xffffffff) {
        return STATUS_NOT_SUPPORTED;
    }

    if (arg->SubRectCnt != 0 && arg->pDstSubRects != NULL) {
        rects = arg->pDstSubRects;
        nRects = arg->SubRectCnt;
    } else {
        rects = &arg->DstRect;
        nRects = 1;
    }

    if (arg->MultipassOffset > nRects) return STATUS_INVALID_PARAMETER;
    /* Earlier rendering into the source must reach memory first. */
    dma[used++] = GMA9_MI_FLUSH;

    for (rectIndex = arg->MultipassOffset; rectIndex < nRects; rectIndex++) {
        RECT d = rects[rectIndex];
        ULONG dstIdx = (src != NULL || arg->pAllocationList[DXGK_PRESENT_DESTINATION_INDEX].hDeviceSpecificAllocation != NULL)
                       ? DXGK_PRESENT_DESTINATION_INDEX : DXGK_PRESENT_SOURCE_INDEX;

        if (!Gma9ClipRect(&d, dst)) continue;
        if (src) {
            if (d.left < arg->DstRect.left) d.left = arg->DstRect.left;
            if (d.top < arg->DstRect.top) d.top = arg->DstRect.top;
            if (d.right > arg->DstRect.right) d.right = arg->DstRect.right;
            if (d.bottom > arg->DstRect.bottom) d.bottom = arg->DstRect.bottom;
            if (d.left >= d.right || d.top >= d.bottom) continue;
        }
        if (room - used < (src ? 8u : 6u) ||
            arg->PatchLocationListOutSize - nPatch < (src ? 2u : 1u)) break;
        if (src != NULL) {
            RECT s;
            s.left = d.left + ox;
            s.top = d.top + oy;
            s.right = d.right + ox;
            s.bottom = d.bottom + oy;
            if (!Gma9ClipRect(&s, src)) {
                continue;
            }
            /* Clip d to what the source covered. */
            d.left = s.left - ox;
            d.top = s.top - oy;
            d.right = s.right - ox;
            d.bottom = s.bottom - oy;
            if (d.right <= d.left || d.bottom <= d.top) {
                continue;
            }
            n = Gma9EmitCopyBlt(dma + used, room - used, 0, dst->Pitch, 0, src->Pitch, br13,
                                (ULONG)d.left, (ULONG)d.top, (ULONG)s.left, (ULONG)s.top,
                                (ULONG)(d.right - d.left), (ULONG)(d.bottom - d.top));
            Gma9AddPatch(&arg->pPatchLocationListOut[nPatch++], dstIdx, (used + 4) * 4);
            Gma9AddPatch(&arg->pPatchLocationListOut[nPatch++], DXGK_PRESENT_SOURCE_INDEX, (used + 7) * 4);
        } else {
            n = Gma9EmitColorBlt(dma + used, room - used, 0, dst->Pitch, br13,
                                 (ULONG)d.left, (ULONG)d.top, (ULONG)d.right, (ULONG)d.bottom,
                                 arg->Color);
            Gma9AddPatch(&arg->pPatchLocationListOut[nPatch++], dstIdx, (used + 4) * 4);
        }
        used += n;
    }

    if (rectIndex < nRects && rectIndex == arg->MultipassOffset)
        return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
    if (!Gma9Prepatch(ctx->Device->Adapter, dma, used, arg->pAllocationList,
                      arg->pPatchLocationListOut, nPatch, TRUE)) return STATUS_INVALID_PARAMETER;
    used += Gma9EmitTail(dma, room + GMA9_DMA_TAIL_RESERVE / 4, used);
    dma[used - 1] = GMA9_MI_BATCH_BUFFER_END;
    Gma9WriteDmaPrivate(arg->pDmaBufferPrivateData, arg->DmaBufferPrivateDataSize, GMA9_DMA_PRESENT);
    if (src && nPatch && src->Bpp == 32 && src->Info.Type == GMA9_ALLOC_SHADOW &&
        dst->Info.Type == GMA9_ALLOC_PRIMARY && src->Pitch == dst->Pitch &&
        src->Info.Width == dst->Info.Width && src->Info.Height == dst->Info.Height &&
        !ox && !oy && arg->pDmaBufferPrivateData &&
        arg->DmaBufferPrivateDataSize >= sizeof(GMA9_DMA_PRIVATE)) {
        GMA9_DMA_PRIVATE *priv = (GMA9_DMA_PRIVATE *)arg->pDmaBufferPrivateData;
        priv->Reserved[0] = src->Pitch;
    }
    arg->pDmaBuffer = dma + used;
    arg->pPatchLocationListOut += nPatch;

    if (rectIndex < nRects) {
        arg->MultipassOffset = rectIndex;
        return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
    }
    return STATUS_SUCCESS;
}
