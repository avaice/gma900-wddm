# gma9umd.dll — D3D9 user-mode display driver (Windows 7 x86)

The user-mode half of the GMA 900/915 WDDM 1.1 driver (see `docs/DESIGN.md`).
It exports `OpenAdapter` and implements the D3D9 DDI at
`D3D_UMD_INTERFACE_VERSION_WIN7`. Win7 DWM reaches it through Direct3D 10level9.

## Build

WDK 7.1.0, "x86 Free Build Environment" for Windows 7, then in this folder:

    build -cZ

`SOURCES` also compiles `..\shader\*.c` (pixel shader translator and vertex
shader interpreter) into the DLL.

## Files

| File | What it does |
|---|---|
| `gma9umd.h` | Internal types: adapter, device, resources, cached hardware state |
| `umd_main.c` | `DllMain`, `OpenAdapter`, `GetCaps` (caps, format table) |
| `umd_device.c` | `CreateDevice`, the DDI function table, queries, small entry points |
| `umd_state.c` | Render/texture-stage/sampler state, shaders, declarations, constants, transforms, lights |
| `umd_resource.c` | Create/Open/Destroy resource, texture layout (i915 rules), Lock/Unlock |
| `umd_cmdbuf.c` | Command buffer, allocation and patch lists, `pfnRenderCb` |
| `umd_emit.c` | Turns D3D state into Gen3 3D state packets, only what changed |
| `umd_draw.c` | CPU vertex processing (VS or fixed function), clipping, culling, inline primitives |
| `umd_blt.c` | Blt, ColorFill, Clear, texture/volume blits, mip generation, Present |

## How it works

* The command buffer holds raw Gen3 commands. Address dwords are written as 0
  with a patch-list entry; the KMD patches them and ends the batch.
* The 915 has no vertex engine. All vertex work runs on the CPU and the
  hardware gets screen-space vertices inline, as in Mesa's i915 driver.
* Vertex and index buffers are kept in system memory, since only the CPU
  reads them.
* Blits use the 2D engine (`XY_SRC_COPY_BLT`, `XY_COLOR_BLT`) when the formats
  allow, and the CPU otherwise.

## Status

Nothing here has run on hardware yet. Comments marked `UNTESTED:` or
`TODO(hw):` point at the places most likely to need fixing once it does.
Not implemented: fog, texture coordinate generation, vertex blending, point
sprites, user clip planes, occlusion queries, patches (N-patches/rect/tri).
