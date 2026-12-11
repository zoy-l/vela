"""Embed canonical runtime helper implementations for native AOT inlining."""

from __future__ import annotations

import argparse
import ctypes
import json
import os
from pathlib import Path
import shlex
import subprocess
import tempfile


def command_arguments(command: str) -> list[str]:
    if os.name != "nt":
        return shlex.split(command)
    parse = ctypes.windll.shell32.CommandLineToArgvW
    parse.argtypes = [ctypes.c_wchar_p, ctypes.POINTER(ctypes.c_int)]
    parse.restype = ctypes.POINTER(ctypes.c_wchar_p)
    release = ctypes.windll.kernel32.LocalFree
    release.argtypes = [ctypes.c_void_p]
    release.restype = ctypes.c_void_p
    count = ctypes.c_int()
    values = parse(command, ctypes.byref(count))
    try:
        return [values[index] for index in range(count.value)]
    finally:
        release(ctypes.cast(values, ctypes.c_void_p))


def bitcode_command(entry: dict, compiler: Path, output: Path, dependencies: Path) -> list[str]:
    arguments = command_arguments(entry["command"])
    position = next(index for index, value in enumerate(arguments)
                    if Path(value).resolve() == compiler)
    arguments = arguments[position:]
    command = []
    index = 0
    while index < len(arguments):
        value = arguments[index]
        if value in {"/Fo", "-o", "-MF", "-MT", "-MQ"}:
            index += 2
            continue
        if value.startswith("/Fo") or value in {"/showIncludes", "-MD", "-MMD", "-MP"}:
            index += 1
            continue
        command.append(value)
        index += 1
    if compiler.stem == "clang-cl":
        command += ["/clang:-emit-llvm", "/Fo" + str(output), "/clang:-MD",
                    "/clang:-MF", "/clang:" + str(dependencies)]
    else:
        command += ["-emit-llvm", "-o", str(output), "-MD", "-MF", str(dependencies)]
    return command


def dependency_paths(text: str, directory: Path) -> set[Path]:
    text = text.replace("\\\r\n", " ").replace("\\\n", " ")
    # GNU depfiles escape drive colons in targets; the rule separator precedes whitespace.
    separator = next(index for index, value in enumerate(text)
                     if value == ":" and (index == 0 or text[index - 1] != "\\")
                     and (index + 1 == len(text) or text[index + 1].isspace()))
    words = []
    word = []
    index = separator + 1
    while index < len(text):
        value = text[index]
        if value == "\\" and index + 1 < len(text):
            following = text[index + 1]
            if following.isspace() or following in "\\#:":
                word.append(following)
                index += 2
                continue
        if value == "$" and index + 1 < len(text) and text[index + 1] == "$":
            word.append("$")
            index += 2
            continue
        if value.isspace():
            if word:
                words.append("".join(word))
                word.clear()
        else:
            word.append(value)
        index += 1
    if word:
        words.append("".join(word))
    return {(directory / value).resolve() for value in words}


def depfile_escape(path: Path) -> str:
    return path.as_posix().replace("$", "$$").replace(" ", "\\ ").replace("#", "\\#").replace(":", "\\:")


def embedded_header(data: bytes, roots: list[str], identity: str) -> str:
    lines = ["#pragma once", "", "#include <array>", "#include <string_view>", "",
             "namespace vela::compiler::native::helper_resource {", "",
             f"inline constexpr std::array<char, {len(data)}> kBitcode = {{"]
    for index in range(0, len(data), 16):
        lines.append("    " + ", ".join(f"'\\x{value:02x}'" for value in data[index:index + 16]) + ",")
    lines += ["};", "", f"inline constexpr std::array<std::string_view, {len(roots)}> kRoots = {{"]
    lines += ["    " + json.dumps(value) + "," for value in roots]
    lines += ["};", "", "inline constexpr std::string_view kBuildIdentity = "
              + json.dumps(identity) + ";", "", "}  // namespace vela::compiler::native::helper_resource", ""]
    return "\n".join(lines)


def build(arguments: argparse.Namespace) -> None:
    database = arguments.compilation_database.resolve()
    compiler = arguments.compiler.resolve(strict=True)
    output = arguments.output.resolve()
    depfile = arguments.depfile.resolve()
    entries = json.loads(database.read_text(encoding="utf-8"))
    sources = [source.resolve(strict=True) for source in arguments.source]
    dependencies = {database, compiler, arguments.linker.resolve(strict=True),
                    arguments.optimizer.resolve(strict=True), Path(__file__).resolve()}
    objects = []
    with tempfile.TemporaryDirectory(prefix="vela-runtime-bitcode-") as temporary:
        work = Path(temporary)
        for index, source in enumerate(sources):
            entry, = [entry for entry in entries
                       if (Path(entry["directory"]) / entry["file"]).resolve() == source]
            directory = Path(entry["directory"])
            bitcode = work / f"helper-{index}.bc"
            includes = work / f"helper-{index}.d"
            subprocess.run(bitcode_command(entry, compiler, bitcode, includes),
                           cwd=directory, check=True)
            dependencies.update(dependency_paths(includes.read_text(encoding="utf-8"), directory))
            objects.append(bitcode)
        linked = work / "linked.bc"
        selected = work / "helpers.bc"
        subprocess.run([str(arguments.linker), *map(str, objects), "-o", str(linked)], check=True)
        # GlobalDCE 同时追踪调用与函数地址依赖，保留回调及其所有权管理函数。
        subprocess.run([str(arguments.optimizer), "-passes=internalize,globaldce",
                        "-internalize-public-api-list=" + ",".join(arguments.root), str(linked),
                        "-o", str(selected)], check=True)
        content = embedded_header(selected.read_bytes(), arguments.root, arguments.build_identity)
        output.parent.mkdir(parents=True, exist_ok=True)
        depfile.parent.mkdir(parents=True, exist_ok=True)
        target = Path(os.path.relpath(output, database.parent))
        depfile.write_text(depfile_escape(target) + ": "
                           + " ".join(depfile_escape(path) for path in sorted(dependencies)) + "\n",
                           encoding="utf-8", newline="\n")
        with tempfile.NamedTemporaryFile(mode="w", encoding="utf-8", newline="\n",
                                         dir=output.parent, delete=False) as staged:
            staged.write(content)
            staged_path = Path(staged.name)
        try:
            staged_path.replace(output)
        finally:
            staged_path.unlink(missing_ok=True)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compilation-database", type=Path, required=True)
    parser.add_argument("--compiler", type=Path, required=True)
    parser.add_argument("--linker", type=Path, required=True)
    parser.add_argument("--optimizer", type=Path, required=True)
    parser.add_argument("--source", type=Path, action="append", required=True)
    parser.add_argument("--root", action="append", required=True)
    parser.add_argument("--build-identity", required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--depfile", type=Path, required=True)
    build(parser.parse_args())


if __name__ == "__main__":
    main()
