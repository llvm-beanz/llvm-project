// RUN: split-file %s %t
// RUN: %python %t/check.py %clang %t

//--- check.py
import atexit
import concurrent.futures
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

compiler = sys.argv[1]
inputs = Path(sys.argv[2])
root = Path(tempfile.mkdtemp(prefix="hlsl pch ", dir=inputs))
atexit.register(shutil.rmtree, root)
resource = subprocess.check_output(
    [compiler, "-print-resource-dir"], text=True
).strip()
base = [
    compiler, "-cc1", "-triple", "dxil-pc-shadermodel6.3-library",
    "-x", "hlsl", "-std=hlsl2021", "-finclude-default-header",
    "-internal-isystem", str(Path(resource) / "include"),
]


def compile(name, extra=(), source="shader.hlsl", cache="cache",
            action="-emit-llvm", default_header=True):
    command = base.copy()
    if not default_header:
        command.remove("-finclude-default-header")
    output = root / (name + ".out")
    trace = root / (name + ".json")
    command += [
        "-fhlsl-pch-cache-path=" + str(root / cache),
        "-ftime-trace=" + str(trace), "-ftime-trace-granularity=0",
        *extra, action, str(inputs / source), "-o", str(output),
    ]
    result = subprocess.run(command, capture_output=True, text=True)
    assert result.returncode == 0, (command, result.stderr)
    built = False
    if action == "-emit-llvm":
        events = json.loads(trace.read_text())["traceEvents"]
        built = any(e.get("name") == "BuildHLSLHeaderPCH" for e in events)
    return output, built


cold, built = compile("cold")
assert built
warm, built = compile("warm")
assert not built and warm.read_bytes() == cold.read_bytes()
assert len(list((root / "cache").glob("*.pch"))) == 1
uncached = root / "uncached.ll"
subprocess.run(
    [*base, "-emit-llvm", str(inputs / "shader.hlsl"), "-o", str(uncached)],
    check=True, capture_output=True,
)
assert warm.read_bytes() == uncached.read_bytes()

for index, extra in enumerate([
    ["-fnative-half-type", "-fnative-int16-type"],
    ["-DHEADER_CACHE_TEST=1"],
    ["-triple", "dxil-pc-shadermodel6.6-library"],
]):
    assert compile("variant" + str(index), extra)[1]
assert len(list((root / "cache").glob("*.pch"))) == 4
assert compile("modern", ["-std=hlsl202x"], source="empty.hlsl")[1]
assert compile("compute", ["-triple", "dxil-pc-shadermodel6.3-compute",
                           "-hlsl-entry", "main"], source="compute.hlsl")[1]
assert not compile("compute-warm",
                   ["-triple", "dxil-pc-shadermodel6.3-compute",
                    "-hlsl-entry", "main"], source="compute.hlsl")[1]
assert compile("spirv", ["-triple", "spirv-pc-vulkan1.3-library"])[1]
assert not compile("spirv-warm", ["-triple", "spirv-pc-vulkan1.3-library"])[1]

dependency_file = root / "shader.d"
debug_options = ["-debug-info-kind=standalone", "-sys-header-deps",
                 "-dependency-file", str(dependency_file), "-MT", "shader"]
compile("debug", debug_options)
assert not compile("debug-warm", debug_options)[1]
dependencies = dependency_file.read_text()
assert "shader.hlsl" in dependencies and "hlsl.h" in dependencies
assert "<hlsl builtins>" not in dependencies

prefix = root / "prefix.h"
prefix.write_text("#define HEADER_CACHE_TEST 42\n")
macro_options = ["-imacros", str(prefix)]
macro, built = compile("macros", macro_options, "macros.hlsl", "macro-cache")
assert built and "ret i32 42" in macro.read_text()
assert not compile("macros-warm", macro_options,
                   "macros.hlsl", "macro-cache")[1]
prefix.write_text("#define HEADER_CACHE_TEST 12345\n")
macro, built = compile("macros-changed", macro_options,
                       "macros.hlsl", "macro-cache")
assert built and "ret i32 12345" in macro.read_text()

# Ordinary PCHs must also preserve builtin templates and synthesized atomics.
pch, _ = compile("explicit", source="empty.hlsl", cache="explicit-unused",
                 action="-emit-pch")
assert not (root / "explicit-unused").exists()
explicit, built = compile("consume", ["-include-pch", str(pch)],
                          cache="consume-unused")
assert not built and not (root / "consume-unused").exists()
assert explicit.read_bytes() == uncached.read_bytes()
compile("preprocess", cache="preprocess-unused", action="-E")
assert not (root / "preprocess-unused").exists()
compile("no-header", source="empty.hlsl", cache="no-header-unused",
        default_header=False)
assert not (root / "no-header-unused").exists()

# Rebuild after a transitive header changes; do not modify installed headers.
headers = root / "include"
headers.mkdir()
shutil.copyfile(inputs / "hlsl.h", headers / "hlsl.h")
shutil.copyfile(inputs / "detail-first.h", headers / "detail.h")
# Search the fixture directory before Clang's real resource headers.
extra = ["-I", str(headers)]
first, built = compile("first-header", extra, "fixture.hlsl", "fixture-cache")
assert built and "ret i32 7" in first.read_text()
assert not compile("same-header", extra, "fixture.hlsl", "fixture-cache")[1]
shutil.copyfile(inputs / "detail-second.h", headers / "detail.h")
second, built = compile("changed-header", extra, "fixture.hlsl", "fixture-cache")
assert built and "ret i32 12345" in second.read_text()

# Parallel cold invocations agree on one atomic cache entry.
with concurrent.futures.ThreadPoolExecutor(max_workers=3) as executor:
    results = list(executor.map(
        lambda i: compile("parallel" + str(i), cache="parallel-cache"), range(3)
    ))
assert any(built for _, built in results)
assert len(list((root / "parallel-cache").glob("*.pch"))) == 1
assert all(path.read_bytes() == uncached.read_bytes() for path, _ in results)

for driver in ([], ["--driver-mode=dxc"]):
    arguments = (
        ["-T", "lib_6_3"] if driver
        else ["--target=dxil-pc-shadermodel6.3-library"]
    )
    result = subprocess.run(
        [compiler, *driver, *arguments, "-###", str(inputs / "shader.hlsl"),
         "-fhlsl-pch-cache-path=" + str(root / "driver-cache")],
        capture_output=True, text=True,
    )
    assert result.returncode == 0, result.stderr
    assert '"-fhlsl-pch-cache-path=' in result.stderr, result.stderr

(root / "not-a-directory").write_text("cannot create a cache here")
result = subprocess.run(
    [*base, "-fhlsl-pch-cache-path=" + str(root / "not-a-directory"),
     "-fsyntax-only", str(inputs / "empty.hlsl")],
    capture_output=True, text=True,
)
assert result.returncode != 0 and "unable to open output file" in result.stderr

//--- shader.hlsl
RWBuffer<float4> Output : register(u0);
groupshared int Counter;

vector<float, 4> test_vector(vector<float, 4> value) {
  int original;
  InterlockedAdd(Counter, 1, original);
  Output[0] = abs(value);
  return Output.Load(0);
}

matrix<float, 2, 2> test_matrix(matrix<float, 2, 2> value) {
  return value;
}

//--- empty.hlsl
// No declarations beyond the implicitly included default header.

//--- macros.hlsl
int macro_value() { return HEADER_CACHE_TEST; }

//--- compute.hlsl
RWBuffer<float4> Output : register(u0);
[numthreads(1, 1, 1)]
void main() { Output[0] = abs(Output[0]); }

//--- hlsl.h
#include "detail.h"

//--- detail-first.h
#define CACHED_VALUE 7

//--- detail-second.h
#define CACHED_VALUE 12345

//--- fixture.hlsl
int cached_value() { return CACHED_VALUE; }
