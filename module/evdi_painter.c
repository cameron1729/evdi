// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2013 - 2026 DisplayLink (UK) Ltd.
 *
 * This file is subject to the terms and conditions of the GNU General Public
 * License v2. See the file COPYING in the main directory of this archive for
 * more details.
 */

#include "linux/thread_info.h"
#include "linux/mm.h"
#include <linux/version.h>
#ifdef EVDI_HAVE_DRM_IOCTL_COMPAT_T
#include <linux/idr.h>
#include <drm/drm_file.h>
#include <drm/drm_vblank.h>
#include <drm/drm_ioctl.h>
#include <drm/drm_gem_framebuffer_helper.h>
#elif defined(EVDI_HAVE_DRMP_H)
#include <drm/drmP.h>
#endif
#include <drm/drm_edid.h>
#include <drm/drm_cache.h>
#include "evdi_drm.h"
#include "evdi_drm_drv.h"
#include "evdi_cursor.h"
#include "evdi_params.h"
#include "evdi_i2c.h"
#include <linux/mutex.h>
#include <linux/compiler.h>
#include <linux/platform_device.h>
#include <linux/completion.h>
#include <linux/ktime.h>
#include <linux/debugfs.h>
#include <linux/dma-buf.h>
#include <linux/vt_kern.h>
#include <linux/vmalloc.h>
#include <linux/overflow.h>
#include <linux/dma-resv.h>
#include <linux/dma-fence.h>
#include <linux/sync_file.h>
#include <linux/file.h>
#include <linux/timer.h>
#include <linux/capability.h>
#ifdef EVDI_HAVE_COMPILER_ATTRIBUTES_H
#include <linux/compiler_attributes.h>
#endif

/*
 * MODULE_IMPORT_NS requires a string literal since 6.13; before that it took a
 * bare token. The bare-token probe stops compiling exactly at 6.13, so prefer
 * it; fall back to the string form for the macro's earlier (token) era.
 */
#ifdef EVDI_HAVE_MODULE_IMPORT_NS
MODULE_IMPORT_NS(DMA_BUF);
#elif defined(EVDI_HAVE_MODULE_IMPORT_NS_STRING)
MODULE_IMPORT_NS("DMA_BUF");
#endif

#ifdef EVDI_HAVE_DRM_PROBE_HELPER_H
#include <drm/drm_probe_helper.h>
#endif

struct evdi_event_cursor_set_pending {
	struct drm_pending_event base;
	struct drm_evdi_event_cursor_set cursor_set;
};

struct evdi_event_cursor_move_pending {
	struct drm_pending_event base;
	struct drm_evdi_event_cursor_move cursor_move;
};

struct evdi_event_update_ready_pending {
	struct drm_pending_event base;
	struct drm_evdi_event_update_ready update_ready;
};

struct evdi_event_dpms_pending {
	struct drm_pending_event base;
	struct drm_evdi_event_dpms dpms;
};

struct evdi_event_mode_changed_pending {
	struct drm_pending_event base;
	struct drm_evdi_event_mode_changed mode_changed;
};

struct evdi_event_crtc_state_pending {
	struct drm_pending_event base;
	struct drm_evdi_event_crtc_state crtc_state;
};

struct evdi_event_ddcci_data_pending {
	struct drm_pending_event base;
	struct drm_evdi_event_ddcci_data ddcci_data;
};

#define MAX_DIRTS 16
#define EDID_EXT_BLOCK_SIZE 128
#define MAX_EDID_SIZE (255 * EDID_EXT_BLOCK_SIZE + sizeof(struct edid))
#define I2C_ADDRESS_DDCCI 0x37
#define DDCCI_TIMEOUT_MS 50

/* Experimental capture-copy batching: 0/1 keep the existing per-row path. */
static unsigned int evdi_copy_batch_rows;
module_param_named(copy_batch_rows, evdi_copy_batch_rows, uint, 0644);
MODULE_PARM_DESC(copy_batch_rows,
	"Maximum contiguous full-width rows per capture copy (0/1: per-row)");

static unsigned int evdi_shared_capture_abi = DRM_EVDI_SHARED_CAPTURE_VERSION;
module_param_named(shared_capture_abi, evdi_shared_capture_abi, uint, 0444);
MODULE_PARM_DESC(shared_capture_abi, "Experimental shared capture ABI version");

struct evdi_shared_capture;

struct evdi_painter {
	bool is_connected;
	struct edid *edid;
	unsigned int edid_length;

	struct mutex lock;
	struct drm_clip_rect dirty_rects[MAX_DIRTS];
	int num_dirts;
	struct evdi_framebuffer *scanout_fb;
	struct evdi_shared_capture *shared_capture;
	u64 shared_next_token;
	bool shared_powered;

	struct drm_file *drm_filp;
	struct drm_device *drm_device;

	bool was_update_requested;
	bool needs_full_modeset;
	struct drm_crtc *crtc;
	struct drm_pending_vblank_event *vblank;

	struct list_head pending_events;
	struct delayed_work send_events_work;

	struct completion ddcci_response_received;
	char *ddcci_buffer;
	unsigned int ddcci_buffer_length;
	struct notifier_block vt_notifier;
	int fg_console;
#ifdef EVDI_HAVE_DRM_DEBUGFS_ROOT
	struct dentry *debugfs_measure_copy;
#endif
};

static void expand_rect(struct drm_clip_rect *a, const struct drm_clip_rect *b)
{
	a->x1 = min(a->x1, b->x1);
	a->y1 = min(a->y1, b->y1);
	a->x2 = max(a->x2, b->x2);
	a->y2 = max(a->y2, b->y2);
}

static int rect_area(const struct drm_clip_rect *r)
{
	return (r->x2 - r->x1) * (r->y2 - r->y1);
}

static void merge_dirty_rects(struct drm_clip_rect *rects, int *count)
{
	int a, b;

	for (a = 0; a < *count - 1; ++a) {
		for (b = a + 1; b < *count;) {
			/* collapse to bounding rect if it is fewer pixels */
			const int area_a = rect_area(&rects[a]);
			const int area_b = rect_area(&rects[b]);
			struct drm_clip_rect bounding_rect = rects[a];

			expand_rect(&bounding_rect, &rects[b]);

			if (rect_area(&bounding_rect) <= area_a + area_b) {
				rects[a] = bounding_rect;
				rects[b] = rects[*count - 1];
				/* repass */
				b = a + 1;
				--*count;
			} else {
				++b;
			}
		}
	}
}

static void collapse_dirty_rects(struct drm_clip_rect *rects, int *count)
{
	int i;

	EVDI_VERBOSE("Not enough space for rects. They will be collapsed");

	for (i = 1; i < *count; ++i)
		expand_rect(&rects[0], &rects[i]);

	*count = 1;
}

#if defined(EVDI_HAVE_IOSYS_MAP) && defined(CONFIG_X86)
static int copy_primary_pixels_on_xe(struct evdi_framebuffer *efb,
			       char __user *buffer,
			       int buf_byte_stride,
			       int const max_x,
			       int const max_y)
{
	int y;
	struct drm_framebuffer *fb = &efb->base;
	const int byte_span = max_x * 4;
	struct iosys_map dst_mapping = IOSYS_MAP_INIT_VADDR(vmalloc(max_x * 4));

	if (!dst_mapping.vaddr)
		return -ENOMEM;

	for (y = 0; y < max_y; ++y) {
		const int src_offset = fb->offsets[0] + fb->pitches[0] * y;
		struct iosys_map src_mapping = IOSYS_MAP_INIT_VADDR((char *)efb->obj->vmapping + src_offset);
		const int dst_offset = buf_byte_stride * y;
		char __user *dst = buffer + dst_offset;

		drm_clflush_virt_range(src_mapping.vaddr, byte_span);
		drm_memcpy_from_wc(&dst_mapping, &src_mapping, byte_span);
		if (copy_to_user(dst, dst_mapping.vaddr, byte_span)) {
			vfree(dst_mapping.vaddr);
			return -EFAULT;
		}

		src_mapping.vaddr += fb->pitches[0];
		dst += buf_byte_stride;
	}

	vfree(dst_mapping.vaddr);
	return 0;

}
#endif

static int copy_primary_pixels(struct evdi_framebuffer *efb,
			       char __user *buffer,
			       int buf_byte_stride,
			       int num_rects, struct drm_clip_rect *rects,
			       int const max_x,
			       int const max_y)
{
	struct drm_framebuffer *fb = &efb->base;
	struct drm_clip_rect *r;
	const unsigned int batch_rows = READ_ONCE(evdi_copy_batch_rows);

	EVDI_CHECKPT();

#if defined(EVDI_HAVE_IOSYS_MAP) && defined(CONFIG_X86)
	if (efb->is_from_xe)
		return copy_primary_pixels_on_xe(efb, buffer, buf_byte_stride, max_x, max_y);
#endif

	for (r = rects; r != rects + num_rects; ++r) {
		const int byte_offset = r->x1 * 4;
		const int byte_span = (r->x2 - r->x1) * 4;
		const int src_offset = fb->offsets[0] +
				       fb->pitches[0] * r->y1 + byte_offset;
		const char *src = (char *)efb->obj->vmapping + src_offset;
		const int dst_offset = buf_byte_stride * r->y1 + byte_offset;
		char __user *dst = buffer + dst_offset;
		int y = r->y2 - r->y1;

		/* rect size may correspond to previous resolution */
		if (max_x < r->x2 || max_y < r->y2) {
			EVDI_WARN("Rect size beyond expected dimensions\n");
			return -EFAULT;
		}

		EVDI_VERBOSE("copy rect %d,%d-%d,%d\n", r->x1, r->y1, r->x2,
			     r->y2);

		/* Only combine complete rows with no source or destination padding.
		 * Keep CPU-access bracketing in the caller and flush every byte before
		 * copying it. Partial rectangles and pitched buffers retain the old path.
		 */
		if (batch_rows > 1 && byte_span > 0 && r->x1 == 0 &&
		    r->x2 == max_x && fb->pitches[0] == (unsigned int)byte_span &&
		    buf_byte_stride == byte_span) {
			while (y > 0) {
				const size_t rows = min_t(size_t, y, batch_rows);
				size_t bytes;

				if (check_mul_overflow((size_t)byte_span, rows, &bytes))
					break; /* Preserve the per-row fallback on overflow. */
#if defined(CONFIG_X86)
				drm_clflush_virt_range((void *)src, bytes);
#endif
				if (copy_to_user(dst, src, bytes))
					return -EFAULT;
				src += bytes;
				dst += bytes;
				y -= rows;
			}
		}

		for (; y > 0; --y) {
#if defined(CONFIG_X86)
			drm_clflush_virt_range((void *)src, byte_span);
#endif
			if (copy_to_user(dst, src, byte_span))
				return -EFAULT;

			src += fb->pitches[0];
			dst += buf_byte_stride;
		}
	}

	return 0;
}

static void copy_cursor_pixels(struct evdi_framebuffer *efb,
			       char __user *buffer,
			       int buf_byte_stride,
			       struct evdi_cursor *cursor)
{
	evdi_cursor_lock(cursor);
	if (evdi_cursor_compose_and_copy(cursor,
					 efb,
					 buffer,
					 buf_byte_stride))
		EVDI_ERROR("Failed to blend cursor\n");

	evdi_cursor_unlock(cursor);
}

#define painter_lock(painter)                           \
	do {                                            \
		EVDI_VERBOSE("Painter lock\n");         \
		mutex_lock(&painter->lock);             \
	} while (0)

#define painter_unlock(painter)                         \
	do {                                            \
		EVDI_VERBOSE("Painter unlock\n");       \
		mutex_unlock(&painter->lock);           \
	} while (0)

bool evdi_painter_is_connected(struct evdi_painter *painter)
{
	return painter ? painter->is_connected : false;
}

u8 *evdi_painter_get_edid_copy(struct evdi_device *evdi)
{
	u8 *block = NULL;

	EVDI_CHECKPT();

	painter_lock(evdi->painter);
	if (evdi_painter_is_connected(evdi->painter) &&
		evdi->painter->edid &&
		evdi->painter->edid_length) {
		block = kmalloc(evdi->painter->edid_length, GFP_KERNEL);
		if (block) {
			memcpy(block,
			       evdi->painter->edid,
			       evdi->painter->edid_length);
		}
	}
	painter_unlock(evdi->painter);
	return block;
}

static bool is_evdi_event_squashable(struct drm_pending_event *event)
{
	return event->event->type == DRM_EVDI_EVENT_CURSOR_SET ||
	       event->event->type == DRM_EVDI_EVENT_CURSOR_MOVE;
}

static void evdi_painter_add_event_to_pending_list(
	struct evdi_painter *painter,
	struct drm_pending_event *event)
{
	unsigned long flags;
	struct drm_pending_event *last_event = NULL;
	struct list_head *list = NULL;

	spin_lock_irqsave(&painter->drm_device->event_lock, flags);

	list = &painter->pending_events;
	if (!list_empty(list)) {
		last_event =
		  list_last_entry(list, struct drm_pending_event, link);
	}

	if (last_event &&
	    event->event->type == last_event->event->type &&
	    is_evdi_event_squashable(event)) {
		list_replace(&last_event->link, &event->link);
		kfree(last_event);
	} else
		list_add_tail(&event->link, list);

	spin_unlock_irqrestore(&painter->drm_device->event_lock, flags);
}

static bool evdi_painter_flush_pending_events(struct evdi_painter *painter)
{
	unsigned long flags;
	struct drm_pending_event *event_to_be_sent = NULL;
	struct list_head *list = NULL;
	bool has_space = false;
	bool flushed_all = false;

	spin_lock_irqsave(&painter->drm_device->event_lock, flags);

	list = &painter->pending_events;
	while ((event_to_be_sent = list_first_entry_or_null(
			list, struct drm_pending_event, link))) {
		has_space = drm_event_reserve_init_locked(painter->drm_device,
		    painter->drm_filp, event_to_be_sent,
		    event_to_be_sent->event) == 0;
		if (has_space) {
			list_del_init(&event_to_be_sent->link);
			drm_send_event_locked(painter->drm_device,
					      event_to_be_sent);
		} else
			break;
	}

	flushed_all = list_empty(&painter->pending_events);
	spin_unlock_irqrestore(&painter->drm_device->event_lock, flags);

	return flushed_all;
}

static void evdi_painter_send_event(struct evdi_painter *painter,
				    struct drm_pending_event *event)
{
	if (!event) {
		EVDI_ERROR("Null drm event!\n");
		return;
	}

	if (!painter->drm_filp) {
		EVDI_VERBOSE("Painter is not connected!");
		drm_event_cancel_free(painter->drm_device, event);
		return;
	}

	if (!painter->drm_device) {
		EVDI_WARN("Painter is not connected to drm device!\n");
		drm_event_cancel_free(painter->drm_device, event);
		return;
	}

	if (!painter->is_connected) {
		EVDI_WARN("Painter is not connected!\n");
		drm_event_cancel_free(painter->drm_device, event);
		return;
	}

	evdi_painter_add_event_to_pending_list(painter, event);
	if (delayed_work_pending(&painter->send_events_work))
		return;

	if (evdi_painter_flush_pending_events(painter))
		return;

	schedule_delayed_work(&painter->send_events_work, msecs_to_jiffies(5));
}

static struct drm_pending_event *create_update_ready_event(void)
{
	struct evdi_event_update_ready_pending *event;

	event = kzalloc_obj(*event, GFP_KERNEL);
	if (!event) {
		EVDI_ERROR("Failed to create update ready event\n");
		return NULL;
	}

	event->update_ready.base.type = DRM_EVDI_EVENT_UPDATE_READY;
	event->update_ready.base.length = sizeof(event->update_ready);
	event->base.event = &event->update_ready.base;
	return &event->base;
}

static void evdi_painter_send_update_ready(struct evdi_painter *painter)
{
	struct drm_pending_event *event = create_update_ready_event();

	evdi_painter_send_event(painter, event);
}

static uint32_t evdi_painter_get_gem_handle(struct evdi_painter *painter,
					   struct evdi_gem_object *obj)
{
	uint32_t handle = 0;

	if (!obj)
		return 0;

	handle = evdi_gem_object_handle_lookup(painter->drm_filp, &obj->base);

	if (handle)
		return handle;

	if (drm_gem_handle_create(painter->drm_filp,
			      &obj->base, &handle)) {
		EVDI_ERROR("Failed to create gem handle for %p\n",
			painter->drm_filp);
	}

	return handle;
}

static struct drm_pending_event *create_cursor_set_event(
		struct evdi_painter *painter,
		struct evdi_cursor *cursor)
{
	struct evdi_event_cursor_set_pending *event;
	struct evdi_gem_object *eobj = NULL;

	event = kzalloc_obj(*event, GFP_KERNEL);
	if (!event) {
		EVDI_ERROR("Failed to create cursor set event\n");
		return NULL;
	}

	event->cursor_set.base.type = DRM_EVDI_EVENT_CURSOR_SET;
	event->cursor_set.base.length = sizeof(event->cursor_set);

	evdi_cursor_lock(cursor);
	event->cursor_set.enabled = evdi_cursor_enabled(cursor);
	evdi_cursor_hotpoint(cursor, &event->cursor_set.hot_x,
				     &event->cursor_set.hot_y);
	evdi_cursor_size(cursor,
		&event->cursor_set.width,
		&event->cursor_set.height);
	evdi_cursor_format(cursor, &event->cursor_set.pixel_format);
	evdi_cursor_stride(cursor, &event->cursor_set.stride);
	eobj = evdi_cursor_gem(cursor);
	event->cursor_set.buffer_handle =
		evdi_painter_get_gem_handle(painter, eobj);
	if (eobj)
		event->cursor_set.buffer_length = eobj->base.size;
	if (!event->cursor_set.buffer_handle) {
		event->cursor_set.enabled = false;
		event->cursor_set.buffer_length = 0;
	}
	evdi_cursor_unlock(cursor);

	event->base.event = &event->cursor_set.base;
	return &event->base;
}

void evdi_painter_send_cursor_set(struct evdi_painter *painter,
				  struct evdi_cursor *cursor)
{
	struct drm_pending_event *event =
		create_cursor_set_event(painter, cursor);

	evdi_painter_send_event(painter, event);
}

static struct drm_pending_event *create_cursor_move_event(
		struct evdi_cursor *cursor)
{
	struct evdi_event_cursor_move_pending *event;

	event = kzalloc_obj(*event, GFP_KERNEL);
	if (!event) {
		EVDI_ERROR("Failed to create cursor move event\n");
		return NULL;
	}

	event->cursor_move.base.type = DRM_EVDI_EVENT_CURSOR_MOVE;
	event->cursor_move.base.length = sizeof(event->cursor_move);

	evdi_cursor_lock(cursor);
	evdi_cursor_position(
		cursor,
		&event->cursor_move.x,
		&event->cursor_move.y);
	evdi_cursor_unlock(cursor);

	event->base.event = &event->cursor_move.base;
	return &event->base;
}

void evdi_painter_send_cursor_move(struct evdi_painter *painter,
				   struct evdi_cursor *cursor)
{
	struct drm_pending_event *event = create_cursor_move_event(cursor);

	evdi_painter_send_event(painter, event);
}

static struct drm_pending_event *create_dpms_event(int mode, gfp_t flags)
{
	struct evdi_event_dpms_pending *event;

	event = kzalloc_obj(*event, flags);
	if (!event) {
		EVDI_ERROR("Failed to create dpms event\n");
		return NULL;
	}

	event->dpms.base.type = DRM_EVDI_EVENT_DPMS;
	event->dpms.base.length = sizeof(event->dpms);
	event->dpms.mode = mode;
	event->base.event = &event->dpms.base;
	return &event->base;
}

static void evdi_painter_send_dpms(struct evdi_painter *painter, int mode,
				   gfp_t flags)
{
	struct drm_pending_event *event = create_dpms_event(mode, flags);

	EVDI_TEST_HOOK(evdi_testhook_painter_send_dpms(mode));
	evdi_painter_send_event(painter, event);
}

static struct drm_pending_event *create_mode_changed_event(
	struct drm_display_mode *current_mode,
	int32_t bits_per_pixel,
	uint32_t pixel_format)
{
	struct evdi_event_mode_changed_pending *event;

	event = kzalloc_obj(*event, GFP_KERNEL);
	if (!event) {
		EVDI_ERROR("Failed to create mode changed event\n");
		return NULL;
	}

	event->mode_changed.base.type = DRM_EVDI_EVENT_MODE_CHANGED;
	event->mode_changed.base.length = sizeof(event->mode_changed);

	event->mode_changed.hdisplay = current_mode->hdisplay;
	event->mode_changed.vdisplay = current_mode->vdisplay;
	event->mode_changed.vrefresh = drm_mode_vrefresh(current_mode);
	event->mode_changed.bits_per_pixel = bits_per_pixel;
	event->mode_changed.pixel_format = pixel_format;

	event->base.event = &event->mode_changed.base;
	return &event->base;
}

static void evdi_painter_send_mode_changed(
	struct evdi_painter *painter,
	struct drm_display_mode *current_mode,
	int32_t bits_per_pixel,
	uint32_t pixel_format)
{
	struct drm_pending_event *event = create_mode_changed_event(
		current_mode, bits_per_pixel, pixel_format);

	EVDI_TEST_HOOK(evdi_testhook_painter_send_mode_changed(current_mode));
	evdi_painter_send_event(painter, event);
}

int evdi_painter_get_num_dirts(struct evdi_painter *painter)
{
	int num_dirts;

	if (painter == NULL) {
		EVDI_WARN("Painter is not connected!\n");
		return 0;
	}

	painter_lock(painter);

	num_dirts = painter->num_dirts;

	painter_unlock(painter);

	return num_dirts;
}

struct drm_clip_rect evdi_painter_framebuffer_size(
	struct evdi_painter *painter)
{
	struct drm_clip_rect rect = {0, 0, 0, 0};
	struct evdi_framebuffer *efb = NULL;

	if (painter == NULL) {
		EVDI_WARN("Painter is not connected!\n");
		return rect;
	}

	painter_lock(painter);
	efb = painter->scanout_fb;
	if (!efb) {
		if (painter->is_connected)
			EVDI_WARN("Scanout buffer not set.\n");
		goto unlock;
	}
	rect.x1 = 0;
	rect.y1 = 0;
	rect.x2 = efb->base.width;
	rect.y2 = efb->base.height;
unlock:
	painter_unlock(painter);
	return rect;
}

void evdi_painter_mark_dirty(struct evdi_device *evdi,
			     const struct drm_clip_rect *dirty_rect)
{
	struct drm_clip_rect rect;
	struct evdi_framebuffer *efb = NULL;
	struct evdi_painter *painter = evdi->painter;

	if (painter == NULL) {
		EVDI_WARN("Painter is not connected!\n");
		return;
	}

	painter_lock(painter);
	efb = painter->scanout_fb;
	if (!efb) {
		if (painter->is_connected)
			EVDI_WARN("(card%d) Skip clip rect. Scanout buffer not set.\n",
			   evdi->dev_index);
		goto unlock;
	}

	rect = evdi_framebuffer_sanitize_rect(efb, dirty_rect);

	EVDI_VERBOSE("(card%d) %d,%d-%d,%d\n", evdi->dev_index, rect.x1,
		     rect.y1, rect.x2, rect.y2);

	if (painter->num_dirts == MAX_DIRTS)
		merge_dirty_rects(&painter->dirty_rects[0],
				  &painter->num_dirts);

	if (painter->num_dirts == MAX_DIRTS)
		collapse_dirty_rects(&painter->dirty_rects[0],
				     &painter->num_dirts);

	memcpy(&painter->dirty_rects[painter->num_dirts], &rect, sizeof(rect));
	painter->num_dirts++;

unlock:
	painter_unlock(painter);
}

static void evdi_send_vblank(struct drm_crtc *crtc,
			     struct drm_pending_vblank_event *vblank)
{
	if (crtc && vblank) {
		unsigned long flags = 0;

		spin_lock_irqsave(&crtc->dev->event_lock, flags);
		drm_crtc_send_vblank_event(crtc, vblank);
		spin_unlock_irqrestore(&crtc->dev->event_lock, flags);
	}
}

static void evdi_painter_send_vblank(struct evdi_painter *painter)
{
	EVDI_CHECKPT();

	evdi_send_vblank(painter->crtc, painter->vblank);

	painter->crtc = NULL;
	painter->vblank = NULL;
}

/* BEGIN VINO_SHARED_CAPTURE_IMPLEMENTATION */
/* ABI 2 tracks a pending flip acknowledgement, never an unsignalled
 * userspace-controlled fence on the compositor's reservation. The GPU
 * job itself must participate in implicit sync on the original DMA-buf.
 */
#define EVDI_SHARED_CAPTURE_TIMEOUT_MS 1000

struct evdi_shared_capture {
	struct evdi_framebuffer *fb;
	struct timer_list timeout;
	int lease_error;
	struct drm_crtc *crtc;
	struct drm_pending_vblank_event *vblank;
	u64 token;
};

/* The only concurrent caller is the timer. Every other path holds the
 * painter lock and joins the timer before accessing the ACK or lease_error.
 */
static void evdi_shared_capture_ack(struct evdi_shared_capture *capture)
{
	evdi_send_vblank(capture->crtc, capture->vblank);
	capture->crtc = NULL;
	capture->vblank = NULL;
}

static void evdi_shared_capture_timeout(struct timer_list *timer)
{
	struct evdi_shared_capture *capture =
		timer_container_of(capture, timer, timeout);

	capture->lease_error = -ETIMEDOUT;
	evdi_shared_capture_ack(capture);
}

/* The painter lock serialises acknowledgement ownership with modesets,
 * disconnect and release. New dirty rectangles and flip events belong
 * to the next request and must remain untouched.
 */
static int evdi_shared_capture_cancel(struct evdi_painter *painter, int error)
{
	struct evdi_shared_capture *capture = painter->shared_capture;

	if (!capture)
		return -ESTALE;
	painter->shared_capture = NULL;
	timer_shutdown_sync(&capture->timeout);
	if (capture->lease_error)
		error = -ESTALE;
	evdi_shared_capture_ack(capture);
	drm_framebuffer_put(&capture->fb->base);
	kfree(capture);
	return error;
}

int evdi_painter_acquire_frame_ioctl(struct drm_device *drm_dev, void *data,
				   struct drm_file *file)
{
	struct evdi_device *evdi = drm_dev->dev_private;
	struct evdi_painter *painter = evdi->painter;
	struct drm_evdi_acquire_frame *cmd = data;
	struct evdi_shared_capture *capture = NULL;
	struct evdi_framebuffer *efb;
	struct drm_framebuffer *fb;
	struct dma_buf *dmabuf;
	struct dma_fence *ready = NULL;
	struct sync_file *sync;
	int buffer_fd = -1, ready_fd = -1;
	int ret;

	if (cmd->version != DRM_EVDI_SHARED_CAPTURE_VERSION || cmd->flags ||
	    cmd->reserved[0] || cmd->reserved[1])
		return -EINVAL;
	/* The original export may be writable and can outlive the token.
	 * Ordinary EVDI clients must never receive this descriptor.
	 */
	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (!painter)
		return -ENODEV;

	painter_lock(painter);
	if (!painter->is_connected || painter->drm_filp != file) {
		ret = -EACCES;
		goto out;
	}
	if (painter->shared_capture) {
		ret = -EBUSY;
		goto out;
	}
	if (!evdi->cursor_events_enabled) {
		ret = -EOPNOTSUPP;
		goto out;
	}
	efb = painter->scanout_fb;
	if (!efb || !READ_ONCE(painter->shared_powered) || painter->num_dirts <= 0) {
		ret = -EAGAIN;
		goto out;
	}
	fb = &efb->base;
	/* Only the supervised 1080p AMDGPU test. Refuse suballocations
	 * with an offset, oversized backings and unexpected row layouts.
	 * The client also checks the BO's implicit-sync policy before use.
	 */
	if (!efb->obj || !efb->obj->base.import_attach ||
	    fb->format->format != DRM_FORMAT_XRGB8888 ||
	    fb->format->num_planes != 1 || fb->modifier != DRM_FORMAT_MOD_LINEAR ||
	    fb->width != 1920 || fb->height != 1080 || fb->offsets[0] ||
	    fb->pitches[0] < 1920 * 4 || fb->pitches[0] > 2048 * 4 ||
	    fb->pitches[0] % 4) {
		ret = -EOPNOTSUPP;
		goto out;
	}
	dmabuf = efb->obj->base.import_attach->dmabuf;
	if (!dmabuf->owner || strcmp(dmabuf->owner->name, "amdgpu") ||
	    !(dmabuf->file->f_mode & FMODE_READ)) {
		ret = -EOPNOTSUPP;
		goto out;
	}
	/* Allow eight padding rows and rounding up to a 64 KiB boundary.
	 * The bounds above keep both products below 9 MiB.
	 */
	if (dmabuf->size != efb->obj->base.size ||
	    dmabuf->size < fb->pitches[0] * 1080 ||
	    dmabuf->size > fb->pitches[0] * 1088 + 65535) {
		ret = -EINVAL;
		goto out;
	}
	if (painter->shared_next_token == U64_MAX) {
		ret = -EOVERFLOW;
		goto out;
	}
	capture = kzalloc(sizeof(*capture), GFP_KERNEL);
	if (!capture) {
		ret = -ENOMEM;
		goto out;
	}
	buffer_fd = get_unused_fd_flags(O_CLOEXEC);
	if (buffer_fd < 0) {
		ret = buffer_fd;
		goto out;
	}
	ready_fd = get_unused_fd_flags(O_CLOEXEC);
	if (ready_fd < 0) {
		ret = ready_fd;
		goto out;
	}

	/* A snapshot covers prior writers only. A later write and the GPU
	 * copy are ordered by AMDGPU submissions on this same reservation.
	 * Do not block on reservation lock ordering under the painter lock.
	 */
	if (!dma_resv_trylock(dmabuf->resv)) {
		ret = -EAGAIN;
		goto out;
	}
	ret = dma_resv_get_singleton(dmabuf->resv, DMA_RESV_USAGE_WRITE, &ready);
	dma_resv_unlock(dmabuf->resv);
	if (ret)
		goto out;
	if (!ready)
		ready = dma_fence_get_stub();
	sync = sync_file_create(ready);
	dma_fence_put(ready);
	if (!sync) {
		ret = -ENOMEM;
		goto out;
	}

	/* No fallible operations after consuming the dirty state. The
	 * acknowledgement and the exported file have separate lifetimes.
	 */
	timer_setup(&capture->timeout, evdi_shared_capture_timeout, 0);
	drm_framebuffer_get(fb);
	capture->fb = efb;
	capture->token = ++painter->shared_next_token;
	capture->crtc = painter->crtc;
	capture->vblank = painter->vblank;
	painter->crtc = NULL;
	painter->vblank = NULL;
	painter->num_dirts = 0;
	painter->shared_capture = capture;
	cmd->dmabuf_fd = buffer_fd;
	cmd->ready_fence_fd = ready_fd;
	cmd->width = fb->width;
	cmd->height = fb->height;
	cmd->pitch = fb->pitches[0];
	cmd->format = fb->format->format;
	cmd->offset = fb->offsets[0];
	cmd->modifier = fb->modifier;
	cmd->size = dmabuf->size;
	cmd->token = capture->token;
	get_dma_buf(dmabuf);
	fd_install(buffer_fd, dmabuf->file);
	fd_install(ready_fd, sync->file);
	mod_timer(&capture->timeout,
		  jiffies + msecs_to_jiffies(EVDI_SHARED_CAPTURE_TIMEOUT_MS));
	painter_unlock(painter);
	return 0;

out:
	if (ready_fd >= 0)
		put_unused_fd(ready_fd);
	if (buffer_fd >= 0)
		put_unused_fd(buffer_fd);
	kfree(capture);
	painter_unlock(painter);
	return ret;
}

int evdi_painter_release_frame_ioctl(struct drm_device *drm_dev, void *data,
				   struct drm_file *file)
{
	struct evdi_device *evdi = drm_dev->dev_private;
	struct evdi_painter *painter = evdi->painter;
	struct drm_evdi_release_frame *cmd = data;
	struct evdi_shared_capture *capture;
	int ret;

	if (!cmd->token || cmd->flags || cmd->reserved)
		return -EINVAL;
	if (!painter)
		return -ENODEV;
	painter_lock(painter);
	if (painter->drm_filp != file) {
		ret = -EACCES;
		goto out;
	}
	capture = painter->shared_capture;
	if (!capture || capture->token != cmd->token) {
		ret = -ESTALE;
		goto out;
	}
	/* The client must finish copying before RELEASE. GPU access is
	 * ordered by the exporter's reservation independently of this ACK.
	 */
	ret = evdi_shared_capture_cancel(painter, 0);
	if (!READ_ONCE(painter->shared_powered))
		ret = -ESTALE;
out:
	painter_unlock(painter);
	return ret;
}
/* END VINO_SHARED_CAPTURE_IMPLEMENTATION */

void evdi_painter_set_vblank(
	struct evdi_painter *painter,
	struct drm_crtc *crtc,
	struct drm_pending_vblank_event *vblank)
{
	EVDI_CHECKPT();

	if (painter) {
		painter_lock(painter);

		evdi_painter_send_vblank(painter);

		if (painter->num_dirts > 0 && painter->is_connected) {
			painter->crtc = crtc;
			painter->vblank = vblank;
		} else {
			evdi_send_vblank(crtc, vblank);
		}

		painter_unlock(painter);
	} else {
		evdi_send_vblank(crtc, vblank);
	}
}

void evdi_painter_send_update_ready_if_needed(struct evdi_painter *painter)
{
	EVDI_CHECKPT();
	if (painter) {
		painter_lock(painter);
/* Cursor-plane behaviour from the 5.10 DRM line; no API of its own, so it is
 * keyed to the same boundary as the drm_prime_pages_to_sg() signature change.
 */
#ifdef EVDI_HAVE_DRM_PRIME_PAGES_TO_SG_DEV
		if (painter->was_update_requested && painter->num_dirts) {
#else
		if (painter->was_update_requested) {
#endif
			evdi_painter_send_update_ready(painter);
			painter->was_update_requested = false;
		}

		painter_unlock(painter);
	} else {
		EVDI_WARN("Painter does not exist!\n");
	}
}

static const char * const dpms_str[] = { "on", "standby", "suspend", "off" };

void evdi_painter_dpms_notify(struct evdi_painter *painter, int mode)
{
	const char *mode_str;

	if (!painter) {
		EVDI_WARN("Painter does not exist!\n");
		return;
	}

	if (!painter->is_connected)
		return;

	painter_lock(painter);
	/* A VT switch may have invalidated an outstanding lease without
	 * sleeping to cancel it. Retire that lease before enabling again.
	 */
	if (!xchg(&painter->shared_powered, mode == DRM_MODE_DPMS_ON) ||
	    mode != DRM_MODE_DPMS_ON)
		evdi_shared_capture_cancel(painter, -ESTALE);
	painter_unlock(painter);

	switch (mode) {
	case DRM_MODE_DPMS_ON:
		painter->fg_console = fg_console;
#ifdef EVDI_HAVE_FALLTHROUGH
		fallthrough;
#endif
	case DRM_MODE_DPMS_STANDBY:
	case DRM_MODE_DPMS_SUSPEND:
	case DRM_MODE_DPMS_OFF:
		mode_str = dpms_str[mode];
		break;
	default:
		mode_str = "unknown";
	};
	EVDI_INFO("(card%d) Notifying display power state: %s\n",
		   painter->drm_device->primary->index, mode_str);
	evdi_painter_send_dpms(painter, mode, GFP_KERNEL);
}

static void evdi_log_pixel_format(uint32_t pixel_format,
		char *buf, size_t size)
{
#ifdef EVDI_HAVE_DRM_FORMAT_NAME_BUF
	struct drm_format_name_buf format_name;

	drm_get_format_name(pixel_format, &format_name);
	snprintf(buf, size, "pixel format %s", format_name.str);
#else
	snprintf(buf, size, "pixel format %p4cc", &pixel_format);
#endif
}

void evdi_painter_mode_changed_notify(struct evdi_device *evdi,
				      struct drm_display_mode *new_mode)
{
	struct evdi_painter *painter = evdi->painter;
	struct drm_framebuffer *fb;
	int bits_per_pixel;
	uint32_t pixel_format;
	char buf[100];

	if (painter == NULL)
		return;

	painter_lock(painter);
	evdi_shared_capture_cancel(painter, -ESTALE);
	fb = painter->scanout_fb ? &painter->scanout_fb->base : NULL;
	if (fb == NULL) {
		painter_unlock(painter);
		return;
	}

	bits_per_pixel = fb->format->cpp[0] * 8;
	pixel_format = fb->format->format;
	painter_unlock(painter);

	evdi_log_pixel_format(pixel_format, buf, sizeof(buf));
	EVDI_INFO("(card%d) Notifying mode changed: %dx%d@%d; bpp %d; %s\n",
		   evdi->dev_index, new_mode->hdisplay, new_mode->vdisplay,
		   drm_mode_vrefresh(new_mode), bits_per_pixel, buf);

	evdi_painter_send_mode_changed(painter,
				       new_mode,
				       bits_per_pixel,
				       pixel_format);
	painter->needs_full_modeset = false;
}

static void evdi_painter_events_cleanup(struct evdi_painter *painter)
{
	struct drm_pending_event *event, *temp;
	unsigned long flags;

	spin_lock_irqsave(&painter->drm_device->event_lock, flags);
	list_for_each_entry_safe(event, temp, &painter->pending_events, link) {
		list_del(&event->link);
		kfree(event);
	}
	spin_unlock_irqrestore(&painter->drm_device->event_lock, flags);

	cancel_delayed_work_sync(&painter->send_events_work);
}

static void evdi_add_i2c_adapter(struct evdi_device *evdi)
{
	struct drm_device *ddev = evdi->ddev;
	struct platform_device *platdev = to_platform_device(ddev->dev);
	int result = 0;

	evdi->i2c_adapter = kzalloc_obj(*evdi->i2c_adapter, GFP_KERNEL);

	if (!evdi->i2c_adapter) {
		EVDI_ERROR("(card%d) Failed to allocate for i2c adapter\n",
			evdi->dev_index);
		return;
	}

	result = evdi_i2c_add(evdi->i2c_adapter, &platdev->dev, ddev->dev_private);

	if (result) {
		kfree(evdi->i2c_adapter);
		evdi->i2c_adapter = NULL;
		EVDI_ERROR("(card%d) Failed to add i2c adapter, error %d\n",
			evdi->dev_index, result);
		return;
	}

	EVDI_INFO("(card%d) Added i2c adapter bus number %d\n",
		evdi->dev_index, evdi->i2c_adapter->nr);

	result = sysfs_create_link(&evdi->conn->kdev->kobj,
			&evdi->i2c_adapter->dev.kobj, "ddc");

	if (result) {
		EVDI_ERROR("(card%d) Failed to create sysfs link, error %d\n",
			evdi->dev_index, result);
		return;
	}
}

static void evdi_remove_i2c_adapter(struct evdi_device *evdi)
{
	if (evdi->i2c_adapter) {
		EVDI_INFO("(card%d) Removing i2c adapter bus number %d\n",
			evdi->dev_index, evdi->i2c_adapter->nr);

		sysfs_remove_link(&evdi->conn->kdev->kobj, "ddc");

		evdi_i2c_remove(evdi->i2c_adapter);

		kfree(evdi->i2c_adapter);
		evdi->i2c_adapter = NULL;
	}
}

/*
 * A replug that completes within the compositor's hotplug hysteresis (3s in
 * mutter) is coalesced away, so no atomic commit follows the reconnect and the
 * painter - whose scanout buffer was dropped on disconnect - never starts
 * producing frames again. The KMS pipeline itself was never torn down, so
 * re-emit from the live crtc/plane state what a commit would have emitted.
 */
static void evdi_painter_replay_kms_state(struct evdi_device *evdi)
{
	struct evdi_painter *painter = evdi->painter;
	struct drm_crtc *crtc = evdi->crtc;
	struct drm_plane *primary = crtc ? crtc->primary : NULL;
	struct drm_modeset_acquire_ctx ctx;
	struct evdi_framebuffer *efb = NULL;
	struct drm_display_mode mode = { 0 };
	struct drm_clip_rect rect;
	int ret;

	if (!primary)
		return;

	drm_modeset_acquire_init(&ctx, 0);
retry:
	ret = drm_modeset_lock(&crtc->mutex, &ctx);
	if (!ret)
		ret = drm_modeset_lock(&primary->mutex, &ctx);

	if (ret == -EDEADLK) {
		ret = drm_modeset_backoff(&ctx);
		if (!ret)
			goto retry;
	}

	if (!ret &&
	    crtc->state && crtc->state->active &&
	    primary->state && primary->state->fb &&
	    primary->state->crtc == crtc) {
		efb = to_evdi_fb(primary->state->fb);
		drm_framebuffer_get(&efb->base);
		mode = crtc->state->adjusted_mode;
	}

	drm_modeset_drop_locks(&ctx);
	drm_modeset_acquire_fini(&ctx);

	if (!efb)
		return;

	EVDI_INFO("(card%d) Reconnected without modeset, replaying %dx%d@%d\n",
		  evdi->dev_index, mode.hdisplay, mode.vdisplay,
		  drm_mode_vrefresh(&mode));

	evdi_painter_set_scanout_buffer(painter, efb);
	evdi_painter_mode_changed_notify(evdi, &mode);
	/* Keep it armed so a commit still in flight notifies again. */
	evdi_painter_force_full_modeset(painter);
	evdi_painter_dpms_notify(painter, DRM_MODE_DPMS_ON);

	rect = evdi_painter_framebuffer_size(painter);
	evdi_painter_mark_dirty(evdi, &rect);
	evdi_painter_send_update_ready_if_needed(painter);

	drm_framebuffer_put(&efb->base);
}

static int
evdi_painter_connect(struct evdi_device *evdi,
		     void const __user *edid_data, unsigned int edid_length,
		     uint32_t pixel_area_limit,
		     uint32_t pixel_per_second_limit,
		     struct drm_file *file, __always_unused int dev_index)
{
	struct evdi_painter *painter = evdi->painter;
	struct edid *new_edid = NULL;
	bool was_connected;
	char buf[100];

	evdi_log_process(buf, sizeof(buf));

	if (edid_length < sizeof(struct edid)) {
		EVDI_ERROR("Edid length too small\n");
		return -EINVAL;
	}

	if (edid_length > MAX_EDID_SIZE) {
		EVDI_ERROR("Edid length too large\n");
		return -EINVAL;
	}

	new_edid = kzalloc(edid_length, GFP_KERNEL);
	if (!new_edid)
		return -ENOMEM;

	if (copy_from_user(new_edid, edid_data, edid_length)) {
		EVDI_ERROR("(card%d) Failed to read edid\n", evdi->dev_index);
		kfree(new_edid);
		return -EFAULT;
	}

	if (painter->drm_filp)
		EVDI_WARN("(card%d) Double connect - replacing %p with %p\n",
			  evdi->dev_index, painter->drm_filp, file);

	painter_lock(painter);

	/* Reconnecting may replace the owner without an intervening close. */
	evdi_shared_capture_cancel(painter, -ESTALE);
	was_connected = painter->is_connected;
	evdi->pixel_area_limit = pixel_area_limit;
	evdi->pixel_per_second_limit = pixel_per_second_limit;
	painter->drm_filp = file;
	kfree(painter->edid);
	painter->edid_length = edid_length;
	painter->edid = new_edid;
	painter->is_connected = true;
	painter->needs_full_modeset = true;

	if (!evdi->i2c_adapter)
		evdi_add_i2c_adapter(evdi);

	painter_unlock(painter);

	EVDI_INFO("(card%d) Connected with %s\n", evdi->dev_index, buf);

	/* A double connect keeps the painter armed, nothing to replay. */
	if (!was_connected)
		evdi_painter_replay_kms_state(evdi);

	drm_helper_hpd_irq_event(evdi->ddev);

	return 0;
}

static int evdi_painter_disconnect(struct evdi_device *evdi,
	struct drm_file *file)
{
	struct evdi_painter *painter = evdi->painter;
	char buf[100];

	EVDI_CHECKPT();

	painter_lock(painter);

	if (file != painter->drm_filp) {
		painter_unlock(painter);
		return -EFAULT;
	}

	evdi_shared_capture_cancel(painter, -ESTALE);

	if (painter->scanout_fb) {
		drm_framebuffer_put(&painter->scanout_fb->base);
		painter->scanout_fb = NULL;
	}

	painter->is_connected = false;
	WRITE_ONCE(painter->shared_powered, false);

	evdi_log_process(buf, sizeof(buf));
	EVDI_INFO("(card%d) Disconnected from %s\n", evdi->dev_index, buf);
	evdi_painter_events_cleanup(painter);

	evdi_painter_send_vblank(painter);

	evdi_cursor_enable(evdi->cursor, false);

	kfree(painter->ddcci_buffer);
	painter->ddcci_buffer = NULL;
	painter->ddcci_buffer_length = 0;

	evdi_remove_i2c_adapter(evdi);

	painter->drm_filp = NULL;

	painter->was_update_requested = false;
	evdi->cursor_events_enabled = false;

	painter_unlock(painter);

	// Signal anything waiting for ddc/ci response with NULL buffer
	complete(&painter->ddcci_response_received);

	drm_helper_hpd_irq_event(evdi->ddev);
	return 0;
}

void evdi_painter_close(struct evdi_device *evdi, struct drm_file *file)
{
	EVDI_CHECKPT();

	if (evdi->painter && file == evdi->painter->drm_filp)
		evdi_painter_disconnect(evdi, file);
}

int evdi_painter_connect_ioctl(struct drm_device *drm_dev, void *data,
			       struct drm_file *file)
{
	struct evdi_device *evdi = drm_dev->dev_private;
	struct evdi_painter *painter = evdi->painter;
	struct drm_evdi_connect *cmd = data;
	int ret;

	EVDI_CHECKPT();
	if (painter) {
		if (cmd->connected)
			ret = evdi_painter_connect(evdi,
					     cmd->edid,
					     cmd->edid_length,
					     cmd->pixel_area_limit,
					     cmd->pixel_per_second_limit,
					     file,
					     cmd->dev_index);
		else
			ret = evdi_painter_disconnect(evdi, file);

		if (ret) {
			EVDI_WARN("(card%d)(pid=%d) disconnect failed\n",
				  evdi->dev_index, (int)task_pid_nr(current));
		}
		return ret;
	}
	EVDI_WARN("(card%d) Painter does not exist!\n", evdi->dev_index);
	return -ENODEV;
}

int evdi_painter_grabpix_ioctl(struct drm_device *drm_dev, void *data,
			       __always_unused struct drm_file *file)
{
	struct evdi_device *evdi = drm_dev->dev_private;
	struct evdi_painter *painter = evdi->painter;
	struct drm_evdi_grabpix *cmd = data;
	struct evdi_framebuffer *efb = NULL;
	struct drm_clip_rect dirty_rects[MAX_DIRTS];
	struct drm_crtc *crtc = NULL;
	struct drm_pending_vblank_event *vblank = NULL;
	int err;
	int ret;
	struct dma_buf_attachment *import_attach;

	EVDI_CHECKPT();

	if (cmd->mode != EVDI_GRABPIX_MODE_DIRTY) {
		EVDI_ERROR("Unknown command mode\n");
		return -EINVAL;
	}

	if (cmd->num_rects < 1) {
		EVDI_ERROR("No space for clip rects\n");
		return -EINVAL;
	}

	if (!painter)
		return -ENODEV;

	painter_lock(painter);

	if (painter->shared_capture) {
		err = -EBUSY;
		goto err_painter;
	}

	if (painter->was_update_requested) {
		EVDI_WARN("(card%d) Update ready not sent,",
			  evdi->dev_index);
		EVDI_WARN(" but pixels are grabbed.\n");
	}

	if (painter->num_dirts < 0) {
		err = -EAGAIN;
		goto err_painter;
	}

	merge_dirty_rects(&painter->dirty_rects[0],
			  &painter->num_dirts);
	if (painter->num_dirts > cmd->num_rects)
		collapse_dirty_rects(&painter->dirty_rects[0],
				     &painter->num_dirts);

	cmd->num_rects = painter->num_dirts;
	memcpy(dirty_rects, painter->dirty_rects,
	       painter->num_dirts * sizeof(painter->dirty_rects[0]));

	efb = painter->scanout_fb;

	if (!efb) {
		EVDI_ERROR("Scanout buffer not set\n");
		err = -EAGAIN;
		goto err_painter;
	}

	painter->num_dirts = 0;

	drm_framebuffer_get(&efb->base);

	crtc = painter->crtc;
	painter->crtc = NULL;

	vblank = painter->vblank;
	painter->vblank = NULL;


	painter_unlock(painter);

	if (!efb->obj->vmapping) {
		if (evdi_gem_vmap(efb->obj) == -ENOMEM) {
			EVDI_ERROR("Failed to map scanout buffer\n");
			err = -EFAULT;
			goto err_fb;
		}
		if (!efb->obj->vmapping) {
			EVDI_ERROR("Inexistent vmapping\n");
			err = -EFAULT;
			goto err_fb;
		}
	}

	if ((unsigned int)cmd->buf_width != efb->base.width ||
		(unsigned int)cmd->buf_height != efb->base.height) {
		EVDI_DEBUG("Invalid buffer dimension\n");
		err = -EINVAL;
		goto err_fb;
	}

	if (copy_to_user(cmd->rects, dirty_rects,
		cmd->num_rects * sizeof(cmd->rects[0]))) {
		err = -EFAULT;
		goto err_fb;
	}

	import_attach = efb->obj->base.import_attach;
	if (import_attach) {
		ret = dma_buf_begin_cpu_access(import_attach->dmabuf,
					       DMA_FROM_DEVICE);
		if (ret) {
			err = -EFAULT;
			goto err_fb;
		}
	}

	err = copy_primary_pixels(efb,
				  cmd->buffer,
				  cmd->buf_byte_stride,
				  cmd->num_rects,
				  dirty_rects,
				  cmd->buf_width,
				  cmd->buf_height);
	if (err == 0 && !evdi->cursor_events_enabled)
		copy_cursor_pixels(efb,
				   cmd->buffer,
				   cmd->buf_byte_stride,
				   evdi->cursor);

	if (import_attach)
		dma_buf_end_cpu_access(import_attach->dmabuf,
				       DMA_FROM_DEVICE);

err_fb:
	evdi_send_vblank(crtc, vblank);

	drm_framebuffer_put(&efb->base);

	return err;

err_painter:
	painter_unlock(painter);
	return err;
}

int evdi_painter_request_update_ioctl(struct drm_device *drm_dev,
				      __always_unused void *data,
				      __always_unused struct drm_file *file)
{
	struct evdi_device *evdi = drm_dev->dev_private;
	struct evdi_painter *painter = evdi->painter;
	int result = 0;

	if (painter) {
		painter_lock(painter);

		if (painter->was_update_requested) {
			EVDI_WARN
			  ("(card%d) Update was already requested - ignoring\n",
			   evdi->dev_index);
		} else {
			if (painter->num_dirts > 0)
				result = 1;
			else
				painter->was_update_requested = true;
		}

		painter_unlock(painter);

		return result;
	} else {
		return -ENODEV;
	}
}

static void evdi_send_events_work(struct work_struct *work)
{
	struct evdi_painter *painter =
		container_of(work, struct evdi_painter,	send_events_work.work);

	if (evdi_painter_flush_pending_events(painter))
		return;

	schedule_delayed_work(&painter->send_events_work, msecs_to_jiffies(5));
}

#define vt_notifier_block_to_evdi_painter(x) container_of(x, struct evdi_painter, vt_notifier)
static int evdi_painter_vt_notifier_call(struct notifier_block *blk,
			    __always_unused unsigned long code, __always_unused void *_param)
{
	struct evdi_painter *painter = vt_notifier_block_to_evdi_painter(blk);

	if (painter->is_connected && fg_console != painter->fg_console && !painter->needs_full_modeset) {
		EVDI_INFO("(card%d) VT switch detected\n", painter->drm_device->primary->index);
		/* VT notifiers run in atomic context. Invalidate immediately.
		 * RELEASE, a modeset or the timer will acknowledge any flip.
		 * Never take the painter mutex or join the timer here.
		 */
		WRITE_ONCE(painter->shared_powered, false);
		evdi_painter_send_dpms(painter, DRM_MODE_DPMS_OFF, GFP_ATOMIC);
		evdi_painter_force_full_modeset(painter);
	}

	return NOTIFY_OK;
}


static void evdi_painter_register_to_vt(struct evdi_painter *painter)
{
	painter->vt_notifier.notifier_call = evdi_painter_vt_notifier_call;
	register_vt_notifier(&painter->vt_notifier);

	EVDI_TEST_HOOK(evdi_testhook_painter_vt_register(&painter->vt_notifier));
}

static void evdi_painter_unregister_from_vt(struct evdi_painter *painter)
{
	unregister_vt_notifier(&painter->vt_notifier);
	painter->vt_notifier.notifier_call = NULL;

	EVDI_TEST_HOOK(evdi_testhook_painter_vt_register(&painter->vt_notifier));
}

#ifdef EVDI_HAVE_DRM_DEBUGFS_ROOT
static int evdi_painter_debugfs_measure_copy_fb(void *data, u64 val)
{
	struct evdi_painter *painter = (struct evdi_painter *)data;
	struct drm_framebuffer *fb;
	struct evdi_framebuffer *efb;
	uint32_t dst_buf_size = 0;
	struct iosys_map dst_mapping = IOSYS_MAP_INIT_VADDR(NULL);
	ktime_t copy_start_time = 0;
	ktime_t copy_end_time = 0;
	uint32_t copy_time = 0;


	fb = drm_framebuffer_lookup(painter->drm_device, painter->drm_filp, val);

	if (!fb) {
		EVDI_ERROR("Failed to lookup fb %llu\n", val);
		return 0;
	}

	efb = to_evdi_fb(fb);
	dst_buf_size = fb->obj[0]->size;
	dst_mapping.vaddr = vmalloc(dst_buf_size);

	if (evdi_gem_vmap(efb->obj) == -ENOMEM || !efb->obj->vmapping) {
		EVDI_ERROR("Failed to map buffer\n");
		goto put_fb;
	}

	drm_gem_fb_begin_cpu_access(fb, DMA_FROM_DEVICE);
	copy_start_time = ktime_get();

	memcpy(dst_mapping.vaddr, efb->obj->vmapping, dst_buf_size);

	copy_end_time = ktime_get();
	drm_gem_fb_end_cpu_access(fb, DMA_FROM_DEVICE);

	evdi_gem_vunmap(efb->obj);
	vfree(dst_mapping.vaddr);
	copy_time = ktime_to_ms(copy_end_time - copy_start_time);

	EVDI_DEBUG("debugfs: measure_copy_fb %llu takes %u [ms]\n", val, copy_time);
put_fb:

	drm_framebuffer_put(fb);
	return copy_time;
}

DEFINE_DEBUGFS_ATTRIBUTE(evdi_painter_debug_test_ops, NULL, evdi_painter_debugfs_measure_copy_fb, "%llu\n");
#endif

int evdi_painter_init(struct evdi_device *dev)
{
	EVDI_CHECKPT();
	dev->painter = kzalloc_obj(*dev->painter, GFP_KERNEL);
	if (dev->painter) {
		mutex_init(&dev->painter->lock);
		dev->painter->edid = NULL;
		dev->painter->edid_length = 0;
		dev->painter->needs_full_modeset = true;
		dev->painter->crtc = NULL;
		dev->painter->vblank = NULL;
		dev->painter->drm_device = dev->ddev;
		evdi_painter_register_to_vt(dev->painter);
#ifdef EVDI_HAVE_DRM_DEBUGFS_ROOT
		dev->painter->debugfs_measure_copy = debugfs_create_file("measure_copy_fb", 0400, dev->ddev->debugfs_root, dev->painter, &evdi_painter_debug_test_ops);
#endif

		INIT_LIST_HEAD(&dev->painter->pending_events);
		INIT_DELAYED_WORK(&dev->painter->send_events_work,
			evdi_send_events_work);
		init_completion(&dev->painter->ddcci_response_received);
		return 0;
	}
	return -ENOMEM;
}

void evdi_painter_cleanup(struct evdi_painter *painter)
{
	EVDI_CHECKPT();
	if (!painter) {
		EVDI_WARN("Painter does not exist\n");
		return;
	}

	painter_lock(painter);
#ifdef EVDI_HAVE_DRM_DEBUGFS_ROOT
	debugfs_lookup_and_remove("measure_copy_fb", painter->drm_device->debugfs_root);
#endif
	evdi_shared_capture_cancel(painter, -ESTALE);
	evdi_painter_unregister_from_vt(painter);
	kfree(painter->edid);
	painter->edid_length = 0;
	painter->edid = NULL;
	if (painter->scanout_fb)
		drm_framebuffer_put(&painter->scanout_fb->base);
	painter->scanout_fb = NULL;

	evdi_painter_send_vblank(painter);

	evdi_painter_events_cleanup(painter);

	painter->drm_device = NULL;
	painter_unlock(painter);
	kfree(painter);
}

void evdi_painter_set_scanout_buffer(struct evdi_painter *painter,
				     struct evdi_framebuffer *newfb)
{
	struct evdi_framebuffer *oldfb = NULL;

	if (newfb)
		drm_framebuffer_get(&newfb->base);

	painter_lock(painter);

	if (!newfb)
		evdi_shared_capture_cancel(painter, -ESTALE);
	oldfb = painter->scanout_fb;
	painter->scanout_fb = newfb;

	painter_unlock(painter);

	if (oldfb)
		drm_framebuffer_put(&oldfb->base);
}

bool evdi_painter_needs_full_modeset(struct evdi_painter *painter)
{
	return painter ? painter->needs_full_modeset : false;
}


void evdi_painter_force_full_modeset(struct evdi_painter *painter)
{
	if (painter)
		painter->needs_full_modeset = true;
}

static struct drm_pending_event *create_ddcci_data_event(struct i2c_msg *msg)
{
	struct evdi_event_ddcci_data_pending *event;

	event = kzalloc_obj(*event, GFP_KERNEL);
	if (!event || !msg) {
		EVDI_ERROR("Failed to create ddcci data event\n");
		return NULL;
	}

	event->ddcci_data.base.type = DRM_EVDI_EVENT_DDCCI_DATA;
	event->ddcci_data.base.length = sizeof(event->ddcci_data);
	// Truncate buffers to a maximum of 64 bytes
	event->ddcci_data.buffer_length = min_t(__u16, msg->len,
		sizeof(event->ddcci_data.buffer));
	memcpy(event->ddcci_data.buffer, msg->buf,
		event->ddcci_data.buffer_length);
	event->ddcci_data.flags = msg->flags;
	event->ddcci_data.address = msg->addr;

	event->base.event = &event->ddcci_data.base;
	return &event->base;
}

static void evdi_painter_ddcci_data(struct evdi_painter *painter, struct i2c_msg *msg)
{
	struct drm_pending_event *event = create_ddcci_data_event(msg);

	reinit_completion(&painter->ddcci_response_received);
	evdi_painter_send_event(painter, event);

	if (wait_for_completion_interruptible_timeout(
		&painter->ddcci_response_received,
		msecs_to_jiffies(DDCCI_TIMEOUT_MS)) > 0) {

		// Match expected buffer length including any truncation
		const uint32_t expected_response_length = min_t(__u16, msg->len,
								DDCCI_BUFFER_SIZE);

		painter_lock(painter);

		if (expected_response_length != painter->ddcci_buffer_length)
			EVDI_WARN("DDCCI buffer length mismatch\n");
		else if (painter->ddcci_buffer)
			memcpy(msg->buf, painter->ddcci_buffer,
			       painter->ddcci_buffer_length);
		else
			EVDI_WARN("Ignoring NULL DDCCI buffer\n");

		painter_unlock(painter);
	} else {
		EVDI_WARN("DDCCI response timeout\n");
	}
}

bool evdi_painter_i2c_data_notify(struct evdi_painter *painter, struct i2c_msg *msg)
{
	if (!evdi_painter_is_connected(painter)) {
		EVDI_WARN("Painter not connected\n");
		return false;
	}

	if (!msg) {
		EVDI_WARN("Ignored NULL ddc/ci message\n");
		return false;
	}

	if (msg->addr != I2C_ADDRESS_DDCCI) {
		EVDI_WARN("Ignored ddc/ci data for address 0x%x\n", msg->addr);
		return false;
	}

	evdi_painter_ddcci_data(painter, msg);
	return true;
}

int evdi_painter_ddcci_response_ioctl(struct drm_device *drm_dev, void *data,
				__always_unused struct drm_file *file)
{
	struct evdi_device *evdi = drm_dev->dev_private;
	struct evdi_painter *painter = evdi->painter;
	struct drm_evdi_ddcci_response *cmd = data;
	int result = 0;

	painter_lock(painter);

	// Truncate any read to 64 bytes
	painter->ddcci_buffer_length = min_t(uint32_t, cmd->buffer_length,
					     DDCCI_BUFFER_SIZE);

	kfree(painter->ddcci_buffer);
	painter->ddcci_buffer = kzalloc(painter->ddcci_buffer_length, GFP_KERNEL);
	if (!painter->ddcci_buffer) {
		EVDI_ERROR("DDC buffer allocation failed\n");
		result = -ENOMEM;
		goto unlock;
	}

	if (copy_from_user(painter->ddcci_buffer, cmd->buffer,
		painter->ddcci_buffer_length)) {
		EVDI_ERROR("Failed to read ddcci_buffer\n");
		kfree(painter->ddcci_buffer);
		painter->ddcci_buffer = NULL;
		result = -EFAULT;
		goto unlock;
	}

	complete(&painter->ddcci_response_received);

unlock:
	painter_unlock(painter);
	return result;
}

int evdi_painter_enable_cursor_events_ioctl(struct drm_device *drm_dev, void *data,
					__always_unused struct drm_file *file)
{
	struct evdi_device *evdi = drm_dev->dev_private;
	struct drm_evdi_enable_cursor_events *cmd = data;

	painter_lock(evdi->painter);
	if (!cmd->enable)
		evdi_shared_capture_cancel(evdi->painter, -ESTALE);
	evdi->cursor_events_enabled = cmd->enable;
	painter_unlock(evdi->painter);

	return 0;
}
