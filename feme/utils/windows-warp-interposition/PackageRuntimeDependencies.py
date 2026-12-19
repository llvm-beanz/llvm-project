#!/usr/bin/env python3
# Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
# See https://llvm.org/LICENSE.txt for license information.
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
"""Copy or verify the non-system DLL closure of packaged FeMe WARP images.

The driver loads its runtime with LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR |
LOAD_LIBRARY_SEARCH_SYSTEM32, so every import that is not an API set or a
System32 DLL must sit beside the packaged image. LLVM may link zlib, zstd,
libxml2 and similar libraries either statically or as DLLs depending on the
LLVM build configuration; this script makes the package independent of that.
"""

import argparse
import os
import shutil
import struct
import sys

IMPORT_DIRECTORY = 1
DELAY_IMPORT_DIRECTORY = 13


def read_imports(path):
    with open(path, "rb") as f:
        data = f.read()

    def fail(message):
        raise ValueError(f"{path}: {message}")

    if len(data) < 0x40 or data[:2] != b"MZ":
        fail("not a PE image")
    (pe,) = struct.unpack_from("<I", data, 0x3C)
    if pe + 24 > len(data) or data[pe : pe + 4] != b"PE\0\0":
        fail("invalid PE signature")
    sections, optional_size = struct.unpack_from("<H12xH", data, pe + 6)
    optional = pe + 24
    (magic,) = struct.unpack_from("<H", data, optional)
    if magic == 0x20B:
        directories = optional + 112
    elif magic == 0x10B:
        directories = optional + 96
    else:
        fail("unknown optional header")
    (count,) = struct.unpack_from("<I", data, directories - 4)
    section_table = optional + optional_size
    ranges = []
    for i in range(sections):
        entry = section_table + 40 * i
        size, rva, raw_size, raw = struct.unpack_from("<IIII", data, entry + 8)
        ranges.append((rva, max(size, raw_size), raw, raw_size))

    def offset(rva):
        for start, size, raw, raw_size in ranges:
            if start <= rva < start + size and rva - start < raw_size:
                return raw + rva - start
        fail(f"RVA {rva:#x} is outside the image sections")

    def name_at(rva):
        start = offset(rva)
        end = data.find(b"\0", start)
        if end < 0:
            fail("unterminated import name")
        return data[start:end].decode("ascii")

    names = []
    for index, stride, name_field in (
        (IMPORT_DIRECTORY, 20, 12),
        (DELAY_IMPORT_DIRECTORY, 32, 4),
    ):
        if index >= count:
            continue
        rva, size = struct.unpack_from("<II", data, directories + 8 * index)
        if not rva:
            continue
        cursor = offset(rva)
        while cursor + stride <= len(data):
            (name,) = struct.unpack_from("<I", data, cursor + name_field)
            if not name:
                break
            names.append(name_at(name))
            cursor += stride
    return names


def is_api_set(name):
    lower = name.lower()
    return lower.startswith("api-ms-") or lower.startswith("ext-ms-")


def find(directory, name):
    path = os.path.join(directory, name)
    return path if os.path.isfile(path) else None


def same_file_contents(a, b):
    sa, sb = os.stat(a), os.stat(b)
    return sa.st_size == sb.st_size and int(sa.st_mtime) == int(sb.st_mtime)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--package", required=True, help="package directory")
    parser.add_argument(
        "--source",
        action="append",
        default=[],
        help="directory providing dependencies to copy (omit to only verify)",
    )
    parser.add_argument("images", nargs="+", help="packaged image file names")
    args = parser.parse_args()

    system = os.path.join(os.environ.get("SystemRoot", r"C:\Windows"), "System32")
    pending = list(args.images)
    seen = set()
    copied = []
    while pending:
        name = pending.pop()
        if name.lower() in seen:
            continue
        seen.add(name.lower())
        path = find(args.package, name)
        if name not in args.images:
            for source in args.source:
                candidate = find(source, name)
                if not candidate:
                    continue
                if not path or not same_file_contents(candidate, path):
                    path = os.path.join(args.package, name)
                    shutil.copy2(candidate, path)
                    copied.append(name)
                break
        if not path:
            print(f"error: {name} is not in package {args.package}", file=sys.stderr)
            return 1
        for dependency in read_imports(path):
            if dependency.lower() in seen or is_api_set(dependency):
                continue
            # Restricted search consults the package directory before System32.
            if find(args.package, dependency) or not find(system, dependency):
                pending.append(dependency)
    for name in copied:
        print(f"packaged runtime dependency {name}")
    print(f"package runtime closure: {len(seen)} images resolved")
    return 0


if __name__ == "__main__":
    sys.exit(main())
