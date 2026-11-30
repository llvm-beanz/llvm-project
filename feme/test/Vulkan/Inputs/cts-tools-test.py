# Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
# See https://llvm.org/LICENSE.txt for license information.
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

import contextlib
import importlib.util
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch


sys.dont_write_bytecode = True
spec = importlib.util.spec_from_file_location("cts", sys.argv.pop(1))
cts = importlib.util.module_from_spec(spec)
spec.loader.exec_module(cts)


class CTSToolsTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="cts tools ")
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name).resolve()
        self.config_path = self.root / "settings.json"
        self.cts_dir = self.root / "CTS"
        self.build_dir = self.cts_dir / "build"
        self.module = self.build_dir / "external/vulkancts/modules/vulkan"
        self.module.mkdir(parents=True)
        (self.cts_dir / "CMakeLists.txt").touch()
        source = self.cts_dir / "external/vulkancts/modules/vulkan/CMakeLists.txt"
        source.parent.mkdir(parents=True)
        source.touch()
        self.library = self.root / "libfeme_vulkan"
        self.library.touch()
        self.manifest = self.root / "feme_icd.json"
        self.manifest.write_text(
            json.dumps({"ICD": {"library_path": str(self.library)}}),
            encoding="utf-8",
        )
        self.config = {
            "cts_dir": str(self.cts_dir),
            "build_dir": str(self.build_dir),
            "build_config": "Release",
            "icd_manifest": str(self.manifest),
            "loader": str(self.library),
            "run_dir": str(self.root / "results"),
        }

    def args(self, *args):
        return cts.parser().parse_args(["--config", str(self.config_path), *args])

    def test_worker_count_defaults_to_all_logical_cpus(self):
        with patch.object(cts.os, "cpu_count", return_value=24):
            self.assertEqual(self.args("run").workers, 24)
            self.assertEqual(self.args("configure").jobs, 24)
            self.assertEqual(self.args("build").jobs, 24)
            self.assertEqual(self.args("run", "-j", "3").workers, 3)
            self.assertEqual(self.args("run", "--workers", "4").workers, 4)
            self.assertEqual(self.args("configure", "--jobs", "2").jobs, 2)
            self.assertEqual(self.args("build", "-j", "5").jobs, 5)
        with patch.object(cts.os, "cpu_count", return_value=None):
            self.assertEqual(self.args("run").workers, 1)
            self.assertEqual(self.args("configure").jobs, 1)
            self.assertEqual(self.args("build").jobs, 1)

    def test_configure_with_automatic_paths(self):
        manifest = self.root / "build-rel/tools/feme/tools/feme-vulkan/feme_icd.json"
        manifest.parent.mkdir(parents=True)
        manifest.write_text(self.manifest.read_text(encoding="utf-8"), encoding="utf-8")
        args = self.args("configure", "--cts-dir", str(self.cts_dir))
        with patch.object(cts, "LLVM_ROOT", self.root), patch.object(
            cts, "find_loader", return_value=str(self.library)
        ), patch.object(cts, "execute") as execute, contextlib.redirect_stdout(
            io.StringIO()
        ):
            cts.configure(args)
        config = cts.load_config(self.config_path)
        self.assertEqual(config["build_dir"], str(self.cts_dir / "build"))
        self.assertEqual(config["icd_manifest"], str(manifest))
        self.assertEqual(config["run_dir"], str(self.cts_dir / "run/feme"))
        self.assertEqual(execute.call_count, 2)

    def test_native_architecture_and_platform_commands(self):
        cases = [
            ("Linux", "aarch64", "DE_CPU_ARM_64"),
            ("Linux", "armv7l", "DE_CPU_ARM"),
            ("Linux", "i686", "DE_CPU_X86"),
            ("Linux", "x86_64", "DE_CPU_X86_64"),
            ("Darwin", "arm64", "DE_CPU_ARM_64"),
            ("Darwin", "x86_64", "DE_CPU_X86_64"),
            ("Windows", "AMD64", "DE_CPU_X86_64"),
            ("Windows", "ARM64", "DE_CPU_ARM_64"),
        ]
        for system, machine, cpu in cases:
            with self.subTest(system=system, machine=machine):
                with patch.object(
                    cts.platform, "system", return_value=system
                ), patch.object(
                    cts.platform, "machine", return_value=machine
                ), patch.object(
                    cts.shutil, "which", return_value=None
                ):
                    command = cts.configure_command(
                        self.args("configure"), self.cts_dir, self.build_dir
                    )
                self.assertIn(f"-DDE_CPU={cpu}", command)
                self.assertIn(
                    "-DDEQP_TARGET=" + ("osx" if system == "Darwin" else "default"),
                    command,
                )
                if system == "Darwin":
                    self.assertIn(f"-DCMAKE_OSX_ARCHITECTURES={machine}", command)

    def test_visual_studio_architecture_and_cmake_overrides(self):
        args = self.args(
            "configure",
            "-G",
            "Visual Studio 17 2022",
            "--arch",
            "arm64",
            "--cmake-arg=-DDEQP_TARGET=custom",
        )
        with patch.object(cts.platform, "system", return_value="Windows"):
            command = cts.configure_command(args, self.cts_dir, self.build_dir)
        self.assertEqual(command[command.index("-A") + 1], "ARM64")
        self.assertEqual(command[-1], "-DDEQP_TARGET=custom")

    def test_existing_generator_is_preserved(self):
        (self.build_dir / "CMakeCache.txt").touch()
        with patch.object(cts.shutil, "which", return_value="/tools/ninja"):
            command = cts.configure_command(
                self.args("configure"), self.cts_dir, self.build_dir
            )
        self.assertNotIn("-G", command)

    def test_configure_build_save_and_failure(self):
        args = self.args(
            "configure",
            "--cts-dir",
            str(self.cts_dir),
            "--icd-manifest",
            str(self.manifest),
            "--loader",
            str(self.library),
            "--fetch-deps",
            "-j",
            "2",
        )
        with patch.object(cts, "execute") as execute:
            with contextlib.redirect_stdout(io.StringIO()):
                cts.configure(args)
        self.assertEqual(execute.call_count, 3)
        self.assertEqual(execute.call_args_list[0].args[0][0], sys.executable)
        build_command = execute.call_args_list[2].args[0]
        self.assertIn("--config", build_command)
        self.assertEqual(build_command[-2:], ["--parallel", 2])
        config = cts.load_config(self.config_path)
        self.assertEqual(config["build_dir"], str(self.build_dir))
        self.assertEqual(config["icd_manifest"], str(self.manifest))
        old_config = self.config_path.read_text(encoding="utf-8")
        with patch.object(
            cts, "execute", side_effect=subprocess.CalledProcessError(2, ["cmake"])
        ):
            with self.assertRaises(subprocess.CalledProcessError):
                cts.configure(args)
        self.assertEqual(self.config_path.read_text(encoding="utf-8"), old_config)

    def test_multiconfig_runtime_and_selections(self):
        executable = self.module / "Release/deqp-vk.exe"
        executable.parent.mkdir()
        executable.touch()
        case_list = self.root / "case list.txt"
        case_list.write_text("dEQP-VK.api.smoke.triangle\n", encoding="utf-8")
        tests = [
            [],
            ["--case", "a.*", "--case", "b"],
            ["--case-list", str(case_list)],
            ["--all"],
        ]

        def finish_run(command, **kwargs):
            output = Path(command[command.index("--output-dir") + 1])
            (output / "report.txt").write_text("Completed cases: 1\n", encoding="utf-8")

        for arguments in tests:
            with self.subTest(arguments=arguments):
                with patch.object(
                    cts.platform, "system", return_value="Windows"
                ), patch.object(
                    cts, "execute", side_effect=finish_run
                ) as execute, patch.object(
                    cts,
                    "enumerate_cases",
                    return_value=["dEQP-VK.api.smoke.triangle"],
                ) as enumerate_cases, patch.dict(
                    os.environ, {"VK_DRIVER_FILES": "other-driver"}
                ), contextlib.redirect_stdout(
                    io.StringIO()
                ):
                    cts.run(self.args("run", *arguments), self.config)
                    self.assertEqual(os.environ["VK_DRIVER_FILES"], "other-driver")
                command = execute.call_args.args[0]
                self.assertEqual(command[0], sys.executable)
                self.assertEqual(command[command.index("--deqp-vk") + 1], executable)
                self.assertEqual(command[command.index("--cwd") + 1], self.module)
                self.assertIn("--fail-on-error", command)
                self.assertEqual(
                    enumerate_cases.call_count, 0 if "--case-list" in arguments else 1
                )
                env = execute.call_args.kwargs["env"]
                self.assertEqual(env["VK_DRIVER_FILES"], str(self.manifest))
                self.assertEqual(env["VK_ICD_FILENAMES"], str(self.manifest))
                output = Path(command[command.index("--output-dir") + 1])
                self.assertTrue(output.is_dir())
                self.assertEqual(
                    (output / "cases.txt").read_text(encoding="utf-8"),
                    "dEQP-VK.api.smoke.triangle\n",
                )

    def test_enumeration_filters_and_package_exports(self):
        executable = self.module / "deqp-vk"
        for arguments, selection in [
            ([], ["--deqp-case=dEQP-VK.api.smoke.*"]),
            (["--case", "a.*", "--case", "b"], ["--deqp-case=a.*,b"]),
            (["--all"], []),
        ]:
            with self.subTest(arguments=arguments):
                output = self.root / str(len(arguments))
                output.mkdir()

                def export_cases(command, **kwargs):
                    (output / "dEQP-VK-cases.txt").write_text(
                        "GROUP: dEQP-VK.api\nTEST: dEQP-VK.api.smoke.triangle\n",
                        encoding="utf-8",
                    )

                with patch.object(
                    cts, "execute", side_effect=export_cases
                ) as execute, contextlib.redirect_stdout(io.StringIO()):
                    cases = cts.enumerate_cases(
                        self.args("run", *arguments),
                        executable,
                        self.module,
                        {},
                        "loader",
                        output,
                    )
                self.assertEqual(cases, ["dEQP-VK.api.smoke.triangle"])
                command = execute.call_args.args[0]
                self.assertEqual(command[5:], selection)
                self.assertIn(
                    "--deqp-caselist-export-file="
                    + str(output / "${packageName}-cases.txt"),
                    command,
                )
                self.assertEqual(execute.call_args.kwargs["timeout"], 7200)
                self.assertEqual(execute.call_args.kwargs["cwd"], self.module)

    def test_parallel_recovery_and_serial_verification_end_to_end(self):
        inputs = Path(__file__).resolve().parent
        fake = inputs / "fake-deqp-vk.py"
        self.config_path.write_text(json.dumps(self.config), encoding="utf-8")
        with patch.object(
            cts, "runtime", return_value=(fake, self.module, os.environ.copy())
        ), contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(
            io.StringIO()
        ):
            status = cts.main(
                [
                    "--config",
                    str(self.config_path),
                    "run",
                    "--case-list",
                    str(inputs / "run-vulkan-cts-cases.txt"),
                    "--workers",
                    "2",
                    "--batch-size",
                    "2",
                    "--recovery-batch-sizes",
                    "1",
                    "--batch-timeout",
                    "10",
                    "--final-timeout",
                    "10",
                ]
            )
        self.assertEqual(status, 1)
        output = next(Path(self.config["run_dir"]).iterdir())
        report = (output / "report.txt").read_text(encoding="utf-8")
        self.assertIn("Unrun cases: 0\n", report)
        self.assertIn("  Pass: 3\n", report)
        self.assertIn("  Fail: 1\n", report)
        self.assertIn("dEQP-VK.x.flaky: Fail -> Pass", report)
        self.assertEqual(
            (output / "verified-failures.txt").read_text(encoding="utf-8"),
            "dEQP-VK.x.fail\n",
        )
        self.assertTrue(list((output / "lists").glob("recovery-*.txt")))
        for path in (output / "lists").glob("verify-*.txt"):
            self.assertEqual(len(path.read_text(encoding="utf-8").splitlines()), 1)

    def test_invalid_run_controls(self):
        for option, value in [
            ("--workers", "0"),
            ("--batch-size", "-1"),
            ("--batch-timeout", "nan"),
            ("--final-timeout", "inf"),
            ("--final-timeout", "0"),
            ("--recovery-batch-sizes", "20,200,1"),
            ("--recovery-batch-sizes", "20,0"),
            ("--recovery-batch-sizes", "20,2"),
        ]:
            with self.subTest(option=option, value=value), contextlib.redirect_stderr(
                io.StringIO()
            ), self.assertRaises(SystemExit):
                self.args("run", option + "=" + value)
        with self.assertRaisesRegex(ValueError, "use CTS runner selectors"):
            cts.validate_run_args(self.args("run", "--cts-arg=--deqp-case=*"))
        executable = self.module / "deqp-vk"
        executable.touch()
        with patch.object(
            cts, "runtime", return_value=(executable, self.module, {})
        ), patch.object(
            cts, "enumerate_cases", return_value=[]
        ), contextlib.redirect_stdout(
            io.StringIO()
        ), self.assertRaisesRegex(
            ValueError, "No CTS cases"
        ):
            cts.run(self.args("run"), self.config)
        case_list = self.root / "duplicates.txt"
        case_list.write_text("dEQP-VK.x\n" * 2, encoding="utf-8")
        with patch.object(
            cts, "runtime", return_value=(executable, self.module, {})
        ), contextlib.redirect_stdout(io.StringIO()), self.assertRaisesRegex(
            ValueError, "duplicate case names"
        ):
            cts.run(self.args("run", "--case-list", str(case_list)), self.config)

    def test_loader_discovery_and_missing_macos_loader(self):
        sdk = self.root / "sdk"
        library = sdk / "lib/libvulkan.dylib"
        library.parent.mkdir(parents=True)
        library.touch()
        with patch.object(cts.platform, "system", return_value="Darwin"), patch.dict(
            os.environ, {"VULKAN_SDK": str(sdk)}
        ):
            self.assertEqual(cts.find_loader(None), str(library))
        with patch.object(cts.platform, "system", return_value="Darwin"), patch.dict(
            os.environ, {"VULKAN_SDK": ""}
        ), patch.object(cts.ctypes.util, "find_library", return_value=None):
            with self.assertRaisesRegex(ValueError, "Vulkan loader not found"):
                cts.find_loader(None)

    def test_missing_icd_library_and_exit_status(self):
        self.library.unlink()
        with self.assertRaisesRegex(ValueError, "Required file not found"):
            cts.validate_manifest(self.manifest)
        self.config_path.write_text(json.dumps(self.config), encoding="utf-8")
        with patch.object(
            cts, "build", side_effect=subprocess.CalledProcessError(7, ["cmake"])
        ), contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(cts.main(["--config", str(self.config_path), "build"]), 7)
        with contextlib.redirect_stderr(io.StringIO()):
            missing = self.root / "absent.json"
            self.assertEqual(cts.main(["--config", str(missing), "run"]), 1)


if __name__ == "__main__":
    unittest.main()
