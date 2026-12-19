# GPU acceleration

Pages paint and composite with Skia on the CPU on every device, as layout
and JavaScript run there; a GPU draws only [WebGL](#webgl) and apps' OpenGL
ES, which the CPU draws where there is none or it fails. Only the kernel
touches GPU hardware: programs never see MMIO, and their own memory is never
mapped for DMA.

| GPU | Enable with | The GPU does |
| --- | --- | --- |
| Nexus 5 Adreno 330 | `make fetch`, then `make nexus5` | [WebGL](#webgl) and apps' OpenGL ES ([details](#nexus-5-adreno)) |
| Redmi 2 Adreno 306 | `make fetch`, then `make redmi2` | [WebGL](#webgl) and apps' OpenGL ES ([details](#redmi-2-adreno)) |
| PC Intel Gen9 integrated (Skylake–Comet Lake) | `make x64` | [WebGL](#webgl) and apps' OpenGL ES ([details](#intel-gen9-gpu-service)) |

Pages once painted on the Adrenos too. It gained little: a long article
scrolled at 16 to 20 frames a second on the Redmi 2's against 45 on the CPU,
and the Nexus 5's was slower at canvas drawing and scrolling and dropped
video frames.

## QEMU

The QEMU machines' display is virtio-gpu. The driver
(`kernel/virtio_gpu.c`) is a 2D scanout after
[virtio 1.2](https://docs.oasis-open.org/virtio/virtio/v1.2/virtio-v1.2.html):
the screen's changed rectangles are transferred and flushed. Only the boot
CPU submits, one command at a time; any failure resets the device and ends
its use. QEMU has no GPU for pages: WebGL draws on softpipe there.

## The GL library

`tools/build_native_mesa.py` builds Mesa 26.2.0 (pinned in
`tools/browser/native-mesa.lock.json`, patched by
`tools/browser/patches/mesa-26.2.0-sos2.patch`) as static archives:
surfaceless EGL, OpenGL ES, and softpipe (CPU) alongside freedreno (A3xx
backend only) on ARM32 and iris (Gen9 backend only, without LLVM/CLC) on
x64, with the libdrm shim in `sdk/drm`, which serves `/dev/dri/renderD128`
in user space as an msm node on the phones or an i915 PCI node on x64 PCs
over `SYS_GPU`; elsewhere there is no node.

`tools/build_native_gles.py` links them into one system library,
`/lib/gles` (`sdk/gles`), at `USER_LIBRARY_BASE`. The kernel maps it
into every process: its code and constants are one copy that every process
shares, and each process has its own data, its zeroed part taken as it is
touched.

| | ARM32 | arm64 | x86 | x64 |
| --- | --- | --- | --- | --- |
| Shared code and constants | 9.3 MB | 9.7 MB | 11.0 MB | 14.2 MB |
| A process's data / zeroed data | 11 / 251 KB | 15 / 296 KB | 10 / 249 KB | 26 / 372 KB |

Shell's [C apps](manual.md#sos2glesh) and programs built with the host
SDK reach it through `libgles`, which provides stubs for every EGL 1.5
and OpenGL ES 3.2 function. Shell includes the stubs in its
[C runtime](architecture.md#native-apps). Host programs link with `-lgles`.
`sos2_gles_start` fills them by name from the library's `eglGetProcAddress`
before the program's constructors run (from `.preinit_array`).

- The library keeps no state of the process's own. Memory, `errno` and
  Newlib's per-thread state, stdio, files and devices, threads, time and
  the environment are the program's, reached through the import table
  that `sdk/gles/imports.list` lists; the drm shim, for one, registers its
  node in the program's device table. What keeps no state (strings,
  numbers, `libm`, libgcc) is linked in privately. The list's order is
  part of the ABI, and so is Newlib's `struct _reent`, which those private
  functions reach through `__getreent`.
- Its thread-local variables (Mesa's and EGL's current context and
  dispatch, 44 bytes on ARM32, 80 on x64) sit in the `USER_TLS_LIBRARY` (256) bytes that the SDK's runtime
  reserves next to the thread pointer in every program (an input section of
  its own, which the linker scripts place: ld leaves padding the scripts add
  by themselves out of its offsets when no input shares it); the runtime
  copies the library's template into each thread.
- Mesa is built without exceptions: nothing unwinds through the library.
- The patch keeps Mesa small and its contexts light: the algebraic
  optimizer's tables keep each distinct row once (6 MB less code), and
  softpipe makes a texture cache when a view is first bound to its slot
  rather than 192 MiB of them with every context.

## WebGL

WebGL 1 and 2 run on WebKit's ANGLE, started with a page's first WebGL
context. On the phones ANGLE uses freedreno (OpenGL ES 3.0), and on x64 PCs
with Intel Gen9 integrated graphics it uses iris (OpenGL ES 3.2), falling
back to softpipe if no GPU is present or initialization fails. Everywhere
else it uses softpipe (OpenGL ES 3.1), a CPU interpreter that generates no
code. SOS2's WebKit files are in `tools/browser/native-port/Source`, its
graphics changes to WebKit in `tools/browser/patches/wpe-2.54.4-graphics.patch`.

- `GraphicsContextGLSOS2` (`WebCore/platform/graphics/sos2`) keeps one
  ANGLE display per page. The canvas paints into its layer from the frame
  on show, read back, like a 2D canvas: WebGL does not delegate its display
  on SOS2 (`CanvasRenderingContext::delegatesDisplay`).
- ANGLE (`ThirdParty/ANGLE/PlatformSOS2.cmake`, built for size) runs on
  [the GL library](#the-gl-library)'s EGL through `libgles`, taking SOS2
  for Linux without a loader, futexes, signals or `uname`; shaders compile
  on the page thread. ANGLE's own `gl*` functions are left out: they would
  collide with `libgles`'s.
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
| Nexus 5, A330 | 42 | 33 |
| Redmi 2, A306 | 10.1 | 9.2 |

## Adreno GPU service

Both phones' Adrenos (A3xx) serve pages and apps through one kernel service,
`kernel/protection/gpu_adreno.c`, over each board's driver (interface:
`include/adreno.h`). Mesa's freedreno speaks Linux's msm interface (version
1.5, softpin) to the libdrm shim, which turns it into `SYS_GPU` calls
(`include/user_abi.h`) and splits Mesa's merged submits into jobs of at
most 64 command buffers. Below, a page is any process that uses the GPU.
The GPU powers on with a job and off after 250 ms idle, so it is off in
standby, where pages are frozen.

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

The Adreno 306 (`boards/redmi2/gpu.c`, `boards/redmi2/adreno.c`) runs at
200 MHz and reports gpu_id 307 and chip 3.0.6.0, as Linux does (gpu_id 306
is the A305C's). Its SMMU walks long descriptors (`SOS2_GPU_ADRENO_LPAE`).
It starts as KGSL starts an A3xx, then zeroes `HLSQ_CL_CONTROL_0` from the
ring, as KGSL leaves it after power-on (Mesa never writes it).

- **GMEM:** 128 KiB inside the GPU, with nothing outside to clear it; it may
  keep a page's tiles while the GPU is off. A wipe runs KGSL's GMEM restore
  on the ring (`boards/redmi2/a306_gmem.h`, from KGSL's
  `build_sys2gmem_cmds`), drawing zeros over all of it.
- **Boot:** the GPU starts once on the driver's own 48 KiB arena (mapped
  only by its own table) and goes off. A failed start leaves it off for the
  boot.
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

## Intel Gen9 GPU service

x64 PCs (`SOS2_BOARD_PC`, `SOS2_GPU_INTEL`) probe Intel Gen9 Core
integrated GPUs (Skylake, Kaby Lake including the OptiPlex 7050's HD 630,
Amber Lake, Coffee Lake, Whiskey Lake and Comet Lake) and serve pages and
apps through `kernel/protection/gpu_intel.c` over `boards/pc/gpu_intel.c`
(interface: `include/intel_gpu.h`). Mesa's iris speaks Linux's i915
interface (softpin, 48-bit PPGTT, binary syncobjs) to `sdk/drm/drm.c`,
which translates it to `SYS_GPU` (`USER_GPU_INTEL_*` in `include/user_abi.h`).
No external firmware is required (GuC and HuC are unused).

- **Display untouched:** UEFI's GOP framebuffer and low GGTT scanout
  mappings are never modified; the driver reserves a 16 MiB GGTT pool near
  the top of the GGTT (below a 1 MiB guard) for the global Hardware Status
  Page and per-context rings and Logical Ring Contexts (LRCs).
- **Address spaces and isolation:** each client owns a 4-level 48-bit
  PPGTT whose unmapped entries point to a shared 4-page read-only scratch
  hierarchy. Buffers are LLC-coherent write-back pages mapped into the
  client's user space (`vm_map_device_pages`) and softpinned at Mesa's
  canonical 48-bit GPU virtual addresses with overlap checks; closed
  buffers are unmapped and freed only after in-flight GPU jobs retire and
  secondary CPUs leave stale TLB epochs (`vm_tlb_quiescent`).
- **Submission and power:** RCS0 runs in Execlists mode (`RING_ELSP`) with
  non-privileged `MI_BATCH_BUFFER_START` into the context's PPGTT, Gen9
  Private PAT (PAT 0 = WB/LLC) and MOCS tables, and HWS seqno completion
  polling. Render and Blitter forcewake domains are acquired on demand and
  released after 250 ms idle.
- **Self-test, faults and budgets:** before the first job, a boot
  self-test verifies both a PPGTT read-write store and that a write to a
  read-only page is blocked by hardware, or disables the GPU for the boot.
  A page fault (`RING_FAULT_REG`) or 2 s job hang triggers an RCS0-only
  engine reset (`GEN6_GDRST`), bans the guilty context, and keeps other
  clients running. Limits: 16 clients, 16 contexts and 4096 buffers per
  client, 64 MiB per buffer, 256 MiB per client, 512 MiB across all clients
  (64 MiB RAM kept free).
