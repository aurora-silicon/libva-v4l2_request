/*
 * Surfaces: creation, synchronization and zero-copy dma-buf export.
 *
 * A surface is a thin handle; the backing CAPTURE buffer is allocated by
 * the context the surface is first decoded with. Export hands out the
 * V4L2 buffer planes as DRM PRIME file descriptors without any copy.
 *
 * Copyright (C) 2026 Ondrej Jirman <megi@xff.cz>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <linux/videodev2.h>

#include <drm_fourcc.h>
#include <va/va_drmcommon.h>

#include "v4l2_request.h"

bool v4l2r_modifier_is_linear(uint64_t modifier)
{
#ifdef DRM_FORMAT_MOD_INVALID
	return modifier == DRM_FORMAT_MOD_LINEAR ||
	       modifier == DRM_FORMAT_MOD_INVALID;
#else
	return modifier == DRM_FORMAT_MOD_LINEAR;
#endif
}

static uint32_t fourcc_to_v4l2_raw(uint32_t fourcc)
{
	if (fourcc == VA_FOURCC_NV12 || fourcc == DRM_FORMAT_NV12)
		return V4L2_PIX_FMT_NV12;
#if HAVE_V4L2_PIX_FMT_P010
	if (fourcc == VA_FOURCC_P010 || fourcc == DRM_FORMAT_P010)
		return V4L2_PIX_FMT_P010;
#endif
	return 0;
}

static VAStatus surface_import_prime2(struct v4l2r_surface *surface,
				      const VADRMPRIMESurfaceDescriptor *desc,
				      unsigned int width, unsigned int height)
{
	struct v4l2r_surface_backing *backing;
	uint32_t pixelformat = fourcc_to_v4l2_raw(desc->fourcc);
	unsigned int obj0, obj1;
	uint32_t off0, off1, pitch0, pitch1;

	if (!pixelformat)
		return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
	if (desc->num_objects < 1 || desc->num_objects > 2 ||
	    desc->num_objects > VIDEO_MAX_PLANES)
		return VA_STATUS_ERROR_INVALID_PARAMETER;

	if (desc->num_layers == 1) {
		if (desc->layers[0].num_planes != 2)
			return VA_STATUS_ERROR_INVALID_PARAMETER;
		obj0 = desc->layers[0].object_index[0];
		off0 = desc->layers[0].offset[0];
		pitch0 = desc->layers[0].pitch[0];
		obj1 = desc->layers[0].object_index[1];
		off1 = desc->layers[0].offset[1];
		pitch1 = desc->layers[0].pitch[1];
	} else if (desc->num_layers == 2) {
		if (desc->layers[0].num_planes != 1 ||
		    desc->layers[1].num_planes != 1)
			return VA_STATUS_ERROR_INVALID_PARAMETER;
		obj0 = desc->layers[0].object_index[0];
		off0 = desc->layers[0].offset[0];
		pitch0 = desc->layers[0].pitch[0];
		obj1 = desc->layers[1].object_index[0];
		off1 = desc->layers[1].offset[0];
		pitch1 = desc->layers[1].pitch[0];
	} else {
		return VA_STATUS_ERROR_INVALID_PARAMETER;
	}

	if (obj0 >= desc->num_objects || obj1 >= desc->num_objects ||
	    !pitch0 || !pitch1)
		return VA_STATUS_ERROR_INVALID_PARAMETER;
	for (unsigned int k = 0; k < desc->num_objects; k++) {
		if (desc->objects[k].fd < 0 || !desc->objects[k].size ||
		    !v4l2r_modifier_is_linear(desc->objects[k].drm_format_modifier))
			return VA_STATUS_ERROR_INVALID_PARAMETER;
	}
	if (off0 >= desc->objects[obj0].size ||
	    off1 >= desc->objects[obj1].size)
		return VA_STATUS_ERROR_INVALID_PARAMETER;

	backing = calloc(1, sizeof(*backing));
	if (!backing)
		return VA_STATUS_ERROR_ALLOCATION_FAILED;
	for (unsigned int k = 0; k < VIDEO_MAX_PLANES; k++)
		backing->dmabuf_fd[k] = -1;

	for (unsigned int k = 0; k < desc->num_objects; k++) {
		int fd = fcntl(desc->objects[k].fd, F_DUPFD_CLOEXEC, 0);

		if (fd < 0) {
			for (unsigned int j = 0; j < k; j++)
				close(backing->dmabuf_fd[j]);
			free(backing);
			return VA_STATUS_ERROR_OPERATION_FAILED;
		}
		backing->dmabuf_fd[k] = fd;
		backing->plane_size[k] = desc->objects[k].size;
	}

	backing->imported = true;
	backing->pixelformat = pixelformat;
	backing->width = desc->width ? desc->width : width;
	backing->height = desc->height ? desc->height : height;
	backing->pitch = pitch0;
	backing->plane_pitch[0] = pitch0;
	backing->plane_pitch[1] = pitch1;
	backing->plane_offset[0] = off0;
	backing->plane_offset[1] = off1;
	backing->plane_obj[0] = obj0;
	backing->plane_obj[1] = obj1;
	backing->drm_modifier = desc->objects[obj0].drm_format_modifier;
	backing->nb_planes = desc->num_objects;

	surface->backing = backing;
	surface->fourcc = pixelformat == V4L2_PIX_FMT_NV12 ?
			  VA_FOURCC_NV12 : VA_FOURCC_P010;
	return VA_STATUS_SUCCESS;
}

static VAStatus surface_import_prime(struct v4l2r_surface *surface,
				     const VASurfaceAttribExternalBuffers *ext,
				     unsigned int surf_idx,
				     unsigned int num_surfaces,
				     unsigned int width, unsigned int height)
{
	struct v4l2r_surface_backing *backing;
	uint32_t pixelformat = fourcc_to_v4l2_raw(ext->pixel_format);
	unsigned int nb_objs, obj0, obj1;
	int src_fds[2] = { -1, -1 };

	if (!pixelformat)
		return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
	if (!ext->buffers || !ext->num_buffers || ext->num_planes != 2 ||
	    !ext->pitches[0] || !ext->pitches[1] || !ext->data_size)
		return VA_STATUS_ERROR_INVALID_PARAMETER;

	if (num_surfaces == 1 && ext->num_buffers == 2) {
		nb_objs = 2;
		obj0 = 0;
		obj1 = 1;
		src_fds[0] = (int)ext->buffers[0];
		src_fds[1] = (int)ext->buffers[1];
	} else if (surf_idx < ext->num_buffers) {
		nb_objs = 1;
		obj0 = 0;
		obj1 = 0;
		src_fds[0] = (int)ext->buffers[surf_idx];
	} else {
		return VA_STATUS_ERROR_INVALID_PARAMETER;
	}

	uint32_t obj_size[2] = { 0, 0 };

	for (unsigned int k = 0; k < nb_objs; k++) {
		if (src_fds[k] < 0)
			return VA_STATUS_ERROR_INVALID_PARAMETER;
		if (nb_objs == 2) {
			off_t sz = lseek(src_fds[k], 0, SEEK_END);

			if (sz <= 0 || (uint64_t)sz > UINT32_MAX)
				return VA_STATUS_ERROR_INVALID_PARAMETER;
			(void)lseek(src_fds[k], 0, SEEK_SET);
			obj_size[k] = (uint32_t)sz;
		} else {
			obj_size[k] = ext->data_size;
		}
	}
	if (ext->offsets[0] >= obj_size[obj0] ||
	    ext->offsets[1] >= obj_size[obj1])
		return VA_STATUS_ERROR_INVALID_PARAMETER;

	backing = calloc(1, sizeof(*backing));
	if (!backing)
		return VA_STATUS_ERROR_ALLOCATION_FAILED;
	for (unsigned int k = 0; k < VIDEO_MAX_PLANES; k++)
		backing->dmabuf_fd[k] = -1;

	for (unsigned int k = 0; k < nb_objs; k++) {
		int fd = fcntl(src_fds[k], F_DUPFD_CLOEXEC, 0);

		if (fd < 0) {
			for (unsigned int j = 0; j < k; j++)
				close(backing->dmabuf_fd[j]);
			free(backing);
			return VA_STATUS_ERROR_OPERATION_FAILED;
		}
		backing->dmabuf_fd[k] = fd;
		backing->plane_size[k] = obj_size[k];
	}

	backing->imported = true;
	backing->pixelformat = pixelformat;
	backing->width = ext->width ? ext->width : width;
	backing->height = ext->height ? ext->height : height;
	backing->pitch = ext->pitches[0];
	backing->plane_pitch[0] = ext->pitches[0];
	backing->plane_pitch[1] = ext->pitches[1];
	backing->plane_offset[0] = ext->offsets[0];
	backing->plane_offset[1] = ext->offsets[1];
	backing->plane_obj[0] = obj0;
	backing->plane_obj[1] = obj1;
	backing->drm_modifier = DRM_FORMAT_MOD_LINEAR;
	backing->nb_planes = nb_objs;

	surface->backing = backing;
	surface->fourcc = pixelformat == V4L2_PIX_FMT_NV12 ?
			  VA_FOURCC_NV12 : VA_FOURCC_P010;
	return VA_STATUS_SUCCESS;
}

VAStatus v4l2r_CreateSurfaces2(VADriverContextP va_ctx, unsigned int format,
			       unsigned int width, unsigned int height,
			       VASurfaceID *surfaces, unsigned int num_surfaces,
			       VASurfaceAttrib *attrib_list,
			       unsigned int num_attribs)
{
	V4L2R_OVERLAP_UNLOCKED();
	struct v4l2r_driver *drv = v4l2r_driver(va_ctx);
	uint32_t fourcc = 0;
	uint32_t mem_type = VA_SURFACE_ATTRIB_MEM_TYPE_VA;
	unsigned int usage_hint = 0;
	void *ext_desc = NULL;
	VAStatus status = VA_STATUS_ERROR_ALLOCATION_FAILED;
	unsigned int i;

	if (!width || !height || width > 65536 || height > 65536 ||
	    (num_surfaces && !surfaces) || (num_attribs && !attrib_list))
		return VA_STATUS_ERROR_INVALID_PARAMETER;

	for (i = 0; i < num_attribs; i++) {
		if (!(attrib_list[i].flags & VA_SURFACE_ATTRIB_SETTABLE))
			continue;

		switch (attrib_list[i].type) {
		case VASurfaceAttribPixelFormat:
			if (attrib_list[i].value.type != VAGenericValueTypeInteger)
				return VA_STATUS_ERROR_INVALID_PARAMETER;
			fourcc = attrib_list[i].value.value.i;
			if (fourcc != VA_FOURCC_NV12 && fourcc != VA_FOURCC_P010)
				return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
			break;
		case VASurfaceAttribMemoryType:
			if (attrib_list[i].value.type != VAGenericValueTypeInteger)
				return VA_STATUS_ERROR_INVALID_PARAMETER;
			mem_type = (uint32_t)attrib_list[i].value.value.i;
			if (mem_type != VA_SURFACE_ATTRIB_MEM_TYPE_VA &&
			    mem_type != VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2 &&
			    mem_type != VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME)
				return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
			break;
		case VASurfaceAttribExternalBufferDescriptor:
			if (attrib_list[i].value.type != VAGenericValueTypePointer)
				return VA_STATUS_ERROR_INVALID_PARAMETER;
			ext_desc = attrib_list[i].value.value.p;
			break;
		case VASurfaceAttribUsageHint:
			if (attrib_list[i].value.type != VAGenericValueTypeInteger)
				return VA_STATUS_ERROR_INVALID_PARAMETER;
			usage_hint = (unsigned int)attrib_list[i].value.value.i;
			break;
		default:
			break;
		}
	}

	if (mem_type != VA_SURFACE_ATTRIB_MEM_TYPE_VA) {
		if (!ext_desc)
			return VA_STATUS_ERROR_INVALID_PARAMETER;
		if (mem_type == VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2 &&
		    num_surfaces > 1)
			return VA_STATUS_ERROR_INVALID_PARAMETER;
	}

	for (i = 0; i < num_surfaces; i++) {
		struct v4l2r_surface *surface;
		VASurfaceID id;

		pthread_mutex_lock(&drv->mutex);
		id = v4l2r_handles_alloc(&drv->surfaces, sizeof(*surface));
		surface = V4L2R_SURFACE(drv, id);
		pthread_mutex_unlock(&drv->mutex);
		if (!surface) {
			status = VA_STATUS_ERROR_ALLOCATION_FAILED;
			goto fail;
		}

		surface->id = id;
		surface->width = width;
		surface->height = height;
		surface->rt_format = format;
		surface->fourcc = fourcc;
		surface->usage_hint = usage_hint;
		surface->capture_index = -1;
		surface->status = VASurfaceReady;

		if (mem_type == VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2) {
			status = surface_import_prime2(surface, ext_desc,
						       width, height);
			if (status != VA_STATUS_SUCCESS) {
				pthread_mutex_lock(&drv->mutex);
				v4l2r_handles_free(&drv->surfaces, id);
				pthread_mutex_unlock(&drv->mutex);
				goto fail;
			}
		} else if (mem_type == VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME) {
			status = surface_import_prime(surface, ext_desc, i,
						      num_surfaces,
						      width, height);
			if (status != VA_STATUS_SUCCESS) {
				pthread_mutex_lock(&drv->mutex);
				v4l2r_handles_free(&drv->surfaces, id);
				pthread_mutex_unlock(&drv->mutex);
				goto fail;
			}
		}

		surfaces[i] = id;
	}

	return VA_STATUS_SUCCESS;

fail:
	while (i--) {
		struct v4l2r_surface *s = V4L2R_SURFACE_GET(drv, surfaces[i]);

		if (s)
			v4l2r_surface_free_backing(s);
		pthread_mutex_lock(&drv->mutex);
		v4l2r_handles_free(&drv->surfaces, surfaces[i]);
		pthread_mutex_unlock(&drv->mutex);
	}
	return status;
}

VAStatus v4l2r_CreateSurfaces(VADriverContextP va_ctx, int width, int height,
			      int format, int num_surfaces,
			      VASurfaceID *surfaces)
{
	if (width <= 0 || height <= 0 || num_surfaces < 0)
		return VA_STATUS_ERROR_INVALID_PARAMETER;

	return v4l2r_CreateSurfaces2(va_ctx, format, width, height, surfaces,
				     num_surfaces, NULL, 0);
}

VAStatus v4l2r_DestroySurfaces(VADriverContextP va_ctx, VASurfaceID *surface_list,
			       int num_surfaces)
{
	struct v4l2r_driver *drv = v4l2r_driver(va_ctx);
	if (num_surfaces < 0 || (num_surfaces && !surface_list))
		return VA_STATUS_ERROR_INVALID_PARAMETER;
	/* EndPicture still holds the target pointer even before its first
	 * CAPTURE allocation. Reject the whole list before freeing anything. */
	for (int i = 0; i < num_surfaces; i++) {
		/* Duplicate IDs would pass lookup twice and cause a partial free. */
		for (int j = 0; j < i; j++) {
			if (surface_list[i] == surface_list[j])
				return VA_STATUS_ERROR_INVALID_SURFACE;
		}
		pthread_mutex_lock(&drv->mutex);
		struct v4l2r_surface *surface = V4L2R_SURFACE(drv, surface_list[i]);
		bool image_busy = surface && surface->image_refs;
		/* VPP retains its input between RenderPicture and EndPicture.
		 * That source need not belong to the VPP context itself. */
		bool vpp_busy = false;
		unsigned int iter = 0;
		struct v4l2r_context *ctx;
		while (surface && (ctx = v4l2r_handles_next(&drv->contexts, &iter, NULL))) {
			if (ctx->in_picture && ctx->vpp && ctx->vpp->have_params &&
			    ctx->vpp->src_surface == surface) {
				vpp_busy = true;
				break;
			}
			if (ctx->in_picture && ctx->enc &&
			    ctx->enc->src_surface == surface) {
				vpp_busy = true;
				break;
			}
		}
		pthread_mutex_unlock(&drv->mutex);
		if (!surface)
			return VA_STATUS_ERROR_INVALID_SURFACE;
		if (image_busy || vpp_busy)
			return VA_STATUS_ERROR_SURFACE_BUSY;
		if (surface->ctx && surface->ctx->in_picture &&
		    surface->ctx->pic.target == surface)
			return VA_STATUS_ERROR_SURFACE_BUSY;
	}

	for (int i = 0; i < num_surfaces; i++) {
		struct v4l2r_surface *surface;

		surface = V4L2R_SURFACE_GET(drv, surface_list[i]);
		if (!surface)
			return VA_STATUS_ERROR_INVALID_SURFACE;

		/* Wait for any pending decode (and conversion, which holds a
		 * pointer to the surface); the CAPTURE buffer itself stays
		 * with the context (V4L2 cannot free single buffers) but is
		 * detached from the surface and returned to the free pool
		 * for reuse by later decodes. */
		v4l2r_surface_ready(surface);
		if (surface->ctx && surface->capture_index >= 0)
			v4l2r_context_release_capture(surface->ctx,
						      surface->capture_index);

		v4l2r_surface_free_backing(surface);

		pthread_mutex_lock(&drv->mutex);
		v4l2r_handles_free(&drv->surfaces, surface_list[i]);
		pthread_mutex_unlock(&drv->mutex);
	}

	return VA_STATUS_SUCCESS;
}

VAStatus v4l2r_SyncSurface(VADriverContextP va_ctx, VASurfaceID render_target)
{
	struct v4l2r_driver *drv = v4l2r_driver(va_ctx);
	struct v4l2r_surface *surface;

	surface = V4L2R_SURFACE_GET(drv, render_target);
	if (!surface)
		return VA_STATUS_ERROR_INVALID_SURFACE;

	return v4l2r_surface_ready(surface);
}

VAStatus v4l2r_QuerySurfaceStatus(VADriverContextP va_ctx,
				  VASurfaceID render_target,
				  VASurfaceStatus *status)
{
	struct v4l2r_driver *drv = v4l2r_driver(va_ctx);
	struct v4l2r_surface *surface;

	if (!status)
		return VA_STATUS_ERROR_INVALID_PARAMETER;

	surface = V4L2R_SURFACE_GET(drv, render_target);
	if (!surface)
		return VA_STATUS_ERROR_INVALID_SURFACE;

	/* A frame held back for reordering reports rendering until submitted. */
	if (surface->ctx && surface->ctx->in_picture &&
	    surface->ctx->pic.target == surface) {
		*status = VASurfaceRendering;
		return VA_STATUS_SUCCESS;
	}
	VAStatus flush_status = v4l2r_flush_surface(surface);
	if (flush_status != VA_STATUS_SUCCESS)
		return flush_status;

	if (surface->ctx && surface->capture_index >= 0 &&
	    surface->status == VASurfaceRendering)
		v4l2r_reap_capture(surface->ctx);

	*status = surface->status;

	/* Decoded but not yet run through the format converter. */
	if (*status == VASurfaceReady && surface->convert_pending)
		*status = VASurfaceRendering;

	return VA_STATUS_SUCCESS;
}

VAStatus v4l2r_QuerySurfaceAttributes(VADriverContextP va_ctx, VAConfigID config,
				      VASurfaceAttrib *attrib_list,
				      unsigned int *num_attribs)
{
	struct v4l2r_driver *drv = v4l2r_driver(va_ctx);
	struct v4l2r_config *cfg;
	struct v4l2r_config snapshot;
	unsigned int i = 0;

	if (!num_attribs)
		return VA_STATUS_ERROR_INVALID_PARAMETER;

	/* Dimension enumeration performs device I/O. Keep immutable config
	 * values after releasing the handle-table lock, not a borrowed object
	 * that DestroyConfig can free while an ioctl is in progress. */
	pthread_mutex_lock(&drv->mutex);
	cfg = V4L2R_CONFIG(drv, config);
	if (!cfg) {
		pthread_mutex_unlock(&drv->mutex);
		return VA_STATUS_ERROR_INVALID_CONFIG;
	}
	snapshot = *cfg;
	pthread_mutex_unlock(&drv->mutex);
	cfg = &snapshot;

	if (!attrib_list) {
		*num_attribs = 8;
		return VA_STATUS_SUCCESS;
	}

	if (*num_attribs < 8) {
		*num_attribs = 8;
		return VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
	}
	struct v4l2r_dimensions dimensions;
	VAStatus status = v4l2r_config_dimensions(drv, cfg, &dimensions);
	if (status != VA_STATUS_SUCCESS)
		return status;

	if (cfg->entrypoint == VAEntrypointEncSlice) {
		attrib_list[i].type = VASurfaceAttribPixelFormat;
		attrib_list[i].flags = VA_SURFACE_ATTRIB_GETTABLE |
				       VA_SURFACE_ATTRIB_SETTABLE;
		attrib_list[i].value.type = VAGenericValueTypeInteger;
		attrib_list[i].value.value.i =
			cfg->profile == VAProfileHEVCMain10 ?
			VA_FOURCC_P010 : VA_FOURCC_NV12;
		i++;

		attrib_list[i].type = VASurfaceAttribMemoryType;
		attrib_list[i].flags = VA_SURFACE_ATTRIB_GETTABLE |
				       VA_SURFACE_ATTRIB_SETTABLE;
		attrib_list[i].value.type = VAGenericValueTypeInteger;
		attrib_list[i].value.value.i =
			VA_SURFACE_ATTRIB_MEM_TYPE_VA |
			VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2 |
			VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME;
		i++;
	} else {
		attrib_list[i].type = VASurfaceAttribPixelFormat;
		attrib_list[i].flags = VA_SURFACE_ATTRIB_GETTABLE | VA_SURFACE_ATTRIB_SETTABLE;
		attrib_list[i].value.type = VAGenericValueTypeInteger;
		attrib_list[i].value.value.i = VA_FOURCC_NV12;
		i++;

		/*
		 * With a format converter available, 10-bit configs hand out NV12
		 * surfaces (decoders here produce packed NV15, which the converter
		 * turns into NV12 in hardware; nothing can display NV15 directly).
		 * Advertising P010 alongside would make FFmpeg pick it as the exact
		 * match and bypass the converter, landing on the slow CPU readback
		 * path, so it is only offered when no converter exists.
		 */
		if ((cfg->rt_format & VA_RT_FORMAT_YUV420_10) &&
		    !v4l2r_tenbit_via_converter(drv)) {
			attrib_list[i].type = VASurfaceAttribPixelFormat;
			attrib_list[i].flags = VA_SURFACE_ATTRIB_GETTABLE | VA_SURFACE_ATTRIB_SETTABLE;
			attrib_list[i].value.type = VAGenericValueTypeInteger;
			attrib_list[i].value.value.i = VA_FOURCC_P010;
			i++;
		}

		attrib_list[i].type = VASurfaceAttribMemoryType;
		attrib_list[i].flags = VA_SURFACE_ATTRIB_GETTABLE | VA_SURFACE_ATTRIB_SETTABLE;
		attrib_list[i].value.type = VAGenericValueTypeInteger;
		attrib_list[i].value.value.i = VA_SURFACE_ATTRIB_MEM_TYPE_VA |
					       VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2;
		i++;
	}

	attrib_list[i].type = VASurfaceAttribMinWidth;
	attrib_list[i].flags = VA_SURFACE_ATTRIB_GETTABLE;
	attrib_list[i].value.type = VAGenericValueTypeInteger;
	attrib_list[i].value.value.i = dimensions.min_width;
	i++;

	attrib_list[i].type = VASurfaceAttribMinHeight;
	attrib_list[i].flags = VA_SURFACE_ATTRIB_GETTABLE;
	attrib_list[i].value.type = VAGenericValueTypeInteger;
	attrib_list[i].value.value.i = dimensions.min_height;
	i++;

	attrib_list[i].type = VASurfaceAttribMaxWidth;
	attrib_list[i].flags = VA_SURFACE_ATTRIB_GETTABLE;
	attrib_list[i].value.type = VAGenericValueTypeInteger;
	attrib_list[i].value.value.i = dimensions.max_width;
	i++;

	attrib_list[i].type = VASurfaceAttribMaxHeight;
	attrib_list[i].flags = VA_SURFACE_ATTRIB_GETTABLE;
	attrib_list[i].value.type = VAGenericValueTypeInteger;
	attrib_list[i].value.value.i = dimensions.max_height;
	i++;

	if (cfg->entrypoint == VAEntrypointEncSlice) {
		attrib_list[i].type = VASurfaceAttribUsageHint;
		attrib_list[i].flags = VA_SURFACE_ATTRIB_GETTABLE |
				       VA_SURFACE_ATTRIB_SETTABLE;
		attrib_list[i].value.type = VAGenericValueTypeInteger;
		attrib_list[i].value.value.i = VA_SURFACE_ATTRIB_USAGE_HINT_ENCODER;
		i++;
	}

	*num_attribs = i;
	return VA_STATUS_SUCCESS;
}

/*
 * Make a surface's pixels available for reading: submit a decode still held
 * back for reordering, wait for the decode itself, then for any pending
 * format conversion into the backing.
 */
VAStatus v4l2r_surface_ready(struct v4l2r_surface *surface)
{
	VAStatus status;

	/* BeginPicture reserves the target before there is a queued request to
	 * wait on. Reading/exporting it now would expose old or partial pixels. */
	if (surface->ctx && surface->ctx->in_picture &&
	    surface->ctx->pic.target == surface)
		return VA_STATUS_ERROR_SURFACE_BUSY;

	status = v4l2r_flush_surface(surface);
	if (status != VA_STATUS_SUCCESS)
		return status;

	if (!surface->ctx || surface->capture_index < 0)
		return surface->decode_status;

	uint64_t t0 = v4l2r_now_ns();
	status = v4l2r_sync_capture(surface->ctx, surface->capture_index);
	v4l2r_trace("export sync (surface 0x%08x buf #%d): %.2f ms\n",
		    surface->id, surface->capture_index,
		    (v4l2r_now_ns() - t0) / 1e6);
	if (status != VA_STATUS_SUCCESS)
		return status;
	if (surface->decode_status != VA_STATUS_SUCCESS)
		return surface->decode_status;

	return v4l2r_convert_wait(surface);
}

/* --- standalone surface backing --- */

void v4l2r_surface_free_backing(struct v4l2r_surface *surface)
{
	struct v4l2r_surface_backing *backing = surface->backing;

	if (!backing)
		return;

	for (unsigned int i = 0; i < VIDEO_MAX_PLANES; i++) {
		if (backing->map[i])
			munmap(backing->map[i], backing->plane_size[i]);
		if (backing->dmabuf_fd[i] >= 0)
			close(backing->dmabuf_fd[i]);
	}

	free(backing);
	surface->backing = NULL;
}

/*
 * Apple AVD sizes the reference data it stores after the picture from the bit
 * depth of the last SPS or AV1 sequence header, not from the CAPTURE pixel
 * format: P010 set before any of them gets 8-bit sized storage, and once a
 * 10-bit stream starts the decode context rejects the exported buffer as too
 * small. Give the probe instance a 10-bit SPS or sequence header of the
 * requested size before sizing a P010 CAPTURE format.
 * Decoders that do not derive anything from the SPS here are unaffected, and a
 * rejected control is harmless: the probe goes on as before.
 */
static void probe_set_bit_depth(int fd, uint32_t coded, uint32_t pixelformat,
				uint32_t width, uint32_t height)
{
#if HAVE_V4L2_PIX_FMT_P010
#if HAVE_V4L2_CTRL_H264
	struct v4l2_ctrl_h264_sps h264 = {0};
#endif
#if HAVE_V4L2_CTRL_HEVC
	struct v4l2_ctrl_hevc_sps hevc = {0};
#endif
#if HAVE_V4L2_CTRL_AV1
	struct v4l2_ctrl_av1_sequence av1 = {0};
#endif
	struct v4l2_ext_control control = {0};
	struct v4l2_ext_controls controls = {
		.which = V4L2_CTRL_WHICH_CUR_VAL,
		.count = 1,
		.controls = &control,
	};

	if (pixelformat != V4L2_PIX_FMT_P010)
		return;

	switch (coded) {
#if HAVE_V4L2_CTRL_H264
	case V4L2_PIX_FMT_H264_SLICE:
		h264.profile_idc = 110;		/* High 10 */
		h264.chroma_format_idc = 1;
		h264.bit_depth_luma_minus8 = 2;
		h264.bit_depth_chroma_minus8 = 2;
		h264.pic_width_in_mbs_minus1 = (width + 15) / 16 - 1;
		h264.pic_height_in_map_units_minus1 = (height + 15) / 16 - 1;
		h264.flags = V4L2_H264_SPS_FLAG_FRAME_MBS_ONLY;
		control.id = V4L2_CID_STATELESS_H264_SPS;
		control.ptr = &h264;
		control.size = sizeof(h264);
		break;
#endif
#if HAVE_V4L2_CTRL_HEVC
	case V4L2_PIX_FMT_HEVC_SLICE:
		hevc.pic_width_in_luma_samples = width;
		hevc.pic_height_in_luma_samples = height;
		hevc.chroma_format_idc = 1;
		hevc.bit_depth_luma_minus8 = 2;
		hevc.bit_depth_chroma_minus8 = 2;
		control.id = V4L2_CID_STATELESS_HEVC_SPS;
		control.ptr = &hevc;
		control.size = sizeof(hevc);
		break;
#endif
#if HAVE_V4L2_CTRL_AV1
	case V4L2_PIX_FMT_AV1_FRAME:
		/* Main profile 4:2:0, the only 10-bit AV1 that maps to P010. */
		av1.seq_profile = 0;
		av1.bit_depth = 10;
		av1.flags = V4L2_AV1_SEQUENCE_FLAG_SUBSAMPLING_X |
			    V4L2_AV1_SEQUENCE_FLAG_SUBSAMPLING_Y;
		av1.max_frame_width_minus_1 = width - 1;
		av1.max_frame_height_minus_1 = height - 1;
		control.id = V4L2_CID_STATELESS_AV1_SEQUENCE;
		control.ptr = &av1;
		control.size = sizeof(av1);
		break;
#endif
	default:
		return;
	}

	/* Referenced by the codec cases above; the no-op casts keep them used
	 * when neither codec is compiled in. */
	(void)width;
	(void)height;
	(void)ioctl(fd, VIDIOC_S_EXT_CTRLS, &controls);
#else
	/* Without the P010 UAPI there is nothing to pre-size: the P010 capture
	 * format cannot be requested in the first place. */
	(void)fd;
	(void)coded;
	(void)pixelformat;
	(void)width;
	(void)height;
#endif
}

/*
 * Does a decoder take P010 as its CAPTURE format for a 10-bit stream? Asked
 * once, on a throwaway instance of each decoder, the way backing_alloc()
 * sizes P010 storage: a coded OUTPUT format, a 10-bit SPS, then S_FMT(P010).
 */
static bool decoder_writes_p010(struct v4l2r_driver *drv)
{
#if HAVE_V4L2_PIX_FMT_P010
	for (unsigned int n = 0; n < drv->nb_decoders; n++) {
		struct v4l2_capability capability = {0};
		struct v4l2_format out = {0}, format = {0};
		uint32_t coded = drv->decoders[n].nb_pixelformats ?
				 drv->decoders[n].pixelformats[0] : 0;
		unsigned int capabilities;
		bool mplane, native = false;
		int fd;

		fd = open(drv->decoders[n].video_path, O_RDWR | O_CLOEXEC);
		if (fd < 0)
			continue;
		if (ioctl(fd, VIDIOC_QUERYCAP, &capability) < 0)
			goto next;
		capabilities = (capability.capabilities & V4L2_CAP_DEVICE_CAPS) ?
			       capability.device_caps : capability.capabilities;
		mplane = capabilities & V4L2_CAP_VIDEO_M2M_MPLANE;

		/* Every coded format the decoder has: 10-bit may exist for some. */
		for (unsigned int c = 0; c < drv->decoders[n].nb_pixelformats && !native; c++) {
			coded = drv->decoders[n].pixelformats[c];
			out.type = mplane ? V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE :
					    V4L2_BUF_TYPE_VIDEO_OUTPUT;
			format.type = mplane ? V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE :
					       V4L2_BUF_TYPE_VIDEO_CAPTURE;
			if (mplane) {
				out.fmt.pix_mp.width = format.fmt.pix_mp.width = 1920;
				out.fmt.pix_mp.height = format.fmt.pix_mp.height = 1080;
				out.fmt.pix_mp.pixelformat = coded;
				out.fmt.pix_mp.num_planes = format.fmt.pix_mp.num_planes = 1;
				format.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_P010;
			} else {
				out.fmt.pix.width = format.fmt.pix.width = 1920;
				out.fmt.pix.height = format.fmt.pix.height = 1080;
				out.fmt.pix.pixelformat = coded;
				format.fmt.pix.pixelformat = V4L2_PIX_FMT_P010;
			}
			if (ioctl(fd, VIDIOC_S_FMT, &out) < 0)
				continue;
			probe_set_bit_depth(fd, coded, V4L2_PIX_FMT_P010, 1920, 1080);
			if (ioctl(fd, VIDIOC_S_FMT, &format) < 0)
				continue;
			native = v4l2r_format_pixelformat(&format) == V4L2_PIX_FMT_P010;
		}
next:
		close(fd);
		if (native)
			return true;
	}
#else
	(void)drv;
#endif
	return false;
}

/*
 * 10-bit content goes through the format converter (NV12 surfaces) only for
 * decoders that cannot write a format clients consume, such as packed NV15.
 * A decoder that writes P010 itself (Apple AVD) decodes into P010 surfaces;
 * handing out NV12 surfaces there broke every 10-bit decode once a
 * converter existed: ffmpeg's image-derivation probe gave the surface an
 * NV12 backing before its first decode, and the P010 CAPTURE format could
 * never match it ("cannot decode into the already-exported surface layout").
 */
bool v4l2r_tenbit_via_converter(struct v4l2r_driver *drv)
{
	bool probe;

	if (!v4l2r_converter_available(drv))
		return false;

	pthread_mutex_lock(&drv->mutex);
	probe = !drv->p010_probed;
	drv->p010_probed = true;
	pthread_mutex_unlock(&drv->mutex);
	if (probe)
		drv->p010_native = decoder_writes_p010(drv);

	return !drv->p010_native;
}

static bool backing_alloc_decoders(struct v4l2r_driver *drv,
				   struct v4l2r_surface_backing *backing,
				   uint32_t width, uint32_t height,
				   uint32_t pixelformat, bool *saw_enomem)
{
	/* Try each enumerated decoder until one produces the layout. */
	for (unsigned int n = 0; n < drv->nb_decoders; n++) {
		struct v4l2_capability capability = {0};
		struct v4l2_create_buffers buffers;
		struct v4l2_plane planes[VIDEO_MAX_PLANES] = {0};
		struct v4l2_buffer buffer = {0};
		struct v4l2_format format = {0};
		unsigned int capabilities;
		bool mplane;
		int fd;

		fd = open(drv->decoders[n].video_path, O_RDWR | O_CLOEXEC);
		if (fd < 0)
			continue;

		if (ioctl(fd, VIDIOC_QUERYCAP, &capability) < 0)
			goto next;

		capabilities = (capability.capabilities & V4L2_CAP_DEVICE_CAPS) ?
			       capability.device_caps : capability.capabilities;
		mplane = capabilities & V4L2_CAP_VIDEO_M2M_MPLANE;

		/*
		 * Stateless decoders derive the CAPTURE geometry from the
		 * coded OUTPUT format and ignore the dimensions passed to
		 * S_FMT(CAPTURE) (e.g. cedrus clamps CAPTURE to the OUTPUT
		 * size, 16x16 on a freshly opened fd). Set a coded OUTPUT
		 * format at the wanted size first so the CAPTURE queue reports
		 * the resolution we actually asked for.
		 */
		struct v4l2_format out = {
			.type = mplane ?
				V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE :
				V4L2_BUF_TYPE_VIDEO_OUTPUT,
		};
		uint32_t coded = drv->decoders[n].nb_pixelformats ?
				 drv->decoders[n].pixelformats[0] : 0;

		if (mplane) {
			out.fmt.pix_mp.width = width;
			out.fmt.pix_mp.height = height;
			out.fmt.pix_mp.pixelformat = coded;
			out.fmt.pix_mp.num_planes = 1;
		} else {
			out.fmt.pix.width = width;
			out.fmt.pix.height = height;
			out.fmt.pix.pixelformat = coded;
		}

		if (coded && ioctl(fd, VIDIOC_S_FMT, &out) < 0)
			goto next;
		probe_set_bit_depth(fd, coded, pixelformat, width, height);

		format.type = mplane ? V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE :
				       V4L2_BUF_TYPE_VIDEO_CAPTURE;
		if (mplane) {
			format.fmt.pix_mp.width = width;
			format.fmt.pix_mp.height = height;
			format.fmt.pix_mp.pixelformat = pixelformat;
			format.fmt.pix_mp.num_planes = 1;
		} else {
			format.fmt.pix.width = width;
			format.fmt.pix.height = height;
			format.fmt.pix.pixelformat = pixelformat;
		}

		if (ioctl(fd, VIDIOC_S_FMT, &format) < 0)
			goto next;

		/* The device must produce exactly the requested layout. */
		if (mplane) {
			if (format.fmt.pix_mp.pixelformat != pixelformat ||
			    format.fmt.pix_mp.width < width ||
			    format.fmt.pix_mp.height < height)
				goto next;
			backing->width = format.fmt.pix_mp.width;
			backing->height = format.fmt.pix_mp.height;
			backing->pitch = format.fmt.pix_mp.plane_fmt[0].bytesperline;
			backing->nb_planes = format.fmt.pix_mp.num_planes;
		} else {
			if (format.fmt.pix.pixelformat != pixelformat ||
			    format.fmt.pix.width < width ||
			    format.fmt.pix.height < height)
				goto next;
			backing->width = format.fmt.pix.width;
			backing->height = format.fmt.pix.height;
			backing->pitch = format.fmt.pix.bytesperline;
			backing->nb_planes = 1;
		}

		/* Export may precede context creation, so the codec is unknown.
		 * Reserve enough tail storage for every codec with this layout;
		 * AVD keeps codec-specific reference data after the visible image. */
		struct v4l2_format allocation = format;
		for (unsigned int c = 1; c < drv->decoders[n].nb_pixelformats; c++) {
			struct v4l2_format candidate = format;
			if (mplane)
				out.fmt.pix_mp.pixelformat = drv->decoders[n].pixelformats[c];
			else
				out.fmt.pix.pixelformat = drv->decoders[n].pixelformats[c];
			if (ioctl(fd, VIDIOC_S_FMT, &out) < 0)
				continue;
			probe_set_bit_depth(fd, drv->decoders[n].pixelformats[c],
					    pixelformat, width, height);
			if (ioctl(fd, VIDIOC_S_FMT, &candidate) < 0)
				continue;
			if (v4l2r_format_pixelformat(&candidate) != pixelformat ||
			    v4l2r_format_width(&candidate) != backing->width ||
			    v4l2r_format_height(&candidate) != backing->height ||
			    v4l2r_format_bytesperline(&candidate) != backing->pitch)
				continue;
			if (mplane) {
				if (candidate.fmt.pix_mp.num_planes != backing->nb_planes)
					continue;
				for (unsigned int i = 0; i < backing->nb_planes; i++)
					if (candidate.fmt.pix_mp.plane_fmt[i].sizeimage >
					    allocation.fmt.pix_mp.plane_fmt[i].sizeimage)
						allocation.fmt.pix_mp.plane_fmt[i].sizeimage =
							candidate.fmt.pix_mp.plane_fmt[i].sizeimage;
			} else if (candidate.fmt.pix.sizeimage > allocation.fmt.pix.sizeimage) {
				allocation.fmt.pix.sizeimage = candidate.fmt.pix.sizeimage;
			}
		}
		if (mplane)
			out.fmt.pix_mp.pixelformat = coded;
		else
			out.fmt.pix.pixelformat = coded;
		if (ioctl(fd, VIDIOC_S_FMT, &out) < 0)
			goto next;
		probe_set_bit_depth(fd, coded, pixelformat, width, height);
		if (ioctl(fd, VIDIOC_S_FMT, &format) < 0)
			goto next;

		buffers = (struct v4l2_create_buffers) {
			.count = 1,
			.memory = V4L2_MEMORY_MMAP,
			.format = allocation,
		};
		/* Keep coherent MMAP. This backing is exported and the
		 * allocating queue is closed; the live decoder imports the
		 * dma-buf. Cache hints on this throwaway fd do not establish
		 * a CPU/importer sync contract (docs/EARLY_EXPORT_COHERENCE.md).
		 * Snapshot errno before close so CMA exhaustion stays
		 * ALLOCATION_FAILED. */
		if (ioctl(fd, VIDIOC_CREATE_BUFS, &buffers) < 0) {
			if (errno == ENOMEM)
				*saw_enomem = true;
			goto next;
		}

		buffer.type = format.type;
		buffer.index = buffers.index;
		if (mplane) {
			buffer.length = VIDEO_MAX_PLANES;
			buffer.m.planes = planes;
		}
		if (ioctl(fd, VIDIOC_QUERYBUF, &buffer) < 0)
			goto next;

		if (mplane) {
			backing->nb_planes = buffer.length;
			for (unsigned int i = 0; i < buffer.length; i++)
				backing->plane_size[i] = buffer.m.planes[i].length;
		} else {
			backing->nb_planes = 1;
			backing->plane_size[0] = buffer.length;
		}

		for (unsigned int i = 0; i < backing->nb_planes; i++) {
			struct v4l2_exportbuffer exportbuffer = {
				.type = format.type,
				.index = buffer.index,
				.plane = i,
				.flags = O_RDWR | O_CLOEXEC,
			};

			if (ioctl(fd, VIDIOC_EXPBUF, &exportbuffer) < 0) {
				for (unsigned int j = 0; j < i; j++) {
					close(backing->dmabuf_fd[j]);
					backing->dmabuf_fd[j] = -1;
				}
				goto next;
			}

			backing->dmabuf_fd[i] = exportbuffer.fd;
		}

		backing->pixelformat = pixelformat;
		close(fd);
		return true;

next:
		close(fd);
	}

	return false;
}

static bool backing_alloc_encoders(struct v4l2r_driver *drv,
				   struct v4l2r_surface_backing *backing,
				   uint32_t width, uint32_t height,
				   uint32_t pixelformat, bool *saw_enomem)
{
	/* Allocate standalone raw backing from an encoder OUTPUT queue. */
	for (unsigned int n = 0; n < drv->nb_encoders; n++) {
		const struct v4l2r_encoder *enc = &drv->encoders[n];
		struct v4l2_requestbuffers req = {0};
		struct v4l2_plane planes[VIDEO_MAX_PLANES] = {0};
		struct v4l2_buffer buffer = {0};
		struct v4l2_format cap_fmt = {0}, out_fmt = {0};
		uint32_t coded = 0;
		bool mplane = enc->mplane;
		int fd;

#if HAVE_V4L2_PIX_FMT_P010 && defined(V4L2_PIX_FMT_HEVC)
		if (pixelformat == V4L2_PIX_FMT_P010) {
			if (!enc->hevc || !enc->hevc_10bit)
				continue;
			coded = V4L2_PIX_FMT_HEVC;
		} else
#endif
		if (enc->h264) {
			coded = V4L2_PIX_FMT_H264;
#ifdef V4L2_PIX_FMT_HEVC
		} else if (enc->hevc) {
			coded = V4L2_PIX_FMT_HEVC;
#endif
		} else {
			continue;
		}

		fd = open(enc->video_path, O_RDWR | O_CLOEXEC);
		if (fd < 0)
			continue;

		cap_fmt.type = mplane ? V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE :
					V4L2_BUF_TYPE_VIDEO_CAPTURE;
		out_fmt.type = mplane ? V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE :
					V4L2_BUF_TYPE_VIDEO_OUTPUT;
		if (mplane) {
			cap_fmt.fmt.pix_mp.width = width;
			cap_fmt.fmt.pix_mp.height = height;
			cap_fmt.fmt.pix_mp.pixelformat = coded;
			cap_fmt.fmt.pix_mp.num_planes = 1;
			out_fmt.fmt.pix_mp.width = width;
			out_fmt.fmt.pix_mp.height = height;
			out_fmt.fmt.pix_mp.pixelformat = pixelformat;
			out_fmt.fmt.pix_mp.num_planes = 1;
		} else {
			cap_fmt.fmt.pix.width = width;
			cap_fmt.fmt.pix.height = height;
			cap_fmt.fmt.pix.pixelformat = coded;
			out_fmt.fmt.pix.width = width;
			out_fmt.fmt.pix.height = height;
			out_fmt.fmt.pix.pixelformat = pixelformat;
		}

		if (ioctl(fd, VIDIOC_S_FMT, &cap_fmt) < 0 ||
		    ioctl(fd, VIDIOC_S_FMT, &out_fmt) < 0)
			goto enc_next;

		if (v4l2r_format_pixelformat(&out_fmt) != pixelformat ||
		    v4l2r_format_width(&out_fmt) < width ||
		    v4l2r_format_height(&out_fmt) < height)
			goto enc_next;

		backing->width = v4l2r_format_width(&out_fmt);
		backing->height = v4l2r_format_height(&out_fmt);
		backing->pitch = v4l2r_format_bytesperline(&out_fmt);

		req.count = 1;
		req.type = out_fmt.type;
		req.memory = V4L2_MEMORY_MMAP;
		if (ioctl(fd, VIDIOC_REQBUFS, &req) < 0 || !req.count) {
			if (errno == ENOMEM)
				*saw_enomem = true;
			goto enc_next;
		}

		buffer.type = out_fmt.type;
		buffer.memory = V4L2_MEMORY_MMAP;
		buffer.index = 0;
		if (mplane) {
			buffer.length = VIDEO_MAX_PLANES;
			buffer.m.planes = planes;
		}
		if (ioctl(fd, VIDIOC_QUERYBUF, &buffer) < 0)
			goto enc_next;

		if (mplane) {
			backing->nb_planes = buffer.length;
			for (unsigned int i = 0; i < buffer.length; i++)
				backing->plane_size[i] = buffer.m.planes[i].length;
		} else {
			backing->nb_planes = 1;
			backing->plane_size[0] = buffer.length;
		}

		for (unsigned int i = 0; i < backing->nb_planes; i++) {
			struct v4l2_exportbuffer exportbuffer = {
				.type = out_fmt.type,
				.index = 0,
				.plane = i,
				.flags = O_RDWR | O_CLOEXEC,
			};

			if (ioctl(fd, VIDIOC_EXPBUF, &exportbuffer) < 0) {
				for (unsigned int j = 0; j < i; j++) {
					close(backing->dmabuf_fd[j]);
					backing->dmabuf_fd[j] = -1;
				}
				goto enc_next;
			}
			backing->dmabuf_fd[i] = exportbuffer.fd;
		}

		backing->pixelformat = pixelformat;
		close(fd);
		return true;

enc_next:
		close(fd);
	}

	return false;
}

/*
 * Allocate dma-buf backing for a surface that is not bound to a decode
 * context, using the CAPTURE queue of one of the enumerated decoders (or an
 * encoder OUTPUT queue when hinted for encode-only use or when no decoder
 * handles the layout) on a throwaway file descriptor. Each open of a mem2mem
 * device is its own instance, and the exported dma-bufs keep the memory alive
 * after close.
 */
static VAStatus backing_alloc(struct v4l2r_driver *drv,
			      struct v4l2r_surface *surface,
			      uint32_t width, uint32_t height,
			      uint32_t pixelformat)
{
	struct v4l2r_surface_backing *backing;
	bool prefer_encoder =
		(surface->usage_hint & VA_SURFACE_ATTRIB_USAGE_HINT_ENCODER) &&
		!(surface->usage_hint & VA_SURFACE_ATTRIB_USAGE_HINT_DECODER);
	bool saw_enomem = false;

	backing = calloc(1, sizeof(*backing));
	if (!backing)
		return VA_STATUS_ERROR_ALLOCATION_FAILED;
	for (unsigned int i = 0; i < VIDEO_MAX_PLANES; i++)
		backing->dmabuf_fd[i] = -1;

	if (prefer_encoder) {
		v4l2r_ensure_encoders(drv);
		if (backing_alloc_encoders(drv, backing, width, height,
					   pixelformat, &saw_enomem)) {
			surface->backing = backing;
			return VA_STATUS_SUCCESS;
		}
	}

	if (backing_alloc_decoders(drv, backing, width, height,
				   pixelformat, &saw_enomem)) {
		surface->backing = backing;
		return VA_STATUS_SUCCESS;
	}

	if (!prefer_encoder) {
		v4l2r_ensure_encoders(drv);
		if (backing_alloc_encoders(drv, backing, width, height,
					   pixelformat, &saw_enomem)) {
			surface->backing = backing;
			return VA_STATUS_SUCCESS;
		}
	}

	free(backing);
	return saw_enomem ? VA_STATUS_ERROR_ALLOCATION_FAILED :
			    VA_STATUS_ERROR_OPERATION_FAILED;
}

/* Backing for a bare (unbound) surface, sized like the surface itself. */
VAStatus v4l2r_surface_alloc_backing(struct v4l2r_driver *drv,
				     struct v4l2r_surface *surface)
{
	uint32_t pixelformat = V4L2_PIX_FMT_NV12;

	/* When 10-bit goes through a converter, 10-bit configs hand out NV12
	 * surfaces; P010 otherwise (decoders that produce it natively). */
	if (surface->fourcc == VA_FOURCC_P010 ||
	    (!surface->fourcc &&
	     (surface->rt_format & VA_RT_FORMAT_YUV420_10) &&
	     !v4l2r_tenbit_via_converter(drv))) {
#if HAVE_V4L2_PIX_FMT_P010
		pixelformat = V4L2_PIX_FMT_P010;
#else
		/* No P010 capture format in the installed UAPI (first in Linux
		 * 6.0): refuse rather than allocate NV12 storage that would
		 * reinterpret 10-bit data as 8-bit. */
		return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
#endif
	}

	return backing_alloc(drv, surface, surface->width, surface->height,
			     pixelformat);
}

/*
 * Backing used as the destination of the format converter: NV12 with the
 * exact layout of the converter's CAPTURE format. Kept (not replaced by
 * the decode CAPTURE buffer) for the whole life of the bound surface.
 */
VAStatus v4l2r_surface_convert_backing(struct v4l2r_driver *drv,
				       struct v4l2r_surface *surface)
{
	struct v4l2r_convert *conv = surface->ctx ? surface->ctx->conv : NULL;
	const struct v4l2_pix_format_mplane *pix_mp;
	VAStatus status;

	if (!conv)
		return VA_STATUS_ERROR_OPERATION_FAILED;

	pix_mp = &conv->capture_format.fmt.pix_mp;

	/* Backing left over from pre-decode probing may have the wrong
	 * size; replace it. */
	if (surface->backing &&
	    (surface->backing->pixelformat != V4L2_PIX_FMT_NV12 ||
	     surface->backing->nb_planes != 1 ||
	     surface->backing->pitch != pix_mp->plane_fmt[0].bytesperline ||
	     surface->backing->plane_size[0] < pix_mp->plane_fmt[0].sizeimage))
		v4l2r_surface_free_backing(surface);

	if (surface->backing)
		return VA_STATUS_SUCCESS;

	status = backing_alloc(drv, surface, pix_mp->width, pix_mp->height,
			       V4L2_PIX_FMT_NV12);
	if (status != VA_STATUS_SUCCESS)
		return status;

	if (surface->backing->nb_planes != 1 ||
	    surface->backing->pitch != pix_mp->plane_fmt[0].bytesperline ||
	    surface->backing->plane_size[0] < pix_mp->plane_fmt[0].sizeimage) {
		v4l2r_diag(surface->ctx, V4L2R_DIAG_LEVEL_ERROR,
			   V4L2R_DIAG_UNSUPPORTED, "converter-backing", 0,
			   "conversion backing layout mismatch (pitch %u vs %u)",
			   surface->backing->pitch,
			   pix_mp->plane_fmt[0].bytesperline);
		v4l2r_surface_free_backing(surface);
		return VA_STATUS_ERROR_OPERATION_FAILED;
	}

	return VA_STATUS_SUCCESS;
}

/* --- unified surface memory view --- */

int v4l2r_export_capture_dmabufs(struct v4l2r_context *ctx,
				 struct v4l2r_capture_buffer *capture,
				 int capture_index)
{
	for (unsigned int i = 0; i < capture->nb_planes; i++) {
		struct v4l2_exportbuffer exportbuffer = {
			.type = ctx->capture_format.type,
			.index = capture_index,
			.plane = i,
			.flags = O_RDWR | O_CLOEXEC,
		};

		if (capture->dmabuf_fd[i] >= 0)
			continue;

		if (ioctl(ctx->video_fd, VIDIOC_EXPBUF, &exportbuffer) < 0) {
			int ret = -errno;

			v4l2r_diag(ctx, V4L2R_DIAG_LEVEL_ERROR,
				   v4l2r_diag_errno_category(ret), "capture-export",
				   ret, "failed to export CAPTURE buffer %d plane %u: %s",
				   capture_index, i, strerror(-ret));
			return ret;
		}

		capture->dmabuf_fd[i] = exportbuffer.fd;
	}

	return 0;
}

VAStatus v4l2r_surface_capture_view(struct v4l2r_surface *surface,
				    bool need_maps,
				    struct v4l2r_frame_view *view)
{
	struct v4l2r_context *ctx = surface->ctx;
	struct v4l2r_capture_buffer *capture;
	const struct v4l2_format *format;

	memset(view, 0, sizeof(*view));

	if (!ctx || surface->capture_index < 0)
		return VA_STATUS_ERROR_INVALID_SURFACE;

	capture = &ctx->captures[surface->capture_index];
	format = &ctx->capture_format;

	view->info = v4l2r_capture_format_info(ctx);
	if (!view->info)
		return VA_STATUS_ERROR_OPERATION_FAILED;

	view->pixelformat = view->info->pixelformat;
	view->width = v4l2r_format_width(format);
	view->height = v4l2r_format_height(format);
	view->pitch = v4l2r_format_bytesperline(format);
	view->drm_modifier = view->info->drm_modifier;
	view->nb_planes = capture->nb_planes;

	if (v4l2r_export_capture_dmabufs(ctx, capture,
					 surface->capture_index) < 0)
		return VA_STATUS_ERROR_OPERATION_FAILED;

	for (unsigned int i = 0; i < capture->nb_planes; i++) {
		view->plane_size[i] = capture->plane_size[i];
		view->dmabuf_fd[i] = capture->dmabuf_fd[i];
	}

	if (need_maps) {
		for (unsigned int i = 0; i < capture->nb_planes; i++) {
			if (!capture->map[i]) {
				void *addr;

				/* DMABUF-mode buffers have no mmap offset on
				 * the video node; map the dma-buf itself. */
				if (ctx->capture_memory == V4L2_MEMORY_DMABUF)
					addr = mmap(NULL, capture->plane_size[i],
						    PROT_READ | PROT_WRITE,
						    MAP_SHARED,
						    capture->dmabuf_fd[i], 0);
				else
					addr = mmap(NULL, capture->plane_size[i],
						    PROT_READ | PROT_WRITE,
						    MAP_SHARED, ctx->video_fd,
						    capture->plane_mem_offset[i]);
				if (addr == MAP_FAILED)
					return VA_STATUS_ERROR_OPERATION_FAILED;
				capture->map[i] = addr;
			}
			view->map[i] = capture->map[i];
		}
	}

	return VA_STATUS_SUCCESS;
}

/*
 * Resolve the memory behind a surface: the CAPTURE buffer of the decode
 * context when bound, standalone backing (allocated on demand) otherwise.
 */
VAStatus v4l2r_surface_view(struct v4l2r_driver *drv,
			    struct v4l2r_surface *surface, bool need_maps,
			    struct v4l2r_frame_view *view)
{
	memset(view, 0, sizeof(*view));

	/* With a conversion chain the decode CAPTURE buffer holds the raw
	 * decoder format; what clients see is the converted NV12 backing. */
	if (surface->ctx && surface->ctx->conv) {
		if (!surface->backing &&
		    v4l2r_surface_convert_backing(drv, surface) !=
		    VA_STATUS_SUCCESS)
			return VA_STATUS_ERROR_OPERATION_FAILED;
	} else if (surface->ctx && surface->capture_index >= 0) {
		return v4l2r_surface_capture_view(surface, need_maps, view);
	}

	/* Unbound surface: use (or create) standalone backing. */
	if (!surface->backing) {
		VAStatus status = v4l2r_surface_alloc_backing(drv, surface);
		if (status != VA_STATUS_SUCCESS)
			return status;
	}

	view->info = v4l2r_format_by_pixelformat(surface->backing->pixelformat);
	if (!view->info)
		return VA_STATUS_ERROR_OPERATION_FAILED;

	view->pixelformat = surface->backing->pixelformat;
	view->width = surface->backing->width;
	view->height = surface->backing->height;
	view->pitch = surface->backing->pitch;
	view->drm_modifier = surface->backing->imported ?
			     surface->backing->drm_modifier :
			     view->info->drm_modifier;
	if (surface->backing->imported) {
		view->has_layout = true;
		for (unsigned int i = 0; i < 2; i++) {
			view->plane_pitch[i] = surface->backing->plane_pitch[i];
			view->plane_offset[i] = surface->backing->plane_offset[i];
			view->plane_obj[i] = surface->backing->plane_obj[i];
		}
	}
	view->nb_planes = surface->backing->nb_planes;

	for (unsigned int i = 0; i < surface->backing->nb_planes; i++) {
		view->plane_size[i] = surface->backing->plane_size[i];
		view->dmabuf_fd[i] = surface->backing->dmabuf_fd[i];
	}

	if (need_maps) {
		for (unsigned int i = 0; i < surface->backing->nb_planes; i++) {
			if (!surface->backing->map[i]) {
				void *addr = mmap(NULL,
					surface->backing->plane_size[i],
					PROT_READ | PROT_WRITE, MAP_SHARED,
					surface->backing->dmabuf_fd[i], 0);
				if (addr == MAP_FAILED)
					return VA_STATUS_ERROR_OPERATION_FAILED;
				surface->backing->map[i] = addr;
			}
			view->map[i] = surface->backing->map[i];
		}
	}

	return VA_STATUS_SUCCESS;
}

/*
 * Describe the surface memory layout for DRM consumers, following the
 * layout rules of the FFmpeg v4l2-request hwcontext.
 */
static VAStatus fill_prime_descriptor(const struct v4l2r_frame_view *view,
				      uint32_t flags,
				      VADRMPRIMESurfaceDescriptor *desc)
{
	const struct v4l2r_format_info *info = view->info;
	uint32_t width = view->width;
	uint32_t height = view->height;
	uint32_t pitch = view->pitch;
	uint32_t pixelformat __attribute__((unused)) = view->pixelformat;
	uint64_t modifier;
	uint32_t offset0 = 0, offset1, pitch1;
	unsigned int obj0 = 0, obj1 = view->nb_planes > 1 ? 1 : 0;
	bool two_planes;

	modifier = view->has_layout ? view->drm_modifier : info->drm_modifier;

	memset(desc, 0, sizeof(*desc));
	desc->fourcc = info->drm_format;
	desc->width = width;
	desc->height = height;
	desc->num_objects = view->nb_planes;

	for (unsigned int i = 0; i < view->nb_planes; i++) {
		int fd = dup(view->dmabuf_fd[i]);
		if (fd < 0) {
			for (unsigned int j = 0; j < i; j++)
				close(desc->objects[j].fd);
			return VA_STATUS_ERROR_OPERATION_FAILED;
		}
		desc->objects[i].fd = fd;
		desc->objects[i].size = view->plane_size[i];
		desc->objects[i].drm_format_modifier = modifier;
	}

	/* AFBC formats expose a single plane, everything else has separate
	 * luma and chroma planes. */
	two_planes = (modifier >> 56) != DRM_FORMAT_MOD_VENDOR_ARM;

	if (view->has_layout) {
		obj0 = view->plane_obj[0];
		offset0 = view->plane_offset[0];
		pitch = view->plane_pitch[0];
		obj1 = view->plane_obj[1];
		offset1 = view->plane_offset[1];
		pitch1 = view->plane_pitch[1];
	} else {
		uint64_t uv_off = (uint64_t)pitch * height;

		if (uv_off > UINT32_MAX) {
			for (unsigned int i = 0; i < desc->num_objects; i++)
				close(desc->objects[i].fd);
			return VA_STATUS_ERROR_OPERATION_FAILED;
		}
		offset1 = (uint32_t)uv_off;
		pitch1 = pitch;
	}

#if defined(V4L2_PIX_FMT_NV12MT_COL128) && defined(V4L2_PIX_FMT_NV12MT_10_COL128)
	if (pixelformat == V4L2_PIX_FMT_NV12MT_COL128 ||
	    pixelformat == V4L2_PIX_FMT_NV12MT_10_COL128) {
		/* Raspberry Pi SAND tiling: pitch carries the column height. */
		pitch = height;
		pitch1 = pitch / 2;
		offset1 = 0;
	}
#endif
#if defined(V4L2_PIX_FMT_NV12_COL128) && defined(V4L2_PIX_FMT_NV12_10_COL128)
	if (pixelformat == V4L2_PIX_FMT_NV12_COL128 ||
	    pixelformat == V4L2_PIX_FMT_NV12_10_COL128) {
		uint64_t sand_modifier =
			DRM_FORMAT_MOD_BROADCOM_SAND128_COL_HEIGHT(pitch);
		for (unsigned int i = 0; i < desc->num_objects; i++)
			desc->objects[i].drm_format_modifier = sand_modifier;
		offset1 = 128 * height;
		pitch = width;
		if (pixelformat == V4L2_PIX_FMT_NV12_10_COL128)
			pitch *= 2;
		pitch1 = pitch;
	}
#endif

	if ((flags & VA_EXPORT_SURFACE_SEPARATE_LAYERS) && two_planes &&
	    view->nb_planes == 1 &&
	    (info->drm_format == DRM_FORMAT_NV12 ||
	     info->drm_format == DRM_FORMAT_P010) &&
	    modifier == DRM_FORMAT_MOD_LINEAR) {
		bool p010 = info->drm_format == DRM_FORMAT_P010;

		desc->num_layers = 2;
		desc->layers[0].drm_format = p010 ? DRM_FORMAT_R16 : DRM_FORMAT_R8;
		desc->layers[0].num_planes = 1;
		desc->layers[0].object_index[0] = obj0;
		desc->layers[0].offset[0] = offset0;
		desc->layers[0].pitch[0] = pitch;
		desc->layers[1].drm_format = p010 ? DRM_FORMAT_GR1616 : DRM_FORMAT_GR88;
		desc->layers[1].num_planes = 1;
		desc->layers[1].object_index[0] = obj1;
		desc->layers[1].offset[0] = offset1;
		desc->layers[1].pitch[0] = pitch1;

		return VA_STATUS_SUCCESS;
	}

	desc->num_layers = 1;
	desc->layers[0].drm_format = info->drm_format;
	desc->layers[0].num_planes = two_planes ? 2 : 1;
	desc->layers[0].object_index[0] = obj0;
	desc->layers[0].offset[0] = offset0;
	desc->layers[0].pitch[0] = pitch;
	if (two_planes) {
		desc->layers[0].object_index[1] = obj1;
		desc->layers[0].offset[1] = view->has_layout ? offset1 :
					    (view->nb_planes > 1 ? 0 : offset1);
		desc->layers[0].pitch[1] = pitch1;
	}

	return VA_STATUS_SUCCESS;
}

VAStatus v4l2r_ExportSurfaceHandle(VADriverContextP va_ctx, VASurfaceID surface_id,
				   uint32_t mem_type, uint32_t flags,
				   void *descriptor)
{
	struct v4l2r_driver *drv = v4l2r_driver(va_ctx);
	struct v4l2r_surface *surface;
	struct v4l2r_frame_view view;
	VAStatus status;

	if (!descriptor)
		return VA_STATUS_ERROR_INVALID_PARAMETER;

	if (mem_type != VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2)
		return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;

	surface = V4L2R_SURFACE_GET(drv, surface_id);
	if (!surface)
		return VA_STATUS_ERROR_INVALID_SURFACE;

	/* vaExportSurfaceHandle() does no synchronization, and the exported
	 * dma-buf carries no fence. Wait for the decode (and any format
	 * conversion) to finish so a consumer that does not vaSyncSurface()
	 * itself (e.g. --vo=dmabuf-wayland) cannot read a partially decoded
	 * frame. No-op for unbound or already-idle surfaces. */
	status = v4l2r_surface_ready(surface);
	if (status != VA_STATUS_SUCCESS)
		return status;

	status = v4l2r_surface_view(drv, surface, false, &view);
	if (status != VA_STATUS_SUCCESS)
		return status;

	return fill_prime_descriptor(&view, flags, descriptor);
}

/* --- unsupported display path --- */

VAStatus v4l2r_PutSurface(VADriverContextP va_ctx, VASurfaceID surface,
			  void *draw, short srcx, short srcy,
			  unsigned short srcw, unsigned short srch,
			  short destx, short desty,
			  unsigned short destw, unsigned short desth,
			  VARectangle *cliprects, unsigned int number_cliprects,
			  unsigned int flags)
{
	(void)va_ctx; (void)surface; (void)draw; (void)srcx; (void)srcy;
	(void)srcw; (void)srch; (void)destx; (void)desty; (void)destw;
	(void)desth; (void)cliprects; (void)number_cliprects; (void)flags;
	return VA_STATUS_ERROR_UNIMPLEMENTED;
}

VAStatus v4l2r_LockSurface(VADriverContextP va_ctx, VASurfaceID surface,
			   unsigned int *fourcc, unsigned int *luma_stride,
			   unsigned int *chroma_u_stride,
			   unsigned int *chroma_v_stride,
			   unsigned int *luma_offset,
			   unsigned int *chroma_u_offset,
			   unsigned int *chroma_v_offset,
			   unsigned int *buffer_name, void **buffer)
{
	(void)va_ctx; (void)surface; (void)fourcc; (void)luma_stride;
	(void)chroma_u_stride; (void)chroma_v_stride; (void)luma_offset;
	(void)chroma_u_offset; (void)chroma_v_offset; (void)buffer_name;
	(void)buffer;
	return VA_STATUS_ERROR_UNIMPLEMENTED;
}

VAStatus v4l2r_UnlockSurface(VADriverContextP va_ctx, VASurfaceID surface)
{
	(void)va_ctx; (void)surface;
	return VA_STATUS_ERROR_UNIMPLEMENTED;
}
