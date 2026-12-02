#!/usr/bin/env bash
# fpvDROID for Windows: build/windows/fpvdroid.exe (the picture in a window: native/tools/fpvdroid_win.cpp),
# fpvdroid_sim.exe, the desktop tools (kp_live, kp_sim, kp_replay, kp_gen) and the native unit tests (run here).
# Run in an MSYS2 UCRT64 shell (https://www.msys2.org), in a checkout with LF line endings (core.autocrlf=false
# for the clone and its submodules: docs/development.md, "Windows version"):
#   scripts/build-windows.sh --setup   # once: GCC, CMake, Ninja, pkgconf, xxd, and mipsel binutils built from source
#   scripts/build-windows.sh
# The toolchain is Play RX's (github.com/scerstt/PlayRX: scripts/setup-msys2.sh), and so is the WinUSB patch to libusb.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
MIPS=/opt/mipsel/bin/mipsel-linux-gnu-

if [ "${1:-}" = "--setup" ]; then
  pacman -S --needed --noconfirm git make vim diffutils bison flex texinfo tar \
    mingw-w64-ucrt-x86_64-gcc mingw-w64-ucrt-x86_64-cmake mingw-w64-ucrt-x86_64-ninja mingw-w64-ucrt-x86_64-pkgconf
  if [ ! -x "${MIPS}as" ]; then  # the adapter's on-chip program is MIPS: wifi-sdr assembles it
    V=2.45
    W=$(mktemp -d)
    cd "$W"
    curl -sSLO "https://ftp.gnu.org/gnu/binutils/binutils-$V.tar.xz"
    tar xf "binutils-$V.tar.xz"
    mkdir build && cd build
    "../binutils-$V/configure" --target=mipsel-linux-gnu --prefix=/opt/mipsel --disable-nls --disable-werror \
      --disable-gdb --disable-gprof --disable-gold --disable-sim --disable-libctf --disable-gprofng >/dev/null
    make -j"$(nproc)" >/dev/null
    make install >/dev/null
    cd / && rm -rf "$W"
  fi
  "${MIPS}as" --version | head -1
  exit 0
fi

# CMake is a Windows program: it needs the assembler's Windows path (native/CMakeLists.txt: FPVDROID_MIPS_PREFIX)
FPVDROID_MIPS_PREFIX=$(cygpath -m "$MIPS") cmake -S "$ROOT/native" -B "$ROOT/build/windows" -G Ninja -DFPVDROID_RADIO=ON >/dev/null
ninja -C "$ROOT/build/windows" fpvdroid fpvdroid_sim kp_replay kp_live kp_sim kp_gen kp_radio_tests kp_scan_tests \
  kp_decoder_tests kp_weak_signal_tests kp_dc_tests kp_spectrum_tests kp_digital_tests kp_wifi_tests kp_screen_tests
ctest --test-dir "$ROOT/build/windows" --output-on-failure
