# n72-gles: OpenGL ES 1.1 + EGL for the iPod touch 2G's PowerVR MBX Lite

A static `libGLESv1_CM` (with EGL in the same archive), and the shared
`libEGL.so.1` / `libGLESv1_CM.so.1` / `libgbm.so.1` for other programs, for Linux on the
iPod touch 2G (N72, S5L8720, ARM1176 + VFP, Alpine Linux armhf, musl). The GLES 1.1 Common
profile is implemented as a software front end (state, matrices, per-vertex
transform and lighting, clipping) that hands screen-space primitives to a
backend: `be_mbx` builds the tile accelerator (TA) word stream and submits it
with the custom kernel driver's TA frame ioctl on its DRM render node (`/dev/dri/renderD*`, driver
`apple-mbx`); `be_sw` is a
software rasteriser used by the host unit tests and host builds of the demos.

License: MIT (the Khronos headers under `include/` carry their own MIT /
Apache-2.0 notices).

## Layout

```
include/        GLES/gl.h glext.h glplatform.h, EGL/egl.h eglext.h, KHR/khrplatform.h (Khronos),
                EGL/eglplatform.h and n72egl.h (ours: the native window struct), gbm.h (Mesa's API)
src/gl_*.c      the GLES front end (state, matrix, light, array, draw, texture)
src/be_mbx.c    MBX TA backend          src/be_sw.c   software backend
src/egl.c       EGL 1.4 subset          src/present_*.c  window presentation (kms, flip, copy, host)
src/egl_plat_*  platform layer (the MBX device or host memory)
src/gbm.c       libgbm on MBX contiguous buffers + the gbm_surface presentation
src/exports.map the shared library's ABI         pkgconfig/  egl, glesv1_cm, gbm
demos/          es1tri, es1cube, es1gears, es1pixmap, es1blendz, es1gbm
tests/          test_main.c (host test suite), *_device.c (programs for the device)
host/           shims so the MBX backend compiles and is unit-tested on the host
```

## Building

Cross (Alpine armhf, musl, hard float), on the Mac with the cross gcc 16.2
of `../n72-alpine/toolchain` (see its README):

```
make                 # gcc (the default)
make N72_CC=clang    # Homebrew clang + lld, into build-clang/ and bin-clang/: the build pgo/n72gles.profdata applies to
```

Outputs: `build/libGLESv1_CM.a` (GL + EGL, also copied to `build/libEGL.a`),
`build/libn72gles.so.1` (the shared library, see below), the static demos
`bin/es1tri`, `bin/es1cube`, `bin/es1gears`, `bin/es1pixmap`,
`bin/es1blendz`, `bin/es1gbm` and `bin/es1gbm.so`. The kernel uapi headers
come from the kernel build's `make headers` output (`../linux-build-mac` or
`../linux-build-alpine`), with `../linux-s5l87xx/include/uapi` as the
fallback (`-idirafter`). `OPT=-O3` and `LTO=1` build the shared library
those ways (see `pgo/README`).

Host (macOS/Linux, software backend): `make host` builds
`build/host/bin/{es1tri,es1cube,es1gears,es1pixmap,es1blendz,n72gles_test}`; `make test` runs the
test suite (614 checks: transforms, clipping, lighting maths, textures,
blending, scissor/viewport, VBOs, queries, and the exact TA words the MBX
backend emits for known scenes). Host demos write frames when
`N72_EGL_DUMP=/path/frame.ppm` is set (`N72_EGL_DUMP_EVERY=N` for a series).
`N72_HOST_MBX=1` runs the host demos through the real MBX word emitter over a
stub device layer, `host/mbxmem_host.c` (nothing is drawn; `N72_GLES_STATS=1` prints the words per
scene, `N72_GLES_VERBOSE=2` dumps them; `N72_GLES_MAX_WORDS=4096` forces the
scene-splitting path).

Linking an application: `-Iinclude`, `build/libGLESv1_CM.a -lm -lpthread`,
`-static`. Window surfaces take a `struct n72_native_window *` (see
`include/n72egl.h`; `NULL` or zero size = the whole 320x480 display).

## Running on the device

Copy the demos from `bin/` (e.g. with scp to `/tmp`). The demos take over the
display from `n72-ui`, so stop it first (`killall n72-ui`) and restart it
afterwards. Everything prints to stdout; the GL library prints TA failures to
stderr (`be_mbx: MBX_IOC_TA_FRAME failed: stage N status X`).

Needs a kernel with the apple-mbx render node (TA frames with `MBX_TA_DEPTH`;
without it eglInitialize fails with a message naming the render node), KMS
through n72-clcd for page flips (else 2D copies into the boot framebuffer)
and the VGP microcode
firmware (`apple-mbx/vgp.bin`) loaded at probe/recovery: the streams never
carry the microcode.

### Verification steps (in this order)

1. **`es1tri`** - one Gouraud triangle, 60 frames, dump of the last frame.
   ```
   ./es1tri -n 60
   ```
   Expected on screen: dark grey (`202020`) background with a triangle, red
   apex at the top centre (160,60), green bottom-left (40,420), blue
   bottom-right (280,420) - the same picture as `mbxta -S tri`. Output:
   ```
   es1tri: PowerVR MBX Lite (n72-gles TA backend) / OpenGL ES-CM 1.1, 320x480, depth
   60 frames in 1.0 s (60.0 fps)              (swap interval 1 -> vsync bound)
   wrote /tmp/es1tri.raw (320x480 XRGB8888, top row first)
   checksum ..., 43xxx pixels changed (expect ~43200)
     (160, 72) ffxx0404  near red vertex ...
     ( 54,414) ff04xx04  near green ...
     (266,414) ff0404xx  near blue ...
     (160,300) ff5x5x5x  centroid (~ff555555)
     (  2,  2) ff202020  corner
     (317,477) ff202020  corner
   ```
   The checksum differs from the host build (pixel-centre and rounding
   differences); the sample pixels and the changed count are what matter.
   `/tmp/es1tri.raw` can be viewed with `convert -size 320x480 -depth 8 bgra:/tmp/es1tri.raw es1tri.png`
   (host). `-D` uses the config without a depth buffer (no `MBX_TA_DEPTH`),
   `-s` swap interval 0 (prints the raw frame rate: expect ~150-250 fps,
   i.e. ~4-6 ms per frame, dominated by the fixed TA/render cost).
2. **`es1cube`** - textured (64x64 RGBA checkerboard with a red border), lit,
   spinning cube; prints fps every 2 s. Expected ~60 fps at interval 1.
   ```
   ./es1cube            # faces lit, texture modulated by the face colours
   ./es1cube -n 300 -s  # 300 frames as fast as possible
   ```
3. **`es1gears`** - the three gears (2400 vertices/frame, lit, GL_NORMALIZE),
   glxgears-style fps print. Expect ~60 fps at interval 1; `-s` for the raw
   rate (CPU bound: ~2400 lit vertices + 800 triangles per frame on the
   ARM1176; 30-60 fps is the expectation).

If `es1tri` renders but something is wrong, `N72_GLES_VERBOSE=2 ./es1tri -n 1`
dumps every TA word of the scene to stderr (compare with `mbxta -v`).
`N72_GLES_STATS=1` prints words / TA us / render us per scene.

### Hardware modes to try (environment variables and demo flags)

Everything in the default configuration uses only word encodings verified on
the device by `mbxta` (Gouraud lists/strips, depth clear + test, ARGB8888
textures, bilinear, MODULATE, clear by full-screen primitive). The
following come from the MBXGLEngine decompile and are **untested on the
hardware** unless a row says otherwise; each has a switch so you can test it
in isolation (defaults in brackets):

| Switch | What it tests | Expected |
| --- | --- | --- |
| `./es1cube -b -D` | blending without a depth buffer: ISP bits 31:29 src / 28:26 dst factor codes, bit 25 blend on, bit 13 translucent object | **works on the device** (also A8 textures `-F a8 -b -D`) |
| `./es1cube -b` | blended objects in a scene that carries the depth buffer | blended objects share the scene and its depth buffer by default (`es1blendz`: every depth function, depth writes on and off, plain, RGBA- and A8-textured, matches GL); the earlier device result was nothing drawn in some encodings (translucent, punch-through, destination-as-texture), and `N72_GLES_BLEND_SCENE=nodepth` keeps that workaround: blended objects in a scene of their own without the depth buffer (depth test skipped for them). Experiments below. |
| `./es1cube -b -A` | blended objects with `glDepthFunc(GL_ALWAYS)` (ISP depth bits = the no-depth encoding, frame still has `MBX_TA_DEPTH`) | cube visible = the depth *compare* of blended objects is the problem, not the frame flag |
| `./es1cube -b -Z` | depth writes kept on for the blended cube (ISP bit 7 clear) | |
| `N72_GLES_BLEND_SCENE=load ./es1cube -b` | blended objects in a second scene with `MBX_TA_DEPTH_LOAD` | cube visible (correctly occluded) = the proper fix; nothing = DEPTH_LOAD scenes render nothing (check with `N72_GLES_MAX_WORDS=4096 ./es1gears`: split scenes, half the gears missing?) |
| `./es1cube -b -D` | translucent objects without a depth buffer (0x85c bits 18/19 clear, 0x610 = 0x30000) | |
| `./es1cube -a` | alpha test: TSP bits 31:29 func, 28:21 ref; ISP bit 14 punch-through | the dark checker squares are holes (you see the inside faces) |
| `./es1cube -F 565` / `4444` / `5551` / `a8` / `l8` / `la88` / `rgb` | texture formats (word 1 bits 17:14 = 0x4000 / 0x8000 / 0 / 0x14000 / 0x14000 / 0x10000 / 0x18000) and the combine-table class rows | the same checkerboard (a8: only the holes' alpha, with `-b`; l8: grey) |
| `./es1cube -e replace` / `decal` / `blend` / `add` | texture environment combine words | replace: unlit texture; decal: like replace on RGBA; blend: dark squares turn green (env colour); add: brighter |
| `./es1cube -N` | GL_NEAREST (word 2 bit 31 clear) | blocky checker edges |
| `N72_GLES_TWIDDLE=0 ./es1cube` | linear texture layout (stride field in word 2) instead of the default twiddled (Morton) one | identical picture; scrambled 8x8 blocks with the default = wrong layout |
| `N72_GLES_MIPMAP=1 ./es1cube -m` | mip chain (levels concatenated after level 0, each twiddled), filter bits 30:29, 2 passes for *_MIPMAP_LINEAR | smoother checkerboard at a distance; garbage = wrong level placement |
| `./es1cube -w` / `-p` | lines (quads on the CPU) / points (squares on the CPU) | red/green edges / dots at the corners |
| `N72_GLES_HW_SCISSOR=1` + an app using glScissor | draw-mask objects (ISP `0x22206f80` clear rect, `0x22207f80` enable rect) instead of CPU clipping | (es1* do not scissor; the host test suite covers the words) |
| `N72_GLES_GUARD_PCT=0` | no guard band: clip every triangle exactly to the viewport [25 %] | same picture (slower CPU) |
| `./es1cube -g 160x240` | a window smaller than the screen (TA width/height < stride) | cube in the top-left quarter |
| `N72_NOFLIP=1 ./es1cube` | 2D-copy presentation instead of page flips | same, possible tearing |
| `./es1tri -D` | no depth buffer at all | same triangle |

Polygon offset (header bits 16:0, `glPolygonOffset` units) is wired but has no
demo.

### Hardware transform & lighting (`N72_GLES_VGP=1`, off by default)

With it, draws the MBX's vertex processor can take go to it untransformed:
the client arrays are copied into the stream as they are, with a vertex
program of ours, the matrices and light constants; the hardware transforms,
lights, clips and culls (`../n72-ramboot/VGP.md` has the formats, what was
measured and what it costs). Everything else keeps the CPU path, draw by draw.

- **Goes to the VGP**: triangles, strips and fans; smooth shading or one
  colour; float / fixed / short positions, normals and texture coordinates;
  ubyte / float / fixed colours; an affine texture matrix on unit 0; up to
  eight directional lights with ambient, diffuse and specular, colour
  material, NORMALIZE and RESCALE_NORMAL; back face culling; depth range.
- **Stays on the CPU**: points and lines, fog, the user clip plane, scissor
  (unless `N72_GLES_HW_SCISSOR=1`), flat shading with varying colours,
  positional and spot lights, byte arrays, projective texture coordinates, a
  viewport smaller than the target.
- Textures and colours are interpolated perspective-correct on this path
  (the hardware gets w); the CPU path's passthrough vertices are affine.

| Variable | Effect |
| --- | --- |
| `N72_GLES_VGP=1` | use the vertex processor where the state allows |
| `N72_GLES_VGP_STATS=1` | at exit: draws and vertices per path, and what kept draws on the CPU; while running: the routing's decisions, scenes with and without the depth buffer, and every 120 frames where a frame's time went (submit ioctls: the TA phase and the wait for the GPU to take the job; explicit waits for the GPU; the rest) |
| `N72_GLES_VGP_STRIPS=0` | indexed lists as lists (default: triangles sharing an edge are chained into strips, fewer words) |
| `N72_GLES_VGP_MESH=0` | big non-indexed lists as they come (default: one index list per mesh, in strip order) |
| `N72_GLES_VGP_QUADS=0` | non-indexed lists as they come (default: repeated vertices found by comparing, then strips) |
| `N72_GLES_VP_SCISSOR` | the draw mask for a viewport that does not cover the target: `0` never, `1` always, `2` (default) where the mask is cheap (frames of a corner of a texture) |

T&L draws that do not fit one scene are routed while running: the two ways (new scenes in
pieces, or the CPU path) are timed on the frames that overflow, and the faster stays.
`N72_GLES_VGP_STATS=1` logs the decisions (`tl_route_update` in `src/be_mbx_route.c`).

`tests/vgp_device.c` (static, offscreen pbuffers) renders sixteen scenes with
both paths, compares the pictures and prints CPU, TA and render times:

    ./vgp_device [-n frames] [-R rings -S segments] [-x copies] [-s scene] [-o prefix]

Result on the device: all scenes
match; for a 768-triangle mesh the draw calls take 0.4 to 0.6 ms instead of
2.0 to 3.3 ms and the TA phase 0.35 to 0.85 ms longer (more words).

### Other environment variables

| Variable | Effect |
| --- | --- |
| `N72_GLES_ASYNC=0` | synchronous TA frames (default 1: the ioctl returns after the TA phase and the GPU renders while the CPU goes on) |
| `N72_GLES_NO_FENCE_PRESENT=1` | wait for the GPU before presenting even a frame that is fenced |
| `N72_GLES_SMALL_FRAMES=0` | do not limit a scene's render to the part of the target it can have changed (default 1) |
| `N72_GLES_STATE_STATS=1` | every 20000 draws, the draws and vertices by state (blend factors, alpha test, depth, texture format, size, layout, filter) |
| `N72_GLES_DRAWTIME=1` | per-draw timing |
| `N72_GLES_DUMP=dir` | frame dumps of window surfaces into `dir`, every `N72_GLES_DUMP_EVERY` (60) frames, a ring of `N72_GLES_DUMP_KEEP` (3) files |
| `N72_GLES_LOG_BIG=n` | log the first few draws of `n` vertices or more with the start of their positions (what kind of mesh a program sends); `N72_GLES_DUMP_BIG=dir` also dumps them |
| `N72_GLES_PGO_SKIP=seconds` | start the profile counters (`PGO_GEN=1` builds) that long after the first frame (see `pgo/README`) |
| `N72_NOKMS=1` | not through KMS: 2D copies into the boot framebuffer |
| `N72_EGL_WIDTH`, `N72_EGL_HEIGHT` | host builds: the size of the screen (default 320x480) |

### Pixmap surfaces (GL into the caller's buffers, for n72-ui's GPU text)

`eglCreatePixmapSurface(dpy, config, &n72_native_pixmap, NULL)` renders into
an MBX buffer the application owns (see `include/n72egl.h` for the struct,
the alignment rules and the cache contract). No clear, no depth buffer,
`glFinish()` renders and waits, `n72_egl_pixmap_retarget()` moves a surface
to another buffer, `n72_egl_set_mbx_fd()` shares the caller's render node fd.
`./es1pixmap` (device: allocates a 320x480 buffer, CPU grid pattern, four
blended A8 "glyphs" drawn over it under a scissor, pixel checks, `-s` copies
it to the screen; expected: "samples ok" and on screen a white box, a yellow
ring, a cyan diagonal and magenta dots over the grid, the top band untouched).

## Third-party programs: shared libraries, GBM, SDL2

`make` also builds `build/libn72gles.so.1`, one shared library (GL, EGL and
GBM share state) that `make install DESTDIR=… PREFIX=/usr` installs under the
standard names `libEGL.so.1`, `libGLESv1_CM.so.1` and `libgbm.so.1`
(symlinks), with the headers (`EGL/`, `GLES/`, `KHR/`, `gbm.h`, `n72egl.h`)
and `egl.pc`, `glesv1_cm.pc`, `gbm.pc`. The exported ABI is `gl*`, `egl*`,
`gbm_*` and `n72_egl_*` (`src/exports.map`); it needs only libc and libm.
The initramfs (`build-initramfs-n72.sh`) installs it into `/usr/lib`.
`/dev/dri/card*` and `/dev/dri/renderD*` are `0660` with the `video` and
`render` groups, so a program needs no root if its user is in both groups.

Programs written for Mesa's KMS path work unchanged:

- **libgbm** (`include/gbm.h`, `src/gbm.c`): Mesa's API and constants.
  `gbm_create_device(card fd)` opens the GPU render node for memory; each bo
  is one physically contiguous MBX buffer, exported as a dma-buf and imported
  into the caller's DRM fd, so `gbm_bo_get_handle()` goes straight to
  `drmModeAddFB(2)`. Formats XRGB8888 and ARGB8888, linear only (modifier
  0), one plane, up to 2048x2048 (surfaces 1024x1024). `gbm_bo_write`,
  user data, `gbm_bo_get_fd`, cursor bos (64x64 ARGB `CURSOR|WRITE`) work.
- **EGL GBM platform**: client extensions `EGL_EXT_client_extensions
  EGL_EXT_platform_base EGL_KHR_platform_gbm EGL_MESA_platform_gbm`;
  `eglGetPlatformDisplay(EXT)(EGL_PLATFORM_GBM_KHR, gbm, …)` or
  `eglGetDisplay(gbm)`. Four configs: XRGB8888 and ARGB8888 visuals
  (`EGL_NATIVE_VISUAL_ID` = the fourcc), each with and without depth.
  `eglCreate(Platform)WindowSurface` on a `gbm_surface` renders into its three
  bos; after `eglSwapBuffers` the program takes the frame with
  `gbm_surface_lock_front_buffer`, flips it itself and gives it back with
  `gbm_surface_release_buffer` (Mesa's buffer states). EGL never touches the
  display on this path, and the swap interval is the program's page flips.
  As in Mesa, EGL takes a frame's buffer at its first draw or clear, not at
  `eglSwapBuffers`, and `gbm_surface_has_free_buffers` is true while any of
  the three is not locked by the program (free, being rendered, or swapped
  and not locked): a triple-buffering program (RetroArch's KMS context) has
  one buffer on screen, one flip pending and the third for the next frame,
  and does not wait. A frame begun while the program holds all three is not
  drawn (`eglSwapBuffers` fails with `EGL_BAD_ALLOC`); EGL never renders
  into a locked buffer.
- **SDL2** (`linux-s5l87xx/freemyipod/build-sdl2-n72.sh`): SDL 2.26.5 built
  with only the kmsdrm video driver, GLES1 and evdev input, linked against
  Debian's libdrm and these libraries; it runs SDL's own `test/testgles.c`
  (as `sdl-testgles`). The cross-build pkg-config modules are `libdrm`, `gbm`,
  `egl`, `glesv1_cm`.
- `demos/es1gbm.c` is the same flow written with raw DRM ioctls (no libdrm):
  `es1gbm [-n frames] [-f xrgb|argb] [-d 0|1]`; `bin/es1gbm.so` is it linked
  against the shared library.

Limits (the hardware and this driver, not the API):

- **OpenGL ES 1.1 only**: no GLES2 (the MBX Lite has no fragment shaders and
  only Apple's VGP microcode); SDL must be built without GLES2, and programs
  must ask for ES 1 (`EGL_CONTEXT_CLIENT_VERSION 1`). No desktop GL.
- **One fullscreen program at a time**, no compositor: a GBM/KMS program needs
  DRM master, so `n72-ui` must be stopped first (`killall n72-ui`).
- **No client isolation**: the render node does not keep one program's GPU
  memory from another's, nor recover a hung GPU per client; the kernel's
  watchdog resets the whole core.
- **No destination alpha** (`EGL_ALPHA_SIZE` 0 even for the ARGB visuals),
  no stencil, no MSAA, one thread.
- **musl** (Alpine armhf): built and linked against the toolchain's musl
  sysroot; it needs only libc and libm.
- Programs that link `-lgbm` or `-lEGL` against these libraries record the
  SONAME `libn72gles.so.1` (one file under three names). Programs built
  against Mesa record `libgbm.so.1` / `libEGL.so.1`, which the symlinks
  satisfy.

## What is implemented

GLES 1.1 Common profile entry points, float and fixed-point variants:

- State machine with `glGetError`, `glGet{Float,Integer,Boolean,Fixed,Pointer}v`,
  `glIsEnabled`, `glGetString` (`GL_VERSION` = "OpenGL ES-CM 1.1",
  extensions `GL_OES_read_format GL_OES_point_size_array
  GL_OES_framebuffer_object GL_OES_rgb8_rgba8 GL_OES_depth24
  GL_EXT_texture_format_BGRA8888 GL_EXT_discard_framebuffer
  GL_EXT_unpack_subimage`), `glHint`.
- Matrix stacks (modelview 16, projection 2, texture 2 per unit), Ortho,
  Frustum, Translate/Rotate/Scale, Load/Mult, Push/Pop; the MVP and the
  normal matrix are cached between draws.
- Vertex arrays (`glVertexPointer` 2-4 x BYTE/SHORT/FIXED/FLOAT, normals,
  colours UNSIGNED_BYTE/FIXED/FLOAT, texcoords, `glPointSizePointerOES`),
  VBOs (`GL_ARRAY_BUFFER`, `GL_ELEMENT_ARRAY_BUFFER`), `glDrawArrays` and
  `glDrawElements` (UNSIGNED_BYTE/SHORT) for all seven primitive modes.
- Per-vertex transform on the CPU (VFP floats), clipping in clip space
  against the 6 frustum planes (with a guard band when the viewport covers
  the target), the scissor box (as clip planes) and `GL_CLIP_PLANE0`;
  perspective divide, viewport and depth range; culling on the CPU; flat
  shading (provoking vertex colour); points and lines as screen-space quads.
- Lighting: up to 8 lights, directional/point/spot, attenuation, ambient,
  diffuse, specular (non-local viewer), emission, `GL_COLOR_MATERIAL`,
  `GL_NORMALIZE`, `GL_RESCALE_NORMAL`, `GL_LIGHT_MODEL_AMBIENT`.
- Fog (LINEAR/EXP/EXP2) per vertex: for untextured geometry it is folded into
  the vertex colour (exact per vertex); for textured geometry a second,
  blended pass with the fog colour is drawn, because the
  TA passthrough vertex format has no fog slot (the real GL computes fog on
  the VGP vertex processor, which we do not use).
- Raster state: depth test/func/mask, clears (colour/depth, honouring the
  scissor and the masks; by full-screen or rectangle primitives), blending
  (all `glBlendFunc` factor pairs), alpha test, cull/front face, scissor,
  colour mask (all-or-nothing: partial channel masks are not available
  without a dummy texture pass), polygon offset units, `glLineWidth`,
  `glPointSize`, point parameters.
- Textures: RGBA8888, RGB888 (stored as ARGB8888), RGB565, RGBA4444,
  RGBA5551 (stored as ARGB4444 / ARGB1555, as MBXGLEngine does), LUMINANCE,
  ALPHA, LUMINANCE_ALPHA; `glTexSubImage2D`, `glCopyTex[Sub]Image2D` (through
  a read-back), REPEAT / CLAMP_TO_EDGE, NEAREST / LINEAR, GL_GENERATE_MIPMAP
  (levels built on the CPU; used by the hardware only with
  `N72_GLES_MIPMAP=1`, otherwise level 0 only), env modes
  MODULATE/DECAL/BLEND/REPLACE/ADD via the combine-word table. Images below
  8 px are replicated into an 8x8 storage (the hardware's size field starts
  at 8) and the texture coordinates scaled accordingly. Texture memory is an
  MBX buffer per texture (CACHED, cleaned before use).
- `glReadPixels` (RGBA/UNSIGNED_BYTE and the 16-bit formats; finishes the
  frame first), `glFlush`/`glFinish` (submit the scene so far; later draws
  continue in a new scene that loads the colour and depth buffers).
- Batching: one TA scene per frame. The whole frame's words go into one
  user buffer (grown as needed, 4 MiB cap) and one TA frame ioctl at
  `eglSwapBuffers`. State blocks are emitted only when the ISP/TSP/texture
  words change; triangles go into list blocks of 32 (`BLOCK_TRIS` in be_mbx.c).
- EGL 1.4 subset: `eglGetDisplay(EGL_DEFAULT_DISPLAY)`, Initialize/Terminate,
  two configs (XRGB8888 with a 24-bit depth buffer, id 1; without, id 2;
  `eglChooseConfig` orders by `EGL_DEPTH_SIZE`), GLES 1 contexts,
  window surfaces (page flips on three contiguous scan-out buffers with a
  real-time flip thread, like n72-ui; `eglSwapInterval` 0/1), pbuffers,
  `eglQuerySurface`, `eglGetError`, `eglGetProcAddress` (the platform and
  framebuffer-object extension functions; NULL for other names),
  `eglQueryString`, Wait*.

## What is not implemented, and why

- **GLES 2 / shaders**: the MBX Lite is a fixed-function core with a small
  vertex program processor (VGP) for which only Apple's microcode exists; no
  fragment programs. `eglCreateContext` with `EGL_CONTEXT_CLIENT_VERSION 2`
  fails with `EGL_BAD_CONFIG`.
- **Perspective-correct texturing**: the passthrough vertex format
  (`0, x, y, z, colour, u, v`) has no w / 1/w, so textures are interpolated
  affinely in screen space (visible on large, oblique faces; the real driver
  avoids this by running the whole transform on the VGP). The host rasteriser
  does the same, so host renders match.
- **Texture combine (`GL_COMBINE`)**: accepted, rendered as MODULATE. The
  hardware combine word is computed by MBXGLEngine's `_CalcCombineControlWord`;
  its encoding is not decoded.
- **Second texture unit**: state is kept for two units (`GL_MAX_TEXTURE_UNITS`
  = 2) but only unit 0 is rendered (unit 1 would need the 3 extra texture
  words, ISP bit 16 and the two-uv vertex format 0x22503).
- **Stencil, logic ops, multisample, two-sided lighting, compressed
  (paletted) textures, `glDrawTexOES`, multiple threads**:
  not available (stencil: no stencil buffer in this driver path; logic ops are
  accepted and ignored).
- **Partial colour masks**: GL fakes them with a dummy texture pass; only
  all-channels-off is honoured (ISP bit 8).
- **Depth/colour preservation across `eglSwapBuffers`**: `EGL_BUFFER_DESTROYED`.
- **Hardware fog, hardware scissor by default; hardware cull, lines and
  points**: culling, lines and points are always on the CPU (the switches
  are gone); the hardware scissor is in the experiment table, and the CPU
  version is the default because it is known to be right.
- `CLAMP_TO_EDGE` on images smaller than 8 px clamps at the replicated
  storage's edge (coordinates beyond [0,1] show the replica).

## Design notes

### Backend interface (`src/gl_context.h`, `struct be_ops`)

`begin(target)`, `clear(mask, colour, depth, rect)`, `state(be_state)`,
`draw(prim, be_vertex[], n, size)`, `flush` / `finish` / `end`, plus texture
storage (`tex_alloc` / `tex_free` / `tex_dirty` / `tex_index`: the backend
chooses the layout, linear or twiddled, and the front end converts pixels
into it). `be_vertex` is `x, y (down), z (0..1), ABGR colour, u, v` - exactly
the TA passthrough vertex. `be_state` is hardware-neutral (flags, GL-ordered
depth/alpha funcs, factor codes, texture object, env mode). The MBX backend
turns it into ISP/TSP/texture words; the software backend interprets it.

### Word encodings used by `be_mbx.c`

From `n72-ramboot/GPU.md` and the MBXGLEngine decompile (the latter marked
"untested" above):

- State block `0x10000063` (ISP, TSP, format, 0) / `0x10000067` (+3 texture
  words); scene preamble `0x10000010 0` + the PRN739 dummy triangle; scene end
  `0xf0000000`.
- ISP: `[31:29]` src factor, `[28:26]` dst factor (0 ZERO, 1 ONE, 2
  DST_COLOR/SRC_COLOR, 3 one-minus, 4 SRC_ALPHA, 5 1-SRC_ALPHA, 6 DST_ALPHA,
  7 1-DST_ALPHA), bit 25 blend unit (`0x22000000` = ONE/ZERO + on), bit 22
  Gouraud, 21 always, `[19:17]` texture passes, `[14:13]` object type (01
  translucent, 10 punch-through), `[11:9]` depth func (GL order), 8 no colour
  write, 7 no depth write, 5 SRC_ALPHA_SATURATE.
- TSP: `[31:29]` alpha func, `[28:21]` alpha ref, `[20:0]` BLEND env colour
  (A6 R5 G5 B5); `0xe0000000` = ALWAYS.
- Texture word 1: wrap `[31:30]` S / `[29:28]` T (10 clamp, 00 repeat),
  `[27:24]` log2 w - 3, `[23:20]` log2 h - 3, `[17:14]` format, bit 0 odd
  8-pixel stride unit; word 2: bit 31 bilinear, 30 trilinear (2 passes), 29
  mipmap, `[28:25]` level count (7), `[24:18]` linear stride / 16 px (0 =
  twiddled), `[17:0]` address >> 7; word 3: combine table `[class][env]`.
- Primitive headers: strip `0x48000000`, list `0x78020000`, line strip
  `0x68020000` + float half width, points `0xe8020000` + float half size, then
  the VGP enables word `0xb00e4000`; bits `[19:18]` cull, `[16:0]` polygon
  offset units; `2` ends a primitive within a block, `3` the block.
- Clears: full-screen strip (0,0) (2W,0) (0,2H) with ISP `0x22200e80`
  (colour), `0x22200f00` (depth, z = clear depth), `0x22200e00` (both).
- Draw-mask (hardware scissor): state `0x10000073`, ISP `0x22206f80`
  (clear) / `| 0x1000` (enable inside), format 3, vertices `0, x, y, 1.0`.

### Presentation

`src/present.h` defines the swappable presentation interface behind EGL
window surfaces: `init` (allocate N GPU-renderable colour buffers and fill
`present.buf[]` with `be_target`s: CPU mapping, GPU address, stride),
`acquire` (a buffer free for rendering; blocks until one is), `present(idx,
interval)`, `finish`, `destroy`. The EGL layer renders straight into the
acquired buffer (the TA target) and never copies. Implementations:
`present_kms` (`src/present_kms.c`, the preferred one): three contiguous MBX
buffers, exported as dma-bufs (`mbx_export`: PRIME from the render node),
imported as DRM framebuffers of `/dev/dri/card0` (the n72-clcd driver) and
flipped with `DRM_IOCTL_MODE_PAGE_FLIP` from a SCHED_FIFO thread that waits
for the flip's event, which comes at the vertical blank that shows the
buffer (the GL thread blocks in `acquire` only when all three are busy).
When the surface goes away and the DRM fd is closed, DRM gives the screen
back to the console. `present_copy` (`src/present_flip.c`: one buffer + a
2D-engine copy into the boot framebuffer); `present_mem` (host).
`gbm_surface`s (`src/gbm.c`) have their own ops, which hand the buffers to
the program.

Selection: `egl_plat_present()` in `src/egl_plat_mbx.c` returns
`present_copy_ops` for `N72_WINDOW_NO_FLIP` windows or with `N72_NOFLIP` set,
`present_kms_ops` when `/dev/dri/card0` exists (unless `N72_WINDOW_NO_KMS` or
`N72_NOKMS`), else `present_copy_ops`; a window whose KMS presenter fails
to initialise falls back to the copy. The GL side only sees `be_target`s.

The depth buffer stays an MBX allocation (it is never scanned out).

### Frame submission and hazards

- The scene is submitted at `eglSwapBuffers`, `glFlush`, `glFinish`,
  `glReadPixels`, when the word buffer hits its cap, and before the CPU
  modifies or deletes a texture that the pending scene references (the ioctl
  is synchronous, so afterwards the buffers are safe to touch). Later scenes
  of the same frame set `MBX_TA_DEPTH_LOAD` and keep the background load.
- Before the CPU writes or frees a texture's store it waits for the GPU only
  if the frame still rendering (asynchronous frames) used that texture
  (`be_ops.tex_sync`; the kernel finishes a job before it starts the next, so
  that is the last frame submitted). Render-target textures wait for whatever
  is rendering.
- Texture images are converted straight into their MBX buffer and cleaned
  (`MBX_SYNC_CLEAN`) before the first draw that uses them.

### Uploads

Stores are twiddled (Morton order: the MBX fetches them about twice as fast
as linear ones), CPU-cached and cleaned before use; render targets and
re-specified ARGB8888 streams (`gl_tex_make_rt`) are linear and uncached.
`store_rect` (`src/gl_texture.c`) has three ways in:

- **Word copies** when the client format is the store's bit for bit or the
  same bits moved (RGB565, LA88, A8, L8, BGRA8888; RGBA4444/5551 rotated,
  RGBA8888 with R and B swapped) and the client rows are word aligned. Into a
  linear store a row is one `memcpy` (or one word loop). Into a twiddled
  store the image goes in 4x4 blocks: a block is 16 consecutive texels of the
  store (one 32-byte line of 16-bit texels), put together from its four
  rows in registers and written front to back in whole words; texels outside
  whole blocks take the general path. A 256x224 RGB565 frame is 3584 blocks
  of 8 loads and 8 stores.
- **The general path**: a texel at a time through `read_gl_pixel` /
  `pixfmt_write` with a column table (formats that need arithmetic, RGB888,
  unaligned rows, images below 8 px). `N72_GLES_FAST_UPLOAD=0` sends
  everything this way (the host tests compare the stores of both).
- A texture whose level 0 is uploaded again and again in whole rows
  (`glTexSubImage2D` at x 0 over the full width and at least half the
  height, or `glTexImage2D` at one size) is a stream. It keeps its twiddled
  store: the upload is a word copy either way, and the GPU samples it every
  frame. `N72_GLES_STREAM_LINEAR=1` re-lays such a texture out linear in its
  own format (RGB565 stays 16-bit; the stride field of texture word 2) for
  comparing upload time against render time on the device.
  `N72_GLES_LOG_UPLOADS=1` prints what is uploaded and into which layout.
- Colour and depth targets are uncached GPU buffers (no sync needed; the
  scan-out buffers are `MBX_ALLOC_CONTIG`).

## Known problems

None are listed here now: the quad strips' diagonal (strips are `b c a d`
since 26bf965) and scenes over 65536 words (split into scenes at the
driver's limit, `N72_GLES_MAX_WORDS`) are fixed.

## Kernel changes that would help

1. **Parameter-buffer-full handling** (status 0x20): a partial render and
   resume, as iOS does, instead of failing the frame; or at least the PB high
   water mark in `mbx_ta_frame` so the list block size and the per-frame
   triangle budget can be tuned (large scenes will otherwise fail whole).
2. **A higher `MBX_TA_MAX_WORDS`** (65536 now) and a stream the driver does
   not have to copy: untransformed vertices for the VGP are more words than
   culled, clipped triangles, the TA phase costs about 80 ns a word, and a
   frame that does not fit one scene pays a whole extra render.
3. **A vblank wait without a flip** that returns the timestamp (exists as
   `MBX_FLIP_NONE | MBX_FLIP_VSYNC`), plus flip completion events on a pollable
   fd so the flip thread could be dropped.
