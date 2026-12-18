/*
 * gma9_main.c - DriverEntry, adapter lifetime, power, adapter queries
 * and escapes for the Intel 915G/915GM WDDM 1.1 miniport (gma9kmd.sys).
 *
 * The DDI table follows the WDK 7.1 dispmprt.h DRIVER_INITIALIZATION_DATA
 * for DXGKDDI_INTERFACE_VERSION_WIN7. Behaviour of each DDI is written
 * from the WDK documentation for that DDI.
 *
 * Copyright (c) 2026 the gma9 authors. MIT license.
 */
#include "gma9kmd.h"

ULONG g_Gma9DebugLevel = GMA9_LOG_ERROR;

#ifndef ERROR_INVALID_FUNCTION
#define ERROR_INVALID_FUNCTION 1L   /* winerror.h; VRP status is a Win32 code */
#endif

DRIVER_INITIALIZE DriverEntry;

static DXGKDDI_ADD_DEVICE               Gma9AddDevice;
static DXGKDDI_START_DEVICE             Gma9StartDevice;
static DXGKDDI_STOP_DEVICE              Gma9StopDevice;
static DXGKDDI_REMOVE_DEVICE            Gma9RemoveDevice;
static DXGKDDI_DISPATCH_IO_REQUEST      Gma9DispatchIoRequest;
static DXGKDDI_SET_POWER_STATE          Gma9SetPowerState;
static DXGKDDI_NOTIFY_ACPI_EVENT        Gma9NotifyAcpiEvent;
static DXGKDDI_RESET_DEVICE             Gma9ResetDevice;
static DXGKDDI_UNLOAD                   Gma9Unload;
static DXGKDDI_QUERY_INTERFACE          Gma9QueryInterface;
static DXGKDDI_CONTROL_ETW_LOGGING      Gma9ControlEtwLogging;
static DXGKDDI_QUERYADAPTERINFO         Gma9QueryAdapterInfo;
static DXGKDDI_ESCAPE                   Gma9Escape;
static DXGKDDI_STOPCAPTURE              Gma9StopCapture;
static DXGKDDI_ACQUIRESWIZZLINGRANGE    Gma9AcquireSwizzlingRange;
static DXGKDDI_RELEASESWIZZLINGRANGE    Gma9ReleaseSwizzlingRange;

#pragma alloc_text(INIT, DriverEntry)
#pragma alloc_text(PAGE, Gma9ReadRegistryDword)
#pragma alloc_text(PAGE, Gma9AddDevice)
#pragma alloc_text(PAGE, Gma9StartDevice)
#pragma alloc_text(PAGE, Gma9StopDevice)
#pragma alloc_text(PAGE, Gma9RemoveDevice)
#pragma alloc_text(PAGE, Gma9DispatchIoRequest)
#pragma alloc_text(PAGE, Gma9SetPowerState)
#pragma alloc_text(PAGE, Gma9NotifyAcpiEvent)
#pragma alloc_text(PAGE, Gma9Unload)
#pragma alloc_text(PAGE, Gma9QueryInterface)
#pragma alloc_text(PAGE, Gma9QueryAdapterInfo)
#pragma alloc_text(PAGE, Gma9Escape)
#pragma alloc_text(PAGE, Gma9StopCapture)
#pragma alloc_text(PAGE, Gma9AcquireSwizzlingRange)
#pragma alloc_text(PAGE, Gma9ReleaseSwizzlingRange)
/* Gma9ResetDevice runs at HIGH_LEVEL during bugchecks: nonpaged. */
/* Gma9ControlEtwLogging may be called at any IRQL: nonpaged. */

/* ------------------------------------------------------------------ */
/* Registry                                                              */
/* ------------------------------------------------------------------ */

/* Reads a REG_DWORD from the adapter's software key (Control\Video\
 * {guid}\0000), where the INF's SoftwareSettings section writes. */
static NTSTATUS Gma9ReadDwordFromKey(PUNICODE_STRING path, PCWSTR name, ULONG *value);

NTSTATUS Gma9ReadRegistryDword(PGMA9_ADAPTER a, PCWSTR name, ULONG *value)
{
    PAGED_CODE();
    if (a->DeviceInfo.DeviceRegistryPath.Buffer == NULL) {
        return STATUS_OBJECT_NAME_NOT_FOUND;
    }
    return Gma9ReadDwordFromKey(&a->DeviceInfo.DeviceRegistryPath, name, value);
}

/* Bring-up knobs that are easy to set by hand in regedit:
 * HKLM\SYSTEM\CurrentControlSet\Services\gma9kmd. */
static NTSTATUS Gma9ReadServiceDword(PCWSTR name, ULONG *value)
{
    UNICODE_STRING path;
    PAGED_CODE();
    RtlInitUnicodeString(&path,
        L"\\Registry\\Machine\\System\\CurrentControlSet\\Services\\gma9kmd");
    return Gma9ReadDwordFromKey(&path, name, value);
}

static NTSTATUS Gma9ReadDwordFromKey(PUNICODE_STRING path, PCWSTR name, ULONG *value)
{
    OBJECT_ATTRIBUTES oa;
    HANDLE key;
    UNICODE_STRING vn;
    ULONG buf[(sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG) + 3) / 4];
    PKEY_VALUE_PARTIAL_INFORMATION info = (PKEY_VALUE_PARTIAL_INFORMATION)buf;
    ULONG len;
    NTSTATUS status;

    PAGED_CODE();

    InitializeObjectAttributes(&oa, path,
                               OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    status = ZwOpenKey(&key, KEY_QUERY_VALUE, &oa);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    RtlInitUnicodeString(&vn, name);
    status = ZwQueryValueKey(key, &vn, KeyValuePartialInformation, info, sizeof(buf), &len);
    ZwClose(key);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    if (info->Type != REG_DWORD || info->DataLength != sizeof(ULONG)) {
        return STATUS_OBJECT_TYPE_MISMATCH;
    }
    RtlCopyMemory(value, info->Data, sizeof(ULONG));
    return STATUS_SUCCESS;
}

static VOID Gma9ReadSettings(PGMA9_ADAPTER a)
{
    ULONG v;

    a->Enable3D = 1;
    a->LocalMemoryMB = GMA9_DEFAULT_LOCAL_MB;
    a->ScaledModes = 0;
    a->CursorRequested = NT_SUCCESS(Gma9ReadServiceDword(L"HardwareCursor", &v)) && v == 1;
    if (NT_SUCCESS(Gma9ReadRegistryDword(a, L"Enable3D", &v))) {
        a->Enable3D = v != 0;
    }
    /* Recovery switch also works from Safe Mode with the miniport unloaded. */
    if (NT_SUCCESS(Gma9ReadServiceDword(L"Force2D", &v)) && v != 0)
        a->Enable3D = 0;
    if (NT_SUCCESS(Gma9ReadRegistryDword(a, L"LocalMemoryMB", &v))) {
        a->LocalMemoryMB = v;       /* clamped in Gma9HwInitMemory */
    }
    if (NT_SUCCESS(Gma9ReadRegistryDword(a, L"ScaledModes", &v))) {
        a->ScaledModes = v != 0;
    }
    if (NT_SUCCESS(Gma9ReadRegistryDword(a, L"DebugLevel", &v))) {
        g_Gma9DebugLevel = v;
    }
    /* Child descriptor knobs (values of DXGK_CHILD_DEVICE_HPD_AWARENESS and
     * D3DKMDT_VIDEO_OUTPUT_TECHNOLOGY); 0xffffffff = driver default. */
    a->ChildHpd = 0xffffffff;
    a->ChildVot = 0xffffffff;
    if (NT_SUCCESS(Gma9ReadServiceDword(L"ChildHpd", &v))) {
        a->ChildHpd = v;
    }
    if (NT_SUCCESS(Gma9ReadServiceDword(L"ChildVot", &v))) {
        a->ChildVot = v;
    }
    a->ChildCount = GMA9_MAX_CHILDREN;
    if (NT_SUCCESS(Gma9ReadServiceDword(L"ChildCount", &v)) && v <= GMA9_MAX_CHILDREN) {
        a->ChildCount = v;
    }
    a->IrqAtStart = 1;
    if (NT_SUCCESS(Gma9ReadServiceDword(L"IrqAtStart", &v))) {
        a->IrqAtStart = v;
    }
    GMA9_INFO("knobs: ChildLimit=%u IrqAtStart=%u\n", a->ChildCount, a->IrqAtStart);
    a->ChildAcpi = 0xffffffff;
    if (NT_SUCCESS(Gma9ReadServiceDword(L"ChildAcpi", &v))) {
        a->ChildAcpi = v;
    }
    GMA9_INFO("settings: Enable3D=%u LocalMemoryMB=%u ScaledModes=%u DebugLevel=%u\n",
              a->Enable3D, a->LocalMemoryMB, a->ScaledModes, g_Gma9DebugLevel);
}

/* ------------------------------------------------------------------ */
/* Adapter lifetime                                                      */
/* ------------------------------------------------------------------ */

static NTSTATUS Gma9AddDeviceImpl(CONST PDEVICE_OBJECT pdo, PVOID *ctx)
{
    PGMA9_ADAPTER a;

    PAGED_CODE();

    a = (PGMA9_ADAPTER)Gma9AllocNonPaged(sizeof(*a));
    if (a == NULL) {
        return STATUS_NO_MEMORY;
    }
    a->Magic = GMA9_ADAPTER_MAGIC;
    a->Pdo = pdo;
    a->PowerState = PowerDeviceD0;
    KeInitializeSpinLock(&a->RingLock);
    KeInitializeSpinLock(&a->WindowLock);
    *ctx = a;
    return STATUS_SUCCESS;
}

/* Undo StartDevice, as far as it got. Puts the firmware's display and
 * GTT back so the boot/VGA console works again. */
static VOID Gma9Teardown(PGMA9_ADAPTER a)
{
    if (a->Mmio != NULL) {
        Gma9HwDisableInterrupts(a);
        if (a->RingVa != NULL && !a->RingHung) {
            (VOID)Gma9HwWaitIdle(a, 500);
        }
        Gma9HwStopRing(a);
        if (a->CursorVa) Gma9StallMs(40);
        if (a->Saved.Valid) {
            Gma9DisplayRestore(a, TRUE);
        }
        Gma9HwRestoreGtt(a);
    }
    Gma9HwFreeMemory(a);
    if (a->ApertureShadow != NULL) {
        Gma9Free(a->ApertureShadow);
        a->ApertureShadow = NULL;
    }
    Gma9HwUnmapResources(a);
    a->Started = FALSE;
}

VOID Gma9RestoreApertureShadow(PGMA9_ADAPTER a)
{
    ULONG i, n = a->ApertureSegSize / GMA9_PAGE_SIZE;
    if (a->ApertureShadow == NULL) {
        return;
    }
    for (i = 0; i < n; i++) {
        Gma9GttWrite(a, a->ApertureSegBase + i * GMA9_PAGE_SIZE, a->ApertureShadow[i]);
    }
    Gma9GttFlush(a);
}

/* _DOD bits 15:0 identify the child. Bit 31 selects the standard
 * encoding. Older Intel BIOSes use vendor IDs for CRT and LFP. */
static VOID Gma9RecordOutput(PGMA9_ADAPTER a, ULONG dod)
{
    ULONG uid = dod & 0xffffu;
    ULONG type;

    if (dod & 0x80000000u) {
        type = (uid >> 8) & 0xf;
    } else if (uid == 0x0110) {
        type = 4;
    } else if (uid == 0x0100) {
        type = 1;
    } else {
        return;
    }
    if (type == 4 && !a->AcpiPanelUid) {
        a->AcpiPanelUid = uid;
    } else if (type == 1 && !a->AcpiCrtUid) {
        a->AcpiCrtUid = uid;
    }
}

/* Reads the adapter's ACPI _DOD (list of display output IDs). On laptops
 * dxgkrnl matches these against each child's AcpiUid. Logged for bring-up. */
static VOID Gma9ReadAcpiDod(PGMA9_ADAPTER a)
{
    ACPI_EVAL_INPUT_BUFFER in;
    ULONG out[64];
    PACPI_EVAL_OUTPUT_BUFFER ob = (PACPI_EVAL_OUTPUT_BUFFER)out;
    PACPI_METHOD_ARGUMENT arg;
    NTSTATUS st;
    ULONG i, id;

    PAGED_CODE();

    a->AcpiPanelUid = 0;
    a->AcpiCrtUid = 0;
    if (a->Dxgk.DxgkCbEvalAcpiMethod == NULL) {
        GMA9_INFO("acpi: no EvalAcpiMethod\n");
        return;
    }
    RtlZeroMemory(&in, sizeof(in));
    RtlZeroMemory(out, sizeof(out));
    in.Signature = ACPI_EVAL_INPUT_BUFFER_SIGNATURE;
    in.MethodName[0] = '_';
    in.MethodName[1] = 'D';
    in.MethodName[2] = 'O';
    in.MethodName[3] = 'D';
    st = a->Dxgk.DxgkCbEvalAcpiMethod(a->Dxgk.DeviceHandle, DISPLAY_ADAPTER_HW_ID,
                                      &in, sizeof(in), ob, sizeof(out));
    if (!NT_SUCCESS(st)) {
        GMA9_INFO("acpi: _DOD failed 0x%08x\n", st);
        return;
    }
    if (ob->Signature != ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE) {
        GMA9_INFO("acpi: _DOD bad signature %08x\n", ob->Signature);
        return;
    }
    GMA9_INFO("acpi: _DOD count %u len %u\n", ob->Count, ob->Length);
    arg = ob->Argument;
    for (i = 0; i < ob->Count && i < 8; i++) {
        if ((PUCHAR)arg + sizeof(ACPI_METHOD_ARGUMENT) > (PUCHAR)out + sizeof(out)) {
            break;
        }
        if (arg->Type != ACPI_METHOD_ARGUMENT_INTEGER) {
            GMA9_INFO("acpi: _DOD[%u] type %u\n", i, arg->Type);
        } else {
            id = arg->Argument;
            GMA9_INFO("acpi: _DOD[%u] = %08x\n", i, id);
            Gma9RecordOutput(a, id);
        }
        arg = ACPI_METHOD_NEXT_ARGUMENT(arg);
    }
}

static NTSTATUS Gma9StartDeviceImpl(CONST PVOID ctx, PDXGK_START_INFO startInfo,
                                         PDXGKRNL_INTERFACE dxgk, PULONG numSources,
                                         PULONG numChildren)
{
    PGMA9_ADAPTER a = (PGMA9_ADAPTER)ctx;
    NTSTATUS status;
    ULONG i, n;

    PAGED_CODE();

    a->StartInfo = *startInfo;
    a->Dxgk = *dxgk;
    status = a->Dxgk.DxgkCbGetDeviceInformation(a->Dxgk.DeviceHandle, &a->DeviceInfo);
    if (!NT_SUCCESS(status)) {
        GMA9_ERR("DxgkCbGetDeviceInformation failed 0x%08x\n", status);
        return status;
    }
    Gma9ReadSettings(a);
    GMA9_INFO("dxgkrnl interface version %x\n", a->Dxgk.Version);
    Gma9ReadAcpiDod(a);
    GMA9_INFO("BOOT 0.4.0 panel=%04x crt=%04x ChildAcpi=%08x\n",
              a->AcpiPanelUid, a->AcpiCrtUid, a->ChildAcpi);

    status = Gma9HwMapResources(a);
    if (!NT_SUCCESS(status)) {
        goto fail;
    }
    status = Gma9HwInitMemory(a);
    if (!NT_SUCCESS(status)) {
        goto fail;
    }

    n = a->ApertureSegSize / GMA9_PAGE_SIZE;
    a->ApertureShadow = (PULONG)Gma9AllocNonPaged(n * sizeof(ULONG));
    if (a->ApertureShadow == NULL) {
        status = STATUS_NO_MEMORY;
        goto fail;
    }
    for (i = 0; i < n; i++) {
        a->ApertureShadow[i] = a->ScratchPte;
    }

    Gma9HwBindLocal(a);
    Gma9WindowReset(a);
    a->LastSubmittedFence = 0;
    a->LastCompletedFence = 0;
    status = Gma9HwInitRing(a);
    if (!NT_SUCCESS(status)) {
        goto fail;
    }
    status = Gma9DisplayInit(a);
    if (!NT_SUCCESS(status)) {
        goto fail;
    }

    /* Only add the disconnected VGA child for an active internal panel
     * with both ACPI IDs present. ChildCount remains a diagnostic limit. */
    if (a->ChildCount > 1 &&
        (a->Output != GMA9_OUTPUT_LVDS || !a->AcpiPanelUid || !a->AcpiCrtUid ||
         a->ChildAcpi == a->AcpiCrtUid)) {
        a->ChildCount = 1;
    }
    GMA9_INFO("enum: sources=%u children=%u\n", GMA9_NUM_SOURCES, a->ChildCount);

    /* TODO(hw-verify): dxgkrnl connects the interrupt around StartDevice;
     * the ISR returns FALSE for a zero IIR, so an early enable is safe on
     * a shared INTx line. */
    if (a->IrqAtStart) {
        Gma9HwEnableInterrupts(a);
    }
    a->Started = TRUE;

#ifdef GMA9_BOOT_TRACE
    Gma9TraceStart(a);  /* debug builds: BootTrace snapshots in the registry */
#endif
    *numSources = GMA9_NUM_SOURCES;
    *numChildren = a->ChildCount;
    GMA9_INFO("started: dev %04x rev %u, aperture %u MB, local %u MB at 0x%08x, "
              "aperture segment %u MB at 0x%08x, firmware %u MB\n",
              a->DeviceId, a->RevisionId, a->ApertureSize >> 20, a->LocalSize >> 20,
              a->LocalBase, a->ApertureSegSize >> 20, a->ApertureSegBase, a->FirmwareSize >> 20);
    return STATUS_SUCCESS;

fail:
    GMA9_ERR("start failed 0x%08x\n", status);
    Gma9Teardown(a);
    return status;
}

static NTSTATUS Gma9StopDeviceImpl(CONST PVOID ctx)
{
    PGMA9_ADAPTER a = (PGMA9_ADAPTER)ctx;
    PAGED_CODE();
    Gma9TraceStop(a);
    Gma9Teardown(a);
    return STATUS_SUCCESS;
}

static NTSTATUS Gma9RemoveDeviceImpl(CONST PVOID ctx)
{
    PGMA9_ADAPTER a = (PGMA9_ADAPTER)ctx;
    PAGED_CODE();
    if (a != NULL) {
        Gma9TraceStop(a);
        a->Magic = 0;
        Gma9Free(a);
    }
    return STATUS_SUCCESS;
}

/* Called at HIGH_LEVEL when the system bugchecks or shuts down, so the
 * firmware/bugcheck screen can be shown: register writes only. */
static VOID Gma9ResetDevice(CONST PVOID ctx)
{
    PGMA9_ADAPTER a = (PGMA9_ADAPTER)ctx;
    if (a == NULL || a->Mmio == NULL || !a->Started) {
        return;
    }
    Gma9HwDisableInterrupts(a);
    Gma9HwStopRing(a);
    if (a->Saved.Valid) {
        Gma9DisplayRestore(a, FALSE);
    }
    Gma9HwRestoreGtt(a);
}

static NTSTATUS Gma9DispatchIoRequest(CONST PVOID ctx, ULONG sourceId,
                                               PVIDEO_REQUEST_PACKET vrp)
{
    UNREFERENCED_PARAMETER(ctx);
    UNREFERENCED_PARAMETER(sourceId);
    PAGED_CODE();
    GMA9_INFO("ddi DispatchIoRequest\n");
    if (vrp != NULL && vrp->StatusBlock != NULL) {
        vrp->StatusBlock->Status = ERROR_INVALID_FUNCTION;
    }
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS Gma9SetPowerState(CONST PVOID ctx, ULONG deviceUid,
                                           DEVICE_POWER_STATE state, POWER_ACTION action)
{
    PGMA9_ADAPTER a = (PGMA9_ADAPTER)ctx;
    NTSTATUS status;

    PAGED_CODE();
    GMA9_INFO("ddi SetPowerState\n");

    if (deviceUid != DISPLAY_ADAPTER_HW_ID) {
        /* Monitor power: TODO turn the LVDS panel / DAC off for D1-D3.
         * Without it the panel stays lit when Windows blanks it. */
        GMA9_INFO("child %u power D%u (action %u)\n", deviceUid, state - 1, action);
        return STATUS_SUCCESS;
    }
    if (!a->Started) {
        a->PowerState = state;
        return STATUS_SUCCESS;
    }
    GMA9_INFO("adapter power D%u -> D%u (action %u)\n", a->PowerState - 1, state - 1, action);

    if (state == PowerDeviceD0) {
        if (a->PowerState != PowerDeviceD0) {
            /* The GTT lives in stolen memory and the BIOS may have
             * rewritten it: put back everything we own. */
            Gma9HwBindLocal(a);
            Gma9RestoreApertureShadow(a);
            Gma9WindowReset(a);
            a->RingHung = FALSE;
            status = Gma9HwInitRing(a);
            if (!NT_SUCCESS(status)) {
                return status;
            }
            a->PipeStatEnable = 0xffffffff;     /* force a rewrite */
            if (!Gma9DisplayResume(a)) {
                Gma9HwStopRing(a);
                return STATUS_DEVICE_HARDWARE_ERROR;
            }
            Gma9HwEnableInterrupts(a);
        }
    } else if (a->PowerState == PowerDeviceD0) {
        (VOID)Gma9HwWaitIdle(a, 1000);
        Gma9HwDisableInterrupts(a);
        Gma9HwStopRing(a);
        a->FlipPending = FALSE;
        a->FlipArmedLate = FALSE;
    }
    a->PowerState = state;
    return STATUS_SUCCESS;
}

static NTSTATUS Gma9NotifyAcpiEvent(CONST PVOID ctx, DXGK_EVENT_TYPE type, ULONG ev,
                                             PVOID arg, PULONG acpiFlags)
{
    UNREFERENCED_PARAMETER(ctx);
    UNREFERENCED_PARAMETER(arg);
    PAGED_CODE();
    GMA9_INFO("ddi NotifyAcpiEvent\n");
    GMA9_INFO("ACPI event type %u code 0x%x\n", type, ev);
    *acpiFlags = 0;
    return STATUS_SUCCESS;
}

static VOID Gma9Unload(VOID)
{
    PAGED_CODE();
    GMA9_INFO("ddi Unload\n");
}

static NTSTATUS Gma9QueryInterface(CONST PVOID ctx, PQUERY_INTERFACE qi)
{
    UNREFERENCED_PARAMETER(ctx);
    UNREFERENCED_PARAMETER(qi);
    PAGED_CODE();
    GMA9_INFO("ddi QueryInterface\n");
    return STATUS_NOT_SUPPORTED;
}

static VOID Gma9ControlEtwLogging(BOOLEAN enable, ULONG flags, UCHAR level)
{
    UNREFERENCED_PARAMETER(enable);
    UNREFERENCED_PARAMETER(flags);
    UNREFERENCED_PARAMETER(level);
}

static NTSTATUS APIENTRY Gma9StopCapture(CONST HANDLE hAdapter, CONST DXGKARG_STOPCAPTURE *arg)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(arg);
    PAGED_CODE();
    GMA9_INFO("ddi StopCapture\n");
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY Gma9AcquireSwizzlingRange(CONST HANDLE hAdapter,
                                                   DXGKARG_ACQUIRESWIZZLINGRANGE *arg)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(arg);
    PAGED_CODE();
    GMA9_INFO("ddi AcquireSwizzlingRange\n");
    return STATUS_NOT_SUPPORTED;    /* NumberOfSwizzlingRanges is 0 */
}

static NTSTATUS APIENTRY Gma9ReleaseSwizzlingRange(CONST HANDLE hAdapter,
                                                   CONST DXGKARG_RELEASESWIZZLINGRANGE *arg)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(arg);
    PAGED_CODE();
    GMA9_INFO("ddi ReleaseSwizzlingRange\n");
    return STATUS_NOT_SUPPORTED;
}

/* ------------------------------------------------------------------ */
/* QueryAdapterInfo                                                      */
/* ------------------------------------------------------------------ */

static VOID Gma9FillAdapterInfo(PGMA9_ADAPTER a, GMA9_ADAPTER_INFO *info)
{
    RtlZeroMemory(info, sizeof(*info));
    info->Version = GMA9_PRIVATE_VERSION;
    info->PciDeviceId = a->DeviceId;
    info->PciRevision = a->RevisionId;
    info->ApertureSize = a->ApertureSize;
    info->LocalSegmentSize = a->LocalSize;
    info->ApertureSegmentSize = a->ApertureSegSize;
    info->MaxTextureSize = GMA9_MAX_SURFACE_DIM;
    info->Flags = ((a->Enable3D && !a->Quarantine3D) ? GMA9_ADAPTER_FLAG_3D_ENABLED : 0) |
                  (a->DeviceId == GMA9_PCI_DEVICE_915GM ? GMA9_ADAPTER_FLAG_MOBILE : 0);
}

static NTSTATUS APIENTRY Gma9QueryAdapterInfoImpl(CONST HANDLE hAdapter,
                                              CONST DXGKARG_QUERYADAPTERINFO *q)
{
    PGMA9_ADAPTER a = (PGMA9_ADAPTER)hAdapter;

    PAGED_CODE();

    switch (q->Type) {
    case DXGKQAITYPE_UMDRIVERPRIVATE:
        if (q->OutputDataSize < sizeof(GMA9_ADAPTER_INFO)) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        InterlockedIncrement(&a->TraceUmdInfo);
        Gma9FillAdapterInfo(a, (GMA9_ADAPTER_INFO *)q->pOutputData);
        return STATUS_SUCCESS;

    case DXGKQAITYPE_DRIVERCAPS: {
        DXGK_DRIVERCAPS *c = (DXGK_DRIVERCAPS *)q->pOutputData;
        if (q->OutputDataSize < sizeof(*c)) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        RtlZeroMemory(c, sizeof(*c));
        /* The 915 GTT takes 32-bit physical addresses. */
        c->HighestAcceptableAddress.QuadPart = 0xffffffff;
        c->MaxAllocationListSlotId = GMA9_ALLOCATION_LIST_SIZE;
        c->ApertureSegmentCommitLimit = a->ApertureSegSize;
        if (a->CursorVa) {
            c->MaxPointerWidth = c->MaxPointerHeight = 64;
            c->PointerCaps.Color = 1;
        }
        c->InterruptMessageNumber = 0;
        c->NumberOfSwizzlingRanges = 0;
        c->MaxOverlays = 0;
        c->GammaRampCaps.Value = a->Enable3D ? 1u : 0u; /* Gamma_Rgb256x3x16 */
        /* The XY blits do not handle overlapping source/destination. */
        c->PresentationCaps.NoOverlapScreenBlt = 1;
        c->PresentationCaps.AlignmentShift = 6;     /* GMA9_PITCH_ALIGN */
        c->MaxQueuedFlipOnVSync = 1;
        c->FlipCaps.FlipOnVSyncMmIo = 1;
        /* DWM may flip with interval 0. DSPADDR is a plain MMIO write that
         * latches at the next vblank, so an immediate flip is supported. */
        c->FlipCaps.FlipImmediateMmIo = 1;
        c->SchedulingCaps.Value = 0;
        /* WDDM uses this bit to select explicit context handles and
         * CreateContext DMA sizing, even with one physical engine. */
        c->SchedulingCaps.MultiEngineAware = 1;
        c->MemoryManagementCaps.Value = 0;
        c->MemoryManagementCaps.PagingNode = 0;
        c->GpuEngineTopology.NbAsymetricProcessingNodes = 1;
        c->WDDMVersion = DXGKDDI_WDDMv1;
        GMA9_INFO("caps contexts=%u nodes=%u\n",
                  (ULONG)c->SchedulingCaps.MultiEngineAware,
                  (ULONG)c->GpuEngineTopology.NbAsymetricProcessingNodes);
        return STATUS_SUCCESS;
    }

    case DXGKQAITYPE_QUERYSEGMENT: {
        DXGK_QUERYSEGMENTOUT *o = (DXGK_QUERYSEGMENTOUT *)q->pOutputData;
        DXGK_SEGMENTDESCRIPTOR *d;
        if (q->OutputDataSize < sizeof(*o)) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        if (o->pSegmentDescriptor == NULL) {
            o->NbSegment = GMA9_SEGMENT_COUNT;      /* first of two calls */
            return STATUS_SUCCESS;
        }
        if (o->NbSegment < GMA9_SEGMENT_COUNT) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        d = o->pSegmentDescriptor;
        RtlZeroMemory(d, GMA9_SEGMENT_COUNT * sizeof(*d));

        /* Segment 1: KMD-owned pages permanently in the GTT, so the CPU
         * reaches them through the aperture BAR. Being RAM, they keep
         * their contents across sleep and hibernate. */
        d[0].BaseAddress.QuadPart = a->LocalBase;
        d[0].CpuTranslatedAddress.QuadPart = a->AperturePhys.QuadPart + a->LocalBase;
        d[0].Size = a->LocalSize;
        d[0].NbOfBanks = 0;
        d[0].pBankRangeTable = NULL;
        d[0].CommitLimit = a->LocalSize;
        d[0].Flags.Value = 0;
        d[0].Flags.CpuVisible = 1;
        d[0].Flags.PopulatedFromSystemMemory = 1;

        /* Segment 2: GTT range VidMm maps system pages into. The GPU's
         * GTT accesses are not snooped, hence CacheCoherent = 0. */
        d[1].BaseAddress.QuadPart = a->ApertureSegBase;
        d[1].CpuTranslatedAddress.QuadPart = 0;
        d[1].Size = a->ApertureSegSize;
        d[1].CommitLimit = a->ApertureSegSize;
        d[1].Flags.Value = 0;
        d[1].Flags.Aperture = 1;

        o->NbSegment = GMA9_SEGMENT_COUNT;
        o->PagingBufferSegmentId = GMA9_SEGMENT_APERTURE;
        o->PagingBufferSize = GMA9_PAGING_BUFFER_SIZE;
        o->PagingBufferPrivateDataSize = sizeof(GMA9_DMA_PRIVATE);
        GMA9_INFO("segments: local=%08x+%08x aperture=%08x+%08x paging=%u bytes=%u priv=%u\n",
                  a->LocalBase, a->LocalSize, a->ApertureSegBase, a->ApertureSegSize,
                  o->PagingBufferSegmentId, o->PagingBufferSize, o->PagingBufferPrivateDataSize);
        return STATUS_SUCCESS;
    }

    default:
        return STATUS_NOT_SUPPORTED;
    }
}

/* ------------------------------------------------------------------ */
/* Escape                                                                */
/* ------------------------------------------------------------------ */

static NTSTATUS APIENTRY Gma9EscapeImpl(CONST HANDLE hAdapter, CONST DXGKARG_ESCAPE *arg)
{
    PGMA9_ADAPTER a = (PGMA9_ADAPTER)hAdapter;
    GMA9_ESCAPE *e = (GMA9_ESCAPE *)arg->pPrivateDriverData;

    PAGED_CODE();
    GMA9_INFO("ddi Escape\n");

    if (e == NULL || arg->PrivateDriverDataSize < sizeof(*e) || e->Magic != GMA9_ESCAPE_MAGIC) {
        return STATUS_INVALID_PARAMETER;
    }
    switch (e->Code) {
    case GMA9_ESCAPE_GET_INFO:
        Gma9FillAdapterInfo(a, &e->u.Info);
        return STATUS_SUCCESS;

    case GMA9_ESCAPE_GET_STATS:
        e->u.Stats.SubmittedFence = a->LastSubmittedFence;
        e->u.Stats.CompletedFence = a->HwsVa != NULL ? Gma9HwCompletedFence(a) : 0;
        e->u.Stats.Interrupts = a->Interrupts;
        e->u.Stats.Vblanks = a->Vblanks;
        e->u.Stats.RingHead = a->Mmio != NULL ? Gma9Read(a, GMA9_PRB0_HEAD) : 0;
        e->u.Stats.RingTail = a->RingTail;
        e->u.Stats.Hangs = a->Hangs;
        /* Live counts for gma9info, including after the boot trace ends. */
        e->Arg[0] = a->TraceUmdInfo;
        e->Arg[1] = a->TraceCtx3D;
        e->Arg[2] = a->TraceBatch3D;
        e->Arg[3] = a->TraceRejected;
        return STATUS_SUCCESS;

#if DBG
    case GMA9_ESCAPE_READ_REG:
        /* Debug builds only: any process that can open the adapter can
         * send an escape. */
        if (a->Mmio == NULL || (e->Arg[0] & 3) != 0 || e->Arg[0] >= a->MmioLength) {
            return STATUS_INVALID_PARAMETER;
        }
        e->u.Value = Gma9Read(a, e->Arg[0]);
        return STATUS_SUCCESS;
#endif

    default:
        return STATUS_NOT_SUPPORTED;
    }
}

/* ------------------------------------------------------------------ */
/* DriverEntry                                                           */
/* ------------------------------------------------------------------ */

NTSTATUS DriverEntry(PDRIVER_OBJECT driverObject, PUNICODE_STRING registryPath)
{
    DRIVER_INITIALIZATION_DATA init;

    PAGED_CODE();

    RtlZeroMemory(&init, sizeof(init));
    init.Version = DXGKDDI_INTERFACE_VERSION;

    init.DxgkDdiAddDevice = Gma9AddDevice;
    init.DxgkDdiStartDevice = Gma9StartDevice;
    init.DxgkDdiStopDevice = Gma9StopDevice;
    init.DxgkDdiRemoveDevice = Gma9RemoveDevice;
    init.DxgkDdiDispatchIoRequest = Gma9DispatchIoRequest;
    init.DxgkDdiInterruptRoutine = Gma9InterruptRoutine;
    init.DxgkDdiDpcRoutine = Gma9DpcRoutine;
    init.DxgkDdiQueryChildRelations = Gma9QueryChildRelations;
    init.DxgkDdiQueryChildStatus = Gma9QueryChildStatus;
    init.DxgkDdiQueryDeviceDescriptor = Gma9QueryDeviceDescriptor;
    init.DxgkDdiSetPowerState = Gma9SetPowerState;
    init.DxgkDdiNotifyAcpiEvent = Gma9NotifyAcpiEvent;
    init.DxgkDdiResetDevice = Gma9ResetDevice;
    init.DxgkDdiUnload = Gma9Unload;
    init.DxgkDdiQueryInterface = Gma9QueryInterface;
    init.DxgkDdiControlEtwLogging = Gma9ControlEtwLogging;

    init.DxgkDdiQueryAdapterInfo = Gma9QueryAdapterInfo;
    init.DxgkDdiCreateDevice = Gma9CreateDevice;
    init.DxgkDdiCreateAllocation = Gma9CreateAllocation;
    init.DxgkDdiDestroyAllocation = Gma9DestroyAllocation;
    init.DxgkDdiDescribeAllocation = Gma9DescribeAllocation;
    init.DxgkDdiGetStandardAllocationDriverData = Gma9GetStandardAllocationDriverData;
    init.DxgkDdiAcquireSwizzlingRange = Gma9AcquireSwizzlingRange;
    init.DxgkDdiReleaseSwizzlingRange = Gma9ReleaseSwizzlingRange;
    init.DxgkDdiPatch = Gma9Patch;
    init.DxgkDdiSubmitCommand = Gma9SubmitCommand;
    init.DxgkDdiPreemptCommand = Gma9PreemptCommand;
    init.DxgkDdiBuildPagingBuffer = Gma9BuildPagingBuffer;
    init.DxgkDdiSetPalette = Gma9SetPalette;
    init.DxgkDdiSetPointerPosition = Gma9SetPointerPosition;
    init.DxgkDdiSetPointerShape = Gma9SetPointerShape;
    init.DxgkDdiResetFromTimeout = Gma9ResetFromTimeout;
    init.DxgkDdiRestartFromTimeout = Gma9RestartFromTimeout;
    init.DxgkDdiEscape = Gma9Escape;
    init.DxgkDdiCollectDbgInfo = Gma9CollectDbgInfo;
    init.DxgkDdiQueryCurrentFence = Gma9QueryCurrentFence;
    init.DxgkDdiIsSupportedVidPn = Gma9IsSupportedVidPn;
    init.DxgkDdiRecommendFunctionalVidPn = Gma9RecommendFunctionalVidPn;
    init.DxgkDdiEnumVidPnCofuncModality = Gma9EnumVidPnCofuncModality;
    init.DxgkDdiSetVidPnSourceAddress = Gma9SetVidPnSourceAddress;
    init.DxgkDdiSetVidPnSourceVisibility = Gma9SetVidPnSourceVisibility;
    init.DxgkDdiCommitVidPn = Gma9CommitVidPn;
    init.DxgkDdiUpdateActiveVidPnPresentPath = Gma9UpdateActiveVidPnPresentPath;
    init.DxgkDdiRecommendMonitorModes = Gma9RecommendMonitorModes;
    init.DxgkDdiRecommendVidPnTopology = Gma9RecommendVidPnTopology;
    init.DxgkDdiGetScanLine = Gma9GetScanLine;
    init.DxgkDdiStopCapture = Gma9StopCapture;
    init.DxgkDdiControlInterrupt = Gma9ControlInterrupt;
    init.DxgkDdiDestroyDevice = Gma9DestroyDevice;
    init.DxgkDdiOpenAllocation = Gma9OpenAllocation;
    init.DxgkDdiCloseAllocation = Gma9CloseAllocation;
    init.DxgkDdiRender = Gma9Render;
    init.DxgkDdiPresent = Gma9Present;
    init.DxgkDdiCreateContext = Gma9CreateContext;
    init.DxgkDdiDestroyContext = Gma9DestroyContext;
    init.DxgkDdiQueryVidPnHWCapability = Gma9QueryVidPnHWCapability;
    /* Overlays, GDI hardware acceleration (RenderKm), linked adapters
     * and private display formats are not supported: left NULL. */

    GMA9_INFO("DriverEntry, built " __DATE__ " " __TIME__ "\n");
    {
        NTSTATUS st = DxgkInitialize(driverObject, registryPath, &init);
        if (!NT_SUCCESS(st)) {
            GMA9_ERR("DxgkInitialize failed 0x%08x\n", st);
        }
        Gma9LogFlush();
        return st;
    }
}

/* ------------------------------------------------------------------ */
/* DDI wrappers that save the log to the registry after each call      */
/* (HKLM\SYSTEM\CurrentControlSet\Services\gma9kmd\LastLog).            */
/* ------------------------------------------------------------------ */

static NTSTATUS Gma9AddDevice(CONST PDEVICE_OBJECT pdo, PVOID *ctx)
{
    NTSTATUS st;
    PAGED_CODE();
    st = Gma9AddDeviceImpl(pdo, ctx);
    if (!NT_SUCCESS(st)) {
        GMA9_ERR("AddDevice failed 0x%08x\n", st);
    }
    Gma9LogFlush();
    return st;
}

static NTSTATUS Gma9StartDevice(CONST PVOID ctx, PDXGK_START_INFO startInfo,
                                PDXGKRNL_INTERFACE dxgk, PULONG numSources,
                                PULONG numChildren)
{
    NTSTATUS st;
    PAGED_CODE();
    GMA9_INFO("StartDevice begin\n");
    st = Gma9StartDeviceImpl(ctx, startInfo, dxgk, numSources, numChildren);
    GMA9_INFO("StartDevice end 0x%08x\n", st);
    Gma9LogFlush();
    return st;
}

static NTSTATUS Gma9StopDevice(CONST PVOID ctx)
{
    NTSTATUS st;
    PAGED_CODE();
    GMA9_INFO("StopDevice (irqs %u vblanks %u)\n",
              ((PGMA9_ADAPTER)ctx)->Interrupts, ((PGMA9_ADAPTER)ctx)->Vblanks);
    st = Gma9StopDeviceImpl(ctx);
    Gma9LogFlush();
    return st;
}

static NTSTATUS Gma9RemoveDevice(CONST PVOID ctx)
{
    NTSTATUS st;
    PAGED_CODE();
    GMA9_INFO("RemoveDevice\n");
    st = Gma9RemoveDeviceImpl(ctx);
    Gma9LogFlush();
    return st;
}

static NTSTATUS APIENTRY Gma9QueryAdapterInfo(CONST HANDLE hAdapter,
                                              CONST DXGKARG_QUERYADAPTERINFO *q)
{
    NTSTATUS st;
    PAGED_CODE();
    GMA9_INFO("QueryAdapterInfo enter type=%u out=%u\n", (ULONG)q->Type, q->OutputDataSize);
    st = Gma9QueryAdapterInfoImpl(hAdapter, q);
    if (!NT_SUCCESS(st)) {
        GMA9_ERR("QueryAdapterInfo type %u failed 0x%08x\n", (ULONG)q->Type, st);
    } else {
        GMA9_INFO("ddi QueryAdapterInfo type %u ok\n", (ULONG)q->Type);
    }
    Gma9LogFlush();
    return st;
}

static NTSTATUS APIENTRY Gma9Escape(CONST HANDLE hAdapter, CONST DXGKARG_ESCAPE *arg)
{
    NTSTATUS st;
    PAGED_CODE();
    st = Gma9EscapeImpl(hAdapter, arg);
    Gma9LogFlush();
    return st;
}
