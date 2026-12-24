/******************************************************************************
    Copyright (C) 2023 by Lain Bailey <lain@obsproject.com>

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program.  If not, see <http://www.gnu.org/licenses/>.
******************************************************************************/

#include "gl-subsystem.h"

static bool upload_texture_2d(struct gs_texture_2d *tex, const uint8_t **data)
{
	uint32_t row_size = tex->width * gs_get_format_bpp(tex->base.format);
	uint32_t tex_size = tex->height * row_size / 8;
	uint32_t num_levels = tex->base.levels;
	bool compressed = gs_is_compressed_format(tex->base.format);
	bool success;

	if (!num_levels)
		num_levels = gs_get_total_levels(tex->width, tex->height, 1);

	if (!gl_bind_texture(GL_TEXTURE_2D, tex->base.texture))
		return false;

	success = gl_init_face(GL_TEXTURE_2D, tex->base.gl_type, num_levels, tex->base.gl_format,
			       tex->base.gl_internal_format, compressed, tex->width, tex->height, tex_size, &data,
			       gs_format_needs_rb_swap(tex->base.format));

	if (!gl_tex_param_i(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, num_levels - 1))
		success = false;
	if (!gl_bind_texture(GL_TEXTURE_2D, 0))
		success = false;

	return success;
}

static bool create_pixel_unpack_buffer(struct gs_texture_2d *tex)
{
	GLsizeiptr size;
	bool success = true;

	size = tex->width * gs_get_format_bpp(tex->base.format);
	if (!gs_is_compressed_format(tex->base.format)) {
		size /= 8;
		size = (size + 3) & 0xFFFFFFFC;
		size *= tex->height;
	} else {
		size *= tex->height;
		size /= 8;
	}

#if defined(__ANDROID__)
	if (!gl_gen_buffers(GS_ANDROID_PBO_RING_SIZE, tex->unpack_buffers))
		return false;

	for (uint32_t i = 0; i < GS_ANDROID_PBO_RING_SIZE; i++) {
		if (!gl_bind_buffer(GL_PIXEL_UNPACK_BUFFER, tex->unpack_buffers[i])) {
			success = false;
			break;
		}
		glBufferData(GL_PIXEL_UNPACK_BUFFER, size, 0, GL_STREAM_DRAW);
		if (!gl_success("glBufferData")) {
			success = false;
			break;
		}
	}
	tex->unpack_index = 0;
#else
	if (!gl_gen_buffers(1, &tex->unpack_buffer))
		return false;

	if (!gl_bind_buffer(GL_PIXEL_UNPACK_BUFFER, tex->unpack_buffer))
		return false;

	glBufferData(GL_PIXEL_UNPACK_BUFFER, size, 0, GL_DYNAMIC_DRAW);
	if (!gl_success("glBufferData"))
		success = false;
#endif

	if (!gl_bind_buffer(GL_PIXEL_UNPACK_BUFFER, 0))
		success = false;

	return success;
}

gs_texture_t *device_texture_create(gs_device_t *device, uint32_t width, uint32_t height,
				    enum gs_color_format color_format, uint32_t levels, const uint8_t **data,
				    uint32_t flags)
{
	const GLenum internal_format = convert_gs_internal_format(color_format);
#ifdef __ANDROID__
	if (internal_format == GL_NONE) {
		blog(LOG_ERROR, "device_texture_create: unsupported GLES format %d", color_format);
		return NULL;
	}
#endif

	struct gs_texture_2d *tex = bzalloc(sizeof(struct gs_texture_2d));
	tex->base.device = device;
	tex->base.type = GS_TEXTURE_2D;
	tex->base.format = color_format;
	tex->base.levels = levels;
	tex->base.gl_format = convert_gs_upload_format(color_format);
	tex->base.gl_internal_format = internal_format;
	tex->base.gl_type = get_gl_format_type(color_format);
	tex->base.gl_target = GL_TEXTURE_2D;
	tex->base.is_dynamic = (flags & GS_DYNAMIC) != 0;
	tex->base.is_render_target = (flags & GS_RENDER_TARGET) != 0;
	tex->base.is_dummy = (flags & GS_GL_DUMMYTEX) != 0;
	tex->base.gen_mipmaps = (flags & GS_BUILD_MIPMAPS) != 0;
	tex->width = width;
	tex->height = height;

	if (!gl_gen_textures(1, &tex->base.texture))
		goto fail;

	if (!tex->base.is_dummy) {
		if (tex->base.is_dynamic && !create_pixel_unpack_buffer(tex))
			goto fail;
		if (!upload_texture_2d(tex, data))
			goto fail;
	} else {
		if (!gl_bind_texture(GL_TEXTURE_2D, tex->base.texture))
			goto fail;

		bool did_init = gl_tex_param_i(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);

		bool did_unbind = gl_bind_texture(GL_TEXTURE_2D, 0);
		if (!did_init || !did_unbind)
			goto fail;
	}

	return (gs_texture_t *)tex;

fail:
	gs_texture_destroy((gs_texture_t *)tex);
	blog(LOG_ERROR, "device_texture_create (GL) failed");
	return NULL;
}

static inline bool is_texture_2d(const gs_texture_t *tex, const char *func)
{
	bool is_tex2d = tex->type == GS_TEXTURE_2D;
	if (!is_tex2d)
		blog(LOG_ERROR, "%s (GL) failed:  Not a 2D texture", func);
	return is_tex2d;
}

void gs_texture_destroy(gs_texture_t *tex)
{
	if (!tex)
		return;

	if (tex->device) {
		for (int i = 0; i < GS_MAX_TEXTURES; i++)
			if (tex->device->cur_textures[i] == tex)
				tex->device->cur_textures[i] = NULL;
		if (tex->device->cur_render_target == tex || (tex->fbo && tex->device->cur_fbo == tex->fbo)) {
			device_set_render_target(tex->device, NULL, NULL);
			if (tex->fbo && tex->device->cur_fbo == tex->fbo) {
				gl_bind_framebuffer(GL_DRAW_FRAMEBUFFER, 0);
				tex->device->cur_fbo = NULL;
			}
		}
	}

	if (tex->cur_sampler)
		gs_samplerstate_destroy(tex->cur_sampler);

	if (!tex->is_dummy && tex->is_dynamic) {
		if (tex->type == GS_TEXTURE_2D) {
			struct gs_texture_2d *tex2d = (struct gs_texture_2d *)tex;
#if defined(__ANDROID__)
			for (uint32_t i = 0; i < GS_ANDROID_PBO_RING_SIZE; i++) {
				if (tex2d->unpack_buffers[i]) {
					gl_delete_buffers(1, &tex2d->unpack_buffers[i]);
					tex2d->unpack_buffers[i] = 0;
				}
			}
			if (tex2d->rb_swap_buf) {
				bfree(tex2d->rb_swap_buf);
				tex2d->rb_swap_buf = NULL;
				tex2d->rb_swap_size = 0;
			}
#else
			if (tex2d->unpack_buffer)
				gl_delete_buffers(1, &tex2d->unpack_buffer);
#endif
		} else if (tex->type == GS_TEXTURE_3D) {
			struct gs_texture_3d *tex3d = (struct gs_texture_3d *)tex;
			if (tex3d->unpack_buffer)
				gl_delete_buffers(1, &tex3d->unpack_buffer);
		}
	}

#if defined(__ANDROID__)
	if (tex->type == GS_TEXTURE_2D) {
		struct gs_texture_2d *tex2d = (struct gs_texture_2d *)tex;
		if (tex2d->ahb_cache) {
			gl_android_texture_destroy_ahb_cache(tex2d->ahb_cache);
			tex2d->ahb_cache = NULL;
		}
	}
#endif

	if (tex->texture)
		gl_delete_textures(1, &tex->texture);

	if (tex->fbo)
		fbo_info_destroy(tex->fbo);

	bfree(tex);
}

uint32_t gs_texture_get_width(const gs_texture_t *tex)
{
	const struct gs_texture_2d *tex2d = (const struct gs_texture_2d *)tex;
	if (!is_texture_2d(tex, "gs_texture_get_width"))
		return 0;

	return tex2d->width;
}

uint32_t gs_texture_get_height(const gs_texture_t *tex)
{
	const struct gs_texture_2d *tex2d = (const struct gs_texture_2d *)tex;
	if (!is_texture_2d(tex, "gs_texture_get_height"))
		return 0;

	return tex2d->height;
}

enum gs_color_format gs_texture_get_color_format(const gs_texture_t *tex)
{
	return tex->format;
}

bool gs_texture_map(gs_texture_t *tex, uint8_t **ptr, uint32_t *linesize)
{
	struct gs_texture_2d *tex2d = (struct gs_texture_2d *)tex;

	if (!is_texture_2d(tex, "gs_texture_map"))
		goto fail;

#if defined(__ANDROID__)
	tex2d->last_upload_failed = false;
#endif

	if (!tex2d->base.is_dynamic) {
		blog(LOG_ERROR, "Texture is not dynamic");
		goto fail;
	}

	*linesize = tex2d->width * gs_get_format_bpp(tex->format) / 8;
	*linesize = (*linesize + 3) & 0xFFFFFFFC;

#if defined(__ANDROID__)
	tex2d->unpack_index = (tex2d->unpack_index + 1) % GS_ANDROID_PBO_RING_SIZE;

	/* BGRA 纹理在 Android GLES 上需要 R/B 换序后再传给 GL_RGBA。
	 * 避免把 GPU PBO 以 GL_READ_WRITE 映射回 CPU（读取非缓存 GPU 内存极慢，
	 * 1080p YUYV 每帧 4.15MB 会吃掉 ~6ms）：map 阶段先返回可缓存的 CPU 暂存区，
	 * unmap 时再用 NEON 边换序边单向写入 GL_WRITE_ONLY PBO。 */
	if (gs_format_needs_rb_swap(tex->format)) {
		const size_t total = (size_t)(*linesize) * (size_t)tex2d->height;
		if (!tex2d->rb_swap_buf || tex2d->rb_swap_size != total) {
			bfree(tex2d->rb_swap_buf);
			tex2d->rb_swap_buf = bmalloc(total);
			tex2d->rb_swap_size = tex2d->rb_swap_buf ? total : 0;
		}
		if (!tex2d->rb_swap_buf)
			goto fail;
		*ptr = tex2d->rb_swap_buf;
		return true;
	}

	if (!gl_bind_buffer(GL_PIXEL_UNPACK_BUFFER, tex2d->unpack_buffers[tex2d->unpack_index]))
		goto fail;
#else
	if (!gl_bind_buffer(GL_PIXEL_UNPACK_BUFFER, tex2d->unpack_buffer))
		goto fail;
#endif

	*ptr = gl_map_buffer(GL_PIXEL_UNPACK_BUFFER, GL_WRITE_ONLY);
	if (!gl_success("glMapBuffer"))
		goto fail;

	gl_bind_buffer(GL_PIXEL_UNPACK_BUFFER, 0);
	return true;

fail:
#if defined(__ANDROID__)
	if (tex && tex->type == GS_TEXTURE_2D)
		tex2d->last_upload_failed = true;
#endif
	blog(LOG_ERROR, "gs_texture_map (GL) failed");
	return false;
}

void gs_texture_unmap(gs_texture_t *tex)
{
	struct gs_texture_2d *tex2d = (struct gs_texture_2d *)tex;
	if (!is_texture_2d(tex, "gs_texture_unmap"))
		goto failed;

#if defined(__ANDROID__)
	if (!gl_bind_buffer(GL_PIXEL_UNPACK_BUFFER, tex2d->unpack_buffers[tex2d->unpack_index]))
		goto failed;
#else
	if (!gl_bind_buffer(GL_PIXEL_UNPACK_BUFFER, tex2d->unpack_buffer))
		goto failed;
#endif

#if defined(__ANDROID__)
	if (gs_format_needs_rb_swap(tex->format) && tex2d->rb_swap_buf && tex2d->rb_swap_size > 0) {
		uint8_t *dst = gl_map_buffer(GL_PIXEL_UNPACK_BUFFER, GL_WRITE_ONLY);
		if (!dst || !gl_success("glMapBuffer")) {
			if (dst)
				glUnmapBuffer(GL_PIXEL_UNPACK_BUFFER);
			goto failed;
		}
		gl_swap_rb_bgra(dst, tex2d->rb_swap_buf, tex2d->rb_swap_size / 4);
		glUnmapBuffer(GL_PIXEL_UNPACK_BUFFER);
		if (!gl_success("glUnmapBuffer"))
			goto failed;
	} else {
		glUnmapBuffer(GL_PIXEL_UNPACK_BUFFER);
		if (!gl_success("glUnmapBuffer"))
			goto failed;
	}
#else
	glUnmapBuffer(GL_PIXEL_UNPACK_BUFFER);
	if (!gl_success("glUnmapBuffer"))
		goto failed;
#endif

#if defined(__ANDROID__)
	/* If this texture was previously bound to an AHardwareBuffer via EGLImage,
	 * calling glTexSubImage2D on the same GL texture handle silently overwrites
	 * the previous AHardwareBuffer on both Adreno and Mali. Recreate a fresh
	 * independent GL texture handle and storage before PBO upload. */
	if (tex2d->ahb_bound) {
		GLuint fresh = 0;
		if (!gl_gen_textures(1, &fresh))
			goto failed;
		if (!gl_bind_texture(GL_TEXTURE_2D, fresh)) {
			gl_delete_textures(1, &fresh);
			goto failed;
		}
		glTexImage2D(GL_TEXTURE_2D, 0, tex->gl_internal_format, tex2d->width, tex2d->height, 0,
			     tex->gl_format, tex->gl_type, 0);
		if (!gl_success("glTexImage2D")) {
			gl_bind_texture(GL_TEXTURE_2D, 0);
			gl_delete_textures(1, &fresh);
			goto failed;
		}
		uint32_t num_levels = tex->levels ? tex->levels : gs_get_total_levels(tex2d->width, tex2d->height, 1);
		gl_tex_param_i(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, num_levels - 1);
		gl_delete_textures(1, &tex2d->base.texture);
		tex2d->base.texture = fresh;
		tex2d->ahb_bound = false;
		/* Reset cached sampler state so load_texture_sampler() re-applies wrap/filter
		 * parameters (e.g. CLAMP_TO_EDGE) onto the fresh GL texture object. */
		if (tex->cur_sampler) {
			gs_samplerstate_destroy(tex->cur_sampler);
			tex->cur_sampler = NULL;
		}
	} else {
		if (!gl_bind_texture(GL_TEXTURE_2D, tex2d->base.texture))
			goto failed;
		glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, tex2d->width, tex2d->height, tex->gl_format, tex->gl_type, 0);
		if (!gl_success("glTexSubImage2D"))
			goto failed;
	}
#else
	if (!gl_bind_texture(GL_TEXTURE_2D, tex2d->base.texture))
		goto failed;

	glTexImage2D(GL_TEXTURE_2D, 0, tex->gl_internal_format, tex2d->width, tex2d->height, 0, tex->gl_format,
		     tex->gl_type, 0);
	if (!gl_success("glTexImage2D"))
		goto failed;
#endif

	gl_bind_buffer(GL_PIXEL_UNPACK_BUFFER, 0);
	gl_bind_texture(GL_TEXTURE_2D, 0);
	return;

failed:
#if defined(__ANDROID__)
	if (tex && tex->type == GS_TEXTURE_2D)
		tex2d->last_upload_failed = true;
#endif
	gl_bind_buffer(GL_PIXEL_UNPACK_BUFFER, 0);
	gl_bind_texture(GL_TEXTURE_2D, 0);
	blog(LOG_ERROR, "gs_texture_unmap (GL) failed");
}

bool gs_texture_is_rect(const gs_texture_t *tex)
{
	if (tex->type == GS_TEXTURE_3D)
		return false;

	if (!is_texture_2d(tex, "gs_texture_is_rect")) {
		blog(LOG_ERROR, "gs_texture_is_rect (GL) failed");
		return false;
	}

#ifdef __ANDROID__
	return false;
#else
	return tex->gl_target == GL_TEXTURE_RECTANGLE;
#endif
}

void *gs_texture_get_obj(gs_texture_t *tex)
{
	struct gs_texture_2d *tex2d = (struct gs_texture_2d *)tex;
	if (!is_texture_2d(tex, "gs_texture_get_obj")) {
		blog(LOG_ERROR, "gs_texture_get_obj (GL) failed");
		return NULL;
	}

	return &tex2d->base.texture;
}
