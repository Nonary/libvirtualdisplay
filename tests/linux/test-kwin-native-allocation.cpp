// Real allocator/GL interoperability. Allocates private buffers without
// modesetting.
#include "../../linux/kwin_gpu_interposer.cpp"
#include <epoxy/egl.h>
#include <QCoreApplication>
#include <cmath>
#include <core/drmdevice.h>
#include <core/gbmgraphicsbufferallocator.h>
#include <core/graphicsbuffer.h>
#include <core/gpumanager.h>
#include <drm_fourcc.h>
#include <xf86drmMode.h>
#include <sys/stat.h>
#include <opengl/egldisplay.h>
#include <opengl/eglswapchain.h>
#include <set>
#include <iostream>
#include <stdexcept>

static void require(bool ok, const char *message) {
  if (!ok)
    throw std::runtime_error(message);
}

static KWin::FormatModifierMap primary_plane_formats(int fd) {
  require(drmSetClientCap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1) == 0, "enumerating primary planes failed");
  auto *planes = drmModeGetPlaneResources(fd);
  require(planes, "reading planes failed");
  KWin::FormatModifierMap formats;
  for (uint32_t i = 0; i < planes->count_planes; ++i) {
    auto *properties = drmModeObjectGetProperties(fd, planes->planes[i], DRM_MODE_OBJECT_PLANE);
    if (!properties)
      continue;
    bool primary = false;
    uint32_t blob_id = 0;
    for (uint32_t j = 0; j < properties->count_props; ++j) {
      auto *property = drmModeGetProperty(fd, properties->props[j]);
      if (!property)
        continue;
      if (std::string_view(property->name) == "type")
        primary = properties->prop_values[j] == DRM_PLANE_TYPE_PRIMARY;
      else if (std::string_view(property->name) == "IN_FORMATS")
        blob_id = properties->prop_values[j];
      drmModeFreeProperty(property);
    }
    drmModeFreeObjectProperties(properties);
    if (!primary || !blob_id)
      continue;
    auto *blob = drmModeGetPropertyBlob(fd, blob_id);
    if (!blob)
      continue;
    drmModeFormatModifierIterator iter{};
    while (drmModeFormatModifierBlobIterNext(blob, &iter))
      formats[iter.fmt].insert(iter.mod);
    drmModeFreePropertyBlob(blob);
    break;
  }
  drmModeFreePlaneResources(planes);
  require(!formats.isEmpty(), "managed primary plane advertised no explicit modifiers");
  return formats;
}

int main(int argc, char **argv) {
  QCoreApplication app(argc, argv);
  try {
    if (!native_allocator_runtime_compatible()) {
      std::cout << "SKIP: KWin renderer interface unavailable\n";
      return 77;
    }
    configure_allocator_routing(dlsym);
    require(hooks_enabled && native_hooks_enabled,
            "native allocator routing did not enable");
    const int count = drmGetDevices2(0, nullptr, 0);
    if (count <= 0)
      return 77;
    std::vector<drmDevicePtr> devices(count, nullptr);
    const int actual = drmGetDevices2(0, devices.data(), count);
    QString path;
    for (int i = 0; i < actual; ++i)
      if (is_vibeshine_display(devices[i]) &&
          (devices[i]->available_nodes & (1 << DRM_NODE_PRIMARY)))
        path = QString::fromLocal8Bit(devices[i]->nodes[DRM_NODE_PRIMARY]);
    if (actual > 0)
      drmFreeDevices(devices.data(), actual);
    if (path.isEmpty()) {
      std::cout << "SKIP: managed virtual DRM device unavailable\n";
      return 77;
    }
    auto device = KWin::DrmDevice::open(path);
    require(bool(device), "opening virtual KMS device failed");
    if (!owned_render_fds.contains(device->gbmDevice())) {
      std::cout << "SKIP: eligible PCI render GPU unavailable\n";
      return 77;
    }
    // This is the boundary that a direct allocator-only probe misses: KWin
    // must associate the virtual output with its existing hardware renderer.
    // The optional switch reproduces the old bridge's software association.
    if (app.arguments().contains(QStringLiteral("--without-render-selection")))
      native_hooks_enabled = false;
    auto manager = std::make_unique<KWin::GpuManager>();
    auto *renderer = manager->compatibleRenderDevice(device.get());
    const auto &fds = owned_render_fds.at(device->gbmDevice());
    struct stat render_node {};
    require(fstat(fds.render, &render_node) == 0 &&
                renderer && !renderer->eglDisplay()->isSoftwareRenderer() &&
                renderer->deviceId() == render_node.st_rdev &&
                renderer->drmDevice() && is_pci_render_device(renderer->drmDevice()->libdrmDevice()),
            "virtual KMS and KWin selected different hardware render devices");
    require(device->busType() == DRM_BUS_FAUX && device->deviceId() != render_node.st_rdev,
            "render association changed virtual KMS identity");
    if (drmIsMaster(fds.kms)) {
      std::cout << "SKIP: managed KMS card has no active DRM master\n";
      return 77;
    }
    std::cout << "KWin virtual-output hardware render selection " << renderer->path().toStdString() << ": PASS\n";
    drmVersionPtr version = drmGetVersion(fds.kms);
    require(version && std::string_view(version->name, version->name_len) ==
                           "vibeshine_drm",
            "software fd does not refer to virtual KMS");
    drmFreeVersion(version);
    KWin::GraphicsBufferOptions opts;
    opts.size = QSize(64, 64);
    opts.format = DRM_FORMAT_XRGB8888;
    opts.software = true;
    opts.scanout = true;
    opts.render = false;
    auto software = device->allocator()->allocate(opts);
    require(software, "real KWin software scanout allocation failed");
    require(software->dmabufAttributes() &&
                software->dmabufAttributes()->modifier == DRM_FORMAT_MOD_LINEAR,
            "software allocation lost linear scanout");
    software->drop();
    require(gbm_device_get_fd(device->gbmDevice()) == fds.kms,
            "virtual device no longer provides its KMS descriptor");
    opts.software = false;
    opts.render = true;
    opts.size = QSize(3840, 2160);
    auto layouts = renderer->eglDisplay()->nonExternalOnlySupportedDrmFormats().intersected(primary_plane_formats(fds.kms));
    for (auto &modifiers : layouts)
      modifiers.erase(DRM_FORMAT_MOD_INVALID);
    opts.modifiers = layouts.value(opts.format);
    require(!opts.modifiers.isEmpty(), "no shared explicit scanout modifier for XRGB8888");
    auto swapchain = KWin::EglSwapchain::create(
        device->allocator(), renderer->eglContext(), opts);
    require(bool(swapchain) && bool(swapchain->acquire()),
            "KWin failed to create a GPU scanout swapchain");
    std::cout << "KWin GPU scanout swapchain: PASS\n";
    EGLDisplay egl = eglGetCurrentDisplay();
    require(egl != EGL_NO_DISPLAY, "KWin render EGL display unavailable");
    const EGLContext kwin_context = eglGetCurrentContext();
    const EGLenum kwin_api = eglQueryAPI();
    require(eglBindAPI(EGL_OPENGL_API), "OpenGL API unavailable");
    EGLint config_attrs[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
                             EGL_SURFACE_TYPE, 0, EGL_NONE};
    EGLConfig config;
    EGLint config_count;
    require(eglChooseConfig(egl, config_attrs, &config, 1, &config_count) && config_count,
            "GL config unavailable");
    EGLint context_attrs[] = {EGL_CONTEXT_MAJOR_VERSION, 3,
                              EGL_CONTEXT_MINOR_VERSION, 3, EGL_NONE};
    EGLContext context =
        eglCreateContext(egl, config, EGL_NO_CONTEXT, context_attrs);
    require(context != EGL_NO_CONTEXT &&
                eglMakeCurrent(egl, EGL_NO_SURFACE, EGL_NO_SURFACE, context),
            "GL context unavailable");
    auto target = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress(
        "glEGLImageTargetTexture2DOES");
    require(target, "legacy capture import entry point unavailable");
    bool tested_ten_bit = false;
    for (const auto format : {DRM_FORMAT_XRGB8888, DRM_FORMAT_ARGB8888,
                              DRM_FORMAT_XBGR2101010, DRM_FORMAT_ABGR2101010,
                              DRM_FORMAT_XRGB2101010, DRM_FORMAT_ARGB2101010}) {
      const bool ten_bit = format != DRM_FORMAT_XRGB8888 && format != DRM_FORMAT_ARGB8888;
      opts.format = format;
      opts.modifiers = layouts.value(format);
      auto *hardware = opts.modifiers.isEmpty() ? nullptr : device->allocator()->allocate(opts);
      if (ten_bit && !hardware)
        continue;
      require(hardware, "real KWin GPU scanout allocation failed");
      const auto attrs = hardware->dmabufAttributes();
      require(attrs && opts.modifiers.contains(attrs->modifier) &&
                  attrs->planeCount >= 1 && attrs->planeCount <= 4,
              "hardware allocation did not produce a negotiated GPU layout");
      // Register and re-export a private frame via the virtual card, preserving
      // the producer's storage on each plane. Never attach it to a CRTC.
      std::array<uint32_t, 4> handles{};
      std::array<uint64_t, 4> modifiers{};
      KWin::DmaBufAttributes captured {
          .planeCount = attrs->planeCount, .width = attrs->width, .height = attrs->height,
          .format = attrs->format, .modifier = attrs->modifier, .device = device->deviceId(),
          .offset = attrs->offset, .pitch = attrs->pitch,
      };
      for (int i = 0; i < attrs->planeCount; ++i) {
        modifiers[i] = attrs->modifier;
        require(drmPrimeFDToHandle(fds.kms, attrs->fd[i].get(), &handles[i]) == 0,
                "virtual KMS PRIME import failed");
      }
      uint32_t framebuffer = 0;
      require(drmModeAddFB2WithModifiers(fds.kms, attrs->width, attrs->height, attrs->format,
                                         handles.data(), attrs->pitch.data(), attrs->offset.data(),
                                         modifiers.data(), &framebuffer, DRM_MODE_FB_MODIFIERS) == 0,
              "virtual KMS rejected the negotiated framebuffer");
      for (int i = 0; i < attrs->planeCount; ++i) {
        int exported = -1;
        require(drmPrimeHandleToFD(fds.kms, handles[i], DRM_CLOEXEC | DRM_RDWR, &exported) == 0,
                "virtual KMS framebuffer DMA-BUF export failed");
        captured.fd[i] = KWin::FileDescriptor(exported);
        struct stat producer {}, capture {};
        require(fstat(attrs->fd[i].get(), &producer) == 0 && fstat(exported, &capture) == 0 &&
                    producer.st_dev == capture.st_dev && producer.st_ino == capture.st_ino,
                "virtual KMS export did not preserve the producer DMA-BUF");
      }
      require(drmModeCloseFB(fds.kms, framebuffer) == 0, "releasing private framebuffer failed");
      for (auto handle : std::set<uint32_t>(handles.begin(), handles.end()))
        if (handle)
          require(drmCloseBufferHandle(fds.kms, handle) == 0, "releasing imported handle failed");
      EGLImage image = renderer->eglDisplay()->importDmaBufAsImage(captured);
      require(image != EGL_NO_IMAGE, "EGL import of re-exported scanout failed");
      GLuint texture, fbo;
      glGenTextures(1, &texture);
      glBindTexture(GL_TEXTURE_2D, texture);
      while (glGetError()) {
      }
      target(GL_TEXTURE_2D, image);
      require(glGetError() == GL_NO_ERROR,
              "HEVC-compatible direct GL import failed");
      glGenFramebuffers(1, &fbo);
      glBindFramebuffer(GL_FRAMEBUFFER, fbo);
      glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                             GL_TEXTURE_2D, texture, 0);
      require(glCheckFramebufferStatus(GL_FRAMEBUFFER) ==
                  GL_FRAMEBUFFER_COMPLETE,
              "GPU scanout framebuffer incomplete");
      // For 10-bit RGB, choose low bits that disappear in an 8-bit round trip.
      glDisable(GL_DITHER);
      const float reference[] = {ten_bit ? 2.0f / 1023.0f : 0.25f, 0.5f,
                                 ten_bit ? 1021.0f / 1023.0f : 0.75f, 1.0f};
      glClearBufferfv(GL_COLOR, 0, reference);
      float actual[4]{};
      glReadPixels(0, 0, 1, 1, GL_RGBA, GL_FLOAT, actual);
      require(glGetError() == GL_NO_ERROR, "GPU pixel check failed");
      for (int i = 0; i < 4; ++i)
        require(std::abs(actual[i] - reference[i]) < (ten_bit ? 0.0006f : 0.003f),
                "GPU import changed pixel values");
      std::cout << "format=0x" << std::hex << format << " 3840x2160 modifier=0x"
                << attrs->modifier << std::dec
                << " KMS re-export, EGL import and GPU pixels: PASS\n";
      glDeleteFramebuffers(1, &fbo);
      glDeleteTextures(1, &texture);
      renderer->eglDisplay()->destroyImage(image);
      hardware->drop();
      tested_ten_bit |= ten_bit;
    }
    require(tested_ten_bit, "no 10-bit scanout passed the EGL and KMS round trip");
    eglMakeCurrent(egl, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroyContext(egl, context);
    require(eglBindAPI(kwin_api) &&
                eglMakeCurrent(egl, EGL_NO_SURFACE, EGL_NO_SURFACE, kwin_context),
            "restoring KWin context for resource cleanup failed");
    swapchain.reset();
    manager.reset();
    device.reset();
    require(owned_render_fds.empty(), "routed descriptors leaked");
    std::cout
        << "native allocator lifecycle: PASS; no outputs or services changed\n";
  } catch (const std::exception &e) {
    std::cerr << e.what() << "\n";
    return 1;
  }
}
