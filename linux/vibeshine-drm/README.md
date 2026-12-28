# Vibeshine HDR virtual DRM driver

This directory contains Vibeshine's out-of-tree virtual KMS driver. It is
derived from the Linux 7.2 VKMS driver and retains the upstream SPDX license
identifiers on every source file. The imported upstream revision is Linux tag `v7.2`
(`237a1c39e8df`).

Vibeshine's changes give each configfs-created virtual connector a stable HDR10
monitor contract:

- a CTA-861 EDID advertising BT.2020, PQ, HLG, and static HDR metadata;
- atomic `HDR_OUTPUT_METADATA`, `Colorspace`, and 8-16 `max bpc` properties;
- adaptive-sync capability on Linux 7.0 and newer, with exactly one synthetic
  vblank per submitted frame, scheduled no earlier than one nominal mode period
  after the previous vblank, with the fixed-rate timer disabled; an explicit raw
  vblank counter preserves the actual
  event timestamp without DRM inferring false sequence jumps;
- 10-bit RGB plane formats in addition to upstream VKMS formats;
- versioned, read-only presentation and frame-export ioctls so direct KMS
  capture can follow completed scanout changes and import the exact presented
  DMA-BUF instead of polling KMS state at a fixed rate;
- late reboot quiescing which drains virtual scanout and releases imported
  renderer-GPU framebuffers before physical GPU device shutdown; and
- an independent `/sys/kernel/config/vibeshine-drm` configfs namespace, so the
  driver can coexist with a distribution's normal `vkms` module.

Each connector's configfs `drm_name` attribute is read-only and reports the
instantiated DRM connector name. DRM virtual connector type IDs are global
across DRM devices, while configfs `Virtual-N` names identify pool-local slots.
The broker resolves public DRM names through `drm_name` before changing status,
requested modes, or leases; it fails closed if the loaded module lacks this
attribute or if the mapping is missing or ambiguous. Updating the driver source
does not update an already-loaded module; the new attribute becomes available
after the updated driver is loaded, which may require a reboot.

## Presentation and frame-export ABI

`vibeshine_drm_uapi.h` defines `DRM_VIBESHINE_WAIT_PRESENT`. Each CRTC owns a
monotonic presentation sequence. The sequence advances after an atomic commit
which can change that CRTC's planes, mode, color state, or connector state has
completed. A caller supplies its last sequence and may block for up to one
second; the ioctl returns the newest sequence and its `CLOCK_MONOTONIC`
timestamp. Consumers deliberately coalesce sequence gaps and import only the
latest scanout buffer.

The CRTC vblank schedule is the only display refresh limiter. Once the page
flip completes, the commit worker publishes the frame immediately, without
another refresh-period wait based on its previous publication timestamp.
Otherwise worker scheduling delays accumulate in a second clock and stall
subsequent commits near maximum refresh. Capture independently selects the
newest completed frame at the stream's delivery rate.

Presentation timestamps are latched per commit from the DRM vblank which
completes that commit's flip. Publication still waits for flip completion,
but worker wakeup delays and later periodic vblanks do not rewrite the source
timestamp. Immediate/no-event commits retain their completion time; if a flip
wait times out without a recorded event, publication time is the fallback.

The response also reports when a newer atomic state has been submitted but is
not presented yet. Ordinary leased acquisition needs a gap between commits.
At sustained refresh rates that gap can be too short for a userspace round trip.

`DRM_VIBESHINE_WAIT_FRAME` (driver 1.6, frame ABI 3) combines the wait and
lease. Pass the CRTC, its sole connector, the last consumed sequence and a
timeout of up to 1000 ms. Zero the rest of the request. A registered waiter
can claim a completed frame at publication even with another asynchronous
commit queued. The next worker waits for the lease to be released. Release
the DMA-BUFs and any importer references promptly to keep presentation moving.

Only `READY | LEASED | FULL_VIEWPORT` returns descriptors and the same colour
metadata as `GET_FRAME_COLOR`. This requires a completed flip with a single,
untransformed primary plane covering the native viewport. A different active
route returns `-ENOLINK`. Empty, unsupported and timed-out results carry no
descriptors. To probe support without taking a lease, use a zero timeout and
`after_sequence = UINT64_MAX`. A supporting driver returns `TIMEOUT`. As with
other frame exports, callers need `CAP_SYS_ADMIN`. One blocking waiter per
CRTC is allowed. Existing frame operations keep their original layouts.

`DRM_VIBESHINE_GET_FRAME` pins and exports the newest completed primary-plane
framebuffer together with its presentation sequence, monotonic timestamp,
format, modifier, pitches, offsets, original PRIME DMA-BUF descriptors, and
optional per-plane sync-file snapshots. The framebuffer reference is exchanged under the
same lock as the sequence and timestamp, so a later KMS software-state swap
cannot be mistaken for the presentation which generated an earlier
notification. Sequence gaps are deliberately coalesced to the newest completed
frame rather than growing an unbounded kernel queue.

Frame-export descriptors are reserved privately and installed only after the
complete ioctl reply has been copied to userspace. A failed copyout or partial
export closes every staged file and returns every reserved descriptor number;
this also prevents an invisible source guard from surviving an `EFAULT`.

The additive `GET_FRAME_LEASED` operation gates scanout retirement while its
read-only exported objects and GPU importer references remain alive. Consumers
must follow the DRM producer rule and must not write through these objects.
Amaterasu's required-lease profile uses this as a short source guard around a
GPU snapshot. Its long-lived SDK leases own the private snapshot, so slow
encoders do not retain the driver's scanout guard.

Quiescing seals capture admission before draining guards. A busy or interrupted
drain leaves the device and its resources intact and can be retried; it never
revokes memory that a GPU might still read. Normal shutdown must stop consumers
before device removal. Forcing a reboot while userspace retains imports still
cannot guarantee that those imports have retired before physical GPU shutdown.

An explicit configfs teardown disables scanout before unplugging the DRM
device. During a global shutdown the service instead preserves the device while
KWin closes its descriptors; a kernel reboot notifier attempts the same atomic
quiesce before physical GPU devices shut down. A direct reboot can reach the
notifier while userspace is still running. If a capture lease remains open,
quiesce fails and the notifier cannot guarantee that imported DMA-BUFs have
been released before GPU shutdown.

Restart, power-off, and halt all use this per-device cleanup before continuing
the kernel's normal shutdown sequence. The leased capture path is experimental:
its outstanding-import shutdown behavior and real GPU importer lifetime have
not been qualified. The driver does not force a kernel panic or impose a
shutdown deadline.

The managed configfs pool provisions exactly one primary plane per CRTC. It
does not create cursor or overlay planes, forcing KWin to composite the cursor,
desktop overlays, and application content into the exported framebuffer.
Non-linear imported PRIME objects are passed through to userspace as the
renderer GPU's original DMA-BUF; the export ioctl fails rather than silently
copying a virtual-device shmem buffer.

Native 32-bit RGB dumb buffers use a 256-byte-aligned row pitch so AMD EGL
can import their linear DMA-BUFs at widths such as 2190, 2448, 3120, and 3440.
Only the backing allocation is padded: the compositor keeps the requested
width and height, and uses the pitch returned by `CREATE_DUMB` for row writes,
mapping, and framebuffer export. The kernel helper allocates the padded size
with its normal page alignment. Other pixel depths and imported PRIME/tiled
buffers retain their existing allocation and layout handling. This does not
establish that every odd-sized codec configuration is supported.

`tests/linux/test-native-dumb-allocation.py linux/vibeshine-drm` compiles the
same `vibeshine_drm_dumb.c` used by Kbuild, with mocks confined to kernel APIs.
The test observes backing allocation requests, returned stride/size, logical
dimensions, row writes, overflow and error handling, and PRIME registration.
For reproducible historical red/green evidence, run
`tests/linux/test-native-dumb-regression.py --kernel-build /path/to/kernel/build
--output-dir /path/to/new/evidence-directory`. It compiles the complete pre-fix
driver from Git and calls its registered allocator through the same API mocks;
the expected failure is pitch 13760 instead of 13824 at logical 3440x1440.
These component tests do not establish AMD EGL/VAAPI runtime behavior.

Both ioctls are observational and cannot modify display state. Presentation
waiting does not require DRM master ownership; framebuffer export requires
`CAP_SYS_ADMIN`, matching direct KMS capture. ABI additions must preserve the fixed-width
version 1 structures and use their reserved fields for compatible extension. To keep an
untrusted card-node client from amplifying every presentation into unbounded
wakeup work, each CRTC accepts at most 64 concurrent blocking waits; additional
blocking requests fail transiently with `EBUSY`, while zero-timeout queries are
never subject to that limit.

The EDID is generated deterministically by `generate_hdr_edid.py`. Update the
generator, not `vibeshine_hdr_edid.h`, and regenerate the header with:

```bash
./generate_hdr_edid.py --header vibeshine_hdr_edid.h
```

The current source is derived from Linux 7.2 and includes compatibility paths
for Linux 6.16 and newer. The installer builds it for the running kernel (or
registers it with DKMS when available). If it cannot be built or loaded,
managed virtual displays remain unavailable; the helper does not substitute
CPU-backed upstream VKMS scanout.

On kernels before Linux 7.0, the compatibility path uses fixed-refresh vblank
and intentionally does not advertise adaptive sync. The programmable color
pipeline and background-color property require Linux 7.1; HDR metadata,
10-bit scanout, and direct frame export remain available on Linux 6.16.

The installer generates a persistent local DKMS key at
`/var/lib/dkms/mok.key`, signs every DKMS or direct build, and verifies the
embedded module signature before accepting the installation. Stock Arch and
CachyOS kernels need no separate signing command: accept the package manager's
normal installation confirmation and the module is built, signed, and verified
automatically, including with Secure Boot through Limine or systemd-boot.

Only a custom kernel that enforces trusted module signatures needs shim and a
one-time MOK authorization. The Arch package installation detects this and
launches the authorization prompt automatically. Confirm it, reboot, and
approve the pending firmware confirmations once. A noninteractive package
frontend that cannot display the prompt should be retried from a terminal.

DKMS signs rebuilt modules with the same key after future kernel and Vibeshine
updates. The helper requests both certificate enrollment and Linux MOK-list
trust, because enrollment alone does not put MOK keys in the kernel's trusted
module keyring.

Stock Arch Linux and CachyOS kernels currently permit a correctly signed but
untrusted external module and record the normal external-module taint, so a
direct Limine or systemd-boot installation remains loadable. Kernels that
enforce trusted module signatures must boot through shim and complete the MOK
requests, or use a custom kernel that embeds the local certificate. An `sbctl`
owner key authorizes EFI programs; it is not imported into Linux's trusted
module keyring and cannot by itself authorize an out-of-tree module.

### Colour-aware guarded export

`GET_FRAME_COLOR` uses the existing 152-byte frame record with ABI 2 and a
read lease. On output, `reserved_u32` carries the colour interpretation and
`reserved[4]` carries a copied Linux `hdr_output_metadata`. Inputs still zero
these fields. The metadata is published under the same presentation lock as
the framebuffer, sequence and timestamp, using the completed atomic commit.
PQ is reported only for an HDR type-1 PQ blob with BT.2020 RGB colourspace;
unknown states remain unknown. `GET_FRAME` and `GET_FRAME_LEASED` remain ABI 1
and keep their original reserved fields and behaviour.

### Testing WAIT_FRAME on a disposable virtual card

From the repository root, compile the probe with libdrm development headers.
Run it as root inside a disposable guest with one idle, connected virtual
output and no compositor. The test changes modes, queues page flips and
disables the CRTC. Use the guest's virtual card path.

```sh
cc -Ilinux/vibeshine-drm tests/linux/test-wait-frame.c -o /tmp/test-wait-frame \
    $(pkg-config --cflags --libs libdrm) -pthread
/tmp/test-wait-frame --disposable-card /dev/dri/card0
```
