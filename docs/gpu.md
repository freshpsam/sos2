# GPU acceleration

Pages paint with Skia on the CPU unless a GPU path below is on. Layout and
JavaScript always run on the CPU, which also takes over from a missing or
failed GPU. Only the kernel touches GPU hardware: pages never see MMIO, and
page memory is never mapped for DMA.

| Path | Enable with | The GPU does |
| --- | --- | --- |
| QEMU virtio-gpu | `make run RUN_ARGS='--graphics virtio-gpu'` | 2D display transport |
| QEMU virgl | `make run RUN_ARGS='--graphics virgl'` (needs a host GL display) | Composition from cached page textures; pages' [GPU rasterization](#gpu-rasterization) and [compositing](#gpu-compositing) |
| Nexus 5 Adreno 330 (experimental) | `make fetch`, then `make nexus5` | [GPU rasterization](#gpu-rasterization) and [compositing](#gpu-compositing), frames read back; [WebGL](#webgl) ([details](#nexus-5-adreno)) |
| Redmi 2 Adreno 306 (experimental) | `make fetch`, then `make redmi2` | [WebGL](#webgl) alone ([details](#redmi-2-adreno)) |

## QEMU

The ARM machines' default display is RAMFB; with `--graphics` QEMU adds a
GPU console, and RAMFB takes over if the GPU fails. The driver
(`kernel/virtio_gpu.c`) follows
[virtio 1.2](https://docs.oasis-open.org/virtio/virtio/v1.2/virtio-v1.2.html)
and the [virgl protocol](https://gitlab.freedesktop.org/virgl/virglrenderer/-/blob/main/src/virgl_protocol.h).
Only the boot CPU submits, one command at a time; any failure resets the GPU.

With virgl the kernel composes frames from cached page textures and scrolls
them on the GPU. Scroll and change hints reach the driver with the pixels
they name, at the end of the pass that scales them
(`kernel/protection/page_host.c`).

`SYS_GPU` (`kernel/protection/gpu_client.c`) gives each page its own virgl
context. The kernel picks the ids and attaches each resource only to its
creator's context, so no command stream reaches another page's resources;
budgets cap them per page and in all. It has no cube maps, 3D or array
textures, or multisampling.

## Mesa in pages

`tools/build_native_mesa.py` builds Mesa 26.2.0 (pinned in
`tools/browser/native-mesa.lock.json`, patched by
`tools/browser/patches/mesa-26.2.0-sos2.patch`) as static archives:
surfaceless EGL, OpenGL ES, and the virgl, softpipe (CPU) and, on ARM32,
freedreno (A3xx backend only) drivers. Programs link it with the libdrm shim
in `sdk/drm`, which serves `/dev/dri/renderD128` in user space over
`SYS_GPU`: a virtio-gpu node for virgl, an msm node for the Adrenos.

## GPU rasterization

With virgl and on the Nexus 5, pages paint with Skia's GL backend on Mesa
(`programs/browser/web_gpu.h`). With virgl a page presents a GPU surface
(`USER_GPU_PRESENT`), into which each frame's changed rectangles are copied
beside the side bar, and scrolls on the GPU; on the Nexus 5 its frames are
read back into its pixel buffer. A probe pixel read back every 250 ms
catches a silently failed context; a lost GPU returns the page to the CPU
for good.

On the Nexus 5, GPU painting moves 60 shadowed boxes at 13 frames a second
against 8 on the CPU and speeds up [WebGL](#webgl), but is slightly slower
at canvas drawing and scrolling, and a video loses 9% of its frames: a GPU
page draws it with the rest of the page, as on virgl, not through the
video presenter (`programs/browser/web_main.cpp`).

## GPU compositing

On GPU pages WebKit's TextureMapper (`programs/browser/web_gpu_compositor.h`)
composites the layers with GL, all on the page thread after WebCore's layer
flush. It runs transform, opacity and filter animations itself and draws
masks, filters and 3D transforms, which the CPU compositor flattens. While
a non-normal `mix-blend-mode` is in use, WebCore paints straight into the
page's surface and animates on the page thread instead.

## WebGL

WebGL 1 and 2 run on WebKit's ANGLE, started with a page's first WebGL
context. On the phones ANGLE uses freedreno (OpenGL ES 3.0), or softpipe if
that fails. Everywhere else it uses softpipe (OpenGL ES 3.1), a CPU
interpreter that generates no code, since SOS2's virgl lacks texture types
WebGL needs ([QEMU](#qemu)). SOS2's WebKit files are in
`tools/browser/native-port/Source`, its graphics changes to WebKit in
`tools/browser/patches/wpe-2.54.3-graphics.patch`.

- `GraphicsContextGLSOS2` (`WebCore/platform/graphics/sos2`) keeps one
  ANGLE display per page. The canvas paints into its layer from the frame
  on show, read back, like a 2D canvas: WebGL does not delegate its display
  on SOS2 (`CanvasRenderingContext::delegatesDisplay`). On GPU pages the
  browser makes Skia's context current before its GPU work, and WebGL gives
  it back after each rendering update and readback.
- ANGLE (`ThirdParty/ANGLE/PlatformSOS2.cmake`, built for size) runs on
  Mesa's static EGL, taking SOS2 for Linux without a loader, futexes,
  signals or `uname`; shaders compile on the page thread. ANGLE's own `gl*`
  functions are left out: Skia and TextureMapper call Mesa's.
- WebGL 2 needs 4x multisampling, which SOS2 lacks: ANGLE reports 4
  samples but stores multisampled renderbuffers single-sampled on every
  renderer, so resolves are copies, nothing is smoothed (contexts decline `antialias`) and
  alpha-to-coverage does nothing.

Softpipe's cost is pixel shaders: on x64 under KVM (i9-12900KF) a lit cube
runs at the display's 59 frames a second, WebGL Aquarium (1024x1024, 500
fish) at 1 and three.js's Littlest Tokyo at 0.8. On the phones:

| Frames a second | Lit cube | three.js crate |
| --- | --- | --- |
| Nexus 5, softpipe | 8.5 | 4.8 |
| Nexus 5, A330, GPU-painted page (CPU-painted) | 58 (42) | 54 (33) |
| Redmi 2, A306 | 10.1 | 9.2 |

## Adreno GPU service

Both phones' Adrenos (A3xx) serve pages through one kernel service,
`kernel/protection/gpu_adreno.c`, over each board's driver (interface:
`include/adreno.h`). Mesa's freedreno speaks Linux's msm interface (version
1.5, softpin) to the libdrm shim, which turns it into `SYS_GPU` calls
(`include/user_abi.h`) and splits Mesa's merged submits into jobs of at
most 64 command buffers. Only refused requests of the painting's own
display end GPU painting, not WebGL's. The GPU powers on with a job and off
after 250 ms idle, so it is off in standby, where pages are frozen.

- **Firmware:** linux-firmware's PM4 and PFP microcode (`a330_*`, `a300_*`),
  pinned and checked by `tools/adreno_firmware.py`. `make fetch` puts it in
  `build/nexus5-adreno` and `build/redmi2-adreno`, where the builds look;
  packaging adds it under `/firmware/adreno/`. Without it the phone uses
  only the CPU.
- **Address spaces:** one GPU table per page, switched while the GPU is
  idle. Buffers are uncached kernel pages at the same address in the page
  and its table, each followed by a read-only zero page, as the GPU reads
  ahead. Each table also maps the ring, zeros and the page's command
  copies, read-only. Any page can read the ring, which shows the last jobs'
  command sizes and how many ran.
- **Command checks:** the command processor can write any GPU register, the
  SMMU's too, and CP_PROTECT misses `CP_SET_CONSTANT`'s register form. So
  the ring runs only copies of a job's command buffers (and those they
  call) in memory the page cannot touch, checked by
  `kernel/protection/adreno_check.c`: only the dozen packet forms freedreno
  emits for an A3xx, each exactly as long as its fields say, writing only
  pipeline state (not the draw and event initiators) and a few other
  registers freedreno sets. Register protection is KGSL's for the A3xx.
- **Page switches:** before another page's jobs, the kernel wipes GMEM (tile
  memory, per board below), invalidates the command processor's state,
  clears the query base and zeroes the 512 shared shader constants, each
  load after an HLSQ flush. Shader code (no data) stays; freedreno loads
  its own before drawing.
- **Jobs:** up to four queued per page; the ring holds one page's at a time.
  A job is done when its mark, in a register pages cannot write, comes back
  after the GPU goes idle. NOPs pad the ring's end: the command processor
  can hang on a packet straddling it. A closed buffer is unmapped once the
  jobs submitted before it closed have run, and freed once the jobs then on
  the GPU have run too.
- **Budgets:** 16 pages, 4096 buffers and 64 MiB each, 192 MiB in all with
  16 MiB of RAM kept free; at most 1 MiB of checked commands a job.

Faults and hangs (other pages' jobs carry on):

| Event | Result |
| --- | --- |
| Before the first job | A self test checks that a GPU write to a read-only page faults, or the GPU is not used |
| SMMU fault | The SMMU terminates the transaction and the GPU carries on; the fault counts against the page whose job ran (freedreno sees a lost context) |
| Master split timeout (the command processor waiting on a register too long) | No error, as in KGSL, only a stall: on the Redmi 2 nearly all such jobs finish within 40 ms |
| Command processor error, a job still first in line 250 ms after a stall, or one running 2 s with no progress for 0.5 s | GPU reset and the job replayed once, as KGSL's fault tolerance does; a second failure counts against the page |
| Reset before a wipe's own mark comes back | GMEM unknown, so wiped before any page's next job; three in a row end the GPU's use |

## Nexus 5 Adreno

The Adreno 330 (`boards/nexus5/gpu.c`) powers up as Google's hammerhead
kernel does: RPM votes for the GPU rail (PM8841 S4, nominal corner) and its
320 MHz clock, MMPLL1, the GX and CX power domains, then the AHB, AXI and
core clocks. GMEM is OCMEM's first megabyte, which the A3xx needs for depth
and stencil. At power-on the RPM powers OCMEM regions 0 and 1, OCMEM's data
mover zeroes the megabyte, and TrustZone locks it to the GPU. A wipe
unlocks it (TrustZone wipes it then), zeroes it again with the data mover,
checks a few words from the CPU (which can read OCMEM but not write it) and
locks it again, in about 0.65 ms.

## Redmi 2 Adreno

The Adreno 306 draws only WebGL (`boards/redmi2/gpu.c`,
`boards/redmi2/adreno.c`). The CPU paints pages and draws the screen
(`programs/browser/web_gpu.cpp`): it scrolled pages more than twice as fast
as the A306 did. The A306 runs at 200 MHz and reports
gpu_id 307 and chip 3.0.6.0, as Linux does (gpu_id 306 is the A305C's). Its
SMMU walks long descriptors (`SOS2_GPU_ADRENO_LPAE`). It starts as KGSL
starts an A3xx, then zeroes `HLSQ_CL_CONTROL_0` from the ring, as KGSL
leaves it after power-on (Mesa never writes it).

- **GMEM:** 128 KiB inside the GPU, with nothing outside to clear it; it may
  keep a page's tiles while the GPU is off. A wipe runs KGSL's GMEM restore
  on the ring (`boards/redmi2/a306_gmem.h`, from KGSL's
  `build_sys2gmem_cmds`), drawing zeros over all of it.
- **Boot:** the GPU starts once on the driver's own 320 KiB arena (mapped
  only by its own table), tests GMEM (a pattern, then zeros, each read back
  with KGSL's save) and goes off. A failed start or test leaves it off for
  the boot.
- **Stop:** KGSL's slumber, collapsing the power domain, with a hung or
  erring GPU first halted and held in reset. The SMMU's context banks sit
  outside the domain and keep their state; a start that finds it lost
  restores their secure configuration and sets them up again. A domain that
  will not collapse leaves the GPU off for the boot.
- **Indirect constant loads** can wedge the A306 mid-draw (mesa#12634), so
  freedreno flushes the HLSQ before each one there (Mesa MR !44653, in
  SOS2's Mesa patch), as the service does. The A330 never hung so and skips
  the flush, which cost its WebGL cube 12% of its frames.
- **Licenses:** `boards/redmi2/adreno-notices.txt`,
  `third_party/adreno/LICENSE.GPL-2`.
