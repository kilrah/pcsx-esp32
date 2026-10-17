# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later
"""Copies screenshots to a timeline folder with an index of their hashes."""

import datetime
import hashlib
import os
from pathlib import Path
import re
import shutil

# The timeline folder; outside the repository's tracked files.
ENVIRONMENT = "PCSX_SHOT_ARCHIVE"


def add_arguments(parser):
    parser.add_argument("--tag", help="also copy the picture to the timeline folder as "
                        "YYYYMMDD-HHMMSS-TAG.png")
    parser.add_argument("--archive", type=Path,
                        help=f"timeline folder (default: ${ENVIRONMENT})")


def folder(args, environ=os.environ):
    """The timeline folder for --tag, or None without a tag."""
    if not args.tag:
        return None
    path = args.archive or (Path(environ[ENVIRONMENT]) if environ.get(ENVIRONMENT) else None)
    if path is None:
        raise ValueError(f"--tag needs --archive or ${ENVIRONMENT}")
    if not path.is_dir():
        raise ValueError(f"No timeline folder {path}")
    return path


def clean_tag(tag):
    """Lowercase ASCII words joined by hyphens, at most 48 characters."""
    tag = re.sub(r"[^a-z0-9]+", "-", tag.lower()).strip("-")[:48].strip("-")
    if not tag:
        raise ValueError("The tag has no letters or digits")
    return tag


def archive(png, tag, path, now=None):
    """Copies png unless index.tsv already lists its bytes. Returns the new
    name, or None for a duplicate."""
    png = Path(png)
    digest = hashlib.sha256(png.read_bytes()).hexdigest()[:16]
    index = path / "index.tsv"
    lines = index.read_text().splitlines() if index.exists() else []
    if any(line.split("\t")[1:2] == [digest] for line in lines):
        return None
    stamp = (now or datetime.datetime.now()).strftime("%Y%m%d-%H%M%S")
    name = f"{stamp}-{clean_tag(tag)}.png"
    n = 2
    while (path / name).exists():
        name = f"{stamp}-{clean_tag(tag)}-{n}.png"
        n += 1
    shutil.copy2(png, path / name)
    with open(index, "a", encoding="utf-8") as file:
        file.write(f"{name}\t{digest}\t{png.resolve()}\n")
    return name
