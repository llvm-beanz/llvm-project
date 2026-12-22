# -*- Python -*-

import os
import shutil
import subprocess

import lit.formats
import lit.util
from lit.llvm import llvm_config

# Configuration file for the 'lit' test runner.

config.name = "FEME"
config.test_format = lit.formats.ShTest()

# suffixes: A list of file extensions to treat as test files.
config.suffixes = [".test", ".mlir", ".ll", ".dxasm", ".hlsl"]

# test_source_root: The root path where tests are located.
config.test_source_root = os.path.dirname(__file__)

# test_exec_root: The root path where tests should be run.
config.test_exec_root = os.path.join(config.feme_obj_root, "test")

config.excludes = ["Inputs", "CMakeLists.txt", "README.txt", "LICENSE.txt"]

config.substitutions.extend(
    [
        ("%feme_fuzz_tools", config.feme_tools_dir),
        ("%feme_exe_ext", config.llvm_exe_ext),
        (
            "%feme_runtime_cpu_bitcode",
            "'%s'"
            % os.path.join(
                config.feme_obj_root, "runtime", "CPU", "FeMeRuntimeCPU.bc"
            ),
        ),
    ]
)
if config.feme_have_vulkan_headers == "ON":
    config.available_features.add("feme-vulkan-headers")

# Targets: expose a `<arch>-registered-target` feature per LLVM target
# configured into this build, mirroring llvm/test/lit.cfg.py, so tests
# needing a specific codegen target (e.g. the SPIR-V "null pipeline", see
# feme/docs/Design.md) can `REQUIRES:` it rather than failing on builds that
# don't configure that target.
for arch in config.targets_to_build.split():
    config.available_features.add(arch.lower() + "-registered-target")

llvm_config.use_default_substitutions()
lit.util.usePlatformSdkOnDarwin(config, lit_config)

# Tweak the PATH to include the tools dir, mirroring llvm/test/lit.cfg.py --
# needed so `RUN: not --crash ...` (unlike plain `RUN: not ...`, which lit's
# own internal shell inverts in-process without ever needing a real `not`
# binary) can find a real `not` executable to shell out to.
llvm_config.with_environment("PATH", config.llvm_tools_dir, append_path=True)

# The host's own default target triple, for tests exercising `feme
# --target=<host-triple>` (the FeMe CPU target, see
# feme/docs/FeMeCPUDesign.md) without hard-coding an architecture.
config.substitutions.append(("%feme_host_triple", config.host_triple))

# The CFG restructurization differential harness helper (see
# feme/utils/feme-run-differential.py and roadmap step R1 in
# feme/docs/Roadmap.md): lets a test diff a `feme-cfg-gen` seed's normal
# (widened) `feme-run` output against `--reference` across a seed list and
# a wave-size list with one `RUN:` line instead of one per (seed, wave
# size) pair.
feme_run_differential = os.path.join(
    config.test_source_root, "..", "utils", "feme-run-differential.py"
)
config.substitutions.append(
    (
        "%feme-run-differential",
        "'%s' %s" % (config.python_executable, feme_run_differential),
    )
)

# The wave-size sweep helper (see feme/utils/feme-wave-size-sweep.py and
# roadmap step R1's §2.4.1 prerequisite in feme/docs/Roadmap.md): runs
# `feme-run` once per `--wave-sizes` entry, `FileCheck`ing each run against
# the same input, so a wave-size-independent end-to-end HLSL test opts into
# running at every wave size in one substitution instead of one `feme-run |
# FileCheck` pipeline per wave size.
feme_wave_size_sweep = os.path.join(
    config.test_source_root, "..", "utils", "feme-wave-size-sweep.py"
)
config.substitutions.append(
    (
        "%feme-wave-size-sweep",
        "'%s' %s" % (config.python_executable, feme_wave_size_sweep),
    )
)

# The Vulkan-CTS case-list filter (see feme/utils/filter_vulkan_cts_cases.py
# and the file comment above's "system-vulkan-cts" note).
filter_vulkan_cts_cases = os.path.join(
    config.test_source_root, "..", "utils", "filter_vulkan_cts_cases.py"
)
config.substitutions.append(
    (
        "%filter_vulkan_cts_cases",
        "'%s' %s" % (config.python_executable, filter_vulkan_cts_cases),
    )
)

tool_dirs = [config.feme_tools_dir, config.llvm_tools_dir]
tools = [
    "feme",
    "feme-opt",
    "feme-run",
    "feme-render",
    "feme-cfg-gen",
    "feme-translate",
    # See the "dxbc-as" section of feme/docs/Design.md: a standalone DXBC
    # assembler with no MLIR/feme::Context dependency, used to build
    # human-readable DXBC test fixtures at test time (see "Avoiding binary
    # test fixtures" below).
    "dxbc-as",
    # DXIL (see feme/docs/Design.md's DXIL section) is plain LLVM bitcode,
    # optionally wrapped in a DXContainer; tests build fixtures at test time
    # with these existing, upstream LLVM tools instead of checking in
    # binary fixtures (see "Avoiding binary test fixtures" in
    # feme/docs/Design.md).
    "llc",
    "llvm-as",
    # Used by dxil-raise-ops-roundtrip.ll to produce a fixture with LLVM's
    # own `-dxil-op-lower` pass, so that test validates feme's op-raising
    # pass against real DXIL-lowering output rather than only hand-written
    # `dx.op.*` calls.
    "opt",
    # Used to assemble complete legacy DXBC containers at test time: yaml2obj
    # builds the parts LLVM's ObjectYAML models structurally or that a test
    # authors verbatim (e.g. ISGN/OSGN), llvm-objcopy merges in the raw
    # bytecode part dxbc-as produces, obj2yaml inspects the result, and
    # split-file keeps the YAML and the .dxasm it is paired with in one
    # self-contained test file (see feme/docs/Design.md's "dxbc-as" section).
    "split-file",
    "yaml2obj",
    "obj2yaml",
    "llvm-objcopy",
    "llvm-readobj",
    "llvm-nm",
    # Deserializes a real SPIR-V binary via upstream `mlir::spirv::
    # deserialize` -- the exact path the Vulkan ICD's own `spirv.module`
    # import uses at runtime (see ConvertSPIRVToLLVMPass.cpp) -- so a test
    # can validate a `feme-opt --feme-convert-spirv-to-llvm` fixture against
    # that deserializer's real output instead of hand-written `spirv.module`
    # text, which cannot reproduce deserializer-only behavior (e.g. its
    # function-symbol disambiguation for entry points of different stages
    # sharing one `OpEntryPoint` Name).
    "mlir-translate",
    # Compiles HLSL fixtures and native execution harnesses.
    "clang",
]

if os.name == "nt":
    tools.append("feme-warp-compiler-test")
    tools.append("feme-warp-stage-ownership-test")
    tools.append("feme-warp-compiler-isolation-test")
    tools.append("feme-warp-compiler-worker")
    tools.append("feme-warp-runtime-test")
    tools.append("feme-warp-native-service-test")
    config.available_features.add("feme-warp-compiler")
    if config.feme_warp_preview_ddi == "1":
        config.available_features.add("feme-warp-preview-ddi")
llvm_config.add_tool_substitutions(tools, tool_dirs)

# FXC supplies real tokenized SM5 bytecode, unlike DXC's SM6 DXIL output.
# Run from a Windows SDK developer shell to make this optional tool available.
_fxc = shutil.which("fxc")
if _fxc:
    config.available_features.add("system-fxc")
    config.substitutions.append(("%fxc", "'%s'" % _fxc))

# `dxc` (the Microsoft DirectX Shader Compiler) is an external tool this tree
# does not build, unlike every other tool above -- it is the only way this
# tree can turn real HLSL into a SPIR-V binary carrying a *structured*
# selection/loop construct with genuine merge instructions (the shape real
# Vulkan shaders take; `spirv-registered-target`'s own `llc`-built fixtures
# never carry those, since LLVM's SPIRV backend does not target the
# `Shader`/structured-CF profile). Tests validating roadmap milestone V0.5's
# "a glslang/DXC/Clang corpus" (feme/docs/Roadmap.md) against real compiler
# output use `REQUIRES: system-dxc` and `%dxc` so they skip cleanly wherever
# `dxc` is not installed or was built without SPIR-V code generation (as the
# Windows SDK's copy can be), the same way `system-vulkan-loader` gates the
# Vulkan loader below.
_dxc = shutil.which("dxc")
# DXIL-only SDK builds must not depend on the SPIR-V capability probe below.
if _dxc:
    config.available_features.add("system-dxc-dxil")
    config.substitutions.append(("%dxil_dxc", "'%s'" % _dxc))
_dxc_supports_spirv = False
if _dxc:
    try:
        _dxc_supports_spirv = subprocess.run(
            [
                _dxc,
                "-T",
                "cs_6_0",
                "-E",
                "main",
                "-spirv",
                "-Fo",
                os.devnull,
                "-",
            ],
            input=b"[numthreads(1,1,1)] void main() {}",
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            timeout=10,
        ).returncode == 0
    except (OSError, subprocess.TimeoutExpired):
        pass
if _dxc_supports_spirv:
    config.available_features.add("system-dxc")
    config.substitutions.append(("%dxc", "'%s'" % _dxc))

# Shader Model 6.9/6.10 DXIL (long vectors, DXIL 1.9/1.10 ops) needs a newer
# dxc than the system copy. `FEME_DXC_SM610` (environment, else the CMake cache
# value) names it; the feature is only added when it really compiles cs_6_10, so
# tests using `REQUIRES: dxc-sm610` and `%dxc_sm610` are UNSUPPORTED otherwise.
_dxc_sm610 = os.environ.get("FEME_DXC_SM610") or getattr(
    config, "feme_dxc_sm610", ""
)
if _dxc_sm610 and os.path.isfile(_dxc_sm610):
    _probe_dir = os.path.join(config.feme_obj_root, "test")
    _probe_src = os.path.join(_probe_dir, "dxc-sm610-probe.hlsl")
    try:
        os.makedirs(_probe_dir, exist_ok=True)
        with open(_probe_src, "w") as _f:
            _f.write("[numthreads(1,1,1)] void main() {}\n")
        if (
            subprocess.run(
                [_dxc_sm610, "-T", "cs_6_10", "-E", "main", "-Fo", os.devnull, _probe_src],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                timeout=30,
            ).returncode
            == 0
        ):
            config.available_features.add("dxc-sm610")
            config.substitutions.append(("%dxc_sm610", "'%s'" % _dxc_sm610))
    except (OSError, subprocess.TimeoutExpired):
        pass

# Work-graph mesh nodes (NodeLaunch("mesh"), tier 1.1) need dxc's
# mesh-nodes-preview build, which `FEME_DXC_MESH_NODES` names like
# `FEME_DXC_SM610` above. Its validator rejects the metadata it emits, so the
# probe and the tests compile with -Vd.
_dxc_mesh_nodes = os.environ.get("FEME_DXC_MESH_NODES") or getattr(
    config, "feme_dxc_mesh_nodes", ""
)
if _dxc_mesh_nodes and os.path.isfile(_dxc_mesh_nodes):
    _probe_dir = os.path.join(config.feme_obj_root, "test")
    _probe_src = os.path.join(_probe_dir, "dxc-mesh-nodes-probe.hlsl")
    try:
        os.makedirs(_probe_dir, exist_ok=True)
        with open(_probe_src, "w") as _f:
            _f.write(
                "struct R { uint X; };\n"
                "struct V { float4 P : SV_Position; };\n"
                '[Shader("node")] [NodeLaunch("mesh")] [NodeDispatchGrid(1,1,1)]\n'
                '[NumThreads(1,1,1)] [OutputTopology("triangle")]\n'
                "void main(DispatchNodeInputRecord<R> In,\n"
                "          out vertices V Verts[3], out indices uint3 Tris[1]) {\n"
                "  SetMeshOutputCounts(0, 0);\n"
                "}\n"
            )
        if (
            subprocess.run(
                [_dxc_mesh_nodes, "-T", "lib_6_8", "-Vd", "-Fo", os.devnull, _probe_src],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                timeout=30,
            ).returncode
            == 0
        ):
            config.available_features.add("dxc-mesh-nodes")
            config.substitutions.append(
                ("%dxc_mesh_nodes", "'%s'" % _dxc_mesh_nodes)
            )
    except (OSError, subprocess.TimeoutExpired):
        pass

# `spirv-as` (SPIRV-Tools' own textual-SPIR-V assembler) is another external
# tool this tree does not build, gated the same way `system-dxc` is above --
# it is the only way this tree can produce a real SPIR-V *binary* carrying an
# image-operand combination (e.g. `Bias|ConstOffset`, roadmap L35(a)) that
# MLIR's own `spirv` dialect textual parser can't round-trip at all today
# (any `--serialize-spirv`/`--import-spirv` path that goes through
# `parseSourceFileForTool`'s own unconditional `mlir::verify()` call aborts
# via `mlir/lib/Dialect/SPIRV/IR/ImageOps.cpp`'s own `verifyImageOperands`
# assert in an assertions-enabled build -- see
# feme/test/Import/SPIRV/spirv-import-skip-verify.test's own header
# comment). Tests needing a real binary bearing one of these operands use
# `REQUIRES: system-spirv-as` and `%spirv-as` so they skip cleanly wherever
# `spirv-as` is not installed.
_spirv_as = shutil.which("spirv-as")
if _spirv_as:
    config.available_features.add("system-spirv-as")
    config.substitutions.append(("%spirv-as", _spirv_as))

# "V0: Loader-visible skeleton" (feme/docs/FeMeVulkanDesign.md): only
# available when configured with Vulkan-Headers and a real Vulkan loader to
# link the smoke-test client against (see feme/CMakeLists.txt's
# `FEME_HAVE_VULKAN_LOADER`); tests needing either the ICD or a loader to
# run through use `REQUIRES: system-vulkan-loader`.
if config.feme_have_vulkan_loader == "ON":
    config.available_features.add("system-vulkan-loader")
    llvm_config.add_tool_substitutions(
        ["feme-vulkan-loader-smoke", "feme-vulkan-storage-buffer-diff",
         "feme-vulkan-image-loader-smoke",
         "feme-vulkan-sampled-image-smoke",
         "feme-vulkan-graphics-smoke"],
        tool_dirs,
    )
    config.substitutions.append(
        ("%feme_vulkan_icd_manifest", config.feme_vulkan_icd_manifest)
    )

    # The two-ICD coexistence test ("Process Coexistence and Symbol
    # Visibility": "verified by a test that runs a client with both the
    # FeMe manifest and a system driver manifest visible") needs a second,
    # genuinely LLVM-based ICD manifest already installed on the test host.
    # Mesa's lavapipe (`lvp_icd*.json`) is the common case on Linux CI
    # images and developer machines alike; this looks for it in the
    # standard system ICD directory rather than assuming a fixed name,
    # since distributions suffix it differently (e.g. an architecture
    # multiarch tag).
    _icd_dir = "/usr/share/vulkan/icd.d"
    _lavapipe_manifest = None
    if os.path.isdir(_icd_dir):
        for _name in sorted(os.listdir(_icd_dir)):
            if _name.startswith("lvp_icd") and _name.endswith(".json"):
                _lavapipe_manifest = os.path.join(_icd_dir, _name)
                break
    if _lavapipe_manifest:
        config.available_features.add("system-second-vulkan-icd")
        config.substitutions.append(
            ("%system_second_icd_manifest", _lavapipe_manifest)
        )

    # V4 ("first CTS runs over the advertised subset", see
    # feme/docs/FeMeVulkanDesign.md's V4 status note): Vulkan-CTS's
    # `deqp-vk` binary is a separate, large upstream project this tree does
    # not build or vendor -- tests that run it use `REQUIRES:
    # system-vulkan-cts` so they skip cleanly (rather than fail) on a host
    # that has not built/installed it, the same way `system-dxc` gates the
    # DXC-corpus tests above. `FEME_VULKAN_CTS_DEQP_VK` overrides the
    # default `deqp-vk`-on-`PATH` lookup for a build that vendors it
    # elsewhere.
    _deqp_vk = os.environ.get("FEME_VULKAN_CTS_DEQP_VK") or shutil.which("deqp-vk")
    if _deqp_vk:
        config.available_features.add("system-vulkan-cts")
        config.substitutions.append(("%deqp_vk", _deqp_vk))

    # Roadmap H10a ("A real CI-exercisable platform surface" --
    # FeMeVulkanDesign.md's "Window-system integration"): `VK_KHR_xcb_surface`
    # needs two independent runtime dependencies to actually exercise --
    # `libxcb` found at *build* time (`FEME_HAVE_XCB`, gating whether
    # `vkCreateXcbSurfaceKHR` is genuinely implemented at all, see
    # lib/Vulkan/CMakeLists.txt) and a real `Xvfb` binary present on the
    # *test* host at *run* time (a build could have found `libxcb` yet run
    # its tests on a machine without `Xvfb` installed) -- so both are
    # checked independently before `system-xcb` is offered, the same
    # two-independent-dependencies pattern `system-vulkan-loader`+
    # `system-vulkan-cts` already are to each other above.
    if config.feme_have_xcb == "ON" and shutil.which("Xvfb"):
        config.available_features.add("system-xcb")
        llvm_config.add_tool_substitutions(
            ["feme-vulkan-xcb-smoke", "feme-vulkan-xcb-surface-lost-smoke"],
            tool_dirs,
        )
