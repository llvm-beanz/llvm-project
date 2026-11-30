#!/usr/bin/env python3
# Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
# See https://llvm.org/LICENSE.txt for license information.
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

"""Configure, build, and run Vulkan CTS against a build-tree FeMe ICD."""

import argparse
import ctypes.util
import json
import math
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import vk_cts_reconcile as reconcile


LLVM_ROOT = Path(__file__).resolve().parents[3]
CPU_TYPES = {
    "x86": "DE_CPU_X86",
    "x86_64": "DE_CPU_X86_64",
    "arm": "DE_CPU_ARM",
    "arm64": "DE_CPU_ARM_64",
}


def absolute(value):
    return Path(value).expanduser().resolve()


def native_arch():
    machine = platform.machine().lower()
    aliases = {
        "amd64": "x86_64",
        "x64": "x86_64",
        "aarch64": "arm64",
        "i386": "x86",
        "i686": "x86",
        "armv7l": "arm",
        "armv8l": "arm",
    }
    arch = aliases.get(machine, machine)
    if arch not in CPU_TYPES:
        raise ValueError(f"Unknown host architecture {machine!r}; use --arch.")
    return arch


def checked_file(path):
    if not path.is_file():
        raise ValueError(f"Required file not found: {path}")
    return path


def execute(command, **kwargs):
    command = [str(arg) for arg in command]
    print("+ " + subprocess.list2cmdline(command), flush=True)
    subprocess.run(command, check=True, **kwargs)


def find_manifest(build_dir, explicit):
    if explicit:
        return checked_file(absolute(explicit))
    if build_dir:
        builds = [absolute(build_dir)]
    else:
        builds = [LLVM_ROOT / "build-rel", LLVM_ROOT / "build"]
    for build in builds:
        manifest = build / "tools/feme/tools/feme-vulkan/feme_icd.json"
        if manifest.is_file():
            return manifest
    raise ValueError(
        "FeMe manifest not found. Build feme_vulkan, then specify "
        "--feme-build-dir or --icd-manifest."
    )


def validate_manifest(manifest):
    with checked_file(manifest).open(encoding="utf-8") as stream:
        data = json.load(stream)
    icd = data.get("ICD") if isinstance(data, dict) else None
    library = icd.get("library_path") if isinstance(icd, dict) else None
    if not isinstance(library, str) or not library:
        raise ValueError(f"Missing ICD.library_path in {manifest}")
    # FeMe's generated manifests use absolute paths; relative paths with
    # directory components are resolved relative to the manifest by the loader.
    path = Path(library)
    if path.is_absolute():
        checked_file(path)
    elif "/" in library or "\\" in library:
        checked_file(manifest.parent / path)


def find_loader(explicit):
    if explicit:
        return str(checked_file(absolute(explicit)))
    system = platform.system()
    names = {
        "Windows": "vulkan-1.dll",
        "Darwin": "libvulkan.dylib",
        "Linux": "libvulkan.so.1",
    }
    if system not in names:
        raise ValueError(f"Unsupported operating system: {system}")
    sdk = os.environ.get("VULKAN_SDK")
    if sdk:
        root = absolute(sdk)
        # Windows SDK Bin libraries may not match the process architecture.
        # Use the system loader there instead.
        if system != "Windows":
            for directory in (root / "lib", root / "macOS/lib"):
                candidate = directory / names[system]
                if candidate.is_file():
                    return str(candidate)
    found = ctypes.util.find_library("vulkan-1" if system == "Windows" else "vulkan")
    if found:
        return found
    if system == "Darwin":
        raise ValueError(
            "Vulkan loader not found. Set VULKAN_SDK or use --loader "
            "/path/to/libvulkan.dylib (not the FeMe ICD)."
        )
    return names[system]


def configure_command(args, cts_dir, build_dir):
    system = platform.system()
    if system not in ("Linux", "Darwin", "Windows"):
        raise ValueError(f"Unsupported operating system: {system}")
    arch = args.arch or native_arch()
    command = [
        "cmake",
        "-S",
        cts_dir,
        "-B",
        build_dir,
        f"-DCMAKE_BUILD_TYPE={args.build_config}",
        f"-DDE_CPU={CPU_TYPES[arch]}",
        f"-DDEQP_TARGET={'osx' if system == 'Darwin' else 'default'}",
        "-DDEQP_DISABLE_VK_VIDEO_TESTS=ON",
        "-DSELECTED_BUILD_TARGETS=deqp-vk",
        "-DCMAKE_DISABLE_PRECOMPILE_HEADERS=ON",
        "-DCMAKE_DISABLE_FIND_PACKAGE_PNG=ON",
    ]
    generator = args.generator
    # Reuse an existing build's generator; never switch it implicitly.
    if not generator and not (build_dir / "CMakeCache.txt").exists():
        if shutil.which("ninja"):
            generator = "Ninja"
    if generator:
        command.extend(["-G", generator])
    if system == "Darwin":
        apple_arch = {"x86_64": "x86_64", "arm64": "arm64"}.get(arch)
        if not apple_arch:
            raise ValueError("macOS CTS requires --arch arm64 or x86_64.")
        command.append(f"-DCMAKE_OSX_ARCHITECTURES={apple_arch}")
    elif system == "Windows" and generator and generator.startswith("Visual Studio"):
        command.extend(
            [
                "-A",
                {
                    "x86": "Win32",
                    "x86_64": "x64",
                    "arm": "ARM",
                    "arm64": "ARM64",
                }[arch],
            ]
        )
    command.extend(args.cmake_arg)
    return command


def build(config, jobs):
    execute(
        [
            "cmake",
            "--build",
            config["build_dir"],
            "--config",
            config["build_config"],
            "--target",
            "deqp-vk",
            "--parallel",
            jobs,
        ]
    )


def configure(args):
    cts_dir = absolute(args.cts_dir)
    checked_file(cts_dir / "CMakeLists.txt")
    checked_file(cts_dir / "external/vulkancts/modules/vulkan/CMakeLists.txt")
    build_dir = absolute(args.build_dir) if args.build_dir else cts_dir / "build"
    manifest = find_manifest(args.feme_build_dir, args.icd_manifest)
    validate_manifest(manifest)
    loader = find_loader(args.loader)
    command = configure_command(args, cts_dir, build_dir)
    if args.fetch_deps:
        execute([sys.executable, cts_dir / "external/fetch_sources.py"], cwd=cts_dir)
    execute(command)
    config = {
        "cts_dir": str(cts_dir),
        "build_dir": str(build_dir),
        "build_config": args.build_config,
        "icd_manifest": str(manifest),
        "loader": loader,
        "run_dir": str(
            absolute(args.run_dir) if args.run_dir else cts_dir / "run/feme"
        ),
    }
    if not args.configure_only:
        build(config, args.jobs)
    args.config.parent.mkdir(parents=True, exist_ok=True)
    args.config.write_text(json.dumps(config, indent=2) + "\n", encoding="utf-8")
    print(f"Configuration saved to {args.config}")


def load_config(path):
    if not path.is_file():
        raise ValueError(f"No configuration at {path}. Run 'cts.py configure' first.")
    data = json.loads(path.read_text(encoding="utf-8"))
    if not isinstance(data, dict):
        raise ValueError(f"Expected a configuration object in {path}; reconfigure CTS.")
    for key in (
        "cts_dir",
        "build_dir",
        "build_config",
        "icd_manifest",
        "loader",
        "run_dir",
    ):
        if not isinstance(data.get(key), str) or not data[key]:
            raise ValueError(f"Invalid or missing {key!r} in {path}; reconfigure CTS.")
    return data


def runtime(config):
    module = Path(config["build_dir"]) / "external/vulkancts/modules/vulkan"
    name = "deqp-vk.exe" if platform.system() == "Windows" else "deqp-vk"
    candidates = [module / config["build_config"] / name, module / name]
    executable = next((path for path in candidates if path.is_file()), None)
    if executable is None:
        raise ValueError(f"deqp-vk not found under {module}; run 'cts.py build'.")
    manifest = Path(config["icd_manifest"])
    validate_manifest(manifest)
    env = os.environ.copy()
    env["VK_DRIVER_FILES"] = str(manifest)
    env["VK_ICD_FILENAMES"] = str(manifest)
    env.setdefault("FEME_VULKAN_SAFETY_NET_TIMEOUT_MS", "30000")
    # Assets are copied to the module directory, even with multi-config builds.
    return executable, module, env


def enumerate_cases(args, executable, module, env, loader, output):
    command = [
        executable,
        f"--deqp-vk-library-path={loader}",
        "--deqp-runmode=txt-caselist",
        f"--deqp-caselist-export-file={output / '${packageName}-cases.txt'}",
        f"--deqp-log-filename={output / 'enumeration.qpa'}",
    ]
    if not args.all:
        command.append("--deqp-case=" + ",".join(args.case or ["dEQP-VK.api.smoke.*"]))
    print("Enumerating selected CTS cases...", flush=True)
    with (output / "enumeration.log").open("w", encoding="utf-8") as log:
        execute(
            command + args.cts_arg,
            cwd=module,
            env=env,
            stdout=log,
            stderr=subprocess.STDOUT,
            timeout=args.batch_timeout,
        )
    cases = []
    for path in sorted(output.glob("*-cases.txt")):
        with path.open(encoding="utf-8") as stream:
            cases.extend(
                line[len("TEST: ") :].strip()
                for line in stream
                if line.startswith("TEST: ")
            )
    return cases


def validate_run_args(args):
    reserved = {
        "-n",
        "-f",
        "--deqp-case",
        "--deqp-caselist",
        "--deqp-caselist-file",
        "--deqp-caselist-resource",
        "--deqp-stdin-caselist",
        "--deqp-runmode",
        "--deqp-caselist-export-file",
        "--deqp-log-filename",
    }
    for arg in args.cts_arg:
        if arg.split("=", 1)[0] in reserved:
            raise ValueError(
                f"{arg}: use CTS runner selectors, not --cts-arg, "
                "to control case selection and result files."
            )


def run(args, config):
    validate_run_args(args)
    executable, module, env = runtime(config)
    cases = (
        reconcile.read_case_list(checked_file(absolute(args.case_list)))
        if args.case_list
        else None
    )
    root = Path(config["run_dir"])
    root.mkdir(parents=True, exist_ok=True)
    output = Path(tempfile.mkdtemp(prefix="run-", dir=root))
    print(f"CTS results: {output}", flush=True)
    if cases is None:
        cases = enumerate_cases(args, executable, module, env, config["loader"], output)
    if not cases:
        raise ValueError(f"No CTS cases selected; see {output}")
    if len(cases) != len(set(cases)):
        raise ValueError("Selected case list contains duplicate case names.")
    case_list = output / "cases.txt"
    case_list.write_text("".join(case + "\n" for case in cases), encoding="utf-8")
    print(f"Running {len(cases)} cases with {args.workers} workers.", flush=True)
    command = [
        sys.executable,
        Path(__file__).resolve().parents[1] / "run_vulkan_cts.py",
        "--deqp-vk",
        executable,
        "--case-list",
        case_list,
        "--cwd",
        module,
        "--output-dir",
        output,
        "--workers",
        args.workers,
        "--batch-size",
        args.batch_size,
        "--recovery-batch-sizes",
        args.recovery_batch_sizes,
        "--batch-timeout",
        args.batch_timeout,
        "--final-timeout",
        args.final_timeout,
        "--write-verified-failures",
        output / "verified-failures.txt",
        "--fail-on-error",
        f"--deqp-vk-arg=--deqp-vk-library-path={config['loader']}",
    ]
    command.extend(f"--deqp-vk-arg={arg}" for arg in args.cts_arg)
    report = output / "report.txt"
    try:
        execute(command, env=env)
    finally:
        if report.is_file():
            print(f"CTS report: {report}", flush=True)
            with report.open(encoding="utf-8") as stream:
                for line in stream:
                    if line.startswith(
                        (
                            "Unrun case names:",
                            "Changed case names:",
                            "Unexpected failure names:",
                            "Flaky (",
                        )
                    ):
                        break
                    print(line, end="")
    checked_file(report)


def positive_int(value):
    number = int(value)
    if number < 1:
        raise argparse.ArgumentTypeError("must be a positive integer")
    return number


def positive_seconds(value):
    number = float(value)
    if not math.isfinite(number) or number <= 0:
        raise argparse.ArgumentTypeError("must be a finite, positive number of seconds")
    return number


def recovery_sizes(value):
    try:
        sizes = [int(size) for size in value.split(",")]
    except ValueError:
        raise argparse.ArgumentTypeError("expected comma-separated batch sizes")
    if (
        not sizes
        or sizes[-1] != 1
        or any(left <= right for left, right in zip(sizes, sizes[1:]))
    ):
        raise argparse.ArgumentTypeError(
            "recovery sizes must decrease strictly and end with 1"
        )
    return ",".join(str(size) for size in sizes)


def parser():
    cpus = os.cpu_count() or 1
    result = argparse.ArgumentParser(description=__doc__)
    result.add_argument(
        "--config",
        type=absolute,
        default=Path.cwd() / ".feme-cts.json",
        help="saved configuration (default: .feme-cts.json in the current directory)",
    )
    commands = result.add_subparsers(dest="command", required=True)
    setup = commands.add_parser(
        "configure", help="configure and build CTS, then save paths"
    )
    setup.add_argument(
        "--cts-dir",
        default=str(LLVM_ROOT.parent / "VK-GL-CTS"),
        help="CTS source checkout (default: sibling VK-GL-CTS)",
    )
    setup.add_argument("--build-dir", help="CTS build directory (default: CTS/build)")
    setup.add_argument(
        "--feme-build-dir",
        help="LLVM build containing feme_vulkan (default: discover build-rel/ or build/)",
    )
    setup.add_argument(
        "--icd-manifest",
        help="FeMe ICD manifest (default: generated manifest in the LLVM build)",
    )
    setup.add_argument(
        "--loader",
        help="Vulkan loader library, not the ICD (default: SDK/system discovery)",
    )
    setup.add_argument("--run-dir", help="results root (default: CTS/run/feme)")
    setup.add_argument(
        "--arch", choices=CPU_TYPES, help="target CPU (default: host CPU)"
    )
    setup.add_argument(
        "-G",
        "--generator",
        help="CMake generator (default: existing build, Ninja, then CMake's default)",
    )
    setup.add_argument(
        "--build-config",
        default="Release",
        help="CMake configuration (default: %(default)s)",
    )
    setup.add_argument(
        "--cmake-arg",
        action="append",
        default=[],
        metavar="ARG",
        help="extra CMake argument (default: none); repeat using --cmake-arg=-DNAME=VALUE",
    )
    setup.add_argument(
        "--fetch-deps",
        action="store_true",
        help="fetch CTS's pinned dependencies (default: use existing dependencies)",
    )
    setup.add_argument(
        "--configure-only",
        action="store_true",
        help="skip the build step (default: configure and build)",
    )
    setup.add_argument(
        "-j",
        "--jobs",
        type=positive_int,
        default=cpus,
        help="build jobs (default: logical CPU count, %(default)s)",
    )
    compile_parser = commands.add_parser(
        "build", help="rebuild CTS using saved configuration"
    )
    compile_parser.add_argument(
        "-j",
        "--jobs",
        type=positive_int,
        default=cpus,
        help="build jobs (default: logical CPU count, %(default)s)",
    )
    launch = commands.add_parser(
        "run", help="run CTS (default: API/graphics smoke group)"
    )
    selection = launch.add_mutually_exclusive_group()
    selection.add_argument(
        "--case",
        action="append",
        metavar="PATTERN",
        help="case or quoted wildcard group (default: dEQP-VK.api.smoke.*); repeat to combine",
    )
    selection.add_argument(
        "--case-list",
        help="text file of bare case names (default: enumerate selected cases)",
    )
    selection.add_argument(
        "--all",
        action="store_true",
        help="run the entire suite, potentially days (default: smoke tests only)",
    )
    launch.add_argument(
        "--cts-arg",
        action="append",
        default=[],
        metavar="ARG",
        help="extra CTS argument (default: none); repeat using --cts-arg=--deqp-option=value",
    )
    launch.add_argument(
        "-j",
        "--workers",
        type=positive_int,
        default=cpus,
        help="concurrent batches (default: logical CPU count, %(default)s); verification is serial",
    )
    launch.add_argument(
        "--batch-size",
        type=positive_int,
        default=1800,
        help="cases per initial batch (default: 1800)",
    )
    launch.add_argument(
        "--recovery-batch-sizes",
        type=recovery_sizes,
        default="200,20,1",
        help="decreasing retry batch sizes ending in 1 (default: 200,20,1)",
    )
    launch.add_argument(
        "--batch-timeout",
        type=positive_seconds,
        default=7200,
        help="enumeration/initial/multi-case process timeout in seconds (default: 7200)",
    )
    launch.add_argument(
        "--final-timeout",
        type=positive_seconds,
        default=600,
        help="single-case recovery/verification timeout in seconds (default: 600)",
    )
    return result


def main(argv=None):
    args = parser().parse_args(argv)
    try:
        if args.command == "configure":
            configure(args)
        else:
            config = load_config(args.config)
            if args.command == "build":
                build(config, args.jobs)
            else:
                run(args, config)
        return 0
    except subprocess.CalledProcessError as error:
        print(f"error: command exited with status {error.returncode}", file=sys.stderr)
        return error.returncode if 0 < error.returncode < 256 else 1
    except subprocess.TimeoutExpired as error:
        print(
            f"error: CTS enumeration timed out after {error.timeout} seconds",
            file=sys.stderr,
        )
        return 1
    except (OSError, ValueError) as error:
        print(f"error: {error}", file=sys.stderr)
        return 1
    except KeyboardInterrupt:
        print("Interrupted.", file=sys.stderr)
        return 130


if __name__ == "__main__":
    sys.exit(main())
