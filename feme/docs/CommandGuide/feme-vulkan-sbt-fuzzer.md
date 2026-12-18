# `feme-vulkan-sbt-fuzzer` — fuzzer for Vulkan shader binding tables

## SYNOPSIS

```shell
feme-vulkan-sbt-fuzzer [libFuzzer options] [corpus dir...]
```

## DESCRIPTION

`feme-vulkan-sbt-fuzzer` is a [libFuzzer](../../../llvm/docs/LibFuzzer.md)
harness for the ICD's `vkCmdTraceRaysKHR`, `vkCmdTraceRaysIndirectKHR` and
`vkCmdTraceRaysIndirect2KHR` commands (see "Ray tracing pipelines" in
[FeMeVulkanDesign.md](../FeMeVulkanDesign.md)), driven through the real
entry points and a real queue submit. Everything a trace reads from the
shader binding table is application-controlled: the region addresses,
strides and sizes, the shader group handles in each record (which may be
forged, stale, from another pipeline, or partly overwritten), the shader
record data after them, and the indirect argument address. None of it may
make the ICD read outside a live, addressable buffer, run a shader the
record does not name, or run a group from the wrong table (such as a miss
shader as ray generation).

Each input is a 64-byte parameter header followed by a payload copied into a
64 KiB addressable shader binding table buffer. The header selects the
command, the four regions (in the table, past its end, before its start,
null, or a raw address), where up to four real group handles (including a
second, identical pipeline's hit group handle) are placed, the launch size,
and the indirect argument address. The pipeline is the Vulkan unit tests'
ray generation / miss / closest-hit pipeline over a one-triangle scene. Each
iteration checks that handles round-trip, that `vkQueueWaitIdle` succeeds
(data-dependent undefined behavior skips the trace rather than losing the
device), and that the device-address registry is unchanged.

This tool is a testing-only entry point; it is not intended for end users and
has no CLI options of its own — all options come from libFuzzer itself. It is
only built when a Vulkan SDK is found (`FEME_ENABLE_VULKAN`, the default),
and sets `FEME_VULKAN_EXPERIMENTAL_RAY_TRACING=1` for itself.

## BUILDING

As for `feme-vulkan-pipeline-cache-fuzzer` (see
[feme-vulkan-pipeline-cache-fuzzer.md](feme-vulkan-pipeline-cache-fuzzer.md)),
a plain build produces a **dummy** binary (`DummySBTFuzzer.cpp`) that runs
`LLVMFuzzerTestOneInput` once per file argument; configure with
`-DLLVM_USE_SANITIZER=Address -DLLVM_USE_SANITIZE_COVERAGE=On` for a real
libFuzzer binary.

## EXAMPLES

Seed a corpus from the checked-in seeds (one per command and per hostile
table shape) and fuzz:

```shell
mkdir -p corpus
cp <feme-source-dir>/tools/feme-vulkan-sbt-fuzzer/seed-corpus/* corpus/
feme-vulkan-sbt-fuzzer corpus
```

`ninja check-feme-fuzz` runs it for a bounded number of iterations over the
seed corpus.

## EXIT STATUS

Standard libFuzzer conventions: non-zero if a crash, timeout, sanitizer error
or failed check is found.