#!/usr/bin/env bash
# Re-creates Drivers/ from ST's official GitHub repositories, using the same
# layout as an STM32CubeMX-generated project.
#
#   Drivers/STM32F7xx_HAL_Driver/{Inc,Src}       <- stm32f7xx_hal_driver
#   Drivers/CMSIS/Device/ST/STM32F7xx/...        <- cmsis_device_f7
#   Drivers/CMSIS/Include                        <- cmsis_core (Core headers only)
#
# Usage:  ./scripts/fetch_drivers.sh        (run from anywhere; needs git)
set -euo pipefail

HAL_TAG="v1.3.4"
DEVICE_TAG="v1.2.11"
CORE_TAG="v5.9.0_20250520"

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DRIVERS="$ROOT/Drivers"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

clone() { # repo tag dest
  git -c advice.detachedHead=false clone --quiet --depth 1 --branch "$2" \
      "https://github.com/STMicroelectronics/$1.git" "$TMP/$3"
}

echo "Fetching stm32f7xx_hal_driver $HAL_TAG, cmsis_device_f7 $DEVICE_TAG, cmsis_core $CORE_TAG"
clone stm32f7xx_hal_driver "$HAL_TAG"    hal
clone cmsis_device_f7      "$DEVICE_TAG" device
clone cmsis_core           "$CORE_TAG"   core

rm -rf "$DRIVERS"
mkdir -p "$DRIVERS/STM32F7xx_HAL_Driver" "$DRIVERS/CMSIS/Device/ST/STM32F7xx" "$DRIVERS/CMSIS"

cp -r "$TMP/hal/Inc" "$TMP/hal/Src" "$DRIVERS/STM32F7xx_HAL_Driver/"
cp "$TMP/hal/LICENSE.md" "$DRIVERS/STM32F7xx_HAL_Driver/" 2>/dev/null || true
# The *_template.c files are examples meant to be copied, not compiled.
# (Inc/stm32f7xx_hal_conf_template.h is kept: it is the reference for
#  Core/Inc/stm32f7xx_hal_conf.h and is never included by the build.)
rm -f "$DRIVERS/STM32F7xx_HAL_Driver/Src/"*_template.c

cp -r "$TMP/device/Include" "$DRIVERS/CMSIS/Device/ST/STM32F7xx/"
mkdir -p "$DRIVERS/CMSIS/Device/ST/STM32F7xx/Source"
cp -r "$TMP/device/Source/Templates" "$DRIVERS/CMSIS/Device/ST/STM32F7xx/Source/"
cp "$TMP/device/LICENSE.md" "$DRIVERS/CMSIS/Device/ST/STM32F7xx/" 2>/dev/null || true

if [ -d "$TMP/core/Core/Include" ]; then
  cp -r "$TMP/core/Core/Include" "$DRIVERS/CMSIS/Include"
else
  cp -r "$TMP/core/Include" "$DRIVERS/CMSIS/Include"
fi
cp "$TMP/core/LICENSE.txt" "$DRIVERS/CMSIS/" 2>/dev/null || true

cat > "$DRIVERS/VERSIONS.txt" <<EOF
stm32f7xx_hal_driver $HAL_TAG  https://github.com/STMicroelectronics/stm32f7xx_hal_driver
cmsis_device_f7      $DEVICE_TAG https://github.com/STMicroelectronics/cmsis_device_f7
cmsis_core           $CORE_TAG https://github.com/STMicroelectronics/cmsis_core
EOF

echo "Done: $DRIVERS"
