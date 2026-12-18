/* Bounded boot diagnostics for Windows 7. The worker never touches MMIO,
 * paging windows, or dxgkrnl callbacks. Stop and join before teardown. */
#include <ntifs.h>
#include "gma9kmd.h"

/* Only read driver-owned system RAM, never MMIO or an aperture BAR.
 * A sample is advisory: the next flip may race it. Never log pixel values. */
static VOID Gma9SamplePrimary(PGMA9_ADAPTER a)
{
    ULONG addr = a->CurAddress, pitch = a->CurStride, w = a->CurWidth, h = a->CurHeight;
    ULONG off, x, y, count = 0, lit = 0, diff = 0, first = 0;
    ULONG srcOff = 0, srcLit = 0, mismatch = 0;
    LONG seq = a->TraceCopySeq;
    ULONG src = a->TraceCopySrc, fence = a->TraceCopyFence;
    ULONG compare = 0;
    if (!a->TraceLocal || !a->PlaneEnabled || !a->SourceVisible ||
        a->TraceSegment != GMA9_SEGMENT_LOCAL || addr < a->LocalBase ||
        (addr & 3) || !pitch || (pitch & 3) || !w || w > pitch/4 || !h) return;
    off = addr - a->LocalBase;
    if (off >= a->LocalSize || h > (a->LocalSize - off) / pitch) return;
    if (!(seq & 1) && a->TraceCopyPitch == pitch && a->TraceCopyDst == addr &&
        (LONG)(a->LastCompletedFence - fence) >= 0 && src >= a->LocalBase &&
        !(src & 3) && src != addr && src - a->LocalBase < a->LocalSize) {
        srcOff = src - a->LocalBase;
        compare = h <= (a->LocalSize - srcOff) / pitch;
    }
    for (y = 0; y < 24; ++y) {
        const volatile ULONG *row = (const volatile ULONG *)(a->TraceLocal + off +
                                     ((2*y+1)*h/48)*pitch);
        for (x = 0; x < 32; ++x) {
            ULONG pixel = row[(2*x+1)*w/64] & 0xffffffu;
            if (compare) {
                const volatile ULONG *other = (const volatile ULONG *)(a->TraceLocal + srcOff +
                                               ((2*y+1)*h/48)*pitch);
                ULONG rgb = other[(2*x+1)*w/64] & 0xffffffu;
                if (rgb) ++srcLit;
                if (rgb != pixel) ++mismatch;
            }
            if (!count) first = pixel;
            if (pixel) ++lit;
            if (pixel != first) ++diff;
            ++count;
        }
    }
    if (a->CurAddress == addr && a->CurStride == pitch && a->CurWidth == w &&
        a->CurHeight == h && a->PlaneEnabled && a->SourceVisible) {
        if (compare && a->TraceCopySeq == seq) {
            a->TraceSourceLit = srcLit;
            a->TraceMismatch = mismatch;
            GMA9_INFO("shadow sample fence=%u nonblack=%u/%u mismatch=%u\n",
                      fence, srcLit, count, mismatch);
        }
        a->TraceLit = lit;
        a->TraceDiff = diff;
        GMA9_INFO("primary sample addr=%08x nonblack=%u/%u different=%u\n", addr, lit, count, diff);
    }
}

static VOID Gma9TraceWorker(PVOID context)
{
    PGMA9_ADAPTER a = (PGMA9_ADAPTER)context;
    static const ULONG delays[] = { 250, 750, 2000, 4000, 8000, 15000, 15000, 15000 };
    LARGE_INTEGER timeout;
    ULONG i, elapsed = 0;
    NTSTATUS status;

    a->TraceLocal = (PUCHAR)MmMapLockedPagesSpecifyCache(a->LocalMdl, KernelMode,
                          MmWriteCombined, NULL, FALSE, LowPagePriority);
    if (!a->TraceLocal) GMA9_WARN("primary sampling unavailable\n");
    for (i = 0; i < sizeof(delays) / sizeof(delays[0]); ++i) {
        timeout.QuadPart = -10000LL * delays[i];
        status = KeWaitForSingleObject(&a->TraceStop, Executive, KernelMode, FALSE, &timeout);
        if (status != STATUS_TIMEOUT) {
            break;
        }
        elapsed += delays[i];
        GMA9_INFO("BOOT 0.4.0 +%ums map=%u unmap=%u device=%u ctx=%u submit=%u irq=%u vb=%u hangs=%u\n",
                  elapsed, a->TraceMap, a->TraceUnmap, a->TraceDevice, a->TraceContext,
                  a->TraceSubmit, a->Interrupts, a->Vblanks, a->Hangs);
        GMA9_INFO("ring tail=%x fence=%u completed=%u paging=%u/%u hung=%u power=%u\n",
                  a->RingTail, a->LastSubmittedFence, a->LastCompletedFence,
                  a->PagingSubmitted, a->PagingBuilt, (ULONG)a->RingHung, (ULONG)a->PowerState);
        GMA9_INFO("display commit=%u ret=%08x addressCalls=%u seg=%u flips=%u visible=%u plane=%u takeover=%u addr=%08x stride=%u\n",
                  a->TraceCommit, a->TraceCommitStatus, a->TraceAddress, a->TraceSegment,
                  a->TraceFlip, (ULONG)a->SourceVisible, (ULONG)a->PlaneEnabled,
                  (ULONG)a->TakenOver, a->CurAddress, a->CurStride);
        GMA9_INFO("cached plane=%u pipe=%u ctl=%08x addr=%08x sync=%08x head=%x hwFence=%u lastOp=%u\n",
                  a->Plane, a->Pipe, a->TraceControl, a->TraceAddressReg, a->TraceSync,
                  a->TraceHead, a->TraceFence, a->TraceLastOp);
        GMA9_INFO("mi=%08x eir=%08x ipehr=%08x timeoutFence=%u\n",
                  a->TraceMiMode, a->TraceEir, a->TraceIpehr, a->TraceFailFence);
        GMA9_INFO("3D enabled=%u umdInfo=%u ctx3D=%u batch3D=%u refused=%u cmd=%08x\n",
                  (ULONG)a->Enable3D, a->TraceUmdInfo, a->TraceCtx3D,
                  a->TraceBatch3D, a->TraceRejected, a->TraceBadCmd);
        GMA9_INFO("3D drawBatches=%u presentCalls=%u flipRequests=%u\n",
                  a->TraceDrawBatches, a->TracePresent3D, a->TraceFlip3D);
        GMA9_INFO("irq notify=%u viaVblank=%u\n", a->TraceNotify, a->TraceRescue);
        GMA9_INFO("prepatch ready=%u deferred=%u src=%08x dst=%08x\n",
                  a->TracePreReady, a->TracePreDeferred, a->TracePreSrc, a->TracePreDst);
        GMA9_INFO("present patches=%u src=%08x dst=%08x\n",
                  a->TracePresentPatch, a->TraceBltSrc, a->TraceBltDst);
        GMA9_INFO("gtt saved=%08x afterReset=%08x hangActhd=%08x hangPte=%08x quarantine3d=%u\n",
                  a->SavedPgetblCtl, a->ResetPgetblAfter, a->HangActhd, a->HangPte,
                  (ULONG)a->Quarantine3D);
        GMA9_INFO("last present ret=%08x flags=%08x dma=%u; describe primary %u/%u -> mode %u/%u\n",
                  a->TracePresentRet, a->TracePresentFlags, a->TracePresentDma,
                  a->TraceDescNum, a->TraceDescDen, a->TraceModeNum, a->TraceModeDen);
        GMA9_INFO("address rejects=%u last=%08x seg=%u\n",
                  (ULONG)a->TraceAddrRejects, a->TraceAddrReject, a->TraceAddrRejectSeg);
        GMA9_INFO("vblank ctl=%08x addr=%08x stride=%u reported=%08x\n",
                  a->TraceVblankCtl, a->TraceVblankAddr, a->TraceVblankStride, a->ScanoutAddress);
        Gma9SamplePrimary(a);
        Gma9LogSnapshot();
    }
    if (a->TraceLocal) {
        MmUnmapLockedPages(a->TraceLocal, a->LocalMdl);
        a->TraceLocal = NULL;
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

VOID Gma9TraceStart(PGMA9_ADAPTER a)
{
    OBJECT_ATTRIBUTES oa;
    HANDLE thread = NULL;
    NTSTATUS status;
    if (a->TraceThread != NULL) {
        return;
    }
    a->TraceMap = a->TraceUnmap = a->TraceDevice = a->TraceContext = 0;
    a->TraceDrawBatches = a->TracePresent3D = a->TraceFlip3D = 0;
    a->TraceSubmit = a->TraceCommit = a->TraceAddress = a->TraceFlip = 0;
    a->TraceCommitStatus = a->TraceSegment = 0;
    a->TraceControl = a->TraceAddressReg = a->TraceSync = 0;
    a->TraceHead = a->TraceFence = a->TraceLastOp = 0;
    a->TraceVblankAddr = a->TraceVblankCtl = a->TraceVblankStride = 0;
    a->TraceCopySeq = a->TraceCopyPitch = 0;
    a->TracePreReady = a->TracePreDeferred = 0;
    a->TracePreSrc = a->TracePreDst = 0;
    a->TraceBltSrc = a->TraceBltDst = a->TracePresentPatch = 0;
    KeInitializeEvent(&a->TraceStop, NotificationEvent, FALSE);
    InitializeObjectAttributes(&oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    status = PsCreateSystemThread(&thread, SYNCHRONIZE, &oa, NULL, NULL,
                                  Gma9TraceWorker, a);
    if (NT_SUCCESS(status)) {
        a->TraceThread = thread;
        GMA9_INFO("boot trace started\n");
    } else {
        GMA9_ERR("boot trace failed %08x\n", status);
    }
}

VOID Gma9TraceStop(PGMA9_ADAPTER a)
{
    if (a->TraceThread != NULL) {
        KeSetEvent(&a->TraceStop, IO_NO_INCREMENT, FALSE);
        (VOID)ZwWaitForSingleObject(a->TraceThread, FALSE, NULL);
        ZwClose(a->TraceThread);
        a->TraceThread = NULL;
    }

}
