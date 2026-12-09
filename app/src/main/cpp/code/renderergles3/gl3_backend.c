/*
===========================================================================

renderer_gles3 -- GLES 3.2 drawing backend.

This file implements the same backend interface the Vulkan renderer exposes to
the renderer front end (`vk_*` entry points, `Vk_Pipeline_Def`, the `vk`
state struct), in OpenGL ES 3.2 terms. The EF1 front end (`renderervk/tr_*.c`,
already correct for this engine's BSP/MD3/MDR/IQM/shader data) is compiled into
this module unchanged, so both renderers drive identical front-end logic; only
the drawing layer differs. Nothing here is used by the Vulkan module or by the
client.

Design notes (why the code looks the way it does):

  * Pipelines. The front end builds a `Vk_Pipeline_Def` per shader stage and
    expects a stable integer index for it. This backend keeps the same registry
    (`vk.pipelines[]`), only the "compile" step is a GL program, created lazily
    on first bind and cached by (shader_type, fog_stage).
  * Uniforms. The front end packs a `vkUniform_t` per draw into the mapped
    staging buffer (`VK_PushUniform`) and records the offset. This backend
    uploads that block to one std140 uniform buffer at binding 0; the GLSL was
    converted from the Vulkan sources so its block layout is identical
    (all-vec4 members). The MVP stays a separate `mat4` uniform, exactly like
    the Vulkan push constant.
  * Depth. The renderer front end is compiled with USE_REVERSED_DEPTH (it is
    defined in vk.h): the projection maps the near plane to NDC z=1 and the far
    plane to z=0. GL is fed the same matrices (no Vulkan Y flip), depth is
    cleared to 0 and the comparison is GL_GEQUAL. The 2D transform flips Y for
    GL's bottom-left NDC (the Vulkan version does not).
  * Textures. `image_t::handle` carries the GL texture name and
    `image_t::descriptor` an opaque token (the same name) so the front end's
    `vk_update_descriptor(index, image->descriptor)` calls can be decoded back
    to a texture unit at draw time without touching renderercommon/tr_*.h.
  * Render targets. One offscreen colour texture + depth/stencil renderbuffer
    is the main target; a gamma composite pass draws it to the default
    framebuffer at the end of the frame (parity with the Vulkan gamma pass).
    A second target of the same shape backs the screenMap/mirror pass.
  * Not implemented yet, and stated as such in AUDIT.md: bloom blur chain,
    MSAA resolve, r_smp render thread, flares (needs a GLES depth-visibility
    test), and the dynamic device/context-loss recovery the Vulkan module has.

===========================================================================
*/
#include "../renderervk/tr_local.h"	// pulls in the GLES headers for this module
#include "gl_gles3_platform.h"
#include "qgl_gles3.h"
#include "gl3_shaders.h"

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------

typedef struct {
	int			shader_type;
	int			fog_stage;
	GLuint		program;

	int			loc_mvp;
	int			loc_texture0;
	int			loc_texture1;
	int			loc_texture2;
	int			loc_fog_texture;

	int			loc_alpha_test_func;
	int			loc_alpha_test_value;
	int			loc_depth_fragment;
	int			loc_alpha_to_coverage;
	int			loc_color_mode;
	int			loc_abs_light;
	int			loc_tex_mode;
	int			loc_discard_mode;
	int			loc_identity_color;
	int			loc_identity_alpha;
	int			loc_acff;
	int			tex_mode;
	int			color_mode;
	uint32_t	attrib_mask;	// vertex inputs this permutation actually declares
	qboolean	failed;			// build attempted and failed: never retried
} gl3_program_t;

// One program per (Vk_Shader_Type, fog_stage): the enum has 67 values and both
// fog stages are reachable, so a full map can ask for ~134 permutations. The
// old cap of 64 was exhausted by vk_prewarm_pipelines() during the map load, and
// every permutation first requested afterwards -- the cgame's HUD/LCARS media,
// which is registered in CG_Init *after* the world prewarm -- failed to build.
// Match the Vulkan backend's own limit (MAX_VK_PIPELINES, renderervk/vk.h) and
// keep the table static: 2304 entries are ~0.3 MB of .bss.
#define GL3_MAX_PROGRAMS	MAX_VK_PIPELINES

static gl3_program_t	gl3_programs[GL3_MAX_PROGRAMS];
static int				gl3_program_count;

static vk_tess_t		gl3_cmd;			// the one command buffer state
static byte				*gl3_uniform_stage;	// mapped uniform staging (VK_PushUniform)
#define GL3_UNIFORM_STAGE_SIZE	(4 * 1024 * 1024)

static float			gl3_mvp[16];
static float			gl3_mvp_default[16];

static GLuint			gl3_vao;
static GLuint			gl3_vbo;
static GLuint			gl3_ibo;
static GLuint			gl3_ubo;

// The vertex stream is one buffer, allocated once at init. It used to be
// re-specified with glBufferData() on every draw from a size the draw then
// re-derived per attribute; when those two disagreed (or the driver rejected
// the reallocation) the next glBufferSubData was out of range. A fixed store
// removes that failure mode: the size is known, a draw validates against it,
// and no draw can resize it.
#define GL3_STREAM_VERTS			( SHADER_MAX_VERTEXES * 2 )	// 2x: stencil-shadow vertex array
#define GL3_STREAM_BYTES_PER_VERT	( 16 + 4 + 8 + 8 + 8 + 16 + 4 + 4 )
#define GL3_STREAM_SIZE				( GL3_STREAM_VERTS * GL3_STREAM_BYTES_PER_VERT + 16 )
#define GL3_ATTR_MAX_SLICE_BYTES	( GL3_STREAM_VERTS * 16 )
static uint32_t			gl3_vbo_size;		// bytes actually in the store
static byte				*gl3_vbo_cpu;		// CPU side of the stream: one glBufferSubData per draw
static uint32_t			gl3_ibo_size;		// bytes actually in the index store
static byte				*gl3_zero_attr;		// zero source for an input with no front-end array
static qboolean			gl3_attr_anomaly_reported;

// ---------------------------------------------------------------------------
// Geometry stores
//
// Every draw used to hand the driver its vertices, indices and uniform block
// with glBufferSubData(). On a tile-based Adreno that is not a copy into a
// mapped ring: simpleperf on the Thor (8 s, 33k samples) showed 70% of all
// samples in the kernel with __pi_dcache_clean_poc 12.2%, __pi_clear_page
// 12.1%, memcpy_opt 8.9%, unmap_page_range 2.1%, __flush_tlb_range 1.3% and the
// VMA walkers (find_vma_from_tree/get_vma 4.4%) -- i.e. the driver allocating,
// zeroing, mapping and cache-cleaning memory for every send, in the SDLThread,
// while the GPU sat at 30%. EF2 measured the same pathology on this hardware
// (docs/RENDERER.md): a per-batch glBufferData cost a size-independent ~12 ms
// and is fixed by allocating each store ONCE and writing through a persistent
// mapping, so a batch costs a memcpy and no driver call at all.
//
// One store per frame in flight, rotating by frame (GL3_STORE_COUNT). A frame
// appends its vertices/indices/uniforms and never wraps, so a draw's data is
// never overwritten before the GPU reads it; the store is reused
// GL3_STORE_COUNT-1 frames later, and a GLsync fence placed at the end of the
// frame that used it is waited on before reuse. If the extension is missing (or
// r_tessMap 0) the shape is kept but each frame orphans its store once
// (glBufferData(NULL)) and the appends become glBufferSubData at the same
// advancing offsets: one allocation per frame instead of one per draw.
// ---------------------------------------------------------------------------
#define GL3_STORE_COUNT			3
#define GL3_STORE_INIT_BYTES	( 4u * 1024u * 1024u )
// Ceiling raised from 8 MiB: a frame's demand is monotonic (every store grows
// to gl3_store_want), and a draw that does not fit still takes the per-draw
// driver path -- the exact pathology round 4 removed. 16 MiB keeps the worst
// case at 3 x 16 MiB = 48 MiB rather than EF2's 3 x 64 MiB, which is too much
// for a phone next to the texture set.
#define GL3_STORE_MAX_BYTES		( 16u * 1024u * 1024u )

#ifndef GL_MAP_PERSISTENT_BIT_EXT
#define GL_MAP_PERSISTENT_BIT_EXT 0x0040
#endif
#ifndef GL_MAP_COHERENT_BIT_EXT
#define GL_MAP_COHERENT_BIT_EXT 0x0080
#endif

typedef struct {
	GLuint		buffer;
	byte		*mapped;	// non-NULL on the persistent-mapped path
	uint32_t	size;
	uint32_t	used;		// append cursor for the current frame
	GLsync		fence;		// signalled when the GPU finished the frame that used it
} gl3_store_t;

static gl3_store_t		gl3_store[GL3_STORE_COUNT];
static int				gl3_store_cur = -1;
static gl3_store_t		*gl3_store_frame;		// store in use this frame, or NULL
static qboolean			gl3_store_enabled;		// r_tessMap and a usable path
static qboolean			gl3_store_persistent;	// GL_EXT_buffer_storage mapped
static uint32_t			gl3_store_want;			// largest per-frame need seen (stores grow to it)
static uint32_t			gl3_uniform_align = 256;	// GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT
static qboolean			gl3_store_overflow_reported;
static uint32_t			gl3_store_fallbacks_total;	// draws that took the per-draw path (all frames)
static const char		*gl3_store_arm_reason;	// why the persistent arm is not in use
static cvar_t			*r_tessMap;

// --- static world VBO (r_vbo 1; see the block comment at the bottom) --------
// vk_vbo.c builds the whole static world at map load and draws it from this
// buffer; the front end queues item indices per frame instead of tessellating.
static GLuint			gl3_world_vbo;
static uint32_t			gl3_world_vbo_size;
static int				gl3_r_vbo_seen;		// r_vbo->modificationCount at renderer init
static GLuint			gl3_soft_ibo;			// host-visible runs below MIN_IBO_RUN
static uint32_t			gl3_soft_ibo_size;
static byte				*gl3_soft_cpu;
static uint32_t			gl3_soft_cpu_size;
static uint32_t			gl3_soft_used;			// bytes appended this frame
static uint32_t			gl3_soft_uploaded;		// bytes already in gl3_soft_ibo
static qboolean			gl3_soft_dirty;
static uint32_t			gl3_static_index_base;	// byte offset of the current vk_bind_index_buffer
static GLenum			gl3_vbo_draw_mode = GL_TRIANGLES;

// The buffer holding this draw's data and its offset inside it. Set by the
// binders; read by vk_draw_geometry.
static GLuint			gl3_draw_vbo, gl3_draw_ibo, gl3_draw_ubo;

// ---------------------------------------------------------------------------
// Per-draw dedupe (EF2 tr_backend.c GL_State/GL_Bind and tr_program.c's uniform
// cache) and the optional frame counters.
//
// r_glDedupe (default 1) is the A/B switch: with 0 every call is issued exactly
// as it was before this round, so a visual difference isolates the cache.
// r_glStats (default 0) turns on the [GL3:frame]/[GL3:dedupe] rows; the counters
// are only touched while a frame armed them (one predictable branch when off).
// ---------------------------------------------------------------------------
static cvar_t			*r_glDedupe;
static cvar_t			*r_glStats;
static qboolean			gl3_dedupe = qtrue;
static qboolean			gl3_stats_on;
static int				gl3_stat_last_ms;
static int				gl3_stat_frames;

// Program prewarm state (see vk_prewarm_pipelines): anything built after the
// sweep is a late link and is counted, then named once.
static qboolean			gl3_prewarm_done;
static int				gl3_late_programs;

typedef struct {
	uint32_t	draws;
	uint32_t	indexed;
	uint32_t	verts;
	uint32_t	indexes;
	uint32_t	attr_ptrs;
	uint32_t	sends;
	uint64_t	send_bytes;
	uint32_t	store_used_peak;
	uint32_t	store_fallbacks;
	uint32_t	state_issued, state_skipped;
	uint32_t	tex_issued, tex_skipped;
	uint32_t	unif_issued, unif_skipped;
	uint32_t	prog_issued, prog_skipped;
	uint32_t	ubo_skipped;
} gl3_stats_t;
static gl3_stats_t		gl3_stats;

// The whole counter block is skipped when r_glStats is off.
#define GL3_STAT( expr )	do { if ( gl3_stats_on ) { expr; } } while ( 0 )

// Fixed-function state key (GL3_SetState): the composed def/state word, so a
// draw that only repeats the previous one skips the whole block. Invalidated by
// every path that writes GL state directly (target switch, 2D phase, bloom,
// flare test, present, shutdown).
static uint64_t			gl3_state_key;
static qboolean			gl3_state_valid;
static int				gl3_bound_pipeline = -1;

// Texture-unit bind cache (GL3_BindTextureUnit): unit -> texture name. The
// driver keeps one texture binding per unit, so repeating the same bind is a
// redundant validation pass.
#define GL3_TEX_UNITS	4
static GLuint			gl3_tex_unit[GL3_TEX_UNITS];
static qboolean			gl3_tex_unit_valid[GL3_TEX_UNITS];

// EF2's uniform value cache (tr_program.c GLES3_UniformCached): a direct-mapped
// (program * 31 + location) & 2047 table storing the last value written for the
// slot. A hit is exact; a collision only costs the call it was going to make
// anyway. This caches values, never the UBO contents: the block is per-draw.
#define GL3_UNIF_CACHE_BITS	11
#define GL3_UNIF_CACHE_SIZE	( 1 << GL3_UNIF_CACHE_BITS )
#define GL3_UNIF_CACHE_VALS	16
typedef struct {
	GLuint		program;
	GLint		location;
	short		count;
	short		used;
	float		val[GL3_UNIF_CACHE_VALS];
} gl3_unif_cache_t;
static gl3_unif_cache_t	gl3_unif_cache[GL3_UNIF_CACHE_SIZE];

// The uniform block last bound for a draw: an identical block in the same frame
// need not be appended and rebound (P17, the 2D HUD/menu case). Same-frame only:
// a rotating store may be re-used after GL3_STORE_COUNT frames.
static uint32_t			gl3_ubo_last_offset;
static GLuint			gl3_ubo_last_buffer;
static int				gl3_ubo_last_frame = -1;
static vkUniform_t		gl3_ubo_last_value;
static int				gl3_frame_serial;	// monotonic rendered-frame id (store reuse guard)

static void GL3_InvalidateState( void )
{
	gl3_state_valid = qfalse;
}

static void GL3_InvalidateTextures( void )
{
	int i;

	for ( i = 0; i < GL3_TEX_UNITS; i++ )
		gl3_tex_unit_valid[i] = qfalse;
}

static void GL3_InvalidateUniforms( void )
{
	Com_Memset( gl3_unif_cache, 0, sizeof( gl3_unif_cache ) );
	gl3_bound_pipeline = -1;
	gl3_ubo_last_frame = -1;
}

// Fixed-function state that is re-derived per draw but rarely changes between
// consecutive draws of the same pass (world surfaces share the viewport, the
// scissor and the depth range; a shader batch repeats its program). EF2's GLES3
// backend keeps the same dedupe (tr_backend.c s_walkWindowValid /
// GLES3_ApplyStateBits); it removes several driver calls per draw on hardware
// where each one is a validation pass. 0 = "no program", matching GL.
static GLuint			gl3_program_bound;
static int				gl3_vp_cache[4] = { -1, -1, -1, -1 };
static int				gl3_sc_cache[4] = { -1, -1, -1, -1 };
static float			gl3_dr_cache[2] = { -1.0f, -1.0f };
static uint32_t			gl3_draw_index_offset;
static GLuint			gl3_bound_vbo, gl3_bound_ibo;	// dedupe redundant binds
static qboolean			gl3_draw_skip;		// this draw cannot be fed its inputs

static GLuint			gl3_main_fbo;
static GLuint			gl3_main_color;
static GLuint			gl3_main_depth;
static GLuint			gl3_screenmap_fbo;
static GLuint			gl3_screenmap_color;
static GLuint			gl3_screenmap_depth;

static GLuint			gl3_gamma_program;
static GLuint			gl3_gamma_vao;
static int				gl3_gamma_loc[8];	// texture0, gamma, obScale, greyscale, dither, depth_r/g/b

static int				gl3_pipeline;			// def index currently bound
static uint32_t			gl3_geometry_flags;
static qboolean			gl3_initialized;
static qboolean			gl3_frame_active;
static qboolean			gl3_screenmap_pending;
// The 2D phase is entered lazily at the first draw after the 3D scene and is
// where the framebuffer/state is forced to what the 2D UI needs (see
// GL3_Begin2DPhase). gl3_mvp_projection2d records which projection the cached
// mvp[] belongs to, so a draw can never use the 3D matrix for 2D geometry or
// the other way round.
static qboolean			gl3_in_2d;
static qboolean			gl3_mvp_projection2d;
// Vulkan renders the screenMap/mirror pass at 1/16 of the view size on each
// axis (vk.c: vk.screenMapWidth = glConfig.vidWidth / 16). This backend used
// the full main-target size, so that pass cost 256x more fill than Vulkan.
static int				gl3_screenmap_w, gl3_screenmap_h;
static vec4_t			gl3_clear_color;
static qboolean			gl3_bloom_warned;
static qboolean			gl3_smp_warned;
static int				gl3_width, gl3_height;
static qboolean			gl3_backend_ok;

// Error reporting state (see GL3_CheckErrors_).
static int				gl3_gl_errors;			// errors reported so far (capped)
static qboolean			gl3_context_lost;
static int				gl3_texture_count;
static qboolean			gl3_bad_upload_reported;	// one line, not one per lightmap sub-image

// --- M4: MSAA + bloom ------------------------------------------------------
static int				gl3_samples;			// 1 = no MSAA
static GLuint			gl3_msaa_fbo;
static GLuint			gl3_msaa_color;			// multisampled colour renderbuffer
static GLuint			gl3_msaa_depth;			// multisampled depth/stencil renderbuffer

#define GL3_BLOOM_LEVELS 4
// [0] = extraction buffer, then a horizontal/vertical pair per level.
static GLuint			gl3_bloom_tex[1 + GL3_BLOOM_LEVELS * 2];
static int				gl3_bloom_w[1 + GL3_BLOOM_LEVELS * 2];
static int				gl3_bloom_h[1 + GL3_BLOOM_LEVELS * 2];
static GLuint			gl3_bloom_fbo;
static qboolean			gl3_bloom_done;		// bloom chain already run this frame (Vulkan: backEnd.doneBloom)
static qboolean			gl3_resolved;		// MSAA scene already blitted into gl3_main_color this frame
static GLuint			gl3_prog_extract, gl3_prog_blur, gl3_prog_blend;
static GLint			gl3_extract_loc[4];		// texture0, threshold, mode, modulate
static GLint			gl3_blur_loc[3];		// texture0, x, y
static GLint			gl3_blend_loc[5];		// texture0..3, factor

// --- M5: flares ------------------------------------------------------------
#define GL3_MAX_FLARES		64
typedef struct {
	qboolean	used;
	qboolean	visible;
	qboolean	queryPending;
	int			fadeTime;
	int			addedFrame;
	int			frameSceneNum;
	int			portalView;
	void		*surface;
	int			fogNum;
	float		windowX, windowY;
	float		eyeZ, drawZ;
	float		drawIntensity;
	vec3_t		origin;
	vec3_t		color;
	GLuint		query;
} gl3_flare_t;

static gl3_flare_t		gl3_flares[GL3_MAX_FLARES];
static GLuint			gl3_flare_vbo;
static GLint			gl3_flare_mvp_loc = -1;
static GLuint			gl3_flare_prog;

// --- M5: lighting ----------------------------------------------------------
static qboolean			gl3_lighting;
static int				gl3_lighting_bundle;

// --- M5: program binary cache ---------------------------------------------
#define GL3_PROG_CACHE_MAGIC	0x33454C47u	// "GLE3"
#define GL3_PROG_CACHE_VERSION	2	// 2: shader sources are part of the stamp
typedef struct {
	uint32_t	key;			// hash of (shader_type, fog_stage)
	int			shader_type;
	int			fog_stage;
	GLenum		format;
	int			length;
	byte		*binary;
} gl3_cache_entry_t;

// One entry per program permutation: the table has to hold every program the
// renderer can build (see GL3_MAX_PROGRAMS), or a warm run silently recompiles
// the overflow from source. 512 covers the ~134 possible permutations with
// room for driver/format churn; each entry is one driver binary blob.
#define GL3_MAX_CACHE_ENTRIES 512
static gl3_cache_entry_t	gl3_cache_storage[GL3_MAX_CACHE_ENTRIES];
static gl3_cache_entry_t	*gl3_cache_entries = gl3_cache_storage;
static int					gl3_cache_count;
static qboolean				gl3_cache_loaded;
static qboolean				gl3_cache_dirty;
static qboolean				gl3_binary_supported;
static uint32_t				gl3_cache_stamp;

// The three device-loss entry points are the module surface the client resolves
// with dlsym. For GLES the "device lost" condition is a lost GL context, which
// the error sweep below recognises (GL_CONTEXT_LOST). When it happens the flag
// is raised; the client's CL_RecoverDeviceLost path then calls re.Shutdown ->
// RE_Shutdown(REF_UNLOAD_DLL) -> vk_shutdown -> GL3_PlatformShutdown (which
// destroys the SDL window and its EGL context) and CL_InitRenderer recreates
// everything through InitOpenGL. That is the EGL context recreation story: SDL
// owns the EGL context, so the recovery is "tear the SDL context down and let
// InitOpenGL build a new one", driven by the existing client loop.
qboolean vk_device_lost( void )
{
	return gl3_context_lost;
}

void vk_clear_device_lost( void )
{
	gl3_context_lost = qfalse;
}

int vk_device_lost_report( char *out, int outSize )
{
	int n;

	if ( !out || outSize <= 0 )
		return 0;

	n = Com_sprintf( out, outSize,
		"renderer       : GLES 3.2 (renderer_gles3)\n"
		"GL vendor      : %s\n"
		"GL renderer    : %s\n"
		"GL version     : %s\n"
		"context lost   : %s\n"
		"frame size     : %dx%d\n"
		"programs       : %d\n"
		"textures       : %d\n",
		qglGetString ? (const char *)qglGetString( GL_VENDOR ) : "(null)",
		qglGetString ? (const char *)qglGetString( GL_RENDERER ) : "(null)",
		qglGetString ? (const char *)qglGetString( GL_VERSION ) : "(null)",
		gl3_context_lost ? "yes" : "no",
		gl3_width, gl3_height, gl3_program_count, gl3_texture_count );
	return n;
}

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// Error reporting
//
// A GL error is only useful if it names the operation that caused it: the
// grouped checks after each pass turn a sticky glGetError into one line with
// the GL error name and the source site. They are capped because a driver that
// rejects something every frame would flood the log. No per-call tracing and no
// probe output: this is real error reporting only.
// ---------------------------------------------------------------------------

#define GL3_MAX_GL_ERRORS 16

static void GL3_UseProgram( GLuint program )
{
	if ( gl3_program_bound == program )
		return;
	qglUseProgram( program );
	gl3_program_bound = program;
}

static const char *GL3_ErrorName( GLenum err )
{
	switch ( err ) {
	case GL_NO_ERROR: return "GL_NO_ERROR";
	case GL_INVALID_ENUM: return "GL_INVALID_ENUM";
	case GL_INVALID_VALUE: return "GL_INVALID_VALUE";
	case GL_INVALID_OPERATION: return "GL_INVALID_OPERATION";
	case GL_INVALID_FRAMEBUFFER_OPERATION: return "GL_INVALID_FRAMEBUFFER_OPERATION";
	case GL_OUT_OF_MEMORY: return "GL_OUT_OF_MEMORY";
	case 0x0507: return "GL_CONTEXT_LOST";	// GL_KHR_robustness / ES 3.2
	default: return "GL_UNKNOWN_ERROR";
	}
}

static void GL3_CheckErrors_( const char *where, const char *file, int line )
{
	GLenum err;

	if ( gl3_gl_errors >= GL3_MAX_GL_ERRORS )
		return;

	while ( ( err = qglGetError() ) != GL_NO_ERROR ) {
		if ( err == 0x0507 ) {	// GL_CONTEXT_LOST: let the client recover
			gl3_context_lost = qtrue;
		}
		if ( gl3_gl_errors < GL3_MAX_GL_ERRORS ) {
			ri.Printf( PRINT_WARNING, "GLES3: %s in %s (%s:%i)\n",
				GL3_ErrorName( err ), where, file, line );
			gl3_gl_errors++;
			if ( gl3_gl_errors == GL3_MAX_GL_ERRORS )
				ri.Printf( PRINT_WARNING, "GLES3: further GL errors suppressed\n" );
		}
	}
}

#define GL3_CHECK( where ) GL3_CheckErrors_( ( where ), __FILE__, __LINE__ )

static void GL3_LogGLInfo( void )
{
	const char *vendor = qglGetString ? (const char *)qglGetString( GL_VENDOR ) : NULL;
	const char *renderer = qglGetString ? (const char *)qglGetString( GL_RENDERER ) : NULL;
	const char *version = qglGetString ? (const char *)qglGetString( GL_VERSION ) : NULL;
	const char *ext = qglGetString ? (const char *)qglGetString( GL_EXTENSIONS ) : NULL;

	ri.Printf( PRINT_DEVELOPER, "GLES3: vendor   : %s\n", vendor ? vendor : "(null)" );
	ri.Printf( PRINT_DEVELOPER, "GLES3: renderer : %s\n", renderer ? renderer : "(null)" );
	ri.Printf( PRINT_DEVELOPER, "GLES3: version  : %s (ES %d.%d)\n",
		version ? version : "(null)", qglesMajorVersion, qglesMinorVersion );
	ri.Printf( PRINT_DEVELOPER, "GLES3: config   : %dx%d depth=%d stencil=%d multisample=%d (samples=%d) fbo=%d\n",
		gl3_width, gl3_height, glConfig.depthBits, glConfig.stencilBits,
		r_ext_multisample ? r_ext_multisample->integer : 0, gl3_samples,
		r_fbo ? r_fbo->integer : 1 );
	if ( ext ) {
		char buf[512];
		Q_strncpyz( buf, ext, sizeof( buf ) );
		ri.Printf( PRINT_DEVELOPER, "GLES3: extensions: %s%s\n", buf,
			strlen( ext ) >= sizeof( buf ) - 1 ? " ..." : "" );
	}
}

static void GL3_DrawFullscreenQuad( void )
{
	qglBindVertexArray( gl3_gamma_vao );
	qglDrawArrays( GL_TRIANGLE_STRIP, 0, 4 );
	qglBindVertexArray( gl3_vao );
}

// ---------------------------------------------------------------------------
// Program binary cache (M5)
//
// ES 3.0 exposes glGetProgramBinary/glProgramBinary in core; GL_NUM_PROGRAM_
// BINARY_FORMATS tells whether a driver offers any formats (0 -> compile from
// source every run). The cache is one file under fs_homepath, stamped with a
// hash of vendor/renderer/version/ES version and the uniform block size, so a
// driver update or a shader change invalidates it instead of feeding the driver
// an incompatible blob. Any load failure falls back to source compilation.
// ---------------------------------------------------------------------------

static uint32_t GL3_HashString( uint32_t h, const char *s )
{
	while ( s && *s ) {
		h ^= (byte)*s++;
		h *= 16777619u;
	}
	return h;
}

static uint32_t GL3_ProgramKey( int shader_type, int fog_stage )
{
	uint32_t h = 2166136261u;
	h = GL3_HashString( h, va( "%d/%d/%d/%d", shader_type, fog_stage, gl3_samples, (int)sizeof( vkUniform_t ) ) );
	return h;
}

static void GL3_CacheReset( void )
{
	int i;

	for ( i = 0; i < gl3_cache_count; i++ )
		if ( gl3_cache_entries[i].binary )
			ri.Free( gl3_cache_entries[i].binary );
	gl3_cache_count = 0;
	// The disk cache is re-read after a vid_restart / module reload: without
	// this the in-process "already loaded" latch survives the reset and every
	// program is recompiled from source for the rest of the process.
	gl3_cache_loaded = qfalse;
	gl3_cache_dirty = qfalse;
}

static gl3_cache_entry_t *GL3_CacheFind( uint32_t key )
{
	int i;

	for ( i = 0; i < gl3_cache_count; i++ )
		if ( gl3_cache_entries[i].key == key )
			return &gl3_cache_entries[i];
	return NULL;
}

static void GL3_CacheAdd( uint32_t key, int shader_type, int fog_stage, GLenum format, int length, const void *data )
{
	gl3_cache_entry_t *e;

	if ( length <= 0 || !data || gl3_cache_count >= GL3_MAX_CACHE_ENTRIES )
		return;

	e = &gl3_cache_entries[gl3_cache_count++];
	e->key = key;
	e->shader_type = shader_type;
	e->fog_stage = fog_stage;
	e->format = format;
	e->length = length;
	e->binary = (byte *)ri.Malloc( length );
	Com_Memcpy( e->binary, data, length );
	gl3_cache_dirty = qtrue;
}

static void GL3_ComputeCacheStamp( void )
{
	uint32_t h = 2166136261u;
	int i;

	h = GL3_HashString( h, qglGetString ? (const char *)qglGetString( GL_VENDOR ) : "" );
	h = GL3_HashString( h, qglGetString ? (const char *)qglGetString( GL_RENDERER ) : "" );
	h = GL3_HashString( h, qglGetString ? (const char *)qglGetString( GL_VERSION ) : "" );
	h = GL3_HashString( h, va( "%d.%d/%d/%d", qglesMajorVersion, qglesMinorVersion,
		(int)sizeof( vkUniform_t ), gl3_samples ) );

	// A program binary IS the compiled shader source, so a change to the
	// embedded GLSL must invalidate the cache. Stamping only the driver and the
	// uniform size let a cached blob outlive the source it was built from, which
	// would make a shader fix look like it had not been applied at all.
	for ( i = 0; i < GL3_SHADER_COUNT; i++ ) {
		h = GL3_HashString( h, gl3_shader_sources[i].name );
		h = GL3_HashString( h, gl3_shader_sources[i].source );
	}

	gl3_cache_stamp = h;
}

static void GL3_CacheLoad( void )
{
	char path[MAX_OSPATH];
	const char *home;
	FILE *f;
	uint32_t magic, version, stamp, ubo;
	int i, count;

	gl3_cache_loaded = qtrue;
	gl3_cache_count = 0;
	GL3_ComputeCacheStamp();

	{
		GLint formats = 0;
		qglGetIntegerv( GL_NUM_PROGRAM_BINARY_FORMATS, &formats );
		gl3_binary_supported = formats > 0;
	}
	if ( !gl3_binary_supported )
		return;

	home = ri.Cvar_VariableString( "fs_homepath" );
	if ( !home || !home[0] )
		return;

	Com_sprintf( path, sizeof( path ), "%s/gl3_programs.bin", home );
	f = fopen( path, "rb" );
	if ( !f )
		return;

	if ( fread( &magic, sizeof( magic ), 1, f ) != 1 || magic != GL3_PROG_CACHE_MAGIC ||
	     fread( &version, sizeof( version ), 1, f ) != 1 || version != GL3_PROG_CACHE_VERSION ||
	     fread( &stamp, sizeof( stamp ), 1, f ) != 1 || stamp != gl3_cache_stamp ||
	     fread( &ubo, sizeof( ubo ), 1, f ) != 1 || ubo != (uint32_t)sizeof( vkUniform_t ) ||
	     fread( &count, sizeof( count ), 1, f ) != 1 || count < 0 || count > GL3_MAX_CACHE_ENTRIES ) {
		fclose( f );
		ri.Printf( PRINT_DEVELOPER, "GLES3: program cache ignored (stamp/format mismatch)\n" );
		return;
	}

	for ( i = 0; i < count; i++ ) {
		gl3_cache_entry_t e;
		Com_Memset( &e, 0, sizeof( e ) );
		if ( fread( &e.key, sizeof( e.key ), 1, f ) != 1 ||
		     fread( &e.shader_type, sizeof( e.shader_type ), 1, f ) != 1 ||
		     fread( &e.fog_stage, sizeof( e.fog_stage ), 1, f ) != 1 ||
		     fread( &e.format, sizeof( e.format ), 1, f ) != 1 ||
		     fread( &e.length, sizeof( e.length ), 1, f ) != 1 ||
		     e.length <= 0 || e.length > ( 4 << 20 ) )
			break;
		e.binary = (byte *)ri.Malloc( e.length );
		if ( fread( e.binary, 1, e.length, f ) != (size_t)e.length ) {
			ri.Free( e.binary );
			break;
		}
		gl3_cache_entries[gl3_cache_count++] = e;
	}
	fclose( f );
	ri.Printf( PRINT_DEVELOPER, "GLES3: program cache loaded (%d entries) from %s\n", gl3_cache_count, path );
}

static void GL3_CacheSave( void )
{
	char path[MAX_OSPATH], tmp[MAX_OSPATH];
	const char *home;
	FILE *f;
	uint32_t magic = GL3_PROG_CACHE_MAGIC, version = GL3_PROG_CACHE_VERSION;
	uint32_t stamp = gl3_cache_stamp, ubo = (uint32_t)sizeof( vkUniform_t );
	int i, count = gl3_cache_count;

	if ( !gl3_binary_supported || !gl3_cache_dirty )
		return;

	home = ri.Cvar_VariableString( "fs_homepath" );
	if ( !home || !home[0] )
		return;

	Com_sprintf( path, sizeof( path ), "%s/gl3_programs.bin", home );
	Com_sprintf( tmp, sizeof( tmp ), "%s.tmp", path );

	f = fopen( tmp, "wb" );
	if ( !f )
		return;

	if ( fwrite( &magic, sizeof( magic ), 1, f ) != 1 ||
	     fwrite( &version, sizeof( version ), 1, f ) != 1 ||
	     fwrite( &stamp, sizeof( stamp ), 1, f ) != 1 ||
	     fwrite( &ubo, sizeof( ubo ), 1, f ) != 1 ||
	     fwrite( &count, sizeof( count ), 1, f ) != 1 ) {
		fclose( f );
		remove( tmp );
		return;
	}

	for ( i = 0; i < count; i++ ) {
		gl3_cache_entry_t *e = &gl3_cache_entries[i];
		if ( fwrite( &e->key, sizeof( e->key ), 1, f ) != 1 ||
		     fwrite( &e->shader_type, sizeof( e->shader_type ), 1, f ) != 1 ||
		     fwrite( &e->fog_stage, sizeof( e->fog_stage ), 1, f ) != 1 ||
		     fwrite( &e->format, sizeof( e->format ), 1, f ) != 1 ||
		     fwrite( &e->length, sizeof( e->length ), 1, f ) != 1 ||
		     fwrite( e->binary, 1, e->length, f ) != (size_t)e->length ) {
			fclose( f );
			remove( tmp );
			return;
		}
	}
	fclose( f );

	remove( path );
	if ( rename( tmp, path ) != 0 )
		remove( tmp );
	else
		gl3_cache_dirty = qfalse;
}

static void GL3_CacheStore( const gl3_program_t *prog )
{
	byte buf[65536];
	GLsizei length = 0;
	GLenum format = 0;
	uint32_t key;

	if ( !gl3_binary_supported || !prog || !prog->program )
		return;

	qglGetProgramBinary( prog->program, sizeof( buf ), &length, &format, buf );
	if ( length <= 0 || length > (GLsizei)sizeof( buf ) )
		return;

	key = GL3_ProgramKey( prog->shader_type, prog->fog_stage );
	// A program that came from the cache is stored again when it is first
	// bound; without this check the table would gain one duplicate per program
	// per run and eventually reject its own file.
	if ( GL3_CacheFind( key ) )
		return;
	GL3_CacheAdd( key, prog->shader_type, prog->fog_stage, format, length, buf );
}

static GLuint GL3_ProgramFromCache( uint32_t key )
{
	gl3_cache_entry_t *e = GL3_CacheFind( key );
	GLuint program;
	GLint status = 0;

	if ( !e )
		return 0;

	program = qglCreateProgram();
	qglProgramBinary( program, e->format, e->binary, e->length );
	qglGetProgramiv( program, GL_LINK_STATUS, &status );
	if ( !status ) {
		qglDeleteProgram( program );
		return 0;
	}

	return program;
}


static GLuint GL3_TextureFromDescriptor( VkDescriptorSet descriptor )
{
	return (GLuint)(uintptr_t)descriptor;
}

static VkDescriptorSet GL3_DescriptorFromTexture( GLuint texture )
{
	return (VkDescriptorSet)(uintptr_t)texture;
}

static const char *GL3_ShaderSource( const char *name )
{
	int i;

	for ( i = 0; i < GL3_SHADER_COUNT; i++ ) {
		if ( !Q_stricmp( gl3_shader_sources[i].name, name ) )
			return gl3_shader_sources[i].source;
	}
	// A missing entry used to be silent, which is how gamma.vert/bloom/blur/blend
	// ended up absent from the embedded table while the passes quietly did
	// nothing. Say it out loud.
	ri.Printf( PRINT_WARNING, "GLES3: shader source '%s' is missing from the embedded table "
	           "(%d entries) - the pass that needs it is disabled\n", name, GL3_SHADER_COUNT );
	return NULL;
}

// glShaderSource wants a source whose first line is #version; permutation
// defines therefore have to be spliced in after that line.
static GLuint GL3_CompileShader( GLenum type, const char *source, const char *defines )
{
	const char *nl;
	char *text;
	GLuint shader;
	GLint length;
	GLint status = 0;
	char log[2048];

	shader = qglCreateShader( type );
	if ( !shader )
		return 0;

	if ( defines && defines[0] ) {
		nl = strchr( source, '\n' );
		if ( nl ) {
			size_t head = (size_t)( nl - source ) + 1;
			size_t total = head + strlen( defines ) + strlen( nl + 1 ) + 2;
			text = (char *)ri.Malloc( (int)total );
			Com_Memcpy( text, source, head );
			text[head] = '\0';
			Q_strcat( text, (int)total, defines );
			Q_strcat( text, (int)total, nl + 1 );
		} else {
			text = (char *)ri.Malloc( (int)( strlen( source ) + strlen( defines ) + 2 ) );
			strcpy( text, source );
			Q_strcat( text, (int)( strlen( source ) + strlen( defines ) + 2 ), defines );
		}
	} else {
		text = (char *)ri.Malloc( (int)strlen( source ) + 1 );
		strcpy( text, source );
	}

	length = (GLint)strlen( text );
	{
		// The loader matches the GLES prototype (const GLchar **), and the
		// source buffer is engine-owned and never written through this pointer.
		const GLchar *src = text;
		qglShaderSource( shader, 1, &src, &length );
	}
	ri.Free( text );
	qglCompileShader( shader );
	qglGetShaderiv( shader, GL_COMPILE_STATUS, &status );
	if ( !status ) {
		qglGetShaderInfoLog( shader, sizeof( log ), NULL, log );
		ri.Printf( PRINT_WARNING, "GLES3: shader compile failed (%s)%s%s: %s\n",
			type == GL_VERTEX_SHADER ? "vertex" : "fragment",
			defines && defines[0] ? " defines=" : "",
			defines && defines[0] ? defines : "", log );
		qglDeleteShader( shader );
		return 0;
	}

	return shader;
}

static GLuint GL3_LinkProgram( const char *vs_name, const char *fs_name, const char *defines )
{
	const char *vs_src = GL3_ShaderSource( vs_name );
	const char *fs_src = GL3_ShaderSource( fs_name );
	GLuint vs, fs, program;
	GLint status = 0;
	char log[2048];

	if ( !vs_src || !fs_src ) {
		ri.Printf( PRINT_WARNING, "GLES3: missing embedded shader %s/%s\n", vs_name, fs_name );
		return 0;
	}

	vs = GL3_CompileShader( GL_VERTEX_SHADER, vs_src, defines );
	fs = GL3_CompileShader( GL_FRAGMENT_SHADER, fs_src, defines );
	if ( !vs || !fs ) {
		if ( vs ) qglDeleteShader( vs );
		if ( fs ) qglDeleteShader( fs );
		return 0;
	}

	program = qglCreateProgram();
	qglAttachShader( program, vs );
	qglAttachShader( program, fs );
	qglLinkProgram( program );
	qglDeleteShader( vs );
	qglDeleteShader( fs );

	qglGetProgramiv( program, GL_LINK_STATUS, &status );
	if ( !status ) {
		qglGetProgramInfoLog( program, sizeof( log ), NULL, log );
		ri.Printf( PRINT_WARNING, "GLES3: program link failed: %s\n", log );
		qglDeleteProgram( program );
		return 0;
	}

	return program;
}

// ---------------------------------------------------------------------------
// Pipeline definitions -> GL programs
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// Vertex inputs: one table, one source of truth
//
// The attribute set a draw uploads used to be derived twice: once to size the
// buffer (sum over the tess flags) and once more inside the upload macro (count
// x elemsize at a running offset). The table below is the only definition of
// what each input is; allocation, offsets and the GL calls all read it, so they
// cannot disagree. `name` is the shader input, queried per program with
// glGetAttribLocation: the GLES front end reports the tess flags the *stage*
// prepared, while the permutation declares the inputs it actually reads (the
// generated GLSL guards them with USE_TX1/USE_ENV/...), and uploading an input
// the program does not declare is how an attribute with no source array reached
// glBufferSubData.
//
//   flags                          locations, in this order
//   TESS_XYZ                       0  vec4 (xyz, w unused)
//   TESS_RGBA0                     1  RGBA8 vertex colour
//   TESS_ST0/ST1/ST2               2/3/4  vec2
//   TESS_NNN (env lighting)        5  vec4 normal
//   TESS_RGBA1/RGBA2               6/7  RGBA8
//
// The per-pixel lighting program is the exception (loc0 xyz, loc1 the lighting
// bundle's st, loc2 normal) and is bound by GL3_BindLightingGeometry.
// ---------------------------------------------------------------------------

typedef struct {
	uint32_t	flag;		// TESS_* bit that supplies this input
	GLint		loc;		// shader attribute location (layout(location=) in the GLSL)
	GLint		size;		// components per element
	GLenum		type;
	GLboolean	normalized;	// GL_TRUE for the 8-bit colour inputs (VK_..._UNORM)
	GLsizei		stride;		// bytes per element = sizeof of the source type
	const char	*name;		// shader input name, for glGetAttribLocation
} gl3_attr_def_t;

#define GL3_ATTR_COUNT ((int)( sizeof( gl3_attr_defs ) / sizeof( gl3_attr_defs[0] ) ))

// The colour inputs are RGBA8; their Vulkan pipeline equivalents are
// VK_FORMAT_R8G8B8A8_UNORM (renderervk/vk.c, create_pipeline), and the GLSL
// consumes them as vec4 in 0..1. glVertexAttribPointer therefore needs
// normalized = GL_TRUE for them. With GL_FALSE every channel arrives as
// 0..255 and clamps: the vertex-coloured LCARS chrome went white, its orange
// title bar went (255,255,0), and the galaxy texture -- bright RGB inside its
// alpha silhouette -- became a white blob with pure-primary star fringes.
static const gl3_attr_def_t gl3_attr_defs[] = {
	{ TESS_XYZ,   0, 4, GL_FLOAT,         GL_FALSE, sizeof( vec4_t ),     "in_position"   },
	{ TESS_RGBA0, 1, 4, GL_UNSIGNED_BYTE, GL_TRUE,  sizeof( color4ub_t ), "in_color0"     },
	{ TESS_ST0,   2, 2, GL_FLOAT,         GL_FALSE, sizeof( vec2_t ),     "in_tex_coord0" },
	{ TESS_ST1,   3, 2, GL_FLOAT,         GL_FALSE, sizeof( vec2_t ),     "in_tex_coord1" },
	{ TESS_ST2,   4, 2, GL_FLOAT,         GL_FALSE, sizeof( vec2_t ),     "in_tex_coord2" },
	{ TESS_NNN,   5, 4, GL_FLOAT,         GL_FALSE, sizeof( vec4_t ),     "in_normal"     },
	{ TESS_RGBA1, 6, 4, GL_UNSIGNED_BYTE, GL_TRUE,  sizeof( color4ub_t ), "in_color1"     },
	{ TESS_RGBA2, 7, 4, GL_UNSIGNED_BYTE, GL_TRUE,  sizeof( color4ub_t ), "in_color2"     },
};

// The front-end array behind an input location. A NULL is a front-end contract
// violation (see the note in GL3_BindTessellation), never a reason to hand the
// driver a NULL pointer.
// R_ComputeTexCoords() only publishes tess.svars.texcoordPtr[b] on the paths
// that actually generate coordinates, and R_ComputeColors() fills
// tess.svars.colors[b] in place. When a bundle's array was not generated (its
// image is missing, or the front end took the TCGEN_BAD early-out) the pointer
// is either NULL or still the previous surface's, while the surface's own
// tessellation arrays -- tess.texCoords[b] (diffuse/lightmap UVs straight from
// the BSP or the model) and tess.vertexColors -- are always valid for the
// current tessellation. Falling back to those is what the front end would have
// produced for TCGEN_TEXTURE/TCGEN_LIGHTMAP without texmods; uploading zeros
// instead made a lightmapped surface sample the atlas origin, i.e. one constant
// texel over the whole surface (a dark, unlit world).
static const void *GL3_AttrSource( GLint loc )
{
	switch ( loc ) {
	case 0: return &tess.xyz[0];
	case 1: return tess.svars.colors[0][0].rgba;
	case 2: return tess.svars.texcoordPtr[0] ? tess.svars.texcoordPtr[0] : tess.texCoords[0];
	case 3: return tess.svars.texcoordPtr[1] ? tess.svars.texcoordPtr[1] : tess.texCoords[1];
	// stage 2 (three-bundle permutations, only reachable when the front end
	// enables the mtEnv3 collapse) has no raw tess.texCoords[] array: the
	// engine's tessellation only carries two bundles, so its staging array is
	// the only storage it can ever have.
	case 4: return tess.svars.texcoordPtr[2] ? tess.svars.texcoordPtr[2] : tess.svars.texcoords[2];
	case 5: return &tess.normal[0];
	case 6: return tess.svars.colors[1][0].rgba;
	case 7: return tess.svars.colors[2][0].rgba;
	default: return NULL;
	}
}

// Which locations does this linked program declare? Including the lighting
// program's own names means the same mask answers for both layouts.
static uint32_t GL3_ProbeAttribMask( GLuint program )
{
	static const char *extra_names[] = { "in_tex_coord", "in_normal" };
	uint32_t mask = 0;
	int i;

	for ( i = 0; i < GL3_ATTR_COUNT; i++ ) {
		GLint loc = qglGetAttribLocation( program, gl3_attr_defs[i].name );
		if ( loc >= 0 && loc < 32 )
			mask |= ( 1u << loc );
	}
	for ( i = 0; i < (int)( sizeof( extra_names ) / sizeof( extra_names[0] ) ); i++ ) {
		GLint loc = qglGetAttribLocation( program, extra_names[i] );
		if ( loc >= 0 && loc < 32 )
			mask |= ( 1u << loc );
	}
	return mask;
}

typedef struct {
	const char *vs;
	const char *fs;
	int			tx;			// texture bundles used (1..3)
	int			env;
	int			color;		// 0 = vertex colors, 1 = identity, 2 = fixed, 3 = entity
	int			cl1;
	int			cl2;
	int			atest;
	int			df;
	int			light;
	int			linear;
	int			fog_only;
	int			color_only;
	int			tex_mode;
	int			color_mode;
} gl3_def_info_t;

static void GL3_ClassifyDef( const Vk_Pipeline_Def *def, gl3_def_info_t *info )
{
	Com_Memset( info, 0, sizeof( *info ) );
	info->vs = "gen_vert.glsl";
	info->fs = "gen_frag.glsl";
	info->tx = 1;
	info->atest = 1;

	switch ( def->shader_type ) {
	case TYPE_SIGNLE_TEXTURE:
		break;
	case TYPE_SIGNLE_TEXTURE_ENV:
		info->env = 1;
		break;
	case TYPE_SIGNLE_TEXTURE_IDENTITY:
		info->color = 1;
		break;
	case TYPE_SIGNLE_TEXTURE_IDENTITY_ENV:
		info->color = 1;
		info->env = 1;
		break;
	case TYPE_SIGNLE_TEXTURE_FIXED_COLOR:
		info->color = 2;
		break;
	case TYPE_SIGNLE_TEXTURE_FIXED_COLOR_ENV:
		info->color = 2;
		info->env = 1;
		break;
	case TYPE_SIGNLE_TEXTURE_ENT_COLOR:
		info->color = 3;
		break;
	case TYPE_SIGNLE_TEXTURE_ENT_COLOR_ENV:
		info->color = 3;
		info->env = 1;
		break;
	case TYPE_SIGNLE_TEXTURE_DF:
		info->color = 1;
		info->df = 1;
		break;
	case TYPE_SIGNLE_TEXTURE_LIGHTING:
	case TYPE_SIGNLE_TEXTURE_LIGHTING_LINEAR:
		info->vs = "light_vert.glsl";
		info->fs = "light_frag.glsl";
		info->light = 1;
		info->linear = ( def->shader_type == TYPE_SIGNLE_TEXTURE_LIGHTING_LINEAR );
		info->atest = 0;
		break;

	case TYPE_MULTI_TEXTURE_ADD2_IDENTITY:
	case TYPE_MULTI_TEXTURE_MUL2_IDENTITY:
		info->tx = 2; info->color = 1; break;
	case TYPE_MULTI_TEXTURE_ADD2_IDENTITY_ENV:
	case TYPE_MULTI_TEXTURE_MUL2_IDENTITY_ENV:
		info->tx = 2; info->color = 1; info->env = 1; break;
	case TYPE_MULTI_TEXTURE_ADD2_FIXED_COLOR:
	case TYPE_MULTI_TEXTURE_MUL2_FIXED_COLOR:
		info->tx = 2; info->color = 2; break;
	case TYPE_MULTI_TEXTURE_ADD2_FIXED_COLOR_ENV:
	case TYPE_MULTI_TEXTURE_MUL2_FIXED_COLOR_ENV:
		info->tx = 2; info->color = 2; info->env = 1; break;
	case TYPE_MULTI_TEXTURE_MUL2:
	case TYPE_MULTI_TEXTURE_ADD2_1_1:
	case TYPE_MULTI_TEXTURE_ADD2:
		info->tx = 2; break;
	case TYPE_MULTI_TEXTURE_MUL2_ENV:
	case TYPE_MULTI_TEXTURE_ADD2_1_1_ENV:
	case TYPE_MULTI_TEXTURE_ADD2_ENV:
		info->tx = 2; info->env = 1; break;
	case TYPE_MULTI_TEXTURE_MUL3:
	case TYPE_MULTI_TEXTURE_ADD3_1_1:
	case TYPE_MULTI_TEXTURE_ADD3:
		info->tx = 3; break;
	case TYPE_MULTI_TEXTURE_MUL3_ENV:
	case TYPE_MULTI_TEXTURE_ADD3_1_1_ENV:
	case TYPE_MULTI_TEXTURE_ADD3_ENV:
		info->tx = 3; info->env = 1; break;

	case TYPE_BLEND2_ADD:
	case TYPE_BLEND2_MUL:
	case TYPE_BLEND2_ALPHA:
	case TYPE_BLEND2_ONE_MINUS_ALPHA:
	case TYPE_BLEND2_MIX_ALPHA:
	case TYPE_BLEND2_MIX_ONE_MINUS_ALPHA:
	case TYPE_BLEND2_DST_COLOR_SRC_ALPHA:
		info->tx = 2; info->cl1 = 1; break;
	case TYPE_BLEND2_ADD_ENV:
	case TYPE_BLEND2_MUL_ENV:
	case TYPE_BLEND2_ALPHA_ENV:
	case TYPE_BLEND2_ONE_MINUS_ALPHA_ENV:
	case TYPE_BLEND2_MIX_ALPHA_ENV:
	case TYPE_BLEND2_MIX_ONE_MINUS_ALPHA_ENV:
	case TYPE_BLEND2_DST_COLOR_SRC_ALPHA_ENV:
		info->tx = 2; info->cl1 = 1; info->env = 1; break;
	case TYPE_BLEND3_ADD:
	case TYPE_BLEND3_MUL:
	case TYPE_BLEND3_ALPHA:
	case TYPE_BLEND3_ONE_MINUS_ALPHA:
	case TYPE_BLEND3_MIX_ALPHA:
	case TYPE_BLEND3_MIX_ONE_MINUS_ALPHA:
	case TYPE_BLEND3_DST_COLOR_SRC_ALPHA:
		info->tx = 3; info->cl1 = 1; info->cl2 = 1; break;
	case TYPE_BLEND3_ADD_ENV:
	case TYPE_BLEND3_MUL_ENV:
	case TYPE_BLEND3_ALPHA_ENV:
	case TYPE_BLEND3_ONE_MINUS_ALPHA_ENV:
	case TYPE_BLEND3_MIX_ALPHA_ENV:
	case TYPE_BLEND3_MIX_ONE_MINUS_ALPHA_ENV:
	case TYPE_BLEND3_DST_COLOR_SRC_ALPHA_ENV:
		info->tx = 3; info->cl1 = 1; info->cl2 = 1; info->env = 1; break;

	case TYPE_COLOR_BLACK:
	case TYPE_COLOR_WHITE:
	case TYPE_COLOR_GREEN:
	case TYPE_COLOR_RED:
		info->vs = "color.vert";
		info->fs = "color.frag";
		info->color_only = 1;
		info->atest = 0;
		if ( def->shader_type == TYPE_COLOR_WHITE ) info->color_mode = 1;
		else if ( def->shader_type == TYPE_COLOR_GREEN ) info->color_mode = 2;
		else if ( def->shader_type == TYPE_COLOR_RED ) info->color_mode = 3;
		break;

	case TYPE_FOG_ONLY:
		info->vs = "fog.vert";
		info->fs = "fog.frag";
		info->fog_only = 1;
		info->atest = 0;
		break;

	case TYPE_DOT:
		// Flares: the Vulkan backend tests visibility by writing a storage
		// buffer from a point sprite. Not ported (see AUDIT.md); map it to the
		// colour program and draw nothing.
		info->vs = "color.vert";
		info->fs = "color.frag";
		info->color_only = 1;
		info->atest = 0;
		break;

	default:
		ri.Printf( PRINT_WARNING, "GLES3: unknown shader type %i, using single texture\n", def->shader_type );
		break;
	}

	// Multitexture mode, mirroring the Vulkan backend's specialization value.
	switch ( def->shader_type ) {
	case TYPE_MULTI_TEXTURE_MUL2_IDENTITY:
	case TYPE_MULTI_TEXTURE_MUL2_IDENTITY_ENV:
	case TYPE_MULTI_TEXTURE_MUL2_FIXED_COLOR:
	case TYPE_MULTI_TEXTURE_MUL2_FIXED_COLOR_ENV:
	case TYPE_MULTI_TEXTURE_MUL2:
	case TYPE_MULTI_TEXTURE_MUL2_ENV:
	case TYPE_MULTI_TEXTURE_MUL3:
	case TYPE_MULTI_TEXTURE_MUL3_ENV:
	case TYPE_BLEND2_MUL:
	case TYPE_BLEND2_MUL_ENV:
	case TYPE_BLEND3_MUL:
	case TYPE_BLEND3_MUL_ENV:
		info->tex_mode = 0;
		break;
	case TYPE_MULTI_TEXTURE_ADD2_IDENTITY:
	case TYPE_MULTI_TEXTURE_ADD2_IDENTITY_ENV:
	case TYPE_MULTI_TEXTURE_ADD2_FIXED_COLOR:
	case TYPE_MULTI_TEXTURE_ADD2_FIXED_COLOR_ENV:
	case TYPE_MULTI_TEXTURE_ADD2_1_1:
	case TYPE_MULTI_TEXTURE_ADD2_1_1_ENV:
	case TYPE_MULTI_TEXTURE_ADD3_1_1:
	case TYPE_MULTI_TEXTURE_ADD3_1_1_ENV:
		info->tex_mode = 1;
		break;
	case TYPE_MULTI_TEXTURE_ADD2:
	case TYPE_MULTI_TEXTURE_ADD2_ENV:
	case TYPE_MULTI_TEXTURE_ADD3:
	case TYPE_MULTI_TEXTURE_ADD3_ENV:
	case TYPE_BLEND2_ADD:
	case TYPE_BLEND2_ADD_ENV:
	case TYPE_BLEND3_ADD:
	case TYPE_BLEND3_ADD_ENV:
		info->tex_mode = 2;
		break;
	case TYPE_BLEND2_ALPHA:
	case TYPE_BLEND2_ALPHA_ENV:
	case TYPE_BLEND3_ALPHA:
	case TYPE_BLEND3_ALPHA_ENV:
		info->tex_mode = 3;
		break;
	case TYPE_BLEND2_ONE_MINUS_ALPHA:
	case TYPE_BLEND2_ONE_MINUS_ALPHA_ENV:
	case TYPE_BLEND3_ONE_MINUS_ALPHA:
	case TYPE_BLEND3_ONE_MINUS_ALPHA_ENV:
		info->tex_mode = 4;
		break;
	case TYPE_BLEND2_MIX_ALPHA:
	case TYPE_BLEND2_MIX_ALPHA_ENV:
	case TYPE_BLEND3_MIX_ALPHA:
	case TYPE_BLEND3_MIX_ALPHA_ENV:
		info->tex_mode = 5;
		break;
	case TYPE_BLEND2_MIX_ONE_MINUS_ALPHA:
	case TYPE_BLEND2_MIX_ONE_MINUS_ALPHA_ENV:
	case TYPE_BLEND3_MIX_ONE_MINUS_ALPHA:
	case TYPE_BLEND3_MIX_ONE_MINUS_ALPHA_ENV:
		info->tex_mode = 6;
		break;
	case TYPE_BLEND2_DST_COLOR_SRC_ALPHA:
	case TYPE_BLEND2_DST_COLOR_SRC_ALPHA_ENV:
	case TYPE_BLEND3_DST_COLOR_SRC_ALPHA:
	case TYPE_BLEND3_DST_COLOR_SRC_ALPHA_ENV:
		info->tex_mode = 7;
		break;
	default:
		break;
	}
}

static gl3_program_t *GL3_GetProgram( const Vk_Pipeline_Def *def )
{
	gl3_def_info_t	info;
	char			defines[512];
	gl3_program_t	*prog;
	GLuint			program;
	int				fog_stage = def->fog_stage ? 1 : 0;
	int				i;

	for ( i = 0; i < gl3_program_count; i++ ) {
		if ( gl3_programs[i].shader_type == (int)def->shader_type &&
		     gl3_programs[i].fog_stage == fog_stage ) {
			return gl3_programs[i].failed ? NULL : &gl3_programs[i];
		}
	}

	if ( gl3_program_count >= GL3_MAX_PROGRAMS ) {
		ri.Printf( PRINT_WARNING, "GLES3: program cache full (%d programs, shader type %i)\n",
			gl3_program_count, def->shader_type );
		return NULL;
	}

	GL3_ClassifyDef( def, &info );

	defines[0] = '\0';
	if ( info.tx >= 2 ) Q_strcat( defines, sizeof( defines ), "#define USE_TX1\n" );
	if ( info.tx >= 3 ) Q_strcat( defines, sizeof( defines ), "#define USE_TX2\n" );
	if ( info.env ) Q_strcat( defines, sizeof( defines ), "#define USE_ENV\n" );
	if ( fog_stage ) Q_strcat( defines, sizeof( defines ), "#define USE_FOG\n" );
	if ( info.color == 1 ) Q_strcat( defines, sizeof( defines ), "#define USE_CLX_IDENT\n" );
	if ( info.color == 2 ) Q_strcat( defines, sizeof( defines ), "#define USE_FIXED_COLOR\n" );
	if ( info.color == 3 ) {
		// The vertex stage has no entity-colour variant: it uses the fixed
		// colour path, the fragment stage reads ent_color0 from the UBO.
		Q_strcat( defines, sizeof( defines ), "#define USE_FIXED_COLOR\n" );
		Q_strcat( defines, sizeof( defines ), "#define USE_ENT_COLOR\n" );
	}
	if ( info.cl1 ) Q_strcat( defines, sizeof( defines ), "#define USE_CL1\n" );
	if ( info.cl2 ) Q_strcat( defines, sizeof( defines ), "#define USE_CL2\n" );
	if ( info.atest ) Q_strcat( defines, sizeof( defines ), "#define USE_ATEST\n" );
	if ( info.df ) Q_strcat( defines, sizeof( defines ), "#define USE_DF\n" );
	if ( info.linear ) Q_strcat( defines, sizeof( defines ), "#define USE_LINE\n" );

	{
		uint32_t key = GL3_ProgramKey( (int)def->shader_type, fog_stage );
		program = GL3_ProgramFromCache( key );
	}
	if ( !program )
		program = GL3_LinkProgram( info.vs, info.fs, defines );
	if ( !program ) {
		// Cache the failure. A permutation the driver rejects (or a shader
		// source that is missing from the embedded table) used to be retried --
		// and re-logged -- on every single draw that asked for it, which is a
		// per-frame link storm and a stutter. One attempt per permutation is
		// enough; the failure is a real error and is reported once here.
		gl3_program_t *bad;

		ri.Printf( PRINT_WARNING, "GLES3: could not build program for shader type %i "
			"(fog stage %i); draws that need it are skipped\n",
			def->shader_type, fog_stage );

		if ( gl3_program_count < GL3_MAX_PROGRAMS ) {
			bad = &gl3_programs[gl3_program_count++];
			Com_Memset( bad, 0, sizeof( *bad ) );
			bad->shader_type = (int)def->shader_type;
			bad->fog_stage = fog_stage;
			bad->failed = qtrue;
		}
		return NULL;
	}

	prog = &gl3_programs[gl3_program_count++];
	Com_Memset( prog, 0, sizeof( *prog ) );
	prog->shader_type = (int)def->shader_type;
	prog->fog_stage = fog_stage;
	prog->program = program;

	if ( gl3_prewarm_done ) {
		gl3_late_programs++;
		if ( gl3_late_programs == 1 )
			ri.Printf( PRINT_WARNING, "GLES3: program built after the prewarm sweep: "
				"shader type %i fog stage %i (late link)\n", def->shader_type, fog_stage );
	}

	prog->loc_mvp = qglGetUniformLocation( program, "mvp" );
	prog->loc_texture0 = qglGetUniformLocation( program, "texture0" );
	prog->loc_texture1 = qglGetUniformLocation( program, "texture1" );
	prog->loc_texture2 = qglGetUniformLocation( program, "texture2" );
	prog->loc_fog_texture = qglGetUniformLocation( program, "fog_texture" );
	// light_frag.tmpl spells its fog sampler "fogtexture" (no underscore), and
	// the converter's unit table used to miss that name: it stayed on binding 0
	// next to texture0, so the per-pixel dlight pass sampled the surface's own
	// diffuse texture as the fog map (fog.a then darkened by the wrong alpha).
	// The converter now maps it to unit 3; look up both spellings so the unit-3
	// bind reaches the sampler on every permutation.
	if ( prog->loc_fog_texture < 0 )
		prog->loc_fog_texture = qglGetUniformLocation( program, "fogtexture" );
	prog->loc_alpha_test_func = qglGetUniformLocation( program, "alpha_test_func" );
	prog->loc_alpha_test_value = qglGetUniformLocation( program, "alpha_test_value" );
	prog->loc_depth_fragment = qglGetUniformLocation( program, "depth_fragment" );
	prog->loc_alpha_to_coverage = qglGetUniformLocation( program, "alpha_to_coverage" );
	prog->loc_color_mode = qglGetUniformLocation( program, "color_mode" );
	prog->loc_abs_light = qglGetUniformLocation( program, "abs_light" );
	prog->loc_tex_mode = qglGetUniformLocation( program, "tex_mode" );
	prog->loc_discard_mode = qglGetUniformLocation( program, "discard_mode" );
	prog->loc_identity_color = qglGetUniformLocation( program, "identity_color" );
	prog->loc_identity_alpha = qglGetUniformLocation( program, "identity_alpha" );
	prog->loc_acff = qglGetUniformLocation( program, "acff" );

	// The linked program, not the front end, says which vertex inputs exist.
	prog->attrib_mask = GL3_ProbeAttribMask( program );

	// glUniform* requires the program to be current. Setting the defaults below
	// without it is GL_INVALID_OPERATION and leaves every specialization value
	// at zero (tex_mode 0, identity colour/alpha 0, ...), which is a wrong-colour
	// bug on every multitexture/fixed-colour/identity stage. The sampler units
	// are also set here so a driver that ignores layout(binding=) still samples
	// the right textures.
	GL3_UseProgram( prog->program );

	if ( prog->loc_texture0 >= 0 ) qglUniform1i( prog->loc_texture0, 0 );
	if ( prog->loc_texture1 >= 0 ) qglUniform1i( prog->loc_texture1, 1 );
	if ( prog->loc_texture2 >= 0 ) qglUniform1i( prog->loc_texture2, 2 );
	if ( prog->loc_fog_texture >= 0 ) qglUniform1i( prog->loc_fog_texture, 3 );

	// Defaults the Vulkan specialization constants used to bake in.
	if ( prog->loc_alpha_test_func >= 0 ) qglUniform1i( prog->loc_alpha_test_func, 0 );
	if ( prog->loc_alpha_test_value >= 0 ) qglUniform1f( prog->loc_alpha_test_value, 0.0f );
	if ( prog->loc_depth_fragment >= 0 ) qglUniform1f( prog->loc_depth_fragment, 0.85f );
	if ( prog->loc_alpha_to_coverage >= 0 ) qglUniform1i( prog->loc_alpha_to_coverage, 0 );
	if ( prog->loc_color_mode >= 0 ) qglUniform1i( prog->loc_color_mode, info.color_mode );
	if ( prog->loc_abs_light >= 0 ) qglUniform1i( prog->loc_abs_light, 0 );
	if ( prog->loc_tex_mode >= 0 ) qglUniform1i( prog->loc_tex_mode, info.tex_mode );
	if ( prog->loc_discard_mode >= 0 ) qglUniform1i( prog->loc_discard_mode, 0 );
	if ( prog->loc_identity_color >= 0 ) qglUniform1f( prog->loc_identity_color, 1.0f );
	if ( prog->loc_identity_alpha >= 0 ) qglUniform1f( prog->loc_identity_alpha, 1.0f );
	if ( prog->loc_acff >= 0 ) qglUniform1i( prog->loc_acff, 0 );

	GL3_UseProgram( 0 );

	prog->tex_mode = info.tex_mode;
	prog->color_mode = info.color_mode;

	GL3_CacheStore( prog );

	return prog;
}

// ---------------------------------------------------------------------------
// Depth/state mapping (mirrors create_pipeline's state setup)
// ---------------------------------------------------------------------------

// One state word, two factor slots: GLS_SRCBLEND_* is the source factor and
// GLS_DSTBLEND_* is the destination factor, and the *set* keyword on each side
// names the factor of that side (Q3's `blendFunc <src> <dst>`). The old code
// ORed the two sides' case labels together, so GLS_DSTBLEND_SRC_COLOR returned
// GL_DST_COLOR -- the destination factor one enum over. That is the
// `blendFunc GL_ZERO GL_SRC_COLOR` stage (a common two-stage collapse, see
// tr_shader.c collapse[] and GLS_DSTBLEND_SRC_COLOR) drawing with the wrong
// destination factor. create_pipeline in renderervk/vk.c maps the same bits to
// VK_BLEND_FACTOR_SRC_COLOR / VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR; match it.
static GLenum GL3_BlendFactor( unsigned int bits )
{
	switch ( bits ) {
	case GLS_SRCBLEND_ZERO:
	case GLS_DSTBLEND_ZERO:
		return GL_ZERO;
	case GLS_SRCBLEND_ONE:
	case GLS_DSTBLEND_ONE:
		return GL_ONE;
	case GLS_SRCBLEND_DST_COLOR:
	case GLS_DSTBLEND_SRC_COLOR:
		if ( bits == GLS_DSTBLEND_SRC_COLOR )
			return GL_SRC_COLOR;
		return GL_DST_COLOR;
	case GLS_SRCBLEND_ONE_MINUS_DST_COLOR:
	case GLS_DSTBLEND_ONE_MINUS_SRC_COLOR:
		if ( bits == GLS_DSTBLEND_ONE_MINUS_SRC_COLOR )
			return GL_ONE_MINUS_SRC_COLOR;
		return GL_ONE_MINUS_DST_COLOR;
	case GLS_SRCBLEND_SRC_ALPHA:
	case GLS_DSTBLEND_SRC_ALPHA:
		return GL_SRC_ALPHA;
	case GLS_SRCBLEND_ONE_MINUS_SRC_ALPHA:
	case GLS_DSTBLEND_ONE_MINUS_SRC_ALPHA:
		return GL_ONE_MINUS_SRC_ALPHA;
	case GLS_SRCBLEND_DST_ALPHA:
	case GLS_DSTBLEND_DST_ALPHA:
		return GL_DST_ALPHA;
	case GLS_SRCBLEND_ONE_MINUS_DST_ALPHA:
	case GLS_DSTBLEND_ONE_MINUS_DST_ALPHA:
		return GL_ONE_MINUS_DST_ALPHA;
	case GLS_SRCBLEND_ALPHA_SATURATE:
		return GL_SRC_ALPHA_SATURATE;
	default:
		return GL_ONE;
	}
}

// ---------------------------------------------------------------------------
// Uniform value cache (EF2 tr_program.c GLES3_UniformCached, ported)
//
// A value set on a program it is already the current program of costs a driver
// validation pass and changes nothing. The cache stores the value, so a hit is
// exact; when the write would be invalid (program not current) it is dropped,
// which is also what the raw qglUniform* call would have done (silently).
// ---------------------------------------------------------------------------
typedef enum {
	GL3_UNIF_ISSUE = 0,		// value differs: issue it and remember
	GL3_UNIF_SKIP,			// already there
	GL3_UNIF_UNBOUND		// program not current: the call would be invalid
} gl3_unif_verdict_t;

static gl3_unif_verdict_t GL3_UniformCached( GLuint program, GLint location, const void *v, int n )
{
	gl3_unif_cache_t *e;
	unsigned slot;

	slot = ( program * 31u + (unsigned)location ) & ( GL3_UNIF_CACHE_SIZE - 1 );
	e = &gl3_unif_cache[slot];

	if ( gl3_program_bound != program ) {
		e->used = 0;
		return GL3_UNIF_UNBOUND;
	}

	if ( n > GL3_UNIF_CACHE_VALS ) {
		e->used = 0;
		return GL3_UNIF_ISSUE;
	}
	if ( e->used && e->program == program && e->location == location &&
	     e->count == (short)n && memcmp( e->val, v, (size_t)n * sizeof( float ) ) == 0 ) {
		return GL3_UNIF_SKIP;
	}

	e->used = 1;
	e->program = program;
	e->location = location;
	e->count = (short)n;
	memcpy( e->val, v, (size_t)n * sizeof( float ) );
	return GL3_UNIF_ISSUE;
}

static void GL3_Uniform1i( GLuint program, GLint location, int v )
{
	if ( location < 0 )
		return;
	if ( gl3_dedupe ) {
		switch ( GL3_UniformCached( program, location, &v, 1 ) ) {
		case GL3_UNIF_SKIP:
			GL3_STAT( gl3_stats.unif_skipped++ );
			return;
		case GL3_UNIF_UNBOUND:
			return;
		default:
			break;
		}
	} else if ( gl3_program_bound != program ) {
		return;
	}
	qglUniform1i( location, v );
	GL3_STAT( gl3_stats.unif_issued++ );
}

static void GL3_Uniform1f( GLuint program, GLint location, float v )
{
	if ( location < 0 )
		return;
	if ( gl3_dedupe ) {
		switch ( GL3_UniformCached( program, location, &v, 1 ) ) {
		case GL3_UNIF_SKIP:
			GL3_STAT( gl3_stats.unif_skipped++ );
			return;
		case GL3_UNIF_UNBOUND:
			return;
		default:
			break;
		}
	} else if ( gl3_program_bound != program ) {
		return;
	}
	qglUniform1f( location, v );
	GL3_STAT( gl3_stats.unif_issued++ );
}

static void GL3_UniformMatrix4fv( GLuint program, GLint location, const float *m )
{
	if ( location < 0 )
		return;
	if ( gl3_dedupe ) {
		switch ( GL3_UniformCached( program, location, m, 16 ) ) {
		case GL3_UNIF_SKIP:
			GL3_STAT( gl3_stats.unif_skipped++ );
			return;
		case GL3_UNIF_UNBOUND:
			return;
		default:
			break;
		}
	} else if ( gl3_program_bound != program ) {
		return;
	}
	qglUniformMatrix4fv( location, 1, GL_FALSE, m );
	GL3_STAT( gl3_stats.unif_issued++ );
}

// The exact set of inputs GL3_SetState consumes. Hashing them (rather than the
// def pointer) keeps the key correct when two defs are byte-equal but live at
// different pipeline indices, and picks up the two runtime cvars the polygon
// offset arm reads.
static uint64_t GL3_StateKey( const Vk_Pipeline_Def *def, unsigned int state_bits )
{
	uint64_t k = 1469598103934665603ULL;

#define GL3_KEY_MIX( v )	do { k = ( k ^ (uint64_t)( v ) ) * 1099511628211ULL; } while ( 0 )

	GL3_KEY_MIX( state_bits );
	GL3_KEY_MIX( def->shader_type );
	GL3_KEY_MIX( def->face_culling );
	GL3_KEY_MIX( def->mirror );
	GL3_KEY_MIX( def->polygon_offset );
	GL3_KEY_MIX( def->depth_clear );
	GL3_KEY_MIX( def->shadow_phase );
	GL3_KEY_MIX( def->line_width );

	if ( def->polygon_offset ) {
		float f = r_offsetFactor ? r_offsetFactor->value : 0.0f;
		uint32_t bits;

		memcpy( &bits, &f, sizeof( bits ) );
		GL3_KEY_MIX( bits );
		f = r_offsetUnits ? r_offsetUnits->value : 0.0f;
		memcpy( &bits, &f, sizeof( bits ) );
		GL3_KEY_MIX( bits );
	}
#undef GL3_KEY_MIX

	return k;
}

static void GL3_SetState( const Vk_Pipeline_Def *def )
{
	unsigned int state_bits = def->state_bits;
	uint64_t key;

	// renderervk/vk.c create_pipeline forces GLS_DEPTHMASK_TRUE for the
	// depth-fragment pass: that stage writes gl_FragDepth and exists precisely
	// to seed depth for the alpha-tested stage that follows, so it must write.
	// The stage's own state bits do not carry the mask.
	if ( def->shader_type == TYPE_SIGNLE_TEXTURE_DF )
		state_bits |= GLS_DEPTHMASK_TRUE;

	key = GL3_StateKey( def, state_bits );
	if ( gl3_dedupe && gl3_state_valid && key == gl3_state_key ) {
		GL3_STAT( gl3_stats.state_skipped++ );
		return;
	}
	gl3_state_key = key;
	gl3_state_valid = qtrue;
	GL3_STAT( gl3_stats.state_issued++ );

	if ( state_bits & GLS_DEPTHTEST_DISABLE )
		qglDisable( GL_DEPTH_TEST );
	else
		qglEnable( GL_DEPTH_TEST );

	qglDepthMask( ( state_bits & GLS_DEPTHMASK_TRUE ) ? GL_TRUE : GL_FALSE );
	qglDepthFunc( ( state_bits & GLS_DEPTHFUNC_EQUAL ) ? GL_EQUAL : GL_GEQUAL );

	if ( def->depth_clear ) {
		qglEnable( GL_DEPTH_TEST );
		qglDepthMask( GL_TRUE );
		qglDepthFunc( GL_ALWAYS );
	}

	if ( state_bits & ( GLS_SRCBLEND_BITS | GLS_DSTBLEND_BITS ) ) {
		qglEnable( GL_BLEND );
		qglBlendEquation( GL_FUNC_ADD );	// create_pipeline: colorBlendOp/alphaBlendOp = ADD
		qglBlendFunc( GL3_BlendFactor( state_bits & GLS_SRCBLEND_BITS ),
		              GL3_BlendFactor( state_bits & GLS_DSTBLEND_BITS ) );
	} else {
		qglDisable( GL_BLEND );
	}

	switch ( def->face_culling ) {
	case CT_FRONT_SIDED:
		qglEnable( GL_CULL_FACE );
		qglCullFace( def->mirror ? GL_FRONT : GL_BACK );
		break;
	case CT_BACK_SIDED:
		qglEnable( GL_CULL_FACE );
		qglCullFace( def->mirror ? GL_BACK : GL_FRONT );
		break;
	default:
		qglDisable( GL_CULL_FACE );
		break;
	}

	if ( def->polygon_offset ) {
		qglEnable( GL_POLYGON_OFFSET_FILL );
		// Reversed depth: a decal must end up closer, i.e. at a larger depth.
		qglPolygonOffset( -r_offsetFactor->value, -r_offsetUnits->value );
	} else {
		qglDisable( GL_POLYGON_OFFSET_FILL );
	}

	if ( def->line_width > 1 ) {
		// GLES core only guarantees width 1; drivers may clamp silently. Depth
		// prepass is off by default for exactly this reason.
		qglLineWidth( (GLfloat)def->line_width );
	} else {
		qglLineWidth( 1.0f );
	}

	// Stencil shadows (r_shadows 2), same phases as the Vulkan pipelines.
	if ( def->shadow_phase != SHADOW_DISABLED ) {
		qglEnable( GL_STENCIL_TEST );
		qglStencilMask( 0xFF );
		if ( def->shadow_phase == SHADOW_EDGES ) {
			qglStencilFunc( GL_ALWAYS, 0, 0xFF );
			qglStencilOp( GL_KEEP, GL_KEEP,
				( def->face_culling == CT_FRONT_SIDED ) ? GL_INCR : GL_DECR );
			qglColorMask( GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE );
		} else {
			qglStencilFunc( GL_NOTEQUAL, 0, 0xFF );
			qglStencilOp( GL_KEEP, GL_KEEP, GL_KEEP );
			qglColorMask( GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE );
		}
	} else {
		qglDisable( GL_STENCIL_TEST );
		qglColorMask( GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE );
	}

	if ( def->shader_type == TYPE_SIGNLE_TEXTURE_DF || def->depth_clear )
		qglColorMask( GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE );

	qglFrontFace( GL_CW );	// Q3 default vertex order

}

// ---------------------------------------------------------------------------
// Viewport / scissor (same rectangles the Vulkan backend computes)
// ---------------------------------------------------------------------------

static void GL3_ViewportRect( int *x, int *y, int *w, int *h )
{
	if ( backEnd.projection2D ) {
		*x = 0;
		*y = 0;
		*w = gl3_width;
		*h = gl3_height;
	} else {
		// GL viewport origin is bottom-left; the Vulkan backend's Y expression
		// is already that value (renderHeight - top - height).
		*x = (int)( backEnd.viewParms.viewportX * vk.renderScaleX );
		*y = (int)( vk.renderHeight - ( backEnd.viewParms.viewportY + backEnd.viewParms.viewportHeight ) * vk.renderScaleY );
		*w = (int)( backEnd.viewParms.viewportWidth * vk.renderScaleX );
		*h = (int)( backEnd.viewParms.viewportHeight * vk.renderScaleY );
	}

	if ( *x < 0 ) *x = 0;
	if ( *y < 0 ) *y = 0;
	if ( *x + *w > gl3_width ) *w = gl3_width - *x;
	if ( *y + *h > gl3_height ) *h = gl3_height - *y;
	if ( *w < 0 ) *w = 0;
	if ( *h < 0 ) *h = 0;
}

static void GL3_ScissorRect( int *x, int *y, int *w, int *h )
{
	if ( backEnd.viewParms.portalView != PV_NONE ) {
		*x = backEnd.viewParms.scissorX;
		*y = gl3_height - backEnd.viewParms.scissorY - backEnd.viewParms.scissorHeight;
		*w = backEnd.viewParms.scissorWidth;
		*h = backEnd.viewParms.scissorHeight;

		if ( *x < 0 ) *x = 0;
		if ( *y < 0 ) *y = 0;
		if ( *x + *w > gl3_width ) *w = gl3_width - *x;
		if ( *y + *h > gl3_height ) *h = gl3_height - *y;
		if ( *w < 0 ) *w = 0;
		if ( *h < 0 ) *h = 0;
	} else {
		GL3_ViewportRect( x, y, w, h );
	}
}

static void GL3_UpdateViewport( Vk_Depth_Range depth_range )
{
	int x, y, w, h;
	float zn, zf;

	GL3_ViewportRect( &x, &y, &w, &h );
	if ( x != gl3_vp_cache[0] || y != gl3_vp_cache[1] || w != gl3_vp_cache[2] || h != gl3_vp_cache[3] ) {
		qglViewport( x, y, w, h );
		gl3_vp_cache[0] = x; gl3_vp_cache[1] = y;
		gl3_vp_cache[2] = w; gl3_vp_cache[3] = h;
	}

	GL3_ScissorRect( &x, &y, &w, &h );
	if ( x != gl3_sc_cache[0] || y != gl3_sc_cache[1] || w != gl3_sc_cache[2] || h != gl3_sc_cache[3] ) {
		qglScissor( x, y, w, h );
		gl3_sc_cache[0] = x; gl3_sc_cache[1] = y;
		gl3_sc_cache[2] = w; gl3_sc_cache[3] = h;
	}
	qglEnable( GL_SCISSOR_TEST );

	switch ( depth_range ) {
	case DEPTH_RANGE_ZERO:
#ifdef USE_REVERSED_DEPTH
		zn = 1.0f; zf = 1.0f;
#else
		zn = 0.0f; zf = 0.0f;
#endif
		break;
	case DEPTH_RANGE_ONE:
#ifdef USE_REVERSED_DEPTH
		zn = 0.0f; zf = 0.0f;
#else
		zn = 1.0f; zf = 1.0f;
#endif
		break;
	case DEPTH_RANGE_WEAPON:
#ifdef USE_REVERSED_DEPTH
		zn = 0.6f; zf = 1.0f;
#else
		zn = 0.0f; zf = 0.3f;
#endif
		break;
	default:
		zn = 0.0f; zf = 1.0f;
		break;
	}

	if ( zn != gl3_dr_cache[0] || zf != gl3_dr_cache[1] ) {
		qglDepthRangef( zn, zf );
		gl3_dr_cache[0] = zn;
		gl3_dr_cache[1] = zf;
	}
}

// ---------------------------------------------------------------------------
// MVP (GL conventions: no Vulkan Y flip, 2D flips Y)
// ---------------------------------------------------------------------------

static void GL3_DefaultMVP( float *mvp )
{
	if ( backEnd.projection2D ) {
		float w = (float)gl3_width;
		float h = (float)gl3_height;

		mvp[0]  =  2.0f / w; mvp[1]  =  0.0f;      mvp[2]  = 0.0f; mvp[3]  = 0.0f;
		mvp[4]  =  0.0f;     mvp[5]  = -2.0f / h;   mvp[6]  = 0.0f; mvp[7]  = 0.0f;
		mvp[8]  =  0.0f;     mvp[9]  =  0.0f;       mvp[10] = 0.0f; mvp[11] = 0.0f;
		mvp[12] = -1.0f;     mvp[13] =  1.0f;       mvp[14] = 1.0f; mvp[15] = 1.0f;
	} else {
		// vk_world.modelview_transform is what the shared front end refreshes
		// before each draw (world, entity or shadow pass); using it keeps the
		// GL path identical to the Vulkan one, minus its Y flip.
		myGlMultMatrix( vk_world.modelview_transform,
		                backEnd.viewParms.projectionMatrix, mvp );
	}
}

// ---------------------------------------------------------------------------
// GL objects
// ---------------------------------------------------------------------------

static void GL3_CreateTarget( GLuint *fbo, GLuint *color, GLuint *depth, int width, int height )
{
	qglGenTextures( 1, color );
	qglBindTexture( GL_TEXTURE_2D, *color );
	qglTexImage2D( GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0,
		GL_RGBA, GL_UNSIGNED_BYTE, NULL );
	qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR );
	qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR );
	qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE );
	qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE );

	qglGenRenderbuffers( 1, depth );
	qglBindRenderbuffer( GL_RENDERBUFFER, *depth );
	qglRenderbufferStorage( GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, width, height );

	qglGenFramebuffers( 1, fbo );
	qglBindFramebuffer( GL_FRAMEBUFFER, *fbo );
	qglFramebufferTexture2D( GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, *color, 0 );
	qglFramebufferRenderbuffer( GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, *depth );

	if ( qglCheckFramebufferStatus( GL_FRAMEBUFFER ) != GL_FRAMEBUFFER_COMPLETE )
		ri.Printf( PRINT_WARNING, "GLES3: framebuffer incomplete\n" );

	qglBindFramebuffer( GL_FRAMEBUFFER, 0 );
	qglBindRenderbuffer( GL_RENDERBUFFER, 0 );
	qglBindTexture( GL_TEXTURE_2D, 0 );
}

static void GL3_DestroyTarget( GLuint *fbo, GLuint *color, GLuint *depth )
{
	if ( *fbo ) { qglDeleteFramebuffers( 1, fbo ); *fbo = 0; }
	if ( *color ) { qglDeleteTextures( 1, color ); *color = 0; }
	if ( *depth ) { qglDeleteRenderbuffers( 1, depth ); *depth = 0; }
}

// MSAA selection.
//
// GLES 3.2 multisampled renderbuffers are core and every mobile driver handles
// them, so the *correctness* reason for the Vulkan module's Mali/PowerVR gate (a
// Vulkan swapchain/queue device-loss defect) does not apply here. The *cost*
// reason applies to every mobile part: this backend renders the whole scene at
// N samples and then resolves the full colour (and depth) attachment every
// frame.
//
// The port ships `r_ext_multisample 4` in android_defaults.cfg -- a Vulkan-era
// default that on Vulkan only ever took effect on devices its gate did not
// cover. Inheriting it silently made GLES3 run 4x at 1080p+: on the Thor
// (Adreno 740) KGSL measured ~87% busy with the frame locked at 60 fps.
//
// Policy: a request at or below the port default is treated as "no explicit
// MSAA request" and runs at 1 sample (no MSAA target, no resolve, no extra
// bandwidth). Raising r_ext_multisample ABOVE the port default is a deliberate
// opt-in and is honoured, capped by GL_MAX_SAMPLES. One log line states which
// happened, and why.
#define GL3_MSAA_PORT_DEFAULT 4

static qboolean GL3_StoreIsMapped( void )
{
	return ( gl3_store_frame && gl3_store_frame->mapped ) ? qtrue : qfalse;
}

// Only called from vk_initialize(), i.e. once per renderer init/restart.
static int GL3_ChooseSamples( void )
{
	const char *renderer = qglGetString ? (const char *)qglGetString( GL_RENDERER ) : "";
	GLint maxSamples = 1;
	int requested = r_ext_multisample ? r_ext_multisample->integer : 1;

	if ( requested < 2 )
		return 1;

	qglGetIntegerv( GL_MAX_SAMPLES, &maxSamples );
	if ( maxSamples < 2 )
		return 1;

	if ( requested <= GL3_MSAA_PORT_DEFAULT ) {
		ri.Printf( PRINT_ALL,
			"GLES3: MSAA off on %s: r_ext_multisample %d is the port default, not an explicit "
			"request (a %dx full-scene fill plus a per-frame resolve is not worth the bandwidth "
			"on a mobile GPU; set r_ext_multisample above %d to force it)\n",
			renderer, requested, requested, GL3_MSAA_PORT_DEFAULT );
		return 1;
	}

	if ( requested > maxSamples )
		requested = maxSamples;

	ri.Printf( PRINT_DEVELOPER, "GLES3: MSAA on, %d samples (explicit r_ext_multisample %d)\n",
		requested, r_ext_multisample->integer );

	return requested;
}

static void GL3_CreateMSAA( void )
{
	if ( gl3_samples < 2 )
		return;

	qglGenRenderbuffers( 1, &gl3_msaa_color );
	qglBindRenderbuffer( GL_RENDERBUFFER, gl3_msaa_color );
	qglRenderbufferStorageMultisample( GL_RENDERBUFFER, gl3_samples, GL_RGBA8, gl3_width, gl3_height );

	// The depth/stencil attachment must be multisampled too: rendering into a
	// single-sample depth buffer inside the multisampled framebuffer is not a
	// legal combination.
	qglGenRenderbuffers( 1, &gl3_msaa_depth );
	qglBindRenderbuffer( GL_RENDERBUFFER, gl3_msaa_depth );
	qglRenderbufferStorageMultisample( GL_RENDERBUFFER, gl3_samples, GL_DEPTH24_STENCIL8, gl3_width, gl3_height );

	qglGenFramebuffers( 1, &gl3_msaa_fbo );
	qglBindFramebuffer( GL_FRAMEBUFFER, gl3_msaa_fbo );
	qglFramebufferRenderbuffer( GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, gl3_msaa_color );
	qglFramebufferRenderbuffer( GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, gl3_msaa_depth );
	if ( qglCheckFramebufferStatus( GL_FRAMEBUFFER ) != GL_FRAMEBUFFER_COMPLETE ) {
		ri.Printf( PRINT_WARNING, "GLES3: multisampled framebuffer incomplete; falling back to 1 sample\n" );
		qglBindFramebuffer( GL_FRAMEBUFFER, 0 );
		qglDeleteFramebuffers( 1, &gl3_msaa_fbo ); gl3_msaa_fbo = 0;
		qglDeleteRenderbuffers( 1, &gl3_msaa_color ); gl3_msaa_color = 0;
		qglDeleteRenderbuffers( 1, &gl3_msaa_depth ); gl3_msaa_depth = 0;
		gl3_samples = 1;
		return;
	}
	qglBindFramebuffer( GL_FRAMEBUFFER, 0 );
	qglBindRenderbuffer( GL_RENDERBUFFER, 0 );
}

static void GL3_DestroyMSAA( void )
{
	if ( gl3_msaa_fbo ) { qglDeleteFramebuffers( 1, &gl3_msaa_fbo ); gl3_msaa_fbo = 0; }
	if ( gl3_msaa_color ) { qglDeleteRenderbuffers( 1, &gl3_msaa_color ); gl3_msaa_color = 0; }
	if ( gl3_msaa_depth ) { qglDeleteRenderbuffers( 1, &gl3_msaa_depth ); gl3_msaa_depth = 0; }
}

static void GL3_CreateTargets( void )
{
	if ( gl3_main_fbo )
		return;

	gl3_screenmap_w = gl3_width / 16;
	gl3_screenmap_h = gl3_height / 16;
	if ( gl3_screenmap_w < 4 )
		gl3_screenmap_w = 4;
	if ( gl3_screenmap_h < 4 )
		gl3_screenmap_h = 4;

	GL3_CreateTarget( &gl3_main_fbo, &gl3_main_color, &gl3_main_depth, gl3_width, gl3_height );
	GL3_CreateTarget( &gl3_screenmap_fbo, &gl3_screenmap_color, &gl3_screenmap_depth,
		gl3_screenmap_w, gl3_screenmap_h );

	// The screenMap pass writes the mirror image; the front end binds it by
	// descriptor, the same convention as an image_t.
	vk.screenMap.color_descriptor = GL3_DescriptorFromTexture( gl3_screenmap_color );
	vk.screenMap.color_image_view = (VkImageView)(uintptr_t)gl3_screenmap_color;
}

// Completeness of every off-screen target, stated once at init. A target that
// is incomplete is not a draw failure: the driver rejects the whole render pass
// and the composite then samples a texture nothing ever wrote, which looks
// exactly like a black screen with a running game.
static void GL3_LogTarget( const char *name, GLuint fbo, GLuint color, GLuint depth, int w, int h )
{
	GLenum status;

	if ( !fbo ) {
		ri.Printf( PRINT_WARNING, "GLES3: target %-9s : NOT CREATED\n", name );
		return;
	}

	qglBindFramebuffer( GL_FRAMEBUFFER, fbo );
	status = qglCheckFramebufferStatus( GL_FRAMEBUFFER );
	qglBindFramebuffer( GL_FRAMEBUFFER, 0 );

	if ( status == GL_FRAMEBUFFER_COMPLETE )
		ri.Printf( PRINT_DEVELOPER, "GLES3: target %-9s : complete (%dx%d, colour=%u depth=%u)\n",
			name, w, h, color, depth );
	else
		ri.Printf( PRINT_WARNING,
			"GLES3: target %-9s : INCOMPLETE (0x%04x, %dx%d, colour=%u depth=%u) -- "
			"its pass cannot render\n", name, (unsigned)status, w, h, color, depth );
}

// ---------------------------------------------------------------------------
// Bloom (M4)
//
// Same chain and constants as the Vulkan backend: extract the bright pixels at
// capture resolution through bloom.frag (r_bloom_threshold, threshold mode,
// modulate), four progressively halved gaussian blur pairs through blur.frag
// (texoffset = 1.2 / size, 6/5 weighted 3-tap), then additive-blend the four
// vertical results into the resolved scene through blend.frag with
// r_bloom_intensity as the factor. Runs after the MSAA resolve and before the
// gamma composite, which is the Vulkan pass order.
// ---------------------------------------------------------------------------

static void GL3_BloomTexture( GLuint *tex, int w, int h )
{
	qglGenTextures( 1, tex );
	qglBindTexture( GL_TEXTURE_2D, *tex );
	qglTexImage2D( GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL );
	qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR );
	qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR );
	qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE );
	qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE );
	qglBindTexture( GL_TEXTURE_2D, 0 );
}

static qboolean GL3_EnsureBloom( void )
{
	int i, w, h;

	if ( !r_bloom->integer )
		return qfalse;

	if ( gl3_bloom_tex[0] )
		return qtrue;

	GL3_BloomTexture( &gl3_bloom_tex[0], gl3_width, gl3_height );
	gl3_bloom_w[0] = gl3_width;
	gl3_bloom_h[0] = gl3_height;

	w = gl3_width;
	h = gl3_height;
	for ( i = 0; i < GL3_BLOOM_LEVELS; i++ ) {
		w = w > 1 ? w / 2 : 1;
		h = h > 1 ? h / 2 : 1;
		GL3_BloomTexture( &gl3_bloom_tex[1 + i * 2], w, h );	// horizontal
		GL3_BloomTexture( &gl3_bloom_tex[2 + i * 2], w, h );	// vertical
		gl3_bloom_w[1 + i * 2] = w;
		gl3_bloom_h[1 + i * 2] = h;
		gl3_bloom_w[2 + i * 2] = w;
		gl3_bloom_h[2 + i * 2] = h;
	}

	qglGenFramebuffers( 1, &gl3_bloom_fbo );
	GL3_InvalidateTextures();	// creation bound bloom textures on the active unit

	if ( !gl3_prog_extract ) {
		gl3_prog_extract = GL3_LinkProgram( "gamma.vert", "bloom.frag", NULL );
		gl3_prog_blur = GL3_LinkProgram( "gamma.vert", "blur.frag", NULL );
		gl3_prog_blend = GL3_LinkProgram( "gamma.vert", "blend.frag", NULL );
		if ( !gl3_prog_extract || !gl3_prog_blur || !gl3_prog_blend ) {
			ri.Printf( PRINT_WARNING, "GLES3: bloom program build failed; bloom disabled\n" );
			return qfalse;
		}
		gl3_extract_loc[0] = qglGetUniformLocation( gl3_prog_extract, "texture0" );
		gl3_extract_loc[1] = qglGetUniformLocation( gl3_prog_extract, "threshold" );
		gl3_extract_loc[2] = qglGetUniformLocation( gl3_prog_extract, "extract_mode" );
		gl3_extract_loc[3] = qglGetUniformLocation( gl3_prog_extract, "base_modulate" );
		gl3_blur_loc[0] = qglGetUniformLocation( gl3_prog_blur, "texture0" );
		gl3_blur_loc[1] = qglGetUniformLocation( gl3_prog_blur, "texoffset_x" );
		gl3_blur_loc[2] = qglGetUniformLocation( gl3_prog_blur, "texoffset_y" );
		gl3_blend_loc[0] = qglGetUniformLocation( gl3_prog_blend, "texture0" );
		gl3_blend_loc[1] = qglGetUniformLocation( gl3_prog_blend, "texture1" );
		gl3_blend_loc[2] = qglGetUniformLocation( gl3_prog_blend, "texture2" );
		gl3_blend_loc[3] = qglGetUniformLocation( gl3_prog_blend, "texture3" );
		gl3_blend_loc[4] = qglGetUniformLocation( gl3_prog_blend, "factor" );
	}

	return qtrue;
}

static void GL3_BloomDraw( GLuint target, int w, int h, GLuint source )
{
	qglBindFramebuffer( GL_FRAMEBUFFER, gl3_bloom_fbo );
	qglFramebufferTexture2D( GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target, 0 );
	qglViewport( 0, 0, w, h );
	qglDisable( GL_SCISSOR_TEST );
	qglDisable( GL_DEPTH_TEST );
	qglDisable( GL_BLEND );
	qglActiveTexture( GL_TEXTURE0 );
	qglBindTexture( GL_TEXTURE_2D, source );
	GL3_DrawFullscreenQuad();
}

static void GL3_ResolveMSAA( void )
{
	// The scene is rendered into a multisampled colour renderbuffer; the gamma
	// composite, the bloom chain and the capture paths all read the
	// single-sample gl3_main_color. Resolve once per frame, at the first point
	// that needs to read the scene (the bloom, or the end of the frame). After
	// that the rest of the frame draws single-sample into gl3_main_fbo, which is
	// the same trade the Vulkan backend makes with its post-bloom pass.
	if ( gl3_resolved ) {
		qglBindFramebuffer( GL_FRAMEBUFFER, gl3_main_fbo );
		return;
	}
	gl3_resolved = qtrue;

	if ( gl3_samples > 1 && gl3_msaa_fbo ) {
		qglBindFramebuffer( GL_READ_FRAMEBUFFER, gl3_msaa_fbo );
		qglBindFramebuffer( GL_DRAW_FRAMEBUFFER, gl3_main_fbo );

		// Colour and depth/stencil are resolved in two calls on purpose. A
		// DEPTH24_STENCIL8 attachment carries both aspects, and GLES requires
		// both mask bits when resolving such a format: a colour+depth blit in
		// one call (what this used to be) is GL_INVALID_OPERATION for the depth
		// part, which rejects the *whole* blit -- i.e. the scene never reaches
		// gl3_main_color and the composite draws a stale frame. That path only
		// became reachable now that the Mali/PowerVR MSAA gate is gone.
		qglBlitFramebuffer( 0, 0, gl3_width, gl3_height, 0, 0, gl3_width, gl3_height,
			GL_COLOR_BUFFER_BIT, GL_NEAREST );
		// Resolve depth too: the rest of the frame may draw 3D after this point
		// (the cgame's 3D item icons run inside CG_Draw2D) and it must depth
		// test against the scene it is drawn over, not an empty buffer.
		qglBlitFramebuffer( 0, 0, gl3_width, gl3_height, 0, 0, gl3_width, gl3_height,
			GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT, GL_NEAREST );
	}
	qglBindFramebuffer( GL_FRAMEBUFFER, gl3_main_fbo );
	// The resolve changed the draw target behind the state cache's back.
	GL3_InvalidateState();
}

static void GL3_RunBloom( void )
{
	int i;

	if ( !GL3_EnsureBloom() )
		return;

	// Extraction.
	GL3_UseProgram( gl3_prog_extract );
	if ( gl3_extract_loc[0] >= 0 ) qglUniform1i( gl3_extract_loc[0], 0 );
	if ( gl3_extract_loc[1] >= 0 ) qglUniform1f( gl3_extract_loc[1], r_bloom_threshold->value );
	if ( gl3_extract_loc[2] >= 0 ) qglUniform1i( gl3_extract_loc[2], r_bloom_threshold_mode->integer );
	if ( gl3_extract_loc[3] >= 0 ) qglUniform1i( gl3_extract_loc[3], r_bloom_modulate->integer );
	GL3_BloomDraw( gl3_bloom_tex[0], gl3_width, gl3_height, gl3_main_color );

	// Blur pairs; each level samples the previous level's vertical result.
	GL3_UseProgram( gl3_prog_blur );
	if ( gl3_blur_loc[0] >= 0 ) qglUniform1i( gl3_blur_loc[0], 0 );
	for ( i = 0; i < GL3_BLOOM_LEVELS; i++ ) {
		GLuint src = ( i == 0 ) ? gl3_bloom_tex[0] : gl3_bloom_tex[2 + ( i - 1 ) * 2];

		if ( gl3_blur_loc[1] >= 0 ) qglUniform1f( gl3_blur_loc[1], 1.2f / (float)gl3_bloom_w[1 + i * 2] );
		if ( gl3_blur_loc[2] >= 0 ) qglUniform1f( gl3_blur_loc[2], 0.0f );
		GL3_BloomDraw( gl3_bloom_tex[1 + i * 2], gl3_bloom_w[1 + i * 2], gl3_bloom_h[1 + i * 2], src );

		if ( gl3_blur_loc[1] >= 0 ) qglUniform1f( gl3_blur_loc[1], 0.0f );
		if ( gl3_blur_loc[2] >= 0 ) qglUniform1f( gl3_blur_loc[2], 1.2f / (float)gl3_bloom_h[2 + i * 2] );
		GL3_BloomDraw( gl3_bloom_tex[2 + i * 2], gl3_bloom_w[2 + i * 2], gl3_bloom_h[2 + i * 2], gl3_bloom_tex[1 + i * 2] );
	}

	// Additive composite into the resolved scene.
	qglBindFramebuffer( GL_FRAMEBUFFER, gl3_main_fbo );
	qglViewport( 0, 0, gl3_width, gl3_height );
	GL3_UseProgram( gl3_prog_blend );
	for ( i = 0; i < 4; i++ ) {
		qglActiveTexture( GL_TEXTURE0 + i );
		qglBindTexture( GL_TEXTURE_2D, gl3_bloom_tex[2 + i * 2] );
		if ( gl3_blend_loc[i] >= 0 ) qglUniform1i( gl3_blend_loc[i], i );
	}
	if ( gl3_blend_loc[4] >= 0 ) qglUniform1f( gl3_blend_loc[4], r_bloom_intensity->value );
	qglEnable( GL_BLEND );
	qglBlendFunc( GL_ONE, GL_ONE );
	GL3_DrawFullscreenQuad();
	qglDisable( GL_BLEND );
	GL3_UseProgram( 0 );
	// The chain wrote blend state and texture units directly; the next draw
	// must not trust either cache.
	GL3_InvalidateState();
	GL3_InvalidateTextures();
}

static void GL3_DestroyBloom( void )
{
	int i;

	for ( i = 0; i < 1 + GL3_BLOOM_LEVELS * 2; i++ ) {
		if ( gl3_bloom_tex[i] ) { qglDeleteTextures( 1, &gl3_bloom_tex[i] ); gl3_bloom_tex[i] = 0; }
	}
	if ( gl3_bloom_fbo ) { qglDeleteFramebuffers( 1, &gl3_bloom_fbo ); gl3_bloom_fbo = 0; }
	if ( gl3_prog_extract ) { qglDeleteProgram( gl3_prog_extract ); gl3_prog_extract = 0; }
	if ( gl3_prog_blur ) { qglDeleteProgram( gl3_prog_blur ); gl3_prog_blur = 0; }
	if ( gl3_prog_blend ) { qglDeleteProgram( gl3_prog_blend ); gl3_prog_blend = 0; }
}

static void GL3_CreateGammaProgram( void )
{
	GLuint vs, fs;
	const char *vs_src = GL3_ShaderSource( "gamma.vert" );
	const char *fs_src = GL3_ShaderSource( "gamma.frag" );
	GLint status = 0;
	char log[2048];

	if ( !vs_src || !fs_src )
		return;

	vs = GL3_CompileShader( GL_VERTEX_SHADER, vs_src, NULL );
	fs = GL3_CompileShader( GL_FRAGMENT_SHADER, fs_src, NULL );
	if ( !vs || !fs ) {
		if ( vs ) qglDeleteShader( vs );
		if ( fs ) qglDeleteShader( fs );
		return;
	}

	gl3_gamma_program = qglCreateProgram();
	qglAttachShader( gl3_gamma_program, vs );
	qglAttachShader( gl3_gamma_program, fs );
	qglLinkProgram( gl3_gamma_program );
	qglDeleteShader( vs );
	qglDeleteShader( fs );
	qglGetProgramiv( gl3_gamma_program, GL_LINK_STATUS, &status );
	if ( !status ) {
		qglGetProgramInfoLog( gl3_gamma_program, sizeof( log ), NULL, log );
		ri.Printf( PRINT_WARNING, "GLES3: gamma program link failed: %s\n", log );
		qglDeleteProgram( gl3_gamma_program );
		gl3_gamma_program = 0;
		return;
	}

	gl3_gamma_loc[0] = qglGetUniformLocation( gl3_gamma_program, "texture0" );
	gl3_gamma_loc[1] = qglGetUniformLocation( gl3_gamma_program, "gamma" );
	gl3_gamma_loc[2] = qglGetUniformLocation( gl3_gamma_program, "obScale" );
	gl3_gamma_loc[3] = qglGetUniformLocation( gl3_gamma_program, "greyscale" );
	gl3_gamma_loc[4] = qglGetUniformLocation( gl3_gamma_program, "ditherMode" );
	gl3_gamma_loc[5] = qglGetUniformLocation( gl3_gamma_program, "depth_r" );
	gl3_gamma_loc[6] = qglGetUniformLocation( gl3_gamma_program, "depth_g" );
	gl3_gamma_loc[7] = qglGetUniformLocation( gl3_gamma_program, "depth_b" );
}

// ---------------------------------------------------------------------------
// Backend entry points
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// Geometry store helpers (see the block comment above gl3_store[])
// ---------------------------------------------------------------------------

static void GL3_BindArrayBuffer( GLuint buffer )
{
	if ( gl3_bound_vbo == buffer )
		return;
	qglBindBuffer( GL_ARRAY_BUFFER, buffer );
	gl3_bound_vbo = buffer;
}

static void GL3_BindElementBuffer( GLuint buffer )
{
	if ( gl3_bound_ibo == buffer )
		return;
	qglBindBuffer( GL_ELEMENT_ARRAY_BUFFER, buffer );
	gl3_bound_ibo = buffer;
}

static void GL3_StoreRelease( gl3_store_t *s )
{
	if ( s->fence ) {
		qglDeleteSync( s->fence );
		s->fence = 0;
	}
	if ( s->buffer ) {
		if ( s->mapped ) {
			qglBindBuffer( GL_ARRAY_BUFFER, s->buffer );
			qglUnmapBuffer( GL_ARRAY_BUFFER );
			s->mapped = NULL;
			if ( gl3_bound_vbo == s->buffer )
				gl3_bound_vbo = 0;
		}
		qglDeleteBuffers( 1, &s->buffer );
		s->buffer = 0;
	}
	s->size = s->used = 0;
}

static void GL3_StoreCreate( gl3_store_t *s, uint32_t bytes )
{
	GLint got = 0;
	GLbitfield access = GL_MAP_WRITE_BIT;

	qglGenBuffers( 1, &s->buffer );
	if ( !s->buffer )
		return;
	qglBindBuffer( GL_ARRAY_BUFFER, s->buffer );
	gl3_bound_vbo = s->buffer;

	if ( gl3_store_persistent ) {
		qglBufferStorageEXT( GL_ARRAY_BUFFER, (GLsizeiptr)bytes, NULL,
			GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT_EXT | GL_MAP_COHERENT_BIT_EXT );
		s->mapped = (byte *)qglMapBufferRange( GL_ARRAY_BUFFER, 0, (GLsizeiptr)bytes,
			access | GL_MAP_PERSISTENT_BIT_EXT | GL_MAP_COHERENT_BIT_EXT );
		if ( !s->mapped ) {
			// The driver advertised the extension but refused a coherent
			// persistent mapping. Immutable storage cannot be re-specified, so
			// recreate the buffer and use the orphan+sub-data shape from here on
			// for every store (mixed paths would be harder to reason about).
			qglDeleteBuffers( 1, &s->buffer );
			s->buffer = 0;
			gl3_store_persistent = qfalse;
			gl3_store_arm_reason = "driver refused a persistent coherent mapping";
			qglGenBuffers( 1, &s->buffer );
			if ( !s->buffer )
				return;
			qglBindBuffer( GL_ARRAY_BUFFER, s->buffer );
			gl3_bound_vbo = s->buffer;
			qglBufferData( GL_ARRAY_BUFFER, (GLsizeiptr)bytes, NULL, GL_STREAM_DRAW );
		}
	} else {
		qglBufferData( GL_ARRAY_BUFFER, (GLsizeiptr)bytes, NULL, GL_STREAM_DRAW );
	}

	qglGetBufferParameteriv( GL_ARRAY_BUFFER, GL_BUFFER_SIZE, &got );
	s->size = got > 0 ? (uint32_t)got : bytes;
	s->used = 0;
	// A new size is a new shape: let the low-store warning fire again if the
	// frame still overruns it, instead of one line per session.
	gl3_store_overflow_reported = qfalse;
}

// Open the store for this frame: rotate, wait on the fence from the frame that
// used it last (GL3_STORE_COUNT frames ago), grow it if a frame needed more.
static void GL3_StoreBeginFrame( void )
{
	gl3_store_t *s;

	gl3_store_frame = NULL;
	if ( !gl3_store_enabled )
		return;

	gl3_store_cur = ( gl3_store_cur + 1 ) % GL3_STORE_COUNT;
	s = &gl3_store[gl3_store_cur];

	// Grow every store that is behind the measured peak at the same time. A
	// frame that overran raises gl3_store_want; resizing only the rotating one
	// would leave the other two overflowing for the next two frames and print
	// the low-store row twice more. GL defers deletion while the GPU may still
	// read a released buffer, so doing all three here is safe.
	{
		uint32_t want = gl3_store_want;
		int si;

		if ( want < GL3_STORE_INIT_BYTES )
			want = GL3_STORE_INIT_BYTES;
		if ( want > GL3_STORE_MAX_BYTES )
			want = GL3_STORE_MAX_BYTES;

		for ( si = 0; si < GL3_STORE_COUNT; si++ ) {
			gl3_store_t *g = &gl3_store[si];

			if ( !g->buffer || ( g->size < want && g->size < GL3_STORE_MAX_BYTES ) ) {
				GL3_StoreRelease( g );
				GL3_StoreCreate( g, want );
				if ( !g->buffer ) {
					gl3_store_enabled = qfalse;
					return;
				}
			}
		}
	}

	if ( s->fence ) {
		// Almost always already signalled (the store was submitted
		// GL3_STORE_COUNT-1 frames ago); bound the wait so a slow GPU cannot
		// wedge the thread. Only a mapped store needs the wait: the orphan path
		// renames the storage instead.
		if ( s->mapped )
			qglClientWaitSync( s->fence, 0, 2000000ULL );
		qglDeleteSync( s->fence );
		s->fence = 0;
	}

	if ( !s->mapped ) {
		// One orphan per frame: the only driver-side allocation left in the
		// draw path, and it is what keeps the appends from stalling on the
		// previous frame's reads. (A mapped store has immutable storage and must
		// not be re-specified.)
		qglBindBuffer( GL_ARRAY_BUFFER, s->buffer );
		gl3_bound_vbo = s->buffer;
		qglBufferData( GL_ARRAY_BUFFER, (GLsizeiptr)s->size, NULL, GL_STREAM_DRAW );
	} else {
		GL3_BindArrayBuffer( s->buffer );
	}

	s->used = 0;
	gl3_store_frame = s;
	gl3_bound_ibo = 0;	// the element array binding is VAO state per buffer
}

static void GL3_StoreEndFrame( void )
{
	gl3_store_t *s = gl3_store_frame;

	gl3_store_frame = NULL;
	if ( !s || !s->mapped )
		return;

	if ( s->fence )
		qglDeleteSync( s->fence );
	s->fence = qglFenceSync( GL_SYNC_GPU_COMMANDS_COMPLETE, 0 );
}

// Reserve `bytes` (aligned) in this frame's store. False means "this draw does
// not fit" -- the caller then uses the per-draw buffer, and the store grows at
// the next frame boundary.
static qboolean GL3_StoreReserve( uint32_t align, uint32_t bytes, uint32_t *offset )
{
	uint32_t off;

	if ( !gl3_store_frame || !bytes )
		return qfalse;

	off = (uint32_t)PAD( gl3_store_frame->used, align );
	if ( off + bytes > gl3_store_frame->size ) {
		// Grow to twice the measured peak, in 1 MiB steps (EF2's policy), so a
		// frame that just overran does not overrun again next frame.
		uint32_t need = off + bytes;
		uint32_t want = need > ( GL3_STORE_MAX_BYTES / 2 ) ? GL3_STORE_MAX_BYTES : need * 2;

		want = ( want + ( 1u << 20 ) - 1 ) & ~( ( 1u << 20 ) - 1 );
		if ( want > GL3_STORE_MAX_BYTES )
			want = GL3_STORE_MAX_BYTES;
		if ( want > gl3_store_want )
			gl3_store_want = want;	// monotonic: every store grows to it
		if ( gl3_stats_on )
			gl3_stats.store_fallbacks++;
		gl3_store_fallbacks_total++;
		if ( !gl3_store_overflow_reported ) {
			gl3_store_overflow_reported = qtrue;
			ri.Printf( PRINT_WARNING,
				"GLES3: geometry store low: frame used %u of %u, draw needs %u more "
				"(fallback #%u); that draw takes the per-draw path, store grows to %u "
				"next frame\n",
				gl3_store_frame->used, gl3_store_frame->size, bytes,
				gl3_store_fallbacks_total, gl3_store_want );
		}
		return qfalse;
	}

	gl3_store_frame->used = off + bytes;
	if ( gl3_stats_on && gl3_store_frame->used > gl3_stats.store_used_peak )
		gl3_stats.store_used_peak = gl3_store_frame->used;
	*offset = off;
	return qtrue;
}

// Write into the reserved range: a memcpy through the persistent mapping, or
// one glBufferSubData at the same offset when the store is orphaned per frame.
static void GL3_StoreWrite( uint32_t offset, const void *src, uint32_t bytes )
{
	if ( GL3_StoreIsMapped() ) {
		Com_Memcpy( gl3_store_frame->mapped + offset, src, bytes );
		return;
	}

	GL3_BindArrayBuffer( gl3_store_frame ? gl3_store_frame->buffer : 0 );
	qglBufferSubData( GL_ARRAY_BUFFER, (GLintptr)offset, (GLsizeiptr)bytes, src );
	if ( gl3_stats_on ) {
		gl3_stats.sends++;
		gl3_stats.send_bytes += bytes;
	}
}

void vk_initialize( void )
{
	if ( gl3_initialized )
		return;

	if ( !gl3_uniform_stage ) {
		gl3_uniform_stage = (byte *)ri.Malloc( GL3_UNIFORM_STAGE_SIZE );
		Com_Memset( gl3_uniform_stage, 0, GL3_UNIFORM_STAGE_SIZE );
	}

	// First init created the window in tr_init's seam; a vid_restart
	// (KEEP_WINDOW) re-enters here with the old window still alive, so re-apply
	// r_mode / r_fullscreen before sizing the targets.
	GL3_PlatformResync( &glConfig );

	gl3_width = glConfig.vidWidth;
	gl3_height = glConfig.vidHeight;

	vk.renderWidth = gl3_width;
	vk.renderHeight = gl3_height;
	vk.renderScaleX = 1.0f;
	vk.renderScaleY = 1.0f;
	vk.fboActive = qtrue;	// renders to gl3_main_fbo and composites at frame end
	vk.offscreenRender = qtrue;
	vk.active = qtrue;
	vk.renderPassIndex = RENDER_PASS_MAIN;
	vk.uniform_alignment = 256;
	vk.uniform_item_size = (uint32_t)PAD( sizeof( vkUniform_t ), 16 );
	vk.geometry_buffer_size = GL3_UNIFORM_STAGE_SIZE;
	vk.maxTextureClamp = 0;
	vk.extraPicmip = 0;
	vk.samplerAnisotropy = qfalse;
	vk.maxAnisotropy = 0;
	// tr_shader.c's CollapseMultitexture() refuses the GL_ADD collapse when this
	// is qfalse (renderervk/vk.c sets it from r_ext_texture_env_add). Additive
	// blending is core GLES 3.2 and this backend implements the same
	// TYPE_*_ADD2/ADD3 permutations the Vulkan backend bakes, so keep the same
	// value the Vulkan module would report: without it, every two-stage
	// additive detail/lightmap shader stays two draw calls where Vulkan does
	// one, and the pipeline defs the map prewarms differ between renderers.
	glConfig.textureEnvAddAvailable = ( r_ext_texture_env_add && r_ext_texture_env_add->integer != 0 ) ? qtrue : qfalse;
	// GLES can clear its own offscreen target, which is what this flag means to
	// the shared front end (renderervk/vk.c sets it qtrue whenever fboActive).
	// r_clear and the r_fastsky flat-sky path both gate on it.
	vk.clearAttachment = qtrue;
	// Stay on the classic (multipass) dynamic-light path and the <=2 texture
	// unit shader combinations; the 3-stage "mtEnv3" combinations need the
	// 8-descriptor paths this backend does not implement.
	vk.maxBoundDescriptorSets = 0;
	if ( r_smp->integer ) {
		// Documented decision: this backend is single-threaded. GLES contexts
		// are thread-affine and neither VAOs nor FBOs are shared between
		// contexts, so the engine's r_smp render-thread design (one GL context,
		// two threads) cannot be made correct without a second shared context
		// and a VAO/FBO migration scheme. The default configuration ships
		// r_smp 0, so forcing it here changes nothing for normal use and keeps
		// the renderer honest instead of racing the context.
		ri.Printf( PRINT_DEVELOPER, "GLES3: r_smp is not supported by this backend (single GL context); forcing r_smp 0\n" );
		ri.Cvar_Set( "r_smp", "0" );
	}

	gl3_context_lost = qfalse;
	gl3_gl_errors = 0;
	gl3_attr_anomaly_reported = qfalse;
	gl3_bad_upload_reported = qfalse;

	vk.cmd = &gl3_cmd;
	Com_Memset( &gl3_cmd, 0, sizeof( gl3_cmd ) );
	gl3_cmd.vertex_buffer_ptr = gl3_uniform_stage;
	gl3_cmd.vertex_buffer = (VkBuffer)(uintptr_t)1;	// non-null sentinel
	gl3_cmd.uniform_descriptor = (VkDescriptorSet)(uintptr_t)1;

	vk.pipelines_count = 0;
	vk.pipelines_world_base = 0;

	gls.captureWidth = gl3_width;
	gls.captureHeight = gl3_height;

	qglGenVertexArrays( 1, &gl3_vao );
	qglBindVertexArray( gl3_vao );
	qglGenVertexArrays( 1, &gl3_gamma_vao );	// attribute-less: gamma.vert uses gl_VertexID
	qglGenBuffers( 1, &gl3_flare_vbo );
	{
		int i;
		for ( i = 0; i < GL3_MAX_FLARES; i++ )
			qglGenQueries( 1, &gl3_flares[i].query );
	}
	qglGenBuffers( 1, &gl3_vbo );
	qglGenBuffers( 1, &gl3_ibo );
	qglGenBuffers( 1, &gl3_ubo );
	// A buffer object has no data store until glBufferData; glBufferSubData on a
	// zero-sized store is GL_INVALID_VALUE (offset+size > GL_BUFFER_SIZE), which
	// is what the device log showed every frame, and the uniforms never reached
	// the shaders because of it. Allocate the per-draw uniform block once.
	qglBindBuffer( GL_UNIFORM_BUFFER, gl3_ubo );
	qglBufferData( GL_UNIFORM_BUFFER, (GLsizeiptr)sizeof( vkUniform_t ), NULL, GL_DYNAMIC_DRAW );
	qglBindBuffer( GL_UNIFORM_BUFFER, 0 );

	// The vertex stream: one store for every attribute slice, sized for the
	// largest tessellation the front end can emit and never resized afterwards.
	// The size is read back so a draw validates against what the driver really
	// allocated, not against what we asked for.
	{
		GLint store = 0;

		qglBindBuffer( GL_ARRAY_BUFFER, gl3_vbo );
		qglBufferData( GL_ARRAY_BUFFER, (GLsizeiptr)GL3_STREAM_SIZE, NULL, GL_STREAM_DRAW );
		qglGetBufferParameteriv( GL_ARRAY_BUFFER, GL_BUFFER_SIZE, &store );
		gl3_vbo_size = store > 0 ? (uint32_t)store : (uint32_t)GL3_STREAM_SIZE;
		qglBindBuffer( GL_ARRAY_BUFFER, 0 );

		// One CPU-side staging image for the whole stream: a draw fills it and
		// issues a single glBufferSubData instead of one per attribute (3..8 on
		// the multitexture/blend permutations).
		if ( !gl3_vbo_cpu )
			gl3_vbo_cpu = (byte *)ri.Malloc( (int)gl3_vbo_size );

		// The index store is allocated once and never resized. It used to be
		// re-specified with glBufferData on every draw, i.e. a driver-side
		// allocation per draw call.
		qglBindBuffer( GL_ELEMENT_ARRAY_BUFFER, gl3_ibo );
		qglBufferData( GL_ELEMENT_ARRAY_BUFFER,
			(GLsizeiptr)( SHADER_MAX_INDEXES * (int)sizeof( glIndex_t ) ), NULL, GL_STREAM_DRAW );
		qglGetBufferParameteriv( GL_ELEMENT_ARRAY_BUFFER, GL_BUFFER_SIZE, &store );
		gl3_ibo_size = store > 0 ? (uint32_t)store
			: (uint32_t)( SHADER_MAX_INDEXES * (int)sizeof( glIndex_t ) );
		qglBindBuffer( GL_ELEMENT_ARRAY_BUFFER, 0 );

		ri.Printf( PRINT_DEVELOPER, "GLES3: vertex stream %u bytes (%d requested, %u KB), "
			"index stream %u bytes\n",
			gl3_vbo_size, (int)GL3_STREAM_SIZE, gl3_vbo_size / 1024, gl3_ibo_size );
	}

	if ( !gl3_zero_attr ) {
		gl3_zero_attr = (byte *)ri.Malloc( GL3_ATTR_MAX_SLICE_BYTES );
		Com_Memset( gl3_zero_attr, 0, GL3_ATTR_MAX_SLICE_BYTES );
	}

	// Geometry stores (see the block comment above gl3_store[]). r_tessMap is
	// the A/B switch EF2 used: 0 keeps the old per-draw upload shape, 1 uses
	// the rotating stores. The extension check is a plain strstr on the GLES
	// extension string because R_HaveExtension() is not compiled for this module.
	{
		GLint align = 0;

		r_tessMap = ri.Cvar_Get( "r_tessMap", "1", CVAR_ARCHIVE_ND );
		ri.Cvar_SetDescription( r_tessMap, "Upload tessellation through persistent-mapped rotating buffers "
			"(1) or with one glBufferSubData per draw (0). 1 avoids a per-draw driver allocation." );

		// Dedupe A/B and the optional frame instrumentation. Dedupe ships on;
		// the counters ship off (a counter row in a normal build is a probe).
		r_glDedupe = ri.Cvar_Get( "r_glDedupe", "1", CVAR_ARCHIVE_ND );
		ri.Cvar_SetDescription( r_glDedupe, "GLES3: key per-draw state and skip redundant state, texture, "
			"uniform and pipeline-constant binds (1), or issue every call (0). A/B switch." );
		// Not archived: a counter session must never become the shipped state.
		r_glStats = ri.Cvar_Get( "r_glStats", "0", 0 );
		ri.Cvar_SetDescription( r_glStats, "GLES3: print the [GL3:frame] and [GL3:dedupe] rows once per "
			"second (1) or never (0, default; zero-cost when off)." );
		gl3_dedupe = r_glDedupe->integer ? qtrue : qfalse;
		gl3_stats_on = qfalse;
		gl3_stat_last_ms = 0;
		Com_Memset( &gl3_stats, 0, sizeof( gl3_stats ) );
		gl3_prewarm_done = qfalse;
		gl3_late_programs = 0;
		GL3_InvalidateUniforms();
		GL3_InvalidateTextures();
		GL3_InvalidateState();

		qglGetIntegerv( GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT, &align );
		if ( align > 0 )
			gl3_uniform_align = (uint32_t)align;

		// Probe with the loader's ES 3 enumeration, NOT glConfig.extensions_string:
		// that string comes from glGetString(GL_EXTENSIONS), which an ES 3.x
		// context may return NULL for -- Adreno does, which made every extension
		// look absent and put the Adreno 740 on the fallback arm while Mali took
		// the persistent one. QGL_GLES3_HasExtension() uses
		// GL_NUM_EXTENSIONS/glGetStringi, the ES 3 way, on every driver.
		gl3_store_persistent = qfalse;
		gl3_store_arm_reason = NULL;
		if ( !r_tessMap->integer ) {
			gl3_store_arm_reason = "r_tessMap 0";
		} else if ( !qglBufferStorageEXT ) {
			gl3_store_arm_reason = "glBufferStorageEXT not resolved";
		} else if ( !QGL_GLES3_HasExtension( "GL_EXT_buffer_storage" ) ) {
			gl3_store_arm_reason = "GL_EXT_buffer_storage not advertised";
		} else {
			gl3_store_persistent = qtrue;
		}
		gl3_store_enabled = r_tessMap->integer ? qtrue : qfalse;
		gl3_store_fallbacks_total = 0;
		gl3_store_overflow_reported = qfalse;
		gl3_store_cur = -1;
		gl3_store_want = GL3_STORE_INIT_BYTES;
		if ( gl3_store_enabled ) {
			// Create the first store here so the init log can state the real
			// size and the path this device will take; the first frame rotates
			// back onto index 0 and reuses it.
			GL3_StoreCreate( &gl3_store[0], GL3_STORE_INIT_BYTES );
			if ( !gl3_store[0].buffer )
				gl3_store_enabled = qfalse;
		}

		if ( gl3_store_enabled ) {
			ri.Printf( PRINT_DEVELOPER, "GLES3: geometry stores: %d x %u KB, %s (uniform align %u)%s%s\n",
				GL3_STORE_COUNT, gl3_store[0].size / 1024,
				gl3_store[0].mapped ? "persistent-mapped (GL_EXT_buffer_storage)"
					: "per-frame orphan + append-only sub-data",
				gl3_uniform_align,
				( !gl3_store[0].mapped && gl3_store_arm_reason ) ? "; reason: " : "",
				( !gl3_store[0].mapped && gl3_store_arm_reason ) ? gl3_store_arm_reason : "" );
		} else {
			ri.Printf( PRINT_DEVELOPER, "GLES3: geometry stores disabled (%s); one "
				"glBufferSubData per draw\n", gl3_store_arm_reason ? gl3_store_arm_reason
					: "store creation failed" );
		}
	}
	qglBindVertexArray( 0 );

	GL3_CreateTargets();
	gl3_samples = GL3_ChooseSamples();
	GL3_CreateMSAA();
	GL3_CHECK( "create targets" );
	GL3_LogTarget( "main", gl3_main_fbo, gl3_main_color, gl3_main_depth, gl3_width, gl3_height );
	GL3_LogTarget( "screenMap", gl3_screenmap_fbo, gl3_screenmap_color, gl3_screenmap_depth, gl3_screenmap_w, gl3_screenmap_h );
	if ( gl3_msaa_fbo )
		GL3_LogTarget( "msaa", gl3_msaa_fbo, gl3_msaa_color, gl3_msaa_depth, gl3_width, gl3_height );
	GL3_CreateGammaProgram();
	GL3_CHECK( "gamma program" );

	// Default GL state the renderer assumes.
	qglDisable( GL_DEPTH_TEST );
	qglDepthMask( GL_FALSE );
	qglDisable( GL_BLEND );
	qglDisable( GL_CULL_FACE );
	qglDisable( GL_SCISSOR_TEST );
	qglDisable( GL_STENCIL_TEST );
	qglColorMask( GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE );
	qglFrontFace( GL_CW );

	GL3_DefaultMVP( gl3_mvp_default );
	Com_Memcpy( gl3_mvp, gl3_mvp_default, sizeof( gl3_mvp ) );

	GL3_CacheLoad();

	gl3_initialized = qtrue;
	gl3_backend_ok = qtrue;

	GL3_LogGLInfo();
	ri.Printf( PRINT_DEVELOPER, "GLES3: backend initialized (%dx%d, %s, programs=%d)\n",
		gl3_width, gl3_height, gl3_gamma_program ? "gamma pass on" : "no gamma pass",
		gl3_program_count );
}

void vk_init_descriptors( void )
{
}

void vk_release_resources( void )
{
	vk.pipelines_count = 0;
}

void vk_shutdown( refShutdownCode_t code )
{
	int i;

	(void)code;

	for ( i = 0; i < gl3_program_count; i++ ) {
		if ( gl3_programs[i].program )
			qglDeleteProgram( gl3_programs[i].program );
	}
	gl3_program_count = 0;
	gl3_program_bound = 0;
	gl3_vp_cache[0] = gl3_vp_cache[1] = gl3_vp_cache[2] = gl3_vp_cache[3] = -1;
	gl3_sc_cache[0] = gl3_sc_cache[1] = gl3_sc_cache[2] = gl3_sc_cache[3] = -1;
	gl3_dr_cache[0] = gl3_dr_cache[1] = -1.0f;
	gl3_draw_index_offset = 0;
	GL3_InvalidateState();
	GL3_InvalidateTextures();
	GL3_InvalidateUniforms();
	gl3_ubo_last_buffer = 0;

	GL3_DestroyTarget( &gl3_main_fbo, &gl3_main_color, &gl3_main_depth );
	GL3_DestroyTarget( &gl3_screenmap_fbo, &gl3_screenmap_color, &gl3_screenmap_depth );
	GL3_DestroyMSAA();
	GL3_DestroyBloom();

	if ( gl3_gamma_program ) { qglDeleteProgram( gl3_gamma_program ); gl3_gamma_program = 0; }
	if ( gl3_flare_prog ) { qglDeleteProgram( gl3_flare_prog ); gl3_flare_prog = 0; gl3_flare_mvp_loc = -1; }
	if ( gl3_vao ) { qglDeleteVertexArrays( 1, &gl3_vao ); gl3_vao = 0; }
	if ( gl3_gamma_vao ) { qglDeleteVertexArrays( 1, &gl3_gamma_vao ); gl3_gamma_vao = 0; }
	if ( gl3_vbo ) { qglDeleteBuffers( 1, &gl3_vbo ); gl3_vbo = 0; }
	if ( gl3_ibo ) { qglDeleteBuffers( 1, &gl3_ibo ); gl3_ibo = 0; }
	if ( gl3_ubo ) { qglDeleteBuffers( 1, &gl3_ubo ); gl3_ubo = 0; }
	if ( gl3_flare_vbo ) { qglDeleteBuffers( 1, &gl3_flare_vbo ); gl3_flare_vbo = 0; }
	{
		GLuint queries[GL3_MAX_FLARES];
		int q, n = 0;

		for ( q = 0; q < GL3_MAX_FLARES; q++ ) {
			if ( gl3_flares[q].query )
				queries[n++] = gl3_flares[q].query;
			gl3_flares[q].query = 0;
			gl3_flares[q].used = qfalse;
			gl3_flares[q].queryPending = qfalse;
			gl3_flares[q].visible = qfalse;
		}
		if ( n )
			qglDeleteQueries( n, queries );
	}
	gl3_texture_count = 0;

	if ( gl3_uniform_stage ) {
		ri.Free( gl3_uniform_stage );
		gl3_uniform_stage = NULL;
	}

	if ( gl3_zero_attr ) {
		ri.Free( gl3_zero_attr );
		gl3_zero_attr = NULL;
	}
	if ( gl3_vbo_cpu ) {
		ri.Free( gl3_vbo_cpu );
		gl3_vbo_cpu = NULL;
	}
	{
		int si;
		for ( si = 0; si < GL3_STORE_COUNT; si++ )
			GL3_StoreRelease( &gl3_store[si] );
		gl3_store_cur = -1;
		gl3_store_frame = NULL;
		gl3_store_enabled = qfalse;
		gl3_bound_vbo = gl3_bound_ibo = 0;
	}
	if ( gl3_world_vbo ) { qglDeleteBuffers( 1, &gl3_world_vbo ); gl3_world_vbo = 0; }
	gl3_world_vbo_size = 0;
	vk.vbo.vertex_buffer = (VkBuffer)0;
	if ( gl3_soft_ibo ) { qglDeleteBuffers( 1, &gl3_soft_ibo ); gl3_soft_ibo = 0; }
	gl3_soft_ibo_size = 0;
	if ( gl3_soft_cpu ) { ri.Free( gl3_soft_cpu ); gl3_soft_cpu = NULL; }
	gl3_soft_cpu_size = 0;
	gl3_soft_used = gl3_soft_uploaded = 0;
	gl3_soft_dirty = qfalse;
	gl3_vbo_size = 0;
	gl3_ibo_size = 0;
	gl3_attr_anomaly_reported = qfalse;

	vk.active = qfalse;
	vk.fboActive = qfalse;
	gl3_initialized = qfalse;
	gl3_backend_ok = qfalse;

	// REF_KEEP_WINDOW (a vid_restart) must keep the SDL window and the GL
	// context: the engine intentionally does not recreate them, and the next
	// vk_initialize() only re-syncs r_mode/r_fullscreen (GL3_PlatformResync).
	// Only a real unload tears the platform down.
	GL3_CacheSave();
	GL3_CacheReset();

	if ( code == REF_UNLOAD_DLL )
		GL3_PlatformShutdown( qtrue );
}

void vk_wait_idle( void )
{
	qglFinish();
}

void vk_queue_wait_idle( void )
{
	qglFinish();
}

void vk_reset_registration_stats( void )
{
	vk.reg_img_count = 0;
	vk.reg_img_bytes = 0;
	vk.reg_img_bytes_full = 0;
	vk.reg_img_reduced = 0;
	vk.reg_img_biggest = 0;
	vk.reg_img_biggest_name[0] = '\0';
}

int vk_registration_report( char *out, int outSize )
{
	if ( !out || outSize <= 0 )
		return 0;
	out[0] = '\0';
	if ( vk.reg_img_count ) {
		Com_sprintf( out, outSize, "textures: %u uploaded, %u KB (GLES3)\n",
			vk.reg_img_count, vk.reg_img_bytes / 1024u );
		return (int)strlen( out );
	}
	return 0;
}

void vk_create_image( image_t *image, int width, int height, int mip_levels )
{
	GLuint tex = 0;

	// Re-created images (the cinematic resize path) must not leak the old name.
	if ( image->handle ) {
		GLuint old = (GLuint)(uintptr_t)image->handle;
		qglDeleteTextures( 1, &old );
		image->handle = 0;
		if ( gl3_texture_count > 0 )
			gl3_texture_count--;
	}

	qglGenTextures( 1, &tex );
	qglBindTexture( GL_TEXTURE_2D, tex );

	switch ( image->wrapClampMode ) {
	case VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER:
	case VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE:
		qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE );
		qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE );
		break;
	case VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT:
		qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_MIRRORED_REPEAT );
		qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_MIRRORED_REPEAT );
		break;
	default:
		qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT );
		qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT );
		break;
	}

	// vk.samplers holds the GL filter enums the texture menu selected
	// (GL_TextureMode fills vk.samplers.filter_min/max in renderervk/tr_image.c).
	// At this point the texture has no levels at all, so the min filter must be
	// a non-mipmap one until vk_upload_image_data() has supplied a chain: a
	// mipmap min filter on a level-0-only texture is incomplete and samples
	// black. The upload sets the final filter from the level count it really
	// wrote (renderervk/vk.c picks its sampler from mipmap == mip_levels > 1).
	{
		int mag = vk.samplers.filter_max ? vk.samplers.filter_max : GL_LINEAR;

		qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR );
		qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, mag );
	}

	// The upload path provides the complete mip chain at once, so the storage is
	// allocated there; only the size is recorded here.
	image->uploadWidth = width;
	image->uploadHeight = height;
	image->handle = (VkImage)(uintptr_t)tex;
	image->descriptor = GL3_DescriptorFromTexture( tex );
	(void)mip_levels;

	// Truthful value for the engine's registration summary (tr_init.c prints the
	// backend's vk_registration_report after a world load). The Vulkan counters
	// also track its low-end clamp savings; this backend has no clamp.
	vk.reg_img_count++;
	vk.reg_img_bytes += (uint32_t)width * (uint32_t)height * 4u;

	qglBindTexture( GL_TEXTURE_2D, 0 );
	// This path binds on the active unit without going through the unit cache.
	GL3_InvalidateTextures();
	gl3_texture_count++;
}

void vk_upload_image_data( image_t *image, int x, int y, int width, int height,
	int mipmaps, byte *pixels, int size, qboolean update )
{
	GLuint tex = (GLuint)(uintptr_t)image->handle;
	int level = 0;
	int w = width, h = height;
	byte *src = pixels;

	if ( !tex || !pixels )
		return;

	qglBindTexture( GL_TEXTURE_2D, tex );
	// A sub-upload (cinematic frame, lightmap tile) can land between draws and
	// changes whatever unit was active.
	GL3_InvalidateTextures();

	if ( update ) {
		// Lightmap sub-uploads and cinematic frames write into an existing
		// level.
		// A subimage rectangle outside the allocated texture is GL_INVALID_VALUE,
		// and glGetError only reports it at the next grouped check. Validate and
		// name the mismatch once, then skip the upload.
		if ( x < 0 || y < 0 || width <= 0 || height <= 0 ||
		     x + width > image->uploadWidth || y + height > image->uploadHeight ) {
			if ( !gl3_bad_upload_reported ) {
				gl3_bad_upload_reported = qtrue;
				ri.Printf( PRINT_WARNING,
					"GLES3: image '%s' subimage %ix%i at %i,%i outside texture %ix%i -- upload skipped\n",
					image->imgName, width, height, x, y, image->uploadWidth, image->uploadHeight );
			}
			qglBindTexture( GL_TEXTURE_2D, 0 );
			return;
		}
		qglPixelStorei( GL_UNPACK_ALIGNMENT, 1 );
		qglTexSubImage2D( GL_TEXTURE_2D, 0, x, y, width, height,
			GL_RGBA, GL_UNSIGNED_BYTE, pixels );
		qglBindTexture( GL_TEXTURE_2D, 0 );
		return;
	}

	qglPixelStorei( GL_UNPACK_ALIGNMENT, 1 );
	{
		int last_w = 0, last_h = 0;

		while ( level < mipmaps && ( w > 0 || h > 0 ) ) {
			int mw = w > 0 ? w : 1;
			int mh = h > 0 ? h : 1;
			int mip_size = mw * mh * 4;

			if ( ( src - pixels ) + mip_size > size )
				break;

			qglTexImage2D( GL_TEXTURE_2D, level, GL_RGBA8, mw, mh, 0,
				GL_RGBA, GL_UNSIGNED_BYTE, src );

			last_w = mw;
			last_h = mh;
			src += mip_size;
			w /= 2;
			h /= 2;
			level++;
		}

		// GLES mipmap completeness (3.8.13): a texture sampled with a mipmap
		// min filter must have every level from 0 through floor(log2(max(w,h)))
		// defined, otherwise sampling returns (0,0,0,1) -- a BLACK texture.
		// The shared uploader (tr_image.c generate_image_upload_data) stops the
		// chain as soon as either dimension reaches 1, so any non-square
		// texture (256x32, 512x128, LCARS/HUD panels, ...) arrives with a short
		// chain. Vulkan has no completeness rule -- image mipLevels simply
		// bounds the LOD -- so only this backend showed those textures as black.
		// Fill the tail from level 0. (Levels 1..last already uploaded are
		// regenerated by the driver from the same base data; visually
		// equivalent, and it is a load-time cost only.)
		if ( mipmaps > 1 && ( last_w > 1 || last_h > 1 ) )
			qglGenerateMipmap( GL_TEXTURE_2D );
	}

	// Pick the filter from what was actually uploaded, not from the IMGFLAG:
	// only a level count > 1 means the mipmap filters are legal. Vulkan's
	// vk_update_descriptor_set does the same with mip_levels > 1.
	if ( mipmaps > 1 ) {
		qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
			vk.samplers.filter_min ? vk.samplers.filter_min : GL_LINEAR_MIPMAP_LINEAR );
		qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER,
			vk.samplers.filter_max ? vk.samplers.filter_max : GL_LINEAR );
	} else {
		qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR );
		qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR );
	}

	qglBindTexture( GL_TEXTURE_2D, 0 );
}

void vk_update_descriptor_set( image_t *image, qboolean mipmap )
{
	GLuint tex = (GLuint)(uintptr_t)image->handle;

	image->descriptor = GL3_DescriptorFromTexture( (GLuint)(uintptr_t)image->handle );

	if ( !tex )
		return;

	// In Vulkan this rebuilds the image's sampler; in GL the filter lives on
	// the texture object, so a live r_textureMode change has to re-apply it to
	// the images that already exist (renderervk/tr_image.c GL_TextureMode's
	// USE_VULKAN branch calls this for every IMGFLAG_MIPMAP image). Non-mipmapped
	// images keep the GL_LINEAR the menu's NoMip shaders want (the font/LCARS
	// atlases among them), exactly as vk_update_descriptor_set does with
	// mipmap == qfalse. A "mipmap" image that was uploaded with only one level
	// (a 1-pixel or 2x1 source) must also stay on a complete filter.
	if ( mipmap && image->uploadWidth > 1 && image->uploadHeight > 1 ) {
		GLint prev = 0;

		qglGetIntegerv( GL_TEXTURE_BINDING_2D, &prev );
		qglBindTexture( GL_TEXTURE_2D, tex );
		qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
			vk.samplers.filter_min ? vk.samplers.filter_min : GL_LINEAR_MIPMAP_LINEAR );
		qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER,
			vk.samplers.filter_max ? vk.samplers.filter_max : GL_LINEAR );
		qglBindTexture( GL_TEXTURE_2D, (GLuint)prev );
	}
}

void vk_destroy_image_resources( VkImage *image, VkImageView *imageView )
{
	GLuint tex;

	if ( image && *image ) {
		tex = (GLuint)(uintptr_t)*image;
		qglDeleteTextures( 1, &tex );
		*image = 0;
		if ( gl3_texture_count > 0 )
			gl3_texture_count--;
		// Deleting a bound texture resets its unit's binding to 0, and GL can
		// recycle the name: the unit cache must not keep claiming it is bound.
		GL3_InvalidateTextures();
	}
	if ( imageView )
		*imageView = 0;
}

void vk_update_attachment_descriptors( void )
{
}

void vk_destroy_samplers( void )
{
}

uint32_t vk_find_pipeline_ext( uint32_t base, const Vk_Pipeline_Def *def, qboolean use )
{
	uint32_t index;

	(void)use;	// GL programs are created on first bind

	for ( index = base; index < vk.pipelines_count; index++ ) {
		if ( memcmp( &vk.pipelines[index].def, def, sizeof( *def ) ) == 0 )
			return index;
	}

	if ( vk.pipelines_count >= MAX_VK_PIPELINES ) {
		ri.Error( ERR_DROP, "GLES3: MAX_VK_PIPELINES reached" );
		return 0;
	}

	index = vk.pipelines_count++;
	Com_Memcpy( &vk.pipelines[index].def, def, sizeof( *def ) );
	return index;
}

void vk_get_pipeline_def( uint32_t pipeline, Vk_Pipeline_Def *def )
{
	if ( pipeline >= vk.pipelines_count )
		Com_Memset( def, 0, sizeof( *def ) );
	else
		Com_Memcpy( def, &vk.pipelines[pipeline].def, sizeof( *def ) );
}

// Programs that are not pipeline defs: the bloom chain (created by
// GL3_EnsureBloom on first use) and the flare visibility program (created by
// GL3_TestFlare on the first flare). Both used to link inside a fight; build
// them behind the loading screen with the pipeline sweep. Anything that still
// builds after the sweep is counted (gl3_late_programs, declared with the
// counters) and named once, so a device run proves the prewarm is complete.
static void GL3_EnsureFlareProgram( void )
{
	GLint loc;
	GLuint prev;

	if ( gl3_flare_prog )
		return;

	gl3_flare_prog = GL3_LinkProgram( "color.vert", "color.frag", NULL );
	if ( !gl3_flare_prog )
		return;

	gl3_flare_mvp_loc = qglGetUniformLocation( gl3_flare_prog, "mvp" );
	loc = qglGetUniformLocation( gl3_flare_prog, "color_mode" );

	// glUniform* needs the program current. The old code set this default with
	// whatever program the last draw left bound, which is GL_INVALID_OPERATION
	// and left color_mode at 0 anyway only by luck.
	prev = gl3_program_bound;
	GL3_UseProgram( gl3_flare_prog );
	if ( loc >= 0 )
		qglUniform1i( loc, 0 );
	GL3_UseProgram( prev );
}

void vk_prewarm_pipelines( void )
{
	uint32_t i;
	int before = gl3_program_count;
	int t0 = ri.Milliseconds();

	// The Vulkan backend creates every pipeline def here, behind the loading
	// screen. This backend's equivalent is compiling every program permutation
	// the registered shaders reference, so a map load never compiles on the
	// critical path, then persisting them for the next run.
	// The two non-pipeline programs, so neither links mid-game.
	if ( r_bloom->integer )
		GL3_EnsureBloom();
	GL3_EnsureFlareProgram();

	for ( i = 0; i < vk.pipelines_count; i++ )
		GL3_GetProgram( &vk.pipelines[i].def );

	gl3_prewarm_done = qtrue;
	before = gl3_program_count - before;
	if ( before ) {
		ri.Printf( PRINT_DEVELOPER, "GLES3: prewarmed %d programs (%d total) in %i msec%s\n",
			before, gl3_program_count, ri.Milliseconds() - t0,
			gl3_late_programs ? " (late programs seen)" : "" );
	}
	GL3_CacheSave();
}

void vk_save_pipeline_cache( void )
{
}

void vk_create_post_process_pipeline( int program_index, uint32_t width, uint32_t height )
{
	(void)program_index; (void)width; (void)height;
}

void vk_update_post_process_pipelines( void )
{
}

void vk_create_pipelines( void )
{
	Vk_Pipeline_Def def;
	unsigned int fog_state_bits[2] = {
		GLS_SRCBLEND_SRC_ALPHA | GLS_DSTBLEND_ONE_MINUS_SRC_ALPHA | GLS_DEPTHFUNC_EQUAL,
		GLS_SRCBLEND_SRC_ALPHA | GLS_DSTBLEND_ONE_MINUS_SRC_ALPHA
	};
	unsigned int dlight_state_bits[2] = {
		GLS_SRCBLEND_DST_COLOR | GLS_DSTBLEND_ONE | GLS_DEPTHFUNC_EQUAL,
		GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE | GLS_DEPTHFUNC_EQUAL
	};
	qboolean polygon_offset[2] = { qfalse, qtrue };
	int i, j, k;

	// r_vbo is shared with Vulkan, whose sessions archive their default 1 into
	// the same config. Capture the value's modification count once per process
	// (r_vboSeen is an engine cvar, so it survives the module reload a
	// vid_restart does) after R_Register has read the config. A later console
	// `/r_vbo 1` bumps the count and is honoured; the inherited value is not.
	// This function runs in R_Init after R_Register, so the config is in.
	if ( r_vbo ) {
		int seen = ri.Cvar_VariableIntegerValue( "r_vboSeen" );

		if ( seen > 0 ) {
			gl3_r_vbo_seen = seen;
		} else {
			gl3_r_vbo_seen = r_vbo->modificationCount > 0 ? r_vbo->modificationCount : 1;
			ri.Cvar_SetValue( "r_vboSeen", (float)gl3_r_vbo_seen );
		}
	}

	Com_Memset( &def, 0, sizeof( def ) );
	def.shader_type = TYPE_SIGNLE_TEXTURE;
	def.mirror = qfalse;

	for ( i = 0; i < 2; i++ ) {
		for ( j = 0; j < 3; j++ ) {
			def.face_culling = (cullType_t)j;
			for ( k = 0; k < 2; k++ ) {
				def.polygon_offset = polygon_offset[k];

				def.shader_type = TYPE_FOG_ONLY;
				def.state_bits = fog_state_bits[i];
				vk.fog_pipelines[i][j][k] = vk_find_pipeline_ext( 0, &def, qfalse );

				def.shader_type = TYPE_SIGNLE_TEXTURE;
				def.state_bits = dlight_state_bits[i];
				vk.dlight_pipelines[i][j][k] = vk_find_pipeline_ext( 0, &def, qfalse );
			}
		}
	}

	// Per-pixel lighting (r_dlightMode 1|2): same defs the Vulkan backend
	// creates, so the lighting pass is reachable rather than dead code.
	def.state_bits = GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE | GLS_DEPTHFUNC_EQUAL;
	def.fog_stage = 0;
	def.abs_light = 0;
	for ( i = 0; i < 3; i++ ) {
		def.face_culling = (cullType_t)i;
		for ( j = 0; j < 2; j++ ) {
			def.polygon_offset = polygon_offset[j];
			for ( k = 0; k < 2; k++ ) {
				int l;
				def.fog_stage = k;
				for ( l = 0; l < 2; l++ ) {
					def.abs_light = l;
					def.shader_type = TYPE_SIGNLE_TEXTURE_LIGHTING;
					vk.dlight_pipelines_x[i][j][k][l] = vk_find_pipeline_ext( 0, &def, qfalse );
					def.shader_type = TYPE_SIGNLE_TEXTURE_LIGHTING_LINEAR;
					vk.dlight1_pipelines_x[i][j][k][l] = vk_find_pipeline_ext( 0, &def, qfalse );
				}
			}
		}
	}
	def.fog_stage = 0;
	def.abs_light = 0;

	// -------------------------------------------------------------------
	// Persistent pipelines the front end indexes directly.
	//
	// These are the `vk_alloc_persistent_pipelines()` entries of
	// renderervk/vk.c that the *shared* tr_*.c code reaches by field
	// (`vk.shadow_volume_pipelines[i][j]`, `vk.skybox_pipeline`,
	// `vk.surface_beam_pipeline`, ...). This backend only created the
	// fog/dlight/lighting table, so every one of these fields stayed 0 --
	// and vk_bind_pipeline(0) does not mean "nothing", it means *pipeline
	// index 0*, which is fog_pipelines[0][0][0] (TYPE_FOG_ONLY):
	//
	//  * RB_ShadowTessEnd (tr_shadows.c) drew the stencil volume with the fog
	//    program: stencil test disabled, colour writes ON, depth func EQUAL.
	//    Nothing incremented the stencil, so RB_ShadowFinish's fullscreen quad
	//    (also pipeline 0) darkened nothing. Result: no shadows at all, plus
	//    a stray fullscreen fog draw in the pass.
	//  * DrawSkySide (tr_sky.c) drew the sky with the fog program -> no sky.
	//  * RB_SurfaceBeam / RB_SurfaceAxis (tr_surface.c) likewise.
	//
	// Create them exactly as the Vulkan backend does; only the def matters to
	// this backend (the program is compiled lazily from it and the state is
	// applied per bind). `use` is ignored here, so no r_shadows gate is needed.
	// -------------------------------------------------------------------

	// skybox (DrawSkySide): textured, fixed identityLight colour, front-sided
	Com_Memset( &def, 0, sizeof( def ) );
	def.shader_type = TYPE_SIGNLE_TEXTURE_FIXED_COLOR;
	def.color.rgb = tr.identityLightByte;
	def.color.alpha = tr.identityLightByte;
	def.face_culling = CT_FRONT_SIDED;
	def.polygon_offset = qfalse;
	def.mirror = qfalse;
	vk.skybox_pipeline = vk_find_pipeline_ext( 0, &def, qfalse );

	// stencil shadow volumes: [0] front-sided (stencil INCR), [1] back-sided
	// (stencil DECR); [x][1] is the mirrored view. RB_ShadowTessEnd picks the
	// pair from backEnd.viewParms.portalView, and GL3_SetState turns the
	// shadow_phase into stencil func/op, colour mask off and the pass cull.
	Com_Memset( &def, 0, sizeof( def ) );
	def.shader_type = TYPE_SIGNLE_TEXTURE;
	def.shadow_phase = SHADOW_EDGES;
	def.state_bits = 0;		// depth test on, depth write off
	def.polygon_offset = qfalse;
	{
		cullType_t cull_types[2] = { CT_FRONT_SIDED, CT_BACK_SIDED };
		int mi, mj;

		for ( mi = 0; mi < 2; mi++ ) {
			def.face_culling = cull_types[mi];
			for ( mj = 0; mj < 2; mj++ ) {
				def.mirror = mj ? qtrue : qfalse;
				vk.shadow_volume_pipelines[mi][mj] = vk_find_pipeline_ext( 0, &def, qfalse );
			}
		}
	}

	// stencil finish: a 4-vertex TRIANGLE_STRIP at view depth -10 that tests
	// stencil != 0 and multiplies the framebuffer by 0.6 (DST_COLOR/ZERO).
	Com_Memset( &def, 0, sizeof( def ) );
	def.shader_type = TYPE_SIGNLE_TEXTURE;
	def.shadow_phase = SHADOW_FS_QUAD;
	def.state_bits = GLS_DEPTHMASK_TRUE | GLS_SRCBLEND_DST_COLOR | GLS_DSTBLEND_ZERO;
	def.face_culling = CT_FRONT_SIDED;
	def.polygon_offset = qfalse;
	def.mirror = qfalse;
	def.primitives = TRIANGLE_STRIP;
	vk.shadow_finish_pipeline = vk_find_pipeline_ext( 0, &def, qfalse );

	// RT_BEAM: a 14-vertex additive TRIANGLE_STRIP (tr_surface.c RB_SurfaceBeam)
	Com_Memset( &def, 0, sizeof( def ) );
	def.state_bits = GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE;
	def.face_culling = CT_FRONT_SIDED;
	def.primitives = TRIANGLE_STRIP;
	vk.surface_beam_pipeline = vk_find_pipeline_ext( 0, &def, qfalse );

	// missing-model axis: 3 coloured lines (tr_surface.c RB_SurfaceAxis)
	Com_Memset( &def, 0, sizeof( def ) );
	def.state_bits = GLS_DEFAULT;
	def.shader_type = TYPE_SIGNLE_TEXTURE;
	def.face_culling = CT_TWO_SIDED;
	def.primitives = LINE_LIST;
	def.line_width = 3;
	vk.surface_axis_pipeline = vk_find_pipeline_ext( 0, &def, qfalse );

	// Debug visualisations (r_showtris / r_shownormals / r_showImages). Same
	// defs as vk_alloc_persistent_pipelines; without them those cvars bind the
	// fog pipeline and draw garbage instead of the debug geometry.
	{
		unsigned int dbg_state = GLS_POLYMODE_LINE | GLS_DEPTHMASK_TRUE;

		Com_Memset( &def, 0, sizeof( def ) );
		def.state_bits = dbg_state;
		def.shader_type = TYPE_COLOR_WHITE;
		def.face_culling = CT_FRONT_SIDED;
		vk.tris_debug_pipeline = vk_find_pipeline_ext( 0, &def, qfalse );
		def.face_culling = CT_BACK_SIDED;
		vk.tris_mirror_debug_pipeline = vk_find_pipeline_ext( 0, &def, qfalse );
		def.shader_type = TYPE_COLOR_GREEN;
		def.face_culling = CT_FRONT_SIDED;
		vk.tris_debug_green_pipeline = vk_find_pipeline_ext( 0, &def, qfalse );
		def.face_culling = CT_BACK_SIDED;
		vk.tris_mirror_debug_green_pipeline = vk_find_pipeline_ext( 0, &def, qfalse );
		def.shader_type = TYPE_COLOR_RED;
		def.face_culling = CT_FRONT_SIDED;
		vk.tris_debug_red_pipeline = vk_find_pipeline_ext( 0, &def, qfalse );
		def.face_culling = CT_BACK_SIDED;
		vk.tris_mirror_debug_red_pipeline = vk_find_pipeline_ext( 0, &def, qfalse );

		Com_Memset( &def, 0, sizeof( def ) );
		def.state_bits = GLS_DEPTHMASK_TRUE;
		def.shader_type = TYPE_SIGNLE_TEXTURE;
		def.primitives = LINE_LIST;
		vk.normals_debug_pipeline = vk_find_pipeline_ext( 0, &def, qfalse );

		// RB_DebugPolygon(): solid fill and wire outline (vk.c's defs exactly)
		Com_Memset( &def, 0, sizeof( def ) );
		def.state_bits = GLS_DEPTHMASK_TRUE | GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE;
		def.shader_type = TYPE_SIGNLE_TEXTURE;
		vk.surface_debug_pipeline_solid = vk_find_pipeline_ext( 0, &def, qfalse );

		Com_Memset( &def, 0, sizeof( def ) );
		def.state_bits = GLS_POLYMODE_LINE | GLS_DEPTHMASK_TRUE | GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE;
		def.shader_type = TYPE_SIGNLE_TEXTURE;
		def.primitives = LINE_LIST;
		vk.surface_debug_pipeline_outline = vk_find_pipeline_ext( 0, &def, qfalse );

		// RB_ShowImages(): the textured grid and its opaque black backing quad
		Com_Memset( &def, 0, sizeof( def ) );
		def.state_bits = GLS_DEPTHTEST_DISABLE | GLS_SRCBLEND_SRC_ALPHA | GLS_DSTBLEND_ONE_MINUS_SRC_ALPHA;
		def.shader_type = TYPE_SIGNLE_TEXTURE;
		def.primitives = TRIANGLE_STRIP;
		vk.images_debug_pipeline = vk_find_pipeline_ext( 0, &def, qfalse );

		Com_Memset( &def, 0, sizeof( def ) );
		def.state_bits = GLS_DEPTHTEST_DISABLE;
		def.shader_type = TYPE_COLOR_BLACK;
		def.primitives = TRIANGLE_STRIP;
		vk.images_debug_pipeline2 = vk_find_pipeline_ext( 0, &def, qfalse );
	}

	// Same contract as renderervk/vk.c's vk_create_pipelines(): the persistent
	// defs above are the base of the table, and everything registered by a map
	// (shader stages) is appended after it. vk_release_resources/registration
	// lifecycle bookkeeping uses the split.
	vk.pipelines_world_base = vk.pipelines_count;
}

void vk_clear_color( const vec4_t color )
{
	if ( !gl3_frame_active )
		return;
	Vector4Copy( color, gl3_clear_color );
	qglDisable( GL_SCISSOR_TEST );
	qglClearColor( color[0], color[1], color[2], color[3] );
	qglClear( GL_COLOR_BUFFER_BIT );
	GL3_InvalidateState();	// scissor/depth-mask writes bypass the key
}

void vk_clear_depth( qboolean clear_stencil )
{
	if ( !gl3_frame_active )
		return;

	// Reversed depth: 0 is the far plane.
	qglClearDepthf( 0.0f );
	qglClearStencil( 0 );
	qglDisable( GL_SCISSOR_TEST );
	qglDepthMask( GL_TRUE );
	if ( clear_stencil && glConfig.stencilBits > 0 ) {
		qglStencilMask( 0xFF );
		qglClear( GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT );
	} else {
		qglClear( GL_DEPTH_BUFFER_BIT );
	}
	qglDepthMask( GL_FALSE );
	GL3_InvalidateState();	// depth-mask writes bypass the key
}

// Same command-list peek as the Vulkan backend: the front end flags the first
// drawSurfs command with needScreenMap and the last with switchRenderPass.
// ScreenMap pass ordering (the reason for the frame_count guard): the front end
// emits, per frame, [RC_DRAW_BUFFER, RC_DRAW_SURFS] per view. A mirror-shaped
// view has needScreenMap on its first drawSurfs command and switchRenderPass on
// the last. vk_begin_frame() peeks the first command, binds the screenmap
// target when that flag is set, and later RB_DrawSurfs calls
// vk_end_render_pass + vk_begin_main_render_pass on switchRenderPass. Every
// subsequent RC_DRAW_BUFFER in the same frame must NOT re-open or clear a
// target, which is what the frame_count increment/early-return (and the
// matching reset in vk_end_frame) enforces -- the same rule as the Vulkan
// backend. Without it, a portal's second view would wipe the first view's
// output with a fresh clear.
static qboolean GL3_FindScreenmapDrawsurfs( void )
{
	const void *curCmd = &backEndData->commands.cmds;

	for ( ;; ) {
		curCmd = PADP( curCmd, sizeof( void * ) );
		switch ( *(const int *)curCmd ) {
		case RC_DRAW_BUFFER:
			curCmd = (const void *)( (const drawBufferCommand_t *)curCmd + 1 );
			break;
		case RC_DRAW_SURFS:
			return ( (const drawSurfsCommand_t *)curCmd )->refdef.needScreenMap;
		default:
			return qfalse;
		}
	}
}

// Size of the render pass the backend is currently recording. The main pass is
// window-sized; the screenMap/mirror pass is 1/16 per axis, exactly like
// renderervk/vk.c (vk.screenMapWidth = vidWidth / 16). vk.renderScaleX/Y are
// what GL3_ViewportRect/GL3_ScissorRect scale the view's rectangle by, the same
// contract vk.c's get_viewport_rect() uses.
static void GL3_SetRenderPassScale( int pass )
{
	if ( pass == RENDER_PASS_SCREENMAP ) {
		vk.renderWidth = gl3_screenmap_w;
		vk.renderHeight = gl3_screenmap_h;
		vk.renderScaleX = (float)gl3_screenmap_w / (float)gl3_width;
		vk.renderScaleY = (float)gl3_screenmap_h / (float)gl3_height;
	} else {
		vk.renderWidth = gl3_width;
		vk.renderHeight = gl3_height;
		vk.renderScaleX = vk.renderScaleY = 1.0f;
	}
}

static void GL3_BeginTarget( GLuint fbo, qboolean clear )
{
	int w = gl3_width, h = gl3_height;

	if ( fbo == gl3_main_fbo && gl3_samples > 1 && gl3_msaa_fbo )
		fbo = gl3_msaa_fbo;
	else if ( fbo == gl3_screenmap_fbo ) {
		w = gl3_screenmap_w;
		h = gl3_screenmap_h;
	}

	qglBindFramebuffer( GL_FRAMEBUFFER, fbo );
	qglViewport( 0, 0, w, h );
	qglScissor( 0, 0, w, h );
	qglEnable( GL_SCISSOR_TEST );
	gl3_vp_cache[0] = 0; gl3_vp_cache[1] = 0; gl3_vp_cache[2] = w; gl3_vp_cache[3] = h;
	gl3_sc_cache[0] = 0; gl3_sc_cache[1] = 0; gl3_sc_cache[2] = w; gl3_sc_cache[3] = h;

	if ( clear ) {
		qglClearColor( gl3_clear_color[0], gl3_clear_color[1], gl3_clear_color[2], gl3_clear_color[3] );
		qglClearDepthf( 0.0f );	// reversed depth
		qglClearStencil( 0 );
		qglDepthMask( GL_TRUE );
		qglStencilMask( 0xFF );
		qglClear( GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT );
		qglDepthMask( GL_FALSE );
	}

	// A new target writes depth mask/stencil mask and redefines what the next
	// pipeline's state must be applied against.
	GL3_InvalidateState();
}

void vk_begin_main_render_pass( void )
{
	vk.renderPassIndex = RENDER_PASS_MAIN;
	GL3_SetRenderPassScale( RENDER_PASS_MAIN );
	GL3_BeginTarget( gl3_main_fbo, qtrue );
	gl3_in_2d = qfalse;
	GL3_UseProgram( 0 );
	vk.cmd->last_pipeline = 0;
}

void vk_end_render_pass( void )
{
}

// ---------------------------------------------------------------------------
// The 2D phase
//
// The front end switches to 2D with RB_SetGL2D() the moment the first
// RB_StretchPic of the frame arrives (tr_backend.c), i.e. after the whole 3D
// scene for that view. In Vulkan that transition is just state inside one
// render pass; here it also has to guarantee three things that the shared front
// end cannot express:
//
//  1. the draws land in the *single-sample* colour attachment the gamma
//     composite reads (gl3_main_color). If MSAA is on, the scene is resolved
//     first, exactly like Vulkan's single-sample post-bloom pass; if a
//     screenMap pass was open (it would be at 1/16 size) the main target is
//     bound instead, so 2D can never be drawn into the mirror target and then
//     dropped by the composite;
//  2. the viewport/scissor/depth range are the full window with 2D depth
//     semantics, regardless of what the last 3D view left behind;
//  3. no depth/stencil/colour-mask/cull/polygon-offset state from a 3D pass can
//     reject the 2D draws. The per-pipeline state in GL3_SetState covers the
//     pipeline's own bits, but the 2D pass is the one place where the backend
//     must not depend on the last pipeline having been a 2D one.
//
// This is unconditional: it is entered on the first draw whose pipeline is
// drawn with backEnd.projection2D set, which is precisely the contract the
// front end uses for 2D (RB_SetGL2D) and for the 2D ortho in GL3_DefaultMVP.
// ---------------------------------------------------------------------------
static void GL3_Begin2DPhase( void )
{
	if ( gl3_in_2d )
		return;
	gl3_in_2d = qtrue;

	// Resolve before the 2D draws: GL3_ResolveMSAA() blits the multisampled
	// scene into gl3_main_color (colour *and* depth) and leaves gl3_main_fbo
	// bound. With no MSAA it just binds the main target. Either way the 2D
	// draws that follow end up in the attachment the composite reads.
	GL3_ResolveMSAA();

	vk.renderPassIndex = RENDER_PASS_MAIN;
	GL3_SetRenderPassScale( RENDER_PASS_MAIN );

	qglViewport( 0, 0, gl3_width, gl3_height );
	qglScissor( 0, 0, gl3_width, gl3_height );
	qglEnable( GL_SCISSOR_TEST );
	gl3_vp_cache[0] = 0; gl3_vp_cache[1] = 0;
	gl3_vp_cache[2] = gl3_width; gl3_vp_cache[3] = gl3_height;
	gl3_sc_cache[0] = 0; gl3_sc_cache[1] = 0;
	gl3_sc_cache[2] = gl3_width; gl3_sc_cache[3] = gl3_height;

	qglDisable( GL_DEPTH_TEST );
	qglDepthMask( GL_FALSE );
	qglDepthRangef( 0.0f, 1.0f );
	gl3_dr_cache[0] = 0.0f;
	gl3_dr_cache[1] = 1.0f;
	qglDisable( GL_STENCIL_TEST );
	qglDisable( GL_CULL_FACE );
	qglDisable( GL_POLYGON_OFFSET_FILL );
	qglDisable( GL_BLEND );
	qglColorMask( GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE );
	qglFrontFace( GL_CW );

	// The transition wrote every piece of fixed-function state and the target
	// directly; nothing the 3D pass cached may be reused by the 2D pipeline.
	GL3_InvalidateState();
	GL3_InvalidateTextures();
	GL3_InvalidateUniforms();
}

void vk_begin_frame( void )
{
	// One frame may issue several draw-buffer commands (portals, mirrors,
	// stereo); only the first one opens the frame, exactly like the Vulkan
	// backend's vk.frame_count guard.
	if ( vk.frame_count++ )
		return;

	gl3_frame_active = qtrue;
	gl3_frame_serial++;

	// Sample the dedupe/stats cvars once per frame. A 0<->1 toggle also resets
	// the value caches: entries written while dedupe was on cannot be trusted
	// to describe the driver after a window of raw calls.
	{
		qboolean on = ( r_glDedupe && r_glDedupe->integer ) ? qtrue : qfalse;

		if ( on != gl3_dedupe ) {
			gl3_dedupe = on;
			GL3_InvalidateState();
			GL3_InvalidateUniforms();
		}
		gl3_stats_on = ( r_glStats && r_glStats->integer ) ? qtrue : qfalse;
	}
	vk.renderPassIndex = RENDER_PASS_MAIN;

	gl3_cmd.vertex_buffer_offset = 0;
	gl3_cmd.uniform_read_offset = 0;
	gl3_cmd.num_indexes = 0;
	gl3_cmd.depth_range = DEPTH_RANGE_COUNT;
	gl3_cmd.last_pipeline = 0;
	Com_Memset( &gl3_cmd.descriptor_set, 0, sizeof( gl3_cmd.descriptor_set ) );
	Com_Memset( &gl3_cmd.scissor_rect, 0, sizeof( gl3_cmd.scissor_rect ) );

	gl3_clear_color[0] = 0.0f;
	gl3_clear_color[1] = 0.0f;
	gl3_clear_color[2] = 0.0f;
	gl3_clear_color[3] = 1.0f;

	Com_Memcpy( gl3_mvp, gl3_mvp_default, sizeof( gl3_mvp ) );

	// The static-VBO host-visible index run is rebuilt each frame.
	gl3_soft_used = 0;
	gl3_soft_uploaded = 0;
	gl3_soft_dirty = qfalse;

	gl3_screenmap_pending = GL3_FindScreenmapDrawsurfs();
	gl3_bloom_done = qfalse;
	gl3_resolved = qfalse;
	gl3_in_2d = qfalse;
	gl3_mvp_projection2d = qfalse;

	// renderervk/vk.c's vk_begin_frame() resets this every frame. It gates the
	// isScreenMap texture bind in R_BindAnimatedImage (tr_shade.c): leaving it
	// set from a previous frame's screenmap view makes a TCGEN_ENVIRONMENT_MAPPED_FP
	// surface sample last frame's screen target instead of this frame's.
	backEnd.screenMapDone = qfalse;

	qglBindVertexArray( gl3_vao );
	gl3_bound_vbo = gl3_bound_ibo = 0;
	GL3_StoreBeginFrame();
	if ( !gl3_store_frame ) {
		// r_tessMap 0 / no extension: the per-draw buffers are the only path.
		GL3_BindArrayBuffer( gl3_vbo );
		GL3_BindElementBuffer( gl3_ibo );
	}
	// The uniform staging area is a write-only ring for this frame: every
	// VK_PushUniform() state offset is rewritten before it is read, and the
	// cursor starts at 0. Zeroing the whole 4 MB store here was a per-frame
	// memset of memory nothing reads.

	if ( gl3_screenmap_pending ) {
		// Mirror/portal pass renders first into its own target (1/16 per axis,
		// like Vulkan); the front end switches to the main target when it
		// reaches the flagged drawSurfs.
		vk.renderPassIndex = RENDER_PASS_SCREENMAP;
		GL3_SetRenderPassScale( RENDER_PASS_SCREENMAP );
		GL3_BeginTarget( gl3_screenmap_fbo, qtrue );
	} else {
		vk_begin_main_render_pass();
	}
}

// ---------------------------------------------------------------------------
// [GL3:frame] / [GL3:dedupe]: the once-per-second instrumentation row.
//
// Off by default (r_glStats 0). When off, the only cost is the per-frame cvar
// sample in vk_begin_frame() and one predictable test per counter. The row is
// the A/B proof for the caches below: draws/sends/bytes say what the frame
// handed the driver, and issued/skipped say how much the caches elided.
// ---------------------------------------------------------------------------
static void GL3_PrintFrameStats( void )
{
	int now;
	uint32_t store_used, store_size;

	if ( !gl3_stats_on )
		return;

	now = ri.Milliseconds();
	if ( gl3_stat_last_ms && now - gl3_stat_last_ms < 1000 )
		return;

	store_used = gl3_store_cur >= 0 ? gl3_store[gl3_store_cur].used : 0;
	store_size = gl3_store_cur >= 0 ? gl3_store[gl3_store_cur].size : 0;

	ri.Printf( PRINT_ALL,
		"[GL3:frame] t=%dms frames=%d draws=%u indexed=%u verts=%u indexes=%u attr=%u "
		"sends=%u bytes=%llu store=%u/%u peak=%u fallbacks=%u\n",
		gl3_stat_last_ms ? now - gl3_stat_last_ms : now, gl3_stat_frames,
		gl3_stats.draws, gl3_stats.indexed, gl3_stats.verts, gl3_stats.indexes,
		gl3_stats.attr_ptrs, gl3_stats.sends,
		(unsigned long long)gl3_stats.send_bytes,
		store_used, store_size, gl3_stats.store_used_peak, gl3_stats.store_fallbacks );
	ri.Printf( PRINT_ALL,
		"[GL3:dedupe] state=%u/%u tex=%u/%u unif=%u/%u prog=%u/%u ubo=%u late=%d\n",
		gl3_stats.state_issued, gl3_stats.state_skipped,
		gl3_stats.tex_issued, gl3_stats.tex_skipped,
		gl3_stats.unif_issued, gl3_stats.unif_skipped,
		gl3_stats.prog_issued, gl3_stats.prog_skipped,
		gl3_stats.ubo_skipped, gl3_late_programs );

	gl3_stat_last_ms = now;
	gl3_stat_frames = 0;
	Com_Memset( &gl3_stats, 0, sizeof( gl3_stats ) );
}

void vk_end_frame( void )
{
	if ( vk.frame_count == 0 )
		return;
	vk.frame_count = 0;

	// Fence the store this frame appended into, so the frame that rotates back
	// to it can tell whether the GPU is done reading it.
	GL3_StoreEndFrame();

	GL3_ResolveMSAA();

	// Mirrors renderervk/vk.c's vk_end_frame(): if no 2D draw asked for the
	// bloom during the frame, run it here, after every draw and before the
	// gamma composite. If a 2D draw already ran it, gl3_bloom_done is set and
	// this is a no-op.
	if ( r_bloom->integer && !gl3_bloom_done && backEnd.doneSurfaces ) {
		GL3_RunBloom();
		gl3_bloom_done = qtrue;
		qglBindFramebuffer( GL_FRAMEBUFFER, gl3_main_fbo );
	}

	gl3_frame_active = qfalse;

	if ( gl3_stats_on )
		gl3_stat_frames++;
	GL3_PrintFrameStats();
}

void vk_present_frame( void )
{
	int dw = gl3_width, dh = gl3_height;

	// Gamma composite: the scene lives in gl3_main_color; draw it to the
	// window with the converted gamma shader (no-op maths when r_gamma is 1,
	// which it is by default).
	//
	// The default framebuffer MUST be bound here. vk_end_frame() leaves
	// gl3_main_fbo bound, so a composite that inherited that binding would
	// sample gl3_main_color while writing into the framebuffer it is attached
	// to (a feedback loop) and the window would never be drawn at all: a black
	// screen with a perfectly rendered scene behind it. The fallback blit below
	// always bound 0; the shader path has to do the same.
	GL3_PlatformDrawableSize( &dw, &dh );
	if ( dw <= 0 || dh <= 0 ) {
		dw = gl3_width;
		dh = gl3_height;
	}

	qglBindFramebuffer( GL_FRAMEBUFFER, 0 );
	qglViewport( 0, 0, dw, dh );
	gl3_vp_cache[0] = 0; gl3_vp_cache[1] = 0; gl3_vp_cache[2] = dw; gl3_vp_cache[3] = dh;

	// The composite owns its pipeline state. It must not inherit the last
	// drawSurf's state: a stencil phase leaves GL_STENCIL_TEST enabled and a
	// depth-fill/edge pass leaves the colour mask off, either of which discards
	// every composite fragment and produces a black frame on its own.
	qglDisable( GL_SCISSOR_TEST );
	qglDisable( GL_DEPTH_TEST );
	qglDisable( GL_STENCIL_TEST );
	qglDisable( GL_BLEND );
	qglDisable( GL_CULL_FACE );
	qglColorMask( GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE );
	qglDepthMask( GL_FALSE );

	if ( gl3_gamma_program ) {
		GL3_UseProgram( gl3_gamma_program );
		// Gamma constants are per-frame: r_gamma / r_greyscale / overbright can
		// change without restarting the renderer.
		if ( gl3_gamma_loc[0] >= 0 ) qglUniform1i( gl3_gamma_loc[0], 0 );
		if ( gl3_gamma_loc[1] >= 0 ) qglUniform1f( gl3_gamma_loc[1], 1.0f / r_gamma->value );
		if ( gl3_gamma_loc[2] >= 0 ) qglUniform1f( gl3_gamma_loc[2], (float)( 1 << tr.overbrightBits ) );
		if ( gl3_gamma_loc[3] >= 0 ) qglUniform1f( gl3_gamma_loc[3], r_greyscale->value );
		if ( gl3_gamma_loc[4] >= 0 ) qglUniform1i( gl3_gamma_loc[4], r_dither->integer );
		if ( gl3_gamma_loc[5] >= 0 ) qglUniform1i( gl3_gamma_loc[5], 255 );
		if ( gl3_gamma_loc[6] >= 0 ) qglUniform1i( gl3_gamma_loc[6], 255 );
		if ( gl3_gamma_loc[7] >= 0 ) qglUniform1i( gl3_gamma_loc[7], 255 );
		qglActiveTexture( GL_TEXTURE0 );
		qglBindTexture( GL_TEXTURE_2D, gl3_main_color );
		qglBindVertexArray( gl3_gamma_vao );
		qglDrawArrays( GL_TRIANGLE_STRIP, 0, 4 );
		qglBindVertexArray( gl3_vao );
		GL3_UseProgram( 0 );
	} else {
		// No gamma program: blit the colour target directly. This is a
		// documented fallback, so say it out loud instead of silently losing
		// the gamma/overbright/dither maths.
		qglBindFramebuffer( GL_READ_FRAMEBUFFER, gl3_main_fbo );
		qglBindFramebuffer( GL_DRAW_FRAMEBUFFER, 0 );
		// Destination is the drawable, which is not necessarily the render
		// target size (the SDL window can differ from gl3_width).
		qglBlitFramebuffer( 0, 0, gl3_width, gl3_height, 0, 0, dw, dh,
			GL_COLOR_BUFFER_BIT, GL_NEAREST );
		qglBindFramebuffer( GL_FRAMEBUFFER, 0 );
		// GL3_CreateGammaProgram() already reported the compile/link failure, and
		// the init log says "no gamma pass"; there is nothing further to say.
	}

	// Grouped error report for the composite (it runs through the default
	// framebuffer rather than the scene target, so a driver that rejects the
	// present path is reported here with the pass name).
	GL3_CHECK( "present / gamma composite" );

	// The composite wrote target and state directly; the next frame must
	// re-apply everything it relies on.
	GL3_InvalidateState();
	GL3_InvalidateTextures();

	GL3_PlatformSwapBuffers();
}

// ---------------------------------------------------------------------------
// Drawing
// ---------------------------------------------------------------------------

void vk_update_mvp( const float *m )
{
	if ( m )
		Com_Memcpy( gl3_mvp, m, sizeof( gl3_mvp ) );
	else
		GL3_DefaultMVP( gl3_mvp );

	gl3_mvp_projection2d = backEnd.projection2D ? qtrue : qfalse;
}

void vk_reset_descriptor( int index )
{
	if ( index >= 0 && index < VK_DESC_COUNT )
		gl3_cmd.descriptor_set.current[index] = (VkDescriptorSet)(uintptr_t)0;
}

void vk_update_descriptor( int index, VkDescriptorSet descriptor )
{
	if ( index >= 0 && index < VK_DESC_COUNT )
		gl3_cmd.descriptor_set.current[index] = descriptor;
}

void vk_update_descriptor_offset( int index, uint32_t offset )
{
	if ( index == VK_DESC_UNIFORM )
		gl3_cmd.descriptor_set.offset[index] = offset;
}

void vk_bind_pipeline( uint32_t pipeline )
{
	const Vk_Pipeline_Def *def;
	gl3_program_t *prog;
	qboolean same_pipeline;

	if ( pipeline >= vk.pipelines_count ) {
		ri.Printf( PRINT_WARNING, "GLES3: bind_pipeline out of range %u\n", pipeline );
		return;
	}

	gl3_pipeline = (int)pipeline;
	def = &vk.pipelines[pipeline].def;
	same_pipeline = ( gl3_dedupe && (int)pipeline == gl3_bound_pipeline ) ? qtrue : qfalse;

	// 2D transition: normalise the target and the fixed-function state *before*
	// this pipeline's own state is applied, so the 2D draw can never inherit a
	// 3D render target or a 3D pass's depth/stencil/colour-mask setup.
	if ( backEnd.projection2D )
		GL3_Begin2DPhase();

	prog = GL3_GetProgram( def );
	if ( !prog ) {
		// A permutation that could not be built must not leave the previous
		// program current: the draw that follows would then issue the new
		// geometry with the old program (this is exactly what a missing
		// fog.vert did -- the fog pass drew the surface a second time with
		// whatever program was last bound). Mark the pipeline unusable so
		// vk_draw_geometry drops the draw, and leave the fixed-function state in
		// a neutral configuration: a failed stencil/depth/colour-mask pass must
		// not be able to reject the draws that follow it in the same frame.
		gl3_pipeline = -1;
		gl3_lighting = qfalse;
		qglDisable( GL_STENCIL_TEST );
		qglDisable( GL_DEPTH_TEST );
		qglDisable( GL_BLEND );
		qglDisable( GL_CULL_FACE );
		qglDisable( GL_POLYGON_OFFSET_FILL );
		qglColorMask( GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE );
		qglDepthMask( GL_FALSE );
		gl3_bound_pipeline = -1;
		GL3_InvalidateState();
		GL3_InvalidateUniforms();
		return;
	}

	GL3_UseProgram( prog->program );
	GL3_SetState( def );

	// Per-pipeline constants expressible as uniforms. They are a function of
	// the def only, and GL program state survives across draws (and frames), so
	// when the same pipeline index is bound again the whole block is already in
	// the program. The uniform cache below makes each individual call a no-op
	// anyway; skipping the block removes the cache probes too.
	if ( same_pipeline ) {
		GL3_STAT( gl3_stats.prog_skipped++ );
	} else {
		GL3_STAT( gl3_stats.prog_issued++ );

		GL3_Uniform1f( prog->program, prog->loc_identity_color,
			(float)def->color.rgb / 255.0f );
		GL3_Uniform1f( prog->program, prog->loc_identity_alpha,
			(float)def->color.alpha / 255.0f );
		GL3_Uniform1i( prog->program, prog->loc_abs_light, def->abs_light ? 1 : 0 );
		GL3_Uniform1i( prog->program, prog->loc_acff, def->fog_stage ? def->acff : 0 );
		GL3_Uniform1i( prog->program, prog->loc_tex_mode, prog->tex_mode );
		GL3_Uniform1i( prog->program, prog->loc_color_mode, prog->color_mode );

		// Alpha test function from the state bits (same mapping as the Vulkan
		// specialization constants).
		if ( prog->loc_alpha_test_func >= 0 ) {
			unsigned int atest = def->state_bits & GLS_ATEST_BITS;
			int func = 0;
			float value = 0.0f;

			switch ( atest ) {
			case GLS_ATEST_GT_0:  func = 1; value = 0.0f; break;
			case GLS_ATEST_LT_80: func = 2; value = 0.5f; break;
			case GLS_ATEST_GE_80: func = 3; value = 0.5f; break;
			default: func = 0; value = 0.0f; break;
			}
			GL3_Uniform1i( prog->program, prog->loc_alpha_test_func, func );
			GL3_Uniform1f( prog->program, prog->loc_alpha_test_value, value );
		}

		gl3_bound_pipeline = (int)pipeline;
	}

	// Vertex colours are always in the uniform block; the block layout does not
	// depend on the def, so only the offset matters for each draw.

	vk.cmd->last_pipeline = (VkPipeline)(uintptr_t)pipeline;
}

// Byte offset of one static-world attribute inside the VBO blob. vk_vbo.c
// allocates, per shader: the index block (iboOffset), xyz (vboOffset), normals
// (normalOffset) and then the stage colours/texcoords; every index in the blob
// was shifted by the shader's whole vertex count, so one attribute base serves
// every run of that shader.
static uint32_t GL3_VboAttrOffset( const shaderStage_t *stage, int loc )
{
	switch ( loc ) {
	case 0: return (uint32_t)tess.shader->vboOffset;
	case 1: return stage ? stage->rgb_offset[0] : 0;
	case 2: return stage ? stage->tex_offset[0] : 0;
	case 3: return stage ? stage->tex_offset[1] : 0;
	case 4: return stage ? stage->tex_offset[2] : 0;
	case 5: return (uint32_t)tess.shader->normalOffset;
	case 6: return stage ? stage->rgb_offset[1] : 0;
	case 7: return stage ? stage->rgb_offset[2] : 0;
	}
	return 0;
}

// Point the program's declared inputs at the static world blob. No per-item
// vertex offset is needed: VBO_AddGeometry shifted every index by the shader's
// own curVertexes, so the index values already address the shader's block.
static void GL3_BindWorldGeometry( uint32_t flags )
{
	const shaderStage_t *stage = NULL;
	uint32_t mask = 0;
	int i;

	if ( !gl3_world_vbo ) {
		gl3_draw_skip = qtrue;
		return;
	}
	if ( gl3_pipeline >= 0 && gl3_pipeline < (int)vk.pipelines_count ) {
		const gl3_program_t *prog = GL3_GetProgram( &vk.pipelines[gl3_pipeline].def );

		if ( prog )
			mask = prog->attrib_mask;
	}
	if ( tess.vboStage >= 0 && tess.vboStage < MAX_SHADER_STAGES )
		stage = tess.shader->stages[tess.vboStage];

	// Position is always present in the blob (VBO_AddGeometry allocates it for
	// every shader), and every vertex shader that declares it needs it.
	if ( mask & ( 1u << 0 ) )
		flags |= TESS_XYZ;

	GL3_BindArrayBuffer( gl3_world_vbo );
	gl3_draw_vbo = gl3_world_vbo;

	for ( i = 0; i < GL3_ATTR_COUNT; i++ ) {
		const gl3_attr_def_t *a = &gl3_attr_defs[i];

		if ( ( flags & a->flag ) && ( mask & ( 1u << a->loc ) ) ) {
			qglEnableVertexAttribArray( a->loc );
			qglVertexAttribPointer( a->loc, a->size, a->type, a->normalized, a->stride,
				(const void *)(uintptr_t)GL3_VboAttrOffset( stage, a->loc ) );
			if ( gl3_stats_on )
				gl3_stats.attr_ptrs++;
		} else if ( mask & ( 1u << a->loc ) ) {
			// Declared but not supplied: the shader must read the generic
			// default, not a pointer an earlier dynamic draw left behind.
			qglDisableVertexAttribArray( a->loc );
		}
	}
}

void vk_bind_geometry( uint32_t flags )
{
	gl3_geometry_flags = flags;

#ifdef USE_VBO
	if ( tess.vboIndex ) {
		GL3_BindWorldGeometry( flags );
		return;
	}
#endif
}

// Attribute layout mirrors the Vulkan input state: loc0 xyz, loc1 colour0,
// loc2 st0, loc3 st1, loc4 st2, loc5 normal, loc6 colour1, loc7 colour2.
// The lighting program's input layout differs from the generic one: loc0 xyz,
// loc1 texcoords (of the lighting bundle), loc2 normal. The front end calls
// vk_bind_lighting() between vk_bind_index() and vk_draw_geometry(), so the
// bundle is recorded here and the attributes are uploaded in the draw.
void vk_bind_lighting( int stage, int bundle )
{
	(void)stage;
	gl3_lighting = qtrue;
	gl3_lighting_bundle = bundle;
}

// The per-pixel lighting program reads a different trio (loc0 xyz, loc1 the
// lighting bundle's st, loc2 normal) from the same stream buffer, with the same
// offset arithmetic and the same "validate against the store" rule.
static void GL3_BindLightingGeometry( int bundle )
{
	static const struct {
		GLint	loc;
		GLint	size;
		GLsizei	stride;
	} layout[3] = {
		{ 0, 4, sizeof( vec4_t ) },
		{ 1, 2, sizeof( vec2_t ) },
		{ 2, 4, sizeof( vec4_t ) },
	};
	const void *src[3];
	int count = tess.numVertexes;
	uint32_t total = 0, offset = 0;
	int i;

	if ( count <= 0 || bundle < 0 || bundle >= 2 )
		return;

	src[0] = &tess.xyz[0];
	src[1] = tess.svars.texcoordPtr[bundle];
	src[2] = &tess.normal[0];

	for ( i = 0; i < 3; i++ )
		total = (uint32_t)PAD( total + (uint32_t)count * layout[i].stride, 4 );

	if ( total > gl3_vbo_size ) {
		if ( !gl3_attr_anomaly_reported ) {
			gl3_attr_anomaly_reported = qtrue;
			ri.Printf( PRINT_WARNING, "GLES3: lighting stream overflow: need %u of %u bytes "
				"(count=%d bundle=%d) -- draw skipped\n", total, gl3_vbo_size, count, bundle );
		}
		gl3_draw_skip = qtrue;
		return;
	}

	uint32_t soff[3];
	uint32_t base = 0;
	qboolean fast;

	qglBindVertexArray( gl3_vao );

	// Resolve every source first (a NULL array is a front-end contract
	// violation and becomes the shared zero block, named once), then reserve the
	// whole draw and copy each slice straight to its destination: into the
	// persistent mapping for a mapped store (one memcpy per draw and no staging
	// pass), into the CPU staging image otherwise (one driver send for the
	// whole draw).
	for ( i = 0; i < 3; i++ ) {
		GLsizeiptr bytes = (GLsizeiptr)count * layout[i].stride;

		if ( !src[i] ) {
			if ( !gl3_attr_anomaly_reported ) {
				gl3_attr_anomaly_reported = qtrue;
				ri.Printf( PRINT_WARNING, "GLES3: lighting input %d has no source array "
					"(count=%d bundle=%d) -- using zeros\n", layout[i].loc, count, bundle );
			}
			src[i] = gl3_zero_attr;
		}

		soff[i] = offset;
		offset = (uint32_t)PAD( offset + (uint32_t)bytes, 4 );
	}

	fast = GL3_StoreReserve( 4, total, &base );
	if ( fast && GL3_StoreIsMapped() ) {
		byte *dst = gl3_store_frame->mapped + base;

		gl3_draw_vbo = gl3_store_frame->buffer;
		for ( i = 0; i < 3; i++ )
			Com_Memcpy( dst + soff[i], src[i], (size_t)count * layout[i].stride );
	} else if ( fast ) {
		byte *dst = gl3_vbo_cpu;

		gl3_draw_vbo = gl3_store_frame->buffer;
		for ( i = 0; i < 3; i++ )
			Com_Memcpy( dst + soff[i], src[i], (size_t)count * layout[i].stride );
		GL3_StoreWrite( base, dst, total );
	} else {
		base = 0;
		gl3_draw_vbo = gl3_vbo;
		for ( i = 0; i < 3; i++ )
			Com_Memcpy( gl3_vbo_cpu + soff[i], src[i], (size_t)count * layout[i].stride );
		GL3_BindArrayBuffer( gl3_vbo );
		qglBufferSubData( GL_ARRAY_BUFFER, 0, (GLsizeiptr)total, gl3_vbo_cpu );
		if ( gl3_stats_on ) {
			gl3_stats.sends++;
			gl3_stats.send_bytes += total;
		}
	}

	GL3_BindArrayBuffer( gl3_draw_vbo );
	for ( i = 0; i < 3; i++ ) {
		qglEnableVertexAttribArray( layout[i].loc );
		qglVertexAttribPointer( layout[i].loc, layout[i].size, GL_FLOAT, GL_FALSE,
			layout[i].stride, (const void *)(uintptr_t)( base + soff[i] ) );
	}
	if ( gl3_stats_on )
		gl3_stats.attr_ptrs += 3;
}

// Upload this stage's vertex inputs into the fixed stream buffer.
//
// Two rules, both learned from the 1.3.5 device log (attr 3 / TESS_ST1 was
// rejected with GL_INVALID_VALUE on Mali):
//
//  1. The program decides which inputs exist. `gl3_geometry_flags` is what the
//     front end *prepared* for the stage; the linked permutation declares only
//     the inputs its #ifdefs use. Intersecting the two is the same contract the
//     Vulkan backend gets from the pipeline input layout, and it stops this
//     backend from uploading an input the shader never reads.
//  2. The slice offsets and the store size come from one loop over one table,
//     so they cannot disagree. The store itself is allocated once at init and
//     never resized, so an upload can only fail if the front end emitted more
//     vertices than the engine allows -- which is now a logged skip, not a GL
//     error.
//
// A NULL source is a front-end contract violation (R_ComputeTexCoords returns
// early for an empty surface and for TCGEN_BAD, leaving texcoordPtr[b] unset);
// the driver is never handed that pointer. Zeros are uploaded and it is named
// once with the numbers.
static void GL3_BindTessellation( const gl3_program_t *prog )
{
	uint32_t flags = gl3_geometry_flags;
	uint32_t mask = prog ? prog->attrib_mask : 0u;
	uint32_t consumed;
	int count = tess.numVertexes;
	uint32_t total = 0, offset = 0;
	int i;

	if ( count <= 0 )
		return;

	// `flags` and `mask` are not the same encoding and must never be ANDed.
	// flags is the front end's TESS_* set (XYZ=1, RGBA0=2, RGBA1=4, RGBA2=8,
	// ST0=16, ST1=32, ST2=64, NNN=128); mask is one bit per attribute
	// *location* (in_position=0 ... in_color2=7), built as 1u << loc in
	// GL3_ProbeAttribMask. Only XYZ and RGBA0 happen to share a bit position,
	// so `flags & mask` kept position and colour and silently dropped every
	// texcoord: a single-texture 2D stage has mask = 0x7 (locs 0,1,2) and
	// flags = 0x13 (XYZ|RGBA0|ST0), and 0x13 & 0x7 = 0x3 -- no TESS_ST0. The
	// texcoord array was then disabled, so the shader read the generic
	// default (s,t) = (0,0) and every textured quad sampled one texel: white
	// bars where the font atlas' (0,0) is white, black where the art's is
	// black. The intersection is done per input, using the table's own two
	// fields (TESS bit for the front end, location for the program).
	consumed = 0;
	for ( i = 0; i < GL3_ATTR_COUNT; i++ ) {
		const gl3_attr_def_t *a = &gl3_attr_defs[i];

		if ( ( flags & a->flag ) && ( mask & ( 1u << a->loc ) ) )
			consumed |= a->flag;
	}

	// Position is the one input whose source (tess.xyz) is always valid for the
	// current tessellation, and every vertex shader that declares it needs it.
	// The dynamic-light and stencil-shadow passes flag only their own inputs
	// (TESS_RGBA0|TESS_ST0), so position has to come from here or those draws
	// use whatever pointer an earlier draw left behind.
	if ( mask & ( 1u << 0 ) )
		consumed |= TESS_XYZ;

	for ( i = 0; i < GL3_ATTR_COUNT; i++ ) {
		if ( consumed & gl3_attr_defs[i].flag )
			total = (uint32_t)PAD( total + (uint32_t)count * gl3_attr_defs[i].stride, 4 );
	}

	// A program that declares no input this stage provides still has to be
	// drawable (e.g. a position-only colour program): leave its arrays disabled
	// so the shader reads the generic defaults instead of a stale pointer from
	// an earlier draw.
	if ( !total ) {
		for ( i = 0; i < GL3_ATTR_COUNT; i++ ) {
			if ( mask & ( 1u << gl3_attr_defs[i].loc ) )
				qglDisableVertexAttribArray( gl3_attr_defs[i].loc );
		}
		return;
	}

	if ( total > gl3_vbo_size ) {
		// The store is sized for the largest tessellation the engine can emit;
		// this cannot happen unless that assumption breaks. Say so once with the
		// numbers rather than letting GL reject a slice that cannot fit.
		if ( !gl3_attr_anomaly_reported ) {
			gl3_attr_anomaly_reported = qtrue;
			ri.Printf( PRINT_WARNING, "GLES3: vertex stream overflow: need %u of %u bytes "
				"(count=%d flags=0x%x mask=0x%x) -- draw skipped\n",
				total, gl3_vbo_size, count, flags, mask );
		}
		gl3_draw_skip = qtrue;
		return;
	}

	uint32_t soff[GL3_ATTR_COUNT];
	const void *srcs[GL3_ATTR_COUNT];
	uint32_t base = 0;
	qboolean fast;

	qglBindVertexArray( gl3_vao );

	// Resolve every consumed input first (a NULL source is a front-end
	// contract violation and becomes the shared zero block, named once), then
	// reserve the whole draw and copy each slice to its destination. On the
	// persistent-mapped arm that destination is the mapping itself, so a draw
	// costs one memcpy per attribute and no staging pass; otherwise the slices
	// are packed into the CPU staging image and handed over in one send. The
	// old loop issued one driver upload per attribute (3..8 on the
	// multitexture/blend permutations), and on Adreno that meant an
	// allocate/zero/map/cache-clean per send (see the gl3_store[] comment).
	for ( i = 0; i < GL3_ATTR_COUNT; i++ ) {
		const gl3_attr_def_t *a = &gl3_attr_defs[i];
		GLsizeiptr bytes;

		soff[i] = 0;
		srcs[i] = NULL;
		if ( !( consumed & a->flag ) ) {
			// Declared by the program but not supplied by this stage: disabling
			// the array makes the shader read the generic default (0,0,0,1)
			// instead of whatever the previous draw left in the VAO.
			if ( mask & ( 1u << a->loc ) )
				qglDisableVertexAttribArray( a->loc );
			continue;
		}

		bytes = (GLsizeiptr)count * a->stride;
		srcs[i] = GL3_AttrSource( a->loc );
		if ( !srcs[i] ) {
			if ( !gl3_attr_anomaly_reported ) {
				gl3_attr_anomaly_reported = qtrue;
				ri.Printf( PRINT_WARNING,
					"GLES3: input %d (%s) has no source array for this surface "
					"(count=%d flags=0x%x mask=0x%x) -- using zeros\n",
					a->loc, a->name, count, flags, mask );
			}
			srcs[i] = gl3_zero_attr;
		}

		soff[i] = offset;
		offset = (uint32_t)PAD( offset + (uint32_t)bytes, 4 );
	}

	fast = GL3_StoreReserve( 4, total, &base );
	if ( fast && GL3_StoreIsMapped() ) {
		byte *dst = gl3_store_frame->mapped + base;

		gl3_draw_vbo = gl3_store_frame->buffer;
		for ( i = 0; i < GL3_ATTR_COUNT; i++ ) {
			const gl3_attr_def_t *a = &gl3_attr_defs[i];

			if ( consumed & a->flag )
				Com_Memcpy( dst + soff[i], srcs[i], (size_t)count * a->stride );
		}
	} else if ( fast ) {
		byte *dst = gl3_vbo_cpu;

		gl3_draw_vbo = gl3_store_frame->buffer;
		for ( i = 0; i < GL3_ATTR_COUNT; i++ ) {
			const gl3_attr_def_t *a = &gl3_attr_defs[i];

			if ( consumed & a->flag )
				Com_Memcpy( dst + soff[i], srcs[i], (size_t)count * a->stride );
		}
		GL3_StoreWrite( base, dst, total );
	} else {
		base = 0;
		gl3_draw_vbo = gl3_vbo;
		for ( i = 0; i < GL3_ATTR_COUNT; i++ ) {
			const gl3_attr_def_t *a = &gl3_attr_defs[i];

			if ( consumed & a->flag )
				Com_Memcpy( gl3_vbo_cpu + soff[i], srcs[i], (size_t)count * a->stride );
		}
		GL3_BindArrayBuffer( gl3_vbo );
		qglBufferSubData( GL_ARRAY_BUFFER, 0, (GLsizeiptr)total, gl3_vbo_cpu );
		if ( gl3_stats_on ) {
			gl3_stats.sends++;
			gl3_stats.send_bytes += total;
		}
	}

	GL3_BindArrayBuffer( gl3_draw_vbo );
	for ( i = 0; i < GL3_ATTR_COUNT; i++ ) {
		const gl3_attr_def_t *a = &gl3_attr_defs[i];

		if ( !( consumed & a->flag ) )
			continue;

		qglEnableVertexAttribArray( a->loc );
		qglVertexAttribPointer( a->loc, a->size, a->type, a->normalized, a->stride,
			(const void *)(uintptr_t)( base + soff[i] ) );
		if ( gl3_stats_on )
			gl3_stats.attr_ptrs++;
	}
}

void vk_bind_index( void )
{
#ifdef USE_VBO
	if ( tess.vboIndex ) {
		// The VBO run owns the index buffer (VBO_RenderIBOItems); issuing the
		// tessellation index list here would be overwritten anyway, and on the
		// static path the tess arrays were never filled.
		gl3_cmd.num_indexes = 0;
		return;
	}
#endif
	vk_bind_index_ext( tess.numIndexes, tess.indexes );
}

void vk_bind_index_ext( const int numIndexes, const uint32_t *indexes )
{
	if ( !indexes || numIndexes <= 0 ) {
		gl3_cmd.num_indexes = 0;
		return;
	}

	if ( (uint32_t)numIndexes * (uint32_t)sizeof( glIndex_t ) > gl3_ibo_size ) {
		if ( !gl3_attr_anomaly_reported ) {
			gl3_attr_anomaly_reported = qtrue;
			ri.Printf( PRINT_WARNING, "GLES3: index stream overflow: %d indexes of %u -- draw skipped\n",
				numIndexes, gl3_ibo_size / (uint32_t)sizeof( glIndex_t ) );
		}
		gl3_cmd.num_indexes = 0;
		return;
	}

	{
		uint32_t bytes = (uint32_t)numIndexes * (uint32_t)sizeof( glIndex_t );
		uint32_t base = 0;

		if ( GL3_StoreReserve( 4, bytes, &base ) ) {
			gl3_draw_ibo = gl3_store_frame->buffer;
			if ( GL3_StoreIsMapped() ) {
				Com_Memcpy( gl3_store_frame->mapped + base, indexes, bytes );
			} else {
				GL3_BindElementBuffer( gl3_draw_ibo );
				qglBufferSubData( GL_ELEMENT_ARRAY_BUFFER, (GLintptr)base,
					(GLsizeiptr)bytes, indexes );
				if ( gl3_stats_on ) {
					gl3_stats.sends++;
					gl3_stats.send_bytes += bytes;
				}
			}
			gl3_draw_index_offset = base;
		} else {
			// per-draw fallback (the store is full for this frame)
			gl3_draw_ibo = gl3_ibo;
			gl3_draw_index_offset = 0;
			GL3_BindElementBuffer( gl3_ibo );
			qglBufferSubData( GL_ELEMENT_ARRAY_BUFFER, 0, (GLsizeiptr)bytes, indexes );
			if ( gl3_stats_on ) {
				gl3_stats.sends++;
				gl3_stats.send_bytes += bytes;
			}
		}
		GL3_BindElementBuffer( gl3_draw_ibo );
	}
	gl3_cmd.num_indexes = numIndexes;
}

// Static-world index runs below MIN_IBO_RUN go to a host-visible buffer instead
// of a device-local run (vk_vbo.c VBO_AddItemDataToSoftBuffer). Vulkan appends
// them to its geometry buffer and returns the byte offset; here they are staged
// in CPU memory and uploaded once per frame at the first bind, so a frame with
// many short runs still costs one driver copy.
uint32_t vk_tess_index( uint32_t numIndexes, const void *src )
{
	uint32_t bytes = numIndexes * (uint32_t)sizeof( glIndex_t );
	uint32_t offset;

	if ( !src || !numIndexes )
		return ~0U;

	if ( gl3_soft_used + bytes > gl3_soft_cpu_size ) {
		uint32_t want = gl3_soft_cpu_size ? gl3_soft_cpu_size : ( 64u * 1024u );
		byte *grown;

		while ( want < gl3_soft_used + bytes )
			want *= 2;

		grown = (byte *)ri.Malloc( (int)want );
		if ( !grown ) {
			if ( !gl3_attr_anomaly_reported ) {
				gl3_attr_anomaly_reported = qtrue;
				ri.Printf( PRINT_WARNING, "GLES3: static VBO soft index buffer out of memory\n" );
			}
			return ~0U;
		}
		if ( gl3_soft_cpu ) {
			Com_Memcpy( grown, gl3_soft_cpu, gl3_soft_used );
			ri.Free( gl3_soft_cpu );
		}
		gl3_soft_cpu = grown;
		gl3_soft_cpu_size = want;

		// The GL buffer is re-specified lazily on the next bind.
		if ( gl3_soft_ibo ) {
			GLuint old = gl3_soft_ibo;

			gl3_soft_ibo = 0;
			gl3_soft_ibo_size = 0;
			gl3_soft_uploaded = 0;
			if ( gl3_bound_ibo == old )
				gl3_bound_ibo = 0;
			qglDeleteBuffers( 1, &old );
		}
	}

	offset = gl3_soft_used;
	Com_Memcpy( gl3_soft_cpu + offset, src, (size_t)bytes );
	gl3_soft_used += bytes;
	gl3_soft_dirty = qtrue;
	return offset;
}

void vk_bind_index_buffer( VkBuffer buffer, uint32_t offset )
{
	GLuint handle = (GLuint)(uintptr_t)buffer;

	gl3_static_index_base = offset;

	if ( gl3_world_vbo && handle == gl3_world_vbo ) {
		GL3_BindElementBuffer( gl3_world_vbo );
		return;
	}

	// Host-visible run (buffer is the front end's sentinel, not a GL name).
	if ( !gl3_soft_ibo ) {
		qglGenBuffers( 1, &gl3_soft_ibo );
		if ( !gl3_soft_ibo )
			return;
		gl3_soft_ibo_size = 0;
		gl3_soft_uploaded = 0;
	}
	GL3_BindElementBuffer( gl3_soft_ibo );
	if ( gl3_soft_ibo_size < gl3_soft_cpu_size ) {
		qglBufferData( GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)gl3_soft_cpu_size, NULL, GL_STREAM_DRAW );
		gl3_soft_ibo_size = gl3_soft_cpu_size;
		gl3_soft_uploaded = 0;
	}
	if ( gl3_soft_dirty && gl3_soft_used > gl3_soft_uploaded ) {
		qglBufferSubData( GL_ELEMENT_ARRAY_BUFFER, (GLintptr)gl3_soft_uploaded,
			(GLsizeiptr)( gl3_soft_used - gl3_soft_uploaded ),
			gl3_soft_cpu + gl3_soft_uploaded );
		gl3_soft_uploaded = gl3_soft_used;
		gl3_soft_dirty = qfalse;
		if ( gl3_stats_on ) {
			gl3_stats.sends++;
			gl3_stats.send_bytes += gl3_soft_used;
		}
	}
}

void vk_draw_indexed( uint32_t indexCount, uint32_t firstIndex )
{
	if ( !indexCount )
		return;
	// firstIndex is in index units (Vulkan's firstIndex, and vk_vbo.c's
	// index_offset/soft_offset contract); GL wants bytes.
	qglDrawElements( gl3_vbo_draw_mode, (GLsizei)indexCount, GL_UNSIGNED_INT,
		(const void *)(uintptr_t)( gl3_static_index_base +
			firstIndex * (uint32_t)sizeof( glIndex_t ) ) );
	GL3_STAT( gl3_stats.draws++ );
	GL3_STAT( gl3_stats.indexed++ );
	GL3_STAT( gl3_stats.indexes += indexCount );
}

static void GL3_BindTextureUnit( int unit, VkDescriptorSet descriptor )
{
	GLuint tex = GL3_TextureFromDescriptor( descriptor );

	if ( unit < 0 || unit >= GL3_TEX_UNITS )
		return;
	if ( !tex )
		tex = tr.whiteImage ? (GLuint)(uintptr_t)tr.whiteImage->handle : 0;
	if ( !tex )
		return;

	// EF2 tr_backend.c GL_Bind: the driver keeps the binding per unit, so a
	// repeated (unit, texture) pair is a validation pass that changes nothing.
	if ( gl3_dedupe && gl3_tex_unit_valid[unit] && gl3_tex_unit[unit] == tex ) {
		GL3_STAT( gl3_stats.tex_skipped++ );
		return;
	}

	qglActiveTexture( GL_TEXTURE0 + unit );
	qglBindTexture( GL_TEXTURE_2D, tex );
	gl3_tex_unit[unit] = tex;
	gl3_tex_unit_valid[unit] = qtrue;
	GL3_STAT( gl3_stats.tex_issued++ );
}

static void GL3_UploadUniforms( void )
{
	uint32_t offset = gl3_cmd.descriptor_set.offset[VK_DESC_UNIFORM];
	uint32_t size = sizeof( vkUniform_t );
	uint32_t base = 0;
	const void *src;

	if ( offset + size > GL3_UNIFORM_STAGE_SIZE )
		offset = 0;
	src = gl3_uniform_stage + offset;

	// P17: a 2D page repeats the same block for most of its widgets. If the
	// exact block is still bound from this frame, appending it again and
	// re-pointing the binding only buys a driver call. Same-frame only: the
	// rotating stores are reused GL3_STORE_COUNT frames later, so the block
	// bytes are guaranteed untouched while this test can match.
	if ( gl3_dedupe && gl3_ubo_last_frame == gl3_frame_serial &&
	     gl3_draw_ubo == gl3_ubo_last_buffer &&
	     memcmp( src, &gl3_ubo_last_value, size ) == 0 ) {
		GL3_STAT( gl3_stats.ubo_skipped++ );
		return;
	}

	// The block goes into this frame's geometry store like the vertices, at an
	// offset that respects GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT, so a draw costs a
	// memcpy plus one glBindBufferRange instead of a driver-side copy.
	if ( GL3_StoreReserve( gl3_uniform_align, size, &base ) ) {
		gl3_draw_ubo = gl3_store_frame->buffer;
		if ( GL3_StoreIsMapped() ) {
			Com_Memcpy( gl3_store_frame->mapped + base, src, size );
		} else {
			GL3_BindArrayBuffer( gl3_store_frame->buffer );
			qglBufferSubData( GL_ARRAY_BUFFER, (GLintptr)base, (GLsizeiptr)size, src );
			GL3_STAT( gl3_stats.sends++ );
			GL3_STAT( gl3_stats.send_bytes += size );
		}
	} else {
		gl3_draw_ubo = gl3_ubo;
		base = 0;
		qglBindBuffer( GL_UNIFORM_BUFFER, gl3_ubo );
		qglBufferSubData( GL_UNIFORM_BUFFER, 0, (GLsizeiptr)size, src );
		GL3_STAT( gl3_stats.sends++ );
		GL3_STAT( gl3_stats.send_bytes += size );
	}

	qglBindBufferRange( GL_UNIFORM_BUFFER, 0, gl3_draw_ubo, (GLintptr)base, (GLsizeiptr)size );

	gl3_ubo_last_buffer = gl3_draw_ubo;
	gl3_ubo_last_offset = base;
	gl3_ubo_last_frame = gl3_frame_serial;
	Com_Memcpy( &gl3_ubo_last_value, src, size );
}

// The front end bakes the primitive topology into the pipeline def and the
// Vulkan backend creates its pipeline with it (Vk_Pipeline_Def.primitives,
// create_pipeline). This backend must select the same GL mode per draw: the
// stencil-shadow finish quad (tr_shadows.c RB_ShadowFinish) and the RT_BEAM
// surface (tr_surface.c) are 4/14-vertex TRIANGLE_STRIPs, and RB_SurfaceAxis is
// a LINE_LIST. Drawing those as GL_TRIANGLES (the old fixed mode) renders only
// half of the finish quad and no axis/beam at all -- part of the "weird" pass
// state around the shadows.
static GLenum GL3_PrimitiveMode( Vk_Primitive_Topology primitives )
{
	switch ( primitives ) {
	case TRIANGLE_STRIP:
		return GL_TRIANGLE_STRIP;
	case LINE_LIST:
		return GL_LINES;
	case POINT_LIST:
		return GL_POINTS;
	case TRIANGLE_LIST:
	default:
		return GL_TRIANGLES;
	}
}

void vk_draw_geometry( Vk_Depth_Range depth_range, qboolean indexed )
{
	gl3_program_t *prog;
	const Vk_Pipeline_Def *def;
	GLenum mode;

	if ( !gl3_initialized || gl3_pipeline < 0 || gl3_pipeline >= (int)vk.pipelines_count ) {
		gl3_lighting = qfalse;
		return;
	}

	def = &vk.pipelines[gl3_pipeline].def;
	mode = GL3_PrimitiveMode( def->primitives );

	if ( def->shader_type == TYPE_DOT )
		return;	// flares are not implemented for this backend

	prog = GL3_GetProgram( def );
	if ( !prog ) {
		gl3_lighting = qfalse;	// never leak the lighting attribute layout into the next draw
		return;		// permutation failed to build; never draw with a stale program
	}

	gl3_draw_skip = qfalse;

	// Belt and braces for the 2D phase: vk_bind_pipeline() already enters it
	// before applying the pipeline's state, but the target/state guarantee must
	// not depend on that call having happened for *this* draw. The function is
	// idempotent (one boolean) so this costs nothing in the normal path.
	if ( backEnd.projection2D )
		GL3_Begin2DPhase();

	GL3_UpdateViewport( depth_range );

	// Texture units: the front end bound image descriptors by role. Only the
	// samplers this permutation declares need a unit: binding all three and the
	// fog map on every draw (the old behaviour) is two to three redundant
	// glActiveTexture+glBindTexture pairs per draw on hardware where a texture
	// bind is the expensive state change.
	GL3_BindTextureUnit( 0, gl3_cmd.descriptor_set.current[VK_DESC_TEXTURE0] );
	if ( prog->loc_texture1 >= 0 )
		GL3_BindTextureUnit( 1, gl3_cmd.descriptor_set.current[VK_DESC_TEXTURE1] );
	if ( prog->loc_texture2 >= 0 )
		GL3_BindTextureUnit( 2, gl3_cmd.descriptor_set.current[VK_DESC_TEXTURE2] );

	// Fog source. Two different passes read a fog texture, and the front end
	// records it in a different slot for each:
	//
	//   RB_FogPass (TYPE_FOG_ONLY; tr_shade.c) binds VK_DESC_FOG_ONLY (== 1)
	//     and re-draws the *surface's own* tessellation with fog.vert -- it is
	//     not a fullscreen pass (the Vulkan pipeline's input layout for
	//     TYPE_FOG_ONLY is attribute 0 only: the xyz stream). Its pipeline def
	//     never sets fog_stage, so the old `if (def->fog_stage)` guard skipped
	//     the fog image entirely and fog.frag sampled unit 3 with nothing (or
	//     a stale texture) bound.
	//   a fog-collapsed generic stage (fog_stage == 1) binds
	//     VK_DESC_FOG_COLLAPSE (== 4); the lighting pass binds VK_DESC_FOG_ONLY.
	//
	// The converted GLSL reads the fog sampler at unit 3 in all three cases.
	if ( def->shader_type == TYPE_FOG_ONLY ) {
		GL3_BindTextureUnit( 3, gl3_cmd.descriptor_set.current[VK_DESC_FOG_ONLY] );
	} else if ( def->fog_stage ) {
		if ( def->shader_type == TYPE_SIGNLE_TEXTURE_LIGHTING ||
		     def->shader_type == TYPE_SIGNLE_TEXTURE_LIGHTING_LINEAR )
			GL3_BindTextureUnit( 3, gl3_cmd.descriptor_set.current[VK_DESC_FOG_ONLY] );
		else
			GL3_BindTextureUnit( 3, gl3_cmd.descriptor_set.current[VK_DESC_FOG_COLLAPSE] );
	}

	// Make the program current before any glUniform*: setting a uniform on a
	// program that is not current is GL_INVALID_OPERATION and leaves the value
	// at its default.
	GL3_UseProgram( prog->program );

	// The mvp is a backend-side scalar (the Vulkan front end pushes it per view
	// through vk_update_mvp). Make the value a function of the projection mode
	// actually in force at draw time instead of assuming the front end called
	// vk_update_mvp() after switching to/from 2D: a 2D quad drawn with the 3D
	// matrix has w=0 and is clipped away entirely, which is exactly how an
	// in-game HUD/overlay can vanish while 2D-only frames (menus) are fine.
	if ( ( backEnd.projection2D ? qtrue : qfalse ) != gl3_mvp_projection2d ) {
		GL3_DefaultMVP( gl3_mvp );
		gl3_mvp_projection2d = backEnd.projection2D ? qtrue : qfalse;
	}

	if ( prog->loc_mvp >= 0 )
		GL3_UniformMatrix4fv( prog->program, prog->loc_mvp, gl3_mvp );

	GL3_UploadUniforms();

	// Set the sampler units explicitly so a driver that ignores
	// layout(binding=) still samples the right textures. Unit 3 is the fog map
	// for gen_frag (FOG_COLLAPSE), light_frag (FOG_ONLY) and fog.frag.
	GL3_Uniform1i( prog->program, prog->loc_texture0, 0 );
	GL3_Uniform1i( prog->program, prog->loc_texture1, 1 );
	GL3_Uniform1i( prog->program, prog->loc_texture2, 2 );
	GL3_Uniform1i( prog->program, prog->loc_fog_texture, 3 );

	// TYPE_FOG_ONLY is a per-surface pass, exactly like the Vulkan path:
	// RB_FogPass re-draws the surface tessellation it just shaded with the fog
	// program, using the index buffer already bound (vk_bind_index() is
	// re-issued by the front end only when a dlight narrowed it). fog.vert
	// transforms in_position and derives the fog texture coordinates from it,
	// so the xyz stream goes through the normal attribute path below.

#ifdef USE_VBO
	// Static world run: the vertices live in the map-load VBO and
	// vk_bind_geometry() already pointed this stage's attributes into it, so
	// there is nothing to pack. VBO_RenderIBOItems() issues one draw per merged
	// device-local run plus one for the short host-visible runs (vk_vbo.c).
	if ( tess.vboIndex ) {
		if ( !gl3_world_vbo ) {
			if ( !gl3_attr_anomaly_reported ) {
				gl3_attr_anomaly_reported = qtrue;
				ri.Printf( PRINT_WARNING, "GLES3: VBO surface without a static world "
					"buffer (r_vbo changed after map load?) -- draw skipped\n" );
			}
			return;
		}
		gl3_vbo_draw_mode = mode;
		VBO_RenderIBOItems();
		return;
	}
#endif

	// The per-pixel lighting program reads loc0 xyz, loc1 st, loc2 normal,
	// which vk_bind_lighting selected from the lit surface's own arrays.
	if ( gl3_lighting ) {
		GL3_BindLightingGeometry( gl3_lighting_bundle );
		gl3_lighting = qfalse;
	} else {
		GL3_BindTessellation( prog );
	}

	if ( gl3_draw_skip ) {
		// vk_bind_geometry() could not supply this stage's inputs.
		gl3_draw_skip = qfalse;
		return;
	}

	if ( indexed ) {
		if ( gl3_cmd.num_indexes > 0 ) {
			// The index data lives in this draw's store at gl3_draw_index_offset
			// (vk_bind_index_ext), so the element array offset is not 0 any more.
			GL3_BindElementBuffer( gl3_draw_ibo );
			qglDrawElements( mode, gl3_cmd.num_indexes, GL_UNSIGNED_INT,
				(const void *)(uintptr_t)gl3_draw_index_offset );
			GL3_STAT( gl3_stats.draws++ );
			GL3_STAT( gl3_stats.indexed++ );
			GL3_STAT( gl3_stats.indexes += (uint32_t)gl3_cmd.num_indexes );
			GL3_STAT( gl3_stats.verts += (uint32_t)tess.numVertexes );
		}
	} else if ( tess.numVertexes > 0 ) {
		qglDrawArrays( mode, 0, tess.numVertexes );
		GL3_STAT( gl3_stats.draws++ );
		GL3_STAT( gl3_stats.verts += (uint32_t)tess.numVertexes );
	}
}

void vk_draw_dot( uint32_t storage_offset )
{
	(void)storage_offset;	// see TYPE_DOT note
}

void vk_read_pixels( byte *buffer, uint32_t width, uint32_t height )
{
	byte *full;
	uint32_t x, y;

	if ( !buffer || !width || !height || gl3_width <= 0 || gl3_height <= 0 )
		return;

	// The callers (screenshots, save thumbnail) hand in their own rectangle,
	// which is not necessarily the render target size (r_renderScale,
	// r_ext_supersample, the 256x256 thumbnail). Read the whole target once and
	// resample nearest-neighbour into the requested rectangle, bottom-up RGB --
	// the same layout the Vulkan backend produces (see RB_ReadPixels).
	full = (byte *)ri.Malloc( gl3_width * gl3_height * 4 );
	if ( !full ) {
		Com_Memset( buffer, 0, (size_t)width * height * 3 );
		return;
	}

	qglBindFramebuffer( GL_FRAMEBUFFER, gl3_main_fbo );
	qglPixelStorei( GL_PACK_ALIGNMENT, 1 );
	qglReadPixels( 0, 0, gl3_width, gl3_height, GL_RGBA, GL_UNSIGNED_BYTE, full );
	qglBindFramebuffer( GL_FRAMEBUFFER, 0 );

	for ( y = 0; y < height; y++ ) {
		uint32_t sy = (uint32_t)( (uint64_t)y * gl3_height / height );
		byte *dst = buffer + (size_t)y * width * 3;

		if ( sy >= (uint32_t)gl3_height )
			sy = gl3_height - 1;

		for ( x = 0; x < width; x++ ) {
			uint32_t sx = (uint32_t)( (uint64_t)x * gl3_width / width );
			byte *src;

			if ( sx >= (uint32_t)gl3_width )
				sx = gl3_width - 1;
			src = full + ( (size_t)sy * gl3_width + sx ) * 4;
			dst[x * 3 + 0] = src[0];
			dst[x * 3 + 1] = src[1];
			dst[x * 3 + 2] = src[2];
		}
	}

	ri.Free( full );
}

qboolean vk_bloom( void )
{
	// Called by RB_StretchPic once the opaque surfaces are drawn, before the
	// first 2D quad (and by vk_end_frame when a frame has no 2D at all). Run
	// the chain here, matching renderervk/vk.c: the 2D UI drawn afterwards must
	// not be part of the bloom source. Returning qtrue means "bloom ran".
	if ( vk.renderPassIndex == RENDER_PASS_SCREENMAP || !backEnd.doneSurfaces || !vk.fboActive )
		return qfalse;
	if ( gl3_bloom_done || !r_bloom->integer )
		return qfalse;

	GL3_ResolveMSAA();
	GL3_RunBloom();
	gl3_bloom_done = qtrue;
	qglBindFramebuffer( GL_FRAMEBUFFER, gl3_main_fbo );
	return qtrue;
}

// ---------------------------------------------------------------------------
// Static world VBO (r_vbo). vk_vbo.c does the build; this hook owns the GL
// buffer. The blob holds indexes, xyz, normals and the per-stage colours/UVs
// for every static surface, indexed by tess.shader's offsets, so one uploaded
// buffer serves the whole map and the per-frame vertex pack disappears for
// those surfaces.
// ---------------------------------------------------------------------------
qboolean vk_static_vbo_enabled( void )
{
	// Vulkan answers from r_vbo directly. GLES3 ships the arena off: the cvar is
	// shared with Vulkan, whose sessions archive their default 1 into the same
	// config, so only a value set after this renderer initialised (a console
	// `/r_vbo 1` before the map loads) enables it.
	return ( r_vbo && r_vbo->integer && r_vbo->modificationCount != gl3_r_vbo_seen )
		? qtrue : qfalse;
}


qboolean vk_alloc_vbo( const byte *vbo_data, int vbo_size )
{
	if ( gl3_world_vbo ) {
		GLuint old = gl3_world_vbo;

		gl3_world_vbo = 0;
		gl3_world_vbo_size = 0;
		if ( gl3_bound_ibo == old )
			gl3_bound_ibo = 0;
		if ( gl3_bound_vbo == old )
			gl3_bound_vbo = 0;
		qglDeleteBuffers( 1, &old );
	}
	vk.vbo.vertex_buffer = (VkBuffer)0;

	if ( !vbo_data || vbo_size <= 0 )
		return qfalse;

	qglGenBuffers( 1, &gl3_world_vbo );
	if ( !gl3_world_vbo )
		return qfalse;

	qglBindBuffer( GL_ARRAY_BUFFER, gl3_world_vbo );
	qglBufferData( GL_ARRAY_BUFFER, (GLsizeiptr)vbo_size, vbo_data, GL_STATIC_DRAW );
	gl3_bound_vbo = gl3_world_vbo;
	gl3_world_vbo_size = (uint32_t)vbo_size;
	vk.vbo.vertex_buffer = (VkBuffer)(uintptr_t)gl3_world_vbo;

	ri.Printf( PRINT_DEVELOPER, "GLES3: static world VBO %u KB uploaded (r_vbo 1)\n",
		gl3_world_vbo_size / 1024 );
	return qtrue;
}

const char *vk_format_string( VkFormat format )
{
	switch ( format ) {
	case VK_FORMAT_R8G8B8A8_UNORM: return "RGBA8";
	case VK_FORMAT_B8G8R8A8_UNORM: return "BGRA8";
	case VK_FORMAT_D24_UNORM_S8_UINT: return "D24S8";
	default: return "unknown";
	}
}

// ---------------------------------------------------------------------------
// VBO queue helpers live in renderervk/vk_vbo.c, which is compiled into this
// module (src/CMakeLists.txt). It only needs the four hooks above plus the
// static world buffer; the module used to stub every VBO_* entry point because
// vk_vbo.c was excluded, which left static world geometry streamed per frame.
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// Module surface
// ---------------------------------------------------------------------------

/*
====================
renderer_backend_ready

Exported for the client's module probe (CL_PublishRendererModules). This
backend is still being brought up: the 2D/world draw path is implemented, but
nothing has been executed yet, so the menu must not offer it and GetRefAPI
(refuses below) keeps the client on Vulkan.
====================
*/
Q_EXPORT int renderer_backend_ready( void )
{
	// The backend is implemented: bloom, MSAA, flares, the program cache and both
	// lighting paths are wired, so the module advertises itself and the client
	// offers it next to Vulkan. The probe runs before ri is filled, so this must
	// not consult cvars; the renderer itself still decides at init time whether
	// the device can run it (GLES 3.2 context, framebuffer completeness) and falls
	// back to Vulkan through the client's reset-then-fatal path if it cannot.
	return 1;
}

/*
====================
GL3_BackendStatus

One line for the module's startup message and for gfxinfo-style diagnostics.
====================
*/
const char *GL3_BackendStatus( void )
{
	if ( !gl3_backend_ok )
		return "GLES 3.2 backend: not initialized";
	return "GLES 3.2 backend: initialized, draw path implemented, unverified";
}

// ---------------------------------------------------------------------------
// Flares (M5)
//
// The Vulkan backend tests visibility by rendering a one-pixel point into a
// storage buffer through the depth test and reading the flag back next frame
// (Vulkan has no depth readback). GLES 3.0 has occlusion queries, which are the
// same idea with the same one-frame delay: draw the test fragment at the
// flare's window position and depth inside a GL_ANY_SAMPLES_PASSED query; if
// the pixel passes the depth test, the flare is visible. Cost: one 1px draw and
// one query per flare per frame, plus a one-frame latency (identical to the
// Vulkan path and to the fade behaviour the flare code already implements).
// ---------------------------------------------------------------------------

void R_ClearFlares( void )
{
	int i;

	for ( i = 0; i < GL3_MAX_FLARES; i++ ) {
		if ( gl3_flares[i].query ) {
			qglDeleteQueries( 1, &gl3_flares[i].query );
		}
	}
	Com_Memset( gl3_flares, 0, sizeof( gl3_flares ) );
}

static gl3_flare_t *GL3_FindFlare( void *surface, int sceneNum, int portalView )
{
	int i;

	for ( i = 0; i < GL3_MAX_FLARES; i++ ) {
		if ( gl3_flares[i].used && gl3_flares[i].surface == surface &&
		     gl3_flares[i].frameSceneNum == sceneNum && gl3_flares[i].portalView == portalView )
			return &gl3_flares[i];
	}
	return NULL;
}

void RB_AddFlare( void *surface, int fogNum, vec3_t point, vec3_t color, vec3_t normal )
{
	gl3_flare_t *f;
	vec3_t local;
	float d = 1.0f;
	vec4_t eye, clip, normalized, window;
	int i;

	if ( normal && ( normal[0] || normal[1] || normal[2] ) ) {
		VectorSubtract( backEnd.viewParms.or.origin, point, local );
		VectorNormalizeFast( local );
		d = DotProduct( local, normal );
		if ( d < 0 )
			return;	// viewer is behind the flare
	}

	R_TransformModelToClip( point, backEnd.or.modelMatrix, backEnd.viewParms.projectionMatrix, eye, clip );

	for ( i = 0; i < 3; i++ ) {
		if ( clip[i] >= clip[3] || clip[i] <= -clip[3] )
			return;
	}

	R_TransformClipToWindow( clip, &backEnd.viewParms, normalized, window );

	if ( window[0] < 0 || window[0] >= backEnd.viewParms.viewportWidth ||
	     window[1] < 0 || window[1] >= backEnd.viewParms.viewportHeight )
		return;

	f = GL3_FindFlare( surface, backEnd.viewParms.frameSceneNum, backEnd.viewParms.portalView );
	if ( !f ) {
		for ( i = 0; i < GL3_MAX_FLARES; i++ ) {
			if ( !gl3_flares[i].used ) {
				f = &gl3_flares[i];
				Com_Memset( f, 0, sizeof( *f ) );
				f->used = qtrue;
				f->surface = surface;
				f->frameSceneNum = backEnd.viewParms.frameSceneNum;
				f->portalView = backEnd.viewParms.portalView;
				f->fadeTime = backEnd.refdef.time - 2000;
				break;
			}
		}
		if ( !f )
			return;
	}

	f->addedFrame = backEnd.viewParms.frameCount;
	f->fogNum = fogNum;
	VectorCopy( point, f->origin );
	VectorCopy( color, f->color );
	VectorScale( f->color, d, f->color );

	f->windowX = (float)backEnd.viewParms.viewportX + window[0];
	f->windowY = (float)backEnd.viewParms.viewportY + window[1];
	f->eyeZ = eye[2];
#ifdef USE_REVERSED_DEPTH
	f->drawZ = ( clip[2] + 0.20f ) / clip[3];
#else
	f->drawZ = ( clip[2] - 0.20f ) / clip[3];
#endif
}

// Render the flare quad itself: the Vulkan backend's size/intensity/fog maths,
// drawn through the usual 2D surface path in window coordinates.
static void GL3_RenderFlare( gl3_flare_t *f )
{
	float size, distance, intensity, factor;
	byte fogFactors[3] = { 255, 255, 255 };
	color4ub_t c;
	vec3_t color;

	if ( f->eyeZ > -1.0f )
		distance = 1.0f;
	else
		distance = -f->eyeZ;

	size = (float)backEnd.viewParms.viewportWidth * ( r_flareSize->value / 640.0f + 8.0f / distance );
	factor = distance + size * sqrt( r_flareCoeff->value );
	intensity = r_flareCoeff->value * size * size / ( factor * factor );
	VectorScale( f->color, f->drawIntensity * intensity, color );

	if ( tr.world && f->fogNum > 0 && f->fogNum < tr.world->numfogs ) {
		tess.numVertexes = 1;
		VectorCopy( f->origin, tess.xyz[0] );
		tess.fogNum = f->fogNum;
		RB_CalcModulateColorsByFog( fogFactors );
		if ( !( fogFactors[0] || fogFactors[1] || fogFactors[2] ) )
			return;
	}

	RB_BeginSurface( tr.flareShader, f->fogNum );
	c.rgba[0] = (byte)( color[0] * fogFactors[0] );
	c.rgba[1] = (byte)( color[1] * fogFactors[1] );
	c.rgba[2] = (byte)( color[2] * fogFactors[2] );
	c.rgba[3] = 255;
	RB_AddQuadStamp2( f->windowX - size, f->windowY - size, size * 2.0f, size * 2.0f, 0, 0, 1, 1, c );
	RB_EndSurface();
}

// Depth-visibility test for the next frame: one pixel at the flare's window
// position and depth, inside an occlusion query.
static void GL3_TestFlare( gl3_flare_t *f )
{
	float x, y, z;
	float verts[4][3];
	GLuint prevProgram;
	int x0, y0;

	GL3_EnsureFlareProgram();
	if ( !gl3_flare_prog || !gl3_flare_vbo || !f->query )
		return;

	// Window coordinates -> NDC. The 2D transform is y-down, so invert here.
	x = 2.0f * f->windowX / (float)gl3_width - 1.0f;
	y = 1.0f - 2.0f * f->windowY / (float)gl3_height;
	z = f->drawZ;
	x0 = (int)f->windowX;
	y0 = (int)f->windowY;
	(void)x0; (void)y0;

	verts[0][0] = x - 0.5f / (float)gl3_width;  verts[0][1] = y - 0.5f / (float)gl3_height; verts[0][2] = z;
	verts[1][0] = x + 0.5f / (float)gl3_width;  verts[1][1] = verts[0][1];                  verts[1][2] = z;
	verts[2][0] = verts[0][0];                  verts[2][1] = y + 0.5f / (float)gl3_height; verts[2][2] = z;
	verts[3][0] = verts[1][0];                  verts[3][1] = verts[2][1];                  verts[3][2] = z;

	qglBindVertexArray( gl3_vao );
	// This binds a buffer outside the geometry store; invalidate the bind cache
	// so the next draw re-binds its own store instead of trusting it.
	gl3_bound_vbo = 0;
	qglBindVertexArray( gl3_vao );
	qglBindBuffer( GL_ARRAY_BUFFER, gl3_flare_vbo );
	gl3_bound_vbo = gl3_flare_vbo;
	qglBufferData( GL_ARRAY_BUFFER, sizeof( verts ), verts, GL_STREAM_DRAW );
	qglEnableVertexAttribArray( 0 );
	qglVertexAttribPointer( 0, 3, GL_FLOAT, GL_FALSE, sizeof( verts[0] ), (const void *)0 );

	prevProgram = 0;
	GL3_UseProgram( gl3_flare_prog );
	if ( gl3_flare_mvp_loc >= 0 ) {
		float ident[16] = { 1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1 };
		qglUniformMatrix4fv( gl3_flare_mvp_loc, 1, GL_FALSE, ident );
	}

	qglEnable( GL_DEPTH_TEST );
	qglDepthMask( GL_FALSE );
	qglDepthFunc( GL_GEQUAL );
	qglDisable( GL_CULL_FACE );
	qglDisable( GL_BLEND );
	qglColorMask( GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE );

	qglBeginQuery( GL_ANY_SAMPLES_PASSED, f->query );
	qglDrawArrays( GL_TRIANGLE_STRIP, 0, 4 );
	qglEndQuery( GL_ANY_SAMPLES_PASSED );

	qglColorMask( GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE );
	qglDepthMask( GL_FALSE );
	GL3_UseProgram( prevProgram );
	gl3_bound_vbo = 0;	// the flare VBO is still bound; the next draw re-binds
	// The visibility pass wrote depth/cull/blend/colour-mask directly.
	GL3_InvalidateState();
	GL3_InvalidateTextures();
}

void RB_RenderFlares( void )
{
	gl3_flare_t *f;
	int i;
	GLboolean projection2D;

	if ( !r_flares->integer )
		return;
	if ( vk.renderPassIndex == RENDER_PASS_SCREENMAP || backEnd.isHyperspace )
		return;

	backEnd.currentEntity = &tr.worldEntity;
	backEnd.or = backEnd.viewParms.world;

	for ( i = 0; i < GL3_MAX_FLARES; i++ ) {
		f = &gl3_flares[i];
		if ( !f->used )
			continue;
		if ( f->frameSceneNum != backEnd.viewParms.frameSceneNum ||
		     f->portalView != backEnd.viewParms.portalView )
			continue;

		// Query result from the previous frame (one-frame delay, as Vulkan).
		if ( f->queryPending ) {
			GLuint samples = 0;
			qglGetQueryObjectuiv( f->query, GL_QUERY_RESULT, &samples );
			f->visible = samples ? qtrue : qfalse;
			f->queryPending = qfalse;
		}

		if ( f->visible ) {
			f->fadeTime = backEnd.refdef.time;
			f->drawIntensity = 1.0f;
		} else {
			f->drawIntensity = 1.0f - ( ( backEnd.refdef.time - f->fadeTime ) / 1000.0f ) * r_flareFade->value;
		}
		if ( f->drawIntensity < 0.0f )
			f->drawIntensity = 0.0f;
		else if ( f->drawIntensity > 1.0f )
			f->drawIntensity = 1.0f;

		projection2D = backEnd.projection2D;
		backEnd.projection2D = qtrue;
		// The flare quad is 2D (window pixels), so it needs the 2D ortho. That
		// must not clobber the matrix the rest of the view still needs: save it
		// and restore it with the projection mode it was built for.
		{
			float saved_mvp[16];
			qboolean saved_mode = gl3_mvp_projection2d;

			Com_Memcpy( saved_mvp, gl3_mvp, sizeof( saved_mvp ) );
			GL3_DefaultMVP( gl3_mvp );
			gl3_mvp_projection2d = qtrue;
			if ( f->drawIntensity > 0.0f )
				GL3_RenderFlare( f );
			Com_Memcpy( gl3_mvp, saved_mvp, sizeof( gl3_mvp ) );
			gl3_mvp_projection2d = saved_mode;
		}
		backEnd.projection2D = projection2D;

		GL3_TestFlare( f );
		f->queryPending = qtrue;
	}

	backEnd.projection2D = qfalse;
	// The flare quads ran through the 2D phase and left its target/state behind.
	GL3_InvalidateState();
	GL3_InvalidateTextures();
	GL3_InvalidateUniforms();
}

// ---------------------------------------------------------------------------
// Static world-geometry VBO cache: renderervk/vk_vbo.c (compiled into this
// module) owns R_BuildWorldVBO and the queue, and calls vk_alloc_vbo above.
// With r_vbo 0 (the GLES3 default until the device visual gate passes) the
// builder returns before allocating, the front end tessellates per frame, and
// the draw path is byte-identical to the streaming path.
// ---------------------------------------------------------------------------
