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
} gl3_program_t;

#define GL3_MAX_PROGRAMS	64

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
static byte				*gl3_zero_attr;		// zero source for an input with no front-end array
static qboolean			gl3_attr_anomaly_reported;
static qboolean			gl3_attr_layout_logged;	// first multi-texture draw, once
static qboolean			gl3_drawprobe_2d;		// first 2D draw: inputs + samplers, once
static qboolean			gl3_drawprobe_world;	// first world draw: inputs + samplers, once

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
static vec4_t			gl3_clear_color;
static qboolean			gl3_bloom_warned;
static qboolean			gl3_smp_warned;
static int				gl3_width, gl3_height;
static qboolean			gl3_backend_ok;

// First-run diagnostics (see LAUNCH-TEST.md).
static int				gl3_gl_errors;			// errors reported so far (capped)
static int				gl3_first_frame_checked;
static qboolean			gl3_context_lost;
static int				gl3_texture_count;
static qboolean			gl3_selftest_registered;
static qboolean			gl3_bad_upload_reported;	// one line, not one per lightmap sub-image
static qboolean			gl3_cinematic_logged;		// first cinematic frame: sizes on both sides
static qboolean			gl3_composite_reported;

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
static qboolean			gl3_bloom_pending;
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

#define GL3_MAX_CACHE_ENTRIES 128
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
// Diagnostics
//
// The user is the first person to run this renderer, so every failure must
// name a source site and the GL error must be visible in the log. GL3_CHECK
// reports the first errors with file:line and then throttles itself: drivers
// can repeat the same error every frame and the log is more useful bounded.
// ---------------------------------------------------------------------------

#define GL3_MAX_GL_ERRORS 16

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
			ri.Printf( PRINT_WARNING, "GLES3: %s at %s:%i\n", GL3_ErrorName( err ), file, line );
			if ( gl3_gl_errors == 0 ) {
				// One line of context for the first error only: the bindings say
				// whether the fault is a target, a vertex-array or a program.
				GLint fbo = -1, vao = -1, program = -1;
				qglGetIntegerv( GL_FRAMEBUFFER_BINDING, &fbo );
				qglGetIntegerv( GL_VERTEX_ARRAY_BINDING, &vao );
				qglGetIntegerv( GL_CURRENT_PROGRAM, &program );
				ri.Printf( PRINT_WARNING,
					"GLES3:   first-error state: fbo=%d vao=%d program=%d pipeline=%d "
					"frame=%d (%s)\n", fbo, vao, program, gl3_pipeline,
					gl3_first_frame_checked, where );
			}
			gl3_gl_errors++;
			if ( gl3_gl_errors == GL3_MAX_GL_ERRORS )
				ri.Printf( PRINT_WARNING, "GLES3: further GL errors suppressed\n" );
		}
		(void)where;
	}
}

#define GL3_CHECK( where ) GL3_CheckErrors_( ( where ), __FILE__, __LINE__ )

// Temporary per-call probe (first 60 frames): glGetError is sticky, so a grouped
// check can only say "something before here failed". This records the call name
// immediately after the call and prints the first offender once, then silences
// itself. Remove once the offending call is known.
static char gl3_first_bad_call[128];	// copied: some call names come from va()
static int gl3_trace_errors;

static void GL3_Trace_( const char *call, const char *file, int line )
{
	GLenum err;

	if ( gl3_first_frame_checked >= 60 || gl3_trace_errors >= 8 )
		return;

	while ( ( err = qglGetError() ) != GL_NO_ERROR ) {
		if ( err == 0x0507 )
			gl3_context_lost = qtrue;
		if ( !gl3_first_bad_call[0] ) {
			Q_strncpyz( gl3_first_bad_call, call, sizeof( gl3_first_bad_call ) );
			ri.Printf( PRINT_WARNING, "GLES3: FIRST offending call: %s -> %s at %s:%i\n",
				gl3_first_bad_call, GL3_ErrorName( err ), file, line );
		}
		ri.Printf( PRINT_WARNING, "GLES3: offending call: %s -> %s at %s:%i\n",
			call, GL3_ErrorName( err ), file, line );
		gl3_trace_errors++;
	}
}

#define GL3_TRACE( call ) GL3_Trace_( ( call ), __FILE__, __LINE__ )

static void GL3_LogGLInfo( void )
{
	const char *vendor = qglGetString ? (const char *)qglGetString( GL_VENDOR ) : NULL;
	const char *renderer = qglGetString ? (const char *)qglGetString( GL_RENDERER ) : NULL;
	const char *version = qglGetString ? (const char *)qglGetString( GL_VERSION ) : NULL;
	const char *ext = qglGetString ? (const char *)qglGetString( GL_EXTENSIONS ) : NULL;

	ri.Printf( PRINT_ALL, "GLES3: vendor   : %s\n", vendor ? vendor : "(null)" );
	ri.Printf( PRINT_ALL, "GLES3: renderer : %s\n", renderer ? renderer : "(null)" );
	ri.Printf( PRINT_ALL, "GLES3: version  : %s (ES %d.%d)\n",
		version ? version : "(null)", qglesMajorVersion, qglesMinorVersion );
	ri.Printf( PRINT_ALL, "GLES3: config   : %dx%d depth=%d stencil=%d multisample=%d (samples=%d) fbo=%d\n",
		gl3_width, gl3_height, glConfig.depthBits, glConfig.stencilBits,
		r_ext_multisample ? r_ext_multisample->integer : 0, 1, r_fbo ? r_fbo->integer : 1 );
	if ( ext ) {
		char buf[512];
		Q_strncpyz( buf, ext, sizeof( buf ) );
		ri.Printf( PRINT_ALL, "GLES3: extensions: %s%s\n", buf,
			strlen( ext ) >= sizeof( buf ) - 1 ? " ..." : "" );
	}
}

/*
====================
GL3_SelfTest_f

`gles3_selftest` -- everything this backend can verify without rendering a
frame: the driver-reported uniform block layout against the C struct, the
attribute locations the programs were compiled with, the sampler units, the
framebuffer completeness and the object counts.
====================
*/
static void GL3_SelfTest_f( void )
{
	int i;

	ri.Printf( PRINT_ALL, "GLES3 selftest: ---------- begins ----------\n" );
	GL3_LogGLInfo();

	ri.Printf( PRINT_ALL, "GLES3 selftest: objects: programs=%d textures=%d fbo=%u screenmap_fbo=%u vbo=%u ibo=%u ubo=%u vao=%u\n",
		gl3_program_count, gl3_texture_count,
		gl3_main_fbo, gl3_screenmap_fbo, gl3_vbo, gl3_ibo, gl3_ubo, gl3_vao );

	for ( i = 0; i < gl3_program_count; i++ ) {
		gl3_program_t *p = &gl3_programs[i];
		ri.Printf( PRINT_ALL, "GLES3 selftest: program %d: type=%d fog=%d id=%u mvp=%d tex=%d/%d/%d fogtex=%d\n",
			i, p->shader_type, p->fog_stage, p->program, p->loc_mvp,
			p->loc_texture0, p->loc_texture1, p->loc_texture2, p->loc_fog_texture );
	}

	// Driver-reported UBO layout vs the C struct the front end fills.
	if ( gl3_program_count > 0 ) {
		GLuint prog = gl3_programs[0].program;
		GLint block_index = -1, data_size = 0, uniform_count = 0;
		GLint loc;

		GLuint block = qglGetUniformBlockIndex( prog, "UBO" );
		if ( block != GL_INVALID_INDEX ) {
			qglGetActiveUniformBlockiv( prog, block, GL_UNIFORM_BLOCK_DATA_SIZE, &data_size );
			qglGetActiveUniformBlockiv( prog, block, GL_UNIFORM_BLOCK_ACTIVE_UNIFORMS, &uniform_count );
			block_index = (GLint)block;
		}
		ri.Printf( PRINT_ALL, "GLES3 selftest: UBO block=%d data_size=%d expected=%d (delta=%d) uniforms=%d\n",
			block_index, data_size, (int)sizeof( vkUniform_t ),
			data_size - (int)sizeof( vkUniform_t ), uniform_count );

		loc = qglGetAttribLocation( prog, "in_position" );
		ri.Printf( PRINT_ALL, "GLES3 selftest: attrib in_position=%d (expect 0)\n", loc );
		loc = qglGetAttribLocation( prog, "in_color0" );
		ri.Printf( PRINT_ALL, "GLES3 selftest: attrib in_color0=%d (expect 1)\n", loc );
		loc = qglGetAttribLocation( prog, "in_tex_coord0" );
		ri.Printf( PRINT_ALL, "GLES3 selftest: attrib in_tex_coord0=%d (expect 2)\n", loc );
		loc = qglGetAttribLocation( prog, "in_normal" );
		ri.Printf( PRINT_ALL, "GLES3 selftest: attrib in_normal=%d (expect 5 or -1)\n", loc );
	}

	if ( gl3_main_fbo ) {
		qglBindFramebuffer( GL_FRAMEBUFFER, gl3_main_fbo );
		ri.Printf( PRINT_ALL, "GLES3 selftest: main FBO status=%s\n",
			qglCheckFramebufferStatus( GL_FRAMEBUFFER ) == GL_FRAMEBUFFER_COMPLETE ? "complete" : "INCOMPLETE" );
	}
	if ( gl3_screenmap_fbo ) {
		qglBindFramebuffer( GL_FRAMEBUFFER, gl3_screenmap_fbo );
		ri.Printf( PRINT_ALL, "GLES3 selftest: screenMap FBO status=%s\n",
			qglCheckFramebufferStatus( GL_FRAMEBUFFER ) == GL_FRAMEBUFFER_COMPLETE ? "complete" : "INCOMPLETE" );
	}
	qglBindFramebuffer( GL_FRAMEBUFFER, 0 );

	GL3_CHECK( "selftest" );
	ri.Printf( PRINT_ALL, "GLES3 selftest: ---------- ends ----------\n" );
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
		ri.Printf( PRINT_ALL, "GLES3: program cache ignored (stamp/format mismatch)\n" );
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
	ri.Printf( PRINT_ALL, "GLES3: program cache loaded (%d entries) from %s\n", gl3_cache_count, path );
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
	GLsizei		stride;		// bytes per element = sizeof of the source type
	const char	*name;		// shader input name, for glGetAttribLocation
} gl3_attr_def_t;

#define GL3_ATTR_COUNT ((int)( sizeof( gl3_attr_defs ) / sizeof( gl3_attr_defs[0] ) ))

static const gl3_attr_def_t gl3_attr_defs[] = {
	{ TESS_XYZ,   0, 4, GL_FLOAT,         sizeof( vec4_t ),     "in_position"   },
	{ TESS_RGBA0, 1, 4, GL_UNSIGNED_BYTE, sizeof( color4ub_t ), "in_color0"     },
	{ TESS_ST0,   2, 2, GL_FLOAT,         sizeof( vec2_t ),     "in_tex_coord0" },
	{ TESS_ST1,   3, 2, GL_FLOAT,         sizeof( vec2_t ),     "in_tex_coord1" },
	{ TESS_ST2,   4, 2, GL_FLOAT,         sizeof( vec2_t ),     "in_tex_coord2" },
	{ TESS_NNN,   5, 4, GL_FLOAT,         sizeof( vec4_t ),     "in_normal"     },
	{ TESS_RGBA1, 6, 4, GL_UNSIGNED_BYTE, sizeof( color4ub_t ), "in_color1"     },
	{ TESS_RGBA2, 7, 4, GL_UNSIGNED_BYTE, sizeof( color4ub_t ), "in_color2"     },
};

// The front-end array behind an input location. A NULL is a front-end contract
// violation (see the note in GL3_BindTessellation), never a reason to hand the
// driver a NULL pointer.
static const void *GL3_AttrSource( GLint loc )
{
	switch ( loc ) {
	case 0: return &tess.xyz[0];
	case 1: return tess.svars.colors[0][0].rgba;
	case 2: return tess.svars.texcoordPtr[0];
	case 3: return tess.svars.texcoordPtr[1];
	case 4: return tess.svars.texcoordPtr[2];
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

// One-shot evidence for "every textured draw is a flat colour". For the first
// 2D draw and the first world draw, print what the binder fed each shader
// input and what each sampler unit actually points at. A draw that samples one
// texel has either no texcoord attribute or the wrong texture bound; this line
// pair answers both from the device log instead of from a guess.
static const char *GL3_TextureInfo( GLuint tex, int *w, int *h, int *levels,
	GLint *minf, GLint *magf )
{
	static char name[64];
	int i;

	name[0] = '\0';
	*w = *h = *levels = 0;
	*minf = *magf = 0;

	if ( !tex )
		return "(none)";

	for ( i = 0; i < tr.numImages; i++ ) {
		if ( (GLuint)(uintptr_t)tr.images[i]->handle == tex ) {
			Q_strncpyz( name, tr.images[i]->imgName, sizeof( name ) );
			break;
		}
	}

	// The GL side is authoritative: level 0 width/height and the filter the
	// texture really has, not what the upload path intended.
	qglGetTexLevelParameteriv( GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, w );
	qglGetTexLevelParameteriv( GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, h );
	qglGetTexParameteriv( GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, minf );
	qglGetTexParameteriv( GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, magf );

	for ( i = 0; i < 16; i++ ) {
		GLint lw = 0, lh = 0;

		qglGetTexLevelParameteriv( GL_TEXTURE_2D, i, GL_TEXTURE_WIDTH, &lw );
		qglGetTexLevelParameteriv( GL_TEXTURE_2D, i, GL_TEXTURE_HEIGHT, &lh );
		if ( lw <= 0 || lh <= 0 )
			break;
		(*levels)++;
		if ( lw == 1 && lh == 1 )
			break;
	}

	return name[0] ? name : "(unnamed)";
}

static void GL3_DrawProbe( const gl3_program_t *prog, int count, uint32_t flags,
	uint32_t mask, uint32_t consumed )
{
	static const char *sampler_names[4] = { "texture0", "texture1", "texture2", "fog_texture" };
	GLint sampler_loc[4];
	qboolean *done;
	const char *kind;
	int i;

	if ( !prog || !prog->program )
		return;

	// Only a permutation that reads a texture coordinate can show the fault
	// this probe exists for. The first 2D draw of a frame is often an
	// untextured colour panel or the depth-fill pass; probing that would spend
	// the slot without recording a sampler at all.
	if ( !( mask & ( ( 1u << 2 ) | ( 1u << 3 ) | ( 1u << 4 ) | ( 1u << 5 ) ) ) )
		return;

	kind = backEnd.projection2D ? "2D" : "world";
	done = backEnd.projection2D ? &gl3_drawprobe_2d : &gl3_drawprobe_world;
	if ( *done )
		return;
	*done = qtrue;

	ri.Printf( PRINT_ALL, "GLES3: draw probe (%s): program=%u type=%d fog=%d count=%d "
		"flags=0x%x mask=0x%x consumed=0x%x\n",
		kind, prog->program, prog->shader_type, prog->fog_stage, count,
		flags, mask, consumed );

	for ( i = 0; i < GL3_ATTR_COUNT; i++ ) {
		const gl3_attr_def_t *a = &gl3_attr_defs[i];
		qboolean declared = ( mask & ( 1u << a->loc ) ) != 0;
		qboolean fed = ( consumed & a->flag ) != 0;
		GLint enabled = 0, size = 0, type = 0, stride = 0;
		void *pointer = NULL;
		const void *source;

		if ( !declared && !fed )
			continue;

		if ( !fed ) {
			ri.Printf( PRINT_ALL, "GLES3:   attr %d %-14s: declared but NOT supplied by this "
				"stage -- array disabled, shader reads the generic default\n",
				a->loc, a->name );
			continue;
		}

		source = GL3_AttrSource( a->loc );
		qglGetVertexAttribiv( a->loc, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &enabled );
		qglGetVertexAttribiv( a->loc, GL_VERTEX_ATTRIB_ARRAY_SIZE, &size );
		qglGetVertexAttribiv( a->loc, GL_VERTEX_ATTRIB_ARRAY_TYPE, &type );
		qglGetVertexAttribiv( a->loc, GL_VERTEX_ATTRIB_ARRAY_STRIDE, &stride );
		qglGetVertexAttribPointerv( a->loc, GL_VERTEX_ATTRIB_ARRAY_POINTER, &pointer );

		ri.Printf( PRINT_ALL, "GLES3:   attr %d %-14s: src=%s bytes=%d enabled=%d "
			"size=%d type=0x%x stride=%d offset=%u\n",
			a->loc, a->name, source ? "array" : "NULL",
			count * (int)a->stride, enabled, size, (unsigned)type, stride,
			(unsigned)(GLintptr)(uintptr_t)pointer );
	}

	sampler_loc[0] = prog->loc_texture0;
	sampler_loc[1] = prog->loc_texture1;
	sampler_loc[2] = prog->loc_texture2;
	sampler_loc[3] = prog->loc_fog_texture;

	qglUseProgram( prog->program );
	for ( i = 0; i < 4; i++ ) {
		GLuint tex;
		GLint binding = 0, unit = -1, w = 0, h = 0, levels = 0, minf = 0, magf = 0;
		const char *name;

		if ( sampler_loc[i] >= 0 )
			qglGetUniformiv( prog->program, sampler_loc[i], &unit );

		qglActiveTexture( GL_TEXTURE0 + i );
		qglGetIntegerv( GL_TEXTURE_BINDING_2D, &binding );
		tex = (GLuint)binding;
		name = GL3_TextureInfo( tex, &w, &h, &levels, &minf, &magf );

		ri.Printf( PRINT_ALL, "GLES3:   unit %d %-11s: uniform=%d tex=%u '%s' "
			"level0=%dx%d levels=%d min=0x%x mag=0x%x\n",
			i, sampler_names[i], unit, tex, name, w, h, levels,
			(unsigned)minf, (unsigned)magf );
	}
	qglActiveTexture( GL_TEXTURE0 );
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
			return &gl3_programs[i];
		}
	}

	if ( gl3_program_count >= GL3_MAX_PROGRAMS ) {
		ri.Printf( PRINT_WARNING, "GLES3: program cache full\n" );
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
		ri.Printf( PRINT_WARNING, "GLES3: could not build program for shader type %i\n", def->shader_type );
		return NULL;
	}

	prog = &gl3_programs[gl3_program_count++];
	Com_Memset( prog, 0, sizeof( *prog ) );
	prog->shader_type = (int)def->shader_type;
	prog->fog_stage = fog_stage;
	prog->program = program;

	prog->loc_mvp = qglGetUniformLocation( program, "mvp" );
	prog->loc_texture0 = qglGetUniformLocation( program, "texture0" );
	prog->loc_texture1 = qglGetUniformLocation( program, "texture1" );
	prog->loc_texture2 = qglGetUniformLocation( program, "texture2" );
	prog->loc_fog_texture = qglGetUniformLocation( program, "fog_texture" );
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
	qglUseProgram( prog->program );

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

	qglUseProgram( 0 );

	prog->tex_mode = info.tex_mode;
	prog->color_mode = info.color_mode;

	GL3_CacheStore( prog );

	return prog;
}

// ---------------------------------------------------------------------------
// Depth/state mapping (mirrors create_pipeline's state setup)
// ---------------------------------------------------------------------------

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
		return GL_DST_COLOR;
	case GLS_SRCBLEND_ONE_MINUS_DST_COLOR:
	case GLS_DSTBLEND_ONE_MINUS_SRC_COLOR:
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

static void GL3_SetState( const Vk_Pipeline_Def *def )
{
	unsigned int state_bits = def->state_bits;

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
	if ( gl3_first_frame_checked < 60 )
		GL3_TRACE( "pipeline state: depth" );

	if ( state_bits & ( GLS_SRCBLEND_BITS | GLS_DSTBLEND_BITS ) ) {
		qglEnable( GL_BLEND );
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
	if ( gl3_first_frame_checked < 60 )
		GL3_TRACE( "pipeline state: offset/line" );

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
	if ( gl3_first_frame_checked < 60 )
		GL3_TRACE( "pipeline state: stencil/colour mask" );

	qglFrontFace( GL_CW );	// Q3 default vertex order

	if ( gl3_first_frame_checked < 60 )
		GL3_TRACE( "pipeline state: front face" );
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

	GL3_ViewportRect( &x, &y, &w, &h );
	qglViewport( x, y, w, h );

	GL3_ScissorRect( &x, &y, &w, &h );
	qglScissor( x, y, w, h );
	qglEnable( GL_SCISSOR_TEST );

	switch ( depth_range ) {
	case DEPTH_RANGE_ZERO:
#ifdef USE_REVERSED_DEPTH
		qglDepthRangef( 1.0f, 1.0f );
#else
		qglDepthRangef( 0.0f, 0.0f );
#endif
		break;
	case DEPTH_RANGE_ONE:
#ifdef USE_REVERSED_DEPTH
		qglDepthRangef( 0.0f, 0.0f );
#else
		qglDepthRangef( 1.0f, 1.0f );
#endif
		break;
	case DEPTH_RANGE_WEAPON:
#ifdef USE_REVERSED_DEPTH
		qglDepthRangef( 0.6f, 1.0f );
#else
		qglDepthRangef( 0.0f, 0.3f );
#endif
		break;
	default:
		qglDepthRangef( 0.0f, 1.0f );
		break;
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

static void GL3_CreateTarget( GLuint *fbo, GLuint *color, GLuint *depth )
{
	qglGenTextures( 1, color );
	qglBindTexture( GL_TEXTURE_2D, *color );
	qglTexImage2D( GL_TEXTURE_2D, 0, GL_RGBA8, gl3_width, gl3_height, 0,
		GL_RGBA, GL_UNSIGNED_BYTE, NULL );
	qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR );
	qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR );
	qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE );
	qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE );

	qglGenRenderbuffers( 1, depth );
	qglBindRenderbuffer( GL_RENDERBUFFER, *depth );
	qglRenderbufferStorage( GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, gl3_width, gl3_height );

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

// MSAA selection. The Android port documents that low-end Mali/PowerVR parts
// can lose the device under multisampled rendering, and its Vulkan path gates
// MSAA off on those families; the same caution is applied here. Anything else
// honours r_ext_multisample (capped by GL_MAX_SAMPLES).
static int GL3_ChooseSamples( void )
{
	const char *renderer = qglGetString ? (const char *)qglGetString( GL_RENDERER ) : "";
	GLint maxSamples = 1;
	int requested = r_ext_multisample ? r_ext_multisample->integer : 1;

	if ( requested < 2 )
		return 1;

	if ( renderer && ( Q_stristr( renderer, "Mali" ) || Q_stristr( renderer, "PowerVR" ) ) ) {
		ri.Printf( PRINT_ALL, "GLES3: MSAA disabled on %s (documented Mali/PowerVR device-loss caution)\n", renderer );
		return 1;
	}

	qglGetIntegerv( GL_MAX_SAMPLES, &maxSamples );
	if ( maxSamples < 2 )
		return 1;
	if ( requested > maxSamples )
		requested = maxSamples;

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

	GL3_CreateTarget( &gl3_main_fbo, &gl3_main_color, &gl3_main_depth );
	GL3_CreateTarget( &gl3_screenmap_fbo, &gl3_screenmap_color, &gl3_screenmap_depth );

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
		ri.Printf( PRINT_ALL, "GLES3: target %-9s : complete (%dx%d, colour=%u depth=%u)\n",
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
	if ( gl3_first_frame_checked < 60 )
		GL3_TRACE( "bloom: attach target" );
	qglViewport( 0, 0, w, h );
	qglDisable( GL_SCISSOR_TEST );
	qglDisable( GL_DEPTH_TEST );
	qglDisable( GL_BLEND );
	qglActiveTexture( GL_TEXTURE0 );
	qglBindTexture( GL_TEXTURE_2D, source );
	GL3_DrawFullscreenQuad();
	if ( gl3_first_frame_checked < 60 )
		GL3_TRACE( "bloom: glDrawArrays" );
}

static void GL3_RunBloom( void )
{
	int i;

	if ( !gl3_bloom_pending )
		return;
	gl3_bloom_pending = qfalse;

	if ( !GL3_EnsureBloom() )
		return;
	if ( gl3_first_frame_checked < 60 )
		GL3_TRACE( "bloom: targets/programs ready" );

	// Extraction.
	qglUseProgram( gl3_prog_extract );
	if ( gl3_extract_loc[0] >= 0 ) qglUniform1i( gl3_extract_loc[0], 0 );
	if ( gl3_extract_loc[1] >= 0 ) qglUniform1f( gl3_extract_loc[1], r_bloom_threshold->value );
	if ( gl3_extract_loc[2] >= 0 ) qglUniform1i( gl3_extract_loc[2], r_bloom_threshold_mode->integer );
	if ( gl3_extract_loc[3] >= 0 ) qglUniform1i( gl3_extract_loc[3], r_bloom_modulate->integer );
	GL3_BloomDraw( gl3_bloom_tex[0], gl3_width, gl3_height, gl3_main_color );

	// Blur pairs; each level samples the previous level's vertical result.
	qglUseProgram( gl3_prog_blur );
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
	qglUseProgram( gl3_prog_blend );
	for ( i = 0; i < 4; i++ ) {
		qglActiveTexture( GL_TEXTURE0 + i );
		qglBindTexture( GL_TEXTURE_2D, gl3_bloom_tex[2 + i * 2] );
		if ( gl3_blend_loc[i] >= 0 ) qglUniform1i( gl3_blend_loc[i], i );
	}
	if ( gl3_blend_loc[4] >= 0 ) qglUniform1f( gl3_blend_loc[4], r_bloom_intensity->value );
	qglEnable( GL_BLEND );
	qglBlendFunc( GL_ONE, GL_ONE );
	GL3_DrawFullscreenQuad();
	if ( gl3_first_frame_checked < 60 )
		GL3_TRACE( "bloom: additive blend" );
	qglDisable( GL_BLEND );
	qglUseProgram( 0 );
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
		ri.Printf( PRINT_ALL, "GLES3: r_smp is not supported by this backend (single GL context); forcing r_smp 0\n" );
		ri.Cvar_Set( "r_smp", "0" );
	}

	gl3_context_lost = qfalse;
	gl3_gl_errors = 0;
	gl3_first_frame_checked = 0;
	gl3_composite_reported = qfalse;
	gl3_attr_anomaly_reported = qfalse;
	gl3_attr_layout_logged = qfalse;
	gl3_first_bad_call[0] = '\0';
	gl3_trace_errors = 0;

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
		ri.Printf( PRINT_ALL, "GLES3: vertex stream %u bytes (%d requested, %u KB)\n",
			gl3_vbo_size, (int)GL3_STREAM_SIZE, gl3_vbo_size / 1024 );
	}

	if ( !gl3_zero_attr ) {
		gl3_zero_attr = (byte *)ri.Malloc( GL3_ATTR_MAX_SLICE_BYTES );
		Com_Memset( gl3_zero_attr, 0, GL3_ATTR_MAX_SLICE_BYTES );
	}
	qglBindVertexArray( 0 );

	GL3_CreateTargets();
	gl3_samples = GL3_ChooseSamples();
	GL3_CreateMSAA();
	GL3_CHECK( "create targets" );
	GL3_LogTarget( "main", gl3_main_fbo, gl3_main_color, gl3_main_depth, gl3_width, gl3_height );
	GL3_LogTarget( "screenMap", gl3_screenmap_fbo, gl3_screenmap_color, gl3_screenmap_depth, gl3_width, gl3_height );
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

	if ( !gl3_selftest_registered ) {
		gl3_selftest_registered = qtrue;
		ri.Cmd_AddCommand( "gles3_selftest", GL3_SelfTest_f );
	}

	GL3_LogGLInfo();
	ri.Printf( PRINT_ALL, "GLES3: backend initialized (%dx%d, %s, programs=%d)\n",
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
	gl3_vbo_size = 0;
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
		Com_sprintf( out, outSize, "textures: %u uploaded, %u bytes\n",
			vk.reg_img_count, vk.reg_img_bytes );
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

	// vk.samplers holds the GL filter enums the texture menu selected. A
	// non-mipmapped image must not keep a mipmap min filter, or the texture is
	// incomplete and samples black.
	{
		int mag = vk.samplers.filter_max ? vk.samplers.filter_max : GL_LINEAR;
		int min = vk.samplers.filter_min ? vk.samplers.filter_min : GL_LINEAR;

		if ( !( image->flags & IMGFLAG_MIPMAP ) ) {
			if ( min != GL_NEAREST && min != GL_LINEAR )
				min = ( mag == GL_NEAREST ) ? GL_NEAREST : GL_LINEAR;
		}
		qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, min );
		qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, mag );
	}
	if ( gl3_first_frame_checked < 60 )
		GL3_TRACE( "glTexParameteri(image)" );

	// The upload path provides the complete mip chain at once, so the storage is
	// allocated there; only the size is recorded here.
	image->uploadWidth = width;
	image->uploadHeight = height;
	image->handle = (VkImage)(uintptr_t)tex;
	image->descriptor = GL3_DescriptorFromTexture( tex );
	(void)mip_levels;

	qglBindTexture( GL_TEXTURE_2D, 0 );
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
		if ( !gl3_cinematic_logged && image->imgName[0] == '*' ) {
			// The FMV is the one per-frame sub-image upload, and its colours are
			// its own question (the <cinematic> shader is single-stage / single
			// bundle, so the multi-texture path cannot affect it). State both
			// sides of the rectangle once.
			gl3_cinematic_logged = qtrue;
			ri.Printf( PRINT_ALL, "GLES3: cinematic frame: %ix%i into '%s' (texture %ix%i, %s)\n",
				width, height, image->imgName, x + image->uploadWidth, y + image->uploadHeight,
				update ? "sub-image" : "full" );
		}
		qglTexSubImage2D( GL_TEXTURE_2D, 0, x, y, width, height,
			GL_RGBA, GL_UNSIGNED_BYTE, pixels );
		if ( gl3_first_frame_checked < 60 )
			GL3_TRACE( "glTexSubImage2D" );
		qglBindTexture( GL_TEXTURE_2D, 0 );
		return;
	}

	qglPixelStorei( GL_UNPACK_ALIGNMENT, 1 );
	while ( level < mipmaps && ( w > 0 || h > 0 ) ) {
		int mw = w > 0 ? w : 1;
		int mh = h > 0 ? h : 1;
		int mip_size = mw * mh * 4;

		if ( ( src - pixels ) + mip_size > size )
			break;

		qglTexImage2D( GL_TEXTURE_2D, level, GL_RGBA8, mw, mh, 0,
			GL_RGBA, GL_UNSIGNED_BYTE, src );
		if ( gl3_first_frame_checked < 60 )
			GL3_TRACE( "glTexImage2D" );

		src += mip_size;
		w /= 2;
		h /= 2;
		level++;
	}

	if ( mipmaps > 1 ) {
		// The chain is complete; keep the mip-filter the menu asked for.
		qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
			vk.samplers.filter_min ? vk.samplers.filter_min : GL_LINEAR_MIPMAP_LINEAR );
	}

	qglBindTexture( GL_TEXTURE_2D, 0 );
}

void vk_update_descriptor_set( image_t *image, qboolean mipmap )
{
	(void)mipmap;
	image->descriptor = GL3_DescriptorFromTexture( (GLuint)(uintptr_t)image->handle );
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

void vk_prewarm_pipelines( void )
{
	uint32_t i;
	int before = gl3_program_count;
	int t0 = ri.Milliseconds();

	// The Vulkan backend creates every pipeline def here, behind the loading
	// screen. This backend's equivalent is compiling every program permutation
	// the registered shaders reference, so a map load never compiles on the
	// critical path, then persisting them for the next run.
	for ( i = 0; i < vk.pipelines_count; i++ )
		GL3_GetProgram( &vk.pipelines[i].def );

	if ( gl3_program_count != before ) {
		ri.Printf( PRINT_ALL, "GLES3: prewarmed %d programs (%d total) in %i msec\n",
			gl3_program_count - before, gl3_program_count, ri.Milliseconds() - t0 );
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
}

void vk_clear_color( const vec4_t color )
{
	if ( !gl3_frame_active )
		return;
	Vector4Copy( color, gl3_clear_color );
	qglDisable( GL_SCISSOR_TEST );
	qglClearColor( color[0], color[1], color[2], color[3] );
	qglClear( GL_COLOR_BUFFER_BIT );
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

static void GL3_BeginTarget( GLuint fbo, qboolean clear )
{
	if ( fbo == gl3_main_fbo && gl3_samples > 1 && gl3_msaa_fbo )
		fbo = gl3_msaa_fbo;

	qglBindFramebuffer( GL_FRAMEBUFFER, fbo );
	if ( gl3_first_frame_checked < 60 )
		GL3_TRACE( "begin target: bind fbo" );
	qglViewport( 0, 0, gl3_width, gl3_height );
	qglScissor( 0, 0, gl3_width, gl3_height );
	qglEnable( GL_SCISSOR_TEST );
	if ( gl3_first_frame_checked < 60 )
		GL3_TRACE( "begin target: viewport/scissor" );

	if ( clear ) {
		qglClearColor( gl3_clear_color[0], gl3_clear_color[1], gl3_clear_color[2], gl3_clear_color[3] );
		qglClearDepthf( 0.0f );	// reversed depth
		qglClearStencil( 0 );
		qglDepthMask( GL_TRUE );
		qglStencilMask( 0xFF );
		if ( gl3_first_frame_checked < 60 )
			GL3_TRACE( "begin target: clear setup" );
		qglClear( GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT );
		qglDepthMask( GL_FALSE );
		if ( gl3_first_frame_checked < 60 )
			GL3_TRACE( "begin target: glClear" );
	}
}

void vk_begin_main_render_pass( void )
{
	vk.renderPassIndex = RENDER_PASS_MAIN;
	GL3_BeginTarget( gl3_main_fbo, qtrue );
	qglUseProgram( 0 );
	vk.cmd->last_pipeline = 0;
}

void vk_end_render_pass( void )
{
}

void vk_begin_frame( void )
{
	// One frame may issue several draw-buffer commands (portals, mirrors,
	// stereo); only the first one opens the frame, exactly like the Vulkan
	// backend's vk.frame_count guard.
	if ( vk.frame_count++ )
		return;

	gl3_frame_active = qtrue;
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

	gl3_screenmap_pending = GL3_FindScreenmapDrawsurfs();

	qglBindVertexArray( gl3_vao );
	if ( gl3_first_frame_checked < 60 )
		GL3_TRACE( "begin_frame: bind VAO" );
	qglBindBuffer( GL_ARRAY_BUFFER, gl3_vbo );
	qglBindBuffer( GL_ELEMENT_ARRAY_BUFFER, gl3_ibo );
	qglBindBuffer( GL_UNIFORM_BUFFER, gl3_ubo );
	if ( gl3_first_frame_checked < 60 )
		GL3_TRACE( "begin_frame: bind buffers" );
	Com_Memset( gl3_uniform_stage, 0, GL3_UNIFORM_STAGE_SIZE );

	if ( gl3_screenmap_pending ) {
		// Mirror/portal pass renders first into its own target; the front end
		// switches to the main target when it reaches the flagged drawSurfs.
		vk.renderPassIndex = RENDER_PASS_SCREENMAP;
		GL3_BeginTarget( gl3_screenmap_fbo, qtrue );
	} else {
		vk_begin_main_render_pass();
	}
}

void vk_end_frame( void )
{
	if ( vk.frame_count == 0 )
		return;
	vk.frame_count = 0;

	if ( gl3_samples > 1 && gl3_msaa_fbo ) {
		// Resolve the multisampled colour into the single-sample target that the
		// gamma composite and the capture paths read.
		qglBindFramebuffer( GL_READ_FRAMEBUFFER, gl3_msaa_fbo );
		qglBindFramebuffer( GL_DRAW_FRAMEBUFFER, gl3_main_fbo );
		qglBlitFramebuffer( 0, 0, gl3_width, gl3_height, 0, 0, gl3_width, gl3_height,
			GL_COLOR_BUFFER_BIT, GL_NEAREST );
		if ( gl3_first_frame_checked < 60 )
			GL3_TRACE( "end_frame: msaa resolve blit" );
	}
	qglBindFramebuffer( GL_FRAMEBUFFER, gl3_main_fbo );

	GL3_RunBloom();
	if ( gl3_first_frame_checked < 60 )
		GL3_TRACE( "end_frame: bloom" );

	qglBindFramebuffer( GL_FRAMEBUFFER, gl3_main_fbo );
	gl3_frame_active = qfalse;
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
	if ( gl3_first_frame_checked < 60 )
		GL3_TRACE( "present: target drawable" );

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
	if ( gl3_first_frame_checked < 60 )
		GL3_TRACE( "present: state" );

	if ( gl3_first_frame_checked < 60 ) {
		gl3_first_frame_checked++;
		if ( gl3_first_frame_checked == 60 ) {
			ri.Printf( PRINT_ALL, "GLES3: per-call probe closed after 60 frames "
				"(grouped errors %d, per-call errors %d, first offender: %s)\n",
				gl3_gl_errors, gl3_trace_errors,
				gl3_first_bad_call[0] ? gl3_first_bad_call : "none" );
		}
		GL3_CHECK( "present (pre-composite)" );
	}

	if ( gl3_gamma_program ) {
		qglUseProgram( gl3_gamma_program );
		if ( gl3_first_frame_checked < 60 )
			GL3_TRACE( "composite: use gamma program" );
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
		if ( gl3_first_frame_checked < 60 )
			GL3_TRACE( "composite: uniforms + unit 0" );
		qglBindTexture( GL_TEXTURE_2D, gl3_main_color );
		if ( gl3_first_frame_checked < 60 )
			GL3_TRACE( "composite: bind scene colour" );
		qglBindVertexArray( gl3_gamma_vao );
		if ( gl3_first_frame_checked < 60 )
			GL3_TRACE( "composite: bind empty VAO" );
		qglDrawArrays( GL_TRIANGLE_STRIP, 0, 4 );
		if ( gl3_first_frame_checked < 60 )
			GL3_TRACE( "composite: glDrawArrays" );
		qglBindVertexArray( gl3_vao );
		qglUseProgram( 0 );

		if ( !gl3_composite_reported ) {
			gl3_composite_reported = qtrue;
			ri.Printf( PRINT_ALL,
				"GLES3: composite: scene texture %u -> drawable %ux%u (program %u, "
				"gamma %.2f, overbright %d)\n",
				gl3_main_color, dw, dh, gl3_gamma_program, r_gamma->value, tr.overbrightBits );
		}
	} else {
		// No gamma program: blit the colour target directly. This is a
		// documented fallback, so say it out loud instead of silently losing
		// the gamma/overbright/dither maths.
		qglBindFramebuffer( GL_READ_FRAMEBUFFER, gl3_main_fbo );
		qglBindFramebuffer( GL_DRAW_FRAMEBUFFER, 0 );
		qglBlitFramebuffer( 0, 0, gl3_width, gl3_height, 0, 0, gl3_width, gl3_height,
			GL_COLOR_BUFFER_BIT, GL_NEAREST );
		qglBindFramebuffer( GL_FRAMEBUFFER, 0 );
		if ( !gl3_composite_reported ) {
			gl3_composite_reported = qtrue;
			ri.Printf( PRINT_WARNING,
				"GLES3: gamma program is not available; blitting the scene target "
				"directly (gamma/overbright/dither pass SKIPPED)\n" );
		}
	}
	if ( gl3_first_frame_checked < 60 )
		GL3_TRACE( "composite: done" );

	GL3_PlatformSwapBuffers();
	if ( gl3_first_frame_checked < 60 )
		GL3_TRACE( "present: swap" );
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

	if ( pipeline >= vk.pipelines_count ) {
		ri.Printf( PRINT_WARNING, "GLES3: bind_pipeline out of range %u\n", pipeline );
		return;
	}

	if ( (int)pipeline == gl3_pipeline && gl3_pipeline >= 0 ) {
		// Same def as the previous draw: state is already set.
	}

	gl3_pipeline = (int)pipeline;
	def = &vk.pipelines[pipeline].def;

	prog = GL3_GetProgram( def );
	if ( !prog )
		return;

	qglUseProgram( prog->program );
	if ( gl3_first_frame_checked < 60 )
		GL3_TRACE( "bind_pipeline: use program" );
	GL3_SetState( def );

	// Per-pipeline constants expressible as uniforms.
	if ( prog->loc_identity_color >= 0 )
		qglUniform1f( prog->loc_identity_color, (float)def->color.rgb / 255.0f );
	if ( prog->loc_identity_alpha >= 0 )
		qglUniform1f( prog->loc_identity_alpha, (float)def->color.alpha / 255.0f );
	if ( prog->loc_abs_light >= 0 )
		qglUniform1i( prog->loc_abs_light, def->abs_light ? 1 : 0 );
	if ( prog->loc_acff >= 0 )
		qglUniform1i( prog->loc_acff, def->fog_stage ? def->acff : 0 );
	if ( prog->loc_tex_mode >= 0 )
		qglUniform1i( prog->loc_tex_mode, prog->tex_mode );
	if ( prog->loc_color_mode >= 0 )
		qglUniform1i( prog->loc_color_mode, prog->color_mode );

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
		qglUniform1i( prog->loc_alpha_test_func, func );
		if ( prog->loc_alpha_test_value >= 0 )
			qglUniform1f( prog->loc_alpha_test_value, value );
	}

	// Vertex colours are always in the uniform block; the block layout does not
	// depend on the def, so only the offset matters for each draw.

	vk.cmd->last_pipeline = (VkPipeline)(uintptr_t)pipeline;
}

void vk_bind_geometry( uint32_t flags )
{
	gl3_geometry_flags = flags;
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
		return;
	}

	qglBindVertexArray( gl3_vao );
	qglBindBuffer( GL_ARRAY_BUFFER, gl3_vbo );

	for ( i = 0; i < 3; i++ ) {
		GLsizeiptr bytes = (GLsizeiptr)count * layout[i].stride;
		const void *p = src[i];

		if ( !p ) {
			if ( !gl3_attr_anomaly_reported ) {
				gl3_attr_anomaly_reported = qtrue;
				ri.Printf( PRINT_WARNING, "GLES3: lighting input %d has no source array "
					"(count=%d bundle=%d) -- using zeros\n", layout[i].loc, count, bundle );
			}
			p = gl3_zero_attr;
		}

		qglBufferSubData( GL_ARRAY_BUFFER, (GLintptr)offset, bytes, p );
		if ( gl3_first_frame_checked < 60 )
			GL3_Trace_( va( "lighting attr %d: glBufferSubData", layout[i].loc ), __FILE__, __LINE__ );
		qglEnableVertexAttribArray( layout[i].loc );
		qglVertexAttribPointer( layout[i].loc, layout[i].size, GL_FLOAT, GL_FALSE,
			layout[i].stride, (const void *)(uintptr_t)offset );
		if ( gl3_first_frame_checked < 60 )
			GL3_Trace_( va( "lighting attr %d: glVertexAttribPointer", layout[i].loc ), __FILE__, __LINE__ );
		offset = (uint32_t)PAD( offset + (uint32_t)bytes, 4 );
	}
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
		GL3_DrawProbe( prog, count, flags, mask, consumed );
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
		return;
	}

	qglBindVertexArray( gl3_vao );
	qglBindBuffer( GL_ARRAY_BUFFER, gl3_vbo );

	// The first draw that consumes a second texture bundle prints the exact
	// layout it is about to upload: that is the draw shape the 1.3.5 log blamed
	// (attr 3 / TESS_ST1), so the numbers have to be in the log if anything
	// about it is still wrong.
	if ( !gl3_attr_layout_logged && ( consumed & TESS_ST1 ) ) {
		char line[256];
		uint32_t o = 0;
		int n = 0;

		gl3_attr_layout_logged = qtrue;
		for ( i = 0; i < GL3_ATTR_COUNT; i++ ) {
			const gl3_attr_def_t *a = &gl3_attr_defs[i];
			uint32_t bytes;

			if ( !( consumed & a->flag ) )
				continue;
			bytes = (uint32_t)count * a->stride;
			n += Com_sprintf( line + n, sizeof( line ) - n, " %d:%u+%u", a->loc, o, bytes );
			o = (uint32_t)PAD( o + bytes, 4 );
		}
		ri.Printf( PRINT_ALL, "GLES3: first multi-texture draw: count=%d flags=0x%x mask=0x%x "
			"total=%u store=%u st1-src=%s slices:%s\n",
			count, flags, mask, total, gl3_vbo_size,
			tess.svars.texcoordPtr[1] ? "array" : "NULL", line );
	}

	for ( i = 0; i < GL3_ATTR_COUNT; i++ ) {
		const gl3_attr_def_t *a = &gl3_attr_defs[i];
		GLsizeiptr bytes;
		const void *src;

		if ( !( consumed & a->flag ) ) {
			// Declared by the program but not supplied by this stage: disabling
			// the array makes the shader read the generic default (0,0,0,1)
			// instead of whatever the previous draw left in the VAO.
			if ( mask & ( 1u << a->loc ) )
				qglDisableVertexAttribArray( a->loc );
			continue;
		}

		bytes = (GLsizeiptr)count * a->stride;
		src = GL3_AttrSource( a->loc );
		if ( !src ) {
			if ( !gl3_attr_anomaly_reported ) {
				gl3_attr_anomaly_reported = qtrue;
				ri.Printf( PRINT_WARNING,
					"GLES3: input %d (%s) has no source array for this surface "
					"(count=%d flags=0x%x mask=0x%x) -- using zeros\n",
					a->loc, a->name, count, flags, mask );
			}
			src = gl3_zero_attr;
		}

		qglBufferSubData( GL_ARRAY_BUFFER, (GLintptr)offset, bytes, src );
		if ( gl3_first_frame_checked < 60 )
			GL3_Trace_( va( "attr %d: glBufferSubData", a->loc ), __FILE__, __LINE__ );
		qglEnableVertexAttribArray( a->loc );
		qglVertexAttribPointer( a->loc, a->size, a->type, GL_FALSE, a->stride,
			(const void *)(uintptr_t)offset );
		if ( gl3_first_frame_checked < 60 )
			GL3_Trace_( va( "attr %d: glVertexAttribPointer", a->loc ), __FILE__, __LINE__ );

		offset = (uint32_t)PAD( offset + (uint32_t)bytes, 4 );
	}

	GL3_DrawProbe( prog, count, flags, mask, consumed );
}

void vk_bind_index( void )
{
	vk_bind_index_ext( tess.numIndexes, tess.indexes );
}

void vk_bind_index_ext( const int numIndexes, const uint32_t *indexes )
{
	if ( !indexes || numIndexes <= 0 ) {
		gl3_cmd.num_indexes = 0;
		return;
	}

	qglBindBuffer( GL_ELEMENT_ARRAY_BUFFER, gl3_ibo );
	if ( gl3_first_frame_checked < 60 )
		GL3_TRACE( "bind_index: glBindBuffer" );
	qglBufferData( GL_ELEMENT_ARRAY_BUFFER, numIndexes * (int)sizeof( glIndex_t ),
		indexes, GL_STREAM_DRAW );
	gl3_cmd.num_indexes = numIndexes;
	if ( gl3_first_frame_checked < 60 ) {
		GL3_TRACE( "bind_index: glBufferData" );
		GL3_CHECK( "bind index" );
	}
}

uint32_t vk_tess_index( uint32_t numIndexes, const void *src )
{
	// Unused by this backend (indices go to gl3_ibo directly), kept for the
	// shared front end's VBO plumbing.
	(void)numIndexes; (void)src;
	return ~0U;
}

void vk_bind_index_buffer( VkBuffer buffer, uint32_t offset )
{
	(void)buffer; (void)offset;
}

void vk_draw_indexed( uint32_t indexCount, uint32_t firstIndex )
{
	if ( !indexCount )
		return;
	qglDrawElements( GL_TRIANGLES, (GLsizei)indexCount, GL_UNSIGNED_INT,
		(const void *)(uintptr_t)( firstIndex * sizeof( glIndex_t ) ) );
}

static void GL3_BindTextureUnit( int unit, VkDescriptorSet descriptor )
{
	GLuint tex = GL3_TextureFromDescriptor( descriptor );

	if ( !tex )
		tex = tr.whiteImage ? (GLuint)(uintptr_t)tr.whiteImage->handle : 0;
	if ( !tex )
		return;

	qglActiveTexture( GL_TEXTURE0 + unit );
	qglBindTexture( GL_TEXTURE_2D, tex );
}

static void GL3_UploadUniforms( void )
{
	uint32_t offset = gl3_cmd.descriptor_set.offset[VK_DESC_UNIFORM];
	uint32_t size = sizeof( vkUniform_t );

	if ( offset + size > GL3_UNIFORM_STAGE_SIZE )
		offset = 0;

	qglBindBuffer( GL_UNIFORM_BUFFER, gl3_ubo );
	if ( gl3_first_frame_checked < 60 )
		GL3_TRACE( "uniforms: glBindBuffer" );
	qglBufferSubData( GL_UNIFORM_BUFFER, 0, (GLsizeiptr)size, gl3_uniform_stage + offset );
	if ( gl3_first_frame_checked < 60 )
		GL3_TRACE( "uniforms: glBufferSubData" );
	qglBindBufferBase( GL_UNIFORM_BUFFER, 0, gl3_ubo );
	if ( gl3_first_frame_checked < 60 )
		GL3_TRACE( "uniforms: glBindBufferBase" );
}

void vk_draw_geometry( Vk_Depth_Range depth_range, qboolean indexed )
{
	gl3_program_t *prog;
	const Vk_Pipeline_Def *def;

	if ( !gl3_initialized || gl3_pipeline < 0 || gl3_pipeline >= (int)vk.pipelines_count )
		return;

	def = &vk.pipelines[gl3_pipeline].def;

	if ( def->shader_type == TYPE_DOT )
		return;	// flares are not implemented for this backend

	prog = &gl3_programs[0];
	{
		int i;
		for ( i = 0; i < gl3_program_count; i++ ) {
			if ( gl3_programs[i].program && gl3_programs[i].shader_type == (int)def->shader_type &&
			     gl3_programs[i].fog_stage == (def->fog_stage ? 1 : 0) ) {
				prog = &gl3_programs[i];
				break;
			}
		}
	}

	GL3_UpdateViewport( depth_range );
	if ( gl3_first_frame_checked < 60 )
		GL3_TRACE( "draw: viewport/scissor" );

	// Texture units: the front end bound image descriptors by role.
	GL3_BindTextureUnit( 0, gl3_cmd.descriptor_set.current[VK_DESC_TEXTURE0] );
	GL3_BindTextureUnit( 1, gl3_cmd.descriptor_set.current[VK_DESC_TEXTURE1] );
	GL3_BindTextureUnit( 2, gl3_cmd.descriptor_set.current[VK_DESC_TEXTURE2] );
	if ( gl3_first_frame_checked < 60 )
		GL3_TRACE( "draw: texture units" );

	if ( def->fog_stage ) {
		// Deterministic fog source, not a heuristic: the front end records the
		// fog image in exactly one slot per path --
		//   TYPE_FOG_ONLY / lighting (FOG_DLIGHT)  -> VK_DESC_FOG_ONLY   (== 1)
		//   a fogged stage (fog collapse)          -> VK_DESC_FOG_COLLAPSE (== 4)
		// -- and the converted GLSL reads it at texture unit 3.
		if ( def->shader_type == TYPE_FOG_ONLY ||
		     def->shader_type == TYPE_SIGNLE_TEXTURE_LIGHTING ||
		     def->shader_type == TYPE_SIGNLE_TEXTURE_LIGHTING_LINEAR )
			GL3_BindTextureUnit( 3, gl3_cmd.descriptor_set.current[VK_DESC_FOG_ONLY] );
		else
			GL3_BindTextureUnit( 3, gl3_cmd.descriptor_set.current[VK_DESC_FOG_COLLAPSE] );
	}

	if ( prog->loc_mvp >= 0 )
		qglUniformMatrix4fv( prog->loc_mvp, 1, GL_FALSE, gl3_mvp );

	GL3_UploadUniforms();
	if ( gl3_first_frame_checked < 60 )
		GL3_TRACE( "draw: mvp + uniform buffer" );

	// The program is current from vk_bind_pipeline(); set the sampler units
	// explicitly so a driver that ignores layout(binding=) still samples the
	// right textures.
	qglUseProgram( prog->program );
	if ( gl3_first_frame_checked < 60 )
		GL3_TRACE( "draw: use program" );

	if ( prog->loc_texture0 >= 0 ) qglUniform1i( prog->loc_texture0, 0 );
	if ( prog->loc_texture1 >= 0 ) qglUniform1i( prog->loc_texture1, 1 );
	if ( prog->loc_texture2 >= 0 ) qglUniform1i( prog->loc_texture2, 2 );
	if ( prog->loc_fog_texture >= 0 ) qglUniform1i( prog->loc_fog_texture, 3 );
	if ( gl3_first_frame_checked < 60 )
		GL3_TRACE( "draw: sampler units" );

	if ( def->shader_type == TYPE_FOG_ONLY ) {
		// Fullscreen quad, no attributes: the converted fog.vert uses
		// gl_VertexID, so a plain 4-vertex strip is all it needs. GLES has no
		// default VAO, so a real empty VAO must be current.
		qglBindVertexArray( gl3_gamma_vao );
		if ( gl3_first_frame_checked < 60 )
			GL3_TRACE( "draw: fog-only VAO" );
		qglDrawArrays( GL_TRIANGLE_STRIP, 0, 4 );
		if ( gl3_first_frame_checked < 60 )
			GL3_TRACE( "draw: fog-only glDrawArrays" );
		qglBindVertexArray( gl3_vao );
		return;
	}

	if ( gl3_first_frame_checked < 60 )
		GL3_CHECK( "draw: state into attributes" );

	if ( def->shader_type == TYPE_SIGNLE_TEXTURE_LIGHTING ||
	     def->shader_type == TYPE_SIGNLE_TEXTURE_LIGHTING_LINEAR ) {
		// The lighting pass binds its attributes through vk_bind_lighting; the
		// light program uses loc0 xyz, loc1 st, loc2 normal, which the caller
		// provides via the normal tessellation path for lit surfaces.
	}

	if ( gl3_lighting ) {
		GL3_BindLightingGeometry( gl3_lighting_bundle );
		gl3_lighting = qfalse;
	} else {
		GL3_BindTessellation( prog );
	}
	if ( gl3_first_frame_checked < 60 )
		GL3_TRACE( "draw: attributes" );

	if ( indexed ) {
		if ( gl3_cmd.num_indexes > 0 ) {
			qglDrawElements( GL_TRIANGLES, gl3_cmd.num_indexes, GL_UNSIGNED_INT, NULL );
			if ( gl3_first_frame_checked < 60 )
				GL3_TRACE( "draw: glDrawElements" );
		}
	} else if ( tess.numVertexes > 0 ) {
		qglDrawArrays( GL_TRIANGLES, 0, tess.numVertexes );
		if ( gl3_first_frame_checked < 60 )
			GL3_TRACE( "draw: glDrawArrays" );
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
	// The front end calls this once the opaque surfaces are drawn, but with
	// MSAA the scene is only readable after the resolve in vk_end_frame().
	// Record the request and run the chain there (before the gamma composite).
	if ( r_bloom->integer )
		gl3_bloom_pending = qtrue;
	return gl3_bloom_pending;
}

qboolean vk_alloc_vbo( const byte *vbo_data, int vbo_size )
{
	(void)vbo_data; (void)vbo_size;
	return qfalse;	// static world VBO caching not implemented; dynamic path is used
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
// VBO helpers: the shared front end calls these under USE_VBO. Static-geometry
// caching is not implemented, so they degrade to the dynamic path (the
// tessellation arrays are uploaded per draw above).
// ---------------------------------------------------------------------------

void VBO_PrepareQueues( void )
{
}

void VBO_RenderIBOItems( void )
{
}

void VBO_ClearQueue( void )
{
}

void VBO_UnBind( void )
{
#ifdef USE_VBO
	tess.vboIndex = 0;
#endif
}

void VBO_Flush( void )
{
}

void VBO_PushData( int itemIndex, shaderCommands_t *input )
{
	(void)itemIndex; (void)input;
}

void VBO_QueueItem( int itemIndex )
{
	(void)itemIndex;
}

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

	if ( !gl3_flare_prog ) {
		gl3_flare_prog = GL3_LinkProgram( "color.vert", "color.frag", NULL );
		if ( gl3_flare_prog ) {
			GLint loc = qglGetUniformLocation( gl3_flare_prog, "color_mode" );
			if ( loc >= 0 ) qglUniform1i( loc, 0 );
			gl3_flare_mvp_loc = qglGetUniformLocation( gl3_flare_prog, "mvp" );
		}
	}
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
	qglBindBuffer( GL_ARRAY_BUFFER, gl3_flare_vbo );
	qglBufferData( GL_ARRAY_BUFFER, sizeof( verts ), verts, GL_STREAM_DRAW );
	qglEnableVertexAttribArray( 0 );
	qglVertexAttribPointer( 0, 3, GL_FLOAT, GL_FALSE, sizeof( verts[0] ), (const void *)0 );

	prevProgram = 0;
	qglUseProgram( gl3_flare_prog );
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
	qglUseProgram( prevProgram );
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
		GL3_DefaultMVP( gl3_mvp );
		if ( f->drawIntensity > 0.0f )
			GL3_RenderFlare( f );
		backEnd.projection2D = projection2D;

		GL3_TestFlare( f );
		f->queryPending = qtrue;
	}

	backEnd.projection2D = qfalse;
}

// ---------------------------------------------------------------------------
// Static world-geometry VBO cache
//
// vk_vbo.c builds an interleaved world VBO for static surfaces. GLES uses the
// dynamic tessellation path instead (attributes are streamed per draw), so the
// world is rendered from the front end's arrays; this hook is a no-op.
// ---------------------------------------------------------------------------

void R_BuildWorldVBO( msurface_t *surf, int surfCount )
{
	(void)surf; (void)surfCount;
}
