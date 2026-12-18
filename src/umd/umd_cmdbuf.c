/*
 * umd_cmdbuf.c - command buffer, allocation list and patch list handling.
 *
 * Protocol (see gma9_shared.h): raw Gen3 commands; every graphics address
 * dword is written as 0 with a D3DDDI_PATCHLOCATIONLIST entry. The KMD
 * patches GpuAddress + AllocationOffset into it, appends MI_FLUSH +
 * MI_BATCH_BUFFER_END and runs the buffer as a non-secure batch, so the
 * last GMA9_DMA_TAIL_RESERVE bytes are left free.
 *
 * Copyright (c) 2026 the gma9 authors. MIT license (see LICENSE).
 */
#include "gma9umd.h"
#include "i915_reg.h"

void gma9_cmd_init(GMA9_DEVICE *dev, void *cmd, UINT cmdBytes,
                   D3DDDI_ALLOCATIONLIST *al, UINT alSize,
                   D3DDDI_PATCHLOCATIONLIST *pl, UINT plSize)
{
    dev->pCmd = (UINT *)cmd;
    dev->CmdSizeDw = cmdBytes > GMA9_DMA_TAIL_RESERVE ? (cmdBytes - GMA9_DMA_TAIL_RESERVE) / 4 : 0;
    dev->CmdUsedDw = 0;
    dev->pAllocList = al;
    dev->AllocListSize = alSize;
    dev->AllocUsed = 0;
    dev->pPatchList = pl;
    dev->PatchListSize = plSize;
    dev->PatchUsed = 0;
}

/* Submit what has been built. Hardware state does not survive between
 * batches (other contexts and the KMD's own blits run in between and Gen3
 * has no hardware context save), so everything is re-emitted afterwards. */
HRESULT gma9_cmd_flush(GMA9_DEVICE *dev)
{
    D3DDDICB_RENDER r;
    GMA9_DMA_PRIVATE priv;
    HRESULT hr;

    if (dev->CmdUsedDw == 0 || dev->InFlush)
        return S_OK;
    dev->InFlush = TRUE;

    memset(&priv, 0, sizeof(priv));
    priv.Version = GMA9_PRIVATE_VERSION;
    priv.Type = GMA9_DMA_RENDER;

    memset(&r, 0, sizeof(r));
    r.CommandLength = dev->CmdUsedDw * 4;
    r.CommandOffset = 0;
    r.NumAllocations = dev->AllocUsed;
    r.NumPatchLocations = dev->PatchUsed;
    r.hContext = dev->hContext;
    r.pPrivateDriverData = &priv;
    r.PrivateDriverDataSize = sizeof(priv);

    hr = dev->Cb.pfnRenderCb(dev->hRTDevice, &r);
    if (FAILED(hr)) {
        gma9_log("pfnRenderCb failed 0x%08x (%u bytes, %u allocs, %u patches)",
                 (UINT)hr, r.CommandLength, r.NumAllocations, r.NumPatchLocations);
        /* The runtime still hands back buffers on most failures (device
         * removed); fall through and keep going with whatever we got. */
    }
    gma9_cmd_init(dev, r.pNewCommandBuffer ? r.pNewCommandBuffer : dev->pCmd,
                  r.pNewCommandBuffer ? r.NewCommandBufferSize : dev->CmdSizeDw * 4 + GMA9_DMA_TAIL_RESERVE,
                  r.pNewAllocationList ? r.pNewAllocationList : dev->pAllocList,
                  r.pNewAllocationList ? r.NewAllocationListSize : dev->AllocListSize,
                  r.pNewPatchLocationList ? r.pNewPatchLocationList : dev->pPatchList,
                  r.pNewPatchLocationList ? r.NewPatchLocationListSize : dev->PatchListSize);

    dev->BatchId++;
    dev->Engine = GMA9_ENGINE_NONE;
    dev->HwValid = FALSE;
    dev->NeedMapFlush = TRUE;
    dev->InFlush = FALSE;
    return hr;
}

static BOOL gma9_fits(const GMA9_DEVICE *dev, UINT dwords, UINT allocs, UINT patches)
{
    return dev->pCmd && (!allocs || dev->pAllocList) && (!patches || dev->pPatchList) &&
           dev->CmdUsedDw <= dev->CmdSizeDw && dwords <= dev->CmdSizeDw - dev->CmdUsedDw &&
           dev->AllocUsed <= dev->AllocListSize && allocs <= dev->AllocListSize - dev->AllocUsed &&
           dev->PatchUsed <= dev->PatchListSize && patches <= dev->PatchListSize - dev->PatchUsed;
}

BOOL gma9_cmd_space(GMA9_DEVICE *dev, UINT dwords, UINT allocs, UINT patches)
{
    if (gma9_fits(dev, dwords, allocs, patches)) return TRUE;
    if (!dev->CmdUsedDw || dev->InFlush || FAILED(gma9_cmd_flush(dev))) return FALSE;
    /* RenderCb may replace any list with a smaller one. */
    return gma9_fits(dev, dwords, allocs, patches);
}

UINT *gma9_cmd_ptr(GMA9_DEVICE *dev)
{
    return dev->pCmd + dev->CmdUsedDw;
}

void gma9_cmd_advance(GMA9_DEVICE *dev, UINT dwords)
{
    dev->CmdUsedDw += dwords;
}

void gma9_cmd_dword(GMA9_DEVICE *dev, UINT v)
{
    dev->pCmd[dev->CmdUsedDw++] = v;
}

/* Index of alloc in this batch's allocation list, adding it if needed.
 * WriteOperation is sticky: once any command writes, the entry says so. */
UINT gma9_cmd_ref_alloc(GMA9_DEVICE *dev, GMA9_ALLOC *alloc, BOOL write)
{
    UINT i;

    for (i = 0; i < dev->AllocUsed; i++) {
        if (dev->pAllocList[i].hAllocation == alloc->hAlloc) {
            if (write)
                dev->pAllocList[i].WriteOperation = 1;
            break;
        }
    }
    if (i == dev->AllocUsed) {
        memset(&dev->pAllocList[i], 0, sizeof(dev->pAllocList[i]));
        dev->pAllocList[i].hAllocation = alloc->hAlloc;
        dev->pAllocList[i].WriteOperation = write ? 1 : 0;
        dev->AllocUsed++;
    }
    alloc->LastBatch = dev->BatchId;
    if (write)
        alloc->LastWriteBatch = dev->BatchId;
    return i;
}

void gma9_cmd_reloc(GMA9_DEVICE *dev, GMA9_ALLOC *alloc, UINT offset, BOOL write)
{
    D3DDDI_PATCHLOCATIONLIST *p;
    UINT idx = gma9_cmd_ref_alloc(dev, alloc, write);

    p = &dev->pPatchList[dev->PatchUsed++];
    memset(p, 0, sizeof(*p));
    p->AllocationIndex = idx;
    p->AllocationOffset = offset;
    p->PatchOffset = dev->CmdUsedDw * 4;
    p->SlotId = 0;
    p->DriverId = 0;
    p->SplitOffset = 0;
    dev->pCmd[dev->CmdUsedDw++] = 0;
}

/* Does the batch under construction reference this allocation? Callers
 * that are about to touch it with the CPU flush first, so that the lock
 * callback can wait for the work. */
BOOL gma9_cmd_alloc_pending(GMA9_DEVICE *dev, const GMA9_ALLOC *alloc)
{
    return dev->CmdUsedDw != 0 && alloc->LastBatch == dev->BatchId;
}

void gma9_cmd_flush_caches(GMA9_DEVICE *dev, BOOL mapCache)
{
    if (!gma9_cmd_space(dev, 1, 0, 0))
        return;
    gma9_cmd_dword(dev, MI_FLUSH | (mapCache ? FLUSH_MAP_CACHE : 0));
}

/* On Gen3 the blitter and the 3D pipe share the ring; switching between
 * them needs a flush so that 2D results are visible to texturing and 3D
 * rendering has left the render cache before a blit reads it. */
void gma9_cmd_engine(GMA9_DEVICE *dev, UINT engine)
{
    if (dev->Engine != engine && dev->Engine != GMA9_ENGINE_NONE) {
        gma9_cmd_flush_caches(dev, engine == GMA9_ENGINE_3D);
        if (engine == GMA9_ENGINE_3D)
            dev->NeedMapFlush = FALSE;
    }
    dev->Engine = engine;
}
