/*
 * gma9info.exe - prints what the gma9 kernel driver reports through its
 * escape interface: adapter info and live counters (fences, interrupts,
 * vblanks, ring head/tail, hangs). Useful during bring-up to see whether
 * the GPU is executing anything at all.
 *
 *   gma9info          one snapshot
 *   gma9info -w       refresh every second until Ctrl+C
 *
 * Build (WDK 7.1 x86 build environment):  see SOURCES in this folder.
 * Copyright (c) 2026 the gma9 authors. MIT license.
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>
/* d3dkmthk.h needs NTSTATUS, which windows.h does not define in user mode. */
#ifndef _NTDEF_
typedef LONG NTSTATUS;
#endif
#include <d3dkmthk.h>
#include "gma9_shared.h"

typedef NTSTATUS (APIENTRY *PFN_OPENFROMHDC)(D3DKMT_OPENADAPTERFROMHDC *);
typedef NTSTATUS (APIENTRY *PFN_ESCAPE)(CONST D3DKMT_ESCAPE *);
typedef NTSTATUS (APIENTRY *PFN_CLOSE)(CONST D3DKMT_CLOSEADAPTER *);

static PFN_ESCAPE g_Escape;

static NTSTATUS do_escape(D3DKMT_HANDLE hAdapter, GMA9_ESCAPE *e)
{
    D3DKMT_ESCAPE esc;
    memset(&esc, 0, sizeof(esc));
    esc.hAdapter = hAdapter;
    esc.Type = D3DKMT_ESCAPE_DRIVERPRIVATE;
    esc.pPrivateDriverData = e;
    esc.PrivateDriverDataSize = sizeof(*e);
    return g_Escape(&esc);
}

int main(int argc, char **argv)
{
    HMODULE gdi;
    PFN_OPENFROMHDC openFromHdc;
    PFN_CLOSE closeAdapter;
    D3DKMT_OPENADAPTERFROMHDC oa;
    D3DKMT_CLOSEADAPTER ca;
    GMA9_ESCAPE e;
    NTSTATUS st;
    int watch = (argc > 1 && strcmp(argv[1], "-w") == 0);

    gdi = LoadLibraryA("gdi32.dll");
    openFromHdc = (PFN_OPENFROMHDC)GetProcAddress(gdi, "D3DKMTOpenAdapterFromHdc");
    g_Escape = (PFN_ESCAPE)GetProcAddress(gdi, "D3DKMTEscape");
    closeAdapter = (PFN_CLOSE)GetProcAddress(gdi, "D3DKMTCloseAdapter");
    if (!openFromHdc || !g_Escape || !closeAdapter) {
        printf("D3DKMT functions not found (needs Windows Vista or later)\n");
        return 1;
    }

    memset(&oa, 0, sizeof(oa));
    oa.hDc = GetDC(NULL);
    st = openFromHdc(&oa);
    ReleaseDC(NULL, oa.hDc);
    if (st != 0) {
        printf("D3DKMTOpenAdapterFromHdc failed: 0x%08lx\n", (unsigned long)st);
        return 1;
    }

    memset(&e, 0, sizeof(e));
    e.Magic = GMA9_ESCAPE_MAGIC;
    e.Code = GMA9_ESCAPE_GET_INFO;
    st = do_escape(oa.hAdapter, &e);
    if (st != 0) {
        printf("escape failed: 0x%08lx (is the gma9 driver running?)\n", (unsigned long)st);
    } else {
        printf("gma9 driver  version 0x%08x\n", e.u.Info.Version);
        printf("PCI device   8086:%04x rev %u\n", e.u.Info.PciDeviceId, e.u.Info.PciRevision);
        printf("aperture     %u MB\n", e.u.Info.ApertureSize >> 20);
        printf("local seg    %u MB\n", e.u.Info.LocalSegmentSize >> 20);
        printf("aperture seg %u MB\n", e.u.Info.ApertureSegmentSize >> 20);
        printf("3D           %s\n", (e.u.Info.Flags & GMA9_ADAPTER_FLAG_3D_ENABLED) ? "enabled" : "disabled");
    }

    do {
        memset(&e, 0, sizeof(e));
        e.Magic = GMA9_ESCAPE_MAGIC;
        e.Code = GMA9_ESCAPE_GET_STATS;
        st = do_escape(oa.hAdapter, &e);
        if (st != 0) {
            printf("stats escape failed: 0x%08lx\n", (unsigned long)st);
            break;
        }
        printf("fence submitted %u completed %u | irq %u vblank %u | ring head 0x%x tail 0x%x | hangs %u\n",
               e.u.Stats.SubmittedFence, e.u.Stats.CompletedFence, e.u.Stats.Interrupts,
               e.u.Stats.Vblanks, e.u.Stats.RingHead, e.u.Stats.RingTail, e.u.Stats.Hangs);
        printf("umdInfo=%u ctx3D=%u batch3D=%u refused=%u\n",
               e.Arg[0], e.Arg[1], e.Arg[2], e.Arg[3]);
        if (watch)
            Sleep(1000);
    } while (watch);

    ca.hAdapter = oa.hAdapter;
    closeAdapter(&ca);
    return 0;
}
