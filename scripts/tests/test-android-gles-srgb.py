#!/usr/bin/env python3
"""Host regression tests for Android GLES sRGB decode, load lowering, and framebuffer sRGB init.

Compiles the real obs-studio/libobs-opengl/gl-shaderparser.c and gl-subsystem.c
with -D__ANDROID__ against lightweight mock GLES function pointers to verify:
  1. obs_load_2d / obs_load_3d lower .Load() to textureLod() with bounds checks
     (never texelFetch(), which ignores GL_SKIP_DECODE_EXT on GLES sRGB textures).
  2. device_create() explicitly disables GL_FRAMEBUFFER_SRGB on Android GLES when
     GL_EXT_sRGB_write_control is present (overriding ES's GL_TRUE initial state).
  3. device_load_texture / device_load_texture_srgb update GL_TEXTURE_SRGB_DECODE_EXT
     even when re-binding the same texture on the same unit or after another unit
     mutated the texture's decode parameter.
  4. load_texture_sampler() strips mipmap minification filters for single-level
     (levels == 1) textures on Android GLES while preserving them for mipmapped
     textures.
"""

from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
OBS = ROOT / "obs-studio"


def build_simde_shim(tmpdir: Path) -> None:
    simde_dir = tmpdir / "simde" / "x86"
    simde_dir.mkdir(parents=True, exist_ok=True)
    (simde_dir / "sse2.h").write_text("#pragma once\n#include <emmintrin.h>\n", encoding="utf8")
    android_dir = tmpdir / "android"
    android_dir.mkdir(parents=True, exist_ok=True)
    (android_dir / "log.h").write_text(
        "#pragma once\n"
        "#include <stdarg.h>\n"
        "enum { ANDROID_LOG_DEBUG = 3, ANDROID_LOG_INFO = 4, ANDROID_LOG_WARN = 5, ANDROID_LOG_ERROR = 6 };\n"
        "static inline int __android_log_vprint(int p, const char *t, const char *f, va_list ap)\n"
        "{ (void)p; (void)t; (void)f; (void)ap; return 0; }\n"
        "static inline int __android_log_print(int p, const char *t, const char *f, ...)\n"
        "{ (void)p; (void)t; (void)f; return 0; }\n"
        "static inline int __android_log_write(int p, const char *t, const char *s)\n"
        "{ (void)p; (void)t; (void)s; return 0; }\n",
        encoding="utf8",
    )
    glad_dir = tmpdir / "glad"
    glad_dir.mkdir(parents=True, exist_ok=True)
    (glad_dir / "egl.h").write_text(
        "#pragma once\n"
        "typedef void (*__eglMustCastToProperFunctionPointerType)(void);\n"
        "typedef __eglMustCastToProperFunctionPointerType (*PFNEGLGETPROCADDRESSPROC)(const char *name);\n"
        "static PFNEGLGETPROCADDRESSPROC eglGetProcAddress = 0;\n",
        encoding="utf8",
    )


def run_shaderparser_test(tmpdir: Path, cc: str) -> None:
    harness = tmpdir / "test_shaderparser.c"
    harness.write_text(
        r"""
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "gl-shaderparser.h"

void os_breakpoint(void) { abort(); }
void os_oom(const char *file, int line) { fprintf(stderr, "OOM %s:%d\n", file, line); abort(); }
double os_strtod(const char *str) { return strtod(str, NULL); }
FILE *os_fopen(const char *path, const char *mode) { return fopen(path, mode); }
size_t os_fread_utf8(FILE *file, char **pstr) { (void)file; *pstr = NULL; return 0; }
size_t os_mbs_to_utf8_ptr(const char *str, size_t len, char **pstr) { (void)str; (void)len; *pstr = NULL; return 0; }
size_t os_utf8_to_wcs_ptr(const char *str, size_t len, wchar_t **pstr) { (void)str; (void)len; *pstr = NULL; return 0; }

static void check_shader(const char *name, const char *hlsl, const char *expected_call)
{
	struct gl_shader_parser glsp;
	gl_shader_parser_init(&glsp, GS_SHADER_PIXEL);
	bool ok = gl_shader_parse(&glsp, hlsl, name);
	if (!ok) {
		fprintf(stderr, "FAIL: gl_shader_parse failed for %s\n", name);
		assert(ok);
	}
	const char *glsl = glsp.gl_string.array;
	assert(glsl != NULL);
	assert(strstr(glsl, "#version 310 es") != NULL);
	assert(strstr(glsl, "texelFetch") == NULL);
	assert(strstr(glsl, "vec2 p = (vec2(p_lod.xy) + 0.5) / vec2(size);") != NULL);
	assert(strstr(glsl, "return textureLod(s, p, float(lod));") != NULL);
	assert(strstr(glsl, "vec3 p = (vec3(p_lod.xyz) + 0.5) / vec3(size);") != NULL);
	assert(strstr(glsl, "return vec4(0.0);") != NULL);
	assert(strstr(glsl, expected_call) != NULL);
	gl_shader_parser_free(&glsp);
	printf("PASS shaderparser: %s\n", name);
}

int main(void)
{
	const char *ps_y =
		"uniform float4 color_vec0;\n"
		"uniform texture2d image;\n"
		"struct FragPos { float4 pos : POSITION; };\n"
		"float main(FragPos frag_in) : TARGET\n"
		"{\n"
		"\tfloat3 rgb = image.Load(int3(frag_in.pos.xy, 0)).rgb;\n"
		"\treturn dot(color_vec0.xyz, rgb) + color_vec0.w;\n"
		"}\n";
	check_shader("format_conversion_PS_Y", ps_y, "obs_load_2d(image,");

	const char *ps_u =
		"uniform float4 color_vec1;\n"
		"uniform texture2d image;\n"
		"struct FragPos { float4 pos : POSITION; };\n"
		"float main(FragPos frag_in) : TARGET\n"
		"{\n"
		"\tfloat3 rgb = image.Load(int3(frag_in.pos.xy, 0)).rgb;\n"
		"\treturn dot(color_vec1.xyz, rgb) + color_vec1.w;\n"
		"}\n";
	check_shader("format_conversion_PS_U", ps_u, "obs_load_2d(image,");

	const char *ps_mixed =
		"uniform texture2d image;\n"
		"sampler_state textureSampler { Filter = Linear; AddressU = Clamp; AddressV = Clamp; };\n"
		"struct FragData { float2 uv : TEXCOORD0; };\n"
		"float4 main(FragData f_in) : TARGET\n"
		"{\n"
		"\tfloat4 a = image.Load(int3(int2(f_in.uv), 0));\n"
		"\tfloat4 b = image.Sample(textureSampler, f_in.uv);\n"
		"\treturn a + b;\n"
		"}\n";
	check_shader("mixed_load_and_sample", ps_mixed, "obs_load_2d(image,");

	const char *ps_3d =
		"uniform texture3d clut;\n"
		"struct FragPos { float4 pos : POSITION; };\n"
		"float4 main(FragPos frag_in) : TARGET\n"
		"{\n"
		"\treturn clut.Load(int4(0, 0, 0, 0));\n"
		"}\n";
	check_shader("volume_load_3d", ps_3d, "obs_load_3d(clut,");

	return 0;
}
""",
        encoding="utf8",
    )

    exe = tmpdir / "test_shaderparser"
    sources = [
        str(harness),
        str(OBS / "libobs-opengl/gl-shaderparser.c"),
        str(OBS / "libobs/graphics/shader-parser.c"),
        str(OBS / "libobs/util/cf-parser.c"),
        str(OBS / "libobs/util/cf-lexer.c"),
        str(OBS / "libobs/util/lexer.c"),
        str(OBS / "libobs/util/utf8.c"),
        str(OBS / "libobs/util/dstr.c"),
        str(OBS / "libobs/util/bmem.c"),
        str(OBS / "libobs/util/base.c"),
    ]
    cmd = [
        cc,
        "-std=gnu11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Wno-unused-parameter",
        "-D__ANDROID__",
        f"-I{tmpdir}",
        f"-I{OBS / 'libobs'}",
        f"-I{OBS / 'deps/glad-gles/include'}",
        f"-I{OBS / 'deps/glad/include'}",
        f"-I{OBS / 'libobs-opengl'}",
        *sources,
        "-lm",
        "-o",
        str(exe),
    ]
    subprocess.run(cmd, check=True)
    subprocess.run([str(exe)], check=True)


def run_subsystem_test(tmpdir: Path, cc: str) -> None:
    harness = tmpdir / "test_subsystem.c"
    harness.write_text(
        r"""
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "gl-subsystem.h"

void os_breakpoint(void) { abort(); }
void os_oom(const char *file, int line) { fprintf(stderr, "OOM %s:%d\n", file, line); abort(); }

static GLboolean mock_fb_srgb = GL_TRUE; /* ES default with EXT_sRGB_write_control */
static int mock_fb_srgb_disable_calls = 0;
static GLenum mock_active_unit = GL_TEXTURE0;
static GLuint mock_bound_2d[GS_MAX_TEXTURES];
static GLuint mock_bound_3d[GS_MAX_TEXTURES];

struct mock_tex_state {
	GLint srgb_decode;
	GLint min_filter;
	GLint mag_filter;
	int srgb_decode_calls;
	int min_filter_calls;
};
static struct mock_tex_state mock_tex[16];

static GLuint current_bound_tex(GLenum target)
{
	int u = (int)(mock_active_unit - GL_TEXTURE0);
	assert(u >= 0 && u < GS_MAX_TEXTURES);
	if (target == GL_TEXTURE_2D)
		return mock_bound_2d[u];
	if (target == GL_TEXTURE_3D)
		return mock_bound_3d[u];
	return 0;
}

static GLenum GLAD_API_PTR mock_glGetError(void) { return GL_NO_ERROR; }
static const GLubyte *GLAD_API_PTR mock_glGetString(GLenum name)
{
	switch (name) {
	case GL_VENDOR: return (const GLubyte *)"MockVendor";
	case GL_RENDERER: return (const GLubyte *)"MockGLES";
	case GL_VERSION: return (const GLubyte *)"OpenGL ES 3.1";
	case GL_SHADING_LANGUAGE_VERSION: return (const GLubyte *)"OpenGL ES GLSL ES 3.10";
	default: return (const GLubyte *)"";
	}
}
static void GLAD_API_PTR mock_glGetIntegerv(GLenum pname, GLint *data)
{
	*data = (pname == GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT) ? 1 : 0;
}
static void GLAD_API_PTR mock_glEnable(GLenum cap)
{
	if (cap == GL_FRAMEBUFFER_SRGB)
		mock_fb_srgb = GL_TRUE;
}
static void GLAD_API_PTR mock_glDisable(GLenum cap)
{
	if (cap == GL_FRAMEBUFFER_SRGB) {
		mock_fb_srgb = GL_FALSE;
		mock_fb_srgb_disable_calls++;
	}
}
static GLboolean GLAD_API_PTR mock_glIsEnabled(GLenum cap)
{
	return (cap == GL_FRAMEBUFFER_SRGB) ? mock_fb_srgb : GL_FALSE;
}
static void GLAD_API_PTR mock_glGenVertexArrays(GLsizei n, GLuint *arrays)
{
	for (GLsizei i = 0; i < n; i++)
		arrays[i] = (GLuint)(i + 1);
}
static void GLAD_API_PTR mock_glDeleteVertexArrays(GLsizei n, const GLuint *arrays)
{
	UNUSED_PARAMETER(n);
	UNUSED_PARAMETER(arrays);
}
static void GLAD_API_PTR mock_glActiveTexture(GLenum texture) { mock_active_unit = texture; }
static void GLAD_API_PTR mock_glBindTexture(GLenum target, GLuint texture)
{
	int u = (int)(mock_active_unit - GL_TEXTURE0);
	assert(u >= 0 && u < GS_MAX_TEXTURES);
	if (target == GL_TEXTURE_2D)
		mock_bound_2d[u] = texture;
	else if (target == GL_TEXTURE_3D)
		mock_bound_3d[u] = texture;
}
static void GLAD_API_PTR mock_glTexParameteri(GLenum target, GLenum pname, GLint param)
{
	GLuint id = current_bound_tex(target);
	assert(id > 0 && id < 16);
	if (pname == GL_TEXTURE_SRGB_DECODE_EXT) {
		mock_tex[id].srgb_decode = param;
		mock_tex[id].srgb_decode_calls++;
	} else if (pname == GL_TEXTURE_MIN_FILTER) {
		mock_tex[id].min_filter = param;
		mock_tex[id].min_filter_calls++;
	} else if (pname == GL_TEXTURE_MAG_FILTER) {
		mock_tex[id].mag_filter = param;
	}
}

/* Stub platform/helper symbols referenced by gl-subsystem.c */
struct gl_platform { int dummy; };
struct gl_windowinfo { int dummy; };
struct gl_platform *gl_platform_create(gs_device_t *d, uint32_t a) { UNUSED_PARAMETER(d); UNUSED_PARAMETER(a); return bzalloc(sizeof(struct gl_platform)); }
void gl_platform_destroy(struct gl_platform *p) { bfree(p); }
bool gl_platform_init_swapchain(struct gs_swap_chain *s) { UNUSED_PARAMETER(s); return true; }
void gl_platform_cleanup_swapchain(struct gs_swap_chain *s) { UNUSED_PARAMETER(s); }
struct gl_windowinfo *gl_windowinfo_create(const struct gs_init_data *i) { UNUSED_PARAMETER(i); return bzalloc(sizeof(struct gl_windowinfo)); }
void gl_windowinfo_destroy(struct gl_windowinfo *w) { bfree(w); }
void gl_getclientsize(const struct gs_swap_chain *s, uint32_t *w, uint32_t *h) { UNUSED_PARAMETER(s); *w = 1; *h = 1; }
void gl_clear_context(gs_device_t *d) { UNUSED_PARAMETER(d); }
void gl_update(gs_device_t *d) { UNUSED_PARAMETER(d); }
GLuint gl_android_default_fbo(const gs_device_t *d) { UNUSED_PARAMETER(d); return 0; }
void gl_android_begin_scene(gs_device_t *d) { UNUSED_PARAMETER(d); }
bool gl_android_has_gl_extension(const char *ext) { UNUSED_PARAMETER(ext); return false; }
bool gl_copy_texture(struct gs_device *d, struct gs_texture *dst, uint32_t dx, uint32_t dy, struct gs_texture *src, uint32_t sx, uint32_t sy, uint32_t w, uint32_t h)
{ UNUSED_PARAMETER(d); UNUSED_PARAMETER(dst); UNUSED_PARAMETER(dx); UNUSED_PARAMETER(dy); UNUSED_PARAMETER(src); UNUSED_PARAMETER(sx); UNUSED_PARAMETER(sy); UNUSED_PARAMETER(w); UNUSED_PARAMETER(h); return true; }
struct gs_program *gs_program_create(struct gs_device *d) { UNUSED_PARAMETER(d); return NULL; }
void gs_program_destroy(struct gs_program *p) { UNUSED_PARAMETER(p); }
void program_update_params(struct gs_program *p) { UNUSED_PARAMETER(p); }
bool load_vb_buffers(struct gs_program *p, struct gs_vertex_buffer *v, struct gs_index_buffer *i)
{ UNUSED_PARAMETER(p); UNUSED_PARAMETER(v); UNUSED_PARAMETER(i); return true; }
bool gs_texture_is_rect(const gs_texture_t *t) { UNUSED_PARAMETER(t); return false; }
void gs_matrix_get(struct matrix4 *dst) { memset(dst, 0, sizeof(*dst)); }
void matrix4_mul(struct matrix4 *dst, const struct matrix4 *m1, const struct matrix4 *m2)
{ UNUSED_PARAMETER(m1); UNUSED_PARAMETER(m2); memset(dst, 0, sizeof(*dst)); }
void matrix4_transpose(struct matrix4 *dst, const struct matrix4 *m) { *dst = *m; }
void matrix4_ortho(struct matrix4 *dst, float l, float r, float b, float t, float n, float f)
{ UNUSED_PARAMETER(l); UNUSED_PARAMETER(r); UNUSED_PARAMETER(b); UNUSED_PARAMETER(t); UNUSED_PARAMETER(n); UNUSED_PARAMETER(f); memset(dst, 0, sizeof(*dst)); }
void matrix4_frustum(struct matrix4 *dst, float l, float r, float b, float t, float n, float f)
{ UNUSED_PARAMETER(l); UNUSED_PARAMETER(r); UNUSED_PARAMETER(b); UNUSED_PARAMETER(t); UNUSED_PARAMETER(n); UNUSED_PARAMETER(f); memset(dst, 0, sizeof(*dst)); }
void gs_shader_set_matrix4(gs_sparam_t *p, const struct matrix4 *m) { UNUSED_PARAMETER(p); UNUSED_PARAMETER(m); }
void device_load_swapchain(gs_device_t *d, gs_swapchain_t *s) { UNUSED_PARAMETER(d); UNUSED_PARAMETER(s); }
gs_effect_t *gs_get_effect(void) { return NULL; }
void gs_effect_update_params(gs_effect_t *e) { UNUSED_PARAMETER(e); }
uint32_t gs_cubetexture_get_size(const gs_texture_t *t) { UNUSED_PARAMETER(t); return 1; }
uint32_t gs_texture_get_height(const gs_texture_t *t) { UNUSED_PARAMETER(t); return 1; }

int main(void)
{
	GLAD_GL_ES_VERSION_3_1 = 1;
	GLAD_GL_EXT_texture_sRGB_decode = 1;
	GLAD_GL_EXT_sRGB_write_control = 1;
	GLAD_GL_EXT_texture_filter_anisotropic = 0;
	GLAD_GL_KHR_debug = 0;

	glad_glGetError = mock_glGetError;
	glad_glGetString = mock_glGetString;
	glad_glGetIntegerv = mock_glGetIntegerv;
	glad_glEnable = mock_glEnable;
	glad_glDisable = mock_glDisable;
	glad_glIsEnabled = mock_glIsEnabled;
	glad_glGenVertexArrays = mock_glGenVertexArrays;
	glad_glDeleteVertexArrays = mock_glDeleteVertexArrays;
	glad_glActiveTexture = mock_glActiveTexture;
	glad_glBindTexture = mock_glBindTexture;
	glad_glTexParameteri = mock_glTexParameteri;

	/* 1. Verify device_create() disables GL_FRAMEBUFFER_SRGB on Android GLES
	 * even though ES initializes GL_FRAMEBUFFER_SRGB_EXT to GL_TRUE. */
	mock_fb_srgb = GL_TRUE;
	mock_fb_srgb_disable_calls = 0;
	gs_device_t *dev = NULL;
	assert(device_create(&dev, 0) == GS_SUCCESS);
	assert(dev != NULL);
	assert(mock_fb_srgb == GL_FALSE);
	assert(mock_fb_srgb_disable_calls >= 1);
	assert(!device_framebuffer_srgb_enabled(dev));
	printf("PASS subsystem: device_create disables GL_FRAMEBUFFER_SRGB on ES\n");

	/* Prepare a fake pixel shader with two texture params:
	 * unit 0: raw Load() (sampler_id = -1 -> raw_load_sampler)
	 * unit 1: linear Sample() (sampler_id = 0) */
	struct gs_shader ps = {0};
	ps.type = GS_SHADER_PIXEL;
	struct gs_shader_param p0 = {0};
	p0.type = GS_SHADER_PARAM_TEXTURE;
	p0.texture_id = 0;
	p0.sampler_id = (size_t)-1;
	struct gs_shader_param p1 = {0};
	p1.type = GS_SHADER_PARAM_TEXTURE;
	p1.texture_id = 1;
	p1.sampler_id = 0;
	da_push_back(ps.params, &p0);
	da_push_back(ps.params, &p1);

	struct gs_sampler_info lin_info = {0};
	lin_info.filter = GS_FILTER_LINEAR;
	lin_info.address_u = GS_ADDRESS_CLAMP;
	lin_info.address_v = GS_ADDRESS_CLAMP;
	lin_info.address_w = GS_ADDRESS_CLAMP;
	lin_info.max_anisotropy = 1;
	gs_samplerstate_t *lin_sampler = device_samplerstate_create(dev, &lin_info);
	assert(lin_sampler != NULL);
	da_push_back(ps.samplers, &lin_sampler);

	device_load_pixelshader(dev, &ps);

	/* 2. Verify device_load_texture_internal updates GL_TEXTURE_SRGB_DECODE_EXT
	 * on same-unit rebind with changed decode mode, skips redundant calls when
	 * unchanged, and recovers after cross-unit mutation. */
	struct gs_texture texA = {0};
	texA.device = dev;
	texA.type = GS_TEXTURE_2D;
	texA.format = GS_BGRA;
	texA.gl_target = GL_TEXTURE_2D;
	texA.texture = 1;
	texA.levels = 1;

	/* First bind on unit 0: sRGB decode ON */
	device_load_texture_srgb(dev, &texA, 0);
	assert(mock_tex[1].srgb_decode == GL_DECODE_EXT);
	assert(mock_tex[1].srgb_decode_calls == 1);
	/* Single-level texture with raw_load_sampler must strip mipmap filter -> GL_NEAREST */
	assert(mock_tex[1].min_filter == GL_NEAREST);
	assert(mock_tex[1].mag_filter == GL_NEAREST);

	/* Re-bind same texture with same decode mode -> no extra GL call */
	device_load_texture_srgb(dev, &texA, 0);
	assert(mock_tex[1].srgb_decode == GL_DECODE_EXT);
	assert(mock_tex[1].srgb_decode_calls == 1);

	/* Re-bind same texture on SAME unit with GL_SKIP_DECODE_EXT (no shader change!) */
	device_load_texture(dev, &texA, 0);
	assert(mock_tex[1].srgb_decode == GL_SKIP_DECODE_EXT);
	assert(mock_tex[1].srgb_decode_calls == 2);

	/* Switch back to GL_DECODE_EXT on same unit */
	device_load_texture_srgb(dev, &texA, 0);
	assert(mock_tex[1].srgb_decode == GL_DECODE_EXT);
	assert(mock_tex[1].srgb_decode_calls == 3);

	/* Cross-unit mutation: unit 1 sets GL_SKIP_DECODE_EXT and Linear sampler on texA,
	 * then unit 1 is unbound and unit 0 rebinds texA (both decode+sampler dirty). */
	device_load_texture(dev, &texA, 1);
	assert(mock_tex[1].srgb_decode == GL_SKIP_DECODE_EXT);
	assert(mock_tex[1].srgb_decode_calls == 4);
	/* Unit 1 used linear sampler on levels==1 texture -> stripped to GL_LINEAR */
	assert(mock_tex[1].min_filter == GL_LINEAR);
	assert(mock_tex[1].mag_filter == GL_LINEAR);

	device_load_texture(dev, NULL, 1);
	device_load_texture_srgb(dev, &texA, 0);
	assert(mock_tex[1].srgb_decode == GL_DECODE_EXT);
	assert(mock_tex[1].srgb_decode_calls == 5);
	assert(mock_tex[1].min_filter == GL_NEAREST);
	assert(mock_tex[1].mag_filter == GL_NEAREST);

	/* Sampler-only dirty case: unit 1 mutates sampler to Linear while keeping
	 * the same sRGB decode mode, then unbinds unit 1 and unit 0 rebinds texA. */
	device_load_texture_srgb(dev, &texA, 1);
	assert(mock_tex[1].srgb_decode == GL_DECODE_EXT);
	assert(mock_tex[1].srgb_decode_calls == 6);
	assert(mock_tex[1].min_filter == GL_LINEAR);
	assert(mock_tex[1].mag_filter == GL_LINEAR);

	device_load_texture(dev, NULL, 1);
	device_load_texture_srgb(dev, &texA, 0);
	assert(mock_tex[1].srgb_decode == GL_DECODE_EXT);
	assert(mock_tex[1].srgb_decode_calls == 6); /* decode unchanged -> no redundant decode param call */
	assert(mock_tex[1].min_filter == GL_NEAREST);
	assert(mock_tex[1].mag_filter == GL_NEAREST);

	/* Clean repeat on unit 0 with matching decode and sampler -> zero extra GL calls */
	const int prev_min_calls = mock_tex[1].min_filter_calls;
	device_load_texture_srgb(dev, &texA, 0);
	assert(mock_tex[1].srgb_decode_calls == 6);
	assert(mock_tex[1].min_filter_calls == prev_min_calls);
	printf("PASS subsystem: sRGB decode and sampler restoration on same-unit and cross-unit rebinds\n");

	/* 3. Verify mipmapped texture (levels == 0 or levels > 1) keeps mipmap filter. */
	struct gs_texture texMip = {0};
	texMip.device = dev;
	texMip.type = GS_TEXTURE_2D;
	texMip.format = GS_RGBA;
	texMip.gl_target = GL_TEXTURE_2D;
	texMip.texture = 2;
	texMip.levels = 0; /* auto full mipmap chain */

	device_load_texture_srgb(dev, &texMip, 1);
	assert(mock_tex[2].min_filter == GL_LINEAR_MIPMAP_LINEAR);
	assert(mock_tex[2].mag_filter == GL_LINEAR);
	printf("PASS subsystem: mipmap filter stripped for levels==1 and preserved for mipmapped textures\n");

	/* Cleanup */
	device_load_pixelshader(dev, NULL);
	if (texA.cur_sampler)
		gs_samplerstate_destroy(texA.cur_sampler);
	if (texMip.cur_sampler)
		gs_samplerstate_destroy(texMip.cur_sampler);
	gs_samplerstate_destroy(lin_sampler);
	da_free(ps.params);
	da_free(ps.samplers);
	device_destroy(dev);
	return 0;
}
""",
        encoding="utf8",
    )

    exe = tmpdir / "test_subsystem"
    sources = [
        str(harness),
        str(OBS / "libobs-opengl/gl-subsystem.c"),
        str(OBS / "deps/glad-gles/src/gles2.c"),
        str(OBS / "libobs/util/bmem.c"),
        str(OBS / "libobs/util/base.c"),
    ]
    cmd = [
        cc,
        "-std=gnu11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Wno-unused-parameter",
        "-D__ANDROID__",
        f"-I{tmpdir}",
        f"-I{OBS / 'libobs'}",
        f"-I{OBS / 'deps/glad-gles/include'}",
        f"-I{OBS / 'deps/glad/include'}",
        f"-I{OBS / 'libobs-opengl'}",
        *sources,
        "-lm",
        "-o",
        str(exe),
    ]
    subprocess.run(cmd, check=True)
    subprocess.run([str(exe)], check=True)


def check_static_contracts() -> None:
    shaderparser = (OBS / "libobs-opengl/gl-shaderparser.c").read_text(encoding="utf8")
    assert "texelFetch(" not in shaderparser, "gl-shaderparser.c must not emit texelFetch (ignores GL_SKIP_DECODE_EXT)"
    assert "textureLod(s, p, float(lod))" in shaderparser, "Android obs_load_2d/3d must use textureLod"

    subsystem = (OBS / "libobs-opengl/gl-subsystem.c").read_text(encoding="utf8")
    assert "if (GLAD_GL_EXT_sRGB_write_control)\n\t\tgl_disable(GL_FRAMEBUFFER_SRGB);" in subsystem, (
        "device_create must disable GL_FRAMEBUFFER_SRGB on Android GLES"
    )
    assert "tex->srgb_decode != decode" in subsystem, (
        "device_load_texture_internal must verify tex->srgb_decode before early return"
    )
    assert "tex->cur_sampler != sampler" in subsystem, (
        "device_load_texture_internal must verify tex->cur_sampler before early return"
    )
    assert "tex->levels == 1" in subsystem, (
        "load_texture_sampler must strip mipmap filter for single-level textures on Android"
    )
    print("PASS static contracts: gl-shaderparser.c & gl-subsystem.c")


def main() -> None:
    cc = shutil.which("gcc") or shutil.which("clang")
    if not cc:
        raise RuntimeError("No C compiler (gcc/clang) found on PATH")
    check_static_contracts()
    with tempfile.TemporaryDirectory(prefix="obs-gles-srgb-") as td:
        tmpdir = Path(td)
        build_simde_shim(tmpdir)
        run_shaderparser_test(tmpdir, cc)
        run_subsystem_test(tmpdir, cc)
    print("ALL Android GLES sRGB regression tests PASSED")


if __name__ == "__main__":
    main()
