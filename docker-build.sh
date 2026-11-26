#!/bin/bash
set -euo pipefail
cd /work

STATUS_FILE="/work/build_status.json"
rm -f "$STATUS_FILE"

BUILD_RC=1
TEST_RC=-1
ARCH_INFO=""
NEEDED_INFO=""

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
  "needed": "$(printf '%s' "$NEEDED_INFO" | tr '\n' ' ' | tr '"' "'")"
}
EOF
}
trap finish EXIT

CROSS_COMPILE="${CROSS_COMPILE:-$(ls /opt/*/bin/*-gcc 2>/dev/null | head -n1 | sed 's/gcc$//')}"
[ -n "$CROSS_COMPILE" ] || { echo "ERROR: No aarch64 cross compiler found in /opt"; exit 1; }
CC="${CROSS_COMPILE}gcc"
READELF="${CROSS_COMPILE}readelf"
SYSROOT="$($CC -print-sysroot)"
echo "Using CC=$CC"
echo "Using SYSROOT=$SYSROOT"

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
make CROSS_COMPILE="$CROSS_COMPILE" SYSROOT="$SYSROOT" EXTRA_CFLAGS="$EXTRA_CFLAGS" LDFLAGS="$LDFLAGS" kikoeru
BUILD_RC=0

echo "=== Binary inspection ==="
ARCH_INFO="$(file kikoeru 2>/dev/null || true)"
echo "file kikoeru: $ARCH_INFO"
NEEDED_INFO="$($READELF -d kikoeru 2>/dev/null | grep NEEDED || true)"
echo "$NEEDED_INFO"
echo "=== Max GLIBC symbol versions ==="
$READELF -V kikoeru 2>/dev/null | grep -E 'GLIBC_[0-9]+\.[0-9]+' | sort -u || true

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
