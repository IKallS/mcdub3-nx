# 11. A deko3d renderer for the Switch

Date: 2026-12-10

## Context

On the Switch the game runs at 18-22 fps in a race at a 1x picture (13-18
at 1.5x), with the overclock at its highest. `MC3_PERF` on the console
(2026-12-10, Remix USA) puts the limit on the renderer's GL thread: idle 0%,
the executor held back by it 30-60% of the time, and of its ~45 ms a frame
~19 ms go to draw calls into Mesa (nouveau, ~1000 draws a frame), ~6 ms to
uniforms, ~7 ms to vertex uploads, ~5 ms to textures. That is the driver's
own CPU time; a lower resolution barely helps. The Vulkan renderer
(`nv2a_vk`, NVK) ran at 14 fps. First compiles of shader programs stall
14-26 ms each (the "Qualidade" stutters).

deko3d, the Switch's homebrew low-level graphics API, has no driver layer
in between: command lists are written straight into GPU memory. The God of
War Collection port (gow-collection-nx) owes most of its frame rate to it.

deko3d takes shaders compiled ahead of time (DKSH, by `uam`, installed in
the devkitPro image with deko3d 0.5.0). The shader generators
(`gl_vsh.c`, `gl_psh.c`) already have a Vulkan dialect for `nv2a_vk`; all
76 shaders of the programs a PC session recorded (`progcache.bin`, 38
programs) compile with `uam` after two textual changes: no `set =` in
layouts, `gl_InstanceID` for `gl_InstanceIndex` (spike, 2026-12-10).

## Decision

- **A third renderer, `xboxrecomp/src/nv2a_dk/`**, for the Switch only,
  chosen at build time (`MC3_DEKO3D=ON`) like `nv2a_vk`. It follows
  `nv2a_vk.c`'s structure, which maps onto deko3d almost one to one:
  images in one layout, memory blocks, a frame ring, dynamic state (deko3d
  has no pipelines at all). The OpenGL renderer stays the default until
  this one is at least as good in every scene.
- **Shaders in a dialect of their own** (`nv2a_shader_vk == 2`: the Vulkan
  one without descriptor sets, `gl_InstanceID`), compiled to DKSH by `uam`.
- **Precompiled shaders first**: a pack of DKSH files built on the PC
  from the program lists (`progcache.bin`, from PC and console runs; the
  key is the same as the GL renderer's), read from the SD at start. A
  program missing from the pack: the draw is skipped, its key appended to
  the list for the next pack, and the log says so. Compiling on the
  console (uam cross-built as a library) is a later step, if the misses
  matter in practice.
- **Milestones**, each tested on the console before the next:
  1. Device, swapchain, clears and the present pass (a picture of the
     right colour; the title's surfaces).
  2. Draws: vertices through the frame ring, the shader pack, blend /
     depth / stencil / cull state, textures (the GL renderer's decoders),
     samplers. The game playable.
  3. Everything else the GL renderer does on the Switch (movies, the 4:3
     fill, FXAA / FSR in the present, depth as a colour texture, render
     targets as textures, `MC3_PERF` counters), then the decision on the
     default.

## Status (2026-12-11, console builds DK1-DK28, Remix USA, handheld)

Milestones 1 and 2 are done and most of 3: the game plays start to
finish of a race under deko3d. What the console runs showed:

- **Clip y and front faces.** deko3d's clip space is the other way up
  from Vulkan's: y is turned over in the shaders (`DK_FLIPY_DEFAULT`), and
  the front-face rule is then *not* inverted (DK11; inverting it hid the
  floor and showed the buildings' insides).
- **Command memory.** A menu frame wrote past a 1 MB command buffer into
  the game's heap (malloc crashes far from the cause). 4 MB, with a guarded
  slack the renderer checks every frame (DK8).
- **Linear textures** go up with tight rows (DK11: a 720x480 load screen
  with a row pitch the copy refused faulted the GPU).
- **CPU cost.** Descriptors written once a frame and reused (DK14), the
  shader constants copied only when they change, the diagnostics off
  (DK18), the lifted code reading the thread pointer with one `mrs`
  (`MC3_GEN_TP_EL0`, DK21): 127 000 calls gone, ~10% of the game thread.
- **Clocks.** The runs before DK24 were at the handheld stock clocks
  (CPU 1020, GPU 307, memory 1331 MHz): sys-clk had profiles only for
  docked. The port now asks for CPU 1785, GPU 768 (921 docked), memory
  1600 itself (`RECOMP_CLOCKS=1`, in-game menu "Clocks do console"):
  races went from ~20 to 40-50 fps at 1x.
- **Above 30 fps.** `RECOMP_VBLANK_HZ=120` (menu "Limite de FPS")
  unlocks the game's present interval (mc3port's approach). The game then
  ran 1.5-2x fast: in races it steps a fixed 1/30 s a frame, elsewhere it
  rounds its measured step up to 1/30. With the vblank above 61 Hz the
  race step is the real frame time (1/120 to 1/15 s) and the rounding is
  off (`src/games/remix/recomp_manual.c`, DK25; speed confirmed on the
  console).
- **Picture options** of the GL renderer (FSR / bilinear, sharpening,
  FXAA, anisotropic filtering, UI scale) work here too, changed live from
  the in-game menu (`src/nx_menu.c`, + and R). Mipmaps from the title's
  own chains (DK22); depth buffers hardware-compressed (DK23).
- **HD texture pack** (`hd_pack.c`, shared with GL): the dump works
  (1117 textures from one session), the replacements load and show, but
  the game aborts inside `dkMemBlockCreate` when ~600 replacements arrive
  at once entering the career menu, with 2.5 GB free and 32 MB of
  textures (DK26-28). Not memory then: open. Keep the pack off
  (`RECOMP_GL_HD_DIR` pointing nowhere) until it is found.

Picture options added after DK28 (console test pending):

- **Dynamic resolution** (`RECOMP_DK_DRS`, menu "Resolução dinâmica"):
  surfaces drawn with a depth buffer (the 3D scene) keep their images and
  draw into a fraction of them, from the frame's GPU timestamps against a
  1/30 or 1/60 s budget. Viewport, scissors, the half-pixel snap, the
  texture coordinates of render targets read as textures, cube copies and
  the present all use the drawn part (`dw`, `dh`). A surface read before it
  is drawn in a frame keeps the last frame's part.
- **MSAA 2x/4x** (`RECOMP_DK_MSAA`, menu "Anti-aliasing"): the same
  surfaces draw into a multisampled image (standard sample pattern,
  colour compression) with a multisampled depth buffer, resolved into the
  plain image before anything reads it.
- **RCAS** removes noise (`FSR_RCAS_DENOISE`); with dynamic resolution and
  FSR chosen, EASU scales the reduced picture up.

Small DXT images (2026-12-17, DK37-DK59): the neon under the car showed a
grid of dots or bars, the tyre marks yellow, blue or red stripes and the
garage's HUD scrambled art, from the second race on and deko3d only (the
OpenGL renderer drew them right). Reading the GPU's copy of each small
texture back and comparing it with guest memory (`tex_verify`,
`RECOMP_DK_TEXVERIFY=1`) showed it: a copy into a BCn image under 64
texels a side comes out wrong from its second 64-byte block column on, and
the copies of a mip chain's smaller levels land in level 0. 64x64 and up
copy right. Those images now go decoded (BGRA8, every level). On the way:
2D blits between surfaces (they were a stub), and a draw that samples the
surface it draws into reads a copy made just before.

Next: the HD pack abort; the two 384x240 post passes (~4.6 ms of GPU
each); the executor's texture hashing; returning to the launcher from the
game (hbloader cannot take the heap back yet; the in-game menu replaced
it for settings).

## Consequences

- Two renderers to keep in step on the Switch until GL can go; the shader
  generators stay shared.
- A shader pack to build and ship beside the NRO; it grows as programs are
  found. `make dkpack` builds it.
