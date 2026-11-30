# Vulkan CTS with FeMe

`cts.py` configures, builds, and runs an existing VK-GL-CTS checkout against
FeMe's Vulkan ICD. It uses Python 3.8+ and the standard library, CMake, a
native C/C++ toolchain, and an installed Vulkan loader. Ninja is preferred
when available; other CMake generators, including Visual Studio, can be
selected explicitly.

Run these examples from the LLVM checkout root (on Windows, use `python`
or `py -3` instead of `python3` if necessary):

```sh
python3 feme/utils/cts-tools/cts.py configure
python3 feme/utils/cts-tools/cts.py run
```

Build the `feme_vulkan` target in your LLVM build first and populate CTS's
dependencies, or add `configure --fetch-deps` to invoke CTS's pinned
dependency fetcher. Every option can be omitted for the standard checkout
layout; the subcommand is still required. The script does not clone CTS,
install tools, modify shell
profiles, register system drivers, or patch source checkouts.

## Configure and build

`configure` builds `deqp-vk` and writes absolute paths to `.feme-cts.json`
in the current directory. Use `--config PATH` **before the subcommand** to
keep or select a different configuration file. Subsequent commands must
use that same file (or run from the same directory).

```sh
python3 feme/utils/cts-tools/cts.py --config my-cts.json configure \
  --cts-dir /path/to/VK-GL-CTS \
  --feme-build-dir /path/to/llvm-build \
  --build-dir /path/to/cts-build \
  --loader /path/to/vulkan-loader-library \
  --configure-only
python3 feme/utils/cts-tools/cts.py --config my-cts.json build -j 4
```

Defaults and overrides:

| Option | Default |
| --- | --- |
| `--config` | `.feme-cts.json` in the current directory |
| `--cts-dir` | Sibling `VK-GL-CTS` checkout |
| `--build-dir` | `build/` under the selected CTS checkout |
| `--feme-build-dir` | Discover LLVM's `build-rel/`, then `build/` |
| `--icd-manifest` | Generated FeMe manifest in the discovered/selected LLVM build |
| `--loader` | Vulkan SDK/system discovery |
| `--run-dir` | `run/feme/` under the selected CTS checkout |
| `--arch` | Native host architecture |
| `--generator` / `-G` | Existing build's generator; otherwise Ninja if available, then CMake's default |
| `--build-config` | `Release` |
| `configure` / `build` `--jobs` / `-j` | Logical CPU count, or one if unavailable |
| `--fetch-deps` | Off: use existing dependencies, without network downloads |
| `--configure-only` | Off: configure and build |
| `--cmake-arg`, `--cts-arg` | No extra arguments |
| `run --case` | `dEQP-VK.api.smoke.*` |
| `--case-list` | No input file: enumerate the selected cases |
| `--all` | Off: use the smoke group unless another selector is given |
| `run --workers` / `-j` | Logical CPU count, or one if unavailable |
| `--batch-size` | 1800 |
| `--recovery-batch-sizes` | `200,20,1` |
| `--batch-timeout` | 7200 seconds |
| `--final-timeout` | 600 seconds |

Automatic path and tool discovery reports an error if required inputs
cannot be found; it does not invent a path or silently skip work. All
defaults are also described in each subcommand's `--help`.

- The CTS checkout defaults to the LLVM checkout's sibling `VK-GL-CTS`.
  The CTS build defaults to its `build/` directory. FeMe manifests are
  discovered under LLVM's `build-rel/` or `build/`; use `--feme-build-dir`
  or `--icd-manifest` for another build.
- CPU detection handles ARM, ARM64, x86, and x86-64 aliases and sets CTS's
  `DE_CPU` explicitly. macOS additionally gets `CMAKE_OSX_ARCHITECTURES`.
  `--arch` overrides detection, but does not install a cross toolchain;
  the compiler, loader, CTS, and ICD must have compatible architectures.
- Linux and Windows use CTS's `default` platform; macOS uses `osx`.
  Bundled libpng avoids accidentally linking a host library of the wrong
  architecture. Video tests are disabled and report NotSupported.
- `--generator`/`-G` selects a CMake generator. New builds prefer Ninja;
  existing builds retain their generator. `--build-config` defaults to
  Release and is passed to both single- and multi-configuration builds.
  For Windows Ninja builds, use a developer shell configured for the
  desired target architecture. For Visual Studio, explicitly select the
  generator so `--arch` can also select its platform, for example
  `-G "Visual Studio 17 2022" --arch arm64`.
- `--loader` names the **Vulkan loader**, not `libfeme_vulkan` or MoltenVK.
  Otherwise the script checks `VULKAN_SDK` on Unix platforms and system
  library discovery. Linux falls back to `libvulkan.so.1`, Windows to
  `vulkan-1.dll`; the system loader must be installed. macOS requires
  discoverable `libvulkan.dylib`, `VULKAN_SDK`, or an explicit path.
- Repeat `--cmake-arg=-DNAME=VALUE` to supply a compiler, toolchain,
  platform override, or other CMake option. These arguments come last.
  To retain C/C++ assertions in an optimized GCC/Clang Release build, use
  `--cmake-arg="-DCMAKE_C_FLAGS_RELEASE=-O3 -UNDEBUG"` and
  `--cmake-arg="-DCMAKE_CXX_FLAGS_RELEASE=-O3 -UNDEBUG"`; MSVC uses flags
  such as `/O2 /UNDEBUG` instead.

Do not reuse one CMake build directory for different generators or
incompatible toolchains/architectures. Configuration errors and missing
files are reported rather than silently selecting a different build.

## Run

Without selectors, `run` executes only `dEQP-VK.api.smoke.*`, not millions
of tests. Select groups, individual cases, a list, or the full suite:

```sh
python3 feme/utils/cts-tools/cts.py run --case "dEQP-VK.api.smoke.*"
python3 feme/utils/cts-tools/cts.py run \
  --case dEQP-VK.compute.pipeline.basic.copy_ssbo_single_invocation
python3 feme/utils/cts-tools/cts.py run --case-list /path/to/cases.txt
python3 feme/utils/cts-tools/cts.py run --all
```

Quote wildcard patterns, especially in shells that expand them. Repeat
`--case` to combine selectors. Case lists contain one bare CTS case name
per line; use absolute paths when passing filenames in extra CTS options.
Repeat `--cts-arg=--deqp-option=value` for other CTS options.
Case-selection, run-mode, and result-file options are managed by the
runner and cannot be supplied through `--cts-arg`.

The child process receives both `VK_DRIVER_FILES` and `VK_ICD_FILENAMES`
pointing exclusively to the saved FeMe manifest. The launcher passes the
Vulkan loader path explicitly and runs from CTS's built Vulkan module
directory so shaders and Amber assets resolve, including multi-config
builds. It disables the CTS shader cache and defaults FeMe's safety-net
timeout to 30 seconds; an existing `FEME_VULKAN_SAFETY_NET_TIMEOUT_MS` is
preserved. The calling shell's environment is unchanged.

Each run prints a unique results directory under `CTS/run/feme/` (override
with configure's `--run-dir`). Selectors and `--all` first enumerate cases
using this CTS binary; an explicit `--case-list` skips enumeration. The
exact requested list is saved as `cases.txt`. No matches, empty lists,
and duplicate case names are errors.

## Parallelism and recovery

All runs use the existing `feme/utils/run_vulkan_cts.py` engine, so the two
entrypoints share batching, crash recovery, timeout attribution, and
serial verification rather than maintaining separate implementations.

- `--workers` (or `-j`) controls concurrent batches, defaulting to the logical
  CPU count reported by `os.cpu_count()` (or one if unavailable).
  Use `--workers 1` to avoid contention on small or
  busy hosts. Small selections may fit in one batch; reduce `--batch-size`
  to distribute them across workers.
- `--batch-size` defaults to 1800 cases. Completed QPA records survive
  partial batch crashes/timeouts; missing records are retried in batches
  of 200, then 20, then one case. Override this with
  `--recovery-batch-sizes=100,10,1` (strictly decreasing, ending in one).
- `--batch-timeout` defaults to 7200 seconds per enumeration, initial, or
  multi-case recovery process. `--final-timeout` defaults to 600 seconds
  per single-case recovery or verification process. Both must be positive
  and finite. These are process limits, not a total sweep deadline.
- Every Fail or DeviceLost result is verified again with **one worker and
  one case per process**, even when the initial sweep is parallel. A changed
  solo result is reported as flaky; the solo result is used. A single-case
  recovery/verification timeout is recorded as TimedOut. An initial
  timeout is retried using the final recovery budget.

Batch console output is retained in `logs/`, QPA records in `qpa/`, and
per-attempt case lists in `lists/`. Enumeration also retains its log and
exported case lists. The terminal prints the final summary and the path to
`report.txt`; `verified-failures.txt` lists the solo-verified Fail cases.
Verify QPA sessions identify `FeMe CPU Vulkan Device`, vendor `0x10000`.

The CLI returns nonzero for errors, unrun cases, or final failing statuses
(including Fail, DeviceLost, and TimedOut). Pass, NotSupported,
QualityWarning, CompatibilityWarning, and Waiver are non-failing.
Always inspect `report.txt` and per-process logs: a process may abort after
writing complete results, and a partial run is not proof of conformance.
The standalone engine retains its report-only exit behavior unless its
new `--fail-on-error` option is supplied, as `cts.py` does.

## Platform limitations

CTS and FeMe support varies with their revisions and host platform.
Unsupported window-system/device-fault tests may report NotSupported.
Some CTS revisions unconditionally throw from
`SubprocessTestExecutor::SharedMemory::close()` in
`framework/common/tcuSubprocessTestExecutorLin.cpp`, aborting at shutdown
even after successful tests. Use a corrected CTS revision or fix its
resource-free cleanup stub locally. Enumeration propagates such errors;
batch processes retain them in logs. The script does not patch CTS.
Avoid simultaneous sweeps or heavy builds.

Run `cts.py --help`, `cts.py configure --help`, or `cts.py run --help`
for all options.
