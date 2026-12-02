# libusb for Windows, built from third_party/libusb as a static library with Play RX's WinUSB RAW_IO patch
# (patches/libusb-0001-winusb-raw-io.patch: without it 40 MS/s does not stream), plus a pkg-config file so
# devourer's pkg_check_modules(libusb-1.0) finds it. For MinGW (MSYS2 UCRT64: scripts/build-windows.sh).
set(_lu ${FPVDROID_ROOT}/third_party/libusb)
kp_apply_patch(${_lu} ${FPVDROID_ROOT}/patches/libusb-0001-winusb-raw-io.patch
               libusb/os/windows_winusb.c "LIBUSB_WINUSB_RAW_IO")
# the sources of libusb's own msvc/libusb_static.vcxproj
add_library(usb-1.0-static STATIC
  ${_lu}/libusb/core.c ${_lu}/libusb/descriptor.c ${_lu}/libusb/hotplug.c ${_lu}/libusb/io.c
  ${_lu}/libusb/strerror.c ${_lu}/libusb/sync.c
  ${_lu}/libusb/os/events_windows.c ${_lu}/libusb/os/threads_windows.c ${_lu}/libusb/os/windows_common.c
  ${_lu}/libusb/os/windows_usbdk.c ${_lu}/libusb/os/windows_winusb.c)
# what libusb's configure writes for MinGW (its msvc/config.h is for Visual Studio only)
set(_lucfg ${CMAKE_BINARY_DIR}/libusb-config)
file(WRITE ${_lucfg}/config.h "#define DEFAULT_VISIBILITY __attribute__((visibility(\"default\")))
#define ENABLE_LOGGING 1
#define PLATFORM_WINDOWS 1
#define PRINTF_FORMAT(a, b) __attribute__((__format__(__printf__, a, b)))
#define HAVE_STRUCT_TIMESPEC 1
#define HAVE_SYS_TIME_H 1
#define HAVE_CLOCK_GETTIME 1
#define _WIN32_WINNT 0x0600
")
configure_file(${_lu}/libusb/libusb.h ${_lucfg}/libusb-1.0/libusb.h COPYONLY)  # devourer: <libusb-1.0/libusb.h> on Windows
target_include_directories(usb-1.0-static PRIVATE ${_lu}/libusb/os)
target_include_directories(usb-1.0-static PUBLIC ${_lu}/libusb ${_lucfg})
target_compile_options(usb-1.0-static PRIVATE -w)

set(_pcdir ${CMAKE_BINARY_DIR}/pkgconfig)
file(MAKE_DIRECTORY ${_pcdir})
file(WRITE ${_pcdir}/libusb-1.0.pc
"Name: libusb-1.0\nDescription: libusb (fpvDROID, built in-tree for Windows)\nVersion: 1.0.29\nLibs:\nCflags: -I${_lu}/libusb -I${_lucfg}\n")
set(ENV{PKG_CONFIG_LIBDIR} ${_pcdir})
set(ENV{PKG_CONFIG_PATH} ${_pcdir})
