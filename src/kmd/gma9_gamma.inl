/* Legacy 8-bit GMCH palette. Included by gma9_display.c. */
#define GMA9_LUT(p,i) (((p) ? 0xa800u : 0xa000u) + 4u * (i))

static VOID Gma9WriteRamp(PGMA9_ADAPTER a, const ULONG *rgb)
{
    ULONG i;
    for (i = 0; i < 256; ++i)
        Gma9Write(a, GMA9_LUT(a->Pipe,i), rgb[i]);
    (VOID)Gma9Read(a, GMA9_LUT(a->Pipe,255));
}

static VOID Gma9ResumeGamma(PGMA9_ADAPTER a)
{
    if (a->CurFormatBits & GMA9_DSPCNTR_GAMMA)
        Gma9WriteRamp(a, a->GammaRgb);
}

static VOID Gma9RestoreGamma(PGMA9_ADAPTER a)
{
    if (a->GammaSaved) {
        Gma9WriteRamp(a, a->FirmwareRgb);
        a->GammaSaved = FALSE;
    }
}

typedef struct _GMA9_GAMMA_CHANGE {
    PGMA9_ADAPTER Adapter;
    BOOLEAN Enable;
} GMA9_GAMMA_CHANGE;

/* Keep only the plane control/address latch at interrupt level. */
static BOOLEAN Gma9SyncGamma(PVOID ctx)
{
    GMA9_GAMMA_CHANGE *change = (GMA9_GAMMA_CHANGE *)ctx;
    PGMA9_ADAPTER a = change->Adapter;
    if (change->Enable)
        a->CurFormatBits |= GMA9_DSPCNTR_GAMMA;
    else
        a->CurFormatBits &= ~GMA9_DSPCNTR_GAMMA;
    if (a->TakenOver && a->PlaneEnabled) {
        ULONG ctl = Gma9Read(a, GMA9_DSPCNTR(a->Plane));
        ctl = (ctl & ~GMA9_DSPCNTR_GAMMA) | (a->CurFormatBits & GMA9_DSPCNTR_GAMMA);
        Gma9Write(a, GMA9_DSPCNTR(a->Plane), ctl);
        Gma9Write(a, GMA9_DSPADDR(a->Plane), a->CurAddress);
        a->TraceControl = Gma9Read(a, GMA9_DSPCNTR(a->Plane));
    }
    return TRUE;
}

static NTSTATUS Gma9ApplyGamma(PGMA9_ADAPTER a, const D3DKMDT_GAMMA_RAMP *ramp)
{
    const D3DDDI_GAMMA_RAMP_RGB256x3x16 *rgb = NULL;
    GMA9_GAMMA_CHANGE change;
    NTSTATUS st;
    BOOLEAN done = FALSE;
    ULONG i;

    if (!a->Enable3D || ramp->Type == D3DDDI_GAMMARAMP_UNINITIALIZED)
        return STATUS_SUCCESS;
    change.Adapter = a;
    change.Enable = FALSE;
    if (ramp->Type == D3DDDI_GAMMARAMP_RGB256x3x16) {
        rgb = ramp->Data.pRgb256x3x16;
        if (!rgb || ramp->DataSize != sizeof(*rgb))
            return STATUS_INVALID_PARAMETER;
        for (i = 0; i < 256; ++i) {
            ULONG color = ((ULONG)(rgb->Red[i] >> 8) << 16) |
                          ((ULONG)(rgb->Green[i] >> 8) << 8) | (rgb->Blue[i] >> 8);
            if (color != i * 0x010101u)
                change.Enable = TRUE;
        }
    } else if (ramp->Type != D3DDDI_GAMMARAMP_DEFAULT) {
        return STATUS_NOT_SUPPORTED;
    }
    /* Identity ramps leave the firmware handoff and scanout unchanged. */
    if (!change.Enable && !(a->CurFormatBits & GMA9_DSPCNTR_GAMMA))
        return STATUS_SUCCESS;
    if (!a->TakenOver || !a->Mmio || a->Pipe > 1 ||
        !(Gma9Read(a, GMA9_PIPECONF(a->Pipe)) & GMA9_PIPECONF_ENABLE))
        return STATUS_DEVICE_NOT_READY;
    if (change.Enable) {
        if (!a->GammaSaved) {
            for (i = 0; i < 256; ++i)
                a->FirmwareRgb[i] = Gma9Read(a, GMA9_LUT(a->Pipe,i));
            a->GammaSaved = TRUE;
        }
        for (i = 0; i < 256; ++i)
            a->GammaRgb[i] = ((ULONG)(rgb->Red[i] >> 8) << 16) |
                             ((ULONG)(rgb->Green[i] >> 8) << 8) | (rgb->Blue[i] >> 8);
        Gma9WriteRamp(a, a->GammaRgb);
        if (a->CurFormatBits & GMA9_DSPCNTR_GAMMA)
            return STATUS_SUCCESS;
    }
    st = a->Dxgk.DxgkCbSynchronizeExecution(a->Dxgk.DeviceHandle,
                                            Gma9SyncGamma, &change, 0, &done);
    if (!NT_SUCCESS(st)) return st;
    return done ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
}

static NTSTATUS Gma9CommitGamma(PGMA9_ADAPTER a, D3DKMDT_HVIDPN vid,
                                const DXGK_VIDPN_INTERFACE *vif)
{
    const DXGK_VIDPNTOPOLOGY_INTERFACE *tif;
    D3DKMDT_HVIDPNTOPOLOGY top;
    const D3DKMDT_VIDPN_PRESENT_PATH *path = NULL;
    NTSTATUS st;

    if (!a->Enable3D) return STATUS_SUCCESS;
    st = vif->pfnGetTopology(vid, &top, &tif);
    if (!NT_SUCCESS(st)) return st;
    st = tif->pfnAcquireFirstPathInfo(top, &path);
    if (st != STATUS_SUCCESS || !path) return NT_SUCCESS(st) ? STATUS_SUCCESS : st;
    if (path->VidPnSourceId == GMA9_SOURCE_ID && path->VidPnTargetId == GMA9_TARGET_ID)
        st = Gma9ApplyGamma(a, &path->GammaRamp);
    tif->pfnReleasePathInfo(top, path);
    return st;
}
