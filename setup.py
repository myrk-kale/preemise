import os
import re
import shutil
import subprocess
import sys
import sysconfig
import tempfile
from pathlib import Path

from setuptools import Extension, setup
from setuptools.command.build_ext import build_ext

evaluator = Path("src/evaluator")
internal = Path(sysconfig.get_path("include")) / "internal"
# Lets the compiler inline the runtime helpers copied in inline.h.
BASE_FLAGS = ["-fno-semantic-interposition"]


class ProfileGuidedBuild(build_ext):
    """Builds the extension twice: instrumented, then with the profile of
    src/evaluator/pgo_train.py. The official executable is built with PGO,
    and without it the evaluator loop loses ~10% to it. Any failure falls
    back to a plain optimized build. PREEMISE_PGO=0 disables the profile."""

    def build_extension(self, ext: Extension) -> None:
        self.force = True
        if os.environ.get("PREEMISE_PGO", "1") != "0":
            try:
                with tempfile.TemporaryDirectory() as tmp:
                    self._build_profiled(ext, Path(tmp))
                return
            except Exception as exc:  # noqa: BLE001 - any failure means no PGO
                print(f"preemise: PGO build failed ({exc}); building without profile")
        self._compile(ext, [], [])

    def _compile(self, ext: Extension, cflags: list[str], ldflags: list[str]) -> None:
        ext.extra_compile_args = BASE_FLAGS + cflags
        ext.extra_link_args = ldflags
        super().build_extension(ext)

    def _build_profiled(self, ext: Extension, tmp: Path) -> None:
        cc = self.compiler.compiler_so[0]
        version = subprocess.run(
            [cc, "--version"], capture_output=True, text=True, check=True
        ).stdout
        clang = "clang" in version
        if clang:
            profdata = self._llvm_profdata(version)
            gen = [f"-fprofile-instr-generate={tmp / '%p.profraw'}"]
            self._compile(ext, gen, gen)
        else:
            gen = ["-fprofile-generate", "-fprofile-update=atomic"]
            self._compile(ext, gen, gen)
        train = Path(__file__).parent / evaluator / "pgo_train.py"
        subprocess.run(
            [sys.executable, str(train), self.get_ext_fullpath(ext.name)], check=True
        )
        if clang:
            merged = tmp / "merged.profdata"
            subprocess.run(
                [
                    profdata,
                    "merge",
                    "-o",
                    str(merged),
                    *map(str, tmp.glob("*.profraw")),
                ],
                check=True,
            )
            use = [f"-fprofile-instr-use={merged}", "-Wno-profile-instr-unprofiled"]
            self._compile(ext, use + ["-Werror=profile-instr-out-of-date"], [])
        else:
            self._compile(
                ext,
                ["-fprofile-use", "-fprofile-partial-training", "-Wno-missing-profile"],
                [],
            )

    @staticmethod
    def _llvm_profdata(version: str) -> str:
        major = re.search(r"version (\d+)", version)
        names = [os.environ.get("LLVM_PROFDATA", "")]
        if major:
            names.append(f"llvm-profdata-{major.group(1)}")
        names.append("llvm-profdata")
        for name in filter(None, names):
            if path := shutil.which(name):
                return path
        if sys.platform == "darwin":
            found = subprocess.run(
                ["xcrun", "-f", "llvm-profdata"],
                check=False,
                capture_output=True,
                text=True,
            )
            if found.returncode == 0:
                return found.stdout.strip()
        raise RuntimeError("llvm-profdata not found")


setup(
    cmdclass={"build_ext": ProfileGuidedBuild},
    ext_modules=[
        Extension(
            "preemise._native",
            [
                "src/preemise/_native.c",
                "src/runtime/monitor.c",
                "src/runtime/iohook.c",
                "src/evaluator/eval.c",
            ],
            include_dirs=[str(internal)],
            depends=[
                "src/runtime/monitor.h",
                "src/runtime/iohook.h",
                *map(str, evaluator.rglob("*.h")),
            ],
        )
    ],
)
