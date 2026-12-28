/* SPDX-License-Identifier: GPL-2.0+ */

#ifndef _VKMS_DRV_H_
#define _VKMS_DRV_H_

#include "vibeshine_drm_capture.h"
#include <linux/hrtimer.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/wait.h>

#include <drm/drm.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem.h>
#include <drm/drm_gem_atomic_helper.h>
#include <drm/drm_encoder.h>
#include <drm/drm_writeback.h>

#include "vibeshine_drm_compat.h"
#include "vibeshine_drm_present.h"
#include "vibeshine_drm_uapi.h"

#define DEFAULT_DEVICE_NAME "vkms"

#define XRES_MIN    10
#define YRES_MIN    10

#define XRES_DEF  1024
#define YRES_DEF   768

#define XRES_MAX  8192
#define YRES_MAX  8192

#define NUM_OVERLAY_PLANES 8

#define VKMS_LUT_SIZE 256
#define VIBESHINE_DRM_TRACE_HISTORY_SIZE 4096U

/**
 * struct vkms_frame_info - Structure to store the state of a frame
 *
 * @fb: backing drm framebuffer
 * @src: source rectangle of this frame in the source framebuffer, stored in 16.16 fixed-point form
 * @dst: destination rectangle in the crtc buffer, stored in whole pixel units
 * @map: see @drm_shadow_plane_state.data
 * @rotation: rotation applied to the source.
 *
 * @src and @dst should have the same size modulo the rotation.
 */
struct vkms_frame_info {
	struct drm_framebuffer *fb;
	struct drm_rect src, dst;
	struct iosys_map map[DRM_FORMAT_MAX_PLANES];
	unsigned int rotation;
};

struct pixel_argb_s32 {
	s32 a, r, g, b;
};

/**
 * struct pixel_argb_u16 - Internal representation of a pixel color.
 * @a: Alpha component value, stored in 16 bits, without padding, using
 *     machine endianness
 * @r: Red component value, stored in 16 bits, without padding, using
 *     machine endianness
 * @g: Green component value, stored in 16 bits, without padding, using
 *     machine endianness
 * @b: Blue component value, stored in 16 bits, without padding, using
 *     machine endianness
 *
 * The goal of this structure is to keep enough precision to ensure
 * correct composition results in VKMS and simplifying color
 * manipulation by splitting each component into its own field.
 * Caution: the byte ordering of this structure is machine-dependent,
 * you can't cast it directly to AR48 or xR48.
 */
struct pixel_argb_u16 {
	u16 a, r, g, b;
};

struct line_buffer {
	size_t n_pixels;
	struct pixel_argb_u16 *pixels;
};

/**
 * typedef pixel_write_t - These functions are used to read a pixel from a
 * &struct pixel_argb_u16, convert it in a specific format and write it in the @out_pixel
 * buffer.
 *
 * @out_pixel: destination address to write the pixel
 * @in_pixel: pixel to write
 */
typedef void (*pixel_write_t)(u8 *out_pixel, const struct pixel_argb_u16 *in_pixel);

struct vkms_writeback_job {
	struct iosys_map data[DRM_FORMAT_MAX_PLANES];
	struct vkms_frame_info wb_frame_info;
	pixel_write_t pixel_write;
};

/**
 * enum pixel_read_direction - Enum used internally by VKMS to represent a reading direction in a
 * plane.
 */
enum pixel_read_direction {
	READ_BOTTOM_TO_TOP,
	READ_TOP_TO_BOTTOM,
	READ_RIGHT_TO_LEFT,
	READ_LEFT_TO_RIGHT
};

struct vkms_plane_state;

/**
 * typedef pixel_read_line_t - These functions are used to read a pixel line in the source frame,
 * convert it to `struct pixel_argb_u16` and write it to @out_pixel.
 *
 * @plane: plane used as source for the pixel value
 * @x_start: X (width) coordinate of the first pixel to copy. The caller must ensure that x_start
 * is non-negative and smaller than @plane->frame_info->fb->width.
 * @y_start: Y (height) coordinate of the first pixel to copy. The caller must ensure that y_start
 * is non-negative and smaller than @plane->frame_info->fb->height.
 * @direction: direction to use for the copy, starting at @x_start/@y_start
 * @count: number of pixels to copy
 * @out_pixel: pointer where to write the pixel values. They will be written from @out_pixel[0]
 * (included) to @out_pixel[@count] (excluded). The caller must ensure that out_pixel have a
 * length of at least @count.
 */
typedef void (*pixel_read_line_t)(const struct vkms_plane_state *plane, int x_start,
				  int y_start, enum pixel_read_direction direction, int count,
				  struct pixel_argb_u16 out_pixel[]);

/**
 * struct conversion_matrix - Matrix to use for a specific encoding and range
 *
 * @matrix: Conversion matrix from yuv to rgb. The matrix is stored in a row-major manner and is
 * used to compute rgb values from yuv values:
 *     [[r],[g],[b]] = @matrix * [[y],[u],[v]]
 *   OR for yvu formats:
 *     [[r],[g],[b]] = @matrix * [[y],[v],[u]]
 *  The values of the matrix are signed fixed-point values with 32 bits fractional part.
 * @y_offset: Offset to apply on the y value.
 */
struct conversion_matrix {
	s64 matrix[3][3];
	int y_offset;
};

/**
 * struct vkms_plane_state - Driver specific plane state
 * @base: base plane state
 * @frame_info: data required for composing computation
 * @pixel_read_line: function to read a pixel line in this plane. The creator of a
 *		     struct vkms_plane_state must ensure that this pointer is valid
 * @conversion_matrix: matrix used for yuv formats to convert to rgb
 * @presentation_content_update: true when this commit supplied an explicit or
 *				 implicit content fence that the atomic helper consumes
 *				 before commit_tail
 */
struct vkms_plane_state {
	struct drm_shadow_plane_state base;
	struct vkms_frame_info *frame_info;
	pixel_read_line_t pixel_read_line;
	struct conversion_matrix conversion_matrix;
	bool frame_mapped;
	bool presentation_content_update;
};

struct vkms_plane {
	struct drm_plane base;
};

struct vkms_color_lut {
	struct drm_color_lut *base;
	size_t lut_length;
	s64 channel_value2index_ratio;
};

/**
 * struct vkms_crtc_state - Driver specific CRTC state
 *
 * @base: base CRTC state
 * @composer_work: work struct to compose and add CRC entries
 *
 * @num_active_planes: Number of active planes
 * @active_planes: List containing all the active planes (counted by
 *		   @num_active_planes). They should be stored in z-order.
 * @active_writeback: Current active writeback job
 * @gamma_lut: Look up table for gamma used in this CRTC
 * @crc_pending: Protected by @vkms_output.composer_lock, true when the frame CRC is not computed
 *		 yet. Used by vblank to detect if the composer is too slow.
 * @wb_pending: Protected by @vkms_output.composer_lock, true when a writeback frame is requested.
 * @frame_start: Protected by @vkms_output.composer_lock, saves the frame number before the start
 *		 of the composition process.
 * @frame_end: Protected by @vkms_output.composer_lock, saves the last requested frame number.
 *	       This is used to generate enough CRC entries when the composition worker is too slow.
 * @present_timing: Protected by @vkms_output.lock, latches this commit's flip
 *                  timestamp before the worker can publish the frame.
 */
struct vkms_crtc_state {
	struct drm_crtc_state base;
	struct work_struct composer_work;

	int num_active_planes;
	struct vkms_plane_state **active_planes;
	struct vkms_writeback_job *active_writeback;
	struct vkms_color_lut gamma_lut;

	bool crc_pending;
	bool wb_pending;
	u64 frame_start;
	u64 frame_end;
	struct vibeshine_drm_present_timing present_timing;
};

struct vkms_frame_waiter;

/**
 * struct vkms_output - Internal representation of all output components in VKMS
 *
 * @crtc: Base CRTC in DRM
 * @encoder: DRM encoder used for this output
 * @connector: DRM connector used for this output
 * @wb_connecter: DRM writeback connector used for this output
 * @vblank_hrtimer: Driver-owned periodic vblank timer
 * @vblank_timer_lock: Serializes timer start, stop and expiry forwarding;
 *                     never held while acquiring DRM or composer locks
 * @period_ns: Vblank period protected by @vblank_timer_lock
 * @vblank_timer_enabled: Periodic timer armed, protected by @vblank_timer_lock
 * @vrr_hrtimer: One-shot timer enforcing the mode's maximum VRR refresh rate
 * @composer_workq: Ordered workqueue for @composer_state.composer_work.
 * @lock: Lock used to protect concurrent access to the composer
 * @composer_enabled: Protected by @lock, true when the VKMS composer is active (crc needed or
 *		      writeback)
 * @composer_state: Protected by @lock, current state of this VKMS output
 * @pending_present_state: Protected by @lock, exact commit awaiting its flip
 *                         timestamp; cleared at completion or publication.
 * @composer_lock: Lock used internally to protect @composer_state members
 * @synthetic_vblank_counter: Raw 32-bit counter exposed to DRM so generated
 *                            VRR events never rely on nominal-period inference,
 *                            including cancellation races core declines to deliver
 */
struct vkms_output {
	struct drm_crtc crtc;
	struct drm_writeback_connector wb_connector;
	struct drm_encoder wb_encoder;
	struct hrtimer vblank_hrtimer;
	spinlock_t vblank_timer_lock;
	ktime_t period_ns;
	bool vblank_timer_enabled;
#if VIBESHINE_DRM_HAS_VBLANK_HELPER
	struct hrtimer vrr_hrtimer;
#endif
	struct workqueue_struct *composer_workq;
	spinlock_t lock;

	bool composer_enabled;
	struct vkms_crtc_state *composer_state;
	struct vkms_crtc_state *pending_present_state;

	spinlock_t composer_lock;

	atomic64_t synthetic_vblank_counter;

	/* Last synthetic VRR vblank, used after the fixed timer is cancelled. */
	atomic64_t vrr_vblank_timestamp_ns;

	/* Read-only presentation notification consumed by direct KMS capture. */
	atomic64_t present_sequence;
	atomic_t pending_commits;
	u64 present_timestamp_ns;
	struct drm_framebuffer *present_fb;
	bool present_active;
	bool present_flip_done;
	bool present_full_viewport;
	bool present_primary_only;
	u32 present_connector_mask;
	struct vkms_frame_waiter *frame_waiter;
	u32 present_color;
	u64 present_hdr_metadata[4];
	unsigned int present_waiters;
	struct vibeshine_capture_state capture;
	wait_queue_head_t capture_waitq;
	spinlock_t present_lock;
	wait_queue_head_t present_waitq;

	struct vibeshine_drm_trace_event *present_trace;
};

struct vkms_config;
struct vkms_config_plane;

/**
 * struct vkms_device - Description of a VKMS device
 *
 * @drm - Base device in DRM
 * @faux_dev - Associated faux device
 * @output - Configuration and sub-components of the VKMS device
 * @config: Configuration used in this VKMS device
 * @shutdown_lock: Serializes explicit destruction with late reboot quiescing
 * @unplugged: Set once the DRM device has been unplugged, so that the reboot
 *             notifier and an explicit destroy cannot unplug it twice
 * @reboot_notifier: Releases the device before physical GPU device shutdown
 */
struct vkms_device {
	struct drm_device drm;
	struct faux_device *faux_dev;
	const struct vkms_config *config;
	struct mutex commit_lock;
	struct mutex shutdown_lock;
	bool accepting_commits;
	/* Blocks capture grants while a synchronous commit may wait for its predecessors. */
	bool capture_sync_commit;
	/* Sealed before draining existing capture guards during teardown. */
	bool capture_stopping;
	bool unplugged;
	struct task_struct *shutdown_owner;
	struct notifier_block reboot_notifier;
};

/*
 * The following helpers are used to convert a member of a struct into its parent.
 */

#define drm_crtc_to_vkms_output(target) \
	container_of(target, struct vkms_output, crtc)

#define drm_device_to_vkms_device(target) \
	container_of(target, struct vkms_device, drm)

#define to_vkms_crtc_state(target)\
	container_of(target, struct vkms_crtc_state, base)

#define to_vkms_plane_state(target)\
	container_of(target, struct vkms_plane_state, base.base)

/**
 * vkms_create() - Create a device from a configuration
 * @config: Config used to configure the new device
 *
 * A pointer to the created vkms_device is stored in @config
 *
 * Returns:
 * 0 on success or an error.
 */
int vkms_create(struct vkms_config *config);

/**
 * vkms_destroy() - Destroy a device
 * @config: Config from which the device was created
 *
 * The device is completely removed, but the @config is not freed. It can be
 * reused or destroyed with vkms_config_destroy().
 */
int vkms_destroy(struct vkms_config *config);

/**
 * vkms_crtc_init() - Initialize a CRTC for VKMS
 * @dev: DRM device associated with the VKMS buffer
 * @crtc: uninitialized CRTC device
 * @primary: primary plane to attach to the CRTC
 * @cursor: plane to attach to the CRTC
 */
struct vkms_output *vkms_crtc_init(struct drm_device *dev,
				   struct drm_plane *primary,
				   struct drm_plane *cursor);
void vkms_offer_next_frame(struct vkms_output *output, bool publishing);
void vkms_crtc_release_presented_frame(struct vkms_output *output);
u64 vkms_crtc_take_present_timestamp(struct vkms_output *output,
				   struct drm_crtc_state *crtc_state);

bool vkms_framebuffer_has_implicit_import(struct drm_framebuffer *fb);
u64 vkms_framebuffer_modifier(struct drm_framebuffer *fb);

/**
 * vkms_output_init() - Initialize all sub-components needed for a VKMS device.
 *
 * @vkmsdev: VKMS device to initialize
 */
int vkms_output_init(struct vkms_device *vkmsdev);

/**
 * vkms_plane_init() - Initialize a plane
 *
 * @vkmsdev: VKMS device containing the plane
 * @plane_cfg: plane configuration
 */
struct vkms_plane *vkms_plane_init(struct vkms_device *vkmsdev,
				   struct vkms_config_plane *plane_cfg);

/* CRC Support */
const char *const *vkms_get_crc_sources(struct drm_crtc *crtc,
					size_t *count);
int vkms_set_crc_source(struct drm_crtc *crtc, const char *src_name);
int vkms_verify_crc_source(struct drm_crtc *crtc, const char *source_name,
			   size_t *values_cnt);

/* Composer Support */
void vkms_composer_worker(struct work_struct *work);
void vkms_set_composer(struct vkms_output *out, bool enabled);
void vkms_writeback_row(struct vkms_writeback_job *wb, const struct line_buffer *src_buffer, int y);

/* Writeback */
int vkms_enable_writeback_connector(struct vkms_device *vkmsdev, struct vkms_output *vkms_out);

/* Colorops */
int vkms_initialize_colorops(struct drm_plane *plane);

#endif /* _VKMS_DRV_H_ */
