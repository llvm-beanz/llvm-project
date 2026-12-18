# FeMe development container

Use the LLVM checkout's `build/` for FeMe and offload-test-suite. Keep the
independent CTS build in `/home/dev/dev/VK-GL-CTS/build/`. The commands below
assume the auxiliary checkouts already exist under `/home/dev/dev/`.

## Prerequisites

The container needs Clang, LLD, CMake, Ninja, ccache, Python with PyYAML and
psutil, DXC with SPIR-V support, SPIRV-Tools, Vulkan headers and loader,
`vulkaninfo`, libxcb development files, and Xvfb. Xvfb enables the optional
xcb smoke tests; without it those tests are skipped, even if libxcb was
found at configure time.

Set a repository-local Git identity before cherry-picking auxiliary changes
or committing. Do not overwrite a pre-existing identity. Increase ccache's
default 5 GB limit if necessary; this container uses 40 GB in
`/home/dev/.cache/ccache`.

If the clean image has no APT package indexes, installing Xvfb reports
`Unable to locate package`. Refresh the indexes before installing the
missing virtual-framebuffer tools:

```shell
sudo apt-get update
sudo apt-get install xvfb xauth
```

## Main build and offload-test-suite

The auxiliary checkout may start at `origin/main` without the FeMe targets.
Fetch the integration branch and inspect its unapplied commits:

```shell
git -C /home/dev/dev/offload-test-suite fetch \
  https://github.com/llvm-beanz/offload-test-suite.git feme
git -C /home/dev/dev/offload-test-suite log --oneline HEAD..FETCH_HEAD
```

Apply the FeMe integration change if its content is absent. At container
setup the change was `0cc94c2`, cherry-picked locally as `35b9d54`.
Compare patch IDs rather than assuming different commit IDs mean drift.
Do not reset or overwrite unrelated auxiliary-checkout changes.

From the LLVM checkout:

```shell
cmake -S llvm -B build -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DLLVM_ENABLE_ASSERTIONS=ON \
  -DCMAKE_DISABLE_PRECOMPILE_HEADERS=ON \
  -DCMAKE_C_COMPILER=/usr/bin/clang \
  -DCMAKE_CXX_COMPILER=/usr/bin/clang++ \
  -DCMAKE_C_COMPILER_LAUNCHER=ccache \
  -DCMAKE_CXX_COMPILER_LAUNCHER=ccache \
  -DLLVM_USE_LINKER=lld -DLLVM_PARALLEL_LINK_JOBS=2 \
  -DLLVM_ENABLE_PROJECTS='clang;feme;mlir' \
  -DLLVM_TARGETS_TO_BUILD='AArch64;AMDGPU;DirectX;NVPTX;SPIRV;X86' \
  -DLLVM_EXTERNAL_PROJECTS=OffloadTest \
  -DLLVM_EXTERNAL_OFFLOADTEST_SOURCE_DIR=/home/dev/dev/offload-test-suite \
  -DDXC_DIR=/usr/local/bin \
  -DGOLDENIMAGE_DIR=/home/dev/dev/offload-golden-images \
  -DLLVM_LIT_ARGS='-sv -j 6'
ninja -C build -j 8 check-feme
```

The target list matters: omitting DirectX or AMDGPU silently skips
translation tests. `check-feme` must build its own tools, unit tests, Vulkan
ICD and smoke clients before running lit; do not mask missing dependencies
by building `all` first.

### Targeted LIT runs and runtime test cost

FeMe's regression tests and GoogleTest unit tests both run through LIT, not
CTest. For a focused runtime check after building the dependencies:

```shell
ninja -C build -j 8 feme-test-depends
python3 build/bin/llvm-lit.py -sv --time-tests --timeout=60 \
  --filter='FeMeRuntimeCPUTests|runtime-cpu-bitcode' build/tools/feme/test
```

LIT shards GoogleTest binaries by default. `--timeout` limits a whole
shard, not each named GoogleTest case; increasing it can conceal excessive
per-test compilation. The runtime fixtures retain fresh modules and JIT
engines per case but discard unused helper definitions before MCJIT code
generation. Every requested wrapper and its transitive dependencies remain,
so tests still execute the real runtime bitcode without sharing mutable
state. Register all wrappers before resolving any addresses.

Partial graphics waves must not read or write beyond the logical batch:
masking a value after an out-of-bounds load is not sufficient. The shared
stage index helper maps inactive lanes to valid storage, and fragment
wrappers guard absent quad records and result writes separately from shader
liveness. CPU-stage guard-page regressions check invocation, input, output,
and result buffers at wave sizes 4, 8, 16, and 32.

The bitcode regression verifies the build-produced, optimized runtime
artifact rather than recompiling the same C source during each LIT run.
Always rebuild dependencies before invoking LIT directly so this artifact
and the embedded runtime agree with the current sources.

## Vulkan CTS

Fetch the dependencies pinned by CTS's `external/fetch_sources.py` before
configuring. `python3 external/fetch_sources.py` is the upstream route.
On a clean container, a shallow fetch of each required `GitRepo` revision
avoids downloading entire upstream histories. Do not substitute dependency
tips for those pins. The non-video build needs SPIRV-Tools, SPIRV-Headers,
glslang, Vulkan-Docs, Amber, jsoncpp, VulkanSC-pcutil, zlib, libpng, and the
RenderDoc header. The fetch script also verifies the archive/header hashes.

```shell
cmake -S /home/dev/dev/VK-GL-CTS -B /home/dev/dev/VK-GL-CTS/build \
  -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_COMPILER=/usr/bin/clang \
  -DCMAKE_CXX_COMPILER=/usr/bin/clang++ \
  -DCMAKE_C_COMPILER_LAUNCHER=ccache \
  -DCMAKE_CXX_COMPILER_LAUNCHER=ccache \
  -DCMAKE_DISABLE_PRECOMPILE_HEADERS=ON \
  -DCMAKE_C_FLAGS_RELEASE='-O3 -UNDEBUG' \
  -DCMAKE_CXX_FLAGS_RELEASE='-O3 -UNDEBUG' \
  -DCMAKE_EXE_LINKER_FLAGS=-fuse-ld=lld \
  -DDEQP_TARGET=default -DDEQP_DISABLE_VK_VIDEO_TESTS=ON
ninja -C /home/dev/dev/VK-GL-CTS/build -j 4 deqp-vk
```

`-UNDEBUG` keeps CTS assertions enabled in an optimized build. Disabling
video avoids its large, out-of-scope dependencies; video results must not be
presented as tested implementation coverage.

### Windows CTS

Verified on x64 Windows with VS 2022 `cl` and CTS `df6aba78c4`; no CTS
source patches are needed. If `fetch_sources.py` fails with
`CERTIFICATE_VERIFY_FAILED`, `pip install truststore` and run it through the
OS certificate store as below. Run the build in one `cmd.exe` process with
`vcvars64.bat`; omitting `/DNDEBUG` is the MSVC equivalent of `-UNDEBUG`.

```powershell
cd C:\Users\cbieneman\dev\vk-gl-cts
python -c "import truststore,sys,runpy; truststore.inject_into_ssl(); sys.argv=['external/fetch_sources.py']; runpy.run_path('external/fetch_sources.py', run_name='__main__')"
& $env:ComSpec /c 'call "C:\Program Files\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvars64.bat" >nul && cmake -S . -B build-win -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=cl -DCMAKE_CXX_COMPILER=cl "-DCMAKE_C_FLAGS_RELEASE=/O2 /Ob2" "-DCMAKE_CXX_FLAGS_RELEASE=/O2 /Ob2" -DDEQP_TARGET=default -DDEQP_DISABLE_VK_VIDEO_TESTS=ON && ninja -C build-win -j 24 deqp-vk'
```

Select FeMe's build-tree manifest (from a non-elevated process) and run from
the module directory. The generated `dEQP-VK-cases.txt` is about 1.1 GB;
move it out of the build tree.

```powershell
$env:VK_DRIVER_FILES = 'C:\Users\cbieneman\dev\llvm-project\build-rel\tools\feme\tools\feme-vulkan\feme_icd.json'
$env:VK_ICD_FILENAMES = $env:VK_DRIVER_FILES
$env:FEME_VULKAN_SAFETY_NET_TIMEOUT_MS = '30000'
$run = 'C:\Users\cbieneman\dev\vk-gl-cts\run'
$mod = 'C:\Users\cbieneman\dev\vk-gl-cts\build-win\external\vulkancts\modules\vulkan'
cd $mod
.\deqp-vk.exe --deqp-case=dEQP-VK.info.device_properties --deqp-log-filename=$run\info.qpa
.\deqp-vk.exe --deqp-runmode=txt-caselist
Move-Item -Force dEQP-VK*-cases.txt $run
Get-Content $run\dEQP-VK-cases.txt | ? { $_ -like 'TEST: *' } | % { $_.Substring(6) } |
  Set-Content -Encoding ascii $run\all-cases.txt
python C:\Users\cbieneman\dev\llvm-project\feme\utils\run_vulkan_cts.py `
  --deqp-vk $mod\deqp-vk.exe --case-list $run\cases.txt --cwd $mod `
  --output-dir $run\out --final-timeout 600
```

The QPA header must show `vendorID 0x10000` and
`deviceName FeMe CPU Vulkan Device`. `cases.txt` is any subset of
`all-cases.txt` (3,233,057 cases at `df6aba78c4`, including 49,471
`ray_query` and 22,735 `ray_tracing_pipeline` cases; acceleration-structure
cases live under those two groups).

## Select the driver and run tests

Create `~/.config/feme/env.sh` with the following contents (adjust checkout
paths when using another container):

```shell
export FEME_BUILD_DIR=/home/dev/dev/llvm-project/build
export VK_DRIVER_FILES="$FEME_BUILD_DIR/tools/feme/tools/feme-vulkan/feme_icd.json"
export VK_ICD_FILENAMES="$VK_DRIVER_FILES"
export FEME_VULKAN_CTS_DEQP_VK=/home/dev/dev/VK-GL-CTS/build/external/vulkancts/modules/vulkan/deqp-vk
export FEME_VULKAN_SAFETY_NET_TIMEOUT_MS=30000
export XDG_RUNTIME_DIR=/home/dev/.cache/feme-runtime
export PATH="$FEME_BUILD_DIR/bin:$PATH"
```

Create `~/.config/feme/` before writing the environment file, and create
the runtime directory with mode 700. A clean image may not have the
login-profile hook; add it to `~/.profile` if absent:

```shell
if [ -f "$HOME/.config/feme/env.sh" ]; then
    . "$HOME/.config/feme/env.sh"
fi
```

Explicitly source it in non-login shells too:

```shell
. /home/dev/.config/feme/env.sh
vulkaninfo --summary | grep deviceName
```

Require **FeMe CPU Vulkan Device**. The environment sets both
`VK_DRIVER_FILES` and `VK_ICD_FILENAMES` to the build-tree manifest, supplies
a private `XDG_RUNTIME_DIR`, and sets `FEME_VULKAN_CTS_DEQP_VK` so
`check-feme` discovers CTS. It sets
`FEME_VULKAN_SAFETY_NET_TIMEOUT_MS=30000`; offload lit must preserve this
variable, or the driver's five-second default can expire during Mandelbrot.
The initial system environment selected llvmpipe; do not trust counts
collected with that default.

Run offload tests without a simultaneous CTS sweep or build:

```shell
ninja -C build check-hlsl-feme-vk
ninja -C build check-hlsl-clang-feme-vk
```

Run CTS from its own module directory so Amber assets resolve correctly.
For a full generated list, run `deqp-vk --deqp-runmode=txt-caselist` there
and strip the `TEST: ` prefix from test entries (discard `GROUP: ` entries).
Feed the resulting bare names to `feme/utils/run_vulkan_cts.py` with
`--cwd` set to that same module directory. Keep case lists, QPA files,
process logs and `report.txt` under `/home/dev/dev/VK-GL-CTS/run/`, not
`/tmp`. Verify each QPA session identifies vendor `0x10000`.

The 2026-11-03 tested auxiliary tips are offload `08f9358` and CTS
`528efe566`; the historical local CTS correction `0c4f09a1f` was not
available in the clean checkout and was independently reapplied.
They include independently committed test/harness corrections, not driver
changes. See [VulkanCTSReport.md](VulkanCTSReport.md) for the isolated
reproducers and final offload counts. A clean auxiliary checkout may not
contain these local commits; inspect/reapply the corrections before
comparing results.

The full current run, including generated experimental cases, is retained
under `/home/dev/dev/VK-GL-CTS/run/feme-20261103-full/`. See the current
section of [VulkanCTSReport.md](VulkanCTSReport.md) for source revisions,
case-list hashes and whether final reconciliation has completed.

The CTS runner parallelizes initial and recovery batches but must verify
Fail/DeviceLost outcomes with **one worker**. One case per process alone
does not prevent contention. Inspect `report.txt`, not just the runner's
exit code: successful reconciliation can still contain failures or unrun
cases. Preserve assertion-crash logs separately; do not turn missing QPA
completion records into invented Pass results.

For a full run, supply `--batch-timeout 7200` as well as
`--final-timeout 600`. The former bounds initial and multi-case recovery
processes, including a process stuck after writing a result; unfinished
cases are retried, not assigned a speculative per-case timeout. The latter
bounds single-case recovery and serial failure verification. Without
`--batch-timeout`, the initial and multi-case rounds remain unbounded.

Record the exact source revisions, registry and tested case list alongside
results. A sample or partial run is not a replacement for a complete
full-list baseline. Use the inventory generators documented in
[Vulkan14FeatureInventory.md](Vulkan14FeatureInventory.md) and
[VulkanExtensionInventory.md](VulkanExtensionInventory.md); update their
input manifests as well as the rendered tables when advertisements change.
