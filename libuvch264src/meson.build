project('libuvch264src', 'c',
  # No version here by design: the .deb CalVer is derived purely from git tags at
  # publish time (.github/workflows/publish-release.yml, job calculate-version).
  # There is no tracked VERSION file - the git tag namespace (v*) is the single
  # source of truth.
  default_options: ['warning_level=2', 'buildtype=debugoptimized', 'c_std=c11']
)

# Strict ISO C11 (-std=c11) hides the _DEFAULT_SOURCE/_GNU_SOURCE feature macros
# the compiler-default dialect enabled implicitly. Without them POSIX usleep()
# is hidden. Define
# _GNU_SOURCE so the pinned c11 standard matches the GNU-extension behaviour the
# sibling CMake test build already relies on (CMAKE_C_STANDARD 11 +
# CMAKE_C_EXTENSIONS ON == -std=gnu11).
add_project_arguments('-D_GNU_SOURCE', language: 'c')
if get_option('probe_policy_override')
  add_project_arguments('-DLIBUVCH264SRC_PROBE_POLICY_OVERRIDE', language: 'c')
endif

gst_dep = dependency('gstreamer-1.0', version: '>=1.14')
gst_base_dep = dependency('gstreamer-base-1.0', version: '>=1.14')
libuvc_dep = dependency('libuvc', required: true)
libusb_dep = dependency('libusb-1.0', required: true)

# args '-D_GNU_SOURCE': compiler checks do NOT inherit add_project_arguments, and
# under strict -std=c11 libuvc.h's `struct timespec capture_time_finished` is an
# incomplete type without the feature macro, so the probe's header include fails
# and the check falsely reports NO. Pass it here so the probe matches the element
# TUs' own build environment (mirrors the _GNU_SOURCE rationale above).
cc = meson.get_compiler('c')
foreach symbol : ['uvc_set_transfer_buffers', 'uvc_get_stream_ctrl_format_size_interval',
    'uvc_check_response']
  if not cc.has_function(symbol, dependencies: libuvc_dep,
      prefix: '#include <libuvc/libuvc.h>', args: '-D_GNU_SOURCE')
    error('CeraLive libuvc with ' + symbol + ' is required')
  endif
endforeach
# Every stream starts with the fork's lost-stream notice.
if not cc.has_header_symbol('libuvc/libuvc.h', 'UVC_STREAM_NOTIFY_LOSS',
    dependencies: libuvc_dep, args: '-D_GNU_SOURCE')
  error('CeraLive libuvc with UVC_STREAM_NOTIFY_LOSS is required')
endif

subdir('src')
