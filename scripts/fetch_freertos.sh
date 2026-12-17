#!/usr/bin/env bash
# Re-creates Middlewares/Third_Party/FreeRTOS/ from the FreeRTOS-Kernel
# repository, pinned to tag V11.1.0 (commit dbf70559b27d39c1fdb68dfb9a32140b6a6777a0).
#
#   Middlewares/Third_Party/FreeRTOS/*.c                       kernel sources (tasks, queue, list, timers,
#                                                              event_groups, stream_buffer)
#   Middlewares/Third_Party/FreeRTOS/include/                  the whole kernel include/ directory
#   Middlewares/Third_Party/FreeRTOS/portable/GCC/ARM_CM7/r0p1/ Cortex-M7 port (port.c, portmacro.h, ...)
#   Middlewares/Third_Party/FreeRTOS/portable/MemMang/heap_4.c  heap implementation
#   Middlewares/Third_Party/FreeRTOS/LICENSE.md
#   Middlewares/Third_Party/FreeRTOS/VERSION.txt
#
# Only the files this firmware compiles (plus their headers) are kept, in the
# kernel's own directory layout. FreeRTOSConfig.h is provided by the application.
#
# Usage:  ./scripts/fetch_freertos.sh      (needs git and network access)
set -euo pipefail

FREERTOS_TAG="V11.1.0"
FREERTOS_COMMIT="dbf70559b27d39c1fdb68dfb9a32140b6a6777a0"
FREERTOS_URL="https://github.com/FreeRTOS/FreeRTOS-Kernel.git"

# Single files; the directories in DIRS are copied whole.
FILES=(
  tasks.c
  queue.c
  list.c
  timers.c
  event_groups.c
  stream_buffer.c
  portable/MemMang/heap_4.c
)
DIRS=(
  include
  portable/GCC/ARM_CM7/r0p1
)

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DEST="$ROOT/Middlewares/Third_Party/FreeRTOS"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

echo "Fetching FreeRTOS-Kernel $FREERTOS_TAG from $FREERTOS_URL"
git -c advice.detachedHead=false clone --quiet --depth 1 --branch "$FREERTOS_TAG" \
  "$FREERTOS_URL" "$TMP/FreeRTOS-Kernel"
HEAD="$(git -C "$TMP/FreeRTOS-Kernel" rev-parse HEAD)"
if [ "$HEAD" != "$FREERTOS_COMMIT" ]; then
  echo "ERROR: tag $FREERTOS_TAG is $HEAD, expected $FREERTOS_COMMIT" >&2
  exit 1
fi

rm -rf "$DEST"
mkdir -p "$DEST"
for f in "${FILES[@]}"; do
  mkdir -p "$DEST/$(dirname "$f")"
  cp "$TMP/FreeRTOS-Kernel/$f" "$DEST/$f"
done
for d in "${DIRS[@]}"; do
  mkdir -p "$DEST/$(dirname "$d")"
  cp -R "$TMP/FreeRTOS-Kernel/$d" "$DEST/$d"
done
cp "$TMP/FreeRTOS-Kernel/LICENSE.md" "$DEST/LICENSE.md"

COPIED=()
while IFS= read -r f; do
  COPIED+=("$f")
done < <(cd "$DEST" && find . -type f ! -name LICENSE.md | sed 's|^\./||' | LC_ALL=C sort)

{
  echo "FreeRTOS-Kernel  $FREERTOS_URL"
  echo "tag    $FREERTOS_TAG"
  echo "commit $FREERTOS_COMMIT"
  echo "Port: GCC/ARM_CM7/r0p1 (safe on all Cortex-M7 revisions; STM32F767). Heap: heap_4."
  echo "files  ${#COPIED[@]} files, in the kernel's own layout, + LICENSE.md:"
  for f in "${COPIED[@]}"; do
    echo "  $f"
  done
  echo "fetched by scripts/fetch_freertos.sh; do not edit these files, re-run the script instead."
} > "$DEST/VERSION.txt"

echo "Done: $DEST ($HEAD)"
