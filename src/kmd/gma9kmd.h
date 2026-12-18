/*
 * gma9kmd.h - private header of the gma9 kernel-mode display miniport.
 *
 * WDDM 1.1 (DXGKDDI_INTERFACE_VERSION_WIN7) miniport for Intel 915G/915GM
 * ("GMA 900", graphics generation 3). Windows 7 x86.
 *
 * Hardware references used while writing this (no code copied):
 *  - Linux i915 / intel-gtt drivers (register names and init order)
 *  - Mesa src/gallium/drivers/i915/i915_reg.h (MIT, vendored in
 *    third_party/mesa) for command encodings
 *  - Intel "Mobile Intel 915GM/GMS, 910GML Express Chipset Family"
 *    datasheet (PCI BARs)
 *  - Microsoft WDK documentation for the DXGK DDI contracts
 *
 * Anything marked TODO(hw-verify) is an assumption that has not been
 * checked on real hardware.
 *
 * Copyright (c) 2026 the gma9 authors. MIT license.
 */
#ifndef GMA9KMD_H
#define GMA9KMD_H

#include <ntddk.h>
#include <dispmprt.h>
#include <d3dkmddi.h>
#include <d3dkmdt.h>
#include <acpiioct.h>

#include "gma9_shared.h"

/* Not in the WDK 7.1 headers. */
#ifndef STATUS_DEVICE_HARDWARE_ERROR
#define STATUS_DEVICE_HARDWARE_ERROR ((NTSTATUS)0xC0000182L)
#endif

/* ------------------------------------------------------------------ */
/* Build options                                                       */
/* ------------------------------------------------------------------ */
#define GMA9_POOL_TAG           '9AMG'   /* shows as GMA9 in !poolused */

/* ------------------------------------------------------------------ */
/* Logging                                                             */
/* ------------------------------------------------------------------ */
extern ULONG g_Gma9DebugLevel;           /* registry DebugLevel, 0..3 */

#define GMA9_LOG_ERROR  0
#define GMA9_LOG_WARN   1
#define GMA9_LOG_INFO   2
#define GMA9_LOG_TRACE  3

/* Errors always reach the debugger at DPFLTR_ERROR_LEVEL; the rest is
 * filtered by DebugLevel and needs "ed nt!Kd_IHVVIDEO_Mask 0xf". The
 * format must be a string literal. */
/* Every message up to INFO is also kept in a small buffer that
 * Gma9LogFlush() writes to HKLM\SYSTEM\CurrentControlSet\Services\
 * gma9kmd\LastLog, so the log can be read with regedit (gma9_log.c). */
VOID Gma9LogRecord(ULONG lvl, PCSTR fmt, ...);
VOID Gma9LogFlush(VOID);

/* 0.4.0 release: only errors are kept in LastLog (TDR and hang reports).
 * Build with -DGMA9_LOG_RECORD_LEVEL=GMA9_LOG_INFO for the full trace. */
#ifndef GMA9_LOG_RECORD_LEVEL
#define GMA9_LOG_RECORD_LEVEL GMA9_LOG_ERROR
#endif
#define GMA9_LOG(lvl, ...)                                                   \
    do {                                                                    \
        if ((ULONG)(lvl) <= GMA9_LOG_RECORD_LEVEL) {                        \
            Gma9LogRecord((ULONG)(lvl), __VA_ARGS__);                       \
        }                                                                   \
        if ((ULONG)(lvl) < g_Gma9DebugLevel + 1) {                           \
            DbgPrintEx(DPFLTR_IHVVIDEO_ID,                                  \
                       (lvl) == GMA9_LOG_ERROR ? DPFLTR_ERROR_LEVEL         \
                                               : DPFLTR_INFO_LEVEL,         \
                       "gma9: " __VA_ARGS__);                               \
        }                                                                   \
    } while (0)

#define GMA9_ERR(...)   GMA9_LOG(GMA9_LOG_ERROR, __VA_ARGS__)
#define GMA9_WARN(...)  GMA9_LOG(GMA9_LOG_WARN, __VA_ARGS__)
#define GMA9_INFO(...)  GMA9_LOG(GMA9_LOG_INFO, __VA_ARGS__)
#define GMA9_TRACE(...) GMA9_LOG(GMA9_LOG_TRACE, __VA_ARGS__)

/* ------------------------------------------------------------------ */
/* Registers (Gen3, offsets into MMADR / BAR0)                         */
/* ------------------------------------------------------------------ */

/* Fence (tiling) registers: 8 x 32-bit at 0x2000 on 915. We never tile. */
#define GMA9_FENCE_REG(i)       (0x2000 + (i) * 4)

/* GTT control. Set up by the VBIOS. A render reset through GDRST clears
 * it on gen3 (Linux intel_enable_gtt() rewrites it after every reset), so
 * the value read at start is put back after a reset. */
#define GMA9_PGETBL_CTL         0x2020
#define   GMA9_PGETBL_ENABLED   (1u << 0)
#define GMA9_PGTBL_ER           0x2024      /* page table error, W1C */

/* Render ring (PRB0) */
#define GMA9_MI_MODE            0x209c
#define GMA9_STOP_RING          (1u << 8)
#define GMA9_PRB0_TAIL          0x2030
#define GMA9_PRB0_HEAD          0x2034
#define GMA9_PRB0_START         0x2038
#define GMA9_PRB0_CTL           0x203c
#define   GMA9_RING_TAIL_MASK   0x001ffff8u
#define   GMA9_RING_HEAD_MASK   0x001ffffcu
#define   GMA9_RING_NR_PAGES    0x001ff000u
#define   GMA9_RING_VALID       (1u << 0)

/* Hardware status page. On 915 this takes a *physical* address
 * (G33 and later take a GTT address). */
#define GMA9_HWS_PGA            0x2080

/* Error registers (for CollectDbgInfo) */
#define GMA9_IPEIR              0x2088
#define GMA9_IPEHR              0x208c
#define GMA9_INSTDONE           0x2090
#define GMA9_EIR                0x20b0
#define GMA9_EMR                0x20b4
#define GMA9_ESR                0x20b8
#define GMA9_ACTHD              0x20c8

/* Interrupt registers (32 bit on Gen3) */
#define GMA9_IER                0x20a0
#define GMA9_IIR                0x20a4
#define GMA9_IMR                0x20a8
#define GMA9_ISR                0x20ac
#define   GMA9_IRQ_ASLE             (1u << 0)
#define   GMA9_IRQ_USER             (1u << 1)
#define   GMA9_IRQ_PIPE_B_EVENT     (1u << 4)
#define   GMA9_IRQ_PIPE_B_VBLANK    (1u << 5)
#define   GMA9_IRQ_PIPE_A_EVENT     (1u << 6)
#define   GMA9_IRQ_PIPE_A_VBLANK    (1u << 7)
#define   GMA9_IRQ_CMD_PARSER_ERROR (1u << 15)

/* Pipe timing (pipe B = +0x1000) */
#define GMA9_PIPE_OFS(pipe)     ((pipe) ? 0x1000u : 0u)
#define GMA9_HTOTAL(p)          (0x60000 + GMA9_PIPE_OFS(p))
#define GMA9_HBLANK(p)          (0x60004 + GMA9_PIPE_OFS(p))
#define GMA9_HSYNC(p)           (0x60008 + GMA9_PIPE_OFS(p))
#define GMA9_VTOTAL(p)          (0x6000c + GMA9_PIPE_OFS(p))
#define GMA9_VBLANK(p)          (0x60010 + GMA9_PIPE_OFS(p))
#define GMA9_VSYNC(p)           (0x60014 + GMA9_PIPE_OFS(p))
#define GMA9_PIPESRC(p)         (0x6001c + GMA9_PIPE_OFS(p))

/* DPLLs. Only written back from a snapshot after a GPU reset. */
#define GMA9_DPLL(p)            ((p) ? 0x6018u : 0x6014u)
#define   GMA9_DPLL_VCO_ENABLE  (1u << 31)
#define GMA9_FP0(p)             ((p) ? 0x6048u : 0x6040u)
#define GMA9_FP1(p)             ((p) ? 0x604cu : 0x6044u)

/* Outputs */
#define GMA9_ADPA               0x61100     /* analog VGA port */
#define   GMA9_ADPA_ENABLE      (1u << 31)
#define   GMA9_ADPA_PIPE_B      (1u << 30)
#define GMA9_LVDS               0x61180
#define   GMA9_LVDS_ENABLE      (1u << 31)
#define   GMA9_LVDS_PIPE_B      (1u << 30)
#define GMA9_PP_STATUS          0x61200
#define   GMA9_PP_ON            (1u << 31)
#define GMA9_PP_CONTROL         0x61204
#define GMA9_PP_ON_DELAYS       0x61208
#define GMA9_PP_OFF_DELAYS      0x6120c
#define GMA9_PP_DIVISOR         0x61210
#define GMA9_BLC_PWM_CTL        0x61254     /* backlight PWM */
#define GMA9_DSPARB             0x70030     /* display FIFO split */
#define GMA9_FW_BLC             0x20d8      /* FIFO watermarks */
#define GMA9_FW_BLC2            0x20dc

/* Panel fitter (pipe B only on 915GM). TODO(hw-verify): bit layout taken
 * from the pre-965 layout used by Linux (i9xx_pfit). */
#define GMA9_PFIT_CONTROL       0x61230
#define   GMA9_PFIT_ENABLE      (1u << 31)
#define   GMA9_PFIT_VERT_INTERP_BILINEAR  (1u << 10)
#define   GMA9_PFIT_VERT_AUTO_SCALE       (1u << 9)
#define   GMA9_PFIT_HORIZ_INTERP_BILINEAR (1u << 6)
#define   GMA9_PFIT_HORIZ_AUTO_SCALE      (1u << 5)
#define GMA9_PFIT_PGM_RATIOS    0x61234
#define GMA9_PFIT_AUTO_RATIOS   0x61238

/* Pipe config / status */
#define GMA9_PIPEDSL(p)         ((p) ? 0x71000u : 0x70000u)
#define   GMA9_DSL_LINEMASK     0x00000fffu
#define GMA9_PIPECONF(p)        ((p) ? 0x71008u : 0x70008u)
#define   GMA9_PIPECONF_ENABLE  (1u << 31)
#define   GMA9_PIPECONF_DOUBLE_WIDE (1u << 30) /* pre-965 */
#define GMA9_PIPESTAT(p)        ((p) ? 0x71024u : 0x70024u)
#define   GMA9_PIPESTAT_FIFO_UNDERRUN     (1u << 31)   /* W1C */
#define   GMA9_PIPESTAT_VBLANK_ENABLE     (1u << 17)
#define   GMA9_PIPESTAT_VBLANK_STATUS     (1u << 1)    /* W1C */
#define   GMA9_PIPESTAT_ENABLE_MASK       0x7fff0000u
#define   GMA9_PIPESTAT_STATUS_MASK       0x8000ffffu

/* Display planes (plane A = 0x70180, plane B = 0x71180). On Gen2/3 a
 * plane can be routed to either pipe; prefer the firmware routing. */
#define GMA9_PLANE_OFS(pl)      ((pl) ? 0x1000u : 0u)
#define GMA9_DSPCNTR(pl)        (0x70180 + GMA9_PLANE_OFS(pl))
#define   GMA9_DSPCNTR_ENABLE       (1u << 31)
#define   GMA9_DSPCNTR_GAMMA        (1u << 30)
#define   GMA9_DSPCNTR_FMT_MASK     (0xfu << 26)
#define   GMA9_DSPCNTR_FMT_8BPP     (0x2u << 26)
#define   GMA9_DSPCNTR_FMT_BGRX555  (0x3u << 26)
#define   GMA9_DSPCNTR_FMT_BGRX565  (0x5u << 26)
#define   GMA9_DSPCNTR_FMT_BGRX888  (0x6u << 26)
#define   GMA9_DSPCNTR_PIPE_B       (1u << 24)
#define GMA9_DSPADDR(pl)        (0x70184 + GMA9_PLANE_OFS(pl))  /* write arms the update */
#define GMA9_DSPSTRIDE(pl)      (0x70188 + GMA9_PLANE_OFS(pl))
#define GMA9_DSPPOS(pl)         (0x7018c + GMA9_PLANE_OFS(pl))
#define GMA9_DSPSIZE(pl)        (0x70190 + GMA9_PLANE_OFS(pl))

/* Hardware cursor (unused: 915 needs a physical cursor address) */
#define GMA9_CURCNTR(p)         ((p) ? 0x700c0u : 0x70080u)

/* VGA plane */
#define GMA9_VGACNTR            0x71400
#define   GMA9_VGA_DISP_DISABLE (1u << 31)

/* PCI config space of the graphics function */
#define GMA9_PCI_GDRST          0xc0        /* render reset (byte) */
#define   GMA9_GDRST_ENABLE     (1u << 0)
#define   GMA9_GDRST_STATUS     (1u << 1)

/* ------------------------------------------------------------------ */
/* Command encodings                                                   */
/* ------------------------------------------------------------------ */
#define GMA9_MI(op, flags)          (((ULONG)(op) << 23) | (ULONG)(flags))
#define GMA9_MI_NOOP                GMA9_MI(0x00, 0)
#define GMA9_MI_USER_INTERRUPT      GMA9_MI(0x02, 0)
#define GMA9_MI_WAIT_FOR_EVENT      GMA9_MI(0x03, 0)
#define GMA9_MI_FLUSH               GMA9_MI(0x04, 0)
#define   GMA9_MI_READ_FLUSH        (1u << 0)   /* invalidate map/texture cache */
#define   GMA9_MI_NO_WRITE_FLUSH    (1u << 2)
#define GMA9_MI_BATCH_BUFFER_END    GMA9_MI(0x0a, 0)
#define GMA9_MI_STORE_DWORD_INDEX   GMA9_MI(0x21, 1)
#define GMA9_MI_BATCH_BUFFER_START  GMA9_MI(0x31, 0)
#define   GMA9_MI_BATCH_GTT         (2u << 6)
#define   GMA9_MI_BATCH_NON_SECURE  (1u << 0)   /* in the address dword */

#define GMA9_MI_OPCODE(dw)          (((dw) >> 23) & 0x3f)

#define GMA9_CMD_TYPE(dw)           ((dw) >> 29)
#define GMA9_CMD_TYPE_MI            0
#define GMA9_CMD_TYPE_2D            2
#define GMA9_CMD_TYPE_3D            3

#define GMA9_XY_COLOR_BLT           ((2u << 29) | (0x50u << 22) | 4)
#define GMA9_XY_SRC_COPY_BLT        ((2u << 29) | (0x53u << 22) | 6)
#define   GMA9_XY_BLT_WRITE_ALPHA   (1u << 21)
#define   GMA9_XY_BLT_WRITE_RGB     (1u << 20)
#define GMA9_BR13_8BPP              0u
#define GMA9_BR13_565               (1u << 24)
#define GMA9_BR13_8888              ((1u << 24) | (1u << 25))
#define GMA9_ROP_SRCCOPY            (0xccu << 16)
#define GMA9_ROP_PATCOPY            (0xf0u << 16)
#define GMA9_BLT_MAX_PITCH          32767u
#define GMA9_BLT_MAX_COORD          32767u

/* Hardware status page dword indices */
#define GMA9_HWS_SCRATCH_INDEX      0x22
#define GMA9_HWS_FENCE_INDEX        0x20
#define GMA9_HWS_PREEMPT_INDEX      0x21

/* ------------------------------------------------------------------ */
/* GTT / aperture layout                                               */
/* ------------------------------------------------------------------ */
#define GMA9_PAGE_SIZE              4096u
#define GMA9_PTE_VALID              0x1u
#define GMA9_PTE(phys)              (((ULONG)(phys) & 0xfffff000u) | GMA9_PTE_VALID)

/* Top of the aperture is reserved for the KMD:
 *   +0          ring buffer (GMA9_RING_SIZE)
 *   +1 MB       paging window (GMA9_WINDOW_PAGES pages)
 */
#define GMA9_RESERVED_TAIL          (8u * 1024 * 1024)
#define GMA9_RING_SIZE              (128u * 1024)
/* 192 pixels x 4 bytes x 1024 rows, between ring and paging window. */
#define GMA9_CURSOR_BYTES           (64u * 64 * 4)
#define GMA9_STRETCH_OFFSET         GMA9_RING_SIZE
#define GMA9_STRETCH_SIZE           (768u * 1024)
#define GMA9_WINDOW_OFFSET          (1u * 1024 * 1024)
#define GMA9_MAX_FIRMWARE_MAPPING   (64u * 1024 * 1024)
#define GMA9_WINDOW_PAGES           1024u          /* 4 MB */
#define GMA9_WINDOW_CHUNK_PAGES     64u            /* fence-tracking granularity */
#define GMA9_WINDOW_CHUNKS          (GMA9_WINDOW_PAGES / GMA9_WINDOW_CHUNK_PAGES)

#define GMA9_DEFAULT_LOCAL_MB       32u
#define GMA9_MIN_LOCAL_MB           8u
#define GMA9_MAX_LOCAL_MB           128u

#define GMA9_PAGING_BUFFER_SIZE     (64u * 1024)

/* ------------------------------------------------------------------ */
/* Structures                                                          */
/* ------------------------------------------------------------------ */
#define GMA9_MAX_MODES              8
#define GMA9_NUM_SOURCES            1
#define GMA9_MAX_CHILDREN           2
#define GMA9_CRT_ID                 1
#define GMA9_TARGET_ID              0
#define GMA9_SOURCE_ID              0

typedef enum _GMA9_OUTPUT {
    GMA9_OUTPUT_NONE = 0,
    GMA9_OUTPUT_LVDS,
    GMA9_OUTPUT_VGA,
} GMA9_OUTPUT;

typedef struct _GMA9_TIMING {
    ULONG HActive, HTotal, HBlankStart, HBlankEnd, HSyncStart, HSyncEnd;
    ULONG VActive, VTotal, VBlankStart, VBlankEnd, VSyncStart, VSyncEnd;
    ULONG RefreshNum;           /* Hz = RefreshNum / RefreshDen */
    ULONG RefreshDen;
} GMA9_TIMING;

typedef struct _GMA9_MODE {
    ULONG Width;                /* source (desktop) size */
    ULONG Height;
    BOOLEAN Scaled;             /* needs the panel fitter */
} GMA9_MODE;

/* Display registers as the firmware left them, restored on stop/reset */
typedef struct _GMA9_SAVED_PLANE {
    ULONG Cntr;
    ULONG Addr;
    ULONG Stride;
    ULONG Pos;
    ULONG Size;
} GMA9_SAVED_PLANE;

/* Display registers snapshotted before a GPU reset. On 915/945 a GDRST
 * render reset may also reset the display engine (Linux marks these parts
 * gpu_reset_clobbers_display), so anything that changed is written back,
 * in the order of the old i915_restore_display(). */
#define GMA9_HANG_DWORDS 32
#define GMA9_RESET_DISPLAY_REGS 40
typedef struct _GMA9_RESET_DISPLAY {
    ULONG Count;
    ULONG Reg[GMA9_RESET_DISPLAY_REGS];
    ULONG Val[GMA9_RESET_DISPLAY_REGS];
} GMA9_RESET_DISPLAY;

typedef struct _GMA9_SAVED_DISPLAY {
    BOOLEAN          Valid;
    ULONG            PipeSrc;
    ULONG            PfitControl;
    ULONG            PfitPgmRatios;
    ULONG            VgaCntr;
    UCHAR            Sr01;
    GMA9_SAVED_PLANE Plane[2];
} GMA9_SAVED_DISPLAY;

typedef struct _GMA9_WINDOW_CHUNK {
    ULONG   Fence;              /* fence of the paging buffer that used it */
    BOOLEAN InUse;              /* used by a paging buffer ... */
    BOOLEAN Submitted;          /* ... which has been submitted (Fence valid) */
} GMA9_WINDOW_CHUNK;

typedef struct _GMA9_ADAPTER {
    ULONG               Magic;
    PDEVICE_OBJECT      Pdo;
    DXGKRNL_INTERFACE   Dxgk;
    DXGK_START_INFO     StartInfo;
    DXGK_DEVICE_INFO    DeviceInfo;
    BOOLEAN             Started;

    /* PCI */
    USHORT              VendorId;
    USHORT              DeviceId;
    UCHAR               RevisionId;

    /* BARs */
    PHYSICAL_ADDRESS    MmioPhys;
    ULONG               MmioLength;
    volatile UCHAR     *Mmio;
    PHYSICAL_ADDRESS    GttPhys;
    ULONG               GttLength;
    volatile ULONG     *Gtt;
    PHYSICAL_ADDRESS    AperturePhys;
    ULONG               ApertureSize;   /* usable bytes (<= GTT coverage) */
    ULONG               NumGttEntries;

    /* Aperture layout (all offsets are GPU/GTT addresses).
     * [0, FirmwareSize)        firmware's stolen-memory mapping, kept as is
     * [LocalBase, +LocalSize)  segment 1
     * [ApertureSegBase, ...)   segment 2
     * [ReservedBase, end)      ring, paging window */
    ULONG               FirmwareSize;
    ULONG               LocalBase;
    ULONG               LocalSize;
    ULONG               ApertureSegBase;/* segment 2 */
    ULONG               ApertureSegSize;
    ULONG               ReservedBase;   /* KMD-owned tail */
    ULONG               RingGpu;
    ULONG               WindowGpu;

    /* Memory owned by the KMD */
    PUCHAR              CursorVa;
    ULONG               CursorPhys, CursorSlot;
    LONG                CursorX, CursorY;
    BOOLEAN             CursorRequested, CursorValid, CursorVisible;
    PMDL                StretchMdl;
    PMDL                LocalMdl;
    PMDL                ScratchMdl;
    ULONG               ScratchPte;
    PMDL                RingMdl;
    volatile ULONG     *RingVa;
    volatile ULONG     *HwsVa;
    PHYSICAL_ADDRESS    HwsPhys;
    PULONG              SavedGtt;       /* firmware PTEs we overwrote */
    ULONG               SavedGttCount;

    /* Ring state. RingTail/LastSubmittedFence: under RingLock (submit and
     * preempt run at DISPATCH_LEVEL). LastCompletedFence and the preempt
     * fields are owned by the ISR. */
    KSPIN_LOCK          RingLock;
    ULONG               RingTail;       /* bytes */
    ULONG               LastSubmittedFence;
    volatile ULONG      LastCompletedFence;
    ULONG               LastPreemptFence;
    ULONG               PendingPreemptFence;
    BOOLEAN             RingHung;

    /* Paging window, under WindowLock */
    KSPIN_LOCK          WindowLock;
    GMA9_WINDOW_CHUNK   Window[GMA9_WINDOW_CHUNKS];
    ULONG               WindowCursor;
    /* Paging buffers holding GPU work: built vs submitted (CPU-side GTT
     * updates wait until both match and the GPU is idle). */
    volatile LONG       PagingBuilt;
    volatile LONG       PagingSubmitted;
    PULONG              ApertureShadow; /* segment 2 PTEs, rewritten on resume */

    /* Display */
    GMA9_OUTPUT         Output;
    ULONG               Pipe;           /* 0 = A, 1 = B */
    ULONG               Plane;          /* plane selected for the active pipe */
    GMA9_TIMING         Native;
    GMA9_MODE           Modes[GMA9_MAX_MODES];
    ULONG               NumModes;
    GMA9_SAVED_DISPLAY  Saved;
    ULONG               FirmwareRgb[256], GammaRgb[256];
    BOOLEAN             GammaSaved;
    BOOLEAN             TakenOver;      /* firmware console replaced */
    BOOLEAN             PipeReconfigured; /* we changed PIPESRC/PFIT */
    BOOLEAN             SourceVisible;
    BOOLEAN             PlaneEnabled;
    ULONG               CurWidth;       /* committed source mode */
    ULONG               CurHeight;
    ULONG               CurStride;
    ULONG               CurFormatBits;  /* GMA9_DSPCNTR_FMT_* */
    ULONG               CurAddress;     /* last programmed DSPADDR */
    ULONG               ScanoutAddress; /* latched (reported at vsync) */
    BOOLEAN             FlipPending;
    BOOLEAN             FlipArmedLate;  /* DSPADDR written inside vblank */
    BOOLEAN             VsyncRequested; /* by dxgkrnl ControlInterrupt */
    ULONG               PipeStatEnable; /* enable bits we keep in PIPESTAT */

    /* Registry */
    ULONG               Enable3D;
    ULONG               LocalMemoryMB;
    ULONG               ScaledModes;
    ULONG               ChildHpd;       /* bring-up override, 0xffffffff = default */
    ULONG               ChildVot;       /* bring-up override, 0xffffffff = default */
    ULONG               ChildAcpi;      /* bring-up override, 0xffffffff = default */
    ULONG               ChildCount;     /* bring-up: children reported */
    ULONG               IrqAtStart;     /* bring-up: unmask IRQs in StartDevice */
    BOOLEAN             IrqEnabled;
    ULONG               AcpiPanelUid;   /* _DOD entry for the panel, 0 if none */
    ULONG               AcpiCrtUid;     /* _DOD entry for the VGA port, 0 if none */

    /* Power */
    DEVICE_POWER_STATE  PowerState;

    /* Boot trace: counters are sampled independently. */
    PUCHAR TraceLocal;
    KEVENT TraceStop;
    volatile ULONG TraceVblankAddr, TraceVblankCtl, TraceVblankStride;
    volatile ULONG TraceCopyFence, TraceCopySrc, TraceCopyDst, TraceCopyPitch;
    volatile LONG TraceCopySeq;
    volatile ULONG TraceSourceLit, TraceMismatch;
    volatile ULONG TraceLit, TraceDiff, TraceBltSrc, TraceBltDst;
    volatile LONG TracePresentPatch;
    volatile LONG TraceUmdInfo, TraceCtx3D, TraceBatch3D, TraceRejected, TraceDrawBatches, TracePresent3D, TraceFlip3D;
    volatile ULONG TraceBadCmd;
    volatile LONG TracePreReady, TracePreDeferred;
    volatile ULONG TracePreSrc, TracePreDst;
    ULONG FirstTimeout[16];
    volatile ULONG TraceRescue, TraceNotify;
    HANDLE TraceThread;
    volatile LONG TraceMap, TraceUnmap, TraceDevice, TraceContext, TraceSubmit;
    volatile LONG TraceCommit, TraceAddress, TraceFlip;
    volatile ULONG TraceCommitStatus, TraceSegment;
    volatile ULONG TraceControl, TraceAddressReg, TraceSync;
    volatile ULONG TraceEir, TraceIpehr, TraceMiMode, TraceFailFence;
    volatile ULONG TraceHead, TraceFence, TraceLastOp;

    /* Stats */
    ULONG               Interrupts;
    ULONG               Vblanks;
    ULONG               Hangs;

    /* 0.3.6: hang capture and reset recovery */
    ULONG SavedPgetblCtl;           /* PGETBL_CTL as the VBIOS left it */
    ULONG HangActhd, HangPte, HangPgtblEr, HangEsr, HangEir, HangInstdone;
    ULONG HangWindowGpu;            /* GPU address of HangBatch[0] */
    ULONG HangBatch[GMA9_HANG_DWORDS];
    ULONG HangWindowValid;
    ULONG ResetPgetblBefore, ResetPgetblAfter, ResetDisplayWrites;
    GMA9_RESET_DISPLAY ResetDisplay;
    BOOLEAN Quarantine3D;           /* a GPU hang happened with 3D in use */
    volatile LONG TraceAddrRejects; /* SetVidPnSourceAddress refusals */
    volatile ULONG TraceAddrReject, TraceAddrRejectSeg;
    volatile ULONG TraceDescNum, TraceDescDen, TraceModeNum, TraceModeDen;
    volatile ULONG TracePresentRet, TracePresentFlags, TracePresentDma;
} GMA9_ADAPTER, *PGMA9_ADAPTER;

VOID Gma9TraceStart(PGMA9_ADAPTER a);
VOID Gma9TraceStop(PGMA9_ADAPTER a);
VOID Gma9LogSnapshot(VOID);

#define GMA9_ADAPTER_MAGIC      0x41394d47u /* 'GM9A' */

typedef struct _GMA9_ALLOCATION {
    ULONG           Magic;
    GMA9_ALLOCINFO  Info;           /* validated copy of the UMD's data */
    ULONG           Pitch;
    ULONG           Size;
    ULONG           Bpp;
} GMA9_ALLOCATION, *PGMA9_ALLOCATION;

#define GMA9_ALLOCATION_MAGIC   0x4c394d47u /* 'GM9L' */

typedef struct _GMA9_DEVICE {
    ULONG           Magic;
    PGMA9_ADAPTER   Adapter;
    HANDLE          hRtDevice;
    DXGK_CREATEDEVICEFLAGS Flags;
} GMA9_DEVICE, *PGMA9_DEVICE;

#define GMA9_DEVICE_MAGIC       0x44394d47u /* 'GM9D' */

typedef struct _GMA9_OPENED_ALLOCATION {
    ULONG               Magic;
    PGMA9_ALLOCATION    Allocation;
    PGMA9_DEVICE        Device;
} GMA9_OPENED_ALLOCATION, *PGMA9_OPENED_ALLOCATION;

#define GMA9_OPENED_MAGIC       0x4f394d47u /* 'GM9O' */

typedef struct _GMA9_CONTEXT {
    ULONG           Magic;
    PGMA9_DEVICE    Device;
    UINT            NodeOrdinal;
    DXGK_CREATECONTEXTFLAGS RtFlags;
    ULONG           Flags;          /* GMA9_CONTEXT_FLAG_* */
} GMA9_CONTEXT, *PGMA9_CONTEXT;

#define GMA9_CONTEXT_MAGIC      0x43394d47u /* 'GM9C' */

/* ------------------------------------------------------------------ */
/* Register access                                                     */
/* ------------------------------------------------------------------ */
__forceinline ULONG Gma9Read(PGMA9_ADAPTER a, ULONG reg)
{
    return READ_REGISTER_ULONG((PULONG)(a->Mmio + reg));
}

__forceinline VOID Gma9Write(PGMA9_ADAPTER a, ULONG reg, ULONG val)
{
    WRITE_REGISTER_ULONG((PULONG)(a->Mmio + reg), val);
}

/* Non-paged pool. ExAllocatePoolWithTag is the only allocator on Win7;
 * newer WDK headers mark it deprecated, hence the pragmas. */
#ifdef __clang__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#endif
#pragma warning(push)
#pragma warning(disable: 4996)
__forceinline PVOID Gma9AllocNonPaged(SIZE_T bytes)
{
    PVOID p = ExAllocatePoolWithTag(NonPagedPool, bytes, GMA9_POOL_TAG);
    if (p != NULL) {
        RtlZeroMemory(p, bytes);
    }
    return p;
}
#pragma warning(pop)
#ifdef __clang__
#pragma clang diagnostic pop
#endif

__forceinline VOID Gma9Free(PVOID p)
{
    ExFreePoolWithTag(p, GMA9_POOL_TAG);
}

/* Write barrier for write-combined ring/aperture memory before an MMIO
 * doorbell. KeMemoryBarrier is a locked operation on x86, which drains
 * the WC buffers. */
#define GMA9_WMB()  KeMemoryBarrier()

/* ------------------------------------------------------------------ */
/* Cross-file functions                                                */
/* ------------------------------------------------------------------ */

/* gma9_main.c */
NTSTATUS Gma9ReadRegistryDword(PGMA9_ADAPTER a, PCWSTR name, ULONG *value);

/* gma9_hw.c */
NTSTATUS Gma9HwMapResources(PGMA9_ADAPTER a);
VOID     Gma9HwUnmapResources(PGMA9_ADAPTER a);
NTSTATUS Gma9HwInitMemory(PGMA9_ADAPTER a);
VOID     Gma9HwFreeMemory(PGMA9_ADAPTER a);
VOID     Gma9RestoreApertureShadow(PGMA9_ADAPTER a);
VOID     Gma9HwBindLocal(PGMA9_ADAPTER a);
VOID     Gma9HwRestoreGtt(PGMA9_ADAPTER a);
VOID     Gma9GttWrite(PGMA9_ADAPTER a, ULONG gpuAddr, ULONG pte);
VOID     Gma9GttFlush(PGMA9_ADAPTER a);
NTSTATUS Gma9HwInitRing(PGMA9_ADAPTER a);
VOID     Gma9HwStopRing(PGMA9_ADAPTER a);
VOID     Gma9HwEnableInterrupts(PGMA9_ADAPTER a);
VOID     Gma9HwDisableInterrupts(PGMA9_ADAPTER a);
VOID     Gma9HwUpdatePipeStat(PGMA9_ADAPTER a);
BOOLEAN  Gma9HwWaitIdle(PGMA9_ADAPTER a, ULONG timeoutMs);
ULONG    Gma9HwCompletedFence(PGMA9_ADAPTER a);
VOID     Gma9StallMs(ULONG ms);
NTSTATUS Gma9HwResetGpu(PGMA9_ADAPTER a);
BOOLEAN  Gma9HwRestoreGttControl(PGMA9_ADAPTER a);

DXGKDDI_INTERRUPT_ROUTINE       Gma9InterruptRoutine;
DXGKDDI_DPC_ROUTINE             Gma9DpcRoutine;
DXGKDDI_SUBMITCOMMAND           Gma9SubmitCommand;
DXGKDDI_PREEMPTCOMMAND          Gma9PreemptCommand;
DXGKDDI_QUERYCURRENTFENCE       Gma9QueryCurrentFence;
DXGKDDI_RESETFROMTIMEOUT        Gma9ResetFromTimeout;
DXGKDDI_RESTARTFROMTIMEOUT      Gma9RestartFromTimeout;
DXGKDDI_COLLECTDBGINFO          Gma9CollectDbgInfo;
DXGKDDI_CONTROLINTERRUPT        Gma9ControlInterrupt;
DXGKDDI_GETSCANLINE             Gma9GetScanLine;

/* gma9_display.c */
NTSTATUS Gma9DisplayInit(PGMA9_ADAPTER a);
VOID     Gma9DisplayRestore(PGMA9_ADAPTER a, BOOLEAN canWait);
VOID     Gma9DisplayProgramPlane(PGMA9_ADAPTER a);
VOID     Gma9DisplaySaveForReset(PGMA9_ADAPTER a);
VOID     Gma9ModeRefresh(PGMA9_ADAPTER a, ULONG *num, ULONG *den);
ULONG    Gma9DisplayRestoreAfterReset(PGMA9_ADAPTER a);
VOID     Gma9CursorUpdate(PGMA9_ADAPTER a, BOOLEAN disable);
BOOLEAN  Gma9DisplayResume(PGMA9_ADAPTER a);

DXGKDDI_QUERY_CHILD_RELATIONS       Gma9QueryChildRelations;
DXGKDDI_QUERY_CHILD_STATUS          Gma9QueryChildStatus;
DXGKDDI_QUERY_DEVICE_DESCRIPTOR     Gma9QueryDeviceDescriptor;
DXGKDDI_ISSUPPORTEDVIDPN            Gma9IsSupportedVidPn;
DXGKDDI_RECOMMENDFUNCTIONALVIDPN    Gma9RecommendFunctionalVidPn;
DXGKDDI_ENUMVIDPNCOFUNCMODALITY     Gma9EnumVidPnCofuncModality;
DXGKDDI_SETVIDPNSOURCEADDRESS       Gma9SetVidPnSourceAddress;
DXGKDDI_SETVIDPNSOURCEVISIBILITY    Gma9SetVidPnSourceVisibility;
DXGKDDI_COMMITVIDPN                 Gma9CommitVidPn;
DXGKDDI_UPDATEACTIVEVIDPNPRESENTPATH Gma9UpdateActiveVidPnPresentPath;
DXGKDDI_RECOMMENDMONITORMODES       Gma9RecommendMonitorModes;
DXGKDDI_RECOMMENDVIDPNTOPOLOGY      Gma9RecommendVidPnTopology;
DXGKDDI_QUERYVIDPNHWCAPABILITY      Gma9QueryVidPnHWCapability;
DXGKDDI_SETPALETTE                  Gma9SetPalette;
DXGKDDI_SETPOINTERPOSITION          Gma9SetPointerPosition;
DXGKDDI_SETPOINTERSHAPE             Gma9SetPointerShape;

/* gma9_memory.c */
ULONG    Gma9FormatBpp(D3DDDIFORMAT fmt);
ULONG    Gma9ComputePitch(ULONG width, ULONG bpp, D3DDDIFORMAT fmt);
PGMA9_ALLOCATION Gma9AllocationFromListEntry(const DXGK_ALLOCATIONLIST *e);

DXGKDDI_CREATEALLOCATION            Gma9CreateAllocation;
DXGKDDI_DESTROYALLOCATION           Gma9DestroyAllocation;
DXGKDDI_DESCRIBEALLOCATION          Gma9DescribeAllocation;
DXGKDDI_GETSTANDARDALLOCATIONDRIVERDATA Gma9GetStandardAllocationDriverData;
DXGKDDI_OPENALLOCATIONINFO          Gma9OpenAllocation;
DXGKDDI_CLOSEALLOCATION             Gma9CloseAllocation;
DXGKDDI_BUILDPAGINGBUFFER           Gma9BuildPagingBuffer;
VOID     Gma9WindowOnPagingSubmit(PGMA9_ADAPTER a, ULONG fence, const VOID *priv, UINT privSize);
VOID     Gma9WindowReset(PGMA9_ADAPTER a);

/* gma9_render.c */
DXGKDDI_CREATEDEVICE                Gma9CreateDevice;
DXGKDDI_DESTROYDEVICE               Gma9DestroyDevice;
DXGKDDI_CREATECONTEXT               Gma9CreateContext;
DXGKDDI_DESTROYCONTEXT              Gma9DestroyContext;
DXGKDDI_RENDER                      Gma9Render;
DXGKDDI_PATCH                       Gma9Patch;
DXGKDDI_PRESENT                     Gma9Present;

/* Emit helpers shared by present and paging (gma9_render.c). They
 * return the number of dwords written, or 0 if 'room' is too small. */
ULONG Gma9EmitColorBlt(ULONG *cs, ULONG room, ULONG dstAddr, ULONG pitch,
                       ULONG br13Depth, ULONG x1, ULONG y1, ULONG x2, ULONG y2,
                       ULONG color);
ULONG Gma9EmitCopyBlt(ULONG *cs, ULONG room, ULONG dstAddr, ULONG dstPitch,
                      ULONG srcAddr, ULONG srcPitch, ULONG br13Depth,
                      ULONG dx, ULONG dy, ULONG sx, ULONG sy, ULONG w, ULONG h);
ULONG Gma9EmitTail(ULONG *cs, ULONG room, ULONG usedDwords);

#endif /* GMA9KMD_H */
