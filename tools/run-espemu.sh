#!/bin/sh
# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

set -eu

repo_dir=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
build_dir=${PCSX_BUILD_DIR:-"$repo_dir/build-espemu"}

if [ ! -f "$build_dir/merged-binary.bin" ]; then
    printf 'Build the firmware with idf.py -B build-espemu build merge-bin first.\n' >&2
    exit 1
fi

exec esp-emu --chip esp32p4 \
    --firmware "$build_dir/merged-binary.bin" \
    --psram-size 32M --net user "$@"
