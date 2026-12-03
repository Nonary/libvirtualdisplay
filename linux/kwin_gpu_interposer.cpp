#include <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <vector>

#include <gbm.h>
#include <xf86drm.h>
#include <xf86drmMode.h>


namespace {
  using gbm_create_device_fn = gbm_device *(*)(int);
  using gbm_device_destroy_fn = void (*)(gbm_device *);
  using drm_get_devices2_fn = int (*)(std::uint32_t, drmDevicePtr[], int);
  using drm_get_device2_fn = int (*)(int, std::uint32_t, drmDevicePtr *);

  constexpr std::string_view kRenderPciEnvironment = "VIBESHINE_KWIN_RENDER_PCI";
  constexpr std::string_view kPreloadActiveEnvironment = "VIBESHINE_KWIN_GPU_PRELOAD_ACTIVE";

  std::atomic<gbm_create_device_fn> real_gbm_create_device {nullptr};
  std::atomic<gbm_device_destroy_fn> real_gbm_device_destroy {nullptr};
  std::atomic<drm_get_devices2_fn> real_drm_get_devices2 {nullptr};
  std::atomic<drm_get_device2_fn> real_drm_get_device2 {nullptr};
  std::atomic<decltype(&gbm_bo_create)> real_probe_bo_create {nullptr};
  std::atomic<decltype(&gbm_bo_destroy)> real_probe_bo_destroy {nullptr};
  std::atomic<bool> gpu_attachment_logged {false};
  // The secure-mode loader trusts this library in any set-user-ID program.
  // Only the actual KWin compositor may route a virtual device's GBM allocator.
  std::atomic<bool> hooks_enabled {false};
  std::atomic<bool> native_hooks_enabled {false};
  std::mutex render_fds_mutex;
  struct allocator_fds {
    int render;
    int kms;
    gbm_device *hardware;
    drmPciBusInfo identity;
  };
  std::unordered_map<gbm_device *, allocator_fds> owned_render_fds;

#ifdef VIBESHINE_KWIN_NATIVE_ALLOCATOR
  using native_render_device_fn = void *(*)(const void *, drmDevicePtr);
  std::atomic<native_render_device_fn> real_native_render_device {nullptr};
  constexpr char native_render_device_symbol[] = "_ZNK4KWin10GpuManager26findCompatibleRenderDeviceEP10_drmDevice";
#endif

  bool native_allocator_runtime_compatible() {
#ifdef VIBESHINE_KWIN_NATIVE_ALLOCATOR
    // Only an opaque manager pointer, a public libdrm pointer, and a pointer
    // return cross this boundary. No KWin object layout or patch release is used.
    Dl_info library {};
    const auto callback = dlsym(RTLD_NEXT, native_render_device_symbol);
    std::array<char, 4096> resolved {};
    if (!callback || !dladdr(callback, &library) || !library.dli_fname ||
        !realpath(library.dli_fname, resolved.data())) return false;
    const char *name = std::strrchr(resolved.data(), '/');
    return name && std::string_view(name + 1).starts_with("libkwin.so.6.");
#endif
    return false;
  }

  template<typename Function>
  Function resolve_real_function(std::atomic<Function> &storage, const char *name) {
    auto function = storage.load(std::memory_order_acquire);
    if (function) {
      return function;
    }
    function = reinterpret_cast<Function>(dlsym(RTLD_NEXT, name));
    if (function) {
      storage.store(function, std::memory_order_release);
    }
    return function;
  }

  bool is_vibeshine_display(const drmDevicePtr device) {
    return device && device->bustype == DRM_BUS_FAUX && device->businfo.faux &&
      std::strcmp(device->businfo.faux->name, "vibeshine") == 0;
  }

  bool is_pci_render_device(const drmDevicePtr device) {
    return device && device->bustype == DRM_BUS_PCI && device->businfo.pci &&
      device->deviceinfo.pci &&
      (device->available_nodes & (1 << DRM_NODE_RENDER)) != 0 &&
      device->nodes && device->nodes[DRM_NODE_RENDER];
  }

  std::optional<drmPciBusInfo> parse_pci_device(const char *value) {
    unsigned int domain = 0;
    unsigned int bus = 0;
    unsigned int device = 0;
    unsigned int function = 0;
    char trailing = '\0';
    if (std::sscanf(value, "%x:%x:%x.%x%c", &domain, &bus, &device, &function, &trailing) != 4 ||
        domain > 0xffff || bus > 0xff || device > 0x1f || function > 7) {
      return std::nullopt;
    }
    return drmPciBusInfo {
      .domain = static_cast<std::uint16_t>(domain),
      .bus = static_cast<std::uint8_t>(bus),
      .dev = static_cast<std::uint8_t>(device),
      .func = static_cast<std::uint8_t>(function),
    };
  }

  bool pci_matches(const drmPciBusInfo &actual, const drmPciBusInfo &expected) {
    return actual.domain == expected.domain && actual.bus == expected.bus &&
      actual.dev == expected.dev && actual.func == expected.func;
  }

  bool pci_precedes(const drmPciBusInfo &left, const drmPciBusInfo &right) {
    return std::tie(left.domain, left.bus, left.dev, left.func) <
      std::tie(right.domain, right.bus, right.dev, right.func);
  }

  bool is_nvidia(const drmDevicePtr device) {
    return device->deviceinfo.pci->vendor_id == 0x10de;
  }

  // A PCI device with a render node can be a compute accelerator. Only use a
  // new renderer if its primary node is a real KMS device on the same PCI bus.
  bool has_kms_primary(drmDevicePtr candidate, drm_get_device2_fn get_device) {
    if (!(candidate->available_nodes & (1 << DRM_NODE_PRIMARY)) || !candidate->nodes[DRM_NODE_PRIMARY]) {
      return false;
    }
    int primary = open(candidate->nodes[DRM_NODE_PRIMARY], O_RDONLY | O_CLOEXEC);
    if (primary < 0) {
      return false;
    }
    drmDevicePtr opened = nullptr;
    bool kms = get_device(primary, 0, &opened) == 0 && is_pci_render_device(opened) &&
      pci_matches(*opened->businfo.pci, *candidate->businfo.pci) && drmIsKMS(primary) == 1;
    drmFreeDevice(&opened);
    close(primary);
    return kms;
  }

  bool scanout_allocation_supported(gbm_device *hardware) {
    const auto create_bo = resolve_real_function(real_probe_bo_create, "gbm_bo_create");
    const auto destroy_bo = resolve_real_function(real_probe_bo_destroy, "gbm_bo_destroy");
    if (!create_bo || !destroy_bo) return false;
    auto *bo = create_bo(hardware, 64, 64, GBM_FORMAT_XRGB8888, GBM_BO_USE_RENDERING | GBM_BO_USE_SCANOUT);
    if (!bo) return false;
    destroy_bo(bo);
    return true;
  }

  int open_render_device(drmPciBusInfo &identity, gbm_device *&hardware) {
    const auto enumerate = resolve_real_function(real_drm_get_devices2, "drmGetDevices2");
    const auto get_device = resolve_real_function(real_drm_get_device2, "drmGetDevice2");
    const auto create = resolve_real_function(real_gbm_create_device, "gbm_create_device");
    const auto destroy = resolve_real_function(real_gbm_device_destroy, "gbm_device_destroy");
    if (!enumerate || !get_device || !create || !destroy) return -1;
    const char *value = std::getenv(kRenderPciEnvironment.data());
    const auto configured = value && *value ? parse_pci_device(value) : std::optional<drmPciBusInfo>{};
    if (value && *value && !configured) {
      static std::atomic<bool> logged {false};
      if (!logged.exchange(true, std::memory_order_relaxed)) {
        constexpr char message[] = "[vibeshine-kwin-gpu] invalid VIBESHINE_KWIN_RENDER_PCI; preserving KMS allocation\n";
        (void)write(STDERR_FILENO, message, sizeof(message) - 1);
      }
      return -1;
    }
    std::optional<drmPciBusInfo> active;
    {
      std::lock_guard lock {render_fds_mutex};
      if (!owned_render_fds.empty()) active = owned_render_fds.begin()->second.identity;
    }
    const int count = enumerate(0, nullptr, 0);
    if (count <= 0) return -1;
    std::vector<drmDevicePtr> devices(count, nullptr);
    const int actual = std::min(enumerate(0, devices.data(), count), count);
    if (actual <= 0) return -1;
    const bool modern = native_hooks_enabled.load(std::memory_order_acquire);
    std::vector<drmDevicePtr> candidates;
    for (int i = 0; i < actual; ++i) {
      const auto d = devices[i];
      if (is_pci_render_device(d) && (modern || is_nvidia(d)) &&
          (!configured || pci_matches(*d->businfo.pci, *configured)) &&
          (!active || pci_matches(*d->businfo.pci, *active))) candidates.push_back(d);
    }
    if (configured && candidates.size() != 1) {
      candidates.clear();
    }
    // Retain the established auto choice on hybrid and passthrough hosts.
    // Without that renderer, use a real display GPU which can allocate scanout.
    std::sort(candidates.begin(), candidates.end(), [](drmDevicePtr a, drmDevicePtr b) {
      if (is_nvidia(a) != is_nvidia(b)) return is_nvidia(a);
      return pci_precedes(*a->businfo.pci, *b->businfo.pci);
    });
    if (!modern && candidates.size() > 1) {
      candidates.resize(1);
    }
    int fd = -1;
    for (const auto candidate : candidates) {
      if (!is_nvidia(candidate) && !has_kms_primary(candidate, get_device)) continue;
      fd = open(candidate->nodes[DRM_NODE_RENDER], O_RDWR | O_CLOEXEC);
      if (fd < 0) continue;
      // Node numbers can change between enumeration and open.
      drmDevicePtr opened = nullptr;
      const bool matches = drmGetNodeTypeFromFd(fd) == DRM_NODE_RENDER &&
        get_device(fd, 0, &opened) == 0 && is_pci_render_device(opened) &&
        pci_matches(*opened->businfo.pci, *candidate->businfo.pci) &&
        opened->deviceinfo.pci->vendor_id == candidate->deviceinfo.pci->vendor_id &&
        opened->deviceinfo.pci->device_id == candidate->deviceinfo.pci->device_id;
      drmFreeDevice(&opened);
      hardware = matches ? create(fd) : nullptr;
      if (hardware && (is_nvidia(candidate) || scanout_allocation_supported(hardware))) {
        identity = *candidate->businfo.pci;
        break;
      }
      if (hardware) destroy(hardware);
      hardware = nullptr;
      close(fd);
      fd = -1;
      if (!modern) break;
    }
    drmFreeDevices(devices.data(), actual);
    return fd;
  }

  void log_gpu_attachment(const drmPciBusInfo &identity) {
    if (gpu_attachment_logged.exchange(true, std::memory_order_relaxed)) {
      return;
    }
    char message[224] {};
    const auto length = std::snprintf(message, sizeof(message),
      "[vibeshine-kwin-gpu] virtual GBM uses PCI render node %04x:%02x:%02x.%u; seat DRM devices unchanged\n",
      identity.domain, identity.bus, identity.dev, identity.func);
    if (length > 0) {
      (void)write(STDERR_FILENO, message,
        std::min(static_cast<std::size_t>(length), sizeof(message) - 1));
    }
  }

  bool running_inside_kwin() {
    std::array<char, 4096> executable {};
    const auto length = readlink("/proc/self/exe", executable.data(), executable.size() - 1);
    if (length <= 0 || static_cast<std::size_t>(length) >= executable.size()) {
      return false;
    }
    executable[static_cast<std::size_t>(length)] = '\0';
    return std::strcmp(executable.data(), "/usr/bin/kwin_wayland") == 0;
  }

  /**
   * @brief Enable render-node substitution only for reviewed KWin allocators.
   *
   * Modern KWin associates the renderer independently of the KMS device.
   * Its software scanout allocations retain the actual virtual GBM device.
   * Hardware BO allocation goes to the selected render device through the public GBM entry points.
   *
   * @param lookup Dynamic symbol lookup, injectable for routing tests.
   */
  void configure_allocator_routing(void *(*lookup)(void *, const char *),
                                   bool native_abi_compatible = native_allocator_runtime_compatible()) {
    const bool legacy_allocator = lookup(RTLD_DEFAULT,
      "_ZN4KWin26GbmGraphicsBufferAllocatorC1EP10gbm_devicem") != nullptr;
    const bool native_allocator = lookup(RTLD_DEFAULT,
      "_ZN4KWin26GbmGraphicsBufferAllocatorC1EPNS_9DrmDeviceE") != nullptr;
    bool native_supported = false;
#if defined(VIBESHINE_KWIN_VERIFIED_RENDER_HOOK)
    // The package checked the installed renderer declaration before enabling
    // this library. The GBM hooks never call the allocator's C++ constructor.
    native_supported = !legacy_allocator && native_abi_compatible;
#elif defined(VIBESHINE_KWIN_NATIVE_ALLOCATOR)
    native_supported = native_allocator && !legacy_allocator && native_abi_compatible;
#endif
    const bool legacy_supported = legacy_allocator && !native_allocator && !native_abi_compatible;
    native_hooks_enabled.store(native_supported, std::memory_order_release);
    hooks_enabled.store(legacy_supported || native_supported, std::memory_order_release);
    // Always clear the preload, including when the native KMS allocator wins.
    (void)unsetenv("LD_PRELOAD");
    (void)unsetenv(kPreloadActiveEnvironment.data());
    if (!hooks_enabled.load(std::memory_order_acquire)) {
      constexpr char message[] =
        "[vibeshine-kwin-gpu] preserving native KMS allocator for current KWin ABI\n";
      (void)write(STDERR_FILENO, message, sizeof(message) - 1);
    }
  }

  __attribute__((constructor)) void stop_kwin_preload_inheritance() {
    if (!std::getenv(kPreloadActiveEnvironment.data()) || !running_inside_kwin()) {
      return;
    }
    configure_allocator_routing(dlsym);
  }
}

extern "C" gbm_device *gbm_create_device(const int fd) {
  const auto function = resolve_real_function(real_gbm_create_device, "gbm_create_device");
  if (!function) {
    errno = ENOSYS;
    return nullptr;
  }
  const int original_errno = errno;
  const auto pass_through = [&]() {
    errno = original_errno;
    return function(fd);
  };
  if (!hooks_enabled.load(std::memory_order_acquire)) {
    return pass_through();
  }
  const auto get_device = resolve_real_function(real_drm_get_device2, "drmGetDevice2");
  drmDevicePtr device = nullptr;
  const bool virtual_display = get_device && get_device(fd, 0, &device) == 0 &&
    is_vibeshine_display(device);
  drmFreeDevice(&device);
  if (!virtual_display) {
    return pass_through();
  }
  drmPciBusInfo identity {};
  gbm_device *hardware = nullptr;
  const int render_fd = open_render_device(identity, hardware);
  if (render_fd < 0) {
    return pass_through();
  }
  const int kms_fd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
  if (kms_fd < 0) {
    gbm_device_destroy(hardware);
    close(render_fd);
    return pass_through();
  }
  // Modern KWin uses the GBM device FD for dumb-buffer creation, mapping
  // and destruction. Keep that descriptor on KMS for its whole lifetime.
  auto *const allocator = native_hooks_enabled.load(std::memory_order_acquire) ? function(kms_fd) : hardware;
  if (!allocator) {
    gbm_device_destroy(hardware);
    close(render_fd);
    close(kms_fd);
    return pass_through();
  }
  bool paired = false;
  {
    std::lock_guard lock {render_fds_mutex};
    if (owned_render_fds.empty() || pci_matches(owned_render_fds.begin()->second.identity, identity)) {
      owned_render_fds.emplace(allocator, allocator_fds {render_fd, kms_fd, hardware, identity});
      paired = true;
    }
  }
  // A simultaneous hotplug can change enumeration between two creations.
  // Never give live virtual allocators a mixture of physical render devices.
  if (!paired) {
    gbm_device_destroy(allocator);
    if (hardware != allocator) gbm_device_destroy(hardware);
    close(render_fd);
    close(kms_fd);
    return pass_through();
  }
  log_gpu_attachment(identity);
  return allocator;
}

extern "C" void gbm_device_destroy(gbm_device *device) {
  const auto function = resolve_real_function(real_gbm_device_destroy, "gbm_device_destroy");
  if (!function) {
    errno = ENOSYS;
    return;
  }
  if (!hooks_enabled.load(std::memory_order_acquire)) {
    function(device);
    return;
  }
  int render_fd = -1;
  int kms_fd = -1;
  gbm_device *hardware = nullptr;
  {
    std::lock_guard lock {render_fds_mutex};
    if (const auto found = owned_render_fds.find(device); found != owned_render_fds.end()) {
      render_fd = found->second.render;
      kms_fd = found->second.kms;
      hardware = found->second.hardware;
      owned_render_fds.erase(found);
    }
  }
  function(device);
  if (hardware && hardware != device) {
    function(hardware);
  }
  // GBM does not own its input fd. Keep our render fd alive through destruction
  // and close only the fd opened by this bridge, never a caller's KMS fd.
  if (render_fd >= 0) {
    close(render_fd);
  }
  if (kms_fd >= 0) {
    close(kms_fd);
  }
}

namespace {
  gbm_device *hardware_allocator(gbm_device *device) {
    if (native_hooks_enabled.load(std::memory_order_acquire)) {
      std::lock_guard lock {render_fds_mutex};
      if (const auto found = owned_render_fds.find(device); found != owned_render_fds.end()) {
        return found->second.hardware;
      }
    }
    return device;
  }
}

extern "C" gbm_bo *gbm_bo_create(gbm_device *device, uint32_t width, uint32_t height,
                                 uint32_t format, uint32_t flags) {
  static const auto real = reinterpret_cast<decltype(&gbm_bo_create)>(dlsym(RTLD_NEXT, "gbm_bo_create"));
  if (!real) { errno = ENOSYS; return nullptr; }
  return real(hardware_allocator(device), width, height, format, flags);
}

extern "C" gbm_bo *gbm_bo_create_with_modifiers(gbm_device *device, uint32_t width, uint32_t height,
                                                uint32_t format, const uint64_t *modifiers, unsigned count) {
  static const auto real = reinterpret_cast<decltype(&gbm_bo_create_with_modifiers)>(dlsym(RTLD_NEXT, "gbm_bo_create_with_modifiers"));
  if (!real) { errno = ENOSYS; return nullptr; }
  return real(hardware_allocator(device), width, height, format, modifiers, count);
}

extern "C" gbm_bo *gbm_bo_create_with_modifiers2(gbm_device *device, uint32_t width, uint32_t height,
                                                 uint32_t format, const uint64_t *modifiers, unsigned count, uint32_t flags) {
  static const auto real = reinterpret_cast<decltype(&gbm_bo_create_with_modifiers2)>(dlsym(RTLD_NEXT, "gbm_bo_create_with_modifiers2"));
  if (!real) { errno = ENOSYS; return nullptr; }
  return real(hardware_allocator(device), width, height, format, modifiers, count, flags);
}

#ifdef VIBESHINE_KWIN_NATIVE_ALLOCATOR
extern "C" void *vibeshine_kwin_render_device(const void *, drmDevicePtr)
  asm("_ZNK4KWin10GpuManager26findCompatibleRenderDeviceEP10_drmDevice");

extern "C" void *vibeshine_kwin_render_device(const void *manager, drmDevicePtr device) {
  const auto function = resolve_real_function(real_native_render_device, native_render_device_symbol);
  if (!function) {
    errno = ENOSYS;
    return nullptr;
  }
  if (native_hooks_enabled.load(std::memory_order_acquire) && is_vibeshine_display(device)) {
    // KWin 6.8 chooses render devices independently of the scanout allocator.
    // Ask its normal compatibility policy about the verified PCI render device,
    // only for our virtual output. Never rewrite either device's identity.
    drmPciBusInfo identity {};
    gbm_device *hardware = nullptr;
    int fd = -1;
    {
      std::lock_guard lock {render_fds_mutex};
      if (!owned_render_fds.empty()) {
        const auto &allocator = owned_render_fds.begin()->second;
        identity = allocator.identity;
        fd = fcntl(allocator.render, F_DUPFD_CLOEXEC, 0);
      }
    }
    // Prefer the exact live GBM allocation. Startup queries can precede the
    // first managed allocator and use the same candidate policy in that case.
    if (fd < 0) fd = open_render_device(identity, hardware);
    if (fd >= 0) {
      drmDevicePtr render = nullptr;
      const auto get_device = resolve_real_function(real_drm_get_device2, "drmGetDevice2");
      void *selected = nullptr;
      if (get_device && get_device(fd, 0, &render) == 0 && is_pci_render_device(render) &&
          pci_matches(*render->businfo.pci, identity)) {
        selected = function(manager, render);
      }
      drmFreeDevice(&render);
      if (hardware) gbm_device_destroy(hardware);
      close(fd);
      if (selected) {
        return selected;
      }
    }
  }
  return function(manager, device);
}

#endif

extern "C" unsigned int vibeshine_kwin_gpu_interposer_abi() {
  return 8;
}
