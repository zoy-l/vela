"""Check native runtime helper build flags and Ninja dependency ownership."""

from __future__ import annotations

import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest

from tools.native_runtime_bitcode import bitcode_command, dependency_paths


def quoted(arguments: list[str]) -> str:
    return subprocess.list2cmdline(arguments) if os.name == "nt" else shlex.join(arguments)


class NativeRuntimeBitcodeTest(unittest.TestCase):
    def test_clang_cl_keeps_runtime_abi_and_isa_flags(self) -> None:
        directory = Path(tempfile.gettempdir()) / "Vela query flags"
        compiler = (directory / "clang-cl.exe").resolve()
        flags = ["/c", "source.cc", "/Fo", "old.obj", "/showIncludes", "/MT",
                 "-D_ITERATOR_DEBUG_LEVEL=0", "/clang:-O3", "/clang:-mcx16",
                 "-Iinclude directory"]
        entry = {"command": quoted([str(directory / "sccache.exe"), str(compiler), *flags])}
        output = directory / "query.bc"
        depfile = directory / "query.d"
        command = bitcode_command(entry, compiler, output, depfile)
        self.assertEqual(command[0], str(compiler))
        for flag in ["/MT", "-D_ITERATOR_DEBUG_LEVEL=0", "/clang:-O3", "/clang:-mcx16",
                     "-Iinclude directory"]:
            self.assertIn(flag, command)
        self.assertNotIn("old.obj", command)
        self.assertNotIn("/showIncludes", command)
        self.assertIn("/Fo" + str(output), command)
        self.assertIn("/clang:-emit-llvm", command)
        self.assertIn("/clang:" + str(depfile), command)

    def test_posix_output_and_dependencies_do_not_overwrite_runtime_objects(self) -> None:
        directory = Path(tempfile.gettempdir()) / "Vela query flags"
        compiler = (directory / "clang++").resolve()
        arguments = [str(compiler), "-c", "source.cc", "-o", "runtime.o", "-MD", "-MF",
                     "runtime.o.d", "-O3", "-fno-exceptions", "-std=c++23"]
        output = directory / "query.bc"
        dependencies = directory / "query.d"
        command = bitcode_command({"command": quoted(arguments)}, compiler, output, dependencies)
        self.assertNotIn("runtime.o", command)
        self.assertNotIn("runtime.o.d", command)
        self.assertIn("-O3", command)
        self.assertIn("-fno-exceptions", command)
        self.assertEqual(command.count("-MD"), 1)
        self.assertEqual(command.count("-MF"), 1)
        self.assertEqual(command[-6:], ["-emit-llvm", "-o", str(output), "-MD", "-MF",
                                       str(dependencies)])

    def test_depfiles_keep_spaces_hashes_dollars_drive_colons_and_backslashes(self) -> None:
        directory = Path(tempfile.gettempdir())
        contents = ("C\\:/build/query.bc: source.cc header\\ name.h hash\\#name.h "
                    "money$$name.h \\\r\n C\\:/sdk/include.h C:\\sdk\\other.h\n")
        expected = {"source.cc", "header name.h", "hash#name.h", "money$name.h",
                    "C:/sdk/include.h", "C:\\sdk\\other.h"}
        self.assertEqual(dependency_paths(contents, directory),
                         {(directory / name).resolve() for name in expected})


if __name__ == "__main__":
    unittest.main()
