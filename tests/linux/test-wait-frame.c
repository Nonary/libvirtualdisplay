// SPDX-License-Identifier: GPL-2.0+
/* Destructive modeset test for an idle, disposable default vibeshine_drm device. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include "vibeshine_drm_capture.h"
#include "vibeshine_drm_uapi.h"

#define WAIT_FRAME DRM_IOWR(DRM_COMMAND_BASE + DRM_VIBESHINE_WAIT_FRAME, struct vibeshine_drm_wait_frame)
#define GET_COLOR DRM_IOWR(DRM_COMMAND_BASE + DRM_VIBESHINE_GET_FRAME_COLOR, struct vibeshine_drm_frame)
#define CHECK(test) do { if (!(test)) { \
	fprintf(stderr, "line %d: %s failed (errno %d)\n", __LINE__, #test, errno); exit(1); \
} } while (0)

static int fd;
static uint32_t crtc, connector;
static drmModeModeInfo mode;

static struct vibeshine_drm_wait_frame request(uint64_t after, unsigned int ms)
{
	return (struct vibeshine_drm_wait_frame) {
		.frame = { .abi_version = VIBESHINE_DRM_WAIT_FRAME_ABI_VERSION, .crtc_id = crtc },
		.after_sequence = after, .timeout_ms = ms, .connector_id = connector,
	};
}

static void no_frame(struct vibeshine_drm_wait_frame *r, unsigned int flags)
{
	CHECK(ioctl(fd, WAIT_FRAME, r) == 0);
	CHECK(r->frame.flags == flags);
	CHECK(!r->frame.plane_count && !r->frame.width && !r->frame.reserved_u32);
	for (unsigned int i = 0; i < VIBESHINE_DRM_FRAME_MAX_PLANES; i++)
		CHECK(r->frame.dma_buf_fds[i] == -1 && r->frame.sync_file_fds[i] == -1);
}

static void *acquire(void *arg)
{
	struct vibeshine_drm_wait_frame *r = arg;
	uint64_t after = r->after_sequence;

	CHECK(ioctl(fd, WAIT_FRAME, r) == 0);
	CHECK(r->frame.flags == (VIBESHINE_DRM_FRAME_READY | VIBESHINE_DRM_FRAME_LEASED |
				 VIBESHINE_DRM_FRAME_FULL_VIEWPORT));
	CHECK(r->after_sequence == after && r->frame.sequence > after && r->frame.timestamp_ns);
	CHECK(r->frame.width == mode.hdisplay && r->frame.height == mode.vdisplay);
	CHECK(r->frame.plane_count == 1 && r->frame.sync_file_fds[0] == -1);
	CHECK(fcntl(r->frame.dma_buf_fds[0], F_GETFD) == FD_CLOEXEC);
	return NULL;
}

static uint32_t buffer(unsigned int extra_width)
{
	struct drm_mode_create_dumb dumb = {
		.width = mode.hdisplay + extra_width, .height = mode.vdisplay, .bpp = 32,
	};
	uint32_t fb;

	CHECK(ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &dumb) == 0);
	CHECK(!drmModeAddFB(fd, dumb.width, dumb.height, 24, 32, dumb.pitch, dumb.handle, &fb));
	return fb;
}

int main(int argc, char **argv)
{
	CHECK(argc == 3 && !strcmp(argv[1], "--disposable-card"));
	fd = open(argv[2], O_RDWR | O_CLOEXEC);
	CHECK(fd >= 0);
	drmVersionPtr version = drmGetVersion(fd);
	CHECK(version && !strcmp(version->name, "vibeshine_drm") && drmIsMaster(fd));
	drmFreeVersion(version);
	drmModeRes *res = drmModeGetResources(fd);
	CHECK(res && res->count_crtcs == 1 && res->count_connectors >= 1);
	crtc = res->crtcs[0];
	drmModeCrtc *current = drmModeGetCrtc(fd, crtc);
	CHECK(current && !current->mode_valid);
	drmModeFreeCrtc(current);
	drmModeConnector *conn = drmModeGetConnector(fd, res->connectors[0]);
	CHECK(conn && conn->connection == DRM_MODE_CONNECTED && conn->count_modes);
	connector = conn->connector_id;
	mode = conn->modes[0];
	drmModeFreeConnector(conn);
	drmModeFreeResources(res);

	uint32_t first = buffer(0), second = buffer(0), wide = buffer(16);
	struct vibeshine_drm_wait_frame r = request(UINT64_MAX, 0);
	no_frame(&r, VIBESHINE_DRM_FRAME_TIMEOUT);
	r = request(0, 1001);
	CHECK(ioctl(fd, WAIT_FRAME, &r) == -1 && errno == EINVAL);
	r = request(0, 0);
	r.frame.reserved[0] = 1;
	CHECK(ioctl(fd, WAIT_FRAME, &r) == -1 && errno == EINVAL);

	CHECK(!drmModeSetCrtc(fd, crtc, wide, 0, 0, &connector, 1, &mode));
	r = request(0, 0);
	no_frame(&r, VIBESHINE_DRM_FRAME_UNSUPPORTED_VIEWPORT);
	CHECK(!drmModeSetCrtc(fd, crtc, first, 0, 0, &connector, 1, &mode));

	/* A failed copyout must free its reader slot and staged descriptors. */
	size_t page = sysconf(_SC_PAGESIZE);
	struct vibeshine_drm_wait_frame *ro = mmap(NULL, page, PROT_READ | PROT_WRITE,
						  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(ro != MAP_FAILED);
	*ro = request(0, 0);
	CHECK(!mprotect(ro, page, PROT_READ));
	CHECK(ioctl(fd, WAIT_FRAME, ro) == -1 && errno == EFAULT);
	CHECK(!munmap(ro, page));

	struct vibeshine_drm_wait_frame held[VIBESHINE_CAPTURE_MAX_READERS];
	for (unsigned int i = 0; i < VIBESHINE_CAPTURE_MAX_READERS; i++) {
		held[i] = request(0, 0);
		acquire(&held[i]);
	}
	uint64_t seq = held[0].frame.sequence;
	r = request(0, 0);
	no_frame(&r, VIBESHINE_DRM_FRAME_TIMEOUT);
	pthread_t thread;
	r = request(0, 1000);
	CHECK(!pthread_create(&thread, NULL, acquire, &r));
	usleep(30000);
	struct vibeshine_drm_wait_frame busy = request(seq, 10);
	CHECK(ioctl(fd, WAIT_FRAME, &busy) == -1 && errno == EBUSY);
	close(held[0].frame.dma_buf_fds[0]);
	CHECK(!pthread_join(thread, NULL));
	CHECK(r.frame.sequence == seq);
	for (unsigned int i = 1; i < VIBESHINE_CAPTURE_MAX_READERS; i++)
		close(held[i].frame.dma_buf_fds[0]);

	/* Hold the current frame while a replacement queues, then wait for it. */
	CHECK(drmModeSetCrtc(fd, crtc, second, 0, 0, &connector, 1, &mode) < 0 && errno == EBUSY);
	CHECK(!drmModePageFlip(fd, crtc, second, 0, NULL));
	struct vibeshine_drm_wait_frame next = request(seq, 40);
	no_frame(&next, VIBESHINE_DRM_FRAME_TIMEOUT);
	CHECK(next.frame.sequence == seq);
	next = request(seq, 1000);
	CHECK(!pthread_create(&thread, NULL, acquire, &next));
	usleep(30000);
	close(r.frame.dma_buf_fds[0]);
	CHECK(!pthread_join(thread, NULL));

	struct vibeshine_drm_frame color = {
		.abi_version = VIBESHINE_DRM_FRAME_COLOR_ABI_VERSION, .crtc_id = crtc,
	};
	CHECK(!ioctl(fd, GET_COLOR, &color));
	CHECK(color.sequence == next.frame.sequence && color.timestamp_ns == next.frame.timestamp_ns);
	CHECK(color.reserved_u32 == next.frame.reserved_u32 && color.plane_count == 1);
	CHECK(color.reserved_u32 == VIBESHINE_DRM_COLOR_SRGB);
	close(color.dma_buf_fds[0]);
	close(next.frame.dma_buf_fds[0]);
	CHECK(!drmModeSetCrtc(fd, crtc, 0, 0, 0, NULL, 0, NULL));
	r = request(next.frame.sequence, 0);
	no_frame(&r, VIBESHINE_DRM_FRAME_EMPTY);
	close(fd);
	puts("WAIT_FRAME passed");
	return 0;
}
