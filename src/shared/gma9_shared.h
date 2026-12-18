/*
 * gma9_shared.h - data shared between the kernel-mode miniport (gma9kmd.sys)
 * and the user-mode D3D9 driver (gma9umd.dll).
 *
 * Hobby WDDM 1.1 driver for Intel 915G/915GM/910GML (GMA 900, "Gen3").
 * Everything in here crosses the user/kernel boundary as "private driver
 * data", so the KMD must treat every field as untrusted and validate it.
 *
 * Copyright (c) 2026 the gma9 authors. MIT license (see LICENSE).
 */
#ifndef GMA9_SHARED_H
#define GMA9_SHARED_H

#define GMA9_PRIVATE_VERSION    0x00010000u

/* PCI IDs (vendor 8086). Function 1 (0x2782/0x2792) is the "secondary"
 * display function; it gets a null service in the INF. */
#define GMA9_PCI_VENDOR_INTEL   0x8086
#define GMA9_PCI_DEVICE_915G    0x2582
#define GMA9_PCI_DEVICE_915GM   0x2592   /* also 915GMS / 910GML */

/* ------------------------------------------------------------------ */
/* Segments reported by the KMD (DXGK_QUERYSEGMENTOUT order, 1-based) */
/* ------------------------------------------------------------------ */
#define GMA9_SEGMENT_LOCAL      1   /* memory segment: pages the KMD owns,
                                       permanently bound in the GTT,
                                       CPU visible through GMADR */
#define GMA9_SEGMENT_APERTURE   2   /* aperture segment: GTT range that
                                       VidMm maps system pages into */
#define GMA9_SEGMENT_COUNT      2

/* ------------------------------------------------------------------ */
/* Adapter info: KMD -> UMD (DXGKQAITYPE_UMDRIVERPRIVATE)              */
/* ------------------------------------------------------------------ */
typedef struct _GMA9_ADAPTER_INFO {
    unsigned int Version;           /* GMA9_PRIVATE_VERSION */
    unsigned int PciDeviceId;
    unsigned int PciRevision;
    unsigned int ApertureSize;      /* bytes of GMADR */
    unsigned int LocalSegmentSize;  /* bytes */
    unsigned int ApertureSegmentSize;
    unsigned int MaxTextureSize;    /* 2048 on Gen3 */
    unsigned int Flags;             /* GMA9_ADAPTER_FLAG_* */
} GMA9_ADAPTER_INFO;

#define GMA9_ADAPTER_FLAG_3D_ENABLED    0x1  /* registry switch "Enable3D" */
#define GMA9_ADAPTER_FLAG_MOBILE        0x2

/* ------------------------------------------------------------------ */
/* Allocation private data: UMD -> KMD (D3DDDI_ALLOCATIONINFO)        */
/* ------------------------------------------------------------------ */
typedef enum _GMA9_ALLOC_TYPE {
    GMA9_ALLOC_UNKNOWN = 0,
    GMA9_ALLOC_PRIMARY,         /* scan-out surface (also flip targets) */
    GMA9_ALLOC_SHADOW,          /* system memory shadow (CDD) */
    GMA9_ALLOC_RENDERTARGET,
    GMA9_ALLOC_DEPTHSTENCIL,
    GMA9_ALLOC_TEXTURE,
    GMA9_ALLOC_VERTEXBUFFER,    /* CPU-only for now (software VS) */
    GMA9_ALLOC_INDEXBUFFER,     /* CPU-only for now */
    GMA9_ALLOC_STAGING,         /* lockable staging / sysmem surfaces */
    GMA9_ALLOC_TYPE_MAX
} GMA9_ALLOC_TYPE;

#define GMA9_ALLOC_FLAG_SHARED      0x0001
#define GMA9_ALLOC_FLAG_CPU_VISIBLE 0x0002
#define GMA9_ALLOC_FLAG_TILED_X     0x0004  /* not used yet: everything linear */
#define GMA9_ALLOC_FLAG_PRIMARY     0x0008
#define GMA9_ALLOC_FLAG_SYSMEM_ONLY 0x0010  /* never needs to be GPU visible */

typedef struct _GMA9_ALLOCINFO {
    unsigned int Version;           /* GMA9_PRIVATE_VERSION */
    unsigned int Type;              /* GMA9_ALLOC_TYPE */
    unsigned int Flags;             /* GMA9_ALLOC_FLAG_* */
    unsigned int Format;            /* D3DDDIFORMAT */
    unsigned int Width;
    unsigned int Height;
    unsigned int Depth;             /* volume textures; 1 otherwise */
    unsigned int MipLevels;
    unsigned int Pitch;             /* bytes, level 0 */
    unsigned int Bpp;               /* bits per pixel (block formats: per block / 16) */
    unsigned int Size;              /* total bytes, all levels/faces */
    unsigned int VidPnSourceId;     /* primaries only */
    unsigned int RefreshRateNum;    /* primaries only */
    unsigned int RefreshRateDen;
    unsigned int Reserved[2];
} GMA9_ALLOCINFO;

/* Layout rules. The KMD does not write private data back to the UMD, so
 * both sides compute pitch and size with these same rules. Everything is
 * linear (untiled) for now. */
#define GMA9_ALIGN(x, a)        (((x) + ((a) - 1)) & ~((a) - 1))
#define GMA9_PITCH_ALIGN        64u     /* bytes; safe for BUF_INFO and MS4 */
#define GMA9_HEIGHT_ALIGN       2u      /* rows; Gen3 render targets span pairs */
#define GMA9_SIZE_ALIGN         4096u   /* allocations are page granular */
#define GMA9_MAX_SURFACE_DIM    2048u
#define GMA9_MAX_PRIMARY_PITCH  8192u   /* DSPSTRIDE limit we allow */

/* Resource-level private data (D3DDDICB_ALLOCATE pPrivateDriverData). */
typedef struct _GMA9_RESOURCEINFO {
    unsigned int Version;
    unsigned int NumAllocations;
} GMA9_RESOURCEINFO;

/* ------------------------------------------------------------------ */
/* Device / context creation private data                              */
/* ------------------------------------------------------------------ */
typedef struct _GMA9_CREATECONTEXT {
    unsigned int Version;
    unsigned int Flags;             /* GMA9_CONTEXT_FLAG_* */
} GMA9_CREATECONTEXT;

#define GMA9_CONTEXT_FLAG_3D        0x1

/* ------------------------------------------------------------------ */
/* Command buffer protocol                                             */
/*                                                                     */
/* The UMD writes raw Gen3 ring commands (MI / 2D BLT / 3D) into the   */
/* WDDM command buffer. Every dword that holds a graphics address is   */
/* written as 0 and gets a D3DDDI_PATCHLOCATIONLIST entry:              */
/*    AllocationIndex  = index into the allocation list                */
/*    AllocationOffset = byte offset inside the allocation (+ low      */
/*                       flag bits that must be preserved, see below)  */
/*    PatchOffset      = byte offset of the dword in the command buffer*/
/* The KMD writes   GpuAddress(allocation) + AllocationOffset   there. */
/* Low bits of an address dword are sometimes flags on Gen3 (e.g.      */
/* MI_BATCH non-secure bit); the UMD folds such bits into              */
/* AllocationOffset, which works because allocations are 4K aligned.   */
/*                                                                     */
/* The KMD (DxgkDdiRender) copies the stream into the DMA buffer,      */
/* rejects privileged MI commands it can recognise, and appends        */
/* MI_FLUSH + MI_BATCH_BUFFER_END. The DMA buffer runs as a non-secure */
/* batch buffer, so the hardware itself refuses privileged commands.   */
/* ------------------------------------------------------------------ */

/* Command-buffer private data (D3DDDICB_RENDER pDmaBufferPrivateData) */
typedef struct _GMA9_DMA_PRIVATE {
    unsigned int Version;
    unsigned int Type;              /* GMA9_DMA_* */
    unsigned int Reserved[2];
} GMA9_DMA_PRIVATE;

#define GMA9_DMA_RENDER     1
#define GMA9_DMA_PRESENT    2   /* written by the KMD in DxgkDdiPresent */
#define GMA9_DMA_PAGING     3   /* written by the KMD in BuildPagingBuffer */

/* Sizes the KMD asks VidMm for (DXGK_DEVICEINFO / CREATECONTEXT) */
#define GMA9_DMA_BUFFER_SIZE        (64 * 1024)
#define GMA9_ALLOCATION_LIST_SIZE   64
#define GMA9_PATCH_LIST_SIZE        512
/* KMD needs this many bytes at the end of every DMA buffer */
#define GMA9_DMA_TAIL_RESERVE       16

/* ------------------------------------------------------------------ */
/* Escapes (D3DDDICB_ESCAPE / DxgkDdiEscape)                           */
/* ------------------------------------------------------------------ */
#define GMA9_ESCAPE_MAGIC   0x39414d47u /* 'GMA9' */

typedef enum _GMA9_ESCAPE_CODE {
    GMA9_ESCAPE_GET_INFO = 1,       /* returns GMA9_ADAPTER_INFO */
    GMA9_ESCAPE_READ_REG = 2,       /* debug builds only */
    GMA9_ESCAPE_GET_STATS = 3,
} GMA9_ESCAPE_CODE;

typedef struct _GMA9_ESCAPE {
    unsigned int Magic;
    unsigned int Code;
    unsigned int Arg[4];
    union {
        GMA9_ADAPTER_INFO Info;
        unsigned int Value;
        struct {
            unsigned int SubmittedFence;
            unsigned int CompletedFence;
            unsigned int Interrupts;
            unsigned int Vblanks;
            unsigned int RingHead;
            unsigned int RingTail;
            unsigned int Hangs;
        } Stats;
    } u;
} GMA9_ESCAPE;

#endif /* GMA9_SHARED_H */
