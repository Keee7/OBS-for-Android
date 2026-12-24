/* Android GPU interop. Copyright (C) 2026 OBS Android contributors.
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <android/native_window.h>
#include <android/hardware_buffer.h>
#include <dlfcn.h>
#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/system_properties.h>
#include <unistd.h>
#include <util/platform.h>
#include "gl-subsystem.h"

static bool p1a_merged_enabled(void)
{
	char val[PROP_VALUE_MAX] = {0};
	if (__system_property_get("debug.obs.gles.p1a_merged", val) > 0 && val[0] == '0' && val[1] == '\0')
		return false;
	return true;
}

#ifndef GL_TEXTURE_EXTERNAL_OES
#define GL_TEXTURE_EXTERNAL_OES 0x8D65
#define GL_TEXTURE_BINDING_EXTERNAL_OES 0x8D67
#endif
#ifndef EGL_RECORDABLE_ANDROID
#define EGL_RECORDABLE_ANDROID 0x3142
#endif
#ifndef EGL_NATIVE_BUFFER_ANDROID
#define EGL_NATIVE_BUFFER_ANDROID 0x3140
#endif
#ifndef EGL_IMAGE_PRESERVED_KHR
#define EGL_IMAGE_PRESERVED_KHR 0x30D2
#endif
#ifndef EGL_SYNC_NATIVE_FENCE_ANDROID
#define EGL_SYNC_NATIVE_FENCE_ANDROID 0x3144
#endif
#ifndef EGL_SYNC_NATIVE_FENCE_FD_ANDROID
#define EGL_SYNC_NATIVE_FENCE_FD_ANDROID 0x3145
#endif
#ifndef EGL_NO_NATIVE_FENCE_FD_ANDROID
#define EGL_NO_NATIVE_FENCE_FD_ANDROID -1
#endif
#ifndef EGL_NO_SYNC_KHR
#define EGL_NO_SYNC_KHR ((EGLSyncKHR)0)
#endif
#ifndef EGL_SYNC_FLUSH_COMMANDS_BIT_KHR
#define EGL_SYNC_FLUSH_COMMANDS_BIT_KHR 0x0001
#endif
#ifndef EGL_TIMEOUT_EXPIRED_KHR
#define EGL_TIMEOUT_EXPIRED_KHR 0x30F5
#endif
#ifndef EGL_CONDITION_SATISFIED_KHR
#define EGL_CONDITION_SATISFIED_KHR 0x30F6
#endif
#ifndef EGL_YUV_BUFFER_EXT
#define EGL_YUV_BUFFER_EXT 0x3300
#endif
#ifndef EGL_YUV_NUMBER_OF_PLANES_EXT
#define EGL_YUV_NUMBER_OF_PLANES_EXT 0x3311
#endif
#ifndef EGL_YUV_SUBSAMPLE_EXT
#define EGL_YUV_SUBSAMPLE_EXT 0x3312
#endif
#ifndef EGL_YUV_SUBSAMPLE_4_2_0_EXT
#define EGL_YUV_SUBSAMPLE_4_2_0_EXT 0x3313
#endif
#ifndef EGL_YUV_PLANE_BPP_EXT
#define EGL_YUV_PLANE_BPP_EXT 0x331A
#endif
#ifndef EGL_YUV_PLANE_BPP_10_EXT
#define EGL_YUV_PLANE_BPP_10_EXT 0x331D
#endif
#ifndef EGL_COLOR_COMPONENT_TYPE_EXT
#define EGL_COLOR_COMPONENT_TYPE_EXT 0x3339
#endif
#ifndef EGL_COLOR_COMPONENT_TYPE_FLOAT_EXT
#define EGL_COLOR_COMPONENT_TYPE_FLOAT_EXT 0x333B
#endif

/* OBS FBOs use a top-down texture convention. Flip once when crossing the
 * Android window/SurfaceTexture boundary; then apply the producer's matrix. */
static const char *vertex_source = "#version 300 es\n"
				   "precision highp float;\n"
				   "uniform mat4 transform; out vec2 uv;\n"
				   "void main() { vec2 p=vec2((gl_VertexID<<1)&2,gl_VertexID&2);"
				   "gl_Position=vec4(p*2.0-1.0,0.0,1.0);"
				   "uv=(transform*vec4(p.x,1.0-p.y,0.0,1.0)).xy; }\n";

/* Exact ports of obs-studio/libobs/data/color.effect transfer functions.
 * transfer_mode: 0 = sRGB, 1 = PQ (Rec. 2100 ST2084), 2 = HLG (ARIB STD-B67). */
#define ENCODER_SHADER_COMMON_HEAD                                                                     \
	"precision highp float;\n"                                                                      \
	"precision highp int;\n"                                                                        \
	"uniform sampler2D image;\n"                                                                    \
	"uniform ivec2 dst_size;\n"                                                                     \
	"uniform int transfer_mode;\n"                                                                  \
	"uniform float sdr_white_nits;\n"                                                               \
	"uniform float hdr_lw;\n"

#define ENCODER_TRANSFER_FUNCTIONS                                                                     \
	"float linear_to_st2084_channel(float x) {\n"                                                   \
	"    float c = pow(abs(x), 0.1593017578);\n"                                                    \
	"    return pow((0.8359375 + 18.8515625 * c) / (1.0 + 18.6875 * c), 78.84375);\n"               \
	"}\n"                                                                                           \
	"vec3 linear_to_st2084(vec3 rgb) {\n"                                                           \
	"    return vec3(linear_to_st2084_channel(rgb.r), linear_to_st2084_channel(rgb.g),\n"           \
	"                linear_to_st2084_channel(rgb.b));\n"                                           \
	"}\n"                                                                                           \
	"float st2084_to_linear_channel(float u) {\n"                                                   \
	"    float c = pow(abs(u), 1.0 / 78.84375);\n"                                                  \
	"    return pow(abs(max(c - 0.8359375, 0.0) / (18.8515625 - 18.6875 * c)), 1.0 / 0.1593017578);\n" \
	"}\n"                                                                                           \
	"float eetf_0_Lmax(float maxRGB1_pq, float Lw, float Lmax) {\n"                                 \
	"    float Lw_pq = linear_to_st2084_channel(Lw / 10000.0);\n"                                   \
	"    float E1 = clamp(maxRGB1_pq / Lw_pq, 0.0, 1.0);\n"                                         \
	"    float maxLum = linear_to_st2084_channel(Lmax / 10000.0) / Lw_pq;\n"                        \
	"    float KS = (1.5 * maxLum) - 0.5;\n"                                                        \
	"    float E2 = E1;\n"                                                                          \
	"    if (E1 > KS) {\n"                                                                          \
	"        float T = (E1 - KS) / (1.0 - KS);\n"                                                   \
	"        float Tsquared = T * T;\n"                                                             \
	"        float Tcubed = Tsquared * T;\n"                                                        \
	"        float P = (2.0 * Tcubed - 3.0 * Tsquared + 1.0) * KS +\n"                              \
	"                  (Tcubed - 2.0 * Tsquared + T) * (1.0 - KS) +\n"                              \
	"                  (-2.0 * Tcubed + 3.0 * Tsquared) * maxLum;\n"                                \
	"        E2 = P;\n"                                                                             \
	"    }\n"                                                                                       \
	"    float E3 = E2;\n"                                                                          \
	"    float E4 = E3 * Lw_pq;\n"                                                                  \
	"    return E4;\n"                                                                              \
	"}\n"                                                                                           \
	"vec3 maxRGB_eetf_internal(vec3 rgb_linear, float maxRGB1_linear, float maxRGB1_pq, float Lw,\n" \
	"                          float Lmax) {\n"                                                     \
	"    float maxRGB2_pq = eetf_0_Lmax(maxRGB1_pq, Lw, Lmax);\n"                                   \
	"    float maxRGB2_linear = st2084_to_linear_channel(maxRGB2_pq);\n"                            \
	"    maxRGB1_linear = max(6.10352e-5, maxRGB1_linear);\n"                                       \
	"    rgb_linear *= maxRGB2_linear / maxRGB1_linear;\n"                                          \
	"    return rgb_linear;\n"                                                                      \
	"}\n"                                                                                           \
	"vec3 maxRGB_eetf_linear_to_linear(vec3 rgb_linear, float Lw, float Lmax) {\n"                  \
	"    float maxRGB1_linear = max(max(rgb_linear.r, rgb_linear.g), rgb_linear.b);\n"               \
	"    float maxRGB1_pq = linear_to_st2084_channel(maxRGB1_linear);\n"                            \
	"    return maxRGB_eetf_internal(rgb_linear, maxRGB1_linear, maxRGB1_pq, Lw, Lmax);\n"          \
	"}\n"                                                                                           \
	"float linear_to_hlg_channel(float u) {\n"                                                      \
	"    float ln2_i = 1.0 / log(2.0);\n"                                                           \
	"    float m = 0.17883277 / ln2_i;\n"                                                           \
	"    return (u <= (1.0 / 12.0)) ? sqrt(3.0 * u) : ((log2((12.0 * u) - 0.28466892) * m) + 0.55991073);\n" \
	"}\n"                                                                                           \
	"vec3 linear_to_hlg(vec3 rgb, float Lw) {\n"                                                   \
	"    rgb = clamp(rgb, 0.0, 1.0);\n"                                                             \
	"    if (Lw > 1000.0) {\n"                                                                      \
	"        rgb = maxRGB_eetf_linear_to_linear(rgb, Lw, 1000.0);\n"                                \
	"        rgb *= 10000.0 / Lw;\n"                                                                \
	"    } else {\n"                                                                                \
	"        rgb *= 10.0;\n"                                                                        \
	"    }\n"                                                                                       \
	"    float Yd = dot(rgb, vec3(0.2627, 0.678, 0.0593));\n"                                       \
	"    Yd = max(6.10352e-5, Yd);\n"                                                               \
	"    rgb *= pow(Yd, -1.0 / 6.0);\n"                                                             \
	"    return vec3(linear_to_hlg_channel(rgb.r), linear_to_hlg_channel(rgb.g), linear_to_hlg_channel(rgb.b));\n" \
	"}\n"                                                                                           \
	"vec3 rec709_to_rec2020(vec3 v) {\n"                                                            \
	"    float r = dot(v, vec3(0.62740389593469903, 0.32928303837788370, 0.043313065687417225));\n" \
	"    float g = dot(v, vec3(0.069097289358232075, 0.91954039507545871, 0.011362315566309178));\n" \
	"    float b = dot(v, vec3(0.016391438875150280, 0.088013307877225749, 0.89559525324762401));\n" \
	"    return vec3(r, g, b);\n"                                                                   \
	"}\n"

#define ENCODER_TRANSFER_MAIN_BODY                                                                     \
	"    ivec2 tex_size = textureSize(image, 0);\n"                                                 \
	"    vec3 c;\n"                                                                                 \
	"    if (tex_size == dst_size) {\n"                                                             \
	"        ivec2 px = ivec2(clamp(int(gl_FragCoord.x), 0, tex_size.x - 1),\n"                      \
	"                         clamp(tex_size.y - 1 - int(gl_FragCoord.y), 0, tex_size.y - 1));\n"   \
	"        c = texelFetch(image, px, 0).rgb;\n"                                                   \
	"    } else {\n"                                                                                \
	"        c = texture(image, uv).rgb;\n"                                                         \
	"    }\n"                                                                                       \
	"    if (transfer_mode == 1) {\n"                                                               \
	"        c *= sdr_white_nits / 10000.0;\n"                                                      \
	"        c = rec709_to_rec2020(c);\n"                                                           \
	"        c = linear_to_st2084(max(c, vec3(0.0)));\n"                                            \
	"        c = clamp(c, 0.0, 1.0);\n"                                                             \
	"    } else if (transfer_mode == 2) {\n"                                                        \
	"        c *= sdr_white_nits / 10000.0;\n"                                                      \
	"        c = rec709_to_rec2020(c);\n"                                                           \
	"        c = clamp(c, 0.0, 1.0);\n"                                                             \
	"        c = linear_to_hlg(c, hdr_lw);\n"                                                       \
	"        c = clamp(c, 0.0, 1.0);\n"                                                             \
	"    } else {\n"                                                                                \
	"        c = clamp(c, 0.0, 1.0);\n"                                                             \
	"        c = mix(12.92 * c, 1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055, step(vec3(0.0031308), c));\n" \
	"    }\n"

static const char *encoder_fragment =
	"#version 300 es\n"
	ENCODER_SHADER_COMMON_HEAD
	"in vec2 uv;\n"
	"out vec4 color;\n"
	ENCODER_TRANSFER_FUNCTIONS
	"void main() {\n"
	ENCODER_TRANSFER_MAIN_BODY
	"    color = vec4(c, 1.0);\n"
	"}\n";

/* RGB output is written as nonlinear RGB0; the GL_EXT_YUV_target layout(yuv)
 * output converts RGB0 to YCbCr using the configured matrix and range. */
static const char *encoder_fragment_yuv =
	"#version 300 es\n"
	"#extension GL_EXT_YUV_target : require\n"
	ENCODER_SHADER_COMMON_HEAD
	"uniform int yuv_matrix;\n"
	"uniform int yuv_full_range;\n"
	"in vec2 uv;\n"
	"layout(yuv) out vec4 color;\n"
	ENCODER_TRANSFER_FUNCTIONS
	"void main() {\n"
	ENCODER_TRANSFER_MAIN_BODY
	"    float Kr = (yuv_matrix == 2) ? 0.2627 : ((yuv_matrix == 1) ? 0.299 : 0.2126);\n"
	"    float Kb = (yuv_matrix == 2) ? 0.0593 : ((yuv_matrix == 1) ? 0.114 : 0.0722);\n"
	"    float Kg = 1.0 - Kr - Kb;\n"
	"    float Yn = Kr * c.r + Kg * c.g + Kb * c.b;\n"
	"    float Un = (c.b - Yn) / (2.0 * (1.0 - Kb));\n"
	"    float Vn = (c.r - Yn) / (2.0 * (1.0 - Kr));\n"
	"    float Y, U, V;\n"
	"    if (yuv_full_range != 0) {\n"
	"        Y = Yn;\n"
	"        U = (512.0 + Un * 1023.0) / 1023.0;\n"
	"        V = (512.0 + Vn * 1023.0) / 1023.0;\n"
	"    } else {\n"
	"        Y = (64.0 + Yn * 876.0) / 1023.0;\n"
	"        U = (512.0 + Un * 896.0) / 1023.0;\n"
	"        V = (512.0 + Vn * 896.0) / 1023.0;\n"
	"    }\n"
	"    color = vec4(clamp(vec3(Y, U, V), 0.0, 1.0), 1.0);\n"
	"}\n";

static const char *external_fragment =
	"#version 300 es\n"
	"#extension GL_OES_EGL_image_external_essl3 : require\n"
	"precision highp float; uniform samplerExternalOES image; in vec2 uv; out vec4 color;\n"
	"void main() { vec4 c=texture(image,uv);"
	/* Preserve the producer's premultiplied sRGB bytes. The browser source
	 * uses OBS's non-linear blending path; only undo the target's automatic
	 * sRGB encoding here, rather than changing its alpha convention. */
	"vec3 s=clamp(c.rgb,0.0,1.0);"
	"s=mix(s/12.92,pow((s+0.055)/1.055,vec3(2.4)),step(vec3(0.04045),s));"
	"color=vec4(s,c.a); }\n";

/* 16-bit float OES->2D shader for 10-bit SDR and 10-bit HDR (PQ / HLG).
 * Exact port of obs-studio/libobs/data/{color,format_conversion}.effect.
 * color_mode:
 *   1 = 10-bit SDR (BT.709/601) -> linear Rec.709 (GS_CS_SRGB_16F)
 *   2 = 10-bit SDR BT.2020      -> linear Rec.709 (GS_CS_SRGB_16F)
 *   3 = 10-bit HDR PQ BT.2020   -> linear extended Rec.709 (GS_CS_709_EXTENDED)
 *   4 = 10-bit HDR HLG BT.2020  -> linear extended Rec.709 (GS_CS_709_EXTENDED) */
static const char *external_fragment_hdr =
	"#version 300 es\n"
	"#extension GL_OES_EGL_image_external_essl3 : require\n"
	"precision highp float;\n"
	"precision highp int;\n"
	"uniform samplerExternalOES image;\n"
	"uniform int color_mode;\n"
	"uniform float max_over_sdr_white_nits;\n"
	"uniform float hlg_exponent;\n"
	"uniform float hdr_lw;\n"
	"uniform float hdr_lmax;\n"
	"in vec2 uv;\n"
	"out vec4 color;\n"
	ENCODER_TRANSFER_FUNCTIONS
	"vec3 st2084_to_linear(vec3 rgb) {\n"
	"    return vec3(st2084_to_linear_channel(rgb.r), st2084_to_linear_channel(rgb.g),\n"
	"                st2084_to_linear_channel(rgb.b));\n"
	"}\n"
	"vec3 maxRGB_eetf_pq_to_linear(vec3 rgb_pq, float Lw, float Lmax) {\n"
	"    vec3 rgb_linear = st2084_to_linear(rgb_pq);\n"
	"    float maxRGB1_linear = max(max(rgb_linear.r, rgb_linear.g), rgb_linear.b);\n"
	"    float maxRGB1_pq = max(max(rgb_pq.r, rgb_pq.g), rgb_pq.b);\n"
	"    return maxRGB_eetf_internal(rgb_linear, maxRGB1_linear, maxRGB1_pq, Lw, Lmax);\n"
	"}\n"
	"vec3 st2084_to_linear_eetf(vec3 rgb, float Lw, float Lmax) {\n"
	"    return (Lw > Lmax) ? maxRGB_eetf_pq_to_linear(rgb, Lw, Lmax) : st2084_to_linear(rgb);\n"
	"}\n"
	"float hlg_to_linear_channel(float u) {\n"
	"    float ln2_i = 1.0 / log(2.0);\n"
	"    float m = ln2_i / 0.17883277;\n"
	"    float a = -ln2_i * 0.55991073 / 0.17883277;\n"
	"    return (u <= 0.5) ? ((u * u) / 3.0) : ((exp2(u * m + a) + 0.28466892) / 12.0);\n"
	"}\n"
	"vec3 hlg_to_linear(vec3 v, float exponent) {\n"
	"    vec3 rgb = vec3(hlg_to_linear_channel(v.r), hlg_to_linear_channel(v.g), hlg_to_linear_channel(v.b));\n"
	"    float Ys = dot(rgb, vec3(0.2627, 0.678, 0.0593));\n"
	"    rgb *= pow(max(6.10352e-5, Ys), exponent);\n"
	"    return rgb;\n"
	"}\n"
	"vec3 rec2020_to_rec709(vec3 v) {\n"
	"    float r = dot(v, vec3(1.6604910021084345, -0.58764113878854951, -0.072849863319884883));\n"
	"    float g = dot(v, vec3(-0.12455047452159074, 1.1328998971259603, -0.0083494226043694768));\n"
	"    float b = dot(v, vec3(-0.018150763354905303, -0.10057889800800739, 1.1187296613629127));\n"
	"    return vec3(r, g, b);\n"
	"}\n"
	"void main() {\n"
	"    vec4 c = texture(image, uv);\n"
	"    vec3 s = clamp(c.rgb, 0.0, 1.0);\n"
	"    vec3 out_rgb;\n"
	"    if (color_mode == 3) {\n"
	"        vec3 hdr2020 = st2084_to_linear_eetf(s, hdr_lw, hdr_lmax) * max_over_sdr_white_nits;\n"
	"        out_rgb = rec2020_to_rec709(hdr2020);\n"
	"    } else if (color_mode == 4) {\n"
	"        vec3 hdr2020 = hlg_to_linear(s, hlg_exponent) * max_over_sdr_white_nits;\n"
	"        out_rgb = rec2020_to_rec709(hdr2020);\n"
	"    } else {\n"
	"        out_rgb = mix(s / 12.92, pow((s + 0.055) / 1.055, vec3(2.4)), step(vec3(0.04045), s));\n"
	"        if (color_mode == 2)\n"
	"            out_rgb = rec2020_to_rec709(out_rgb);\n"
	"    }\n"
	"    color = vec4(out_rgb, c.a);\n"
	"}\n";

static const float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};

static GLuint compile_shader(GLenum type, const char *source)
{
	GLuint shader = glCreateShader(type);
	glShaderSource(shader, 1, &source, NULL);
	glCompileShader(shader);
	GLint ok = GL_FALSE;
	glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		char log[1024];
		glGetShaderInfoLog(shader, sizeof(log), NULL, log);
		blog(LOG_ERROR, "Android interop shader: %s", log);
		glDeleteShader(shader);
		return 0;
	}
	return shader;
}

static GLuint create_program(const char *fragment)
{
	GLuint vertex = compile_shader(GL_VERTEX_SHADER, vertex_source);
	GLuint pixel = compile_shader(GL_FRAGMENT_SHADER, fragment);
	GLuint program = 0;
	if (vertex && pixel) {
		program = glCreateProgram();
		glAttachShader(program, vertex);
		glAttachShader(program, pixel);
		glLinkProgram(program);
		GLint ok = GL_FALSE;
		glGetProgramiv(program, GL_LINK_STATUS, &ok);
		if (!ok) {
			char log[1024];
			glGetProgramInfoLog(program, sizeof(log), NULL, log);
			blog(LOG_ERROR, "Android interop program: %s", log);
			glDeleteProgram(program);
			program = 0;
		}
	}
	if (vertex)
		glDeleteShader(vertex);
	if (pixel)
		glDeleteShader(pixel);
	return program;
}

#define SUBMIT_STATS_WINDOW 300

struct submit_stats {
	uint32_t enter1_us[SUBMIT_STATS_WINDOW];
	uint32_t makecurr_us[SUBMIT_STATS_WINDOW];
	uint32_t draw_us[SUBMIT_STATS_WINDOW];
	uint32_t swap_us[SUBMIT_STATS_WINDOW];
	uint32_t unbind_us[SUBMIT_STATS_WINDOW];
	uint32_t enter2_us[SUBMIT_STATS_WINDOW];
	uint32_t total_us[SUBMIT_STATS_WINDOW];
	size_t count;
	uint64_t total_frames;
	uint64_t lockless_hits;
	uint64_t legacy_hits;
	uint64_t submit_failures;
	uint64_t fence_alloc_failures;
	EGLint last_width;
	EGLint last_height;
};

static int cmp_u32(const void *a, const void *b)
{
	const uint32_t va = *(const uint32_t *)a;
	const uint32_t vb = *(const uint32_t *)b;
	return (va > vb) - (va < vb);
}

static void submit_stats_percentiles(const uint32_t *src, size_t n, uint32_t *p50, uint32_t *p95, uint32_t *p99)
{
	uint32_t tmp[SUBMIT_STATS_WINDOW];
	if (n == 0) {
		*p50 = *p95 = *p99 = 0;
		return;
	}
	if (n > SUBMIT_STATS_WINDOW)
		n = SUBMIT_STATS_WINDOW;
	memcpy(tmp, src, n * sizeof(uint32_t));
	qsort(tmp, n, sizeof(uint32_t), cmp_u32);
	*p50 = tmp[(n * 50) / 100];
	*p95 = tmp[(n * 95) / 100];
	*p99 = tmp[(n * 99) / 100];
}

static void submit_stats_flush(struct submit_stats *st, const char *reason)
{
	if (!st->count)
		return;
	uint32_t t50, t95, t99, e1_50, e1_95, e1_99, mc50, mc95, mc99;
	uint32_t d50, d95, d99, sw50, sw95, sw99, ub50, ub95, ub99, e2_50, e2_95, e2_99;
	submit_stats_percentiles(st->total_us, st->count, &t50, &t95, &t99);
	submit_stats_percentiles(st->enter1_us, st->count, &e1_50, &e1_95, &e1_99);
	submit_stats_percentiles(st->makecurr_us, st->count, &mc50, &mc95, &mc99);
	submit_stats_percentiles(st->draw_us, st->count, &d50, &d95, &d99);
	submit_stats_percentiles(st->swap_us, st->count, &sw50, &sw95, &sw99);
	submit_stats_percentiles(st->unbind_us, st->count, &ub50, &ub95, &ub99);
	submit_stats_percentiles(st->enter2_us, st->count, &e2_50, &e2_95, &e2_99);
	blog(LOG_INFO,
	     "Android interop submit stats (%dx%d, %s, n=%zu, frames=%llu, lockless=%llu, legacy=%llu, fail=%llu, fence_fail=%llu): "
	     "total[p50=%u p95=%u p99=%u] enter1[p50=%u p95=%u] makecurr[p50=%u p95=%u] "
	     "draw[p50=%u p95=%u] swap[p50=%u p95=%u] unbind[p50=%u p95=%u] enter2[p50=%u p95=%u] (us)",
	     (int)st->last_width, (int)st->last_height, reason, st->count, (unsigned long long)st->total_frames,
	     (unsigned long long)st->lockless_hits, (unsigned long long)st->legacy_hits,
	     (unsigned long long)st->submit_failures, (unsigned long long)st->fence_alloc_failures,
	     t50, t95, t99, e1_50, e1_95, mc50, mc95, d50, d95, sw50, sw95, ub50, ub95, e2_50, e2_95);
	st->count = 0;
}

struct encoder_surface {
	graphics_t *graphics;
	gs_device_t *device;
	EGLDisplay display;
	EGLContext context;
	EGLSurface surface;
	ANativeWindow *window;
	PFNEGLPRESENTATIONTIMEANDROIDPROC presentation_time;
	GLuint program, vao, sampler;
	GLint transform, image;
	GLint dst_size_loc;
	GLint transfer_mode_loc, sdr_white_nits_loc, hdr_lw_loc;
	GLint yuv_matrix_loc, yuv_full_range_loc;
	bool srgb_write_control;
	bool is_10bit;
	bool is_yuv_surface;
	enum gs_android_encoder_transfer transfer;
	enum gs_android_encoder_matrix matrix;
	bool full_range;
	float sdr_white_nits;
	float hdr_nominal_peak_level;
	struct submit_stats stats;
};

static bool choose_encoder_egl_config(EGLDisplay display, bool is_10bit, EGLConfig *out_config,
				      EGLint out_rgba[4])
{
	if (out_rgba) {
		out_rgba[0] = 0;
		out_rgba[1] = 0;
		out_rgba[2] = 0;
		out_rgba[3] = 0;
	}
	if (!is_10bit) {
		const EGLint config_attributes[] = {EGL_SURFACE_TYPE,
						    EGL_WINDOW_BIT,
						    EGL_RENDERABLE_TYPE,
						    EGL_OPENGL_ES3_BIT,
						    EGL_RED_SIZE,
						    8,
						    EGL_GREEN_SIZE,
						    8,
						    EGL_BLUE_SIZE,
						    8,
						    EGL_ALPHA_SIZE,
						    8,
						    EGL_RECORDABLE_ANDROID,
						    EGL_TRUE,
						    EGL_NONE};
		EGLint count = 0;
		return eglChooseConfig(display, config_attributes, out_config, 1, &count) && count > 0;
	}

	const EGLint config_attributes[] = {EGL_SURFACE_TYPE,
					    EGL_WINDOW_BIT,
					    EGL_RENDERABLE_TYPE,
					    EGL_OPENGL_ES3_BIT,
					    EGL_RED_SIZE,
					    10,
					    EGL_GREEN_SIZE,
					    10,
					    EGL_BLUE_SIZE,
					    10,
					    EGL_ALPHA_SIZE,
					    2,
					    EGL_RECORDABLE_ANDROID,
					    EGL_TRUE,
					    EGL_NONE};
	EGLConfig configs[32];
	EGLint count = 0;
	if (!eglChooseConfig(display, config_attributes, configs, 32, &count) || count <= 0) {
		blog(LOG_INFO, "Android interop: no 10-bit recordable EGLConfig (0x%x)", eglGetError());
		return false;
	}
	/* The ANativeWindow buffer is AHARDWAREBUFFER_FORMAT_R10G10B10A2_UNORM, so
	 * require an exact 10-10-10-2 fixed-point recordable window config; a float
	 * or wider config (e.g. RGBA16F) would make the GLES surface and the
	 * consumer buffer disagree on component type. */
	const bool have_float_formats = gl_android_has_egl_extension(
		eglQueryString(display, EGL_EXTENSIONS), "EGL_EXT_pixel_format_float");
	for (EGLint i = 0; i < count; i++) {
		EGLint r = 0, g = 0, b = 0, a = 0, recordable = EGL_FALSE;
		if (!eglGetConfigAttrib(display, configs[i], EGL_RED_SIZE, &r) ||
		    !eglGetConfigAttrib(display, configs[i], EGL_GREEN_SIZE, &g) ||
		    !eglGetConfigAttrib(display, configs[i], EGL_BLUE_SIZE, &b) ||
		    !eglGetConfigAttrib(display, configs[i], EGL_ALPHA_SIZE, &a) ||
		    !eglGetConfigAttrib(display, configs[i], EGL_RECORDABLE_ANDROID, &recordable))
			continue;
		if (recordable != EGL_TRUE)
			continue;
		if (r != 10 || g != 10 || b != 10 || a != 2)
			continue;
		bool is_float = false;
		if (have_float_formats) {
			EGLint type = 0;
			if (eglGetConfigAttrib(display, configs[i], EGL_COLOR_COMPONENT_TYPE_EXT, &type))
				is_float = type == EGL_COLOR_COMPONENT_TYPE_FLOAT_EXT;
		}
		if (is_float)
			continue;
		*out_config = configs[i];
		if (out_rgba) {
			out_rgba[0] = r;
			out_rgba[1] = g;
			out_rgba[2] = b;
			out_rgba[3] = a;
		}
		return true;
	}
	blog(LOG_INFO, "Android interop: no exact 10-10-10-2 fixed-point recordable EGLConfig");
	return false;
}

/* Standard Android P010 visual ID (AHARDWAREBUFFER_FORMAT_YCbCr_P010 = 0x36).
 * Vendor-private 10-bit YUV EGL configs (e.g. Mali/XRING nid=0x104) can fail
 * inside MediaCodec ("Pixel format 0x104 not supported") or corrupt PQ/HLG output. */
#define OBS_AHB_FORMAT_YCbCr_P010 0x36

/* 10-bit 4:2:0 two-plane YUV window config for GL_EXT_YUV_target. Require the
 * standard Android P010 visual ID (0x36) so MediaCodec Surface input matches
 * P010 layout; prefer a recordable config, otherwise use the first matching
 * standard P010 YUV config. */
static bool choose_encoder_yuv10_egl_config(EGLDisplay display, EGLConfig *out_config, EGLint *out_config_id,
					    EGLint *out_visual_id)
{
	EGLint total = 0;
	if (!eglGetConfigs(display, NULL, 0, &total) || total <= 0)
		return false;
	EGLConfig *configs = bzalloc((size_t)total * sizeof(*configs));
	if (!configs)
		return false;
	EGLint count = 0;
	if (!eglGetConfigs(display, configs, total, &count)) {
		bfree(configs);
		return false;
	}
	EGLConfig first = NULL;
	EGLint first_id = 0, first_visual = 0;
	EGLint skipped_nonstandard_visual = 0;
	for (EGLint i = 0; i < count; i++) {
		EGLint surface_type = 0, renderable = 0, buffer_type = 0, planes = 0, subsample = 0;
		EGLint plane_bpp = 0, recordable = EGL_FALSE;
		if (!eglGetConfigAttrib(display, configs[i], EGL_SURFACE_TYPE, &surface_type) ||
		    !eglGetConfigAttrib(display, configs[i], EGL_RENDERABLE_TYPE, &renderable) ||
		    !eglGetConfigAttrib(display, configs[i], EGL_COLOR_BUFFER_TYPE, &buffer_type) ||
		    !eglGetConfigAttrib(display, configs[i], EGL_YUV_NUMBER_OF_PLANES_EXT, &planes) ||
		    !eglGetConfigAttrib(display, configs[i], EGL_YUV_SUBSAMPLE_EXT, &subsample) ||
		    !eglGetConfigAttrib(display, configs[i], EGL_YUV_PLANE_BPP_EXT, &plane_bpp))
			continue;
		if ((surface_type & EGL_WINDOW_BIT) == 0)
			continue;
		if ((renderable & EGL_OPENGL_ES3_BIT) == 0)
			continue;
		if (buffer_type != EGL_YUV_BUFFER_EXT)
			continue;
		if (plane_bpp != EGL_YUV_PLANE_BPP_10_EXT)
			continue;
		if (subsample != EGL_YUV_SUBSAMPLE_4_2_0_EXT)
			continue;
		if (planes != 2)
			continue;
		EGLint config_id = 0, visual_id = 0;
		eglGetConfigAttrib(display, configs[i], EGL_CONFIG_ID, &config_id);
		eglGetConfigAttrib(display, configs[i], EGL_NATIVE_VISUAL_ID, &visual_id);
		if (visual_id != OBS_AHB_FORMAT_YCbCr_P010) {
			skipped_nonstandard_visual = visual_id;
			continue;
		}
		eglGetConfigAttrib(display, configs[i], EGL_RECORDABLE_ANDROID, &recordable);
		if (recordable == EGL_TRUE) {
			*out_config = configs[i];
			if (out_config_id)
				*out_config_id = config_id;
			if (out_visual_id)
				*out_visual_id = visual_id;
			bfree(configs);
			return true;
		}
		if (!first) {
			first = configs[i];
			first_id = config_id;
			first_visual = visual_id;
		}
	}
	bfree(configs);
	if (first) {
		*out_config = first;
		if (out_config_id)
			*out_config_id = first_id;
		if (out_visual_id)
			*out_visual_id = first_visual;
		return true;
	}
	if (skipped_nonstandard_visual) {
		blog(LOG_INFO,
		     "Android interop: no standard P010 (0x%x) 10-bit YUV EGLConfig (skipped non-standard nid=0x%x); "
		     "falling back to ByteBuffer P010",
		     OBS_AHB_FORMAT_YCbCr_P010, skipped_nonstandard_visual);
	}
	return false;
}

static bool restore_egl(EGLDisplay display, EGLSurface draw, EGLSurface read, EGLContext context)
{
	if (eglMakeCurrent(display, draw, read, context))
		return true;
	blog(LOG_ERROR, "Android interop: could not restore EGL context (0x%x)", eglGetError());
	return false;
}

gs_android_encoder_surface_t *device_android_encoder_surface_create_ex(
	gs_device_t *device, void *window, const struct gs_android_encoder_surface_config *config)
{
	struct gs_android_encoder_surface_config cfg = {
		.is_10bit = false,
		.mode = GS_ANDROID_ENCODER_SURFACE_AUTO,
		.transfer = GS_ANDROID_ENCODER_TRANSFER_SRGB,
		.matrix = GS_ANDROID_ENCODER_MATRIX_709,
		.full_range = false,
	};
	if (config)
		cfg = *config;
	if (cfg.is_10bit) {
		char val[PROP_VALUE_MAX] = {0};
		if (__system_property_get("debug.obs.mc.disable_10bit_surface", val) > 0 &&
		    strcmp(val, "1") == 0) {
			blog(LOG_WARNING,
			     "Android interop: 10-bit encoder surface disabled by debug.obs.mc.disable_10bit_surface");
			return NULL;
		}
	}
	if (!window)
		return NULL;

	struct encoder_surface *s = bzalloc(sizeof(*s));
	s->device = device;
	s->graphics = gs_get_context();
	s->display = eglGetCurrentDisplay();
	s->window = window;
	ANativeWindow_acquire(s->window);
	s->is_10bit = cfg.is_10bit;
	s->transfer = cfg.transfer;
	s->matrix = cfg.matrix;
	s->full_range = cfg.full_range;
	s->sdr_white_nits = 300.f;
	s->hdr_nominal_peak_level = 1000.f;
	EGLContext original = eglGetCurrentContext();
	EGLSurface draw = eglGetCurrentSurface(EGL_DRAW), read = eglGetCurrentSurface(EGL_READ);
	const char *extensions = eglQueryString(s->display, EGL_EXTENSIONS);
	if (!gl_android_has_egl_extension(extensions, "EGL_ANDROID_presentation_time"))
		goto fail;
	s->presentation_time = (PFNEGLPRESENTATIONTIMEANDROIDPROC)eglGetProcAddress("eglPresentationTimeANDROID");
	if (!s->presentation_time)
		goto fail;
	EGLConfig egl_config = NULL;
	EGLint config_rgba[4] = {0, 0, 0, 0};
	EGLint yuv_config_id = 0, yuv_visual_id = 0;
	if (s->is_10bit) {
		const bool try_rgb = cfg.mode != GS_ANDROID_ENCODER_SURFACE_YUV10;
		const bool try_yuv = cfg.mode != GS_ANDROID_ENCODER_SURFACE_RGB10;
		bool have_rgb = false;
		if (try_rgb)
			have_rgb = choose_encoder_egl_config(s->display, true, &egl_config, config_rgba);
		if (have_rgb) {
			const int32_t result = ANativeWindow_setBuffersGeometry(
				s->window, 0, 0, AHARDWAREBUFFER_FORMAT_R10G10B10A2_UNORM);
			if (result != 0) {
				blog(LOG_ERROR,
				     "Android interop: ANativeWindow_setBuffersGeometry(10-bit) rejected (%d)",
				     (int)result);
				goto fail;
			}
			const int32_t window_format = ANativeWindow_getFormat(s->window);
			if (window_format != 0 &&
			    window_format != AHARDWAREBUFFER_FORMAT_R10G10B10A2_UNORM) {
				blog(LOG_ERROR,
				     "Android interop: window format 0x%x is not R10G10B10A2_UNORM (0x%x); RGB10 surface unsupported",
				     (unsigned int)window_format,
				     (unsigned int)AHARDWAREBUFFER_FORMAT_R10G10B10A2_UNORM);
				goto fail;
			}
			s->is_yuv_surface = false;
		} else if (try_yuv && gl_android_has_gl_extension("GL_EXT_YUV_target") &&
			   choose_encoder_yuv10_egl_config(s->display, &egl_config, &yuv_config_id,
							   &yuv_visual_id)) {
			/* 10-bit YUV 4:2:0 2-plane surface. Leave the ANativeWindow
			 * buffer format to the EGL YUV config. */
			s->is_yuv_surface = true;
		} else {
			goto fail;
		}
	} else if (!choose_encoder_egl_config(s->display, false, &egl_config, config_rgba)) {
		goto fail;
	}
	const EGLint context_attributes[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
	s->context = eglCreateContext(s->display, egl_config, original, context_attributes);
	if (s->context == EGL_NO_CONTEXT)
		goto fail;
	s->surface = eglCreateWindowSurface(s->display, egl_config, s->window, NULL);
	if (s->surface == EGL_NO_SURFACE)
		goto fail;
	/* Re-check the window format after the EGLSurface exists: some drivers
	 * only resolve/override the ANativeWindow format during surface creation.
	 * An unknown format (0) is not acceptable here; the caller retries with a
	 * fresh window in YUV10 mode when RGB10 cannot be confirmed. */
	if (s->is_10bit && !s->is_yuv_surface) {
		const int32_t actual_format = ANativeWindow_getFormat(s->window);
		if (actual_format != AHARDWAREBUFFER_FORMAT_R10G10B10A2_UNORM) {
			blog(LOG_ERROR,
			     "Android interop: RGB10 encoder surface window format 0x%x is not R10G10B10A2_UNORM (0x%x) after EGLSurface creation; RGB10 surface unsupported",
			     (unsigned int)actual_format,
			     (unsigned int)AHARDWAREBUFFER_FORMAT_R10G10B10A2_UNORM);
			goto fail;
		}
	}
	if (!eglMakeCurrent(s->display, s->surface, s->surface, s->context))
		goto fail;
	/* 这块面是 MediaCodec 的输入队列，不是屏幕：必须立即返回。
	 * EGL 默认 swap interval=1，eglSwapBuffers 会等下一个 vsync；只要有一帧
	 * 错过边界，视频线程就被锁到 30fps（60 的一半），随后 OBS 的追赶循环
	 * 又在一瞬间连发几十帧，把推流码率顶到 20Mbps 以上。X11/Wayland 后端
	 * 都是这么关的。 */
	if (eglSwapInterval(s->display, 0) == EGL_FALSE)
		blog(LOG_WARNING, "Android interop: eglSwapInterval(0) 失败（0x%x），编码帧率会被 vsync 量化",
		     eglGetError());
	s->srgb_write_control = gl_android_has_gl_extension("GL_EXT_sRGB_write_control");
	s->program = create_program(s->is_yuv_surface ? encoder_fragment_yuv : encoder_fragment);
	if (s->program) {
		glGenVertexArrays(1, &s->vao);
		glGenSamplers(1, &s->sampler);
		glSamplerParameteri(s->sampler, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glSamplerParameteri(s->sampler, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		glSamplerParameteri(s->sampler, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glSamplerParameteri(s->sampler, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		s->transform = glGetUniformLocation(s->program, "transform");
		s->image = glGetUniformLocation(s->program, "image");
		s->dst_size_loc = glGetUniformLocation(s->program, "dst_size");
		s->transfer_mode_loc = glGetUniformLocation(s->program, "transfer_mode");
		s->sdr_white_nits_loc = glGetUniformLocation(s->program, "sdr_white_nits");
		s->hdr_lw_loc = glGetUniformLocation(s->program, "hdr_lw");
		if (s->is_yuv_surface) {
			s->yuv_matrix_loc = glGetUniformLocation(s->program, "yuv_matrix");
			s->yuv_full_range_loc = glGetUniformLocation(s->program, "yuv_full_range");
		}
	}
	bool ok = s->program && s->vao && s->sampler;
	if (!restore_egl(s->display, draw, read, original))
		ok = false;
	if (ok) {
		if (s->is_yuv_surface)
			blog(LOG_INFO,
			     "Android interop: encoder surface 10-bit YUV transfer=%d matrix=%d full_range=%d cfg=0x%x nid=0x%x",
			     (int)s->transfer, (int)s->matrix, s->full_range ? 1 : 0,
			     (unsigned int)yuv_config_id, (unsigned int)yuv_visual_id);
		else if (s->is_10bit)
			blog(LOG_INFO,
			     "Android interop: encoder surface 10-bit RGB transfer=%d R=%d G=%d B=%d A=%d",
			     (int)s->transfer, (int)config_rgba[0], (int)config_rgba[1],
			     (int)config_rgba[2], (int)config_rgba[3]);
		else
			blog(LOG_INFO, "Android interop: encoder surface 8-bit transfer=%d",
			     (int)s->transfer);
		return s;
	}
fail:
	blog(LOG_ERROR, "Android interop: could not create recordable EGL Surface (0x%x)", eglGetError());
	device_android_encoder_surface_destroy(s);
	return NULL;
}

gs_android_encoder_surface_t *device_android_encoder_surface_create(gs_device_t *device, void *window)
{
	const struct gs_android_encoder_surface_config config = {
		.is_10bit = false,
		.mode = GS_ANDROID_ENCODER_SURFACE_AUTO,
		.transfer = GS_ANDROID_ENCODER_TRANSFER_SRGB,
		.matrix = GS_ANDROID_ENCODER_MATRIX_709,
		.full_range = false,
	};
	return device_android_encoder_surface_create_ex(device, window, &config);
}

void device_android_encoder_surface_set_hdr_levels(gs_android_encoder_surface_t *surface, float sdr_white_nits,
						   float hdr_nominal_peak_level)
{
	struct encoder_surface *s = surface;
	if (!s)
		return;
	if (sdr_white_nits > 0.f)
		s->sdr_white_nits = sdr_white_nits;
	if (hdr_nominal_peak_level > 0.f)
		s->hdr_nominal_peak_level = hdr_nominal_peak_level;
}

static _Thread_local void **tls_produced_fence = NULL;
static _Thread_local void **tls_consumed_fence = NULL;

void *device_android_fence_create(gs_device_t *device)
{
	UNUSED_PARAMETER(device);
	GLsync sync = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
	if (sync)
		glFlush();
	return (void *)sync;
}

void device_android_fence_wait_and_destroy(gs_device_t *device, void *fence)
{
	UNUSED_PARAMETER(device);
	if (!fence)
		return;
	GLsync sync = (GLsync)fence;
	glWaitSync(sync, 0, GL_TIMEOUT_IGNORED);
	glDeleteSync(sync);
}

void device_android_fence_destroy(gs_device_t *device, void *fence)
{
	UNUSED_PARAMETER(device);
	if (!fence)
		return;
	glDeleteSync((GLsync)fence);
}

void device_android_encoder_surface_set_submit_fences(void **produced_fence, void **consumed_fence)
{
	tls_produced_fence = produced_fence;
	tls_consumed_fence = consumed_fence;
}

bool device_android_encoder_surface_submit(gs_android_encoder_surface_t *surface, gs_texture_t *texture,
					   int64_t timestamp_ns)
{
	struct encoder_surface *s = surface;
	GLuint source;
	GLsync produced = NULL;
	/* Repetitions retain the same immutable texture until the last submission.
	 * Chain each read after the previous read, even if the encoder changed.
	 * The frame keeps ownership of both fences until MakeCurrent succeeds. */
	const bool lockless_fenced = tls_produced_fence && tls_consumed_fence &&
				     (*tls_produced_fence || *tls_consumed_fence);
	const uint64_t t0 = os_gettime_ns();
	if (lockless_fenced) {
		if (texture->device != s->device || texture->type != GS_TEXTURE_2D)
			return false;
		source = texture->texture;
		produced = (GLsync)*tls_produced_fence;
	} else {
		/* Legacy fallback path: publish producer commands while holding the
		 * graphics lock, then release it before the potentially blocking codec swap. */
		gs_enter_context(s->graphics);
		if (texture->device != s->device || texture->type != GS_TEXTURE_2D) {
			gs_leave_context();
			return false;
		}
		source = texture->texture;
		produced = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
		glFlush();
		gs_leave_context();
	}
	const uint64_t t1 = os_gettime_ns();
	if (!lockless_fenced && !produced)
		return false;
	if (!eglMakeCurrent(s->display, s->surface, s->surface, s->context)) {
		if (!lockless_fenced) {
			gs_enter_context(s->graphics);
			glDeleteSync(produced);
			gs_leave_context();
		}
		return false;
	}
	const uint64_t t2 = os_gettime_ns();
	device_android_fence_wait_and_destroy(s->device, produced);
	if (lockless_fenced) {
		*tls_produced_fence = NULL;
		device_android_fence_wait_and_destroy(s->device, *tls_consumed_fence);
		*tls_consumed_fence = NULL;
	}
	EGLint width = 0, height = 0;
	bool ok = eglQuerySurface(s->display, s->surface, EGL_WIDTH, &width) &&
		  eglQuerySurface(s->display, s->surface, EGL_HEIGHT, &height);
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	glViewport(0, 0, width, height);
	glDisable(GL_BLEND);
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_STENCIL_TEST);
	glDisable(GL_SCISSOR_TEST);
	glDisable(GL_CULL_FACE);
	if (s->srgb_write_control && !s->is_yuv_surface)
		glDisable(GL_FRAMEBUFFER_SRGB_EXT);
	glUseProgram(s->program);
	glBindVertexArray(s->vao);
	glActiveTexture(GL_TEXTURE0);
	glBindSampler(0, s->sampler);
	glBindTexture(GL_TEXTURE_2D, source);
	glUniform1i(s->image, 0);
	if (s->dst_size_loc >= 0)
		glUniform2i(s->dst_size_loc, (GLint)width, (GLint)height);
	glUniform1i(s->transfer_mode_loc, (GLint)s->transfer);
	glUniform1f(s->sdr_white_nits_loc, s->sdr_white_nits);
	glUniform1f(s->hdr_lw_loc, s->hdr_nominal_peak_level);
	if (s->is_yuv_surface) {
		if (s->yuv_matrix_loc >= 0)
			glUniform1i(s->yuv_matrix_loc, (GLint)s->matrix);
		if (s->yuv_full_range_loc >= 0)
			glUniform1i(s->yuv_full_range_loc, s->full_range ? 1 : 0);
	}
	glUniformMatrix4fv(s->transform, 1, GL_FALSE, identity);
	glDrawArrays(GL_TRIANGLES, 0, 3);
	ok = glGetError() == GL_NO_ERROR && ok;
	GLsync consumed = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
	/* Fence allocation failure is fatal, but still protect the ring slot
	 * before returning it to the producer. This is never the steady path. */
	if (!consumed)
		glFinish();
	glFlush();
	const uint64_t t3 = os_gettime_ns();
	if (ok)
		ok = s->presentation_time(s->display, s->surface, timestamp_ns) &&
		     eglSwapBuffers(s->display, s->surface);
	const uint64_t t4 = os_gettime_ns();
	/* Never enter OBS with our private context still current. */
	eglMakeCurrent(s->display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	const uint64_t t5 = os_gettime_ns();
	if (lockless_fenced) {
		if (consumed) {
			*tls_consumed_fence = (void *)consumed;
		} else {
			ok = false;
		}
	} else {
		gs_enter_context(s->graphics);
		if (consumed) {
			glWaitSync(consumed, 0, GL_TIMEOUT_IGNORED);
			glDeleteSync(consumed);
		} else {
			ok = false;
		}
		gs_leave_context();
	}
	const uint64_t t6 = os_gettime_ns();

	struct submit_stats *st = &s->stats;
	st->last_width = width;
	st->last_height = height;
	st->total_frames++;
	if (lockless_fenced)
		st->lockless_hits++;
	else
		st->legacy_hits++;
	if (!ok)
		st->submit_failures++;
	if (!consumed)
		st->fence_alloc_failures++;
	const size_t idx = st->count++;
	st->enter1_us[idx] = (uint32_t)((t1 - t0) / 1000ULL);
	st->makecurr_us[idx] = (uint32_t)((t2 - t1) / 1000ULL);
	st->draw_us[idx] = (uint32_t)((t3 - t2) / 1000ULL);
	st->swap_us[idx] = (uint32_t)((t4 - t3) / 1000ULL);
	st->unbind_us[idx] = (uint32_t)((t5 - t4) / 1000ULL);
	st->enter2_us[idx] = (uint32_t)((t6 - t5) / 1000ULL);
	st->total_us[idx] = (uint32_t)((t6 - t0) / 1000ULL);
	if (st->count >= SUBMIT_STATS_WINDOW)
		submit_stats_flush(st, "periodic");
	return ok;
}

void device_android_encoder_surface_destroy(gs_android_encoder_surface_t *surface)
{
	struct encoder_surface *s = surface;
	if (!s)
		return;
	submit_stats_flush(&s->stats, "final");
	EGLContext original = eglGetCurrentContext();
	EGLSurface draw = eglGetCurrentSurface(EGL_DRAW), read = eglGetCurrentSurface(EGL_READ);
	if (s->context != EGL_NO_CONTEXT && s->surface != EGL_NO_SURFACE &&
	    eglMakeCurrent(s->display, s->surface, s->surface, s->context)) {
		if (s->program)
			glDeleteProgram(s->program);
		if (s->vao)
			glDeleteVertexArrays(1, &s->vao);
		if (s->sampler)
			glDeleteSamplers(1, &s->sampler);
		glFlush();
		restore_egl(s->display, draw, read, original);
	}
	if (s->surface != EGL_NO_SURFACE)
		eglDestroySurface(s->display, s->surface);
	if (s->context != EGL_NO_CONTEXT)
		eglDestroyContext(s->display, s->context);
	ANativeWindow_release(s->window);
	bfree(s);
}

/* Raw GLES operations must restore actual state, rather than invalidating
 * OBS's cached GL state behind its back. Unit zero is the only texture unit
 * touched by the converter. */
struct gl_state {
	GLint program, vao, draw, read, viewport[4], active, texture, external, sampler, unpack;
	GLboolean blend, depth, stencil, scissor, cull, discard, color[4], srgb;
};

static void save_state(struct gl_state *s)
{
	glGetIntegerv(GL_CURRENT_PROGRAM, &s->program);
	glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &s->vao);
	glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &s->draw);
	glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &s->read);
	glGetIntegerv(GL_VIEWPORT, s->viewport);
	glGetIntegerv(GL_ACTIVE_TEXTURE, &s->active);
	glActiveTexture(GL_TEXTURE0);
	glGetIntegerv(GL_TEXTURE_BINDING_2D, &s->texture);
	glGetIntegerv(GL_TEXTURE_BINDING_EXTERNAL_OES, &s->external);
	glGetIntegerv(GL_SAMPLER_BINDING, &s->sampler);
	glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &s->unpack);
	s->blend = glIsEnabled(GL_BLEND);
	s->depth = glIsEnabled(GL_DEPTH_TEST);
	s->stencil = glIsEnabled(GL_STENCIL_TEST);
	s->scissor = glIsEnabled(GL_SCISSOR_TEST);
	s->cull = glIsEnabled(GL_CULL_FACE);
	s->discard = glIsEnabled(GL_RASTERIZER_DISCARD);
	glGetBooleanv(GL_COLOR_WRITEMASK, s->color);
	s->srgb = GLAD_GL_EXT_sRGB_write_control ? glIsEnabled(GL_FRAMEBUFFER_SRGB_EXT) : GL_TRUE;
}

static void set_enabled(GLenum capability, GLboolean value)
{
	if (value)
		glEnable(capability);
	else
		glDisable(capability);
}

static void restore_state(const struct gl_state *s)
{
	glUseProgram((GLuint)s->program);
	glBindVertexArray((GLuint)s->vao);
	glBindFramebuffer(GL_DRAW_FRAMEBUFFER, (GLuint)s->draw);
	glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)s->read);
	glViewport(s->viewport[0], s->viewport[1], s->viewport[2], s->viewport[3]);
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, (GLuint)s->texture);
	glBindTexture(GL_TEXTURE_EXTERNAL_OES, (GLuint)s->external);
	glBindSampler(0, (GLuint)s->sampler);
	glActiveTexture((GLenum)s->active);
	glBindBuffer(GL_PIXEL_UNPACK_BUFFER, (GLuint)s->unpack);
	set_enabled(GL_BLEND, s->blend);
	set_enabled(GL_DEPTH_TEST, s->depth);
	set_enabled(GL_STENCIL_TEST, s->stencil);
	set_enabled(GL_SCISSOR_TEST, s->scissor);
	set_enabled(GL_CULL_FACE, s->cull);
	set_enabled(GL_RASTERIZER_DISCARD, s->discard);
	glColorMask(s->color[0], s->color[1], s->color[2], s->color[3]);
	if (GLAD_GL_EXT_sRGB_write_control)
		set_enabled(GL_FRAMEBUFFER_SRGB_EXT, s->srgb);
}

#define EGL_IMAGE_CACHE_CAP 24

typedef int (*pfn_ahardwarebuffer_get_id_t)(const AHardwareBuffer *, uint64_t *);

struct external_image_slot {
	AHardwareBuffer *buffer;
	uint64_t id;
	bool has_id;
	EGLImageKHR image;
	uint32_t last_use;
};

enum egl_image_import_path {
	IMPORT_UNKNOWN = -1,
	IMPORT_WRAPPED_NO_CTX = 0,
	IMPORT_DIRECT_NO_CTX,
	IMPORT_WRAPPED_CTX,
	IMPORT_DIRECT_CTX,
};

struct interop_log_throttle {
	uint64_t last_ns;
	uint32_t count;
};

struct external_texture {
	GLuint external, program, vao, fbo;
	GLint transform, image;
	GLint u_color_mode, u_max_over_sdr, u_hlg_exponent, u_hdr_lw, u_hdr_lmax;
	enum gs_color_format format;
	enum gs_android_external_color_mode color_mode;
	float max_over_sdr_white_nits;
	float hlg_exponent;
	float hdr_lw;
	float hdr_lmax;
	gs_texture_t *output;
	uint32_t width, height;
	/* Set only when frames arrive as AHardwareBuffers (reader mode). */
	EGLDisplay egl_display;
	PFNEGLCREATEIMAGEKHRPROC create_image;
	PFNEGLDESTROYIMAGEKHRPROC destroy_image;
	PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC get_native_client_buffer;
	pfn_ahardwarebuffer_get_id_t get_buffer_id;
	bool buffer_entry_points_resolved;
	enum egl_image_import_path import_path;
	PFNEGLCREATESYNCKHRPROC create_sync;
	PFNEGLDESTROYSYNCKHRPROC destroy_sync;
	PFNEGLCLIENTWAITSYNCKHRPROC client_wait_sync;
	PFNEGLWAITSYNCKHRPROC wait_sync;
	PFNEGLDUPNATIVEFENCEFDANDROIDPROC dup_native_fence_fd;
	bool native_fence_sync;
	struct external_image_slot image_cache[EGL_IMAGE_CACHE_CAP];
	uint32_t cache_tick;
	struct interop_log_throttle fence_poll_log;
	struct interop_log_throttle fence_wait_log;
	struct interop_log_throttle fence_client_wait_log;
	struct interop_log_throttle fence_create_log;
	struct interop_log_throttle fence_dup_log;
	struct interop_log_throttle render_skip_log;
	struct interop_log_throttle render_gl_log;
	struct interop_log_throttle image_probe_log;
	struct interop_log_throttle image_import_log;
	struct interop_log_throttle image_bind_log;
	struct {
		uint64_t win_start_ns;
		uint64_t buffers_bound;
		uint64_t cache_hits;
		uint64_t cache_misses;
		uint64_t renders_ok;
		uint64_t renders_fail;
		uint64_t state_saves;
		uint64_t bind_us_sum;
		uint64_t render_us_sum;
		uint32_t render_us_max;
		uint64_t combined_ops;
		uint64_t combined_us_sum;
		uint32_t combined_us_max;
	} ext_stats;
};

#define EXT_STATS_WINDOW_NS UINT64_C(5000000000)

static void ext_stats_flush(struct external_texture *t, uint64_t now_ns, const char *reason)
{
	if (!t->ext_stats.win_start_ns)
		return;
	if (!t->ext_stats.buffers_bound && !t->ext_stats.renders_ok && !t->ext_stats.renders_fail)
		return;
	const uint64_t elapsed_ms =
		(now_ns > t->ext_stats.win_start_ns)
			? (now_ns - t->ext_stats.win_start_ns) / UINT64_C(1000000)
			: 0;
	const uint32_t bind_avg_us =
		t->ext_stats.buffers_bound ? (uint32_t)(t->ext_stats.bind_us_sum / t->ext_stats.buffers_bound) : 0;
	const uint64_t total_renders = t->ext_stats.renders_ok + t->ext_stats.renders_fail;
	const uint32_t render_avg_us = total_renders ? (uint32_t)(t->ext_stats.render_us_sum / total_renders) : 0;
	const uint32_t combined_avg_us =
		t->ext_stats.combined_ops
			? (uint32_t)(t->ext_stats.combined_us_sum / t->ext_stats.combined_ops)
			: (total_renders ? (uint32_t)((t->ext_stats.bind_us_sum + t->ext_stats.render_us_sum) /
						      total_renders)
					 : 0);
	blog(LOG_INFO,
	     "Android ext_tex stats (%p, %ux%u, %s, win=%llums): "
	     "binds=%llu(hit=%llu miss=%llu avg=%uus) renders=%llu(fail=%llu avg=%uus max=%uus) "
	     "ops=%llu(combined_avg=%uus combined_max=%uus) state_saves=%llu",
	     (void *)t, t->width, t->height, reason, (unsigned long long)elapsed_ms,
	     (unsigned long long)t->ext_stats.buffers_bound, (unsigned long long)t->ext_stats.cache_hits,
	     (unsigned long long)t->ext_stats.cache_misses, bind_avg_us,
	     (unsigned long long)t->ext_stats.renders_ok, (unsigned long long)t->ext_stats.renders_fail,
	     render_avg_us, t->ext_stats.render_us_max, (unsigned long long)t->ext_stats.combined_ops,
	     combined_avg_us, t->ext_stats.combined_us_max, (unsigned long long)t->ext_stats.state_saves);
	t->ext_stats.win_start_ns = now_ns;
	t->ext_stats.buffers_bound = 0;
	t->ext_stats.cache_hits = 0;
	t->ext_stats.cache_misses = 0;
	t->ext_stats.renders_ok = 0;
	t->ext_stats.renders_fail = 0;
	t->ext_stats.state_saves = 0;
	t->ext_stats.bind_us_sum = 0;
	t->ext_stats.render_us_sum = 0;
	t->ext_stats.render_us_max = 0;
	t->ext_stats.combined_ops = 0;
	t->ext_stats.combined_us_sum = 0;
	t->ext_stats.combined_us_max = 0;
}

static inline void ext_stats_maybe_flush(struct external_texture *t, uint64_t now_ns)
{
	if (!t->ext_stats.win_start_ns) {
		t->ext_stats.win_start_ns = now_ns;
		return;
	}
	if (now_ns > t->ext_stats.win_start_ns && (now_ns - t->ext_stats.win_start_ns) >= EXT_STATS_WINDOW_NS)
		ext_stats_flush(t, now_ns, "window");
}

static void drain_gl_errors(void)
{
	while (glGetError() != GL_NO_ERROR) {
	}
}

static bool should_log_throttled(struct interop_log_throttle *log)
{
	const uint64_t now = os_gettime_ns();
	log->count++;
	if (log->count <= 5 || log->last_ns == 0 || now < log->last_ns ||
	    (now - log->last_ns) >= UINT64_C(5000000000)) {
		log->last_ns = now;
		return true;
	}
	return false;
}

static inline void return_unconsumed_acquire_fence(int acquire_fence_fd, int *release_fence_fd)
{
	if (release_fence_fd)
		*release_fence_fd = acquire_fence_fd;
	else if (acquire_fence_fd >= 0)
		close(acquire_fence_fd);
}

static bool wait_fence_fd_cpu(struct external_texture *t, int *fence_fd_io)
{
	const int fence_fd = fence_fd_io ? *fence_fd_io : -1;
	if (fence_fd < 0)
		return true;
	struct pollfd pfd = {
		.fd = fence_fd,
		.events = POLLIN,
	};
	int ret;
	do {
		ret = poll(&pfd, 1, 1000);
	} while (ret < 0 && errno == EINTR);
	const int err = (ret < 0) ? errno : 0;
	if (ret > 0 && (pfd.revents & POLLIN) && !(pfd.revents & (POLLERR | POLLNVAL))) {
		close(fence_fd);
		*fence_fd_io = -1;
		return true;
	}
	if (should_log_throttled(&t->fence_poll_log)) {
		if (ret == 0) {
			blog(LOG_WARNING,
			     "Android interop: timed out waiting on acquire fence fd (count=%u)", t->fence_poll_log.count);
		} else if (ret < 0) {
			blog(LOG_WARNING,
			     "Android interop: poll on acquire fence fd failed (errno=%d count=%u)", err, t->fence_poll_log.count);
		} else {
			blog(LOG_WARNING,
			     "Android interop: acquire fence fd abnormal revents=0x%x (count=%u)",
			     (unsigned int)pfd.revents, t->fence_poll_log.count);
		}
	}
	return false;
}

static bool wait_acquire_fence(struct external_texture *t, int *acquire_fence_fd_io)
{
	const int acquire_fence_fd = acquire_fence_fd_io ? *acquire_fence_fd_io : -1;
	if (acquire_fence_fd < 0)
		return true;
	if (t->native_fence_sync && (t->wait_sync || t->client_wait_sync)) {
		/* Duplicate acquire_fence_fd for eglCreateSyncKHR. Per Khronos
		 * EGL_ANDROID_native_fence_sync (Issue 2), ownership of the passed fd
		 * transfers to EGL upon calling eglCreateSyncKHR regardless of whether
		 * it succeeds or fails. Do NOT close egl_fd on failure (closing a fd
		 * already closed by the driver risks closing a reused fd in another
		 * thread); keep *acquire_fence_fd_io open until wait succeeds so
		 * callers can return it as release fence if wait fails. */
		const int egl_fd = dup(acquire_fence_fd);
		if (egl_fd >= 0) {
			const EGLint attribs[] = {
				EGL_SYNC_NATIVE_FENCE_FD_ANDROID,
				egl_fd,
				EGL_NONE,
			};
			EGLSyncKHR sync = t->create_sync(t->egl_display, EGL_SYNC_NATIVE_FENCE_ANDROID, attribs);
			if (sync != EGL_NO_SYNC_KHR) {
				bool ready = false;
				if (t->wait_sync) {
					if (t->wait_sync(t->egl_display, sync, 0) == EGL_TRUE) {
						ready = true;
					} else {
						const EGLint err = eglGetError();
						if (should_log_throttled(&t->fence_wait_log)) {
							blog(LOG_WARNING,
							     "Android interop: eglWaitSyncKHR failed (0x%x count=%u)%s",
							     err, t->fence_wait_log.count,
							     t->client_wait_sync
								     ? "; falling back to eglClientWaitSyncKHR"
								     : "");
						}
					}
				}
				if (!ready && t->client_wait_sync) {
					const EGLint status =
						t->client_wait_sync(t->egl_display, sync, 0, 1000000000ULL);
					if (status == EGL_CONDITION_SATISFIED_KHR) {
						ready = true;
					} else {
						const EGLint err = (status == EGL_FALSE) ? eglGetError() : EGL_SUCCESS;
						if (should_log_throttled(&t->fence_client_wait_log)) {
							blog(LOG_WARNING,
							     "Android interop: eglClientWaitSyncKHR failed (status=0x%x err=0x%x count=%u)",
							     status, err, t->fence_client_wait_log.count);
						}
					}
				}
				t->destroy_sync(t->egl_display, sync);
				if (ready) {
					close(acquire_fence_fd);
					*acquire_fence_fd_io = -1;
				}
				return ready;
			}
			const EGLint create_err = eglGetError();
			if (should_log_throttled(&t->fence_create_log)) {
				blog(LOG_WARNING,
				     "Android interop: eglCreateSyncKHR(acquire fence) failed (0x%x count=%u); falling back to poll",
				     create_err, t->fence_create_log.count);
			}
		} else {
			const int dup_err = errno;
			if (should_log_throttled(&t->fence_dup_log)) {
				blog(LOG_WARNING,
				     "Android interop: dup(acquire fence fd) failed (errno=%d count=%u); falling back to poll",
				     dup_err, t->fence_dup_log.count);
			}
		}
	}
	return wait_fence_fd_cpu(t, acquire_fence_fd_io);
}

static int create_release_fence(struct external_texture *t)
{
	if (t->native_fence_sync) {
		EGLSyncKHR sync = t->create_sync(t->egl_display, EGL_SYNC_NATIVE_FENCE_ANDROID, NULL);
		if (sync != EGL_NO_SYNC_KHR) {
			/* Mandatory flush before eglDupNativeFenceFDANDROID per EGL_ANDROID_native_fence_sync. */
			glFlush();
			const EGLint fd = t->dup_native_fence_fd(t->egl_display, sync);
			t->destroy_sync(t->egl_display, sync);
			if (fd != EGL_NO_NATIVE_FENCE_FD_ANDROID && fd >= 0)
				return (int)fd;
			(void)eglGetError();
		} else {
			(void)eglGetError();
		}
	}
	glFinish();
	return -1;
}

gs_android_external_texture_t *device_android_external_texture_create_ex(gs_device_t *device, uint32_t width,
									 uint32_t height, enum gs_color_format format)
{
	if (format != GS_RGBA && format != GS_RGBA16F)
		format = GS_RGBA;
	if (!gl_android_has_gl_extension("GL_OES_EGL_image_external_essl3")) {
		blog(LOG_ERROR, "Android interop: external OES ESSL3 textures unavailable");
		return NULL;
	}
	EGLDisplay egl_display = eglGetCurrentDisplay();
	if (egl_display == EGL_NO_DISPLAY)
		egl_display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
	PFNEGLCREATEIMAGEKHRPROC create_image =
		(PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
	PFNEGLDESTROYIMAGEKHRPROC destroy_image =
		(PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
	if (egl_display == EGL_NO_DISPLAY || !create_image || !destroy_image || !glEGLImageTargetTexture2DOES) {
		blog(LOG_ERROR,
		     "Android interop: EGL image entry points unavailable (display=%p create=%p destroy=%p)",
		     (void *)egl_display, (void *)create_image, (void *)destroy_image);
		return NULL;
	}
	struct external_texture *t = bzalloc(sizeof(*t));
	t->width = width;
	t->height = height;
	t->format = format;
	t->color_mode = (format == GS_RGBA16F) ? GS_ANDROID_EXT_COLOR_SDR_16F : GS_ANDROID_EXT_COLOR_SRGB;
	t->max_over_sdr_white_nits = 1.0f;
	t->hlg_exponent = 0.2f;
	t->hdr_lw = 0.0f;
	t->hdr_lmax = 1000.0f;
	t->u_color_mode = -1;
	t->u_max_over_sdr = -1;
	t->u_hlg_exponent = -1;
	t->u_hdr_lw = -1;
	t->u_hdr_lmax = -1;
	t->egl_display = egl_display;
	t->create_image = create_image;
	t->destroy_image = destroy_image;
	t->import_path = IMPORT_UNKNOWN;

	const char *egl_exts = eglQueryString(egl_display, EGL_EXTENSIONS);
	const bool has_native_fence = gl_android_has_egl_extension(egl_exts, "EGL_ANDROID_native_fence_sync") &&
				      gl_android_has_egl_extension(egl_exts, "EGL_KHR_fence_sync");
	const bool has_wait_sync = gl_android_has_egl_extension(egl_exts, "EGL_KHR_wait_sync");
	t->create_sync = has_native_fence ? (PFNEGLCREATESYNCKHRPROC)eglGetProcAddress("eglCreateSyncKHR") : NULL;
	t->destroy_sync = has_native_fence ? (PFNEGLDESTROYSYNCKHRPROC)eglGetProcAddress("eglDestroySyncKHR") : NULL;
	t->client_wait_sync =
		has_native_fence ? (PFNEGLCLIENTWAITSYNCKHRPROC)eglGetProcAddress("eglClientWaitSyncKHR") : NULL;
	t->wait_sync = (has_native_fence && has_wait_sync)
			       ? (PFNEGLWAITSYNCKHRPROC)eglGetProcAddress("eglWaitSyncKHR")
			       : NULL;
	t->dup_native_fence_fd =
		has_native_fence ? (PFNEGLDUPNATIVEFENCEFDANDROIDPROC)eglGetProcAddress("eglDupNativeFenceFDANDROID")
				 : NULL;
	t->native_fence_sync = has_native_fence && t->create_sync && t->destroy_sync && t->dup_native_fence_fd;

	struct gl_state state;
	save_state(&state);
	glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
	t->output = device_texture_create(device, width, height, format, 1, NULL, GS_RENDER_TARGET);
	t->program = create_program(format == GS_RGBA16F ? external_fragment_hdr : external_fragment);
	if (!t->output || !t->program)
		goto fail;
	t->transform = glGetUniformLocation(t->program, "transform");
	t->image = glGetUniformLocation(t->program, "image");
	if (format == GS_RGBA16F) {
		t->u_color_mode = glGetUniformLocation(t->program, "color_mode");
		t->u_max_over_sdr = glGetUniformLocation(t->program, "max_over_sdr_white_nits");
		t->u_hlg_exponent = glGetUniformLocation(t->program, "hlg_exponent");
		t->u_hdr_lw = glGetUniformLocation(t->program, "hdr_lw");
		t->u_hdr_lmax = glGetUniformLocation(t->program, "hdr_lmax");
	}
	glGenTextures(1, &t->external);
	glBindTexture(GL_TEXTURE_EXTERNAL_OES, t->external);
	glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glGenVertexArrays(1, &t->vao);
	glGenFramebuffers(1, &t->fbo);
	glBindFramebuffer(GL_FRAMEBUFFER, t->fbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t->output->texture, 0);
	if (!t->external || !t->vao || glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE ||
	    glGetError() != GL_NO_ERROR)
		goto fail;
	restore_state(&state);
	if (t->native_fence_sync) {
		blog(LOG_INFO,
		     "Android interop: external texture %ux%u (%s) sync using EGL_ANDROID_native_fence_sync (gpu_wait=%s)",
		     t->width, t->height, format == GS_RGBA16F ? "RGBA16F" : "RGBA", t->wait_sync ? "yes" : "no");
	} else {
		blog(LOG_WARNING,
		     "Android interop: EGL_ANDROID_native_fence_sync unavailable; falling back to glFinish() sync");
	}
	return t;
fail:
	device_android_external_texture_destroy(t);
	restore_state(&state);
	return NULL;
}

gs_android_external_texture_t *device_android_external_texture_create(gs_device_t *device, uint32_t width,
								      uint32_t height)
{
	return device_android_external_texture_create_ex(device, width, height, GS_RGBA);
}

void device_android_external_texture_set_color_params(gs_android_external_texture_t *texture,
						      enum gs_android_external_color_mode mode,
						      float max_over_sdr_white_nits, float hlg_exponent, float hdr_lw,
						      float hdr_lmax)
{
	struct external_texture *t = texture;
	if (!t)
		return;
	t->color_mode = mode;
	t->max_over_sdr_white_nits = max_over_sdr_white_nits;
	t->hlg_exponent = hlg_exponent;
	t->hdr_lw = hdr_lw;
	t->hdr_lmax = hdr_lmax;
}

uint32_t device_android_external_texture_get_id(gs_android_external_texture_t *texture)
{
	return ((struct external_texture *)texture)->external;
}

static gs_texture_t *render_external_texture(struct external_texture *t, const float *transform, int acquire_fence_fd,
					     int *release_fence_fd, EGLImageKHR bind_image, bool allow_flush)
{
	const uint64_t t0 = os_gettime_ns();
	if (release_fence_fd)
		*release_fence_fd = -1;
	if (!wait_acquire_fence(t, &acquire_fence_fd)) {
		if (should_log_throttled(&t->render_skip_log)) {
			blog(LOG_WARNING,
			     "Android interop: skipping OES->2D render (%ux%u) because acquire fence wait failed (count=%u)",
			     t->width, t->height, t->render_skip_log.count);
		}
		return_unconsumed_acquire_fence(acquire_fence_fd, release_fence_fd);
		t->ext_stats.renders_fail++;
		if (allow_flush)
			ext_stats_maybe_flush(t, os_gettime_ns());
		return NULL;
	}

	struct gl_state state;
	save_state(&state);
	t->ext_stats.state_saves++;
	drain_gl_errors();
	device_android_gpu_stage_begin(t->output->device, GS_ANDROID_GPU_STAGE_OES);
	glBindFramebuffer(GL_FRAMEBUFFER, t->fbo);
	glViewport(0, 0, (GLsizei)t->width, (GLsizei)t->height);
	glDisable(GL_BLEND);
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_STENCIL_TEST);
	glDisable(GL_SCISSOR_TEST);
	glDisable(GL_CULL_FACE);
	glDisable(GL_RASTERIZER_DISCARD);
	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
	if (GLAD_GL_EXT_sRGB_write_control) {
		if (t->format == GS_RGBA16F)
			glDisable(GL_FRAMEBUFFER_SRGB_EXT);
		else
			glEnable(GL_FRAMEBUFFER_SRGB_EXT);
	}
	glUseProgram(t->program);
	glBindVertexArray(t->vao);
	glActiveTexture(GL_TEXTURE0);
	glBindSampler(0, 0);
	glBindTexture(GL_TEXTURE_EXTERNAL_OES, t->external);
	bool ok = true;
	if (bind_image != EGL_NO_IMAGE_KHR) {
		glEGLImageTargetTexture2DOES(GL_TEXTURE_EXTERNAL_OES, (GLeglImageOES)bind_image);
		const GLenum bind_err = glGetError();
		if (bind_err != GL_NO_ERROR) {
			ok = false;
			if (should_log_throttled(&t->image_bind_log)) {
				blog(LOG_ERROR, "Android interop: glEGLImageTargetTexture2DOES failed (0x%x count=%u)",
				     (unsigned int)bind_err, t->image_bind_log.count);
			}
		}
	}
	if (ok) {
		glUniform1i(t->image, 0);
		glUniformMatrix4fv(t->transform, 1, GL_FALSE, transform);
		if (t->format == GS_RGBA16F) {
			if (t->u_color_mode >= 0)
				glUniform1i(t->u_color_mode, (GLint)t->color_mode);
			if (t->u_max_over_sdr >= 0)
				glUniform1f(t->u_max_over_sdr, t->max_over_sdr_white_nits);
			if (t->u_hlg_exponent >= 0)
				glUniform1f(t->u_hlg_exponent, t->hlg_exponent);
			if (t->u_hdr_lw >= 0)
				glUniform1f(t->u_hdr_lw, t->hdr_lw);
			if (t->u_hdr_lmax >= 0)
				glUniform1f(t->u_hdr_lmax, t->hdr_lmax);
		}
		glDrawArrays(GL_TRIANGLES, 0, 3);
		const GLenum gl_err = glGetError();
		ok = gl_err == GL_NO_ERROR;
		if (!ok) {
			if (should_log_throttled(&t->render_gl_log)) {
				blog(LOG_WARNING, "Android interop: OES->2D render GL error 0x%x (size=%ux%u count=%u)",
				     (unsigned int)gl_err, t->width, t->height, t->render_gl_log.count);
			}
		}
	}
	device_android_gpu_stage_end(t->output->device, GS_ANDROID_GPU_STAGE_OES);
	if (release_fence_fd) {
		if (ok) {
			*release_fence_fd = create_release_fence(t);
		} else {
			glFinish();
			*release_fence_fd = -1;
		}
	}
	restore_state(&state);
	const uint64_t t1 = os_gettime_ns();
	const uint32_t elapsed_us = (uint32_t)((t1 > t0 ? (t1 - t0) : 0) / 1000ULL);
	t->ext_stats.render_us_sum += elapsed_us;
	if (elapsed_us > t->ext_stats.render_us_max)
		t->ext_stats.render_us_max = elapsed_us;
	if (ok)
		t->ext_stats.renders_ok++;
	else
		t->ext_stats.renders_fail++;
	if (allow_flush)
		ext_stats_maybe_flush(t, t1);
	return ok ? t->output : NULL;
}

gs_texture_t *device_android_external_texture_render(gs_android_external_texture_t *texture, const float *transform)
{
	return render_external_texture((struct external_texture *)texture, transform, -1, NULL, EGL_NO_IMAGE_KHR, true);
}

gs_texture_t *device_android_external_texture_render_fenced(gs_android_external_texture_t *texture,
							    const float *transform, int acquire_fence_fd,
							    int *release_fence_fd)
{
	if (!texture || !transform) {
		return_unconsumed_acquire_fence(acquire_fence_fd, release_fence_fd);
		return NULL;
	}
	if (release_fence_fd)
		*release_fence_fd = -1;
	return render_external_texture((struct external_texture *)texture, transform, acquire_fence_fd,
				       release_fence_fd, EGL_NO_IMAGE_KHR, true);
}

static EGLImageKHR resolve_external_egl_image(struct external_texture *t, void *hardware_buffer)
{
	if (!t || !t->external || !hardware_buffer)
		return EGL_NO_IMAGE_KHR;

	if (!t->buffer_entry_points_resolved) {
		t->buffer_entry_points_resolved = true;
		t->get_native_client_buffer =
			(PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC)eglGetProcAddress("eglGetNativeClientBufferANDROID");
		t->get_buffer_id = (pfn_ahardwarebuffer_get_id_t)dlsym(RTLD_DEFAULT, "AHardwareBuffer_getId");
	}

	AHardwareBuffer *hb = (AHardwareBuffer *)hardware_buffer;
	uint64_t hb_id = 0;
	const bool has_id = (t->get_buffer_id && t->get_buffer_id(hb, &hb_id) == 0);
	EGLImageKHR image = EGL_NO_IMAGE_KHR;
	for (size_t i = 0; i < EGL_IMAGE_CACHE_CAP; i++) {
		if (t->image_cache[i].image == EGL_NO_IMAGE_KHR || !t->image_cache[i].buffer)
			continue;
		const bool match = has_id ? (t->image_cache[i].has_id && t->image_cache[i].id == hb_id)
					  : (t->image_cache[i].buffer == hb);
		if (match) {
			image = t->image_cache[i].image;
			t->image_cache[i].last_use = ++t->cache_tick;
			t->ext_stats.cache_hits++;
			break;
		}
	}

	if (image == EGL_NO_IMAGE_KHR) {
		t->ext_stats.cache_misses++;
		/* EGL_IMAGE_PRESERVED_KHR is not part of EGL_ANDROID_image_native_buffer
		 * and the driver rejects it for AHardwareBuffers (EGL_BAD_PARAMETER), so
		 * no attributes are passed.
		 * Per EGL_ANDROID_image_native_buffer, ctx must be EGL_NO_CONTEXT and
		 * AHardwareBuffer is wrapped via eglGetNativeClientBufferANDROID. Probe
		 * spec-compliant paths first and only cache once a path succeeds so a
		 * transient first-buffer failure never locks out subsequent imports. */
		static const char *const import_names[4] = {
			"wrapped",
			"direct",
			"wrapped+context",
			"direct+context",
		};
		if (t->import_path == IMPORT_UNKNOWN) {
			EGLClientBuffer wrapped =
				t->get_native_client_buffer ? t->get_native_client_buffer(hb) : NULL;
			EGLContext ctx = eglGetCurrentContext();
			const struct {
				EGLClientBuffer buffer;
				EGLContext context;
			} variants[4] = {
				{wrapped, EGL_NO_CONTEXT},
				{(EGLClientBuffer)hb, EGL_NO_CONTEXT},
				{wrapped, ctx},
				{(EGLClientBuffer)hb, ctx},
			};
			EGLint errors[4] = {EGL_SUCCESS, EGL_SUCCESS, EGL_SUCCESS, EGL_SUCCESS};
			for (int i = 0; i < 4; i++) {
				if (!variants[i].buffer)
					continue;
				EGLImageKHR candidate = t->create_image(t->egl_display, variants[i].context,
									EGL_NATIVE_BUFFER_ANDROID,
									variants[i].buffer, NULL);
				if (candidate != EGL_NO_IMAGE_KHR) {
					t->import_path = (enum egl_image_import_path)i;
					blog(LOG_INFO, "Android interop: EGL image via %s for texture %ux%u",
					     import_names[i], t->width, t->height);
					image = candidate;
					break;
				}
				errors[i] = eglGetError();
			}
			if (t->import_path == IMPORT_UNKNOWN) {
				if (should_log_throttled(&t->image_probe_log)) {
					AHardwareBuffer_Desc desc = {0};
					AHardwareBuffer_describe(hb, &desc);
					blog(LOG_ERROR,
					     "Android interop: no EGL image path for %ux%u stride=%u format=%u usage=0x%llx "
					     "(errs: wrapped=0x%x direct=0x%x wrapped+ctx=0x%x direct+ctx=0x%x count=%u)",
					     desc.width, desc.height, desc.stride, desc.format,
					     (unsigned long long)desc.usage, errors[0], errors[1], errors[2],
					     errors[3], t->image_probe_log.count);
				}
				return EGL_NO_IMAGE_KHR;
			}
		} else {
			const bool use_wrapped = (t->import_path == IMPORT_WRAPPED_NO_CTX || t->import_path == IMPORT_WRAPPED_CTX);
			const bool use_ctx = (t->import_path == IMPORT_WRAPPED_CTX || t->import_path == IMPORT_DIRECT_CTX);
			EGLClientBuffer client =
				(use_wrapped && t->get_native_client_buffer) ? t->get_native_client_buffer(hb)
									     : (EGLClientBuffer)hb;
			const EGLContext ctx = use_ctx ? eglGetCurrentContext() : EGL_NO_CONTEXT;
			if (client)
				image = t->create_image(t->egl_display, ctx, EGL_NATIVE_BUFFER_ANDROID, client, NULL);
			if (image == EGL_NO_IMAGE_KHR) {
				const EGLint err = client ? eglGetError() : EGL_BAD_PARAMETER;
				if (should_log_throttled(&t->image_import_log)) {
					AHardwareBuffer_Desc desc = {0};
					AHardwareBuffer_describe(hb, &desc);
					blog(LOG_WARNING,
					     "Android interop: EGL image via %s failed (0x%x client=%p) for %ux%u "
					     "stride=%u format=%u usage=0x%llx (count=%u)",
					     import_names[t->import_path], err, (void *)client, desc.width, desc.height,
					     desc.stride, desc.format, (unsigned long long)desc.usage,
					     t->image_import_log.count);
				}
				return EGL_NO_IMAGE_KHR;
			}
		}

		size_t slot = 0;
		for (size_t i = 0; i < EGL_IMAGE_CACHE_CAP; i++) {
			if (!t->image_cache[i].buffer) {
				slot = i;
				break;
			}
			if (t->image_cache[i].last_use < t->image_cache[slot].last_use)
				slot = i;
		}
		if (t->image_cache[slot].image != EGL_NO_IMAGE_KHR)
			t->destroy_image(t->egl_display, t->image_cache[slot].image);
		if (t->image_cache[slot].buffer)
			AHardwareBuffer_release(t->image_cache[slot].buffer);
		AHardwareBuffer_acquire(hb);
		t->image_cache[slot].buffer = hb;
		t->image_cache[slot].id = hb_id;
		t->image_cache[slot].has_id = has_id;
		t->image_cache[slot].image = image;
		t->image_cache[slot].last_use = ++t->cache_tick;
	}

	return image;
}

static bool set_buffer_internal(struct external_texture *t, void *hardware_buffer, bool allow_flush)
{
	if (!t || !t->external || !hardware_buffer)
		return false;
	const uint64_t t0 = os_gettime_ns();
	EGLImageKHR image = resolve_external_egl_image(t, hardware_buffer);
	if (image == EGL_NO_IMAGE_KHR)
		return false;

	GLenum gl_err = GL_NO_ERROR;
	if (p1a_merged_enabled()) {
		GLint prev_external = 0;
		glGetIntegerv(GL_TEXTURE_BINDING_EXTERNAL_OES, &prev_external);
		drain_gl_errors();
		glBindTexture(GL_TEXTURE_EXTERNAL_OES, t->external);
		glEGLImageTargetTexture2DOES(GL_TEXTURE_EXTERNAL_OES, (GLeglImageOES)image);
		gl_err = glGetError();
		glBindTexture(GL_TEXTURE_EXTERNAL_OES, (GLuint)prev_external);
	} else {
		struct gl_state state;
		save_state(&state);
		t->ext_stats.state_saves++;
		drain_gl_errors();
		glBindTexture(GL_TEXTURE_EXTERNAL_OES, t->external);
		glEGLImageTargetTexture2DOES(GL_TEXTURE_EXTERNAL_OES, (GLeglImageOES)image);
		gl_err = glGetError();
		restore_state(&state);
	}
	const bool ok = gl_err == GL_NO_ERROR;
	const uint64_t t1 = os_gettime_ns();
	t->ext_stats.buffers_bound++;
	t->ext_stats.bind_us_sum += (t1 > t0 ? (t1 - t0) : 0) / 1000ULL;
	if (allow_flush)
		ext_stats_maybe_flush(t, t1);
	if (!ok) {
		if (should_log_throttled(&t->image_bind_log)) {
			blog(LOG_ERROR, "Android interop: glEGLImageTargetTexture2DOES failed (0x%x count=%u)",
			     (unsigned int)gl_err, t->image_bind_log.count);
		}
	}
	return ok;
}

bool device_android_external_texture_set_buffer(gs_android_external_texture_t *texture, void *hardware_buffer)
{
	return set_buffer_internal((struct external_texture *)texture, hardware_buffer, true);
}

gs_texture_t *device_android_external_texture_render_buffer_fenced(gs_android_external_texture_t *texture,
								   void *hardware_buffer, const float *transform,
								   int acquire_fence_fd, int *release_fence_fd)
{
	struct external_texture *t = texture;
	if (!t || !t->external || !hardware_buffer || !transform) {
		return_unconsumed_acquire_fence(acquire_fence_fd, release_fence_fd);
		return NULL;
	}
	if (release_fence_fd)
		*release_fence_fd = -1;
	const uint64_t op_t0 = os_gettime_ns();
	gs_texture_t *result = NULL;
	if (!p1a_merged_enabled()) {
		if (!set_buffer_internal(t, hardware_buffer, false)) {
			return_unconsumed_acquire_fence(acquire_fence_fd, release_fence_fd);
		} else {
			result = render_external_texture(t, transform, acquire_fence_fd, release_fence_fd,
							 EGL_NO_IMAGE_KHR, false);
		}
	} else {
		EGLImageKHR image = resolve_external_egl_image(t, hardware_buffer);
		const uint64_t t_res = os_gettime_ns();
		t->ext_stats.buffers_bound++;
		t->ext_stats.bind_us_sum += (t_res > op_t0 ? (t_res - op_t0) : 0) / 1000ULL;
		if (image == EGL_NO_IMAGE_KHR) {
			return_unconsumed_acquire_fence(acquire_fence_fd, release_fence_fd);
		} else {
			result = render_external_texture(t, transform, acquire_fence_fd, release_fence_fd, image,
							 false);
		}
	}
	const uint64_t op_t1 = os_gettime_ns();
	const uint32_t op_us = (uint32_t)((op_t1 > op_t0 ? (op_t1 - op_t0) : 0) / 1000ULL);
	t->ext_stats.combined_ops++;
	t->ext_stats.combined_us_sum += op_us;
	if (op_us > t->ext_stats.combined_us_max)
		t->ext_stats.combined_us_max = op_us;
	ext_stats_maybe_flush(t, op_t1);
	return result;
}

void device_android_external_texture_destroy(gs_android_external_texture_t *texture)
{
	struct external_texture *t = texture;
	if (!t)
		return;
	ext_stats_flush(t, os_gettime_ns(), "destroy");
	for (size_t i = 0; i < EGL_IMAGE_CACHE_CAP; i++) {
		if (t->image_cache[i].buffer) {
			if (t->image_cache[i].image != EGL_NO_IMAGE_KHR && t->destroy_image &&
			    t->egl_display != EGL_NO_DISPLAY)
				t->destroy_image(t->egl_display, t->image_cache[i].image);
			AHardwareBuffer_release(t->image_cache[i].buffer);
		}
		t->image_cache[i].image = EGL_NO_IMAGE_KHR;
		t->image_cache[i].buffer = NULL;
	}
	if (t->fbo)
		glDeleteFramebuffers(1, &t->fbo);
	if (t->vao)
		glDeleteVertexArrays(1, &t->vao);
	if (t->external)
		glDeleteTextures(1, &t->external);
	if (t->program)
		glDeleteProgram(t->program);
	gs_texture_destroy(t->output);
	bfree(t);
}

/* ---------------- Zero-copy AHardwareBuffer -> GL_TEXTURE_2D binding ---------------- */

#define AHB_TEX2D_CACHE_CAP 8

struct ahb_tex2d_cache {
	EGLDisplay display;
	PFNEGLCREATEIMAGEKHRPROC create_image;
	PFNEGLDESTROYIMAGEKHRPROC destroy_image;
	PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC get_native_client_buffer;
	pfn_ahardwarebuffer_get_id_t get_buffer_id;
	struct {
		AHardwareBuffer *buffer;
		uint64_t id;
		bool has_id;
		EGLImageKHR image;
		uint64_t last_use;
	} entries[AHB_TEX2D_CACHE_CAP];
	uint64_t tick;
	bool logged_active;
	struct {
		uint64_t win_start_ns;
		uint64_t binds;
		uint64_t hits;
		uint64_t misses;
		uint64_t bind_us_sum;
		uint32_t bind_us_max;
		uint32_t gate_counter;
		bool enabled;
	} stats;
};

static bool ahb_tex2d_stats_enabled(void)
{
	char val[PROP_VALUE_MAX] = {0};
	return __system_property_get("debug.obs.display_stats", val) > 0 && strcmp(val, "1") == 0;
}

static void ahb_tex2d_stats_maybe_flush(struct ahb_tex2d_cache *c, uint32_t width, uint32_t height, uint64_t now_ns)
{
	if (++c->stats.gate_counter >= 60) {
		c->stats.gate_counter = 0;
		const bool en = ahb_tex2d_stats_enabled();
		if (en != c->stats.enabled) {
			memset(&c->stats, 0, sizeof(c->stats));
			c->stats.enabled = en;
		}
	}
	if (!c->stats.enabled)
		return;
	if (!c->stats.win_start_ns) {
		c->stats.win_start_ns = now_ns;
		return;
	}
	if (now_ns <= c->stats.win_start_ns || (now_ns - c->stats.win_start_ns) < EXT_STATS_WINDOW_NS)
		return;
	const uint64_t elapsed_ms = (now_ns - c->stats.win_start_ns) / UINT64_C(1000000);
	const uint32_t avg_us = c->stats.binds ? (uint32_t)(c->stats.bind_us_sum / c->stats.binds) : 0;
	blog(LOG_INFO,
	     "Android AHB tex2d stats (%ux%u, win=%llums): binds=%llu(hit=%llu miss=%llu avg=%uus max=%uus)",
	     width, height, (unsigned long long)elapsed_ms, (unsigned long long)c->stats.binds,
	     (unsigned long long)c->stats.hits, (unsigned long long)c->stats.misses, avg_us, c->stats.bind_us_max);
	c->stats.win_start_ns = now_ns;
	c->stats.binds = 0;
	c->stats.hits = 0;
	c->stats.misses = 0;
	c->stats.bind_us_sum = 0;
	c->stats.bind_us_max = 0;
}

void gl_android_texture_destroy_ahb_cache(void *ptr)
{
	struct ahb_tex2d_cache *c = (struct ahb_tex2d_cache *)ptr;
	if (!c)
		return;
	for (size_t i = 0; i < AHB_TEX2D_CACHE_CAP; i++) {
		if (c->entries[i].image != EGL_NO_IMAGE_KHR && c->destroy_image && c->display != EGL_NO_DISPLAY)
			c->destroy_image(c->display, c->entries[i].image);
		if (c->entries[i].buffer)
			AHardwareBuffer_release(c->entries[i].buffer);
	}
	bfree(c);
}

static void ahb_tex2d_trip_circuit_breaker(struct gs_texture_2d *tex2d, bool sync_gpu)
{
	tex2d->ahb_unsupported = true;
	if (sync_gpu || tex2d->ahb_bound)
		glFinish();
	if (tex2d->ahb_cache) {
		gl_android_texture_destroy_ahb_cache(tex2d->ahb_cache);
		tex2d->ahb_cache = NULL;
	}
}

bool device_android_texture_bind_hardware_buffer(gs_texture_t *tex, void *hardware_buffer)
{
	if (!tex || tex->type != GS_TEXTURE_2D || !hardware_buffer)
		return false;
	struct gs_texture_2d *tex2d = (struct gs_texture_2d *)tex;
	if (tex2d->ahb_unsupported || !tex2d->base.texture)
		return false;

	struct ahb_tex2d_cache *c = (struct ahb_tex2d_cache *)tex2d->ahb_cache;
	if (!c) {
		EGLDisplay display = eglGetCurrentDisplay();
		PFNEGLCREATEIMAGEKHRPROC create_image =
			(PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
		PFNEGLDESTROYIMAGEKHRPROC destroy_image =
			(PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
		PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC get_client =
			(PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC)eglGetProcAddress("eglGetNativeClientBufferANDROID");
		if (display == EGL_NO_DISPLAY || !create_image || !destroy_image || !get_client ||
		    !glEGLImageTargetTexture2DOES) {
			tex2d->ahb_unsupported = true;
			return false;
		}
		c = bzalloc(sizeof(*c));
		if (!c)
			return false;
		c->display = display;
		c->create_image = create_image;
		c->destroy_image = destroy_image;
		c->get_native_client_buffer = get_client;
		c->get_buffer_id = (pfn_ahardwarebuffer_get_id_t)dlsym(RTLD_DEFAULT, "AHardwareBuffer_getId");
		for (size_t i = 0; i < AHB_TEX2D_CACHE_CAP; i++)
			c->entries[i].image = EGL_NO_IMAGE_KHR;
		tex2d->ahb_cache = c;
	}

	const uint64_t t0 = os_gettime_ns();
	AHardwareBuffer *hb = (AHardwareBuffer *)hardware_buffer;
	uint64_t hb_id = 0;
	const bool has_id = (c->get_buffer_id && c->get_buffer_id(hb, &hb_id) == 0);
	EGLImageKHR image = EGL_NO_IMAGE_KHR;
	bool cache_hit = false;
	for (size_t i = 0; i < AHB_TEX2D_CACHE_CAP; i++) {
		if (c->entries[i].image == EGL_NO_IMAGE_KHR || !c->entries[i].buffer)
			continue;
		const bool match = has_id ? (c->entries[i].has_id && c->entries[i].id == hb_id)
					  : (c->entries[i].buffer == hb);
		if (match) {
			image = c->entries[i].image;
			c->entries[i].last_use = ++c->tick;
			cache_hit = true;
			break;
		}
	}

	if (image == EGL_NO_IMAGE_KHR) {
		EGLClientBuffer client = c->get_native_client_buffer(hb);
		if (!client)
			return false;
		image = c->create_image(c->display, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, client, NULL);
		if (image == EGL_NO_IMAGE_KHR) {
			blog(LOG_WARNING, "Android interop: AHB->GL_TEXTURE_2D eglCreateImageKHR failed (0x%x)",
			     eglGetError());
			ahb_tex2d_trip_circuit_breaker(tex2d, false);
			return false;
		}
		size_t slot = 0;
		for (size_t i = 0; i < AHB_TEX2D_CACHE_CAP; i++) {
			if (!c->entries[i].buffer) {
				slot = i;
				break;
			}
			if (c->entries[i].last_use < c->entries[slot].last_use)
				slot = i;
		}
		if (c->entries[slot].image != EGL_NO_IMAGE_KHR)
			c->destroy_image(c->display, c->entries[slot].image);
		if (c->entries[slot].buffer)
			AHardwareBuffer_release(c->entries[slot].buffer);
		AHardwareBuffer_acquire(hb);
		c->entries[slot].buffer = hb;
		c->entries[slot].id = hb_id;
		c->entries[slot].has_id = has_id;
		c->entries[slot].image = image;
		c->entries[slot].last_use = ++c->tick;
	}

	while (glGetError() != GL_NO_ERROR)
		;
	GLint prev_tex = 0;
	glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex);
	glBindTexture(GL_TEXTURE_2D, tex2d->base.texture);
	glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, (GLeglImageOES)image);
	const GLenum err = glGetError();
	glBindTexture(GL_TEXTURE_2D, (GLuint)prev_tex);
	if (err != GL_NO_ERROR) {
		blog(LOG_WARNING,
		     "Android interop: glEGLImageTargetTexture2DOES(GL_TEXTURE_2D) failed (0x%x); falling back to PBO",
		     err);
		ahb_tex2d_trip_circuit_breaker(tex2d, false);
		return false;
	}
	tex2d->ahb_bound = true;
	const uint64_t t1 = os_gettime_ns();
	const uint32_t bind_us = (uint32_t)((t1 > t0 ? (t1 - t0) : 0) / 1000ULL);
	c->stats.binds++;
	if (cache_hit)
		c->stats.hits++;
	else
		c->stats.misses++;
	c->stats.bind_us_sum += bind_us;
	if (bind_us > c->stats.bind_us_max)
		c->stats.bind_us_max = bind_us;
	ahb_tex2d_stats_maybe_flush(c, tex2d->width, tex2d->height, t1);
	if (!c->logged_active) {
		c->logged_active = true;
		blog(LOG_INFO, "Android interop: AHardwareBuffer->GL_TEXTURE_2D zero-copy active (%ux%u)",
		     tex2d->width, tex2d->height);
	}
	return true;
}

int device_android_create_native_fence_fd(void)
{
	EGLDisplay display = eglGetCurrentDisplay();
	if (display == EGL_NO_DISPLAY)
		return -1;
	static PFNEGLCREATESYNCKHRPROC s_create_sync = NULL;
	static PFNEGLDESTROYSYNCKHRPROC s_destroy_sync = NULL;
	static PFNEGLDUPNATIVEFENCEFDANDROIDPROC s_dup_fence_fd = NULL;
	static bool s_resolved = false;
	if (!s_resolved) {
		s_resolved = true;
		const char *exts = eglQueryString(display, EGL_EXTENSIONS);
		if (exts && strstr(exts, "EGL_ANDROID_native_fence_sync")) {
			s_create_sync = (PFNEGLCREATESYNCKHRPROC)eglGetProcAddress("eglCreateSyncKHR");
			s_destroy_sync = (PFNEGLDESTROYSYNCKHRPROC)eglGetProcAddress("eglDestroySyncKHR");
			s_dup_fence_fd =
				(PFNEGLDUPNATIVEFENCEFDANDROIDPROC)eglGetProcAddress("eglDupNativeFenceFDANDROID");
		}
	}
	if (!s_create_sync || !s_destroy_sync || !s_dup_fence_fd)
		return -1;
	EGLSyncKHR sync = s_create_sync(display, EGL_SYNC_NATIVE_FENCE_ANDROID, NULL);
	if (sync == EGL_NO_SYNC_KHR)
		return -1;
	glFlush();
	int fd = s_dup_fence_fd(display, sync);
	s_destroy_sync(display, sync);
	return fd == EGL_NO_NATIVE_FENCE_FD_ANDROID ? -1 : fd;
}

void device_android_texture_disable_ahb(gs_texture_t *tex)
{
	if (!tex || tex->type != GS_TEXTURE_2D)
		return;
	struct gs_texture_2d *tex2d = (struct gs_texture_2d *)tex;
	if (!tex2d->ahb_unsupported) {
		blog(LOG_WARNING,
		     "Android interop: native fence unavailable for AHB->GL_TEXTURE_2D; synchronizing once and "
		     "falling back to PBO");
	}
	/* Ensure GPU sampling of the current AHB has finished before CPU re-lock,
	 * and release cached EGLImages/AHardwareBuffers immediately. */
	ahb_tex2d_trip_circuit_breaker(tex2d, true);
}

bool device_android_texture_last_upload_failed(gs_texture_t *tex)
{
	if (!tex || tex->type != GS_TEXTURE_2D)
		return false;
	return ((struct gs_texture_2d *)tex)->last_upload_failed;
}
