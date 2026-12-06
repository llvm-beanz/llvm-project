#!/usr/bin/env python3
"""Enumerates every non-disabled `VK_KHR_*`/`VK_EXT_*` extension `vk.xml`
declares and cross-checks it against what this ICD actually advertises (see
feme/docs/VulkanExtensionInventory.md), the same "read the registry directly,
don't re-derive the list by hand" discipline
`vk_gen_feature_inventory.py`/`vk_gen_entrypoints.py` already use.

A `KHR`/`EXT`-suffixed extension is one of four states here, never a bare
yes/no:

- **Advertised**: `PhysicalDeviceInfo.cpp`'s `getSupportedDeviceExtensions`
  lists it by name (`--advertised` file).
- **Implemented (core, not advertised by name)**: its functionality exists
  through a core `VK_VERSION_1_x` entry point this ICD's `apiVersion`
  already promotes it into, but the extension's own name is never listed
  (`--core-promoted` file) -- a real Vulkan-legal state (an app using the
  core name gets the real implementation regardless), distinct from either
  of the other two.
- **Planned (in scope, not implemented)**: the manifest still tracks it
  as unfinished, possibly partially implemented, inside the declared
  conformance scope (full Vulkan 1.4 including
  graphics and ray tracing, see feme/docs/FeMeVulkanDesign.md) and has an
  assigned roadmap row (`--planned` file). Distinguishing this from the
  state below is the whole point of the file this script generates: an
  unimplemented extension inside the scope is a tracked gap, while one
  outside it is a deliberate non-goal.
- **Not implemented**: none of the above -- and, unless its note says
  otherwise, outside the declared scope rather than merely unfinished.

Usage:
    vk_gen_extension_inventory.py <vk.xml> \
        --advertised <file> --core-promoted <file> [--planned <file>] \
        [--complexity <file>] \
        [-o <output.md>]

`--advertised`/`--core-promoted`/`--planned` each name a file listing one
`name` or `name = note` per line ('#' comments allowed), the same format
`vk_gen_feature_inventory.py`'s own `--advertised-*` files already use.

`--complexity` optionally adds a column from a `name = S/M/L/XL/NP/N/A`
manifest. Advertised and core-implemented extensions always receive N/A.
Every other registry extension must have an explicit estimate. Entries for
older registry revisions may be retained; they do not add output rows.
"""

import argparse
import xml.etree.ElementTree as ET


def supported_extensions(root, prefix):
    """Returns the sorted list of non-disabled extension names `vk.xml`
    declares starting with \\p prefix ("VK_KHR_" or "VK_EXT_") -- excluding
    anything `supported="disabled"` (withdrawn/never-shipped) or missing
    "vulkan" from its `supported` list (e.g. a VulkanSC-only extension)."""
    names = []
    for extension in root.findall("./extensions/extension"):
        name = extension.get("name")
        if not name.startswith(prefix):
            continue
        supported = extension.get("supported", "").split(",")
        if "vulkan" not in supported:
            continue
        names.append(name)
    return sorted(names)


def read_names(path):
    """Reads a `--advertised`/`--core-promoted` file: one `name` or
    `name = note` per line ('#' comments allowed). Returns {name: note}."""
    if not path:
        return {}
    names = {}
    with open(path) as f:
        for line in f:
            line = line.split("#", 1)[0].strip()
            if not line:
                continue
            name, _, note = line.partition("=")
            names[name.strip()] = note.strip()
    return names


def render(extensions, advertised, core_promoted, planned, complexities=None):
    lines = [
        ("| Extension | Status | Complexity | Note |"
         if complexities is not None else "| Extension | Status | Note |"),
        "|---|---|---|---|" if complexities is not None else "|---|---|---|",
    ]
    for name in extensions:
        if name in advertised:
            status = "Advertised"
            note = advertised[name]
        elif name in core_promoted:
            status = "Implemented (core, not advertised by name)"
            note = core_promoted[name]
        elif name in planned:
            status = "Planned (in scope, not implemented)"
            note = planned[name]
        else:
            status = "Not implemented"
            note = ""
        if complexities is None:
            lines.append(f"| `{name}` | {status} | {note} |")
            continue
        complexity = (
            "N/A" if name in advertised or name in core_promoted
            else complexities[name]
        )
        lines.append(f"| `{name}` | {status} | {complexity} | {note} |")
    return "\n".join(lines) + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("vk_xml", help="Path to Vulkan-Headers' vk.xml")
    parser.add_argument(
        "--advertised",
        required=True,
        help="Path to a file listing extension names "
        "getSupportedDeviceExtensions advertises by name, one per line",
    )
    parser.add_argument(
        "--core-promoted",
        required=True,
        help="Path to a file listing extension names implemented through a "
        "core VK_VERSION_1_x entry point but not advertised by name, one "
        "per line",
    )
    parser.add_argument(
        "--planned",
        help="Path to a file listing extension names that are in scope for "
        "this ICD's declared conformance target and have an assigned "
        "roadmap row, but are not implemented, one per line",
    )
    parser.add_argument(
        "--complexity",
        help="Path to a name = S/M/L/XL/NP/N/A implementation-complexity "
        "manifest; adds a column and requires an estimate for every "
        "extension not advertised or implemented in core",
    )
    parser.add_argument(
        "-o",
        "--output",
        help="Path to write the generated Markdown table to (defaults to "
        "stdout)",
    )
    args = parser.parse_args()

    tree = ET.parse(args.vk_xml)
    root = tree.getroot()
    extensions = sorted(
        supported_extensions(root, "VK_KHR_") + supported_extensions(root, "VK_EXT_")
    )

    advertised = read_names(args.advertised)
    core_promoted = read_names(args.core_promoted)
    planned = read_names(args.planned)

    unknown = (set(advertised) | set(core_promoted) | set(planned)) - set(
        extensions
    )
    if unknown:
        raise SystemExit(
            "vk_gen_extension_inventory.py: --advertised/--core-promoted/"
            "--planned list names that are not a non-disabled "
            "VK_KHR_*/VK_EXT_* extension in vk.xml: "
            + ", ".join(sorted(unknown))
        )
    overlap = (
        (set(advertised) & set(core_promoted))
        | (set(advertised) & set(planned))
        | (set(core_promoted) & set(planned))
    )
    if overlap:
        raise SystemExit(
            "vk_gen_extension_inventory.py: an extension may hold only one "
            "status, but --advertised/--core-promoted/--planned name the "
            "same one more than once: " + ", ".join(sorted(overlap))
        )

    complexities = None
    if args.complexity:
        complexities = read_names(args.complexity)
        invalid = {
            name for name, estimate in complexities.items()
            if estimate not in {"S", "M", "L", "XL", "NP", "N/A"}
        }
        if invalid:
            raise SystemExit(
                "vk_gen_extension_inventory.py: invalid complexity "
                "(expected S/M/L/XL/NP/N/A): " + ", ".join(sorted(invalid))
            )
        missing = (
            set(extensions) - set(advertised) - set(core_promoted)
            - set(complexities)
        )
        if missing:
            raise SystemExit(
                "vk_gen_extension_inventory.py: missing complexity: "
                + ", ".join(sorted(missing))
            )

    output = render(
        extensions, advertised, core_promoted, planned, complexities
    )
    if args.output:
        with open(args.output, "w") as f:
            f.write(output)
    else:
        print(output, end="")


if __name__ == "__main__":
    main()
