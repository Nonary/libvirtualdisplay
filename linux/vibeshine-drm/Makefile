# SPDX-License-Identifier: GPL-2.0-only
vibeshine_drm-y := \
	vkms_drv.o \
	vibeshine_drm_dumb.o \
	vkms_plane.o \
	vkms_output.o \
	vkms_formats.o \
	vkms_crtc.o \
	vkms_composer.o \
	vkms_writeback.o \
	vkms_connector.o \
	vkms_config.o \
	vkms_configfs.o \
	vkms_colorop.o \
	vkms_luts.o

obj-m += vibeshine_drm.o

# Use the target Kbuild flags and headers, including vendor backports. Probe
# only during compilation, never in the clean pass or at package creation.
ifneq ($(filter %/Makefile.build Makefile.build,$(firstword $(MAKEFILE_LIST))),)
vibe-probe = $(call try-run,$(CC) $(KBUILD_CPPFLAGS) $(LINUXINCLUDE) $(KBUILD_CFLAGS) \
	-DMODULE -DKBUILD_MODNAME='"vibe_probe"' -DTEST_$(1) -Werror \
	-x c -c $(src)/vibeshine_drm_probe.h -o "$$TMP",1,0)
ifeq ($(call vibe-probe,BASE),0)
$(error Unable to compile the DRM probe. Check kernel headers and toolchain)
endif
vibe-features := PLANE_CREATE_STATE CRTC_CREATE_STATE CONNECTOR_CREATE_STATE \
	INITIAL_STATE CONNECTOR_WRITEBACK
vibe-flags := $(foreach feature,$(vibe-features),-DVIBESHINE_DRM_HAS_$(feature)=$(call vibe-probe,$(feature)))
ccflags-y += $(vibe-flags)
endif
