# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later
"""Console baud rate and deflated data for the P4 Nano serial tools."""

import json
import os
from pathlib import Path
import zlib

# CONFIG_ESP_CONSOLE_UART_BAUDRATE in sdkconfig.p4_nano.defaults. Older builds
# use 115200: pass --baud or --build, or set PCSX_P4_BAUD.
DEFAULT_BAUD = 2000000
ENVIRONMENT = "PCSX_P4_BAUD"


def build_baud(build):
    """The console baud rate in a build directory's config/sdkconfig.json."""
    path = Path(build) / "config" / "sdkconfig.json"
    try:
        baud = json.loads(path.read_text())["ESP_CONSOLE_UART_BAUDRATE"]
    except (OSError, ValueError, KeyError) as error:
        raise ValueError(f"No console baud rate in {path}: {error}") from None
    if not isinstance(baud, int) or baud <= 0:
        raise ValueError(f"Invalid console baud rate in {path}: {baud!r}")
    return baud


def add_arguments(parser):
    group = parser.add_mutually_exclusive_group()
    group.add_argument("--baud", type=int,
                       help=f"console baud rate (default: ${ENVIRONMENT} or {DEFAULT_BAUD})")
    group.add_argument("--build", type=Path,
                       help="read the console baud rate from this build directory")


def baud(args, environ=os.environ):
    """--baud, else the --build configuration, else the environment, else the default."""
    if args.baud is not None:
        value = args.baud
    elif args.build is not None:
        value = build_baud(args.build)
    elif environ.get(ENVIRONMENT):
        try:
            value = int(environ[ENVIRONMENT])
        except ValueError:
            raise ValueError(f"{ENVIRONMENT} is not a number") from None
    else:
        value = DEFAULT_BAUD
    if value <= 0:
        raise ValueError("The baud rate must be positive")
    return value


def inflate(data, size):
    """The raw deflate stream data, which must give exactly size bytes;
    None if it does not."""
    stream = zlib.decompressobj(-15)
    try:
        out = stream.decompress(data, size + 1)
    except zlib.error:
        return None
    if len(out) != size or not stream.eof or stream.unused_data or stream.unconsumed_tail:
        return None
    return out
