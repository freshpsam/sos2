# GPU

On every device the CPU draws the desktop and the pages. A GPU draws only
[WebGL](#webgl) and what apps draw with OpenGL ES. Where there is none, or
it fails, softpipe draws these too: Mesa's renderer for the CPU.

| GPU | Draws |
| --- | --- |
| [Nexus 5: Adreno 330](#nexus-5-adreno), [Redmi 2: Adreno 306](#redmi-2-adreno) | WebGL and apps, with OpenGL ES 3.0 |
| [PCs: Intel Gen9](#intel-gen9-gpu-service), Skylake to Comet Lake | Apps, with OpenGL ES 3.2 |
| None or no driver: all others, QEMU and v86 | Softpipe draws WebGL and apps, with OpenGL ES 3.1 |

The Adrenos would be no faster at pages: a long article scrolled at 16 to 20
frames a second on the Redmi 2's, against 45 on the CPU, and the Nexus 5's
was slower at canvas drawing and scrolling and dropped video frames.

Only the kernel reaches a GPU. Programs hand it their work through
[`SYS_GPU`](manual.md#gpu), and the GPU sees only buffers that the kernel
made for them, never their other memory.

## The GL library

`engine/mesa.py` builds Mesa, changed by `engine/patches/mesa.patch`: EGL,
OpenGL ES and softpipe, with freedreno for the Adrenos on arm32 and iris for
Intel's Gen9 on x64. `engine/gles.py` links them into one file, `/lib/gles`
(`sdk/gles`), which the kernel maps at a fixed address into every page and
app, but not into Shell or Update. Its 9 to 14 MB of code and constants are
shared. Each process has 10 to 26 KB of data of its own, and up to 0.4 MB of
zeroed data, which takes RAM as it is touched.

- Programs link [`libgles`](manual.md#sos2glesh), a stub for each function,
  which it looks up in the library before the program's constructors run.
- The library has no memory allocator, files, threads or `errno` of its own:
  it calls the program's, through a table whose order is part of the ABI
  (`sdk/gles/imports.list`).
- Mesa's drivers expect those of Linux's kernel. SOS2's libdrm (`sdk/drm`)
  plays their part within the process: `/dev/dri/renderD128` is an msm
  device on the phones and an i915 one on PCs, and turns Mesa's requests
  into `SYS_GPU` calls.

## WebGL

WebGL 1 and 2 run on WebKit's ANGLE over the GL library. ANGLE takes the
Adreno on the phones and softpipe everywhere else, on PCs with Intel
graphics too. The finished frame is read back into the page's layer, as a 2D
canvas is (`GraphicsContextGLSOS2`).

WebGL 2 demands four samples a pixel, which SOS2 does not have: ANGLE
accepts them and stores one. So edges stay unsmoothed, contexts decline
`antialias`, and alpha-to-coverage does nothing.

Softpipe interprets the shaders, so what costs time is pixels. On x64 under
KVM (i9-12900KF) a lit cube runs at the display's 59 frames a second, WebGL
Aquarium (1024x1024, 500 fish) at 1 and three.js's Littlest Tokyo at 0.8. On
the phones:

| Frames a second | Lit cube | three.js crate |
| --- | --- | --- |
| Nexus 5, softpipe | 8.5 | 4.8 |
| Nexus 5, A330 | 42 | 33 |
| Redmi 2, A306 | 10.1 | 9.2 |

## Adreno GPU service

`kernel/gpu/adreno.c` runs the GPUs of both phones, each through its board's
driver (`kernel/gpu/adreno.h`). Below, a page is any process that uses the
GPU. The GPU is on while there are jobs and off after 250 ms without.

- **Firmware:** linux-firmware's microcode, `a330_*` and `a300_*` in
  `third_party/firmware/adreno`, goes into the image. Without it the CPU
  draws.
- **Memory:** each page has its own address space on the GPU, which the
  GPU's memory management unit, the SMMU, enforces. The kernel switches it
  while the GPU is idle. A buffer has one address, for the page and the GPU.
  A read-only page of zeros follows it, since the GPU reads ahead.
- **Commands:** the GPU's command processor can write any GPU register, the
  SMMU's too, and the GPU's own protection misses one kind of packet that
  does (`CP_SET_CONSTANT`). So the GPU runs only copies of a job's commands,
  which the page cannot change and `kernel/gpu/adreno_check.c` has checked.
  It allows what freedreno sends to an A3xx and nothing else, so another
  Mesa may need more there.
- **Between pages** the kernel clears what the last one left: the tile
  memory (GMEM), in which the GPU draws a frame piece by piece, the command
  processor's state and the shaders' constants.
- **Limits:** 16 pages, each with 4096 buffers, 32 MiB a buffer, 64 MiB in
  all and four jobs waiting; 192 MiB for all pages, and 16 MiB of RAM stay
  free.

When something fails, the other pages' jobs carry on:

| Event | Result |
| --- | --- |
| A test before the first job writes to a read-only page and succeeds | The GPU is not used |
| A job reaches for memory that is not the page's | The SMMU refuses. The job goes on, and the page loses its context |
| The command processor reports an error; or a job still runs 250 ms after the processor stalled on a register, or after 2 s, the last 0.5 s without progress | The GPU restarts and runs the job once more, as KGSL, Qualcomm's driver, does. If it fails again, the page loses its context |
| A restart cuts short the clearing of tile memory | It is cleared before any page's next job. Three times in a row end the GPU's use |

A stall alone is no error: on the Redmi 2 nearly every such job finishes
within 40 ms.

### Nexus 5 Adreno

The Adreno 330 (`boards/nexus5/gpu.c`) runs at 320 MHz and is started as
Google's hammerhead kernel does. Its tile memory is the first megabyte of
OCMEM, a memory on the chip that the A3xx needs for depth and stencil. The
RPM, the chip's power processor, turns it on, OCMEM's data mover zeroes it,
and TrustZone locks it to the GPU. To clear it between pages the kernel
unlocks, zeroes and locks it again, in about 0.65 ms.

### Redmi 2 Adreno

The Adreno 306 (`boards/redmi2/gpu.c`, licenses in `third_party/adreno`)
runs at 200 MHz. As in Linux it reports itself as a 307, chip 3.0.6.0, since
306 is the A305C.

- **Tile memory:** 128 KiB within the GPU, which may keep its contents while
  the GPU is off. The kernel has the GPU draw zeros over it, with the
  commands of KGSL's GMEM restore (`boards/redmi2/a306_gmem.h`).
- **Start:** the GPU starts once at boot, as a test. If that or a later
  start fails, it stays off until the restart.
- **Indirect constant loads** can hang the A306 in the middle of a draw
  ([mesa#12634](https://gitlab.freedesktop.org/mesa/mesa/-/issues/12634)).
  So freedreno flushes the shader state (HLSQ) before each one, a change
  from Mesa's merge request !44653, and the kernel does the same. The A330
  does without: it never hung so, and the flush cost its WebGL cube 12% of
  the frames.

## Intel Gen9 GPU service

`kernel/gpu/intel.c` serves apps on PCs with the GPU of a Skylake, Kaby Lake
(the OptiPlex 7050's HD 630), Amber, Coffee, Whiskey or Comet Lake Core
processor; `boards/pc/gpu_intel.c` drives it. It needs no firmware.

- **Screen:** the driver leaves the screen as UEFI set it up. For itself it
  takes 16 MiB of the GPU's global address table, 1 MiB below its end.
- **Memory:** each app has its own 48-bit address space on the GPU (PPGTT),
  in which Mesa chooses the addresses. Unmapped ones lead to a read-only
  page. Mesa moves idle buffers without a call, so a buffer takes the place
  of the idle ones it overlaps.
- **Jobs** run one at a time on the render engine, without privileges. The
  GPU may sleep after 250 ms without one.
- **Failures:** before the first use a test checks that the GPU can write to
  a page, and not to a read-only one; otherwise it stays off. A page fault
  or a job of 2 s resets the render engine and ends that context alone. If
  the engine does not reset, the GPU stays off until the restart: jobs fail
  with `EIO`, which Mesa takes for a lost context. The driver then also
  turns off C1E, a sleep state in which such an engine hangs the whole PC.
- **Limits:** 16 apps, each with 16 contexts and 4096 buffers, 64 MiB a
  buffer and 256 MiB in all; 512 MiB for all apps, and 64 MiB of RAM stay
  free.
