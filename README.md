# n72-gles: OpenGL ES 1.1 + EGL for the iPod touch 2G's PowerVR MBX Lite

A static `libGLESv1_CM` (with EGL in the same archive), and the shared
`libEGL.so.1` / `libGLESv1_CM.so.1` / `libgbm.so.1` for other programs, for Linux on the
iPod touch 2G (N72, S5L8720, ARM1176 + VFP, Alpine Linux armhf, musl). The GLES 1.1 Common
profile uses the PowerVR MBX Lite **VGPLite** vertex processor (`gl_vgp.c` + `be_mbx_tnl.c`) by default
for supported triangle/strip/fan draws, falling back to a software front end (state, matrices, per-vertex
transform and lighting, clipping) for unsupported draws. `be_mbx` builds the tile accelerator (TA) word
stream and submits it with the custom kernel driver's TA frame ioctl on its DRM render node (`/dev/dri/renderD*`,
driver `apple-mbx`); `be_sw` is a software rasteriser used by the host unit tests and host builds of the demos.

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
come from the kernel build's `make headers` output (`../build/linux/usr/include`
or `../build/linux-alpine/usr/include`), with `../linux/include/uapi` as the
fallback (`-idirafter`). `OPT=-O3` and `LTO=1` build the shared library
those ways (see `pgo/README`).

Host (macOS/Linux, software backend): `make host` builds
`build/host/bin/{es1tri,es1cube,es1gears,es1pixmap,es1blendz,n72gles_test}`; `make test` runs the
test suite (668 checks: transforms, clipping, lighting maths, textures,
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

If `es1tri` renders incorrectly, build with `N72_GLES_DEBUG=1` and run:
`N72_GLES_VERBOSE=2 ./es1tri -n 1` to dump every TA word of the scene to stderr,
or `N72_GLES_STATS=1` to print words / TA us / render us per scene.

### Hardware modes and demo flags

Everything in the default configuration uses word encodings verified directly on
the MBX hardware:

| Switch | What it tests | Expected |
| --- | --- | --- |
| `./es1cube -b -D` | blending without a depth buffer | cube blends cleanly (also A8 textures `-F a8 -b -D`) |
| `./es1cube -b` | blended objects in a scene with a depth buffer | blended objects share the scene and depth buffer |
| `./es1cube -b -A` | blended objects with `glDepthFunc(GL_ALWAYS)` | matches GL depth ordering |
| `./es1cube -b -Z` | depth writes kept on for the blended cube | depth buffer updated |
| `./es1cube -a` | alpha test: TSP bits 31:29 func, 28:21 ref; ISP bit 14 punch-through | dark checker squares are holes |
| `./es1cube -F 565` / `4444` / `5551` / `a8` / `l8` / `la88` / `rgb` | texture formats and combine-table class rows | matching checkerboard (`a8` with `-b`; `l8` grey) |
| `./es1cube -e replace` / `decal` / `blend` / `add` | texture environment combine words | replace/decal/blend/add modes match GL |
| `./es1cube -N` | GL_NEAREST (word 2 bit 31 clear) | blocky checker edges |
| `N72_GLES_TWIDDLE=0 ./es1cube` *(debug build)* | linear texture layout instead of default twiddled (Morton) layout | identical picture (slower texture fetches) |
| `./es1cube -m` | mip chain (levels concatenated after level 0, twiddled), Word 1 max-level `[12:9]`, filter bits 30:29, `D_ADJUST` 9 (7 trilinear), 2 passes for `*_MIPMAP_LINEAR` (`N72_GLES_MIPMAP=0` disables in debug builds) | smoother checkerboard at a distance |
| `./es1cube -w` / `-p` | lines / points (expanded to screen quads on CPU) | red/green edges / dots at corners |
| `N72_GLES_HW_SCISSOR=1` *(debug build)* + glScissor app | hardware draw-mask objects instead of CPU clipping | covered by host test suite |
| `N72_GLES_GUARD_PCT=0` *(debug build)* | no guard band: clip every triangle to viewport [25 %] | same picture |
| `./es1cube -g 160x240` | window smaller than display | cube in top-left quarter |
| `N72_NOFLIP=1 ./es1cube` | 2D-copy presentation instead of page flips | same, possible tearing |
| `./es1tri -D` | no depth buffer | same triangle |

Polygon offset (header bits 16:0, `glPolygonOffset` units) is also supported.

### Hardware transform & lighting (enabled by default)

Draws that the MBX VGPLite vertex processor can handle go to it untransformed:
client arrays, vertex program, matrices, and light constants are streamed to the
hardware, which transforms, lights, clips, and culls them. Everything else uses
the CPU front-end path automatically per draw.

- **Goes to VGPLite**: triangles, strips and fans; smooth shading or one
  colour; float / fixed / short positions, normals and texture coordinates;
  ubyte / float / fixed colours; an affine texture matrix on unit 0; up to
  eight directional lights with ambient, diffuse and specular, colour
  material, NORMALIZE and RESCALE_NORMAL; back face culling; depth range;
  viewport/scissor draw masks where cheap.
- **Stays on the CPU**: points and lines, fog, the user clip plane, flat
  shading with varying colours, positional and spot lights, byte arrays,
  projective texture coordinates.
- Textures and colours are interpolated perspective-correct on VGPLite
  (hardware receives `w`); CPU passthrough vertices are affine.

Diagnostic environment variables (available when built with `N72_GLES_DEBUG=1`):

| Variable | Effect |
| --- | --- |
| `N72_GLES_STATS=1` | print TA word count, TA/render time, ioctl time per scene |
| `N72_GLES_VGP_STATS=1` | print draws/vertices per path, CPU fallback reasons, depth-scene stats, and 120-frame timeline averages |
| `N72_GLES_STATE_STATS=1` | every 20000 draws, print draws/vertices/area by render state |
| `N72_GLES_VERBOSE=1/2` | dump scene headers (`1`) or full TA stream words (`2`) |
| `N72_GLES_VGP=0` | force CPU transform & lighting fallback |
| `N72_GLES_VGP_STRIPS=0` / `VGP_MESH=0` / `VGP_QUADS=0` | disable strip/mesh/quad chaining optimizations |
| `N72_GLES_ASYNC=0` | force synchronous TA frames (default 1 in release & debug) |
| `N72_GLES_SMALL_FRAMES=0` | disable dirty-bounding-box sub-frame rendering (default 1) |
| `N72_GLES_HW_SCISSOR` / `N72_GLES_VP_SCISSOR` | `0` never, `1` always, `2` (default) where cheap |
| `N72_GLES_MAX_WORDS` | override TA split word limit (default `262144`) |

Runtime environment variables (always active):

| Variable | Effect |
| --- | --- |
| `N72_NOKMS=1` / `N72_NOFLIP=1` | disable KMS / page flips, use 2D copy into boot framebuffer |
| `N72_EGL_WIDTH`, `N72_EGL_HEIGHT` | host builds: screen dimensions (default 320x480) |
| `N72_GLES_PGO_SKIP=seconds` | delay PGO counter collection (`PGO_GEN=1` builds only) |

`tests/vgp_device.c` (static, offscreen pbuffers) renders sixteen scenes with
both CPU and VGPLite paths, compares the images, and reports timing:

    ./vgp_device [-n frames] [-R rings -S segments] [-x copies] [-s scene] [-o prefix]

### Pixmap surfaces and `libn72mbxmem.a`

`eglCreatePixmapSurface(dpy, config, &n72_native_pixmap, NULL)` renders into
an MBX buffer owned by the caller (see `include/n72egl.h`). Programs that use
the `mbx_*` buffer/2D/blit helpers directly without EGL/GLES include
`<n72mbxmem.h>` and link `libn72mbxmem.a` cleanly against `<drm/apple_mbx_drm.h>`.
`./es1pixmap` exercises pixmap rendering and optional 2D copy (`-s`).

## Third-party programs: shared libraries, GBM, SDL2

`make` also builds `build/libn72gles.so.1`, one shared library (GL, EGL and
GBM share state) that `make install DESTDIR=… PREFIX=/usr` installs under the
standard names `libEGL.so.1`, `libGLESv1_CM.so.1` and `libgbm.so.1`
(symlinks), with the headers (`EGL/`, `GLES/`, `KHR/`, `gbm.h`, `n72egl.h`)
and `egl.pc`, `glesv1_cm.pc`, `gbm.pc`. The exported ABI is `gl*`, `egl*`,
`gbm_*` and `n72_egl_*` (`src/exports.map`); it needs only libc and libm.
The initramfs and rootfs packaging (`n72-alpine/build.sh`) install them into `/usr/lib`.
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
- **SDL2** (`n72-alpine/aports/sdl2/`): SDL 2.26.5 built
  with only the kmsdrm video driver, GLES1 and evdev input, linked against
  Alpine's libdrm and these libraries; it runs SDL's own `test/testgles.c`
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
  GL_EXT_unpack_subimage GL_IMG_texture_compression_pvrtc`), `glHint`.
- Matrix stacks (modelview 16, projection 2, texture 2 per unit), Ortho,
  Frustum, Translate/Rotate/Scale, Load/Mult, Push/Pop; the MVP and the
  normal matrix are cached between draws.
- Vertex arrays (`glVertexPointer` 2-4 x BYTE/SHORT/FIXED/FLOAT, normals,
  colours UNSIGNED_BYTE/FIXED/FLOAT, texcoords, `glPointSizePointerOES`),
  VBOs (`GL_ARRAY_BUFFER`, `GL_ELEMENT_ARRAY_BUFFER`), `glDrawArrays` and
  `glDrawElements` (UNSIGNED_BYTE/SHORT) for all seven primitive modes.
- Per-vertex transform: VGPLite hardware T&L (`gl_vgp.c` + `be_mbx_tnl.c`) by
  default for triangles, strips, and fans; CPU fallback (VFP floats) for
  unsupported draws, clipping in clip space against the 6 frustum planes
  (with a guard band when the viewport covers the target), the scissor box
  (as clip planes) and `GL_CLIP_PLANE0`, perspective divide, viewport and
  depth range, culling, flat shading (provoking vertex colour), and points/lines
  as screen-space quads.
- Lighting: up to 8 lights (directional on VGPLite; directional/point/spot on
  CPU fallback), attenuation, ambient, diffuse, specular (non-local viewer),
  emission, `GL_COLOR_MATERIAL`, `GL_NORMALIZE`, `GL_RESCALE_NORMAL`,
  `GL_LIGHT_MODEL_AMBIENT`.
- Fog (LINEAR/EXP/EXP2) per vertex: for untextured geometry it is folded into
  the vertex colour (exact per vertex); for textured geometry a second,
  blended pass with the fog colour is drawn, because the
  TA passthrough vertex format has no fog slot (fog draws currently fall back
  to the CPU front end instead of VGPLite).
- Raster state: depth test/func/mask, clears (colour/depth, honouring the
  scissor and the masks; by full-screen or rectangle primitives), blending
  (all `glBlendFunc` factor pairs), alpha test, cull/front face, scissor,
  colour mask (all-or-nothing: partial channel masks are not available
  without a dummy texture pass), polygon offset units, `glLineWidth`,
  `glPointSize`, point parameters.
- Textures: RGBA8888, RGB888 (stored as ARGB8888), RGB565, RGBA4444,
  RGBA5551 (stored as ARGB4444 / ARGB1555), PVRTC 2bpp/4bpp RGB/RGBA
  (`GL_IMG_texture_compression_pvrtc`), LUMINANCE, ALPHA, LUMINANCE_ALPHA;
  `glTexSubImage2D`, `glCompressedTexImage2D`, `glCopyTex[Sub]Image2D`
  (through a read-back), REPEAT / CLAMP_TO_EDGE, NEAREST / LINEAR,
  GL_GENERATE_MIPMAP (levels built on the CPU), env modes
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

### Hardware limits of the PowerVR MBX Lite

- **GLES 2 / fragment shaders**: the MBX Lite is a fixed-function pixel core
  with a small vertex program processor (VGPLite, `vgp.bin` microcode); there
  are no programmable fragment programs. `eglCreateContext` with
  `EGL_CONTEXT_CLIENT_VERSION 2` fails with `EGL_BAD_CONFIG`.
- **3D bitwise logic ops (`glLogicOp`)**: the 3D TSP blend unit only performs
  arithmetic blending (bitwise ROPs exist only in the 2D engine); `glLogicOp`
  is accepted and ignored.
- **Native per-channel colour masks**: ISP only has a single "disable all
  colour writes" bit (bit 8); arbitrary per-channel masks would require a
  multi-pass/dummy-texture workaround. Only all-channels-off is honoured.
- **Native textures smaller than 8x8**: hardware texture size fields encode
  `log2(dim) - 3` (minimum 8 px), so `< 8 px` textures are replicated to 8x8
  storage and `CLAMP_TO_EDGE` clamps at the replica's edge (coordinates beyond
  `[0, 1]` show the replica).

### Supported by MBX Lite / VGPLite hardware (or driver-feasible), not yet in `n72-gles`

- **Second texture unit (multitexturing)**: MBX Lite supports multi-pass
  texturing (ISP bits `[19:17]`, extra texture words, two-UV vertex format
  `0x22503`, and `VGP_OT1` in `vgp_asm.h`). `n72-gles` keeps state for two
  units (`GL_MAX_TEXTURE_UNITS = 2`) but emits only unit 0.
- **Texture combine (`GL_COMBINE`, including `DOT3`)**: MBX Lite's TSP word 3 is
  a programmable texture combiner; `n72-gles` maps the 5 standard
  `GL_TEX_ENV_MODE` modes and treats `GL_COMBINE` as `MODULATE`.
- **Hardware stencil buffer**: MBX Lite's ISP has an on-chip 8-bit tile
  stencil buffer alongside 24-bit depth, but neither `apple-mbx-ta.c` nor
  `be_mbx.c` configures stencil storage/ISP words (`GL_STENCIL_TEST` is
  tracked and ignored).
- **Hardware fog**: MBX Lite has native hardware fog (ISP bits `[24:23]` plus
  VGPLite fog output); `n72-gles` currently falls back to CPU T&L and uses a
  second blended pass for textured fog.
- **Hardware MSAA (on-chip tile FSAA)**: MBX Lite supports on-chip tile
  supersampling/FSAA in hardware, not yet wired in the kernel/userspace TA path.
- **Hardware lines & points**: TA supports native line-strip (`0x68020000` +
  half width) and point (`0xe8020000` + half size) headers; `n72-gles`
  expands lines and points into quads on the CPU.
- **User clip planes on VGPLite**: VGPLite supports hardware user clip planes
  (`VGP_OCLIP` and `vgp_enables(..., user_clip_planes)`), though `GL_CLIP_PLANE0`
  currently falls back to CPU clipping.
- **Destination alpha (`EGL_ALPHA_SIZE`)**: MBX Lite supports `ARGB8888` render
  targets and `DST_ALPHA`/`ONE_MINUS_DST_ALPHA` blend factors, but EGL configs
  currently report `EGL_ALPHA_SIZE = 0`.
- **Affine texturing on CPU-fallback draws**: the default VGPLite hardware T&L
  path already performs **perspective-correct** texturing and colour
  interpolation (passing `w`); only draws that fall back to the CPU passthrough
  vertex format (`0, x, y, z, colour, u, v`) are affine (matching `be_sw` for
  host parity).
- **Software/driver-only omissions**: GLES 1.1 paletted compressed textures
  (`GL_PALETTE*_OES`, typically CPU-unpacked at upload — hardware PVRTC
  2bpp/4bpp *is* implemented), two-sided lighting, `glDrawTexOES`,
  `EGL_BUFFER_PRESERVED` across `eglSwapBuffers` (`EGL_BUFFER_DESTROYED` is
  reported), and multi-threaded GL contexts.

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

Hardware TA stream words emitted by `be_mbx.c`:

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
  `[27:24]` log2 w - 3, `[23:20]` log2 h - 3, `[17:14]` format, `[12:9]`
  max mip level (`levels - 1`), bit 0 odd 8-pixel stride unit; word 2: bit
  31 bilinear, 30 trilinear (2 passes), 29 mipmap, `[28:25]` `D_ADJUST` LOD
  bias (9 twiddled, 7 linear or trilinear), `[24:18]` linear stride / 16 px
  (0 = twiddled), `[17:0]` address >> 7; word 3: combine table `[class][env]`.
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
  unaligned rows, images below 8 px). (`N72_GLES_FAST_UPLOAD=0` in debug/host
  builds forces this path so tests can verify parity.)
- A texture whose level 0 is uploaded repeatedly in whole rows
  (`glTexSubImage2D` at x 0 over the full width and at least half the
  height, or `glTexImage2D` at one size) keeps its twiddled store except for
  re-specified ARGB8888 streams (`gl_tex_make_rt`), which move to linear
  uncached memory for fast row copies.
- Colour and depth targets are uncached GPU buffers (no sync needed; the
  scan-out buffers are `APPLE_MBX_BO_CONTIG`).

## Known problems

None currently listed: quad strip diagonals (`b c a d`) and large streams (split
across scenes at `262144` words) are resolved.

## Kernel changes that would help

1. **Zero-copy large TA streams / larger `MBX_TA_MAX_WORDS`** (`262144` now)
   to reduce scene splits on dense untransformed VGPLite meshes.
2. **Vblank wait without a flip** plus pollable flip completion events on an fd.
