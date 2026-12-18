/*
 * gma9_display.c - display side of the gma9 miniport: taking over the
 * pipe the VBIOS lit, child devices, VidPN DDIs, scan-out address and
 * vblank.
 *
 * Strategy (see docs/DESIGN.md): no DPLL/panel programming. We keep the
 * firmware's pipe timing (the panel's native mode), reprogram only
 * PIPESRC/panel fitter when needed, and drive one primary plane.
 * Register meanings follow the Linux i915 driver's gen3 paths
 * (i9xx_plane, i9xx_pfit, i915 vga disable); code is our own.
 *
 * Copyright (c) 2026 the gma9 authors. MIT license.
 */
#include "gma9kmd.h"
#include "gma9_gamma.inl"

#pragma alloc_text(PAGE, Gma9DisplayInit)
#pragma alloc_text(PAGE, Gma9QueryChildRelations)
#pragma alloc_text(PAGE, Gma9QueryChildStatus)
#pragma alloc_text(PAGE, Gma9QueryDeviceDescriptor)
#pragma alloc_text(PAGE, Gma9IsSupportedVidPn)
#pragma alloc_text(PAGE, Gma9RecommendFunctionalVidPn)
#pragma alloc_text(PAGE, Gma9EnumVidPnCofuncModality)
#pragma alloc_text(PAGE, Gma9SetVidPnSourceVisibility)
#pragma alloc_text(PAGE, Gma9CommitVidPn)
#pragma alloc_text(PAGE, Gma9UpdateActiveVidPnPresentPath)
#pragma alloc_text(PAGE, Gma9RecommendMonitorModes)
#pragma alloc_text(PAGE, Gma9RecommendVidPnTopology)
#pragma alloc_text(PAGE, Gma9QueryVidPnHWCapability)
#pragma alloc_text(PAGE, Gma9SetPalette)
#pragma alloc_text(PAGE, Gma9SetPointerShape)

#define GMA9_VGA_SR_INDEX   ((PUCHAR)0x3c4)
#define GMA9_VGA_SR_DATA    ((PUCHAR)0x3c5)
#define GMA9_SR01_SCREEN_OFF 0x20

/* Pixel format of the primaries we expose. The plane ignores alpha. */
#define GMA9_PRIMARY_FORMAT D3DDDIFMT_A8R8G8B8

/* ------------------------------------------------------------------ */
/* Low level helpers (safe at any IRQL)                                 */
/* ------------------------------------------------------------------ */

static ULONG Gma9Lo(ULONG v) { return (v & 0xfff) + 1; }
static ULONG Gma9Hi(ULONG v) { return ((v >> 16) & 0x1fff) + 1; }

/* On Gen3 PIPECONF[30] is double-wide, not pipe state. Confirm the
 * request bit AND the actual motion (or quiescence) of the scan line. */
static BOOLEAN Gma9WaitPipeState(PGMA9_ADAPTER a, ULONG pipe, BOOLEAN on)
{
    ULONG prev = Gma9Read(a, GMA9_PIPEDSL(pipe)) & GMA9_DSL_LINEMASK;
    ULONG stable = 0, i;
    for (i = 0; i < 1000; ++i) {
        ULONG cur, conf;
        KeStallExecutionProcessor(50);
        conf = Gma9Read(a, GMA9_PIPECONF(pipe));
        cur = Gma9Read(a, GMA9_PIPEDSL(pipe)) & GMA9_DSL_LINEMASK;
        if (conf == 0xffffffffu) return FALSE;
        if (on) {
            if ((conf & GMA9_PIPECONF_ENABLE) && cur != prev) return TRUE;
        } else if (!(conf & GMA9_PIPECONF_ENABLE) && cur == prev) {
            if (++stable >= 20) return TRUE;
        } else {
            stable = 0;
        }
        prev = cur;
    }
    return FALSE;
}

static BOOLEAN Gma9WaitFrame(PGMA9_ADAPTER a, ULONG pipe)
{
    ULONG prev, cur, i;
    if (!(Gma9Read(a, GMA9_PIPECONF(pipe)) & GMA9_PIPECONF_ENABLE)) return FALSE;
    prev = Gma9Read(a, GMA9_PIPEDSL(pipe)) & GMA9_DSL_LINEMASK;
    for (i = 0; i < 5000; ++i) {
        KeStallExecutionProcessor(10);
        cur = Gma9Read(a, GMA9_PIPEDSL(pipe)) & GMA9_DSL_LINEMASK;
        if (cur < prev) return TRUE;
        prev = cur;
    }
    return FALSE;
}

/* Turns off every primary plane that scans out of 'pipe'. */
static VOID Gma9DisablePlanesOnPipe(PGMA9_ADAPTER a, ULONG pipe)
{
    ULONG pl, cntr;
    for (pl = 0; pl < 2; pl++) {
        cntr = Gma9Read(a, GMA9_DSPCNTR(pl));
        if ((cntr & GMA9_DSPCNTR_ENABLE) &&
            (((cntr & GMA9_DSPCNTR_PIPE_B) != 0) == (pipe != 0))) {
            Gma9Write(a, GMA9_DSPCNTR(pl), cntr & ~GMA9_DSPCNTR_ENABLE);
            Gma9Write(a, GMA9_DSPADDR(pl), Gma9Read(a, GMA9_DSPADDR(pl)));  /* latch */
        }
    }
}

/*
 * Changes the pipe source size and panel fitter. Both may only change
 * while the pipe is off (Linux does it in the crtc disable/enable path).
 * The DPLL and the LVDS port are left running.
 * TODO(hw-verify): panel behaviour while the pipe is briefly off.
 */
static BOOLEAN Gma9PipeReconfigure(PGMA9_ADAPTER a, ULONG pipeSrc, ULONG pfit, ULONG pfitRatios)
{
    ULONG p = a->Pipe, pl, ctl[2], addr[2];
    ULONG conf = Gma9Read(a, GMA9_PIPECONF(p));
    ULONG oldSrc = Gma9Read(a, GMA9_PIPESRC(p));
    ULONG oldFit = Gma9Read(a, GMA9_PFIT_CONTROL);
    ULONG oldRatios = Gma9Read(a, GMA9_PFIT_PGM_RATIOS);
    if (conf == 0xffffffffu || !(conf & GMA9_PIPECONF_ENABLE)) return FALSE;
    for (pl = 0; pl < 2; ++pl) {
        ctl[pl] = Gma9Read(a, GMA9_DSPCNTR(pl));
        addr[pl] = Gma9Read(a, GMA9_DSPADDR(pl));
    }
    Gma9DisablePlanesOnPipe(a, p);
    if (!Gma9WaitFrame(a, p)) goto restore;
    Gma9Write(a, GMA9_PIPECONF(p), conf & ~GMA9_PIPECONF_ENABLE);
    if (!Gma9WaitPipeState(a, p, FALSE)) goto restore;
    if (p == 1) {
        Gma9Write(a, GMA9_PFIT_PGM_RATIOS, pfitRatios);
        Gma9Write(a, GMA9_PFIT_CONTROL, pfit);
    }
    Gma9Write(a, GMA9_PIPESRC(p), pipeSrc);
    Gma9Write(a, GMA9_PIPECONF(p), conf);
    if (Gma9WaitPipeState(a, p, TRUE) && Gma9WaitFrame(a, p)) return TRUE;
    Gma9Write(a, GMA9_PIPECONF(p), conf & ~GMA9_PIPECONF_ENABLE);
    if (Gma9WaitPipeState(a, p, FALSE)) {
        if (p == 1) {
            Gma9Write(a, GMA9_PFIT_PGM_RATIOS, oldRatios);
            Gma9Write(a, GMA9_PFIT_CONTROL, oldFit);
        }
        Gma9Write(a, GMA9_PIPESRC(p), oldSrc);
    }
restore:
    Gma9Write(a, GMA9_PIPECONF(p), conf);
    for (pl = 0; pl < 2; ++pl) {
        if ((ctl[pl] & GMA9_DSPCNTR_ENABLE) &&
            (!!(ctl[pl] & GMA9_DSPCNTR_PIPE_B) == !!p)) {
            Gma9Write(a, GMA9_DSPCNTR(pl), ctl[pl]);
            Gma9Write(a, GMA9_DSPADDR(pl), addr[pl]);
        }
    }
    GMA9_ERR("pipe %u transition timed out, rollback requested\n", p);
    return FALSE;
}

static VOID Gma9VgaDisable(PGMA9_ADAPTER a)
{
    UCHAR sr1;
    if (Gma9Read(a, GMA9_VGACNTR) & GMA9_VGA_DISP_DISABLE) return;

    /* Screen off through the VGA sequencer first, then disable the VGA
     * plane, as Linux i915_disable_vga does. Legacy VGA ports decode to
     * the boot display adapter, which is us. TODO(hw-verify). */
    WRITE_PORT_UCHAR(GMA9_VGA_SR_INDEX, 1);
    sr1 = READ_PORT_UCHAR(GMA9_VGA_SR_DATA);
    WRITE_PORT_UCHAR(GMA9_VGA_SR_DATA, (UCHAR)(sr1 | GMA9_SR01_SCREEN_OFF));
    KeStallExecutionProcessor(300);
    Gma9Write(a, GMA9_VGACNTR, GMA9_VGA_DISP_DISABLE);
    (VOID)Gma9Read(a, GMA9_VGACNTR);
}

/* Programs our primary plane from the Cur* fields. Any IRQL. */
VOID Gma9DisplayProgramPlane(PGMA9_ADAPTER a)
{
    ULONG other = a->Plane ^ 1;
    ULONG ocntr = Gma9Read(a, GMA9_DSPCNTR(other));
    ULONG cntr;

    /* Another plane on our pipe (e.g. the firmware's) would be blended
     * over ours; switch it off. */
    if ((ocntr & GMA9_DSPCNTR_ENABLE) &&
        (((ocntr & GMA9_DSPCNTR_PIPE_B) != 0) == (a->Pipe != 0))) {
        Gma9Write(a, GMA9_DSPCNTR(other), ocntr & ~GMA9_DSPCNTR_ENABLE);
        Gma9Write(a, GMA9_DSPADDR(other), Gma9Read(a, GMA9_DSPADDR(other)));
    }

    cntr = a->CurFormatBits | (a->Pipe ? GMA9_DSPCNTR_PIPE_B : 0);
    if (a->SourceVisible) {
        cntr |= GMA9_DSPCNTR_ENABLE;
    }
    /* If the native configuration matches, just latch the new address. */
    if (Gma9Read(a, GMA9_DSPCNTR(a->Plane)) != cntr ||
        Gma9Read(a, GMA9_DSPSTRIDE(a->Plane)) != a->CurStride ||
        Gma9Read(a, GMA9_DSPPOS(a->Plane)) != 0 ||
        Gma9Read(a, GMA9_DSPSIZE(a->Plane)) != (((a->CurHeight-1)<<16) | (a->CurWidth-1))) {
        Gma9Write(a, GMA9_DSPCNTR(a->Plane), cntr);
        Gma9Write(a, GMA9_DSPSTRIDE(a->Plane), a->CurStride);
        Gma9Write(a, GMA9_DSPPOS(a->Plane), 0);
        Gma9Write(a, GMA9_DSPSIZE(a->Plane), ((a->CurHeight - 1) << 16) | (a->CurWidth - 1));
    }
    Gma9Write(a, GMA9_DSPADDR(a->Plane), a->CurAddress);    /* arms the update */
    a->TraceControl = Gma9Read(a, GMA9_DSPCNTR(a->Plane));
    a->TraceAddressReg = Gma9Read(a, GMA9_DSPADDR(a->Plane));
    a->PlaneEnabled = TRUE;
    Gma9CursorUpdate(a, FALSE);
}

/* ------------------------------------------------------------------ */
/* Init: find what the firmware lit                                     */
/* ------------------------------------------------------------------ */

/* Measure eight COMPLETE frames. The first wrap is the baseline, not
 * the end of a full frame. This also works when PIPECONF bit 30 is clear.
 * Reject small backward jumps and use the median of the middle pair
 * so a delayed sample does not distort all eight intervals. */
static VOID Gma9MeasureRefresh(PGMA9_ADAPTER a)
{
    LARGE_INTEGER freq, last, now;
    ULONG prev, cur, count = 0, i, j;
    ULONGLONG ticks[8], dt, mhz;
    BOOLEAN synced = FALSE;
    a->Native.RefreshNum = 60000;
    a->Native.RefreshDen = 1000;
    last = KeQueryPerformanceCounter(&freq);
    prev = Gma9Read(a, GMA9_PIPEDSL(a->Pipe)) & GMA9_DSL_LINEMASK;
    for (i = 0; i < 150000 && count < 8; ++i) {
        KeStallExecutionProcessor(2);
        cur = Gma9Read(a, GMA9_PIPEDSL(a->Pipe)) & GMA9_DSL_LINEMASK;
        if (prev > cur && prev - cur > a->Native.VTotal / 2) {
            now = KeQueryPerformanceCounter(NULL);
            if (synced && now.QuadPart > last.QuadPart) {
                dt = (ULONGLONG)(now.QuadPart - last.QuadPart);
                j = count;
                while (j && ticks[j - 1] > dt) {
                    ticks[j] = ticks[j - 1];
                    --j;
                }
                ticks[j] = dt;
                ++count;
            }
            last = now;
            synced = TRUE;
        }
        prev = cur;
    }
    if (count == 8 && freq.QuadPart > 0) {
        dt = ticks[3] + ticks[4];
        mhz = ((ULONGLONG)freq.QuadPart * 2000 + dt / 2) / dt;
        if (mhz >= 40000 && mhz <= 100000) {
            if ((mhz % 1000) >= 900 || (mhz % 1000) <= 100) {
                mhz = ((mhz + 500) / 1000) * 1000;
            }
            a->Native.RefreshNum = (ULONG)mhz;
        }
    }
    GMA9_INFO("refresh %u.%03u Hz (%u full frames)\n", a->Native.RefreshNum / 1000,
              a->Native.RefreshNum % 1000, count);
}

/* A 915GM can drive pipe B from plane A. Reuse the active firmware
 * route. If only VGA is active, prefer an unused plane. */
static ULONG Gma9ChoosePlane(ULONG pipe, ULONG ca, ULONG cb)
{
    if ((ca & GMA9_DSPCNTR_ENABLE) && !!(ca & GMA9_DSPCNTR_PIPE_B) == !!pipe) {
        return 0;
    }
    if ((cb & GMA9_DSPCNTR_ENABLE) && !!(cb & GMA9_DSPCNTR_PIPE_B) == !!pipe) {
        return 1;
    }
    if (ca & GMA9_DSPCNTR_ENABLE) {
        return 1;
    }
    if (cb & GMA9_DSPCNTR_ENABLE) {
        return 0;
    }
    return pipe;
}

static VOID Gma9AddMode(PGMA9_ADAPTER a, ULONG w, ULONG h, BOOLEAN scaled)
{
    if (a->NumModes < GMA9_MAX_MODES) {
        a->Modes[a->NumModes].Width = w;
        a->Modes[a->NumModes].Height = h;
        a->Modes[a->NumModes].Scaled = scaled;
        a->NumModes++;
    }
}

NTSTATUS Gma9DisplayInit(PGMA9_ADAPTER a)
{
    ULONG lvds, adpa, v, pl;

    PAGED_CODE();

    lvds = Gma9Read(a, GMA9_LVDS);
    adpa = Gma9Read(a, GMA9_ADPA);
    if (lvds & GMA9_LVDS_ENABLE) {
        a->Output = GMA9_OUTPUT_LVDS;
        a->Pipe = (lvds & GMA9_LVDS_PIPE_B) ? 1 : 0;
    } else if (adpa & GMA9_ADPA_ENABLE) {
        a->Output = GMA9_OUTPUT_VGA;
        a->Pipe = (adpa & GMA9_ADPA_PIPE_B) ? 1 : 0;
    } else if (Gma9Read(a, GMA9_PIPECONF(1)) & GMA9_PIPECONF_ENABLE) {
        a->Output = GMA9_OUTPUT_VGA;        /* unknown port; treat as external */
        a->Pipe = 1;
    } else if (Gma9Read(a, GMA9_PIPECONF(0)) & GMA9_PIPECONF_ENABLE) {
        a->Output = GMA9_OUTPUT_VGA;
        a->Pipe = 0;
    } else {
        GMA9_ERR("no pipe enabled by firmware; display programming is not implemented\n");
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    GMA9_INFO("output %s on pipe %c (LVDS %08x ADPA %08x)\n",
              a->Output == GMA9_OUTPUT_LVDS ? "LVDS" : "VGA", 'A' + a->Pipe, lvds, adpa);

    v = Gma9Read(a, GMA9_HTOTAL(a->Pipe));
    a->Native.HActive = Gma9Lo(v);
    a->Native.HTotal = Gma9Hi(v);
    v = Gma9Read(a, GMA9_HBLANK(a->Pipe));
    a->Native.HBlankStart = Gma9Lo(v);
    a->Native.HBlankEnd = Gma9Hi(v);
    v = Gma9Read(a, GMA9_HSYNC(a->Pipe));
    a->Native.HSyncStart = Gma9Lo(v);
    a->Native.HSyncEnd = Gma9Hi(v);
    v = Gma9Read(a, GMA9_VTOTAL(a->Pipe));
    a->Native.VActive = Gma9Lo(v);
    a->Native.VTotal = Gma9Hi(v);
    v = Gma9Read(a, GMA9_VBLANK(a->Pipe));
    a->Native.VBlankStart = Gma9Lo(v);
    a->Native.VBlankEnd = Gma9Hi(v);
    v = Gma9Read(a, GMA9_VSYNC(a->Pipe));
    a->Native.VSyncStart = Gma9Lo(v);
    a->Native.VSyncEnd = Gma9Hi(v);
    GMA9_INFO("timing %ux%u total %ux%u, PIPESRC %08x PFIT %08x\n",
              a->Native.HActive, a->Native.VActive, a->Native.HTotal, a->Native.VTotal,
              Gma9Read(a, GMA9_PIPESRC(a->Pipe)), Gma9Read(a, GMA9_PFIT_CONTROL));
    if (a->Native.HActive < 640 || a->Native.VActive < 480 ||
        a->Native.HActive > GMA9_MAX_SURFACE_DIM || a->Native.VActive > GMA9_MAX_SURFACE_DIM) {
        GMA9_ERR("implausible timing\n");
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Gma9MeasureRefresh(a);

    a->NumModes = 0;
    Gma9AddMode(a, a->Native.HActive, a->Native.VActive, FALSE);
    if (a->ScaledModes && a->Pipe == 1 && a->Output == GMA9_OUTPUT_LVDS) {
        /* Upscaled modes through the panel fitter. Off by default until
         * the PIPESRC/PFIT switch is verified. TODO(hw-verify). */
        if (a->Native.HActive > 1024 && a->Native.VActive > 768) {
            Gma9AddMode(a, 1024, 768, TRUE);
        }
        if (a->Native.HActive > 800 && a->Native.VActive > 600) {
            Gma9AddMode(a, 800, 600, TRUE);
        }
    }

    /* Save what we may touch. */
    a->Saved.PipeSrc = Gma9Read(a, GMA9_PIPESRC(a->Pipe));
    a->Saved.PfitControl = Gma9Read(a, GMA9_PFIT_CONTROL);
    a->Saved.PfitPgmRatios = Gma9Read(a, GMA9_PFIT_PGM_RATIOS);
    a->Saved.VgaCntr = Gma9Read(a, GMA9_VGACNTR);
    WRITE_PORT_UCHAR(GMA9_VGA_SR_INDEX, 1);
    a->Saved.Sr01 = READ_PORT_UCHAR(GMA9_VGA_SR_DATA);
    for (pl = 0; pl < 2; pl++) {
        a->Saved.Plane[pl].Cntr = Gma9Read(a, GMA9_DSPCNTR(pl));
        a->Saved.Plane[pl].Addr = Gma9Read(a, GMA9_DSPADDR(pl));
        a->Saved.Plane[pl].Stride = Gma9Read(a, GMA9_DSPSTRIDE(pl));
        a->Saved.Plane[pl].Pos = Gma9Read(a, GMA9_DSPPOS(pl));
        a->Saved.Plane[pl].Size = Gma9Read(a, GMA9_DSPSIZE(pl));
    }
    a->Plane = Gma9ChoosePlane(a->Pipe, a->Saved.Plane[0].Cntr, a->Saved.Plane[1].Cntr);
    GMA9_INFO("firmware VGA=%08x A=%08x B=%08x select=%u pipe=%u\n",
              a->Saved.VgaCntr, a->Saved.Plane[0].Cntr, a->Saved.Plane[1].Cntr,
              a->Plane, a->Pipe);
    a->Saved.Valid = TRUE;
    a->TakenOver = a->PlaneEnabled = a->PipeReconfigured = FALSE;
    a->FlipPending = a->FlipArmedLate = a->VsyncRequested = FALSE;
    a->CurAddress = a->ScanoutAddress = 0;

    a->GammaSaved = FALSE;
    a->SourceVisible = TRUE;
    a->CurFormatBits = GMA9_DSPCNTR_FMT_BGRX888;
    a->CurWidth = a->Native.HActive;
    a->CurHeight = a->Native.VActive;
    a->CurStride = GMA9_ALIGN(a->CurWidth * 4, GMA9_PITCH_ALIGN);
    a->PipeStatEnable = 0xffffffff;     /* force first write */
    return STATUS_SUCCESS;
}

/* Puts the pipe into the given source mode and replaces the firmware's
 * console. The plane stays off until the first SetVidPnSourceAddress. */
static BOOLEAN Gma9DisplaySetMode(PGMA9_ADAPTER a, const GMA9_MODE *m)
{
    ULONG wantSrc = ((m->Width - 1) << 16) | (m->Height - 1);
    ULONG curSrc = Gma9Read(a, GMA9_PIPESRC(a->Pipe));
    BOOLEAN pfitOn = (a->Pipe == 1) && (Gma9Read(a, GMA9_PFIT_CONTROL) & GMA9_PFIT_ENABLE);

    /* A redundant native commit need not be followed by another
     * SetVidPnSourceAddress. Preserve the already programmed plane. */
    if (a->TakenOver && a->PlaneEnabled && !m->Scaled &&
        curSrc == wantSrc && a->CurWidth == m->Width && a->CurHeight == m->Height) {
        GMA9_INFO("native recommit: keep plane %u addr=%08x\n", a->Plane, a->CurAddress);
        return TRUE;
    }
    /* The BIOS already scans out the boot logo on this pipe. Leave
     * that plane live until SetVidPnSourceAddress supplies the primary.
     * PlaneEnabled remains FALSE until we own the address. */
    if (!a->TakenOver && !m->Scaled && curSrc == wantSrc &&
        (Gma9Read(a, GMA9_VGACNTR) & GMA9_VGA_DISP_DISABLE) &&
        Gma9Read(a, GMA9_DSPCNTR(a->Plane)) ==
            (GMA9_DSPCNTR_ENABLE | a->CurFormatBits | (a->Pipe ? GMA9_DSPCNTR_PIPE_B : 0))) {
        a->TakenOver = TRUE;
        a->PlaneEnabled = FALSE;
        a->CurWidth = m->Width;
        a->CurHeight = m->Height;
        GMA9_INFO("native handoff: retain firmware plane %u until first address\n", a->Plane);
        return TRUE;
    }
    if (curSrc != wantSrc || (m->Scaled && !pfitOn)) {
        ULONG pfit = 0;
        if (m->Scaled) {
            pfit = GMA9_PFIT_ENABLE | GMA9_PFIT_VERT_AUTO_SCALE | GMA9_PFIT_HORIZ_AUTO_SCALE |
                   GMA9_PFIT_VERT_INTERP_BILINEAR | GMA9_PFIT_HORIZ_INTERP_BILINEAR;
        }
        GMA9_INFO("pipe src %08x -> %08x, pfit %08x\n", curSrc, wantSrc, pfit);
        if (!Gma9PipeReconfigure(a, wantSrc, pfit, 0)) return FALSE;
        a->PipeReconfigured = TRUE;
    } else {
        Gma9DisablePlanesOnPipe(a, a->Pipe);
    }
    if (!a->TakenOver) {
        Gma9VgaDisable(a);
        a->TakenOver = TRUE;
    }
    a->PlaneEnabled = FALSE;
    a->CurWidth = m->Width;
    a->CurHeight = m->Height;
    return TRUE;
}

/* Gives the display back to the firmware state (stop, remove, bugcheck).
 * Register writes and busy waits only, so it is safe at HIGH_LEVEL. */
VOID Gma9DisplayRestore(PGMA9_ADAPTER a, BOOLEAN canWait)
{
    ULONG pl;

    if (!a->Saved.Valid || a->Mmio == NULL || !a->TakenOver) {
        return;
    }
    Gma9Write(a, GMA9_DSPCNTR(a->Plane), Gma9Read(a, GMA9_DSPCNTR(a->Plane)) & ~GMA9_DSPCNTR_ENABLE);
    Gma9Write(a, GMA9_DSPADDR(a->Plane), Gma9Read(a, GMA9_DSPADDR(a->Plane)));
    Gma9RestoreGamma(a);
    if (a->PipeReconfigured && canWait) {
        if (Gma9PipeReconfigure(a, a->Saved.PipeSrc, a->Saved.PfitControl, a->Saved.PfitPgmRatios))
            a->PipeReconfigured = FALSE;
    }
    for (pl = 0; pl < 2; pl++) {
        Gma9Write(a, GMA9_DSPCNTR(pl), a->Saved.Plane[pl].Cntr);
        Gma9Write(a, GMA9_DSPSTRIDE(pl), a->Saved.Plane[pl].Stride);
        Gma9Write(a, GMA9_DSPPOS(pl), a->Saved.Plane[pl].Pos);
        Gma9Write(a, GMA9_DSPSIZE(pl), a->Saved.Plane[pl].Size);
        Gma9Write(a, GMA9_DSPADDR(pl), a->Saved.Plane[pl].Addr);
    }
    Gma9Write(a, GMA9_VGACNTR, a->Saved.VgaCntr);
    WRITE_PORT_UCHAR(GMA9_VGA_SR_INDEX, 1);
    WRITE_PORT_UCHAR(GMA9_VGA_SR_DATA, a->Saved.Sr01);
    a->TakenOver = FALSE;
    a->PlaneEnabled = FALSE;
}

/* Back in D0 after sleep or hibernate. The video BIOS may have set the
 * panel up again and turned VGA back on, so reapply the committed mode
 * and the plane. TODO(hw-verify): resume has not been tried on hardware;
 * if the BIOS does not repost, the pipe and DPLL would need programming
 * from saved state, which this driver does not do. */
BOOLEAN Gma9DisplayResume(PGMA9_ADAPTER a)
{
    ULONG i;
    BOOLEAN wasEnabled = a->PlaneEnabled;
    const GMA9_MODE *m = &a->Modes[0];

    if (!a->TakenOver) {
        return TRUE;     /* never left the firmware console */
    }
    for (i = 0; i < a->NumModes; i++) {
        if (a->Modes[i].Width == a->CurWidth && a->Modes[i].Height == a->CurHeight) {
            m = &a->Modes[i];
            break;
        }
    }
    /* Resume only when the firmware has actually restored the pipe.
     * Do not rewrite live timings or invent PLL parameters. */
    if (!Gma9WaitPipeState(a, a->Pipe, TRUE) ||
        (a->Output == GMA9_OUTPUT_LVDS && !(Gma9Read(a, GMA9_LVDS) & GMA9_LVDS_ENABLE))) {
        GMA9_ERR("resume: no active firmware display path\n");
        return FALSE;
    }
    a->TakenOver = FALSE;
    if (!Gma9DisplaySetMode(a, m)) {
        a->TakenOver = TRUE;
        return FALSE;
    }
    Gma9ResumeGamma(a);
    if (wasEnabled) {
        Gma9DisplayProgramPlane(a);
        a->ScanoutAddress = a->CurAddress;
    }
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* GPU reset: keep the panel lit                                         */
/* ------------------------------------------------------------------ */

static VOID Gma9ResetSave(GMA9_RESET_DISPLAY *r, PGMA9_ADAPTER a, ULONG reg)
{
    if (r->Count < GMA9_RESET_DISPLAY_REGS) {
        r->Reg[r->Count] = reg;
        r->Val[r->Count] = Gma9Read(a, reg);
        r->Count++;
    }
}

/* Snapshot of the active path, in restore order. Register reads only. */
VOID Gma9DisplaySaveForReset(PGMA9_ADAPTER a)
{
    GMA9_RESET_DISPLAY *r = &a->ResetDisplay;
    ULONG p = a->Pipe, pl = a->Plane;
    r->Count = 0;
    if (a->Mmio == NULL) return;
    Gma9ResetSave(r, a, GMA9_FP0(p));
    Gma9ResetSave(r, a, GMA9_FP1(p));
    Gma9ResetSave(r, a, GMA9_DPLL(p));
    Gma9ResetSave(r, a, GMA9_HTOTAL(p));
    Gma9ResetSave(r, a, GMA9_HBLANK(p));
    Gma9ResetSave(r, a, GMA9_HSYNC(p));
    Gma9ResetSave(r, a, GMA9_VTOTAL(p));
    Gma9ResetSave(r, a, GMA9_VBLANK(p));
    Gma9ResetSave(r, a, GMA9_VSYNC(p));
    Gma9ResetSave(r, a, GMA9_PIPESRC(p));
    if (p == 1) {
        Gma9ResetSave(r, a, GMA9_PFIT_PGM_RATIOS);
        Gma9ResetSave(r, a, GMA9_PFIT_CONTROL);
    }
    Gma9ResetSave(r, a, GMA9_LVDS);
    Gma9ResetSave(r, a, GMA9_ADPA);
    Gma9ResetSave(r, a, GMA9_PIPECONF(p));
    Gma9ResetSave(r, a, GMA9_DSPARB);
    Gma9ResetSave(r, a, GMA9_FW_BLC);
    Gma9ResetSave(r, a, GMA9_FW_BLC2);
    Gma9ResetSave(r, a, GMA9_DSPCNTR(pl));
    Gma9ResetSave(r, a, GMA9_DSPSTRIDE(pl));
    Gma9ResetSave(r, a, GMA9_DSPPOS(pl));
    Gma9ResetSave(r, a, GMA9_DSPSIZE(pl));
    Gma9ResetSave(r, a, GMA9_DSPADDR(pl));    /* last: the write arms the plane */
    Gma9ResetSave(r, a, GMA9_VGACNTR);
    Gma9ResetSave(r, a, GMA9_PP_ON_DELAYS);
    Gma9ResetSave(r, a, GMA9_PP_OFF_DELAYS);
    Gma9ResetSave(r, a, GMA9_PP_DIVISOR);
    Gma9ResetSave(r, a, GMA9_BLC_PWM_CTL);
    Gma9ResetSave(r, a, GMA9_PP_CONTROL);   /* panel power last */
}

/* Writes back only what the reset changed (nothing, if the display engine
 * survived). DPLL first with the VCO cycled as i915_restore_display() did,
 * then timings, the pipe, and the plane. PASSIVE_LEVEL (short stalls).
 * Returns the number of registers written. TODO(hw-verify) */
ULONG Gma9DisplayRestoreAfterReset(PGMA9_ADAPTER a)
{
    GMA9_RESET_DISPLAY *r = &a->ResetDisplay;
    ULONG i, written = 0;
    if (a->Mmio == NULL) return 0;
    for (i = 0; i < r->Count; ++i) {
        ULONG reg = r->Reg[i], v = r->Val[i];
        if (Gma9Read(a, reg) == v) continue;
        ++written;
        if (reg == GMA9_DPLL(a->Pipe)) {
            if (v & GMA9_DPLL_VCO_ENABLE) {
                Gma9Write(a, reg, v & ~GMA9_DPLL_VCO_ENABLE);
                (VOID)Gma9Read(a, reg);
                KeStallExecutionProcessor(150);
            }
            Gma9Write(a, reg, v);
            (VOID)Gma9Read(a, reg);
            KeStallExecutionProcessor(150);
            Gma9Write(a, reg, v);       /* the second write is required on gen3 */
            (VOID)Gma9Read(a, reg);
            KeStallExecutionProcessor(150);
        } else if (reg == GMA9_PIPECONF(a->Pipe)) {
            Gma9Write(a, reg, v);
            if (v & GMA9_PIPECONF_ENABLE) (VOID)Gma9WaitPipeState(a, a->Pipe, TRUE);
        } else {
            Gma9Write(a, reg, v);
            (VOID)Gma9Read(a, reg);
        }
    }
    return written;
}

/* ------------------------------------------------------------------ */
/* Children                                                             */
/* ------------------------------------------------------------------ */

static NTSTATUS Gma9QueryChildRelationsImpl(CONST PVOID ctx, PDXGK_CHILD_DESCRIPTOR rel, ULONG size)
{
    PGMA9_ADAPTER a = (PGMA9_ADAPTER)ctx;

    PAGED_CODE();
    GMA9_INFO("ddi QueryChildRelations\n");
    /* dxgkrnl passes NumberOfChildren + 1 entries; the last stays zero. */
    if (size < (a->ChildCount + 1) * sizeof(DXGK_CHILD_DESCRIPTOR)) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    RtlZeroMemory(rel, size);
    if (a->ChildCount == 0) {
        GMA9_INFO("child: none reported (size %u, irqs %u)\n", size, a->Interrupts);
        return STATUS_SUCCESS;
    }
    rel[0].ChildDeviceType = TypeVideoOutput;
    rel[0].ChildCapabilities.Type.VideoOutput.InterfaceTechnology =
        a->Output == GMA9_OUTPUT_LVDS ? D3DKMDT_VOT_LVDS : D3DKMDT_VOT_HD15;
    if (a->ChildVot != 0xffffffff) {
        rel[0].ChildCapabilities.Type.VideoOutput.InterfaceTechnology =
            (D3DKMDT_VIDEO_OUTPUT_TECHNOLOGY)a->ChildVot;
    }
    rel[0].ChildCapabilities.Type.VideoOutput.MonitorOrientationAwareness = D3DKMDT_MOA_NONE;
    rel[0].ChildCapabilities.Type.VideoOutput.SupportsSdtvModes = FALSE;
    /* Interruptible, as the Microsoft display-only sample does: dxgkrnl
     * then asks QueryChildStatus, which always reports connected. With
     * AlwaysConnected (1) dxgkrnl stopped the adapter on a 915GM. */
    rel[0].ChildCapabilities.HpdAwareness = HpdAwarenessInterruptible;
    if (a->ChildHpd != 0xffffffff) {
        rel[0].ChildCapabilities.HpdAwareness = (DXGK_CHILD_DEVICE_HPD_AWARENESS)a->ChildHpd;
    }
    /* dxgkrnl matches AcpiUid against the adapter's ACPI _DOD list. */
    rel[0].AcpiUid = a->Output == GMA9_OUTPUT_LVDS ? a->AcpiPanelUid : a->AcpiCrtUid;
    if (a->ChildAcpi != 0xffffffff) {
        rel[0].AcpiUid = a->ChildAcpi;
    }
    rel[0].ChildUid = GMA9_TARGET_ID;
    GMA9_INFO("child: size %u vot %d hpd %u acpi %u uid %u irqs %u\n", size,
              (int)rel[0].ChildCapabilities.Type.VideoOutput.InterfaceTechnology,
              (ULONG)rel[0].ChildCapabilities.HpdAwareness, rel[0].AcpiUid, rel[0].ChildUid,
              a->Interrupts);
    if (a->ChildCount == 2) {
        rel[1].ChildDeviceType = TypeVideoOutput;
        rel[1].ChildCapabilities.Type.VideoOutput.InterfaceTechnology = D3DKMDT_VOT_HD15;
        rel[1].ChildCapabilities.Type.VideoOutput.MonitorOrientationAwareness = D3DKMDT_MOA_NONE;
        rel[1].ChildCapabilities.HpdAwareness = HpdAwarenessPolled;
        rel[1].AcpiUid = a->AcpiCrtUid;
        rel[1].ChildUid = GMA9_CRT_ID;
        GMA9_INFO("VGA: acpi %u uid %u (disconnected test)\n", rel[1].AcpiUid, rel[1].ChildUid);
    }
    return STATUS_SUCCESS;
}

NTSTATUS Gma9QueryChildStatus(CONST PVOID ctx, PDXGK_CHILD_STATUS st, BOOLEAN nonDestructive)
{
    PGMA9_ADAPTER a = (PGMA9_ADAPTER)ctx;
    UNREFERENCED_PARAMETER(nonDestructive);
    PAGED_CODE();
    GMA9_INFO("ddi QueryChildStatus uid=%u type=%u\n", st->ChildUid, (ULONG)st->Type);

    if (st->ChildUid >= a->ChildCount) {
        return STATUS_INVALID_PARAMETER;
    }
    switch (st->Type) {
    case StatusConnection:
        /* Diagnostic only: no external monitor detection or scan-out. */
        st->HotPlug.Connected = (st->ChildUid == GMA9_TARGET_ID) ? TRUE : FALSE;
        return STATUS_SUCCESS;
    case StatusRotation:
        st->Rotation.Angle = 0;
        return STATUS_SUCCESS;
    default:
        return STATUS_NOT_SUPPORTED;
    }
}

/* No EDID: the internal panel has none we can reach without GMBUS, and
 * DDC on the VGA port is not implemented yet (TODO). Monitor modes come
 * from RecommendMonitorModes. */
NTSTATUS Gma9QueryDeviceDescriptor(CONST PVOID ctx, ULONG childUid, PDXGK_DEVICE_DESCRIPTOR desc)
{
    UNREFERENCED_PARAMETER(ctx);
    UNREFERENCED_PARAMETER(childUid);
    UNREFERENCED_PARAMETER(desc);
    PAGED_CODE();
    GMA9_INFO("ddi QueryDeviceDescriptor\n");
    return STATUS_MONITOR_NO_DESCRIPTOR;
}

/* ------------------------------------------------------------------ */
/* Mode helpers                                                         */
/* ------------------------------------------------------------------ */

static const GMA9_MODE *Gma9FindMode(PGMA9_ADAPTER a, ULONG w, ULONG h)
{
    ULONG i;
    for (i = 0; i < a->NumModes; i++) {
        if (a->Modes[i].Width == w && a->Modes[i].Height == h) {
            return &a->Modes[i];
        }
    }
    return NULL;
}

static BOOLEAN Gma9SourceModeOk(PGMA9_ADAPTER a, const D3DKMDT_VIDPN_SOURCE_MODE *m)
{
    if (m->Type != D3DKMDT_RMT_GRAPHICS) {
        return FALSE;
    }
    if (m->Format.Graphics.PixelFormat != D3DDDIFMT_A8R8G8B8 &&
        m->Format.Graphics.PixelFormat != D3DDDIFMT_X8R8G8B8) {
        return FALSE;
    }
    return Gma9FindMode(a, m->Format.Graphics.PrimSurfSize.cx,
                        m->Format.Graphics.PrimSurfSize.cy) != NULL;
}

static VOID Gma9FillSignalInfo(PGMA9_ADAPTER a, D3DKMDT_VIDEO_SIGNAL_INFO *s)
{
    const GMA9_TIMING *t = &a->Native;
    s->VideoStandard = D3DKMDT_VSS_OTHER;
    s->TotalSize.cx = t->HTotal;
    s->TotalSize.cy = t->VTotal;
    s->ActiveSize.cx = t->HActive;
    s->ActiveSize.cy = t->VActive;
    s->VSyncFreq.Numerator = t->RefreshNum;
    s->VSyncFreq.Denominator = t->RefreshDen;
    s->HSyncFreq.Numerator = t->RefreshNum * t->VTotal;
    s->HSyncFreq.Denominator = t->RefreshDen;
    s->PixelRate = (SIZE_T)(((ULONGLONG)t->RefreshNum * t->HTotal * t->VTotal) / t->RefreshDen);
    /* Stable nominal XGA timing for both monitor and target. Do not
     * change the firmware clock. Leave other timings alone. */
    if (t->HActive == 1024 && t->VActive == 768 &&
        t->HTotal == 1344 && t->VTotal == 806 && t->RefreshDen == 1000 &&
        t->RefreshNum >= 59500 && t->RefreshNum <= 60500) {
        s->PixelRate = 65000000;
        s->HSyncFreq.Numerator = s->VSyncFreq.Numerator = 65000000;
        s->HSyncFreq.Denominator = t->HTotal;
        s->VSyncFreq.Denominator = t->HTotal * t->VTotal;
    }
    s->ScanLineOrdering = D3DDDI_VSSLO_PROGRESSIVE;
}

/* The refresh rate dxgkrnl knows for the active target mode, exactly as
 * Gma9FillSignalInfo reports it. A flip is refused when a primary's
 * DescribeAllocation rate differs from it. */
VOID Gma9ModeRefresh(PGMA9_ADAPTER a, ULONG *num, ULONG *den)
{
    D3DKMDT_VIDEO_SIGNAL_INFO si;
    RtlZeroMemory(&si, sizeof(si));
    Gma9FillSignalInfo(a, &si);
    *num = si.VSyncFreq.Numerator;
    *den = si.VSyncFreq.Denominator;
}


static BOOLEAN Gma9TargetModeOk(PGMA9_ADAPTER a, const D3DKMDT_VIDPN_TARGET_MODE *m)
{
    return m->VideoSignalInfo.ActiveSize.cx == a->Native.HActive &&
           m->VideoSignalInfo.ActiveSize.cy == a->Native.VActive;
}

static VOID Gma9FillSourceMode(PGMA9_ADAPTER a, const GMA9_MODE *mode, D3DKMDT_VIDPN_SOURCE_MODE *m)
{
    UNREFERENCED_PARAMETER(a);
    m->Type = D3DKMDT_RMT_GRAPHICS;
    m->Format.Graphics.PrimSurfSize.cx = mode->Width;
    m->Format.Graphics.PrimSurfSize.cy = mode->Height;
    m->Format.Graphics.VisibleRegionSize = m->Format.Graphics.PrimSurfSize;
    m->Format.Graphics.Stride = GMA9_ALIGN(mode->Width * 4, GMA9_PITCH_ALIGN);
    m->Format.Graphics.PixelFormat = GMA9_PRIMARY_FORMAT;
    m->Format.Graphics.ColorBasis = D3DKMDT_CB_SCRGB;
    m->Format.Graphics.PixelValueAccessMode = D3DKMDT_PVAM_DIRECT;
}

/* ------------------------------------------------------------------ */
/* VidPN                                                                */
/* ------------------------------------------------------------------ */

/* Checks one path's pinned modes and transforms. */
static BOOLEAN Gma9CheckPath(PGMA9_ADAPTER a, D3DKMDT_HVIDPN hVidPn, const DXGK_VIDPN_INTERFACE *vif,
                             const D3DKMDT_VIDPN_PRESENT_PATH *path)
{
    D3DKMDT_HVIDPNSOURCEMODESET hSms;
    D3DKMDT_HVIDPNTARGETMODESET hTms;
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *sif;
    const DXGK_VIDPNTARGETMODESET_INTERFACE *tif;
    const D3DKMDT_VIDPN_SOURCE_MODE *sm = NULL;
    const D3DKMDT_VIDPN_TARGET_MODE *tm = NULL;
    BOOLEAN ok = TRUE;
    const GMA9_MODE *mode = NULL;

    if (path->VidPnSourceId != GMA9_SOURCE_ID || path->VidPnTargetId != GMA9_TARGET_ID) {
        return FALSE;
    }
    switch (path->ContentTransformation.Rotation) {
    case D3DKMDT_VPPR_IDENTITY:
    case D3DKMDT_VPPR_UNPINNED:
    case D3DKMDT_VPPR_UNINITIALIZED:
        break;
    default:
        return FALSE;
    }

    if (NT_SUCCESS(vif->pfnAcquireSourceModeSet(hVidPn, GMA9_SOURCE_ID, &hSms, &sif))) {
        if (NT_SUCCESS(sif->pfnAcquirePinnedModeInfo(hSms, &sm)) && sm != NULL) {
            GMA9_INFO("pin source type=%u %ux%u fmt=%u\n", (ULONG)sm->Type,
                      sm->Format.Graphics.PrimSurfSize.cx, sm->Format.Graphics.PrimSurfSize.cy,
                      (ULONG)sm->Format.Graphics.PixelFormat);
            if (!Gma9SourceModeOk(a, sm)) {
                ok = FALSE;
            } else {
                mode = Gma9FindMode(a, sm->Format.Graphics.PrimSurfSize.cx,
                                    sm->Format.Graphics.PrimSurfSize.cy);
            }
            sif->pfnReleaseModeInfo(hSms, sm);
        }
        vif->pfnReleaseSourceModeSet(hVidPn, hSms);
    }
    if (NT_SUCCESS(vif->pfnAcquireTargetModeSet(hVidPn, GMA9_TARGET_ID, &hTms, &tif))) {
        if (NT_SUCCESS(tif->pfnAcquirePinnedModeInfo(hTms, &tm)) && tm != NULL) {
            GMA9_INFO("pin target %ux%u\n", tm->VideoSignalInfo.ActiveSize.cx,
                      tm->VideoSignalInfo.ActiveSize.cy);
            if (!Gma9TargetModeOk(a, tm)) {
                ok = FALSE;
            }
            tif->pfnReleaseModeInfo(hTms, tm);
        }
        vif->pfnReleaseTargetModeSet(hVidPn, hTms);
    }

    /* A scaled source needs the fitter; a native one needs no scaling. */
    if (ok && mode != NULL) {
        D3DKMDT_VIDPN_PRESENT_PATH_SCALING sc = path->ContentTransformation.Scaling;
        if (mode->Scaled && sc == D3DKMDT_VPPS_IDENTITY) {
            ok = FALSE;
        }
        if (sc == D3DKMDT_VPPS_CUSTOM ||
            (a->NumModes > 1 && (sc == D3DKMDT_VPPS_CENTERED ||
                                 sc == D3DKMDT_VPPS_ASPECTRATIOCENTEREDMAX))) {
            ok = FALSE;
        }
    }
    return ok;
}

static NTSTATUS APIENTRY Gma9IsSupportedVidPnImpl(CONST HANDLE hAdapter, DXGKARG_ISSUPPORTEDVIDPN *arg)
{
    PGMA9_ADAPTER a = (PGMA9_ADAPTER)hAdapter;
    const DXGK_VIDPN_INTERFACE *vif;
    const DXGK_VIDPNTOPOLOGY_INTERFACE *tif;
    D3DKMDT_HVIDPNTOPOLOGY hTop;
    const D3DKMDT_VIDPN_PRESENT_PATH *path;
    SIZE_T n = 0;
    NTSTATUS status;

    PAGED_CODE();

    if (!arg->hDesiredVidPn) {
        arg->IsVidPnSupported = TRUE;
        return STATUS_SUCCESS;
    }
    arg->IsVidPnSupported = FALSE;

    status = a->Dxgk.DxgkCbQueryVidPnInterface(arg->hDesiredVidPn, DXGK_VIDPN_INTERFACE_VERSION_V1, &vif);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    status = vif->pfnGetTopology(arg->hDesiredVidPn, &hTop, &tif);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    status = tif->pfnGetNumPaths(hTop, &n);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    if (n == 0) {
        arg->IsVidPnSupported = TRUE;       /* empty VidPN: everything off */
        return STATUS_SUCCESS;
    }
    if (n > 1) {
        return STATUS_SUCCESS;
    }
    status = tif->pfnAcquireFirstPathInfo(hTop, &path);
    if (status != STATUS_SUCCESS) {
        return NT_SUCCESS(status) ? STATUS_SUCCESS : status;
    }
    arg->IsVidPnSupported = Gma9CheckPath(a, arg->hDesiredVidPn, vif, path);
    GMA9_INFO("path %u->%u scale=%u rot=%u ok=%u\n", path->VidPnSourceId, path->VidPnTargetId,
              (ULONG)path->ContentTransformation.Scaling, (ULONG)path->ContentTransformation.Rotation,
              (ULONG)arg->IsVidPnSupported);
    tif->pfnReleasePathInfo(hTop, path);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY Gma9IsSupportedVidPn(CONST HANDLE hAdapter, DXGKARG_ISSUPPORTEDVIDPN *arg)
{
    NTSTATUS st;
    PAGED_CODE();
    st = Gma9IsSupportedVidPnImpl(hAdapter, arg);
    GMA9_INFO("support null=%u ok=%u ret=%08x\n", (ULONG)(!arg->hDesiredVidPn), NT_SUCCESS(st) ? (ULONG)arg->IsVidPnSupported : 0u, st);
    return st;
}

static NTSTATUS APIENTRY Gma9RecommendFunctionalVidPnImpl(CONST HANDLE hAdapter,
                                               CONST DXGKARG_RECOMMENDFUNCTIONALVIDPN *const arg)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(arg);
    PAGED_CODE();
    GMA9_INFO("ddi RecommendFunctionalVidPn\n");
    /* Let the OS build it from the monitor's preferred mode. */
    return STATUS_GRAPHICS_NO_RECOMMENDED_FUNCTIONAL_VIDPN;
}

NTSTATUS APIENTRY Gma9RecommendVidPnTopology(CONST HANDLE hAdapter,
                                             CONST DXGKARG_RECOMMENDVIDPNTOPOLOGY *const arg)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(arg);
    PAGED_CODE();
    GMA9_INFO("ddi RecommendVidPnTopology\n");
    return STATUS_GRAPHICS_NO_RECOMMENDED_VIDPN_TOPOLOGY;
}

static NTSTATUS Gma9FillSourceModeSet(PGMA9_ADAPTER a, D3DKMDT_HVIDPN hVidPn,
                                      const DXGK_VIDPN_INTERFACE *vif)
{
    D3DKMDT_HVIDPNSOURCEMODESET hSms;
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *sif;
    D3DKMDT_VIDPN_SOURCE_MODE *m;
    ULONG i;
    NTSTATUS status;

    status = vif->pfnCreateNewSourceModeSet(hVidPn, GMA9_SOURCE_ID, &hSms, &sif);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    /* Both formats use the same four-byte, alpha-ignored plane. */
    for (i = 0; i < 2 * a->NumModes; i++) {
        status = sif->pfnCreateNewModeInfo(hSms, &m);
        if (!NT_SUCCESS(status)) {
            break;
        }
        Gma9FillSourceMode(a, &a->Modes[i / 2], m);
        if (i & 1) {
            m->Format.Graphics.PixelFormat = D3DDDIFMT_X8R8G8B8;
        }
        status = sif->pfnAddMode(hSms, m);
        if (!NT_SUCCESS(status)) {
            GMA9_INFO("source add fmt=%u ret=%08x\n", (ULONG)m->Format.Graphics.PixelFormat, status);
            sif->pfnReleaseModeInfo(hSms, m);
            /* Keep the original A8 mode on an unsupported optional format. */
            if (status != STATUS_GRAPHICS_MODE_ALREADY_IN_MODESET &&
                !((i & 1) && (status == STATUS_NOT_SUPPORTED || status == STATUS_INVALID_PARAMETER))) {
                break;
            }
            status = STATUS_SUCCESS;
        }
    }
    if (NT_SUCCESS(status)) {
        status = vif->pfnAssignSourceModeSet(hVidPn, GMA9_SOURCE_ID, hSms);
    }
    if (!NT_SUCCESS(status)) {
        vif->pfnReleaseSourceModeSet(hVidPn, hSms);
    }
    return status;
}

static NTSTATUS Gma9FillTargetModeSet(PGMA9_ADAPTER a, D3DKMDT_HVIDPN hVidPn,
                                      const DXGK_VIDPN_INTERFACE *vif)
{
    D3DKMDT_HVIDPNTARGETMODESET hTms;
    const DXGK_VIDPNTARGETMODESET_INTERFACE *tif;
    D3DKMDT_VIDPN_TARGET_MODE *m;
    NTSTATUS status;

    status = vif->pfnCreateNewTargetModeSet(hVidPn, GMA9_TARGET_ID, &hTms, &tif);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    status = tif->pfnCreateNewModeInfo(hTms, &m);
    if (NT_SUCCESS(status)) {
        Gma9FillSignalInfo(a, &m->VideoSignalInfo);
        m->Preference = D3DKMDT_MP_PREFERRED;
        status = tif->pfnAddMode(hTms, m);
        if (!NT_SUCCESS(status)) {
            tif->pfnReleaseModeInfo(hTms, m);
        }
    }
    if (NT_SUCCESS(status)) {
        status = vif->pfnAssignTargetModeSet(hVidPn, GMA9_TARGET_ID, hTms);
    }
    if (!NT_SUCCESS(status)) {
        vif->pfnReleaseTargetModeSet(hVidPn, hTms);
    }
    return status;
}

/* TRUE if the mode set for the source/target already has a pinned mode. */
static BOOLEAN Gma9SourcePinned(D3DKMDT_HVIDPN hVidPn, const DXGK_VIDPN_INTERFACE *vif)
{
    D3DKMDT_HVIDPNSOURCEMODESET h;
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *sif;
    const D3DKMDT_VIDPN_SOURCE_MODE *m = NULL;
    BOOLEAN pinned = FALSE;

    if (NT_SUCCESS(vif->pfnAcquireSourceModeSet(hVidPn, GMA9_SOURCE_ID, &h, &sif))) {
        if (sif->pfnAcquirePinnedModeInfo(h, &m) == STATUS_SUCCESS && m != NULL) {
            pinned = TRUE;
            sif->pfnReleaseModeInfo(h, m);
        }
        vif->pfnReleaseSourceModeSet(hVidPn, h);
    }
    return pinned;
}

static BOOLEAN Gma9TargetPinned(D3DKMDT_HVIDPN hVidPn, const DXGK_VIDPN_INTERFACE *vif)
{
    D3DKMDT_HVIDPNTARGETMODESET h;
    const DXGK_VIDPNTARGETMODESET_INTERFACE *tif;
    const D3DKMDT_VIDPN_TARGET_MODE *m = NULL;
    BOOLEAN pinned = FALSE;

    if (NT_SUCCESS(vif->pfnAcquireTargetModeSet(hVidPn, GMA9_TARGET_ID, &h, &tif))) {
        if (tif->pfnAcquirePinnedModeInfo(h, &m) == STATUS_SUCCESS && m != NULL) {
            pinned = TRUE;
            tif->pfnReleaseModeInfo(h, m);
        }
        vif->pfnReleaseTargetModeSet(hVidPn, h);
    }
    return pinned;
}

static NTSTATUS APIENTRY Gma9EnumVidPnCofuncModalityImpl(CONST HANDLE hAdapter,
                                              CONST DXGKARG_ENUMVIDPNCOFUNCMODALITY *const arg)
{
    PGMA9_ADAPTER a = (PGMA9_ADAPTER)hAdapter;
    const DXGK_VIDPN_INTERFACE *vif;
    const DXGK_VIDPNTOPOLOGY_INTERFACE *tif;
    D3DKMDT_HVIDPNTOPOLOGY hTop;
    const D3DKMDT_VIDPN_PRESENT_PATH *path;
    D3DKMDT_VIDPN_PRESENT_PATH upd;
    D3DKMDT_HVIDPN hVidPn = arg->hConstrainingVidPn;
    BOOLEAN pivotSource, pivotTarget;
    NTSTATUS status;

    PAGED_CODE();


    status = a->Dxgk.DxgkCbQueryVidPnInterface(hVidPn, DXGK_VIDPN_INTERFACE_VERSION_V1, &vif);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    status = vif->pfnGetTopology(hVidPn, &hTop, &tif);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    status = tif->pfnAcquireFirstPathInfo(hTop, &path);
    if (status == STATUS_GRAPHICS_DATASET_IS_EMPTY) {
        return STATUS_SUCCESS;
    }
    if (status != STATUS_SUCCESS) {
        return NT_SUCCESS(status) ? STATUS_SUCCESS : status;
    }

    pivotSource = arg->EnumPivotType == D3DKMDT_EPT_VIDPNSOURCE &&
                  arg->EnumPivot.VidPnSourceId == path->VidPnSourceId;
    pivotTarget = arg->EnumPivotType == D3DKMDT_EPT_VIDPNTARGET &&
                  arg->EnumPivot.VidPnTargetId == path->VidPnTargetId;

    if (path->VidPnSourceId != GMA9_SOURCE_ID || path->VidPnTargetId != GMA9_TARGET_ID) {
        tif->pfnReleasePathInfo(hTop, path);
        return STATUS_GRAPHICS_INVALID_VIDPN_TOPOLOGY;
    }

    /* All our source modes are cofunctional with the one target mode,
     * so the sets do not depend on each other's pins. */
    if (!pivotSource && !Gma9SourcePinned(hVidPn, vif)) {
        status = Gma9FillSourceModeSet(a, hVidPn, vif);
    }
    if (NT_SUCCESS(status) && !pivotTarget && !Gma9TargetPinned(hVidPn, vif)) {
        status = Gma9FillTargetModeSet(a, hVidPn, vif);
    }

    if (NT_SUCCESS(status)) {
        BOOLEAN changed = FALSE;
        upd = *path;
        if (arg->EnumPivotType != D3DKMDT_EPT_SCALING &&
            path->ContentTransformation.Scaling == D3DKMDT_VPPS_UNPINNED) {
            RtlZeroMemory(&upd.ContentTransformation.ScalingSupport,
                          sizeof(upd.ContentTransformation.ScalingSupport));
            upd.ContentTransformation.ScalingSupport.Identity = 1;
            upd.ContentTransformation.ScalingSupport.Stretched = 1;
            if (a->NumModes == 1) {
                /* All three transformations are 1:1 at native size. */
                upd.ContentTransformation.ScalingSupport.Centered = 1;
                upd.ContentTransformation.ScalingSupport.AspectRatioCenteredMax = 1;
            }
            changed = TRUE;
        }
        if (arg->EnumPivotType != D3DKMDT_EPT_ROTATION &&
            path->ContentTransformation.Rotation == D3DKMDT_VPPR_UNPINNED) {
            RtlZeroMemory(&upd.ContentTransformation.RotationSupport,
                          sizeof(upd.ContentTransformation.RotationSupport));
            upd.ContentTransformation.RotationSupport.Identity = 1;
            changed = TRUE;
        }
        if (changed) {
            status = tif->pfnUpdatePathSupportInfo(hTop, &upd);
        }
    }
    tif->pfnReleasePathInfo(hTop, path);
    return status;
}

NTSTATUS APIENTRY Gma9EnumVidPnCofuncModality(CONST HANDLE hAdapter,
                                              CONST DXGKARG_ENUMVIDPNCOFUNCMODALITY *const arg)
{
    NTSTATUS st;
    PAGED_CODE();
    st = Gma9EnumVidPnCofuncModalityImpl(hAdapter, arg);
    GMA9_INFO("enum pivot=%u ret=%08x\n", (ULONG)arg->EnumPivotType, st);
    return st;
}

typedef struct _GMA9_VISIBILITY {
    PGMA9_ADAPTER Adapter;
    BOOLEAN Visible;
    BOOLEAN Detach;
} GMA9_VISIBILITY;

/* Serialize the control/address pair with the DIRQL flip path. */
static BOOLEAN Gma9SyncVisibility(PVOID context)
{
    GMA9_VISIBILITY *v = (GMA9_VISIBILITY *)context;
    PGMA9_ADAPTER a = v->Adapter;
    ULONG ctl, addr;
    if (!v->Detach) a->SourceVisible = v->Visible;
    if (a->PlaneEnabled) {
        if (v->Visible) {
            Gma9DisplayProgramPlane(a);
        } else {
            Gma9CursorUpdate(a, TRUE);
            ctl = Gma9Read(a, GMA9_DSPCNTR(a->Plane));
            Gma9Write(a, GMA9_DSPCNTR(a->Plane), ctl & ~GMA9_DSPCNTR_ENABLE);
            Gma9Write(a, GMA9_DSPADDR(a->Plane), a->CurAddress);
            a->TraceControl = Gma9Read(a, GMA9_DSPCNTR(a->Plane));
        }
    } else if (a->TakenOver && !v->Visible) {
        /* Firmware handoff may precede the first owned address. */
        ctl = Gma9Read(a, GMA9_DSPCNTR(a->Plane));
        if ((ctl & GMA9_DSPCNTR_ENABLE) &&
            (!!(ctl & GMA9_DSPCNTR_PIPE_B) == !!a->Pipe)) {
            addr = Gma9Read(a, GMA9_DSPADDR(a->Plane));
            Gma9Write(a, GMA9_DSPCNTR(a->Plane), ctl & ~GMA9_DSPCNTR_ENABLE);
            Gma9Write(a, GMA9_DSPADDR(a->Plane), addr);
        }
    }
    if (v->Detach) {
        a->PlaneEnabled = FALSE;
        a->FlipPending = a->FlipArmedLate = FALSE;
        a->ScanoutAddress = 0;
        Gma9HwUpdatePipeStat(a);
    }
    return TRUE;
}

static NTSTATUS Gma9ApplyVisibility(PGMA9_ADAPTER a, BOOLEAN visible, BOOLEAN detach)
{
    GMA9_VISIBILITY v;
    NTSTATUS status;
    BOOLEAN ret = FALSE;
    v.Adapter = a;
    v.Visible = visible;
    v.Detach = detach;
    status = a->Dxgk.DxgkCbSynchronizeExecution(a->Dxgk.DeviceHandle,
                                                Gma9SyncVisibility, &v, 0, &ret);
    if (!NT_SUCCESS(status)) return status;
    return ret ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
}

static NTSTATUS APIENTRY Gma9CommitVidPnImpl(CONST HANDLE hAdapter, CONST DXGKARG_COMMITVIDPN *const arg)
{
    PGMA9_ADAPTER a = (PGMA9_ADAPTER)hAdapter;
    const DXGK_VIDPN_INTERFACE *vif;
    D3DKMDT_HVIDPNSOURCEMODESET hSms;
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *sif;
    const D3DKMDT_VIDPN_SOURCE_MODE *sm = NULL;
    const GMA9_MODE *mode = NULL;
    D3DDDIFORMAT fmt = GMA9_PRIMARY_FORMAT;
    BOOLEAN hasPinnedSource = FALSE;
    NTSTATUS status;

    PAGED_CODE();
    GMA9_INFO("ddi CommitVidPn\n");

    if (arg->AffectedVidPnSourceId != GMA9_SOURCE_ID &&
        arg->AffectedVidPnSourceId != D3DDDI_ID_ALL) {
        return STATUS_SUCCESS;
    }
    status = a->Dxgk.DxgkCbQueryVidPnInterface(arg->hFunctionalVidPn, DXGK_VIDPN_INTERFACE_VERSION_V1, &vif);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    status = vif->pfnAcquireSourceModeSet(arg->hFunctionalVidPn, GMA9_SOURCE_ID, &hSms, &sif);
    if (NT_SUCCESS(status)) {
        status = sif->pfnAcquirePinnedModeInfo(hSms, &sm);
        if (status == STATUS_SUCCESS && sm != NULL) {
            hasPinnedSource = TRUE;
            if (Gma9SourceModeOk(a, sm)) {
                mode = Gma9FindMode(a, sm->Format.Graphics.PrimSurfSize.cx,
                                    sm->Format.Graphics.PrimSurfSize.cy);
                fmt = sm->Format.Graphics.PixelFormat;
            }
            sif->pfnReleaseModeInfo(hSms, sm);
        }
        vif->pfnReleaseSourceModeSet(arg->hFunctionalVidPn, hSms);
    }

    if (!NT_SUCCESS(status)) {
        return status;
    }
    if (!hasPinnedSource) {
        /* Source not in the VidPN: turn the plane off. */
        GMA9_INFO("commit: source off\n");
        return Gma9ApplyVisibility(a, FALSE, TRUE);
    }
    if (mode == NULL) {
        return STATUS_GRAPHICS_INVALID_VIDPN;
    }
    GMA9_INFO("commit: %ux%u fmt %u%s\n", mode->Width, mode->Height, fmt,
              mode->Scaled ? " (scaled)" : "");
    if (!Gma9DisplaySetMode(a, mode)) return STATUS_DEVICE_HARDWARE_ERROR;
    if (!a->PlaneEnabled) {
        a->CurStride = GMA9_ALIGN(mode->Width * 4, GMA9_PITCH_ALIGN);
    }
    return Gma9CommitGamma(a, arg->hFunctionalVidPn, vif);
}

NTSTATUS APIENTRY Gma9UpdateActiveVidPnPresentPath(CONST HANDLE hAdapter,
                                                   CONST DXGKARG_UPDATEACTIVEVIDPNPRESENTPATH *const arg)
{
    PGMA9_ADAPTER a = (PGMA9_ADAPTER)hAdapter;
    PAGED_CODE();
    GMA9_INFO("ddi UpdateActiveVidPnPresentPath\n");
    if (arg->VidPnPresentPathInfo.ContentTransformation.Rotation != D3DKMDT_VPPR_IDENTITY &&
        arg->VidPnPresentPathInfo.ContentTransformation.Rotation != D3DKMDT_VPPR_UNINITIALIZED) {
        return STATUS_GRAPHICS_INVALID_VIDPN_PRESENT_PATH;
    }
    if (arg->VidPnPresentPathInfo.VidPnSourceId != GMA9_SOURCE_ID ||
        arg->VidPnPresentPathInfo.VidPnTargetId != GMA9_TARGET_ID)
        return STATUS_SUCCESS;
    return Gma9ApplyGamma(a, &arg->VidPnPresentPathInfo.GammaRamp);
}

NTSTATUS APIENTRY Gma9RecommendMonitorModes(CONST HANDLE hAdapter,
                                            CONST DXGKARG_RECOMMENDMONITORMODES *const arg)
{
    PGMA9_ADAPTER a = (PGMA9_ADAPTER)hAdapter;
    const DXGK_MONITORSOURCEMODESET_INTERFACE *mif = arg->pMonitorSourceModeSetInterface;
    D3DKMDT_MONITOR_SOURCE_MODE *m;
    NTSTATUS status;

    PAGED_CODE();
    GMA9_INFO("ddi RecommendMonitorModes\n");

    status = mif->pfnCreateNewModeInfo(arg->hMonitorSourceModeSet, &m);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    Gma9FillSignalInfo(a, &m->VideoSignalInfo);
    m->ColorBasis = D3DKMDT_CB_SRGB;
    m->ColorCoeffDynamicRanges.FirstChannel = 8;
    m->ColorCoeffDynamicRanges.SecondChannel = 8;
    m->ColorCoeffDynamicRanges.ThirdChannel = 8;
    m->ColorCoeffDynamicRanges.FourthChannel = 0;
    m->Origin = D3DKMDT_MCO_DRIVER;
    m->Preference = D3DKMDT_MP_PREFERRED;
    GMA9_INFO("monitor pixel=%u\n", (ULONG)m->VideoSignalInfo.PixelRate);
    status = mif->pfnAddMode(arg->hMonitorSourceModeSet, m);
    GMA9_INFO("monitor add=%08x\n", status);
    if (!NT_SUCCESS(status)) {
        mif->pfnReleaseModeInfo(arg->hMonitorSourceModeSet, m);
        if (status == STATUS_GRAPHICS_MODE_ALREADY_IN_MODESET) {
            status = STATUS_SUCCESS;
        }
    }
    return status;
}

NTSTATUS APIENTRY Gma9QueryVidPnHWCapability(CONST HANDLE hAdapter,
                                             DXGKARG_QUERYVIDPNHWCAPABILITY *arg)
{
    UNREFERENCED_PARAMETER(hAdapter);
    PAGED_CODE();
    GMA9_INFO("ddi QueryVidPnHWCapability\n");
    RtlZeroMemory(&arg->VidPnHWCaps, sizeof(arg->VidPnHWCaps));
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Scan-out address, visibility, scan line                               */
/* ------------------------------------------------------------------ */

typedef struct _GMA9_SYNC_FLIP {
    PGMA9_ADAPTER Adapter;
    ULONG Address;
    ULONG Stride;
    BOOLEAN Full;
} GMA9_SYNC_FLIP;

static BOOLEAN Gma9SyncFlip(PVOID ctx)
{
    GMA9_SYNC_FLIP *f = (GMA9_SYNC_FLIP *)ctx;
    PGMA9_ADAPTER a = f->Adapter;
    ULONG line;

    /* A latched status bit from the previous, masked frame must not
     * count as completion of an address we have not even written yet.
     * Only acknowledge that bit, never an active vblank request. */
    if (!a->PipeStatEnable &&
        (Gma9Read(a, GMA9_PIPESTAT(a->Pipe)) & GMA9_PIPESTAT_VBLANK_STATUS)) {
        Gma9Write(a, GMA9_PIPESTAT(a->Pipe), GMA9_PIPESTAT_VBLANK_STATUS);
        (VOID)Gma9Read(a, GMA9_PIPESTAT(a->Pipe));
    }
    InterlockedIncrement(&a->TraceFlip);
    a->TraceSegment = GMA9_SEGMENT_LOCAL;
    a->CurAddress = f->Address;
    if (f->Full || !a->PlaneEnabled || f->Stride != a->CurStride) {
        a->CurStride = f->Stride;
        Gma9DisplayProgramPlane(a);
    } else {
        Gma9Write(a, GMA9_DSPADDR(a->Plane), f->Address);
        a->TraceAddressReg = Gma9Read(a, GMA9_DSPADDR(a->Plane));
    }

    /* Gen3 latches DSPADDR at the start of vblank. If we are already
     * inside vblank (or its interrupt is pending), the new address shows
     * one frame later, so the next vblank interrupt must not complete
     * the flip. */
    line = Gma9Read(a, GMA9_PIPEDSL(a->Pipe)) & GMA9_DSL_LINEMASK;
    a->FlipArmedLate = (line >= a->Native.VActive) ||
                       ((Gma9Read(a, GMA9_PIPESTAT(a->Pipe)) & GMA9_PIPESTAT_VBLANK_STATUS) != 0 &&
                        a->PipeStatEnable != 0);
    a->FlipPending = TRUE;
    Gma9HwUpdatePipeStat(a);
    return TRUE;
}

NTSTATUS APIENTRY Gma9SetVidPnSourceAddress(CONST HANDLE hAdapter,
                                            CONST DXGKARG_SETVIDPNSOURCEADDRESS *arg)
{
    PGMA9_ADAPTER a = (PGMA9_ADAPTER)hAdapter;
    GMA9_SYNC_FLIP f;
    PGMA9_ALLOCATION alloc = (PGMA9_ALLOCATION)arg->hAllocation;
    BOOLEAN ret = FALSE;
    NTSTATUS status;

    if (arg->VidPnSourceId != GMA9_SOURCE_ID) {
        return STATUS_INVALID_PARAMETER;
    }
    InterlockedIncrement(&a->TraceAddress);
    if (arg->PrimarySegment == 0) {
        return STATUS_SUCCESS;          /* nothing to scan out yet */
    }

    f.Adapter = a;
    f.Address = arg->PrimaryAddress.LowPart;
    f.Stride = a->CurStride;
    if (alloc != NULL && alloc->Magic == GMA9_ALLOCATION_MAGIC && alloc->Pitch != 0) {
        f.Stride = alloc->Pitch;
    }
    f.Full = (arg->Flags.ModeChange || arg->ContextCount == 0) ? TRUE : FALSE;
    /* BaseAddress is already included. Use subtraction to bound the
     * full visible surface without overflowing a 32-bit address. */
    if (arg->PrimarySegment != GMA9_SEGMENT_LOCAL || arg->PrimaryAddress.HighPart ||
        f.Address < a->LocalBase || f.Address - a->LocalBase >= a->LocalSize ||
        (f.Address & (GMA9_PITCH_ALIGN - 1)) || !f.Stride ||
        (f.Stride & (GMA9_PITCH_ALIGN - 1)) || f.Stride > GMA9_MAX_PRIMARY_PITCH ||
        !a->CurWidth || !a->CurHeight || a->CurWidth > f.Stride / 4 ||
        a->CurHeight > (a->LocalSize - (f.Address - a->LocalBase)) / f.Stride) {
        a->TraceAddrReject = f.Address;
        a->TraceAddrRejectSeg = arg->PrimarySegment;
        InterlockedIncrement(&a->TraceAddrRejects);
        return STATUS_INVALID_PARAMETER;
    }

    /* Flips arrive synchronised with the ISR at DIRQL; a mode change
     * may come at PASSIVE_LEVEL, where we synchronise ourselves. */
    if (KeGetCurrentIrql() <= DISPATCH_LEVEL) {
        status = a->Dxgk.DxgkCbSynchronizeExecution(a->Dxgk.DeviceHandle, Gma9SyncFlip, &f, 0, &ret);
        if (NT_SUCCESS(status) && !ret) status = STATUS_UNSUCCESSFUL;
        a->TraceSync = (ULONG)status;
        return status;
    }
    Gma9SyncFlip(&f);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY Gma9SetVidPnSourceVisibility(CONST HANDLE hAdapter,
                                               CONST DXGKARG_SETVIDPNSOURCEVISIBILITY *arg)
{
    PGMA9_ADAPTER a = (PGMA9_ADAPTER)hAdapter;

    PAGED_CODE();
    GMA9_INFO("ddi SetVidPnSourceVisibility %u\n", (ULONG)arg->Visible);
    if (arg->VidPnSourceId != GMA9_SOURCE_ID) {
        return STATUS_INVALID_PARAMETER;
    }
    return Gma9ApplyVisibility(a, arg->Visible, FALSE);
}

NTSTATUS APIENTRY Gma9GetScanLine(CONST HANDLE hAdapter, DXGKARG_GETSCANLINE *arg)
{
    PGMA9_ADAPTER a = (PGMA9_ADAPTER)hAdapter;
    ULONG line;

    if (arg->VidPnTargetId != GMA9_TARGET_ID) {
        return STATUS_INVALID_PARAMETER;
    }
    line = Gma9Read(a, GMA9_PIPEDSL(a->Pipe)) & GMA9_DSL_LINEMASK;
    arg->InVerticalBlank = line >= a->Native.VActive;
    arg->ScanLine = arg->InVerticalBlank ? 0 : line;
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Palette / optional pointer                                           */
/* ------------------------------------------------------------------ */

NTSTATUS APIENTRY Gma9SetPalette(CONST HANDLE hAdapter, CONST DXGKARG_SETPALETTE *arg)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(arg);
    PAGED_CODE();
    GMA9_INFO("ddi SetPalette\n");
    return STATUS_SUCCESS;
}

/* Optional 915GM ARGB cursor. BASE commits control and position together.
 * This chip fetches a physical 64x64 bitmap. Use two pagesets so the
 * shape being filled is separate from the current scanout. */
VOID Gma9CursorUpdate(PGMA9_ADAPTER a, BOOLEAN disable)
{
    ULONG reg, pos = 0, base = 0, control = 0;
    LONG x = a->CursorX, y = a->CursorY;
    if (!a->CursorVa || !a->Mmio) return;
    reg = 0x70080u + 0x40u * a->Pipe;
    if (!disable && a->CursorValid && a->CursorVisible && a->PlaneEnabled &&
        a->SourceVisible && x > -64 && y > -64 &&
        x < (LONG)a->CurWidth && y < (LONG)a->CurHeight) {
        pos = (x < 0 ? 0x8000u | (ULONG)(-x) : (ULONG)x) |
              ((y < 0 ? 0x8000u | (ULONG)(-y) : (ULONG)y) << 16);
        control = (a->Pipe << 28) | 0x27u;
        base = a->CursorPhys + a->CursorSlot * GMA9_CURSOR_BYTES;
    }
    Gma9Write(a, reg, control);
    Gma9Write(a, reg + 8, pos);
    Gma9Write(a, reg + 4, base);
    (VOID)Gma9Read(a, reg + 4);
}

NTSTATUS APIENTRY Gma9SetPointerPosition(CONST HANDLE hAdapter, CONST DXGKARG_SETPOINTERPOSITION *arg)
{
    PGMA9_ADAPTER a = (PGMA9_ADAPTER)hAdapter;
    if (!a->CursorVa) return STATUS_SUCCESS;
    if (arg->VidPnSourceId != GMA9_SOURCE_ID) return STATUS_INVALID_PARAMETER;
    a->CursorX = arg->X;
    a->CursorY = arg->Y;
    a->CursorVisible = arg->Flags.Visible;
    Gma9CursorUpdate(a, FALSE);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY Gma9SetPointerShape(CONST HANDLE hAdapter, CONST DXGKARG_SETPOINTERSHAPE *arg)
{
    PGMA9_ADAPTER a = (PGMA9_ADAPTER)hAdapter;
    ULONG row, slot;
    PUCHAR buf;
    PAGED_CODE();
    if (!a->CursorVa || arg->Flags.Value != 2 || arg->VidPnSourceId != GMA9_SOURCE_ID ||
        !arg->Width || !arg->Height || arg->Width > 64 || arg->Height > 64 ||
        !arg->pPixels || arg->Pitch < arg->Width * 4 || arg->Pitch > 65536)
        return STATUS_NOT_SUPPORTED;
    slot = a->CursorSlot ^ 1u;
    buf = a->CursorVa + slot * GMA9_CURSOR_BYTES;
    RtlZeroMemory(buf, GMA9_CURSOR_BYTES);
    for (row = 0; row < arg->Height; ++row)
        RtlCopyMemory(buf + row * 256, (const UCHAR *)arg->pPixels + row * arg->Pitch,
                      arg->Width * 4);
    GMA9_WMB();
    a->CursorSlot = slot;
    a->CursorValid = TRUE;
    Gma9CursorUpdate(a, FALSE);
    return STATUS_SUCCESS;
}

/* Wrappers: save the log to the registry after each call (see gma9_log.c). */
NTSTATUS Gma9QueryChildRelations(CONST PVOID ctx, PDXGK_CHILD_DESCRIPTOR rel, ULONG size)
{
    NTSTATUS st;
    PAGED_CODE();
    st = Gma9QueryChildRelationsImpl(ctx, rel, size);
    if (NT_SUCCESS(st)) {
        GMA9_INFO("QueryChildRelations ok bytes=%u\n", size);
    } else {
        GMA9_ERR("QueryChildRelations failed 0x%08x\n", st);
    }
    Gma9LogFlush();
    return st;
}

NTSTATUS APIENTRY Gma9RecommendFunctionalVidPn(CONST HANDLE hAdapter,
                                               CONST DXGKARG_RECOMMENDFUNCTIONALVIDPN *const arg)
{
    NTSTATUS st;
    PAGED_CODE();
    st = Gma9RecommendFunctionalVidPnImpl(hAdapter, arg);
    if (!NT_SUCCESS(st)) {
        GMA9_ERR("RecommendFunctionalVidPn failed 0x%08x\n", st);
    }
    Gma9LogFlush();
    return st;
}

NTSTATUS APIENTRY Gma9CommitVidPn(CONST HANDLE hAdapter, CONST DXGKARG_COMMITVIDPN *const arg)
{
    NTSTATUS st;
    PAGED_CODE();
    InterlockedIncrement(&((PGMA9_ADAPTER)hAdapter)->TraceCommit);
    ((PGMA9_ADAPTER)hAdapter)->TraceCommitStatus = STATUS_PENDING;
    st = Gma9CommitVidPnImpl(hAdapter, arg);
    ((PGMA9_ADAPTER)hAdapter)->TraceCommitStatus = (ULONG)st;
    if (!NT_SUCCESS(st)) {
        GMA9_ERR("CommitVidPn failed 0x%08x\n", st);
    }
    Gma9LogFlush();
    return st;
}
