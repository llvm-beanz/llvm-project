# Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
# See https://llvm.org/LICENSE.txt for license information.
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

import argparse
import subprocess
import sys


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--required", action="append", required=True)
    parser.add_argument("--forbidden", action="append", default=[])
    parser.add_argument("command", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    if not args.command:
        parser.error("a probe command is required")
    result = subprocess.run(
        args.command,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        check=False,
    )
    sys.stdout.write(result.stdout)
    sys.stdout.flush()
    if result.returncode:
        return result.returncode
    missing = [text for text in args.required if text not in result.stdout]
    if missing:
        for text in missing:
            print(f"Required probe output missing: {text}", file=sys.stderr)
        return 1
    present = [text for text in args.forbidden if text in result.stdout]
    if present:
        for text in present:
            print(f"Forbidden probe output present: {text}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
