#!/bin/sh
# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

set -eu

repo_dir=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
build_dir=${PCSX_BUILD_DIR:-"$repo_dir/build-espemu"}
firmware="$build_dir/merged-binary.bin"

build_required() {
    printf 'Missing or stale firmware. Run: idf.py -B "%s" build merge-bin\n' "$build_dir" >&2
    exit 1
}

if [ ! -f "$firmware" ]; then
    build_required
fi
for input in pcsx_esp32.bin bootloader/bootloader.bin partition_table/partition-table.bin; do
    if [ ! -f "$build_dir/$input" ] || [ "$build_dir/$input" -nt "$firmware" ]; then
        build_required
    fi
done

exec esp-emu --chip esp32p4 \
    --firmware "$firmware" \
    --psram-size 32M --net user "$@"
