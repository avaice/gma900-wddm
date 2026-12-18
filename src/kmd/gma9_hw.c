/*
 * gma9_hw.c - BARs, GTT, ring buffer, interrupts, command submission,
 * fences and timeout recovery for the gma9 miniport.
 *
 * The init order (GTT, status page, ring, interrupts) follows what the
 * Linux i915 driver does for gen3 parts (i915_gem_init_hw /
 * init_ring_common / i915_irq_postinstall). Written from the register
 * descriptions, not copied.
 *
 * Copyright (c) 2026 the gma9 authors. MIT license.
 */
#include "gma9kmd.h"

#pragma alloc_text(PAGE, Gma9HwMapResources)
#pragma alloc_text(PAGE, Gma9HwUnmapResources)
#pragma alloc_text(PAGE, Gma9HwInitMemory)
#pragma alloc_text(PAGE, Gma9HwFreeMemory)
#pragma alloc_text(PAGE, Gma9HwBindLocal)
#pragma alloc_text(PAGE, Gma9HwResetGpu)
#pragma alloc_text(PAGE, Gma9QueryCurrentFence)
#pragma alloc_text(PAGE, Gma9ResetFromTimeout)
#pragma alloc_text(PAGE, Gma9RestartFromTimeout)
#pragma alloc_text(PAGE, Gma9CollectDbgInfo)
#pragma alloc_text(PAGE, Gma9ControlInterrupt)

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

/* Busy wait. Usable at any IRQL (ResetDevice runs at HIGH_LEVEL). */
VOID Gma9StallMs(ULONG ms)
{
    ULONG i;
    for (i = 0; i < ms; i++) {
        KeStallExecutionProcessor(1000);
    }
}

static BOOLEAN Gma9FenceAfter(ULONG a, ULONG b)
{
    return (LONG)(a - b) > 0;
}

ULONG Gma9HwCompletedFence(PGMA9_ADAPTER a)
{
    if (a->HwsVa == NULL) {
        return a->LastCompletedFence;
    }
    return a->HwsVa[GMA9_HWS_FENCE_INDEX];
}

/* ------------------------------------------------------------------ */
/* PCI resources                                                       */
/* ------------------------------------------------------------------ */

/*
 * 915G/GM function 0 BARs (Intel 915GM datasheet, device 2 config space):
 *   BAR0 MMADR  512 KB  registers
 *   BAR1 IOBAR    8 B   (unused)
 *   BAR2 GMADR  128/256 MB  graphics aperture (prefetchable)
 *   BAR3 GTTADR 256 KB  GTT (one dword per 4 KB page)
 * The translated resource list is matched by size, which is unambiguous
 * on this part.
 */
NTSTATUS Gma9HwMapResources(PGMA9_ADAPTER a)
{
    PCM_RESOURCE_LIST list;
    PCM_FULL_RESOURCE_DESCRIPTOR full;
    ULONG i;
    ULONG cfg[16];
    ULONG got = 0;
    NTSTATUS status;
    PVOID va;

    PAGED_CODE();

    status = a->Dxgk.DxgkCbReadDeviceSpace(a->Dxgk.DeviceHandle,
                                           DXGK_WHICHSPACE_CONFIG,
                                           cfg, 0, sizeof(cfg), &got);
    if (!NT_SUCCESS(status) || got < sizeof(cfg)) {
        GMA9_ERR("cannot read PCI config (0x%08x)\n", status);
        return NT_SUCCESS(status) ? STATUS_UNSUCCESSFUL : status;
    }
    a->VendorId = (USHORT)(cfg[0] & 0xffff);
    a->DeviceId = (USHORT)(cfg[0] >> 16);
    a->RevisionId = (UCHAR)(cfg[2] & 0xff);
    GMA9_INFO("PCI %04x:%04x rev %02x\n", a->VendorId, a->DeviceId, a->RevisionId);
    if (a->VendorId != GMA9_PCI_VENDOR_INTEL ||
        (a->DeviceId != GMA9_PCI_DEVICE_915GM && a->DeviceId != GMA9_PCI_DEVICE_915G)) {
        GMA9_ERR("unsupported device\n");
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    list = a->DeviceInfo.TranslatedResourceList;
    if (list == NULL || list->Count == 0) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    full = &list->List[0];
    for (i = 0; i < full->PartialResourceList.Count; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR d = &full->PartialResourceList.PartialDescriptors[i];
        if (d->Type == CmResourceTypeInterrupt) {
            GMA9_INFO("irq resource level %u vector %u flags %x share %u\n",
                      d->u.Interrupt.Level, d->u.Interrupt.Vector, d->Flags,
                      d->ShareDisposition);
        } else if (d->Type == CmResourceTypePort) {
            GMA9_INFO("port resource %08x len %x share %u\n",
                      d->u.Port.Start.LowPart, d->u.Port.Length, d->ShareDisposition);
        } else if (d->Type != CmResourceTypeMemory && d->Type != CmResourceTypeDevicePrivate) {
            GMA9_INFO("resource type %u\n", d->Type);
        }
        if (d->Type != CmResourceTypeMemory) {
            continue;
        }
        GMA9_INFO("mem resource %08x len %08x share %u\n", d->u.Memory.Start.LowPart,
                  d->u.Memory.Length, d->ShareDisposition);
        if (d->u.Memory.Length == 512 * 1024) {
            a->MmioPhys = d->u.Memory.Start;
            a->MmioLength = d->u.Memory.Length;
        } else if (d->u.Memory.Length == 256 * 1024) {
            a->GttPhys = d->u.Memory.Start;
            a->GttLength = d->u.Memory.Length;
        } else if (d->u.Memory.Length >= 64 * 1024 * 1024) {
            a->AperturePhys = d->u.Memory.Start;
            a->ApertureSize = d->u.Memory.Length;
        }
    }
    if (a->MmioLength == 0 || a->GttLength == 0 || a->ApertureSize == 0) {
        GMA9_ERR("missing BAR (mmio %x gtt %x aperture %x)\n",
                 a->MmioLength, a->GttLength, a->ApertureSize);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    a->NumGttEntries = a->GttLength / sizeof(ULONG);
    if (a->ApertureSize > a->NumGttEntries * GMA9_PAGE_SIZE) {
        a->ApertureSize = a->NumGttEntries * GMA9_PAGE_SIZE;
    }

    status = a->Dxgk.DxgkCbMapMemory(a->Dxgk.DeviceHandle, a->MmioPhys, a->MmioLength,
                                     FALSE, FALSE, MmNonCached, &va);
    if (!NT_SUCCESS(status)) {
        GMA9_ERR("map MMIO failed 0x%08x\n", status);
        return status;
    }
    a->Mmio = (volatile UCHAR *)va;

    status = a->Dxgk.DxgkCbMapMemory(a->Dxgk.DeviceHandle, a->GttPhys, a->GttLength,
                                     FALSE, FALSE, MmNonCached, &va);
    if (!NT_SUCCESS(status)) {
        GMA9_ERR("map GTT failed 0x%08x\n", status);
        return status;
    }
    a->Gtt = (volatile ULONG *)va;

    if ((Gma9Read(a, GMA9_PGETBL_CTL) & GMA9_PGETBL_ENABLED) == 0) {
        /* The VBIOS always enables the GTT on these parts; if it did not,
         * we would have to allocate and program it ourselves. */
        GMA9_ERR("GTT not enabled by firmware (PGETBL_CTL %08x)\n",
                 Gma9Read(a, GMA9_PGETBL_CTL));
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    a->SavedPgetblCtl = Gma9Read(a, GMA9_PGETBL_CTL);
    GMA9_INFO("PGETBL_CTL %08x\n", a->SavedPgetblCtl);
    return STATUS_SUCCESS;
}

/* GDRST on gen3 leaves the GTT disabled: the ring (which lives in the GTT)
 * can then not be fetched, HEAD/ACTHD stay at 0 and ESR reports a page
 * table error, which is what the 0.3.5 minidump showed after the first
 * reset. Put back the firmware value, as Linux intel_enable_gtt() does. */
BOOLEAN Gma9HwRestoreGttControl(PGMA9_ADAPTER a)
{
    ULONG v, er;
    if (a->Mmio == NULL || !(a->SavedPgetblCtl & GMA9_PGETBL_ENABLED)) return FALSE;
    v = Gma9Read(a, GMA9_PGETBL_CTL);
    if (v != a->SavedPgetblCtl) {
        Gma9Write(a, GMA9_PGETBL_CTL, a->SavedPgetblCtl);
        v = Gma9Read(a, GMA9_PGETBL_CTL);
    }
    /* Clear a latched page table error and the error identity bits. */
    er = Gma9Read(a, GMA9_PGTBL_ER);
    if (er) Gma9Write(a, GMA9_PGTBL_ER, er);
    Gma9Write(a, GMA9_EIR, Gma9Read(a, GMA9_EIR));
    (VOID)Gma9Read(a, GMA9_EIR);
    return (v & GMA9_PGETBL_ENABLED) != 0;
}

VOID Gma9HwUnmapResources(PGMA9_ADAPTER a)
{
    PAGED_CODE();
    if (a->Gtt != NULL) {
        a->Dxgk.DxgkCbUnmapMemory(a->Dxgk.DeviceHandle, (PVOID)a->Gtt);
        a->Gtt = NULL;
    }
    if (a->Mmio != NULL) {
        a->Dxgk.DxgkCbUnmapMemory(a->Dxgk.DeviceHandle, (PVOID)a->Mmio);
        a->Mmio = NULL;
    }
}

/* ------------------------------------------------------------------ */
/* Memory owned by the KMD and the GTT                                  */
/* ------------------------------------------------------------------ */

static PMDL Gma9AllocPages(ULONG bytes, MEMORY_CACHING_TYPE cache)
{
    PHYSICAL_ADDRESS low, high, skip;
    PMDL mdl;

    low.QuadPart = 0;
    high.QuadPart = 0xffffffff;     /* 915 GTT entries hold 32-bit addresses */
    skip.QuadPart = 0;
    mdl = MmAllocatePagesForMdlEx(low, high, skip, bytes, cache,
                                  MM_ALLOCATE_FULLY_REQUIRED);
    if (mdl != NULL && MmGetMdlByteCount(mdl) < bytes) {
        MmFreePagesFromMdl(mdl);
        ExFreePool(mdl);
        mdl = NULL;
    }
    return mdl;
}

static VOID Gma9FreePages(PMDL *mdl)
{
    if (*mdl != NULL) {
        MmFreePagesFromMdl(*mdl);
        ExFreePool(*mdl);
        *mdl = NULL;
    }
}

VOID Gma9GttWrite(PGMA9_ADAPTER a, ULONG gpuAddr, ULONG pte)
{
    ULONG idx = gpuAddr / GMA9_PAGE_SIZE;
    if (idx < a->NumGttEntries) {
        WRITE_REGISTER_ULONG((PULONG)&a->Gtt[idx], pte);
    }
}

/* Reading an entry back makes sure the posted GTT writes have landed
 * before the GPU is told to use them (same trick as Linux intel-gtt). */
VOID Gma9GttFlush(PGMA9_ADAPTER a)
{
    (VOID)READ_REGISTER_ULONG((PULONG)&a->Gtt[a->NumGttEntries - 1]);
}

static VOID Gma9BindMdl(PGMA9_ADAPTER a, ULONG gpuAddr, PMDL mdl, ULONG pages)
{
    PPFN_NUMBER pfn = MmGetMdlPfnArray(mdl);
    ULONG i;
    for (i = 0; i < pages; i++) {
        Gma9GttWrite(a, gpuAddr + i * GMA9_PAGE_SIZE, GMA9_PTE((ULONG)pfn[i] << PAGE_SHIFT));
    }
}

NTSTATUS Gma9HwInitMemory(PGMA9_ADAPTER a)
{
    ULONG i, fwPages, minAperture;
    PHYSICAL_ADDRESS low, high, boundary;

    PAGED_CODE();

    /* Save every GTT entry so the firmware's view can be put back. */
    a->SavedGttCount = a->NumGttEntries;
    a->SavedGtt = (PULONG)Gma9AllocNonPaged(a->SavedGttCount * sizeof(ULONG));
    if (a->SavedGtt == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    for (i = 0; i < a->SavedGttCount; i++) {
        a->SavedGtt[i] = READ_REGISTER_ULONG((PULONG)&a->Gtt[i]);
    }

    /*
     * The VBIOS maps stolen memory at the bottom of the aperture; the VGA
     * plane and the VESA framebuffer the boot screen uses live there. We
     * leave that range alone (so the boot screen stays intact until we
     * program our own plane) and put the local segment after it.
     * TODO(hw-verify): assumes the BIOS fills the stolen range with valid
     * PTEs from index 0 (true for every gen3 BIOS Linux has met).
     */
    fwPages = 0;
    while (fwPages < a->NumGttEntries &&
           fwPages * GMA9_PAGE_SIZE < GMA9_MAX_FIRMWARE_MAPPING &&
           (a->SavedGtt[fwPages] & GMA9_PTE_VALID) != 0) {
        fwPages++;
    }
    a->FirmwareSize = GMA9_ALIGN(fwPages * GMA9_PAGE_SIZE, 1024u * 1024u);
    GMA9_INFO("firmware maps %u KB at aperture start\n", fwPages * 4);

    a->ReservedBase = a->ApertureSize - GMA9_RESERVED_TAIL;
    a->RingGpu = a->ReservedBase;
    a->WindowGpu = a->ReservedBase + GMA9_WINDOW_OFFSET;

    /* Local segment size from the registry, clamped so that at least
     * 32 MB remain for the aperture segment. */
    a->LocalBase = a->FirmwareSize;
    if (a->LocalMemoryMB < GMA9_MIN_LOCAL_MB) {
        a->LocalMemoryMB = GMA9_MIN_LOCAL_MB;
    }
    if (a->LocalMemoryMB > GMA9_MAX_LOCAL_MB) {
        a->LocalMemoryMB = GMA9_MAX_LOCAL_MB;
    }
    minAperture = 32u * 1024 * 1024;
    a->LocalSize = a->LocalMemoryMB * 1024u * 1024u;
    while (a->LocalBase + a->LocalSize + minAperture > a->ReservedBase &&
           a->LocalSize > GMA9_MIN_LOCAL_MB * 1024u * 1024u) {
        a->LocalSize /= 2;
    }
    if (a->LocalBase + a->LocalSize + minAperture > a->ReservedBase) {
        GMA9_ERR("aperture too small (%u MB)\n", a->ApertureSize >> 20);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    /* Local pages: the allocation may fail on a fragmented system, so
     * fall back to smaller sizes. */
    for (;;) {
        a->LocalMdl = Gma9AllocPages(a->LocalSize, MmWriteCombined);
        if (a->LocalMdl != NULL || a->LocalSize <= GMA9_MIN_LOCAL_MB * 1024u * 1024u) {
            break;
        }
        a->LocalSize /= 2;
    }
    if (a->LocalMdl == NULL) {
        GMA9_ERR("cannot allocate local segment pages\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    a->ApertureSegBase = a->LocalBase + a->LocalSize;
    a->ApertureSegSize = a->ReservedBase - a->ApertureSegBase;
    GMA9_INFO("local %u MB at %08x, aperture segment %u MB at %08x\n",
              a->LocalSize >> 20, a->LocalBase, a->ApertureSegSize >> 20, a->ApertureSegBase);

    a->ScratchMdl = Gma9AllocPages(GMA9_PAGE_SIZE, MmWriteCombined);    /* zeroed by Mm */
    if (a->ScratchMdl == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    a->ScratchPte = GMA9_PTE((ULONG)MmGetMdlPfnArray(a->ScratchMdl)[0] << PAGE_SHIFT);

    /* Use UC for the small command ring only, both at allocation and mapping.
     * Do not leave the last marker in a partially filled WC buffer. */
    a->RingMdl = Gma9AllocPages(GMA9_RING_SIZE, MmNonCached);
    if (a->RingMdl == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    a->RingVa = (volatile ULONG *)MmMapLockedPagesSpecifyCache(a->RingMdl, KernelMode,
                                                              MmNonCached, NULL,
                                                              FALSE, NormalPagePriority);
    if (a->RingVa == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    /* Hardware status page: 915 takes its physical address in HWS_PGA.
     * Uncached so a CPU read always sees the GPU's last write.
     * TODO(hw-verify): Linux uses ordinary (cached, snooped) memory here. */
    low.QuadPart = 0;
    high.QuadPart = 0xffffffff;
    boundary.QuadPart = 0;
    a->HwsVa = (volatile ULONG *)MmAllocateContiguousMemorySpecifyCache(GMA9_PAGE_SIZE, low, high,
                                                                       boundary, MmNonCached);
    if (a->HwsVa == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory((PVOID)a->HwsVa, GMA9_PAGE_SIZE);
    a->HwsPhys = MmGetPhysicalAddress((PVOID)a->HwsVa);
    if (a->CursorRequested && a->DeviceId == GMA9_PCI_DEVICE_915GM) {
        a->CursorVa = (PUCHAR)MmAllocateContiguousMemorySpecifyCache(
            GMA9_CURSOR_BYTES * 2, low, high, boundary, MmNonCached);
        if (a->CursorVa) {
            a->CursorPhys = MmGetPhysicalAddress(a->CursorVa).LowPart;
            a->CursorSlot = 0;
            a->CursorValid = a->CursorVisible = FALSE;
        }
    }
    a->StretchMdl = Gma9AllocPages(GMA9_STRETCH_SIZE, MmWriteCombined);  /* optional */

    return STATUS_SUCCESS;
}

/* Bind everything we own into the GTT; the rest of our range points at
 * the scratch page so stray GPU accesses hit harmless memory. */
VOID Gma9HwBindLocal(PGMA9_ADAPTER a)
{
    ULONG addr;

    PAGED_CODE();

    for (addr = a->FirmwareSize; addr < a->ApertureSize; addr += GMA9_PAGE_SIZE) {
        Gma9GttWrite(a, addr, a->ScratchPte);
    }
    Gma9BindMdl(a, a->LocalBase, a->LocalMdl, a->LocalSize / GMA9_PAGE_SIZE);
    if (a->StretchMdl)
        Gma9BindMdl(a, a->ReservedBase + GMA9_STRETCH_OFFSET, a->StretchMdl,
                    GMA9_STRETCH_SIZE / GMA9_PAGE_SIZE);
    Gma9BindMdl(a, a->RingGpu, a->RingMdl, GMA9_RING_SIZE / GMA9_PAGE_SIZE);
    Gma9GttFlush(a);
}

/* May run at HIGH_LEVEL from ResetDevice: register writes only. */
VOID Gma9HwRestoreGtt(PGMA9_ADAPTER a)
{
    ULONG i;
    if (a->SavedGtt == NULL || a->Gtt == NULL) {
        return;
    }
    for (i = 0; i < a->SavedGttCount; i++) {
        WRITE_REGISTER_ULONG((PULONG)&a->Gtt[i], a->SavedGtt[i]);
    }
    Gma9GttFlush(a);
}

VOID Gma9HwFreeMemory(PGMA9_ADAPTER a)
{
    PAGED_CODE();
    if (a->CursorVa) {
        MmFreeContiguousMemorySpecifyCache(a->CursorVa, GMA9_CURSOR_BYTES * 2, MmNonCached);
        a->CursorVa = NULL;
    }
    if (a->HwsVa != NULL) {
        MmFreeContiguousMemorySpecifyCache((PVOID)a->HwsVa, GMA9_PAGE_SIZE, MmNonCached);
        a->HwsVa = NULL;
    }
    if (a->RingVa != NULL) {
        MmUnmapLockedPages((PVOID)a->RingVa, a->RingMdl);
        a->RingVa = NULL;
    }
    Gma9FreePages(&a->StretchMdl);
    Gma9FreePages(&a->RingMdl);
    Gma9FreePages(&a->ScratchMdl);
    Gma9FreePages(&a->LocalMdl);
    if (a->SavedGtt != NULL) {
        Gma9Free(a->SavedGtt);
        a->SavedGtt = NULL;
    }
}

/* ------------------------------------------------------------------ */
/* Ring buffer                                                          */
/* ------------------------------------------------------------------ */

NTSTATUS Gma9HwInitRing(PGMA9_ADAPTER a)
{
    ULONG head, ctl, start, retry;

    a->HwsVa[GMA9_HWS_FENCE_INDEX] = a->LastSubmittedFence;
    a->HwsVa[GMA9_HWS_PREEMPT_INDEX] = 0;
    a->LastCompletedFence = a->LastSubmittedFence;
    a->PendingPreemptFence = 0;
    Gma9Write(a, GMA9_HWS_PGA, a->HwsPhys.LowPart);

    Gma9Write(a, GMA9_PRB0_CTL, 0);
    (VOID)Gma9Read(a, GMA9_PRB0_CTL);
    Gma9Write(a, GMA9_PRB0_START, a->RingGpu);
    (VOID)Gma9Read(a, GMA9_PRB0_START);
    for (retry = 0; retry < 5000; ++retry) {
        Gma9Write(a, GMA9_PRB0_HEAD, 0);
        if (Gma9Read(a, GMA9_PRB0_HEAD) == 0) break;
        KeStallExecutionProcessor(10);
    }
    Gma9Write(a, GMA9_PRB0_TAIL, 0);
    if (retry == 5000 || (Gma9Read(a, GMA9_PRB0_TAIL) & GMA9_RING_TAIL_MASK))
        return STATUS_DEVICE_HARDWARE_ERROR;
    Gma9Write(a, GMA9_PRB0_CTL, ((GMA9_RING_SIZE - GMA9_PAGE_SIZE) & GMA9_RING_NR_PAGES) |
                                GMA9_RING_VALID);

    head = Gma9Read(a, GMA9_PRB0_HEAD) & GMA9_RING_HEAD_MASK;
    ctl = Gma9Read(a, GMA9_PRB0_CTL);
    start = Gma9Read(a, GMA9_PRB0_START);
    a->RingTail = 0;
    if (head != 0 || (ctl & GMA9_RING_VALID) == 0 || start != a->RingGpu) {
        GMA9_ERR("ring init failed: head %08x ctl %08x start %08x\n", head, ctl, start);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    /* RING_VALID alone does not release MI_MODE.STOP_RING after reset.
     * Upper half is the write mask. Preserve every other MI_MODE bit. */
    Gma9Write(a, GMA9_MI_MODE, GMA9_STOP_RING << 16);
    a->TraceMiMode = Gma9Read(a, GMA9_MI_MODE);
    if (a->TraceMiMode & GMA9_STOP_RING) return STATUS_DEVICE_HARDWARE_ERROR;
    a->RingHung = FALSE;
    GMA9_INFO("ring at gtt %08x, %u KB, HWS phys %08x\n", a->RingGpu, GMA9_RING_SIZE / 1024,
              a->HwsPhys.LowPart);
    return STATUS_SUCCESS;
}

VOID Gma9HwStopRing(PGMA9_ADAPTER a)
{
    Gma9CursorUpdate(a, TRUE);
    if (a->Mmio == NULL) {
        return;
    }
    Gma9Write(a, GMA9_PRB0_CTL, 0);
    Gma9Write(a, GMA9_PRB0_HEAD, 0);
    Gma9Write(a, GMA9_PRB0_TAIL, 0);
    Gma9Write(a, GMA9_PRB0_START, 0);
    /* Point the status page somewhere harmless, as Linux does on unload. */
    Gma9Write(a, GMA9_HWS_PGA, 0x1ffff000);
}

/* Free ring space in bytes. Called under RingLock. */
static ULONG Gma9RingSpace(PGMA9_ADAPTER a)
{
    ULONG space;
    ULONG head = Gma9Read(a, GMA9_PRB0_HEAD) & GMA9_RING_HEAD_MASK;
    a->TraceHead = head;
    /* Reserve one complete cache line even when HEAD is inside a packet. */
    space = (head - a->RingTail) & (GMA9_RING_SIZE - 1);
    if (!space) space = GMA9_RING_SIZE;
    return space > 64 ? space - 64 : 0;
}

/* Waits (briefly: we are at DISPATCH_LEVEL) for room for 'dwords' and
 * handles the wrap. Returns FALSE if the GPU does not make progress; the
 * TDR will then recover. */
static BOOLEAN Gma9RingBegin(PGMA9_ADAPTER a, ULONG dwords)
{
    ULONG bytes = dwords * 4;
    ULONG tries;

    if (a->RingHung) {
        return FALSE;
    }
    if (a->RingTail + bytes > GMA9_RING_SIZE) {
        ULONG pad = GMA9_RING_SIZE - a->RingTail;
        for (tries = 0; Gma9RingSpace(a) < pad; tries++) {
            if (tries > 2000) {
                return FALSE;
            }
            KeStallExecutionProcessor(10);
        }
        while (a->RingTail < GMA9_RING_SIZE) {
            a->RingVa[a->RingTail / 4] = GMA9_MI_NOOP;
            a->RingTail += 4;
        }
        a->RingTail = 0;
    }
    for (tries = 0; Gma9RingSpace(a) < bytes; tries++) {
        if (tries > 2000) {          /* ~20 ms */
            GMA9_ERR("ring full\n");
            return FALSE;
        }
        KeStallExecutionProcessor(10);
    }
    return TRUE;
}

static VOID Gma9RingEmit(PGMA9_ADAPTER a, ULONG dw)
{
    a->RingVa[a->RingTail / 4] = dw;
    a->RingTail += 4;
}

static VOID Gma9RingAdvance(PGMA9_ADAPTER a)
{
    a->RingTail &= GMA9_RING_SIZE - 1;
    /* Complete the UC writes and read the last fence back before publishing
     * TAIL. The last two dwords are always the fence and USER_INTERRUPT. */
    GMA9_WMB();
    (VOID)a->RingVa[((a->RingTail - 8u) & (GMA9_RING_SIZE - 1)) / 4];
    GMA9_WMB();
    Gma9Write(a, GMA9_PRB0_TAIL, a->RingTail & GMA9_RING_TAIL_MASK);
    (VOID)Gma9Read(a, GMA9_PRB0_TAIL);
}

BOOLEAN Gma9HwWaitIdle(PGMA9_ADAPTER a, ULONG timeoutMs)
{
    ULONG t;
    for (t = 0; t < timeoutMs; t++) {
        ULONG head = Gma9Read(a, GMA9_PRB0_HEAD) & GMA9_RING_HEAD_MASK;
        ULONG tail = Gma9Read(a, GMA9_PRB0_TAIL) & GMA9_RING_TAIL_MASK;
        if (head == tail && Gma9HwCompletedFence(a) == a->LastSubmittedFence) {
            return TRUE;
        }
        if (KeGetCurrentIrql() <= APC_LEVEL) {
            LARGE_INTEGER d;
            d.QuadPart = -10000;      /* 1 ms */
            KeDelayExecutionThread(KernelMode, FALSE, &d);
        } else {
            KeStallExecutionProcessor(1000);
        }
    }
    return FALSE;
}

/* ------------------------------------------------------------------ */
/* Submission                                                           */
/* ------------------------------------------------------------------ */

/* Gen3 may expose the IRQ before a single status write is visible.
 * Follow the legacy i915 completion sequence, using a separate scratch
 * slot and posting the actual fence repeatedly before MI_USER_INTERRUPT.
 * Both packet types occupy five 64-byte lines: two batch words or NOPs,
 * one flush, four NOPs, 24 three-dword stores and one interrupt. */
#define GMA9_MARKER_DWORDS 78u
static VOID Gma9EmitMarker(PGMA9_ADAPTER a, ULONG index, ULONG fence)
{
    ULONG i;
    Gma9RingEmit(a, GMA9_MI_FLUSH);
    for (i = 0; i < 4; ++i) Gma9RingEmit(a, GMA9_MI_NOOP);
    for (i = 0; i < 24; ++i) {
        Gma9RingEmit(a, GMA9_MI_STORE_DWORD_INDEX);
        Gma9RingEmit(a, (i < 16 ? GMA9_HWS_SCRATCH_INDEX : index) << 2);
        Gma9RingEmit(a, fence);
    }
    Gma9RingEmit(a, GMA9_MI_USER_INTERRUPT);
}

NTSTATUS APIENTRY Gma9SubmitCommand(CONST HANDLE hAdapter, CONST DXGKARG_SUBMITCOMMAND *s)
{
    PGMA9_ADAPTER a = (PGMA9_ADAPTER)hAdapter;
    KIRQL irql;
    ULONG start = 0;
    BOOLEAN runBatch, invalid = FALSE;

    InterlockedIncrement(&a->TraceSubmit);
    runBatch = (s->DmaBufferSubmissionEndOffset > s->DmaBufferSubmissionStartOffset) &&
               !s->Flags.NullRendering;
    invalid = !s->Flags.NullRendering && s->DmaBufferSubmissionEndOffset < s->DmaBufferSubmissionStartOffset;
    if (runBatch) {
        /* VidMm already includes BaseAddress in DmaBufferPhysicalAddress.
         * Check the entire submitted interval before adding the offset. */
        if (s->DmaBufferSubmissionEndOffset > s->DmaBufferSize ||
            s->DmaBufferSubmissionEndOffset - s->DmaBufferSubmissionStartOffset < 8 ||
            ((s->DmaBufferSubmissionStartOffset | s->DmaBufferSubmissionEndOffset |
              s->DmaBufferPhysicalAddress.LowPart) & 3) ||
            s->DmaBufferSegmentId != GMA9_SEGMENT_APERTURE ||
            s->DmaBufferPhysicalAddress.HighPart != 0 ||
            s->DmaBufferPhysicalAddress.LowPart < a->ApertureSegBase ||
            s->DmaBufferSubmissionEndOffset > a->ApertureSegSize ||
            s->DmaBufferPhysicalAddress.LowPart - a->ApertureSegBase >
                a->ApertureSegSize - s->DmaBufferSubmissionEndOffset) {
            GMA9_ERR("DMA blocked seg=%u base=%08x end=%u\n", s->DmaBufferSegmentId,
                     s->DmaBufferPhysicalAddress.LowPart, s->DmaBufferSubmissionEndOffset);
            invalid = TRUE;
            runBatch = FALSE;
        } else {
            start = s->DmaBufferPhysicalAddress.LowPart + s->DmaBufferSubmissionStartOffset;
        }
    }

    KeAcquireSpinLock(&a->RingLock, &irql);
    if (invalid || !Gma9RingBegin(a, 2 + GMA9_MARKER_DWORDS)) {
        a->RingHung = TRUE;
        /* Hung: record the fence as submitted; the scheduler's timeout
         * detection will reset us. */
        a->LastSubmittedFence = s->SubmissionFenceId;
        KeReleaseSpinLock(&a->RingLock, irql);
        return STATUS_SUCCESS;
    }
    if (runBatch) {
        /* All batches run non-secure: the CS refuses privileged MI
         * commands inside them. */
        Gma9RingEmit(a, GMA9_MI_BATCH_BUFFER_START | GMA9_MI_BATCH_GTT);
        Gma9RingEmit(a, start | GMA9_MI_BATCH_NON_SECURE);
    } else {
        Gma9RingEmit(a, GMA9_MI_NOOP);
        Gma9RingEmit(a, GMA9_MI_NOOP);
    }
    Gma9EmitMarker(a, GMA9_HWS_FENCE_INDEX, s->SubmissionFenceId);
    a->LastSubmittedFence = s->SubmissionFenceId;
    Gma9RingAdvance(a);
    KeReleaseSpinLock(&a->RingLock, irql);

    if (s->Flags.Paging) {
        Gma9WindowOnPagingSubmit(a, s->SubmissionFenceId, s->pDmaBufferPrivateData,
                                 s->DmaBufferPrivateDataSize);
    }
    GMA9_TRACE("submit fence %u at %08x (%u bytes)%s\n", s->SubmissionFenceId, start,
               s->DmaBufferSubmissionEndOffset - s->DmaBufferSubmissionStartOffset,
               s->Flags.Paging ? " paging" : "");
    return STATUS_SUCCESS;
}

/*
 * No mid-buffer preemption on gen3. We queue a marker behind everything
 * already submitted; when it lands, everything before it is complete and
 * the ISR reports the preemption with the last completed fence.
 */
NTSTATUS APIENTRY Gma9PreemptCommand(CONST HANDLE hAdapter, CONST DXGKARG_PREEMPTCOMMAND *p)
{
    PGMA9_ADAPTER a = (PGMA9_ADAPTER)hAdapter;
    KIRQL irql;

    KeAcquireSpinLock(&a->RingLock, &irql);
    a->PendingPreemptFence = p->PreemptionFenceId;
    if (Gma9RingBegin(a, 2 + GMA9_MARKER_DWORDS)) {
        Gma9RingEmit(a, GMA9_MI_NOOP);
        Gma9RingEmit(a, GMA9_MI_NOOP);
        Gma9EmitMarker(a, GMA9_HWS_PREEMPT_INDEX, p->PreemptionFenceId);
        Gma9RingAdvance(a);
    }
    KeReleaseSpinLock(&a->RingLock, irql);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY Gma9QueryCurrentFence(CONST HANDLE hAdapter, DXGKARG_QUERYCURRENTFENCE *f)
{
    PGMA9_ADAPTER a = (PGMA9_ADAPTER)hAdapter;
    PAGED_CODE();
    /* A stale write must not rewind a fence already reported by our ISR. */
    f->CurrentFence = Gma9HwCompletedFence(a);
    if (Gma9FenceAfter(a->LastCompletedFence, f->CurrentFence))
        f->CurrentFence = a->LastCompletedFence;
    a->TraceFence = f->CurrentFence;
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Interrupts                                                           */
/* ------------------------------------------------------------------ */

#define GMA9_IRQ_ENABLED (GMA9_IRQ_USER | GMA9_IRQ_PIPE_A_EVENT | GMA9_IRQ_PIPE_B_EVENT)

VOID Gma9HwEnableInterrupts(PGMA9_ADAPTER a)
{
    /* Clear stale pipe status (W1C), then unmask. */
    Gma9Write(a, GMA9_PIPESTAT(0), Gma9Read(a, GMA9_PIPESTAT(0)) & GMA9_PIPESTAT_STATUS_MASK);
    Gma9Write(a, GMA9_PIPESTAT(1), Gma9Read(a, GMA9_PIPESTAT(1)) & GMA9_PIPESTAT_STATUS_MASK);
    Gma9Write(a, GMA9_IIR, 0xffffffff);
    Gma9Write(a, GMA9_IIR, 0xffffffff);
    Gma9Write(a, GMA9_IMR, ~GMA9_IRQ_ENABLED);
    Gma9Write(a, GMA9_IER, GMA9_IRQ_ENABLED);
    (VOID)Gma9Read(a, GMA9_IER);
    a->PipeStatEnable = 0; /* both PIPESTAT enable masks were cleared above */
    a->IrqEnabled = TRUE;
    Gma9HwUpdatePipeStat(a);
}

/* Safe at any IRQL. */
VOID Gma9HwDisableInterrupts(PGMA9_ADAPTER a)
{
    if (a->Mmio == NULL) {
        return;
    }
    a->IrqEnabled = FALSE;
    Gma9Write(a, GMA9_IMR, 0xffffffff);
    Gma9Write(a, GMA9_IER, 0);
    Gma9Write(a, GMA9_PIPESTAT(0), Gma9Read(a, GMA9_PIPESTAT(0)) & GMA9_PIPESTAT_STATUS_MASK);
    Gma9Write(a, GMA9_PIPESTAT(1), Gma9Read(a, GMA9_PIPESTAT(1)) & GMA9_PIPESTAT_STATUS_MASK);
    Gma9Write(a, GMA9_IIR, 0xffffffff);
    (VOID)Gma9Read(a, GMA9_IIR);
}

/* Keep a private physical vblank heartbeat while interrupts are enabled.
 * If the final USER interrupt races HWS visibility there may be no next
 * batch to wake the scheduler. OS vsync notification is gated separately. */
VOID Gma9HwUpdatePipeStat(PGMA9_ADAPTER a)
{
    ULONG want = a->IrqEnabled ? GMA9_PIPESTAT_VBLANK_ENABLE : 0;
    if (want != a->PipeStatEnable) {
        a->PipeStatEnable = want;
        Gma9Write(a, GMA9_PIPESTAT(a->Pipe), want);
        (VOID)Gma9Read(a, GMA9_PIPESTAT(a->Pipe));
    }
}

static VOID Gma9ObserveVblank(PGMA9_ADAPTER a)
{
    /* Read back at a real vblank, not only immediately after writing. */
    if (a->FlipPending && a->PlaneEnabled) {
        a->TraceVblankAddr = Gma9Read(a, GMA9_DSPADDR(a->Plane));
        a->TraceVblankCtl = Gma9Read(a, GMA9_DSPCNTR(a->Plane));
        a->TraceVblankStride = Gma9Read(a, GMA9_DSPSTRIDE(a->Plane));
    }
    if (a->FlipPending) {
        if (a->FlipArmedLate) {
            /* DSPADDR was written inside this blank; it latches at
             * the next one. */
            a->FlipArmedLate = FALSE;
        } else {
            a->ScanoutAddress = a->CurAddress;
            a->FlipPending = FALSE;
        }
    }
}

BOOLEAN Gma9InterruptRoutine(CONST PVOID ctx, ULONG MessageNumber)
{
    PGMA9_ADAPTER a = (PGMA9_ADAPTER)ctx;
    ULONG iir, ps[2], p;
    BOOLEAN queueDpc = FALSE;
    DXGKARGCB_NOTIFY_INTERRUPT_DATA n;

    UNREFERENCED_PARAMETER(MessageNumber);

    if (a == NULL || !a->Started || a->Mmio == NULL) {
        return FALSE;
    }
    iir = Gma9Read(a, GMA9_IIR);
    if (iir == 0 || iir == 0xffffffff) {
        return FALSE;               /* shared line, not ours (or gone) */
    }
    a->Interrupts++;

    /* Pipe status must be acked before IIR on gen3, or the event bit in
     * IIR re-asserts immediately. */
    ps[0] = ps[1] = 0;
    for (p = 0; p < 2; p++) {
        ULONG ev = p ? GMA9_IRQ_PIPE_B_EVENT : GMA9_IRQ_PIPE_A_EVENT;
        if (iir & ev) {
            ps[p] = Gma9Read(a, GMA9_PIPESTAT(p));
            Gma9Write(a, GMA9_PIPESTAT(p), ps[p]);
        }
    }
    Gma9Write(a, GMA9_IIR, iir);
    (VOID)Gma9Read(a, GMA9_IIR);

    /* Only inspect real HWS writes. Never infer completion from HEAD or time. */
    if (a->IrqEnabled && a->HwsVa != NULL &&
        ((iir & GMA9_IRQ_USER) || (ps[a->Pipe] & GMA9_PIPESTAT_VBLANK_STATUS))) {
        ULONG fence = a->HwsVa[GMA9_HWS_FENCE_INDEX];
        ULONG pre = a->HwsVa[GMA9_HWS_PREEMPT_INDEX];
        a->TraceFence = fence;
        if (Gma9FenceAfter(fence, a->LastCompletedFence)) {
            if (!(iir & GMA9_IRQ_USER)) a->TraceRescue++;
            a->TraceNotify++;
            a->LastCompletedFence = fence;
            RtlZeroMemory(&n, sizeof(n));
            n.InterruptType = DXGK_INTERRUPT_DMA_COMPLETED;
            n.DmaCompleted.SubmissionFenceId = fence;
            n.DmaCompleted.NodeOrdinal = 0;
            n.DmaCompleted.EngineOrdinal = 0;
            a->Dxgk.DxgkCbNotifyInterrupt(a->Dxgk.DeviceHandle, &n);
            queueDpc = TRUE;
        }
        if (a->PendingPreemptFence != 0 && pre == a->PendingPreemptFence) {
            RtlZeroMemory(&n, sizeof(n));
            n.InterruptType = DXGK_INTERRUPT_DMA_PREEMPTED;
            n.DmaPreempted.PreemptionFenceId = pre;
            n.DmaPreempted.LastCompletedFenceId = a->LastCompletedFence;
            n.DmaPreempted.NodeOrdinal = 0;
            n.DmaPreempted.EngineOrdinal = 0;
            a->Dxgk.DxgkCbNotifyInterrupt(a->Dxgk.DeviceHandle, &n);
            a->PendingPreemptFence = 0;
            queueDpc = TRUE;
        }
    }

    if (ps[a->Pipe] & GMA9_PIPESTAT_VBLANK_STATUS) {
        a->Vblanks++;
    }
    if ((ps[a->Pipe] & GMA9_PIPESTAT_VBLANK_STATUS) &&
        (a->VsyncRequested || a->FlipPending)) {
        Gma9ObserveVblank(a);
        RtlZeroMemory(&n, sizeof(n));
        n.InterruptType = DXGK_INTERRUPT_CRTC_VSYNC;
        n.CrtcVsync.VidPnTargetId = GMA9_TARGET_ID;
        n.CrtcVsync.PhysicalAddress.QuadPart = a->ScanoutAddress;
        a->Dxgk.DxgkCbNotifyInterrupt(a->Dxgk.DeviceHandle, &n);
        queueDpc = TRUE;
        Gma9HwUpdatePipeStat(a);
    }
    if (ps[a->Pipe] & GMA9_PIPESTAT_FIFO_UNDERRUN) {
        /* Seen on gen3 at high resolutions with heavy memory traffic. */
        GMA9_TRACE("pipe %u FIFO underrun\n", a->Pipe);
    }
    if (iir & GMA9_IRQ_CMD_PARSER_ERROR) {
        a->TraceEir = Gma9Read(a, GMA9_EIR);
        a->TraceIpehr = Gma9Read(a, GMA9_IPEHR);
        GMA9_ERR("command parser error, EIR %08x IPEHR %08x\n",
                 Gma9Read(a, GMA9_EIR), Gma9Read(a, GMA9_IPEHR));
        Gma9Write(a, GMA9_EIR, Gma9Read(a, GMA9_EIR));
    }

    if (queueDpc) {
        a->Dxgk.DxgkCbQueueDpc(a->Dxgk.DeviceHandle);
    }
    return TRUE;
}

VOID Gma9DpcRoutine(CONST PVOID ctx)
{
    PGMA9_ADAPTER a = (PGMA9_ADAPTER)ctx;
    a->Dxgk.DxgkCbNotifyDpc(a->Dxgk.DeviceHandle);
}

typedef struct _GMA9_SYNC_VSYNC {
    PGMA9_ADAPTER Adapter;
    BOOLEAN Enable;
} GMA9_SYNC_VSYNC;

static BOOLEAN Gma9SyncVsync(PVOID ctx)
{
    GMA9_SYNC_VSYNC *s = (GMA9_SYNC_VSYNC *)ctx;
    if (!s->Adapter->IrqEnabled) {
        Gma9HwEnableInterrupts(s->Adapter);
    }
    s->Adapter->VsyncRequested = s->Enable;
    Gma9HwUpdatePipeStat(s->Adapter);
    return TRUE;
}

NTSTATUS APIENTRY Gma9ControlInterrupt(CONST HANDLE hAdapter, CONST DXGK_INTERRUPT_TYPE type,
                                       BOOLEAN enable)
{
    PGMA9_ADAPTER a = (PGMA9_ADAPTER)hAdapter;
    GMA9_SYNC_VSYNC s;
    BOOLEAN ret;

    PAGED_CODE();
    GMA9_INFO("ddi ControlInterrupt\n");
    if (type != DXGK_INTERRUPT_CRTC_VSYNC) {
        return STATUS_NOT_IMPLEMENTED;
    }
    s.Adapter = a;
    s.Enable = enable;
    return a->Dxgk.DxgkCbSynchronizeExecution(a->Dxgk.DeviceHandle, Gma9SyncVsync, &s, 0, &ret);
}

/* ------------------------------------------------------------------ */
/* Timeout detection and recovery                                       */
/* ------------------------------------------------------------------ */

/* Copy the commands around ACTHD while the engine is still stuck, so the
 * instruction that hung can be decoded from LastLog or the minidump.
 * PASSIVE_LEVEL. The ring is read through its own mapping; anything else
 * in the aperture through one temporary uncached page of the aperture BAR
 * (a CPU read through the GTT; the stalled render engine is not involved). */
static VOID Gma9CaptureHang(PGMA9_ADAPTER a)
{
    ULONG acthd = Gma9Read(a, GMA9_ACTHD) & ~3u;
    ULONG start, i, n;
    PHYSICAL_ADDRESS pa;
    volatile ULONG *page;

    a->HangActhd = acthd;
    a->HangEsr = Gma9Read(a, GMA9_ESR);
    a->HangEir = Gma9Read(a, GMA9_EIR);
    a->HangPgtblEr = Gma9Read(a, GMA9_PGTBL_ER);
    a->HangInstdone = Gma9Read(a, GMA9_INSTDONE);
    a->HangPte = (a->Gtt && acthd / GMA9_PAGE_SIZE < a->NumGttEntries) ?
                 READ_REGISTER_ULONG((PULONG)&a->Gtt[acthd / GMA9_PAGE_SIZE]) : 0;
    a->HangWindowValid = 0;
    RtlZeroMemory(a->HangBatch, sizeof(a->HangBatch));
    if (acthd >= a->ApertureSize) return;

    /* 16 dwords before ACTHD and 16 from it, inside one 4 KB page. */
    start = acthd >= 64 ? acthd - 64 : 0;
    if ((start & ~(GMA9_PAGE_SIZE - 1)) != (acthd & ~(GMA9_PAGE_SIZE - 1)))
        start = acthd & ~(GMA9_PAGE_SIZE - 1);
    n = GMA9_HANG_DWORDS;
    if (start + n * 4 > (start & ~(GMA9_PAGE_SIZE - 1)) + GMA9_PAGE_SIZE)
        n = ((start & ~(GMA9_PAGE_SIZE - 1)) + GMA9_PAGE_SIZE - start) / 4;
    a->HangWindowGpu = start;

    if (a->RingVa && start >= a->RingGpu && start - a->RingGpu < GMA9_RING_SIZE) {
        for (i = 0; i < n; ++i) a->HangBatch[i] = a->RingVa[(start - a->RingGpu) / 4 + i];
        a->HangWindowValid = n;
        return;
    }
    if (!(a->HangPte & GMA9_PTE_VALID) || a->AperturePhys.QuadPart == 0) return;
    pa.QuadPart = a->AperturePhys.QuadPart + (start & ~(GMA9_PAGE_SIZE - 1));
    page = (volatile ULONG *)MmMapIoSpace(pa, GMA9_PAGE_SIZE, MmNonCached);
    if (page == NULL) return;
    for (i = 0; i < n; ++i)
        a->HangBatch[i] = page[((start & (GMA9_PAGE_SIZE - 1)) / 4) + i];
    MmUnmapIoSpace((PVOID)page, GMA9_PAGE_SIZE);
    a->HangWindowValid = n;
}

static VOID Gma9LogHang(PGMA9_ADAPTER a)
{
    ULONG i;
    GMA9_ERR("HANG 0.3.6 #%u acthd=%08x pte=%08x pgtbl_er=%08x esr=%08x eir=%08x instdone=%08x 3d=%u\n",
             a->Hangs, a->HangActhd, a->HangPte, a->HangPgtblEr, a->HangEsr, a->HangEir,
             a->HangInstdone, (ULONG)a->TraceBatch3D);
    for (i = 0; i + 8 <= a->HangWindowValid; i += 8) {
        GMA9_ERR("hang %08x: %08x %08x %08x %08x %08x %08x %08x %08x\n",
                 a->HangWindowGpu + i * 4, a->HangBatch[i], a->HangBatch[i+1], a->HangBatch[i+2],
                 a->HangBatch[i+3], a->HangBatch[i+4], a->HangBatch[i+5], a->HangBatch[i+6],
                 a->HangBatch[i+7]);
    }
    if (!a->HangWindowValid) GMA9_ERR("hang window unavailable\n");
}

/*
 * Render reset through GDRST in PCI config space, the method Linux uses
 * for 915/945 (i915_do_reset): set the enable bit, wait for the status
 * bit, clear, wait for it to drop.
 * TODO(hw-verify): whether the display survives this on 915GM.
 */
static NTSTATUS Gma9WaitReset(PGMA9_ADAPTER a, BOOLEAN asserted)
{
    ULONG n, t;
    UCHAR v;
    NTSTATUS st;
    for (t = 0; t < 500; ++t) {
        n = 0;
        v = 0;
        st = a->Dxgk.DxgkCbReadDeviceSpace(a->Dxgk.DeviceHandle, DXGK_WHICHSPACE_CONFIG,
                                            &v, GMA9_PCI_GDRST, 1, &n);
        if (!NT_SUCCESS(st) || n != 1 || v == 0xff) return STATUS_DEVICE_HARDWARE_ERROR;
        if (((v & GMA9_GDRST_STATUS) != 0) == asserted) return STATUS_SUCCESS;
        KeStallExecutionProcessor(100);
    }
    return STATUS_DEVICE_HARDWARE_ERROR;
}

NTSTATUS Gma9HwResetGpu(PGMA9_ADAPTER a)
{
    UCHAR v = GMA9_GDRST_ENABLE;
    ULONG n = 0;
    NTSTATUS status, clear;
    PAGED_CODE();
    status = a->Dxgk.DxgkCbWriteDeviceSpace(a->Dxgk.DeviceHandle, DXGK_WHICHSPACE_CONFIG,
                                             &v, GMA9_PCI_GDRST, 1, &n);
    if (NT_SUCCESS(status) && n == 1)
        status = Gma9WaitReset(a, TRUE);
    else
        status = STATUS_DEVICE_HARDWARE_ERROR;
    /* Release even if assertion timed out. A read returning zero alone
     * must never be treated as evidence that a reset took place. */
    v = 0;
    n = 0;
    clear = a->Dxgk.DxgkCbWriteDeviceSpace(a->Dxgk.DeviceHandle, DXGK_WHICHSPACE_CONFIG,
                                            &v, GMA9_PCI_GDRST, 1, &n);
    if (!NT_SUCCESS(clear) || n != 1) return STATUS_DEVICE_HARDWARE_ERROR;
    clear = Gma9WaitReset(a, FALSE);
    return NT_SUCCESS(status) ? clear : status;
}

NTSTATUS APIENTRY CALLBACK Gma9ResetFromTimeout(CONST HANDLE hAdapter)
{
    PGMA9_ADAPTER a = (PGMA9_ADAPTER)hAdapter;
    NTSTATUS status;

    PAGED_CODE();

    a->Hangs++;
    a->TraceMiMode = Gma9Read(a, GMA9_MI_MODE);
    a->TraceEir = Gma9Read(a, GMA9_EIR);
    a->TraceIpehr = Gma9Read(a, GMA9_IPEHR);
    a->TraceFailFence = a->LastSubmittedFence;
    /* A second timeout may replace the original record in the minidump. */
    if (a->Hangs == 1) {
        a->FirstTimeout[0] = a->LastSubmittedFence;
        a->FirstTimeout[1] = Gma9HwCompletedFence(a);
        a->FirstTimeout[2] = Gma9Read(a, GMA9_PRB0_HEAD);
        a->FirstTimeout[3] = Gma9Read(a, GMA9_PRB0_TAIL);
        a->FirstTimeout[4] = Gma9Read(a, GMA9_ACTHD);
        a->FirstTimeout[5] = a->TraceMiMode;
        a->FirstTimeout[6] = a->TraceEir;
        a->FirstTimeout[7] = a->TraceIpehr;
        a->FirstTimeout[8] = a->LastCompletedFence;
        a->FirstTimeout[9] = a->PendingPreemptFence;
        a->FirstTimeout[10] = a->TraceRescue;
        a->FirstTimeout[11] = a->TraceNotify;
        a->FirstTimeout[12] = a->RingTail;
        a->FirstTimeout[13] = a->RingVa ?
            a->RingVa[((a->RingTail - 8u) & (GMA9_RING_SIZE - 1)) / 4] : 0;
        a->FirstTimeout[14] = a->HwsVa ? a->HwsVa[GMA9_HWS_SCRATCH_INDEX] : 0;
        a->FirstTimeout[15] = Gma9Read(a, GMA9_HWS_PGA);
        Gma9CaptureHang(a);
    }
    GMA9_ERR("GPU timeout: fence hw %u done %u submitted %u, head %08x tail %08x acthd %08x "
             "ipehr %08x instdone %08x\n",
             Gma9HwCompletedFence(a), a->LastCompletedFence, a->LastSubmittedFence,
             Gma9Read(a, GMA9_PRB0_HEAD), Gma9Read(a, GMA9_PRB0_TAIL),
             Gma9Read(a, GMA9_ACTHD), Gma9Read(a, GMA9_IPEHR), Gma9Read(a, GMA9_INSTDONE));
    if (a->Hangs == 1) Gma9LogHang(a);

    /* 3D hung the GPU once: new contexts and new UMD instances run without
     * 3D for the rest of this boot, so DWM falls back to Basic instead of
     * hanging again until dxgkrnl gives up with 0x116. */
    if (a->Enable3D && a->TraceBatch3D) {
        a->Quarantine3D = TRUE;
        GMA9_ERR("3D disabled until reboot after a GPU hang\n");
    }

    Gma9HwDisableInterrupts(a);
    /* Keep the valid status page and ring backing until reset completes. */
    Gma9CursorUpdate(a, TRUE);
    Gma9Write(a, GMA9_MI_MODE, (GMA9_STOP_RING << 16) | GMA9_STOP_RING);
    (VOID)Gma9Read(a, GMA9_MI_MODE);
    a->RingHung = TRUE;
    Gma9DisplaySaveForReset(a);
    status = Gma9HwResetGpu(a);
    a->ResetPgetblBefore = Gma9Read(a, GMA9_PGETBL_CTL);
    /* Whatever the reset handshake said, the GTT and the display must come
     * back, or the screen stays dark and the next submission hangs. */
    if (!Gma9HwRestoreGttControl(a)) {
        GMA9_ERR("reset: GTT not enabled again (PGETBL_CTL %08x, saved %08x)\n",
                 Gma9Read(a, GMA9_PGETBL_CTL), a->SavedPgetblCtl);
        if (NT_SUCCESS(status)) status = STATUS_DEVICE_HARDWARE_ERROR;
    }
    a->ResetPgetblAfter = Gma9Read(a, GMA9_PGETBL_CTL);
    a->ResetDisplayWrites = Gma9DisplayRestoreAfterReset(a);
    GMA9_ERR("reset %08x: PGETBL_CTL %08x -> %08x, display registers rewritten %u\n",
             status, a->ResetPgetblBefore, a->ResetPgetblAfter, a->ResetDisplayWrites);
    Gma9LogFlush();
    if (!NT_SUCCESS(status)) return status;
    Gma9HwStopRing(a);
    /* After a reset, dxgkrnl treats everything submitted as done. */
    a->LastCompletedFence = a->LastSubmittedFence;
    a->PendingPreemptFence = 0;
    a->FlipPending = FALSE;
    a->FlipArmedLate = FALSE;
    Gma9WindowReset(a);
    return status;
}

NTSTATUS APIENTRY CALLBACK Gma9RestartFromTimeout(CONST HANDLE hAdapter)
{
    PGMA9_ADAPTER a = (PGMA9_ADAPTER)hAdapter;
    NTSTATUS status;

    PAGED_CODE();

    if (!Gma9HwRestoreGttControl(a)) return STATUS_DEVICE_HARDWARE_ERROR;
    Gma9HwBindLocal(a);
    Gma9RestoreApertureShadow(a);
    status = Gma9HwInitRing(a);
    if (!NT_SUCCESS(status)) {
        GMA9_ERR("restart: ring init failed %08x\n", status);
        Gma9LogFlush();
        return status;
    }
    a->PipeStatEnable = 0xffffffff;  /* force a rewrite */
    Gma9HwEnableInterrupts(a);
    if (a->PlaneEnabled) {
        Gma9DisplayProgramPlane(a);
    }
    GMA9_ERR("restart ok, ring at %08x\n", a->RingGpu);
    Gma9LogFlush();
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY Gma9CollectDbgInfo(CONST HANDLE hAdapter, CONST DXGKARG_COLLECTDBGINFO *d)
{
    PGMA9_ADAPTER a = (PGMA9_ADAPTER)hAdapter;
    ULONG *out = (ULONG *)d->pBuffer;
    ULONG n = 0, max, i;

    PAGED_CODE();
    GMA9_INFO("ddi CollectDbgInfo\n");

    /* Raw dump, picked up in the TDR minidump. 0.3.5 only kept the first
     * ~38 dwords, so the hang window comes first (layout in docs/HISTORY.md, 0.3.6). */
    max = (ULONG)(d->BufferSize / sizeof(ULONG));
#define GMA9_DBG(v) do { if (n < max) out[n++] = (v); } while (0)
    GMA9_DBG(0x47394442u);    /* 'BD9G' */
    GMA9_DBG(d->Reason);
    GMA9_DBG(0x00030600u);    /* layout version: 0.3.6 */
    GMA9_DBG(a->Hangs);
    GMA9_DBG(a->HangActhd);
    GMA9_DBG(a->HangPte);
    GMA9_DBG(a->HangPgtblEr);
    GMA9_DBG(a->HangEsr);
    GMA9_DBG(a->SavedPgetblCtl);
    GMA9_DBG(a->ResetPgetblAfter);
    GMA9_DBG(a->HangWindowGpu);
    /* 24 dwords: 16 before ACTHD, ACTHD itself and 7 after. */
    for (i = 0; i < 24; ++i) GMA9_DBG(i < a->HangWindowValid ? a->HangBatch[i] : 0);
    GMA9_DBG(a->LastSubmittedFence);
    GMA9_DBG(a->LastCompletedFence);
    if (a->Mmio != NULL) {
        GMA9_DBG(Gma9HwCompletedFence(a));
        GMA9_DBG(Gma9Read(a, GMA9_PRB0_HEAD));
        GMA9_DBG(Gma9Read(a, GMA9_PRB0_TAIL));
        GMA9_DBG(Gma9Read(a, GMA9_ACTHD));
        GMA9_DBG(Gma9Read(a, GMA9_PGETBL_CTL));
        GMA9_DBG(Gma9Read(a, GMA9_PGTBL_ER));
        GMA9_DBG(Gma9Read(a, GMA9_ESR));
        GMA9_DBG(Gma9Read(a, GMA9_EIR));
        GMA9_DBG(Gma9Read(a, GMA9_INSTDONE));
        GMA9_DBG(Gma9Read(a, GMA9_PRB0_START));
        GMA9_DBG(Gma9Read(a, GMA9_PRB0_CTL));
        GMA9_DBG(Gma9Read(a, GMA9_MI_MODE));
        GMA9_DBG(a->ResetPgetblBefore);
        GMA9_DBG(a->ResetDisplayWrites);
        GMA9_DBG(Gma9Read(a, GMA9_PIPECONF(a->Pipe)));
        GMA9_DBG(Gma9Read(a, GMA9_DPLL(a->Pipe)));
        if (a->Hangs) {
            GMA9_DBG(0x34524454u); /* TDR4: state at the first reset */
            for (i = 0; i < 16; ++i) GMA9_DBG(a->FirstTimeout[i]);
        }
        for (i = 24; i < a->HangWindowValid; ++i) GMA9_DBG(a->HangBatch[i]);
    }
#undef GMA9_DBG
    return STATUS_SUCCESS;
}
