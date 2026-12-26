/* SPDX-License-Identifier: GPL-2.0+ */
/* Compiled by Kbuild as a stand-alone translation unit, never linked. */
#include <drm/drm_atomic_helper.h>
#include <drm/drm_gem_atomic_helper.h>
#include <drm/drm_writeback.h>

#if defined(TEST_PLANE_CREATE_STATE)
static_assert(sizeof_field(struct drm_plane_funcs, atomic_create_state));
static_assert(sizeof(&__drm_gem_shadow_plane_state_init));
#elif defined(TEST_CRTC_CREATE_STATE)
static_assert(sizeof_field(struct drm_crtc_funcs, atomic_create_state));
static_assert(sizeof(&__drm_atomic_helper_crtc_state_init));
#elif defined(TEST_CONNECTOR_CREATE_STATE)
static_assert(sizeof_field(struct drm_connector_funcs, atomic_create_state));
static_assert(sizeof(&drm_atomic_helper_connector_create_state));
#elif defined(TEST_INITIAL_STATE)
static_assert(sizeof(&drm_mode_config_create_initial_state));
#elif defined(TEST_CONNECTOR_WRITEBACK)
static_assert(sizeof_field(struct drm_connector, writeback));
#elif !defined(TEST_BASE)
#error Unknown DRM probe
#endif
