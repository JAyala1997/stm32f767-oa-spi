#!/usr/bin/env bash
# Re-creates Middlewares/Third_Party/no-OS/ from Analog Devices' no-OS
# repository, pinned to commit ad9d5b3e40c243f95ffee25f68d94052a331e08c.
#
#   Middlewares/Third_Party/no-OS/drivers/net/oa_tc6/   OPEN Alliance TC6 (OA-SPI) MAC-PHY driver
#   Middlewares/Third_Party/no-OS/drivers/api/          no_os_spi.c (SPI API wrapper)
#   Middlewares/Third_Party/no-OS/util/                 no_os_util.c, no_os_alloc.c, no_os_mutex.c
#   Middlewares/Third_Party/no-OS/include/              the headers they need
#   Middlewares/Third_Party/no-OS/LICENSE_BSD
#   Middlewares/Third_Party/no-OS/VERSION.txt
#
# Only the files this firmware compiles (plus their headers) are kept, in no-OS's
# own directory layout. The platform glue is App/Src/oa_port.c (SPI, udelay) and
# App/Src/rtos_glue.c (mdelay, mutex and alloc backends on FreeRTOS).
#
# Usage:  ./scripts/fetch_noos.sh          (needs git and network access)
set -euo pipefail

NOOS_COMMIT="ad9d5b3e40c243f95ffee25f68d94052a331e08c"
NOOS_URL="https://github.com/analogdevicesinc/no-OS.git"

FILES=(
  drivers/net/oa_tc6/oa_tc6.c
  drivers/net/oa_tc6/oa_tc6.h
  drivers/api/no_os_spi.c
  util/no_os_util.c
  util/no_os_alloc.c
  util/no_os_mutex.c
  include/no_os_spi.h
  include/no_os_util.h
  include/no_os_mutex.h
  include/no_os_alloc.h
  include/no_os_delay.h
  include/no_os_error.h
)

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DEST="$ROOT/Middlewares/Third_Party/no-OS"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

echo "Fetching no-OS $NOOS_COMMIT from $NOOS_URL"
git -C "$TMP" init --quiet no-OS
git -C "$TMP/no-OS" remote add origin "$NOOS_URL"
git -C "$TMP/no-OS" fetch --quiet --depth 1 origin "$NOOS_COMMIT"
git -C "$TMP/no-OS" -c advice.detachedHead=false checkout --quiet FETCH_HEAD
HEAD="$(git -C "$TMP/no-OS" rev-parse HEAD)"
if [ "$HEAD" != "$NOOS_COMMIT" ]; then
  echo "ERROR: checked out $HEAD, expected $NOOS_COMMIT" >&2
  exit 1
fi

rm -rf "$DEST"
mkdir -p "$DEST"
for f in "${FILES[@]}"; do
  mkdir -p "$DEST/$(dirname "$f")"
  cp "$TMP/no-OS/$f" "$DEST/$f"
done
cp "$TMP/no-OS/LICENSE_BSD" "$DEST/LICENSE_BSD"

{
  echo "no-OS  $NOOS_URL"
  echo "commit $NOOS_COMMIT"
  echo "files  ${#FILES[@]} files, in no-OS's own layout, + LICENSE_BSD:"
  for f in "${FILES[@]}"; do
    echo "  $f"
  done
  echo "fetched by scripts/fetch_noos.sh; do not edit these files, re-run the script instead."
} > "$DEST/VERSION.txt"

echo "Done: $DEST ($HEAD)"
