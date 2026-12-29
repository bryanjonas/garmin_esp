#!/bin/sh
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
IMAGE=${GARMIN_ESP_IDF_IMAGE:-garmin-esp-idf:5.4.1}
BUILD_DIR=build-devkitc1
DIST_DIR=dist

mkdir -p "$ROOT/$BUILD_DIR" "$ROOT/$DIST_DIR"

docker build -t "$IMAGE" -f "$ROOT/Dockerfile" "$ROOT"
docker run --rm \
    --user "$(id -u):$(id -g)" \
    --env HOME=/tmp \
    --env IDF_PATH=/opt/esp/idf \
    --volume "$ROOT:/workspace" \
    --workdir /workspace \
    "$IMAGE" \
    sh -c '
        set -eu
        mkdir -p /tmp/garmin-esp-source
        tar -C /workspace \
            --exclude=.git --exclude=.local --exclude=.env --exclude=".env.*" \
            --exclude=sdkconfig --exclude=sdkconfig.old \
            --exclude=build --exclude="build-*" --exclude=dist \
            --exclude=managed_components --exclude=__pycache__ \
            -cf - . | tar -C /tmp/garmin-esp-source -xf -
        cd /tmp/garmin-esp-source
        if [ ! -f /workspace/build-devkitc1/sdkconfig ]; then
            idf.py -B /workspace/build-devkitc1 \
                -D SDKCONFIG=/workspace/build-devkitc1/sdkconfig set-target esp32s3
        fi
        idf.py -B /workspace/build-devkitc1 \
            -D SDKCONFIG=/workspace/build-devkitc1/sdkconfig build
        python -m esptool --chip esp32s3 merge_bin \
            -o /workspace/dist/garmin_esp-esp32s3-devkitc1-n16r8-merged.bin \
            --flash_mode dio --flash_size 16MB --flash_freq 40m \
            0x0 /workspace/build-devkitc1/bootloader/bootloader.bin \
            0x8000 /workspace/build-devkitc1/partition_table/partition-table.bin \
            0x10000 /workspace/build-devkitc1/garmin_esp.bin
        cp /workspace/build-devkitc1/garmin_esp.bin /workspace/dist/garmin_esp-esp32s3-devkitc1-n16r8-app.bin
        cp /workspace/build-devkitc1/partition_table/partition-table.bin /workspace/dist/garmin_esp-esp32s3-devkitc1-n16r8-partition-table.bin
        cp /workspace/build-devkitc1/bootloader/bootloader.bin /workspace/dist/garmin_esp-esp32s3-devkitc1-n16r8-bootloader.bin
        cd /workspace/dist
        sha256sum garmin_esp-esp32s3-devkitc1-n16r8-*.bin > SHA256SUMS-esp32s3-devkitc1-n16r8
    '

printf 'Build complete. Flash with:\n'
printf '  esptool.py --chip esp32s3 write_flash 0x0 %s\n' \
    "$ROOT/$DIST_DIR/garmin_esp-esp32s3-devkitc1-n16r8-merged.bin"
