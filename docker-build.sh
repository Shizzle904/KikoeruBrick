#!/bin/bash
set -euo pipefail
cd /work

STATUS_FILE="/work/build_status.json"
rm -f "$STATUS_FILE"

BUILD_RC=1
TEST_RC=-1
ARCH_INFO=""
NEEDED_INFO=""
GLIBC_INFO=""

finish() {
  local rc=$?
  if [ "$BUILD_RC" -eq 0 ] && [ "$rc" -ne 0 ]; then
    BUILD_RC=$rc
  fi
  cat > "$STATUS_FILE" <<EOF
{
  "exit_code": $BUILD_RC,
  "test_api_rc": $TEST_RC,
  "arch": "$(printf '%s' "$ARCH_INFO" | tr '"' "'")",
  "needed": "$(printf '%s' "$NEEDED_INFO" | tr '\n' ' ' | tr '"' "'")",
  "glibc": "$(printf '%s' "$GLIBC_INFO" | tr '\n' ' ' | tr '"' "'")"
}
EOF
}
trap finish EXIT

CROSS_COMPILE="${CROSS_COMPILE:-$(ls /opt/*/bin/*-gcc 2>/dev/null | head -n1 | sed 's/gcc$//')}"
[ -n "$CROSS_COMPILE" ] || { echo "ERROR: No aarch64 cross compiler found in /opt"; exit 1; }
CC="$(command -v "${CROSS_COMPILE}gcc")"
CXX="$(command -v "${CROSS_COMPILE}g++")"
AR="$(command -v "${CROSS_COMPILE}ar")"
RANLIB="$(command -v "${CROSS_COMPILE}ranlib")"
READELF="$(command -v "${CROSS_COMPILE}readelf")"
SYSROOT="$($CC -print-sysroot)"
echo "Using CC=$CC / CXX=$CXX"
echo "Using SYSROOT=$SYSROOT"

DEPS=/work/build/deps
PREFIX="$DEPS/install"
mkdir -p "$PREFIX/include" "$PREFIX/lib"

fetch() {
  local out="$1"; shift
  [ -s "$out" ] && return 0
  for u in "$@"; do
    echo "Downloading $u"
    if command -v curl >/dev/null 2>&1; then
      if curl -fL --retry 3 --connect-timeout 20 -o "$out.part" "$u" && [ -s "$out.part" ]; then mv "$out.part" "$out"; return 0; fi
    elif command -v wget >/dev/null 2>&1; then
      if wget -q -O "$out.part" "$u" && [ -s "$out.part" ]; then mv "$out.part" "$out"; return 0; fi
    fi
  done
  echo "!! Could not download $out"; return 1
}
unpack() {
  rm -rf "$2"; mkdir -p "$2"; tar xf "$1" -C "$2" --strip-components=1
}

# ---- libsoxr 0.1.3 (static aarch64) ----
if [ ! -f "$PREFIX/lib/libsoxr.a" ]; then
  if ! command -v cmake >/dev/null 2>&1 && command -v apt-get >/dev/null 2>&1; then
    echo "Installing cmake for libsoxr build..."
    DEBIAN_FRONTEND=noninteractive apt-get update -qq && DEBIAN_FRONTEND=noninteractive apt-get install -y -qq cmake >/dev/null
  fi
  cd "$DEPS"
  fetch soxr-0.1.3.tar.gz \
        https://github.com/chirlu/soxr/archive/refs/tags/0.1.3.tar.gz \
        https://sourceforge.net/projects/soxr/files/soxr-0.1.3-Source.tar.xz/download
  unpack soxr-0.1.3.tar.gz soxr-0.1.3
  sed -i 's/cmake_minimum_required([^)]*)/cmake_minimum_required(VERSION 3.5)/' soxr-0.1.3/CMakeLists.txt || true
  rm -rf soxr-build-arm && mkdir -p soxr-build-arm
  (cd soxr-build-arm && cmake ../soxr-0.1.3 \
     -DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR=aarch64 \
     -DCMAKE_C_COMPILER="$CC" -DCMAKE_AR="$AR" -DCMAKE_RANLIB="$RANLIB" \
     -DCMAKE_C_FLAGS="-O2 -fPIC" -DCMAKE_INSTALL_PREFIX="$PREFIX" \
     -DBUILD_SHARED_LIBS=OFF -DWITH_OPENMP=OFF -DWITH_LSR_BINDINGS=OFF \
     -DWITH_AVFFT=OFF -DBUILD_TESTS=OFF -DBUILD_EXAMPLES=OFF \
     -DWITH_CR32=ON -DWITH_CR64=ON -DWITH_CR32S=OFF -DWITH_CR64S=OFF \
   && make -j"$(nproc)" && make install)
  cd /work
fi

# ---- r8brain-free-src (header-only + PFFFT-Double NEON static lib) ----
if [ ! -f "$PREFIX/lib/libr8brain.a" ]; then
  cd "$DEPS"
  fetch r8brain-free-src.tar.gz \
        https://github.com/avaneev/r8brain-free-src/archive/refs/heads/master.tar.gz
  unpack r8brain-free-src.tar.gz r8brain-free-src
  rm -rf "$PREFIX/include/r8brain"
  mkdir -p "$PREFIX/include/r8brain"
  cp -a r8brain-free-src/*.h r8brain-free-src/*.inc r8brain-free-src/fft "$PREFIX/include/r8brain/"
  "$CC" -O2 -DNDEBUG -fPIC -Ir8brain-free-src/fft \
    -c r8brain-free-src/fft/pffft_double.c -o r8brain-free-src/pffft_double_arm.o
  "$AR" rcs "$PREFIX/lib/libr8brain.a" r8brain-free-src/pffft_double_arm.o
  "$RANLIB" "$PREFIX/lib/libr8brain.a"
  cd /work
fi

EXTRA_CFLAGS=""
LDFLAGS=""
if [ ! -f "$SYSROOT/usr/include/SDL2/SDL_ttf.h" ]; then
  SDL_HDR_DIR="$(dirname "$(find /opt "$SYSROOT" -name SDL_ttf.h 2>/dev/null | head -n1)")"
  if [ -n "$SDL_HDR_DIR" ] && [ "$SDL_HDR_DIR" != "." ]; then
    EXTRA_CFLAGS="-I$SDL_HDR_DIR"
    echo "Detected extra SDL include: $SDL_HDR_DIR"
  fi
fi

make clean
make -j"$(nproc)" CROSS_COMPILE="$CROSS_COMPILE" SYSROOT="$SYSROOT" PREFIX="$PREFIX" \
     EXTRA_CFLAGS="$EXTRA_CFLAGS" LDFLAGS="$LDFLAGS" kikoeru
BUILD_RC=0

echo "=== Binary inspection ==="
ARCH_INFO="$(file kikoeru 2>/dev/null || true)"
echo "file kikoeru: $ARCH_INFO"
NEEDED_INFO="$($READELF -d kikoeru 2>/dev/null | grep NEEDED || true)"
echo "$NEEDED_INFO"
echo "=== Max GLIBC symbol versions ==="
GLIBC_INFO="$($READELF -V kikoeru 2>/dev/null | grep -oE 'GLIBC_[0-9]+\.[0-9]+' | sort -uV || true)"
echo "$GLIBC_INFO"

echo "=== Packaging dist/Kikoeru ==="
rm -rf /work/dist/Kikoeru
mkdir -p /work/dist/Kikoeru/bin
cp /work/kikoeru /work/dist/Kikoeru/kikoeru
cp /work/pkg/launch.sh /work/dist/Kikoeru/launch.sh
cp /work/pkg/config.json /work/dist/Kikoeru/config.json
cp /work/pkg/config.ini.example /work/dist/Kikoeru/config.ini.example
cp /work/pkg/buttons.ini /work/dist/Kikoeru/buttons.ini
cp /work/pkg/icon.png /work/dist/Kikoeru/icon.png
chmod +x /work/dist/Kikoeru/kikoeru /work/dist/Kikoeru/launch.sh

if [ -f /work/pkg/bin/ffmpeg ]; then
  cp /work/pkg/bin/ffmpeg /work/dist/Kikoeru/bin/ffmpeg
  chmod +x /work/dist/Kikoeru/bin/ffmpeg
  echo "file ffmpeg: $(file /work/dist/Kikoeru/bin/ffmpeg 2>/dev/null || true)"
else
  echo "NOTE: /work/pkg/bin/ffmpeg not found; packaged without bundled ffmpeg"
fi

if command -v gcc >/dev/null 2>&1; then
  echo "=== Building host test_api ==="
  make HOST_CC=gcc test_api
  if [ -f /work/pkg/config.ini ] || [ -n "${KIKOERU_SERVER:-}" ]; then
    set +e
    if [ -f /work/pkg/config.ini ]; then
      ./test_api /work/pkg/config.ini
    else
      ./test_api
    fi
    TEST_RC=$?
    set -e
    echo "test_api exited with code $TEST_RC"
  else
    echo "No /work/pkg/config.ini or KIKOERU_SERVER set; skipping runtime test_api"
  fi
else
  echo "Host gcc not installed in container; skipping host test_api"
fi

if command -v zip >/dev/null 2>&1; then
  (cd /work/dist && rm -f Kikoeru.zip && zip -qr Kikoeru.zip Kikoeru)
  echo "Created /work/dist/Kikoeru.zip"
fi

echo "=== Build finished successfully ==="
