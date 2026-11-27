#!/usr/bin/env bash
# Builds arm-vita-eabi cc1plus (GCC 15.2.0, vitasdk's patches) with the PS2 class layout and vtable-call patches.
# usage: native/gcc-ps2-layout/build.sh [workdir]   (default ~/tools/gcc-vptr; needs ~3 GB)
# Then compile game C++ with:  GCC_PS2_VPTR=1 arm-vita-eabi-g++ -B<workdir>/build/gcc/ ...
# (-B makes the vitasdk driver use this cc1plus; everything else stays the vitasdk's).
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
work=${1:-$HOME/tools/gcc-vptr}
mkdir -p "$work" && cd "$work"
[ -d gcc-15.2.0 ] || { curl -sSLo gcc.tar.xz https://ftp.gnu.org/gnu/gcc/gcc-15.2.0/gcc-15.2.0.tar.xz; tar xf gcc.tar.xz; rm gcc.tar.xz; }
[ -d buildscripts ] || git clone -q --depth 1 https://github.com/vitasdk/buildscripts.git
cd gcc-15.2.0
if [ ! -f .patched ]; then
    for p in ../buildscripts/patches/gcc/*.patch "$here"/0001-ps2-vptr-layout.patch "$here"/0002-ps2-vtable-calls.patch; do patch -p1 -s < "$p"; done
    touch .patched
fi
mkdir -p ../build && cd ../build
[ -f Makefile ] || ../gcc-15.2.0/configure --target=arm-vita-eabi --prefix="$work/install" \
    --with-sysroot=/usr/local/vitasdk-hardfp/arm-vita-eabi --enable-languages=c,c++ --disable-decimal-float \
    --disable-libcc1 --disable-libffi --disable-libquadmath --disable-libssp --disable-libstdcxx-pch --disable-nls \
    --disable-shared --disable-tls --with-gnu-as --with-gnu-ld --with-newlib --without-zstd --disable-multilib \
    --with-arch=armv7-a --with-tune=cortex-a9 --with-fpu=neon --with-float=hard --with-mode=thumb \
    --enable-threads=posix --disable-bootstrap --disable-werror > configure.log
# GCC 15's sources do not build as C++20/C23, the defaults of a 2026 host compiler.
make -j"${JOBS:-6}" all-gcc CXXFLAGS='-O2 -std=gnu++17' CFLAGS='-O2 -std=gnu17' > make.log 2>&1
ls -la gcc/cc1plus
