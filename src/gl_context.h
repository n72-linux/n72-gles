/* SPDX-License-Identifier: MIT */
/*
 * n72-gles: internal context, state and backend interface.
 *
 * The front end (gl_*.c) keeps GLES 1.1 state, transforms, lights and clips
 * on the CPU and hands screen-space primitives to a backend (be_mbx.c for
 * the MBX tile accelerator, be_sw.c for a software rasteriser used by the
 * host tests).
 */
#ifndef GL_CONTEXT_H
#define GL_CONTEXT_H

#include <limits.h>
#include <pthread.h>
#include <stdint.h>
#include <stddef.h>
#ifndef GL_GLEXT_PROTOTYPES
#define GL_GLEXT_PROTOTYPES 1	/* the OES functions this library implements */
#endif
#include <GLES/gl.h>
#include <GLES/glext.h>

#define GLES_MAX_LIGHTS		8
#define GLES_MAX_TEX_UNITS	2	/* state for two; the backends draw unit 0 */
#define GLES_MAX_CLIP_PLANES	1
#define GLES_MV_STACK		16
#define GLES_PROJ_STACK		2
#define GLES_TEX_STACK		2
#define GLES_MAX_TEX_SIZE	1024
#define GLES_MAX_RB_SIZE	1024
#define GLES_MAX_VIEWPORT	1024

/* ------------------------------------------------------------- vectors */

typedef float vec4[4];
typedef float mat4[16];		/* column major, as GL */

/* ------------------------------------------------- backend-facing types */

/* A vertex in window space: x right, y DOWN from the top of the target. */
struct be_vertex {
	float x, y, z;		/* z in [0, 1] */
	uint32_t abgr;		/* colour, red in the low byte */
	float u, v;		/* texture stage 0, in texture units (0..1 = once) */
	float u1, v1;		/* texture stage 1 (when BE_TEXTURE1) */
};

/* Primitive kinds a backend draws (after CPU clipping). */
enum be_prim {
	BE_TRIANGLES,
	BE_LINES,
	BE_LINE_STRIP,
	BE_POINTS,
};

/* Flags in be_state.flags */
#define BE_CLEAR_MASKED	(1u << 30)	/* be_ops.clear mask: colour clear under a partial glColorMask */
#define BE_DEPTH_TEST	(1u << 0)
#define BE_DEPTH_WRITE	(1u << 1)
#define BE_BLEND	(1u << 2)
#define BE_ALPHA_TEST	(1u << 3)
#define BE_TEXTURE	(1u << 4)
#define BE_COLOR_WRITE	(1u << 5)
#define BE_SMOOTH	(1u << 6)	/* Gouraud (else flat: all vertices carry the same colour anyway) */
#define BE_TEXTURE1	(1u << 7)	/* second texture stage active (FMT_XYZCUV2) */
#define BE_STENCIL	(1u << 8)	/* software backend only (MBX Lite has no HW stencil) */
#define BE_POLY_OFFSET	(1u << 9)
#define BE_LOGIC_OP	(1u << 10)	/* GL_COLOR_LOGIC_OP active (overrides BE_BLEND) */

struct gl_texture;

/* GL_COMBINE state for one texture stage. */
struct be_tex_combine {
	uint8_t rgb_op;		/* 0 REPLACE, 1 MODULATE, 2 ADD, 3 ADD_SIGNED, 4 INTERPOLATE, 5 SUBTRACT, 6 DOT3_RGB, 7 DOT3_RGBA */
	uint8_t alpha_op;	/* 0 REPLACE, 1 MODULATE, 2 ADD, 3 ADD_SIGNED, 4 INTERPOLATE, 5 SUBTRACT */
	uint8_t src_rgb[3];	/* 0 PRIMARY_COLOR, 1 PREVIOUS, 2 TEXTURE, 3 CONSTANT */
	uint8_t src_alpha[3];
	uint8_t op_rgb[3];	/* 0 SRC_COLOR, 1 ONE_MINUS_SRC_COLOR, 2 SRC_ALPHA, 3 ONE_MINUS_SRC_ALPHA */
	uint8_t op_alpha[3];	/* 2 SRC_ALPHA, 3 ONE_MINUS_SRC_ALPHA */
	uint8_t rgb_scale;	/* 0 = 1x, 1 = 2x, 2 = 4x */
	uint8_t alpha_scale;	/* 0 = 1x, 1 = 2x, 2 = 4x */
};

struct be_state {
	uint32_t flags;
	uint8_t depth_func;	/* 0 NEVER .. 7 ALWAYS, GL order */
	uint8_t blend_src;	/* GL enum - 0x300 (0x300..0x308), or 0/1 for ZERO/ONE: see be_blend_code */
	uint8_t blend_dst;
	uint8_t alpha_func;	/* 0..7 */
	uint8_t alpha_ref;	/* 0..255 */
	uint8_t tex_env;	/* 0 MODULATE 1 DECAL 2 BLEND 3 REPLACE 4 ADD 5 COMBINE */
	uint8_t tex1_env;
	uint8_t color_disable;	/* 4-bit write-disable mask: bit 0=R, 1=G, 2=B, 3=A (0 = all enabled) */
	uint8_t logic_op;	/* 0..15 (GL_CLEAR..GL_SET - GL_CLEAR) when BE_LOGIC_OP */
	int16_t poly_offset;	/* units, clamped */
	uint32_t env_color;	/* stage 0 env colour, ABGR */
	uint32_t env_color1;	/* stage 1 env colour, ABGR */
	struct gl_texture *tex;	/* stage 0's texture when BE_TEXTURE */
	struct gl_texture *tex1;/* stage 1's texture when BE_TEXTURE1 */
	uint32_t tex_gen;	/* tex->gen when BE_TEXTURE (catches parameter/storage changes on the same texture) */
	uint32_t tex1_gen;
	struct be_tex_combine combine[2];
	int scissor_x, scissor_y, scissor_w, scissor_h;	/* in target pixels, y down; w <= 0: off */
	uint8_t stencil_func;	/* 0..7 */
	uint8_t stencil_ref;
	uint8_t stencil_val_mask;
	uint8_t stencil_writemask;
	uint8_t stencil_fail, stencil_zfail, stencil_zpass;
};

/* Hardware pixel formats a texture is stored in (also what be_sw samples). */
enum be_texfmt {
	BE_TEX_ARGB8888,	/* also RGB888 with alpha 0xff */
	BE_TEX_RGB565,
	BE_TEX_ARGB4444,
	BE_TEX_ARGB1555,
	BE_TEX_A8,
	BE_TEX_L8,
	BE_TEX_LA88,		/* L in the low byte */
	BE_TEX_PVRTC2,		/* 2bpp PVRTC (IMG_texture_compression_pvrtc) */
	BE_TEX_PVRTC4,		/* 4bpp PVRTC (IMG_texture_compression_pvrtc) */
};

/* Combine class for the TSP combine table: 0 A, 1 L, 2 LA, 3 RGB, 4 RGBA */
#define BE_TEXCLASS_A	0
#define BE_TEXCLASS_L	1
#define BE_TEXCLASS_LA	2
#define BE_TEXCLASS_RGB	3
#define BE_TEXCLASS_RGBA 4

/*
 * What a buffer holds outside the part scenes have drawn into: every pixel
 * outside [0, w) x [0, h) (memory order) has the colour abgr, as a full clear
 * left it. Lets a scene be rendered at the size of what it changes (be_mbx,
 * N72_GLES_SMALL_FRAMES); whoever writes the buffer otherwise clears valid.
 */
struct be_extent {
	int valid;
	uint32_t w, h, abgr;
};

/* A render target as the backend sees it. */
struct be_target {
	void *cpu;		/* CPU mapping (uncached) of the colour buffer */
	uint32_t gpu;		/* GPU address (MBX) */
	uint32_t handle;	/* MBX buffer handle (for sync/free) */
	uint32_t width, height, stride;	/* stride in bytes */
	void *depth_cpu;	/* NULL: no depth buffer */
	uint32_t depth_gpu, depth_handle, depth_size;
	uint8_t *stencil_cpu;	/* software backend 8-bit stencil buffer (MBX Lite has no HW stencil) */
	int no_alpha;		/* 1 for XRGB8888 / RGB888 targets (GL_ALPHA_BITS = 0) */
	int samples;		/* 0, 2, or 4 (hardware MSAA backing size scale_x * width x scale_y * height) */
	int scale_x, scale_y;	/* 1, 1 normally; 2, 1 for 2x MSAA; 2, 2 for 4x MSAA */
	int y_up;		/* framebuffer objects: row 0 is the bottom (GL order), not the top */
	uint8_t rot;		/* 0: identity, 1: 90 CW, 2: 180, 3: 90 CCW (target orientation relative to app) */
	int cached;		/* colour buffer mapped CPU-cached: flush before the CPU reads it */
	int undefined;		/* colour contents undefined (swapped, discarded, new): the next scene need not load them */
	int sync;		/* submit synchronously: an external pixmap its owner reads back at once */
	struct be_extent *ext;	/* NULL: every scene covers the target (windows, pixmaps, renderbuffers) */
	/*
	 * Window surfaces that take their colour buffer when a frame begins
	 * (present_ops.late_acquire): called before a frame opens on the window;
	 * fills cpu/gpu/handle/stride. Nonzero: no buffer, nothing is drawn. NULL: none.
	 */
	int (*prepare)(struct be_target *);
};

/*
 * Hardware transform & lighting (optional; MBX VGPLite vertex processor).
 * The front end hands over the client arrays as they are plus the matrices
 * and light constants; the backend clips, culls and lights. Triangles only.
 */
struct be_tl_attr {
	const uint8_t *ptr;	/* element 0 (NULL: attribute not used) */
	int stride;		/* bytes between elements (0: one value for every vertex) */
	uint8_t type;		/* VGP input type: 1-4 floats, 5 four normalised ubytes, 7/8 two/four shorts, 9-12 one to four 16.16 */
	uint8_t bytes;		/* bytes of an element */
	uint8_t words;		/* words it takes in the stream */
	uint32_t fill;		/* value of the last word before the element is copied over it (padding) */
};

struct be_tl_light {
	float dir[4];		/* eye space, normalised, towards the light (w = 0) */
	float half[4];		/* normalised dir + (0, 0, 1): viewer at infinity */
	float diffuse[4];	/* light diffuse (colour material) or material * light; w = 0 */
	float specular[4];	/* material specular * light specular; w = 0 */
};

#define BE_TL_LIT		(1u << 0)	/* lighting: nrm, nmat, base, lights */
#define BE_TL_COLOR_MATERIAL	(1u << 1)	/* lit: ambient and diffuse material = the colour array */
#define BE_TL_NORMALIZE		(1u << 2)
#define BE_TL_SPECULAR		(1u << 3)
#define BE_TL_TEX		(1u << 4)	/* texture coordinates for unit 0 */
#define BE_TL_CULL_CW		(1u << 5)	/* cull triangles that are clockwise in the target */
#define BE_TL_CULL_CCW		(1u << 6)
#define BE_TL_TEX_PLAIN		(1u << 7)	/* identity tex matrix and 1:1 storage scale (skip tex_rows) */
#define BE_TL_TEX1		(1u << 8)	/* texture coordinates for stage 1 */
#define BE_TL_TEX1_PLAIN	(1u << 9)	/* stage 1 identity tex matrix and 1:1 scale */
#define BE_TL_CLIP0		(1u << 10)	/* user clip plane 0 in object space */
#define BE_TL_FOG_LINEAR	(1u << 11)
#define BE_TL_FOG_EXP		(1u << 12)
#define BE_TL_FOG_EXP2		(1u << 13)
#define BE_TL_FOG_MASK		(7u << 11)

struct be_tl {
	uint32_t flags;
	const float *mvp;		/* column major */
	float nmat[12];			/* eye normal = nmat (three rows of four) * (normal, 1): the fourth column is the bias of normalised shorts */
	float vp[6];			/* window transform: x offset, x scale, y offset, y scale, z offset, z scale */
	float color[4];			/* unlit without a colour array */
	float tex_rows[8];		/* u = row 0 . (s t r q), v = row 1 . (s t r q); storage scale included */
	float tex1_rows[8];		/* stage 1 tex_rows */
	float clip_plane0[4];		/* user clip plane 0 in object space */
	float mv_z[4];			/* modelview row 2 for eye_z = mv_z . (x y z 1) */
	float fog_params[4];		/* [0]=end/(end-start), [1]=-1/(end-start), [2]=dens*log2e, [3]=dens*sqrt(log2e) */
	uint32_t fog_color;		/* fog colour, ABGR with top byte 0x80 */
	float prim_size;		/* line width or point size in target pixels */
	float base[4];			/* lit: colour before the lights, alpha (colour material: scene + light ambient, 1) */
	float emission[4];		/* colour material: added to colour * base; w = 0 */
	float shininess;
	int nlights;
	struct be_tl_attr pos, nrm, col, tex, tex1;
	GLenum mode;			/* GL_TRIANGLES, GL_TRIANGLE_STRIP, GL_TRIANGLE_FAN */
	int first, count;
	const uint8_t *idx8;
	const uint16_t *idx16;
	struct be_tl_light light[GLES_MAX_LIGHTS];	/* nlights of them are set; last, so that a draw clears only what is before */
};

struct backend;

struct be_ops {
	const char *name;
	/* Textures: storage is laid out by the backend (linear or twiddled). */
	int (*tex_alloc)(struct backend *, struct gl_texture *);	/* sizes/levels set; fills tex->store */
	void (*tex_free)(struct backend *, struct gl_texture *);
	void (*tex_dirty)(struct backend *, struct gl_texture *);	/* CPU wrote tex->store */
	/* the CPU is about to write or free tex->store: wait while a frame still rendering
	 * samples (or renders into) it; may be NULL (then sync) */
	void (*tex_sync)(struct backend *, struct gl_texture *);
	uint32_t (*tex_index)(const struct gl_texture *, int level, int x, int y);	/* pixel index in level */
	/* Frames */
	void (*begin)(struct backend *, struct be_target *);
	void (*clear)(struct backend *, uint32_t mask, uint32_t abgr, float depth,
		      int x, int y, int w, int h);	/* rect in target pixels, y down */
	void (*state)(struct backend *, const struct be_state *);
	void (*draw)(struct backend *, enum be_prim, const struct be_vertex *, int n, float size);
	void (*draw_quad)(struct backend *, const struct be_vertex q[4], int exact_nearest);
	int (*flush)(struct backend *);		/* submit what is pending; the target stays bound */
	int (*finish)(struct backend *);	/* flush and wait */
	void (*end)(struct backend *);		/* finish + unbind */
	/* the CPU is about to read t's colour buffer (after finish): make it coherent; may be NULL */
	void (*target_cpu_read)(struct backend *, struct be_target *);
	/* wait until no frame is rendering any more (asynchronous backends); may be NULL */
	void (*sync)(struct backend *);
	/* before the display scans out the buffer at gpu; may be NULL (then sync) */
	void (*sync_scanout)(struct backend *, uint32_t gpu);
	/* copy w x h pixels at (sx, sy) of an ARGB8888 target into level 0 of a
	 * linear ARGB8888 texture (t->rt), rows as stored; 0 done, -1 not here */
	int (*copy_to_tex)(struct backend *, const struct be_target *src, int sx, int sy, int w, int h,
			   struct gl_texture *t);
	/* hardware transform & lighting (after state()); 0 drawn, -1 not possible: use draw(); may be NULL */
	int (*draw_tl)(struct backend *, const struct be_tl *);
	/* resolve multisample src target to single-sample dst target; returns 0 or -1 */
	int (*resolve_msaa)(struct backend *, struct be_target *src, struct be_target *dst);
	void (*destroy)(struct backend *);
};

struct backend {
	const struct be_ops *ops;
	struct be_target *target;
	int frame_open;
	uint32_t frame_id;	/* id of the open (or next) frame, never 0; textures record it in used_frame */
	/*
	 * Where triangles can put pixels, from the front end (the viewport and
	 * the scissor box, both of which it clips to): [0, ext_w) x [0, ext_h)
	 * of the target in memory order. 0: anywhere.
	 */
	uint32_t ext_w, ext_h;
	int small_frames;	/* a scene that changes a corner of a texture is submitted as a frame of that corner */
	/*
	 * Counts the times the backend forgot the state it sent (a new scene, a
	 * state block of its own: a mask, a clear, a T&L state): the front end
	 * sends its state again only when this or its own state changed.
	 */
	uint32_t state_epoch;
	uint8_t clear_color_mask;		/* 4-bit write mask for be_ops.clear with BE_CLEAR_MASKED */
	uint8_t clear_stencil, clear_stencil_mask;	/* for be_ops.clear with GL_STENCIL_BUFFER_BIT */
	/* statistics for demos */
	uint32_t stat_tris, stat_words;
	uint32_t stat_ta_us, stat_render_us;
};

#pragma GCC visibility push(hidden)
struct backend *be_mbx_create(int mbx_fd);
struct backend *be_sw_create(void);
#pragma GCC visibility pop

/* ------------------------------------------------------------ textures */

struct gl_texture {
	GLuint name;
	uint8_t gen_only;		/* from glGenTextures, not bound yet: not a texture to glIsTexture */
	int w, h;			/* level 0, as given to glTexImage2D */
	int sw, sh;			/* storage size: at least 8 (images below 8 px are replicated) */
	int lw, lh;			/* log2 of the storage size */
	float u_scale, v_scale;		/* w / sw, h / sh: applied to texture coordinates */
	int levels;			/* levels present (1 unless mipmapped) */
	uint16_t mip_mask;		/* levels defined (bit i = level i) */
	enum be_texfmt fmt;
	int texclass;			/* BE_TEXCLASS_* */
	GLenum gl_format;		/* as uploaded */
	GLenum min_filter, mag_filter, wrap_s, wrap_t;
	GLboolean generate_mipmap;
	GLint crop_rect[4];		/* GL_OES_draw_texture */
	int complete;
	/* storage */
	void *store;			/* pixels, backend layout */
	void *cpu_backup;		/* host RAM copy while evicted from MBX MMU */
	uint32_t store_size;		/* bytes */
	uint32_t level_off[11];		/* byte offset of each level */
	uint32_t gpu, handle;		/* MBX */
	uint32_t lru_seq;		/* monotonic use sequence for LRU residency */
	int twiddled;
	int has_alpha;			/* some texel uploaded so far is not fully opaque (or unknown: render targets) */
	int rt;				/* attached to a framebuffer object: linear ARGB8888, uncached */
	int linear_stride;		/* explicit linear stride in pixels (0 = use mbx_level_stride) */
	struct be_extent ext;		/* as a render target (be_target.ext) */
	int uploads;			/* level-0 re-uploads into the same storage (streamed textures) */
	uint32_t used_frame;		/* backend frame number that last referenced it */
	uint32_t gen;			/* bumped on parameter/storage changes (detected by gl_update_bstate) */
	uint8_t evicted;		/* 1: resident in cpu_backup instead of GPU storage */
	int dirty;
	struct gl_texture *next;	/* hash chain */
};

/* ------------------------------------------------------------- arrays */

struct gl_array {
	GLint size;
	GLenum type;
	GLsizei stride;			/* as given */
	GLsizei real_stride;		/* bytes between elements */
	const void *ptr;		/* client pointer or offset */
	GLuint buffer;			/* bound VBO at gl*Pointer time */
	GLboolean enabled;
};

struct gl_buffer {
	GLuint name;
	void *data;
	GLsizeiptr size;
	GLenum usage;
	uint8_t gen_only;		/* from glGenBuffers, not bound yet */
	struct gl_buffer *next;
};

/* ------------------------------------------------------------- lights */

struct gl_light {
	vec4 ambient, diffuse, specular;
	vec4 position;			/* eye space */
	float spot_dir[3];		/* eye space */
	float spot_exp, spot_cutoff;
	float att[3];			/* constant, linear, quadratic */
	/* derived */
	float spot_cos;
	int enabled;
};

struct gl_material {
	vec4 ambient, diffuse, specular, emission;
	float shininess;
};

/* ------------------------------------------- framebuffer objects (OES) */

/* Render target memory, provided by EGL (the display's platform layer). */
struct gl_rt_ops {
	int (*color_alloc)(void *opaque, struct be_target *t, uint32_t w, uint32_t h);
	void (*color_free)(void *opaque, struct be_target *t);
	int (*depth_alloc)(void *opaque, struct be_target *t);	/* for t->width x t->height */
	void (*depth_free)(void *opaque, struct be_target *t);
	int (*stencil_alloc)(void *opaque, struct be_target *t);
	void (*stencil_free)(void *opaque, struct be_target *t);
};

struct gl_renderbuffer {
	GLuint name;
	uint8_t gen_only;		/* from glGenRenderbuffersOES, not bound yet */
	GLenum format;			/* 0 until RenderbufferStorage */
	int w, h;
	int samples, scale_x, scale_y;
	struct be_target store;		/* colour: cpu/gpu/handle/stride; depth: depth_* */
	struct be_target *win;		/* n72 window-backed: draws go to this window surface's current buffer */
	uint8_t win_rot;		/* 0: identity, 1: 90 CW, 2: 180, 3: 90 CCW */
	struct gl_renderbuffer *next;
};

struct gl_framebuffer {
	GLuint name;
	uint8_t gen_only;		/* from glGenFramebuffersOES, not bound yet */
	GLuint color_rb, color_tex, depth_rb, stencil_rb;	/* attachments (0 = none) */
	int color_level;
	struct be_target target;	/* composed from the attachments when complete */
	GLenum status;			/* GL_FRAMEBUFFER_COMPLETE_OES or why not */
	int dirty;			/* attachments changed: recompose */
	unsigned win_gen;		/* window-backed colour: gl_window_gen when composed (0: not window-backed) */
	struct gl_framebuffer *next;
};

/* -------------------------------------------- shared objects (share groups) */

/* Texture and buffer objects of a share group (EGL share_context). Every
 * member context is listed so that deleting an object can clear all their
 * bindings to it. */
#define GLES_MAX_SHARE_MEMBERS 8
struct gl_shared {
	pthread_mutex_t lock;
	int refs;
	/*
	 * Sticky once a second context joins in gl_context_share() (release store):
	 * hot-path lookups skip sh->lock while 0, assuming sharing is wired up
	 * before concurrent object mutations across threads.
	 */
	int shared;
	struct gl_texture *tex_hash[64];
	GLuint next_tex_name;		/* the lowest name that may be free (glGenTextures) */
	uint32_t lru_seq;		/* monotonic texture use counter */
	struct gl_buffer *buffers[64];	/* hash */
	GLuint next_buffer_name;	/* the same for buffers */
	struct gl_context *members[GLES_MAX_SHARE_MEMBERS];
	int nmembers;
};

/* ---------------------------------------------------------- the context */

struct gl_context {
	GLenum error;
	struct backend *be;
	struct be_target *target;	/* where drawing goes: the bound framebuffer object's or win_target */
	struct be_target *win_target;	/* current draw surface's target (owned by EGL) */
	int frame_open;

	/* framebuffer objects */
	const struct gl_rt_ops *rt_ops;
	void *rt_opaque;
	struct gl_renderbuffer *rb_hash[16];
	struct gl_framebuffer *fb_hash[16];
	GLuint next_rb_name, next_fb_name, bound_rb;
	struct gl_framebuffer *bound_fb;	/* NULL: the window system's framebuffer */
	struct gl_framebuffer *bound_read_fb;	/* GL_READ_FRAMEBUFFER_APPLE (usually mirrors bound_fb) */

	/* matrices */
	GLenum matrix_mode;
	mat4 mv[GLES_MV_STACK];
	mat4 proj[GLES_PROJ_STACK];
	mat4 tex[GLES_MAX_TEX_UNITS][GLES_TEX_STACK];
	int mv_sp, proj_sp, tex_sp[GLES_MAX_TEX_UNITS];
	int mv_dirty, proj_dirty;
	uint8_t mvp_rot;		/* target->rot baked into mvp */
	int mv_derived_dirty;		/* mv_inv3, mv_scale and mv_identity are stale: gl_mv_derived() before reading them */
	int proj_scale_only;		/* the projection is a scale and a translation (glOrthof): cheap products */
	mat4 mvp;			/* derived */
	float mv_inv3[9];		/* inverse transpose of the upper 3x3 of mv (for normals) */
	float mv_scale;			/* for GL_RESCALE_NORMAL */
	int mv_identity, tex_identity[GLES_MAX_TEX_UNITS];

	/* viewport / depth range */
	GLint vp_x, vp_y, vp_w, vp_h;
	float depth_near, depth_far;
	/* derived window transform (y down in target space) */
	float vp_sx, vp_ox, vp_sy, vp_oy, vp_sz, vp_oz;

	/* current vertex attributes */
	vec4 color;
	float normal[3];
	vec4 texcoord[GLES_MAX_TEX_UNITS];
	float point_size, line_width;

	/* arrays */
	struct gl_array va_vertex, va_normal, va_color, va_tex[GLES_MAX_TEX_UNITS], va_pointsize;
	GLuint array_buffer, element_buffer;
	GLenum client_active_texture, active_texture;

	/* enables */
	GLboolean en_lighting, en_cull, en_depth, en_blend, en_alpha, en_scissor,
		  en_stencil, en_fog, en_normalize, en_rescale, en_color_material, en_dither,
		  en_tex[GLES_MAX_TEX_UNITS], en_clip[GLES_MAX_CLIP_PLANES],
		  en_poly_offset, en_multisample, en_point_smooth, en_line_smooth,
		  en_sample_alpha_to_coverage, en_sample_alpha_to_one, en_sample_coverage,
		  en_point_sprite, en_logic_op;
	GLboolean light_on[GLES_MAX_LIGHTS];

	/* raster state */
	GLenum cull_face, front_face, shade_model;
	GLenum depth_func;
	GLboolean depth_mask;
	GLboolean color_mask[4];
	GLenum blend_src, blend_dst;
	GLenum alpha_func;
	float alpha_ref;
	GLint sc_x, sc_y, sc_w, sc_h;
	vec4 clear_color;
	float clear_depth;
	GLint clear_stencil;
	GLenum stencil_func, stencil_fail, stencil_zfail, stencil_zpass;
	GLint stencil_ref;
	GLuint stencil_val_mask, stencil_writemask;
	float poly_factor, poly_units;
	GLenum logic_op;
	GLenum hint_perspective, hint_point_smooth, hint_line_smooth, hint_fog, hint_mipmap;
	float sample_coverage;
	GLboolean sample_invert;
	GLint pack_align, unpack_align;
	GLint unpack_row_length, unpack_skip_rows, unpack_skip_pixels;	/* GL_EXT_unpack_subimage; 0: rows as wide as the image */

	/* lighting */
	struct gl_light light[GLES_MAX_LIGHTS];
	struct gl_material mat;
	vec4 light_model_ambient;
	GLboolean light_two_side;

	/* fog */
	GLenum fog_mode;
	float fog_density, fog_start, fog_end;
	vec4 fog_color;

	/* point parameters */
	float point_size_min, point_size_max, point_fade_threshold, point_att[3];

	/* textures */
	struct gl_shared *sh;		/* texture and buffer objects (shared between contexts) */
	struct gl_texture *bound[GLES_MAX_TEX_UNITS];	/* NULL = default texture 0 */
	struct gl_texture default_tex[GLES_MAX_TEX_UNITS];
	GLenum tex_env_mode[GLES_MAX_TEX_UNITS];
	vec4 tex_env_color[GLES_MAX_TEX_UNITS];
	uint32_t tex_env_color_abgr[GLES_MAX_TEX_UNITS];
	GLenum tex_env_combine_rgb[GLES_MAX_TEX_UNITS], tex_env_combine_alpha[GLES_MAX_TEX_UNITS];
	GLenum tex_env_src_rgb[GLES_MAX_TEX_UNITS][3], tex_env_src_alpha[GLES_MAX_TEX_UNITS][3];
	GLenum tex_env_op_rgb[GLES_MAX_TEX_UNITS][3], tex_env_op_alpha[GLES_MAX_TEX_UNITS][3];
	float tex_env_rgb_scale[GLES_MAX_TEX_UNITS], tex_env_alpha_scale[GLES_MAX_TEX_UNITS];
	GLboolean tex_coord_replace[GLES_MAX_TEX_UNITS];

	/* clip planes (eye space) */
	vec4 clip_plane[GLES_MAX_CLIP_PLANES];

	/* derived backend state (rebuilt when state_dirty) */
	struct be_state bstate;
	int state_dirty;		/* bit 0: en_blend / en_tex[0] changed; bit 1: any other bstate input changed */
	GLboolean bstate_en_blend, bstate_en_tex0, bstate_en_tex1;
	int active_tex_map[GLES_MAX_TEX_UNITS];	/* hw stage -> GL texture unit index */
	int n_active_tex;
	/* bstate as last given to the backend: gen counts rebuilds; sent_epoch is the backend's state_epoch then */
	uint32_t bstate_gen, bstate_sent_gen, bstate_sent_epoch;
	struct backend *bstate_sent_be;

	/* scratch for a draw call */
	struct xvert *xv;
	int xv_cap;
	struct be_vertex *out;
	int out_cap, out_n;
	struct be_tl tl;		/* scratch for gl_vgp_draw (avoids ~700 B stack frame & canary) */

	/* options */
	int opt_hw_scissor;		/* GL_SCISSOR_TEST on VGP: 0 never, 1 always, 2 where the mask is cheap (gl_hw_scissor) */
	int opt_vp_scissor;		/* a viewport that does not cover the target: hardware scissor to it, draws stay on the
					 * VGP. 0 never, 1 always, 2 where the mask is cheap (gl_vp_scissor) */
	int scissor_empty;		/* the hardware scissor leaves nothing: draws are dropped (set with bstate) */
	int opt_vgp;			/* hardware transform & lighting where the backend has it */
	float guard_band;
};

/* transformed vertex (clip space + attributes) */
struct xvert {
	float x, y, z, w;	/* clip coordinates */
	float r, g, b, a;	/* lit / array colour */
	float br, bg, bb, ba;	/* back-face lit colour (GL_LIGHT_MODEL_TWO_SIDE) */
	float u, v;		/* stage 0 texcoords after the texture matrix */
	float u1, v1;		/* stage 1 texcoords after the texture matrix */
	float fog;		/* fog factor f (1 = no fog) */
	uint32_t oc;		/* outcode: bits 0-5 strict planes, bit 8+ guard band */
};

GL_API void GL_APIENTRY glRenderbufferWindowBackedN72(GLuint name, GLboolean on);
GL_API void GL_APIENTRY glRenderbufferWindowBackedRotatedN72(GLuint name, GLint rotation);
GL_API GLint GL_APIENTRY glGetRenderbufferWindowBackedRotatedN72(GLuint name);
extern _Thread_local struct gl_context *gl_cur;	/* current context (for device tests and static links); internal code reads gl_cur_int */

/*
 * Hidden: internal symbols of the shared library are not interposable,
 * eliminating PLT stubs and GOT indirections for gl_cur_int and cross-TU calls.
 */
#pragma GCC visibility push(hidden)

extern _Thread_local struct gl_context *gl_cur_int;
static inline void gl_set_cur(struct gl_context *c)
{
	gl_cur = gl_cur_int = c;
}
static inline int target_sx(const struct be_target *t)
{
	return (t && t->scale_x > 1) ? t->scale_x : 1;
}
static inline int target_sy(const struct be_target *t)
{
	return (t && t->scale_y > 1) ? t->scale_y : 1;
}
static inline uint32_t target_logical_w(const struct be_target *t)
{
	return !t ? 0 : (t->rot & 1) ? t->height : t->width;
}
static inline uint32_t target_logical_h(const struct be_target *t)
{
	return !t ? 0 : (t->rot & 1) ? t->width : t->height;
}
static inline void target_map_rect(const struct be_target *t, int x0, int y0, int x1, int y1,
				   int *px0, int *py0, int *px1, int *py1)
{
	int tw = (int)t->width, th = (int)t->height;

	switch (t->rot) {
	case 1:
		*px0 = y0; *px1 = y1;
		*py0 = x0; *py1 = x1;
		break;
	case 2:
		*px0 = tw - x1; *px1 = tw - x0;
		*py0 = y0; *py1 = y1;
		break;
	case 3:
		*px0 = tw - y1; *px1 = tw - y0;
		*py0 = th - x1; *py1 = th - x0;
		break;
	default:
		*px0 = x0; *px1 = x1;
		if (t->y_up) {
			*py0 = y0; *py1 = y1;
		} else {
			*py0 = th - y1; *py1 = th - y0;
		}
		break;
	}
}
void gl_release_thread(void);

/* gl_state.c */
void gl_set_error(GLenum e);
#define GL_ERR(e) do { gl_set_error(e); return; } while (0)
#define GL_ERR_RET(e, v) do { gl_set_error(e); return (v); } while (0)
void gl_context_init(struct gl_context *c);	/* with a share group of its own */
int gl_context_share(struct gl_context *c, struct gl_context *with);	/* join with's group; 0 or -1 */
/* gl_fbo.c */
void gl_set_window_target(struct gl_context *c, struct be_target *t);
void gl_fbo_destroy_all(struct gl_context *c);
void gl_fbo_texture_deleted(struct gl_context *c, struct gl_texture *t);
void gl_fbo_texture_respecified(struct gl_context *c, struct gl_texture *t);	/* new storage */
extern unsigned gl_window_gen;		/* bumped whenever a window surface moves to a new buffer */
void gl_fbo_window_check(struct gl_context *c);
int gl_fbo_on_window(struct gl_context *c);
void gl_gpu_sync(struct gl_context *c);
extern int gl_opt_fast_upload;	/* gl_texture.c */
void gl_update_mv_derived(struct gl_context *c);

/* The normal matrix, its scale and "is the modelview the identity": only lighting, fog and clip planes ask. */
static inline void gl_mv_derived(struct gl_context *c)
{
	if (c->mv_derived_dirty)
		gl_update_mv_derived(c);
}
#ifdef N72_PGO_GEN
void gl_pgo_tick(void);	/* profile-generating build: a frame or a glFinish went by */
#else
static inline void gl_pgo_tick(void) {}
#endif
#ifdef N72_GLES_DEBUG
void gl_state_stats(struct gl_context *c, int count);
#else
static inline void gl_state_stats(struct gl_context *c, int count) { (void)c; (void)count; }
#endif
void gl_fbo_validate(struct gl_context *c);	/* recompose the bound FBO's target if needed */
/* gl_texture.c */
int gl_tex_make_rt(struct gl_context *c, struct gl_texture *t);
void gl_tex_generate_mipmap(struct gl_context *c, struct gl_texture *t);
void gl_context_destroy(struct gl_context *c);
void gl_make_none_current(void);
void gl_update_bstate(struct gl_context *c);
void gl_viewport_update(struct gl_context *c);

static inline int gl_scissor_clips(const struct gl_context *c)
{
	int sx = target_sx(c->target), sy = target_sy(c->target);

	return c->en_scissor && c->target &&
	       (c->sc_x > 0 || c->sc_y > 0 ||
		c->sc_x * sx + c->sc_w * sx < (int)target_logical_w(c->target) ||
		c->sc_y * sy + c->sc_h * sy < (int)target_logical_h(c->target));
}

/*
 * Hardware scissor for GL_SCISSOR_TEST (see gl_update_bstate): enabled by default on
 * window/renderbuffer targets and on small-frame RT textures when VGP is active, so
 * scissored draws stay on hardware T&L without paying a full-texture mask on large RTs.
 */
static inline int gl_hw_scissor(const struct gl_context *c)
{
	return c->opt_hw_scissor == 1 ||
	       (c->opt_hw_scissor == 2 && c->opt_vgp && c->be && c->be->ops->draw_tl &&
		c->target && (!c->target->ext || (c->be->small_frames && !c->target->depth_cpu)));
}

/*
 * Hardware scissor for a viewport smaller than the target (see gl_update_bstate):
 * enabled by default where the scene is submitted as a frame of the viewport corner,
 * keeping the mask small instead of covering the entire target.
 */
static inline int gl_vp_scissor(const struct gl_context *c)
{
	return c->opt_vp_scissor == 1 ||
	       (c->opt_vp_scissor == 2 && c->be && c->be->small_frames && c->target && c->target->ext &&
		!c->target->depth_cpu);
}
int gl_begin_frame(struct gl_context *c);	/* opens a backend frame on c->target */
void gl_end_frame(struct gl_context *c, int wait);

/* gl_matrix.c */
void mat4_identity(mat4 m);
void mat4_mul(mat4 out, const mat4 a, const mat4 b);
void mat4_xform4(const mat4 m, const float *v, float *out);
int mat4_is_identity(const mat4 m);
void gl_update_matrices(struct gl_context *c);

/* gl_texture.c */
struct gl_texture *gl_tex_lookup(struct gl_context *c, GLuint name);
void gl_tex_destroy_all(struct gl_context *c);
int gl_tex_class_of(enum be_texfmt f);
void gl_tex_units_prepare(struct gl_context *c);

/* gl_light.c */
void gl_light_init(struct gl_context *c);
void gl_light_vertex(struct gl_context *c, const float *eye_pos, const float *eye_nrm,
		     const float *base_color, float *out);

/* gl_array.c */
struct gl_buffer *gl_buffer_lookup(struct gl_context *c, GLuint name);
const void *gl_array_ptr_vbo(struct gl_context *c, const struct gl_array *a);
static inline const void *gl_array_ptr(struct gl_context *c, const struct gl_array *a)
{
	return a->buffer ? gl_array_ptr_vbo(c, a) : a->ptr;
}
void gl_buffers_destroy_all(struct gl_context *c);

/* gl_draw.c */
void gl_draw_flush_out(struct gl_context *c);
extern uint32_t gl_sprite_draws;
#ifdef N72_HOST
extern int n72_host_no_sprites;
#endif

/* gl_vgp.c: 1 = the draw went to the backend's transform & lighting path */
int gl_vgp_draw(struct gl_context *c, GLenum mode, GLint first, GLsizei count,
		const uint8_t *idx8, const uint16_t *idx16);

#pragma GCC visibility pop

/* helpers */
static inline uint32_t pack_abgr(float r, float g, float b, float a)
{
	int ir = (int)(r * 255.f + 0.5f), ig = (int)(g * 255.f + 0.5f);
	int ib = (int)(b * 255.f + 0.5f), ia = (int)(a * 255.f + 0.5f);

	ir = ir < 0 ? 0 : ir > 255 ? 255 : ir;
	ig = ig < 0 ? 0 : ig > 255 ? 255 : ig;
	ib = ib < 0 ? 0 : ib > 255 ? 255 : ib;
	ia = ia < 0 ? 0 : ia > 255 ? 255 : ia;
	return (uint32_t)ia << 24 | (uint32_t)ib << 16 | (uint32_t)ig << 8 | (uint32_t)ir;
}

static inline float clampf(float v, float lo, float hi)
{
	return v < lo ? lo : v > hi ? hi : v;
}

#define X_TO_F(x) ((float)(x) * (1.0f / 65536.0f))

static inline GLfixed gl_f2x(float f)
{
	double d = (double)f * 65536.0;

	if (!(d == d))
		return 0;
	if (d <= (double)INT32_MIN)
		return INT32_MIN;
	if (d >= (double)INT32_MAX)
		return INT32_MAX;
	return (GLfixed)d;
}

#endif
