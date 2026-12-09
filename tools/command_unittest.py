"""Run source tools and the debugger through the shipped Vela executable."""

from __future__ import annotations

from pathlib import Path
import json
import re
import subprocess
import unittest

from tools.config import ROOT
from tools.program_fixtures import (OUTPUT_FAILURE_SOURCE, PENDING_OUTPUT_PREFIX, PENDING_SOURCE,
                                    PROGRAM_CASES)
from tools.test_support import (CommandTestCase, build_diagnostics, closed_output_command,
                                compilation_diagnostics,
                                pending_command)


class CommandTest(CommandTestCase):
    def setUp(self) -> None:
        super().setUp()
        self.entry = self.directory / "main.vela"

    def write_entry(self, source: str) -> None:
        self.entry.write_text(source, encoding="utf-8", newline="\n")

    def format_and_document(self, signature: str) -> None:
        self.write_entry(self.invoke("fmt", self.entry).stdout)
        self.invoke("fmt", "--check", self.entry)
        output = self.directory / "api.md"
        self.invoke("doc", self.entry, output)
        self.assertIn(signature, output.read_text(encoding="utf-8"))

    def cached_run(self, code: int = 0) -> subprocess.CompletedProcess:
        first = self.invoke("run", self.entry, code=code)
        cache = self.directory / ".cache" / "vela" / "native" / "run"
        files = list(cache.glob("*.vlobj"))
        self.assertEqual(len(files), 1)
        artifact = files[0]
        contents = artifact.read_bytes()
        modified = artifact.stat().st_mtime_ns
        cached = self.invoke("run", self.entry, code=code)
        self.assertEqual(cached.stdout, first.stdout)
        self.assertEqual(compilation_diagnostics(cached.stderr),
                         compilation_diagnostics(first.stderr))
        self.assertEqual(artifact.read_bytes(), contents)
        self.assertEqual(artifact.stat().st_mtime_ns, modified)
        return cached

    def test_all_example_templates_pass_check(self) -> None:
        examples = sorted((ROOT / "examples").rglob("*.vela"))
        self.assertTrue(examples, "no example templates found")
        for example in examples:
            with self.subTest(example=example.relative_to(ROOT).as_posix()):
                self.invoke("check", example)

    def test_run_reports_real_file_progress_without_changing_program_output(self) -> None:
        self.write("src/player.vela", "export func score(): int { return 42; }")
        self.write_entry("import 'src/player'; func main(): int { return score(); }")
        result = self.cached_run()
        self.assertEqual(result.stdout, "42\n")
        self.assertTrue(result.stderr.startswith("loading\n[1/2 · 50%] main.vela\n"
                                                "[2/2 · 100%] src/player.vela\nloading\n"))
        self.assertIn("[jit] generate LLVM IR 0/1\n", result.stderr)
        self.assertRegex(result.stderr, r"\[jit\] link 1/1 \(\d+\.\d+s\)\n")
        self.assertEqual(compilation_diagnostics(result.stderr), "")

    def test_compilation_progress_finishes_before_source_diagnostics(self) -> None:
        self.write_entry("func main(): int { return 'wrong'; }")
        result = self.invoke("run", self.entry, code=65)
        self.assertTrue(result.stderr.startswith("loading\n[1/1 · 100%] main.vela\nloading\n"))
        self.assertIn("error:", compilation_diagnostics(result.stderr))
        self.assertNotIn("\r", result.stderr)
        self.assertNotIn("\x1b", result.stderr)
        self.write_entry("func broken(")
        rejected = self.invoke("run", self.entry, code=65)
        self.assertTrue(rejected.stderr.startswith("loading\n"))
        self.assertNotIn("100%", rejected.stderr)
        self.assertIn("error:", compilation_diagnostics(rejected.stderr))

    def test_progress_prefix_does_not_consume_program_loading_messages(self) -> None:
        prefix = "loading\n[1/1 · 100%] main.vela\nloading\n"
        self.assertEqual(compilation_diagnostics(prefix + "loading\nprogram error\n"),
                         "loading\nprogram error\n")
        self.assertEqual(compilation_diagnostics("loading\nsource error\n"), "source error\n")
        self.assertEqual(compilation_diagnostics("native error\n"), "native error\n")
        self.assertEqual(compilation_diagnostics(prefix.replace("\n", "\r\n") + "program error\r\n"),
                         "program error\r\n")

    def test_build_diagnostics_preserves_interleaved_messages(self) -> None:
        diagnostic = "main.vela:1:1: warning: unused import\r\n"
        error = "vela: could not publish the image\r\n"
        output = ("[aot] frontend 0/1\r\n[aot] source 1/1 folder with spaces/main.vela\r\n"
                  + diagnostic + "[aot] frontend 1/1 (0.001s)\r\n" + error)
        self.assertEqual(build_diagnostics(output), diagnostic + error)

    def test_jit_cache_prepares_imported_code_without_executing_it(self) -> None:
        library = self.directory / "page.vela"
        library.write_text("export func page(): int { return 42; }\n",
                           encoding="utf-8", newline="\n")
        self.write_entry("import 'page'; func main(): int { print('executed'); return page(); }")
        cache = self.directory / "code-cache"
        first = self.invoke("jit-cache", self.entry, f"--code-cache={cache}")
        result = json.loads(first.stdout)
        self.assertIn(library.as_posix(), result["sources"])
        files = sorted(cache.glob("*.vlobj"))
        self.assertEqual(len(files), result["functions"])
        snapshot = lambda: [(path.read_bytes(), path.stat().st_mtime_ns) for path in files]
        previous = snapshot()
        repeated = self.invoke("jit-cache", self.entry, f"--code-cache={cache}")
        self.assertEqual(json.loads(repeated.stdout), result)
        self.assertEqual(snapshot(), previous)

    def test_native_object_integrity_survives_source_deletion(self) -> None:
        self.write_entry("export func main(): int { return 42; }")
        image = self.directory / "main.o"
        self.invoke("build", self.entry, "--emit=obj", "--export=main", "-o", image)
        self.entry.unlink()
        manifest = str(image) + ".aot.json"
        self.invoke("build", "--verify-manifest=" + manifest)
        data = bytearray(image.read_bytes())
        data[-1] ^= 1
        image.write_bytes(data)
        self.assertIn("different generation",
                      self.invoke("build", "--verify-manifest=" + manifest, code=65).stderr)

    def test_parallel_aot_build_reports_phases_and_partition_completion(self) -> None:
        self.write_entry("let value = 40; func read(): int { return value; } "
                         "export func main(): int { return read() + 2; }")
        output = self.directory / "parallel.o"
        result = self.invoke("build", self.entry, "--emit=obj", "--export=main", "--jobs=4",
                             "-o", output)
        self.assertEqual(result.stdout, "")
        phases = ["frontend 1/1", "prepare 1/1", "generate LLVM IR 1/1",
                  "create partitions 4/4", "optimize partitions 4/4", "merge partitions 1/1",
                  "optimize 1/1", "emit object 1/1", "publish 1/1", "build complete 1/1"]
        positions = [result.stderr.index("[aot] " + phase) for phase in phases]
        self.assertEqual(positions, sorted(positions))
        self.invoke("build", "--verify-manifest=" + str(output) + ".aot.json")

    def test_aot_build_rejects_invalid_worker_counts(self) -> None:
        self.write_entry("export func main(): int { return 42; }")
        for jobs in ("0", "-1", "abc", "4294967296", ""):
            with self.subTest(jobs=jobs):
                result = self.invoke("build", self.entry, "--emit=obj", "--export=main",
                                     "--jobs=" + jobs, "-o", self.directory / "invalid.o", code=64)
                self.assertIn("--jobs requires a positive integer", result.stderr)

    def test_check_reports_unused_parameters_in_imported_overrides_without_failing(self) -> None:
        library = self.directory / "widgets.vela"
        library.write_text(
            "export class Widget {\n"
            "  buildChildren(element: int, changed: bool): int { return changed ? element : 0; }\n"
            "}\n"
            "export class Child extends Widget {\n"
            "  override buildChildren(element: int, changed: bool): int { return 1; }\n"
            "}\n", encoding="utf-8", newline="\n")
        self.write_entry("import 'widgets'; func main(): int { return Child().buildChildren(1, true); }")
        result = self.invoke("check", self.entry)
        self.assertIn("checked ", result.stdout)
        self.assertEqual(result.stderr.count("warning: [unused_parameter]"), 2)
        self.assertIn(f"{library.as_posix()}:5:26: warning: [unused_parameter] parameter 'element' is never read",
                      result.stderr)
        self.assertIn("parameter 'changed' is never read", result.stderr)

    def test_check_counts_parameter_reads_in_defaults_captures_and_generic_definitions(self) -> None:
        self.write_entry("interface Reader { read(value: int): int; }\n"
                   "external func host(value: int): void;\n"
                   "func captured(value: int): () => int { return () => value; }\n"
                   "func defaults(first: int, second: int = first): int { return second; }\n"
                   "func ignored(_value: int): void {}\n"
                   "func written(value: int): void { value = 1; }\n"
                   "func shadowed(value: int): void { if (true) { const value = 1; print(value); } }\n"
                   "func generic<T>(value: T): void {}\n"
                   "func named(value: int): void {}\n"
                   "func main(): void { named(value: 1); generic(1); generic('text'); }\n")
        result = self.invoke("check", self.entry)
        self.assertEqual(result.stderr.count("warning: [unused_parameter]"), 4)
        self.assertNotIn("parameter 'first'", result.stderr)
        self.assertNotIn("parameter '_value'", result.stderr)

    def test_check_and_build_report_bound_unused_imports_without_failing(self) -> None:
        for name, source in (
                ("library", "export class Item {}"),
                ("types", "export class Box<T> { value: T; }"),
                ("spare", "export func execute(): void {}")):
            (self.directory / (name + ".vela")).write_text(source, encoding="utf-8", newline="\n")
        self.write_entry("import 'library' as used;\n"
                   "import 'library' as unused;\n"
                   "import 'library';\n"
                   "import 'types';\n"
                   "import 'spare';\n"
                   "class Holder { value: used.Item?; }\n"
                   "func identity<T>(value: Box<T>): Box<T> { return value; }\n"
                   "export func main(): void { const unused = 1; print(unused); }\n")
        image = self.directory / "unused-imports.o"
        for arguments in (("check", self.entry),
                          ("build", self.entry, "--emit=obj", "--export=main", "-o", image)):
            with self.subTest(command=arguments[0]):
                result = self.invoke(*arguments)
                self.assertEqual(result.stderr.count("warning: [unused_import]"), 3)
                for line in (2, 3, 5):
                    self.assertIn(f"{self.entry.as_posix()}:{line}:1: warning: [unused_import]",
                                  result.stderr)
                self.assertNotIn("unused import 'types'", result.stderr)

    def test_build_rejects_empty_target_support_and_manifest_paths(self) -> None:
        self.write_entry("export func main(): int { return 42; }")
        output = self.directory / "app.exe"
        invalid = self.invoke("build", self.entry, "--target-support=", "-o", output, code=64)
        self.assertIn("invalid build argument", invalid.stderr)
        self.assertFalse(output.exists())
        self.invoke("build", "--verify-manifest=", code=64)

    def test_corrupt_native_cache_is_recompiled_from_checked_source(self) -> None:
        self.write_entry("func main(): int { return 42; }")
        self.assertEqual(self.invoke("run", self.entry).stdout, "42\n")
        cache = next((self.directory / ".cache" / "vela" / "native" / "run").glob("*.vlobj"))
        original = cache.read_bytes()
        cache.write_bytes(b"corrupt")
        self.assertEqual(self.invoke("run", self.entry).stdout, "42\n")
        self.assertEqual(cache.read_bytes(), original)
        self.entry.unlink()
        self.invoke("run", self.entry, code=65)

    def test_nonempty_switch_fallthrough_is_a_source_error(self) -> None:
        self.write_entry("func main(): int { let value = 0; switch (1) { "
                         "case 1: value = 1; case 2: return 42; } return value; }")
        for arguments in [("check", self.entry), ("run", self.entry),
                          ("build", self.entry, "--emit=obj", "-o", self.directory / "invalid.o")]:
            with self.subTest(command=arguments[0]):
                result = self.invoke(*arguments, code=65)
                self.assertIn("error: non-empty switch branch must not fall through", result.stderr)
        self.assertFalse((self.directory / "invalid.o").exists())

    def test_dynamic_warnings_survive_cache_hits_and_project_errors_block_execution(self) -> None:
        self.write_entry("func main():int { const value:dynamic=42; return value; }")
        for arguments in [("check", self.entry), ("run", self.entry), ("run", self.entry),
                          ("doc", self.entry, self.directory / "api.md")]:
            result = self.invoke(*arguments)
            self.assertIn("warning: [implicit_dynamic_conversion]", result.stderr)
            if arguments[0] == "run":
                self.assertEqual(result.stdout, "42\n")
        (self.directory / "vela.json").write_text(
            '{"diagnostics":{"implicit_dynamic_conversion":"error"}}',
            encoding="utf-8", newline="\n")
        for arguments in [("check", self.entry), ("run", self.entry),
                          ("build", self.entry, "--emit=obj", "-o", self.directory / "rejected.o"),
                          ("doc", self.entry, self.directory / "rejected.md")]:
            result = self.invoke(*arguments, code=65)
            self.assertIn("error: [implicit_dynamic_conversion]", result.stderr)
        self.assertFalse((self.directory / "rejected.o").exists())
        self.assertFalse((self.directory / "rejected.md").exists())

    def test_byte_views_survive_async_suspension_and_typed_containers(self) -> None:
        self.write_entry("async func main(): Future<int> { "
                   "const data = ByteData.view(ByteArray(8)); data.setInt64(0,42); await 0; "
                   "const saved: ByteData[] = [data]; "
                   "for (let i = 0; i < 1000; i++) { const temporary = ByteArray(1024); } "
                   "return saved[0].getInt64(0); }")
        self.assertEqual(self.cached_run().stdout, "42\n")

    def test_program_lifecycle_and_result_output_survive_cache_hits(self) -> None:
        directory = self.directory
        for name, source, code, output in PROGRAM_CASES:
            with self.subTest(name=name):
                self.directory = directory / name
                self.directory.mkdir()
                self.entry = self.directory / "main.vela"
                self.write_entry(source)
                result = self.cached_run(code=code)
                self.assertEqual(result.stdout, output)
                if code == 1:
                    self.assertIn("at $lambda" if name == "reported_background_error" else "at main",
                                  result.stderr)
                else:
                    self.assertEqual(compilation_diagnostics(result.stderr), "")

    def test_full_case_mappings_match_pinned_ucd_inputs(self) -> None:
        data = (ROOT / "third_party/unicode_data/inputs/SpecialCasing.txt").read_text(encoding="utf-8")
        statements = []
        for line in data.splitlines():
            fields = [field.strip() for field in line.split("#", 1)[0].split(";")]
            if len(fields) < 5 or fields[4]:
                continue
            source = chr(int(fields[0], 16))
            for method, index in [("toLowerCase", 1), ("toUpperCase", 3)]:
                expected = "".join(chr(int(point, 16)) for point in fields[index].split())
                statements.append(f"if ('{source}'.{method}() != '{expected}') {{ return 1; }}")
        self.assertGreater(len(statements), 200)
        self.write_entry("func main(): int {\n" + "\n".join(statements) + "\nreturn 0; }")
        self.assertEqual(self.cached_run().stdout, "0\n")

    def test_byte_api_source_tools_and_cached_native_execution(self) -> None:
        self.write_entry("export func make(size: int): ByteData { return ByteData.view(ByteArray(size)); }\n"
                   "func main(): int { const view = make(4); view.setInt32(0,42); return view.getInt32(0); }")
        self.format_and_document("func make(size: int): ByteData")
        self.assertEqual(self.cached_run().stdout, "42\n")

    def test_pending_root_without_work_does_not_exit_or_report_idle(self) -> None:
        self.write_entry(PENDING_SOURCE)
        pending_command(self, [self.executable, "run", self.entry], PENDING_OUTPUT_PREFIX,
                        cwd=self.directory)

    def test_async_failure_keeps_throw_and_await_locations(self) -> None:
        self.write_entry("async func fail(): Future<int> { await 0; return 1 / 0; }\n"
                   "async func main(): Future<int> { return await fail(); }")
        result = self.invoke("run", self.entry, code=1)
        self.assertIn("division by zero", result.stderr)
        self.assertIn("at fail", result.stderr)
        self.assertIn("at main", result.stderr)

    def test_closed_output_pipe_is_an_execution_failure(self) -> None:
        self.write_entry(OUTPUT_FAILURE_SOURCE)
        errors = closed_output_command(self, [self.executable, "run", self.entry], cwd=self.directory)
        self.assertIn("failed to write program output", errors)

    def test_documentation_preserves_async_and_function_value_types(self) -> None:
        self.write_entry("export async func load(): Future<int> { return 42; }\n"
                   "export func bind(value: int): () => string { return value.toString; }")
        output = self.directory / "api.md"
        self.invoke("doc", self.entry, output)
        text = output.read_text(encoding="utf-8")
        self.assertIn("async func load(): Future<int>", text)
        self.assertIn("func bind(value: int): () => string", text)

    def test_json_dynamic_survive_documentation_formatting_cache_and_repl(self) -> None:
        self.write_entry("export func encode(value: dynamic): string { return JSON.stringify(value); }\n"
                   "func main(): int { const root: dynamic = JSON.parse('[40,true,null]'); "
                   "root[0] += 2; return encode(root) == '[42,true,null]' ? 42 : 0; }")
        self.format_and_document("func encode(value: dynamic): string")
        self.assertEqual(self.cached_run().stdout, "42\n")
        result = self.invoke("repl", input=(
            "const root: dynamic = JSON.parse('[40,true,null]');\n"
            "root[0] += 2;\nJSON.stringify(root)\n.quit\n"))
        self.assertIn("[42,true,null]", result.stdout)

    def test_source_entries_require_files_and_import_schemes_are_explicit(self) -> None:
        for command in ("check", "run"):
            with self.subTest(command=command):
                result = self.invoke(command, self.directory, code=65)
                self.assertIn("source path must name a file", result.stderr)
        self.write_entry('import "registry:math/value.vela";')
        result = self.invoke("check", self.entry, code=65)
        self.assertIn("unsupported module import scheme", result.stderr)

    def test_repl_persists_multiline_functions_values_and_recovers_from_errors(self) -> None:
        commands = ('let x = 40;\nfunc add(value: int): int {\nreturn value + 2;\n}\n'
                    'add(x)\nlet bad: int = true;\nx = x + 1;\nx\nprint(1 / 0);\nx\n.quit\n')
        result = self.invoke("repl", input=commands)
        self.assertEqual(result.stdout, "42\n41\n41\n")
        self.assertIn("... ", result.stderr)
        self.assertIn("does not match", result.stderr)
        self.assertIn("division by zero", result.stderr)

    def test_repl_commands_reset_and_eof(self) -> None:
        result = self.invoke("repl", input="const x = 42;\n.source\n.reset\nx\n.help\n.quit\n")
        self.assertEqual(result.stdout, "const x = 42;\n\n")
        self.assertIn("<repl:1>", result.stderr)
        self.assertIn("unknown", result.stderr)
        self.assertIn("trailing semicolon", result.stderr)
        self.invoke("repl", input="func unfinished(): void {\n", code=65)
        self.invoke("repl", input="")

    def test_repl_imports_resolve_in_working_directory(self) -> None:
        (self.directory / "math.vela").write_text(
            "export func answer(): int { return 42; }", encoding="utf-8")
        result = self.invoke("repl", input='import "math.vela" as math;\nmath.answer()\n.quit\n')
        self.assertEqual(result.stdout, "42\n")

    def test_formatter_outputs_checks_and_writes_without_executing(self) -> None:
        self.write_entry('func main():void{print("must not execute");}')
        formatted = self.invoke("fmt", self.entry).stdout
        self.assertEqual(formatted, "func main(): void {\n  print('must not execute');\n}\n")
        self.invoke("fmt", "--check", self.entry, code=1)
        self.invoke("fmt", "--write", self.entry)
        self.assertEqual(self.entry.read_text(encoding="utf-8"), formatted)
        self.invoke("fmt", "--check", self.entry)
        self.write_entry("func broken(")
        self.invoke("fmt", "--write", self.entry, code=65)
        self.assertEqual(self.entry.read_text(encoding="utf-8"), "func broken(")

    def test_single_quote_formatting_preserves_execution_and_nested_interpolation(self) -> None:
        self.write_entry(r'''class Item { text: string; }
func main(): void {
  print("it's \"quoted\" \u{1F600}");
  print("${Item(text: "${"nested"}").text}");
}''')
        before = self.invoke("run", self.entry).stdout
        self.assertEqual(before, 'it\'s "quoted" 😀\nnested\n')
        self.invoke("fmt", "--write", self.entry)
        formatted = self.entry.read_text(encoding="utf-8")
        self.assertIn("print('it\\'s", formatted)
        self.assertEqual(self.invoke("run", self.entry).stdout, before)
        self.invoke("fmt", "--check", self.entry)
        self.assertEqual(self.invoke("fmt", self.entry).stdout, formatted)

    def test_formatter_recurses_directories_and_reports_sorted_changes_without_writing(self) -> None:
        root = self.directory / "project 中😀"
        nested = root / "nested"
        nested.mkdir(parents=True)
        sources = [root / "a.vela", nested / "b.vela"]
        original = "func main():void{}"
        for source in reversed(sources):
            source.write_text(original, encoding="utf-8", newline="\n")
        timestamps = [source.stat().st_mtime_ns for source in sources]
        checked = self.invoke("fmt", "--check", root, code=1)
        self.assertEqual(checked.stdout.splitlines(), [source.as_posix() for source in sources])
        self.assertEqual([source.read_text(encoding="utf-8") for source in sources], [original] * 2)
        self.assertEqual([source.stat().st_mtime_ns for source in sources], timestamps)
        self.invoke("fmt", "--write", root)
        for source in sources:
            self.assertEqual(source.read_text(encoding="utf-8"), "func main(): void {}\n")
        self.assertEqual(self.invoke("fmt", "--check", root).stdout, "")
        timestamps = [source.stat().st_mtime_ns for source in sources]
        self.invoke("fmt", "--write", root)
        self.assertEqual([source.stat().st_mtime_ns for source in sources], timestamps)

    def test_formatter_directory_scan_excludes_dependencies_generated_files_and_other_extensions(self) -> None:
        source = self.directory / "main.vela"
        source.write_text("func main():void{}", encoding="utf-8", newline="\n")
        ignored = []
        for name in (".git", ".cache", ".cipd", "out", "third_party", "node_modules", "src/out"):
            directory = self.directory / name
            directory.mkdir(parents=True)
            target = directory / "broken.vela"
            target.write_text("func broken(", encoding="utf-8", newline="\n")
            ignored.append(target)
        notes = self.directory / "notes.txt"
        notes.write_text("func broken(", encoding="utf-8", newline="\n")
        ignored.append(notes)
        original = [path.read_bytes() for path in ignored]
        self.invoke("fmt", "--write", self.directory)
        self.assertEqual(source.read_text(encoding="utf-8"), "func main(): void {}\n")
        self.assertEqual([path.read_bytes() for path in ignored], original)
        self.invoke("fmt", "--check", self.directory)

    def test_formatter_directory_reports_syntax_errors_and_continues_processing_other_sources(self) -> None:
        broken = self.directory / "a-broken.vela"
        valid = self.directory / "z-valid.vela"
        broken.write_text("func broken(", encoding="utf-8", newline="\n")
        valid.write_text("func main():void{}", encoding="utf-8", newline="\n")
        checked = self.invoke("fmt", "--check", self.directory, code=65)
        self.assertEqual(checked.stdout.splitlines(), [valid.as_posix()])
        self.assertIn(broken.as_posix(), checked.stderr)
        self.assertEqual(valid.read_text(encoding="utf-8"), "func main():void{}")
        written = self.invoke("fmt", "--write", self.directory, code=65)
        self.assertEqual(written.stdout, "")
        self.assertIn(broken.as_posix(), written.stderr)
        self.assertEqual(broken.read_text(encoding="utf-8"), "func broken(")
        self.assertEqual(valid.read_text(encoding="utf-8"), "func main(): void {}\n")

    def test_formatter_directory_modes_empty_inputs_and_missing_paths(self) -> None:
        empty = self.directory / "empty"
        empty.mkdir()
        self.invoke("fmt", "--check", empty)
        self.invoke("fmt", "--write", empty)
        self.assertIn("--write or --check", self.invoke("fmt", empty, code=64).stderr)
        self.invoke("fmt", "--check", self.directory / "missing", code=74)
        self.invoke("fmt", "--unknown", code=64)
        self.invoke("fmt", "--write", code=64)
        self.invoke("fmt", "--check", "--write", empty, code=64)
        self.invoke("fmt", "--write", empty, empty, code=64)

    def test_formatter_directory_scan_does_not_follow_file_or_directory_symlinks(self) -> None:
        root = self.directory / "project"
        root.mkdir()
        outside = self.directory / "outside.vela"
        outside.write_text("func main():void{}", encoding="utf-8", newline="\n")
        file_link = root / "linked.vela"
        directory_link = root / "linked-directory"
        try:
            file_link.symlink_to(outside)
            directory_link.symlink_to(self.directory, target_is_directory=True)
        except (OSError, NotImplementedError) as error:
            self.skipTest(f"symlinks are unavailable: {error}")
        self.invoke("fmt", "--write", root)
        self.invoke("fmt", "--check", root)
        self.assertTrue(file_link.is_symlink())
        self.assertTrue(directory_link.is_symlink())
        self.assertEqual(outside.read_text(encoding="utf-8"), "func main():void{}")

    def test_documentation_checks_modules_without_evaluating_initializers(self) -> None:
        self.write_entry('/// A value.\nexport let value = fail();\n'
                   'func fail(): int { print("must not execute"); return 42; }\n')
        output = self.directory / "api.md"
        result = self.invoke("doc", self.entry, output)
        self.assertEqual(result.stdout, "")
        original = output.read_bytes()
        self.assertIn("A value.", original.decode("utf-8"))
        self.assertNotIn("## `fail`", original.decode("utf-8"))
        self.write_entry("export let value: int = true;")
        self.invoke("doc", self.entry, output, code=65)
        self.assertEqual(output.read_bytes(), original)

    def test_documentation_preserves_import_prefixes_and_unspecialized_generics(self) -> None:
        (self.directory / "library.vela").write_text(
            "/// Dependency export.\nexport class Box<T> { value: T; }\n", encoding="utf-8")
        self.write_entry("import 'library.vela' as api;\n"
                   "/// Root generic export.\n"
                   "export func wrap<T>(value: T): api.Box<T> { return api.Box<T>(value: value); }\n"
                   "export func answer(): api.Box<int> { return wrap<int>(42); }\n")
        output = self.directory / "api.md"
        self.invoke("doc", self.entry, output)
        text = output.read_text(encoding="utf-8")
        self.assertIn("Root generic export.", text)
        self.assertIn("func wrap<T>(value: T): api.Box<T>;", text)
        self.assertIn("func answer(): api.Box<int>;", text)
        self.assertNotIn("Dependency export.", text)
        self.assertNotIn("$module", text)

    def test_unicode_source_and_output_paths(self) -> None:
        self.entry = self.directory / "你好😀.vela"
        self.write_entry("export func main(): int { return 42; }")
        output = self.directory / "原生😀.o"
        self.invoke("check", self.entry)
        self.assertEqual(self.cached_run().stdout, "42\n")
        self.invoke("build", self.entry, "--emit=obj", "--export=main", "-o", output)
        self.invoke("build", "--verify-manifest=" + str(output) + ".aot.json")

    def test_native_debugger_resumes_and_stops_async_main(self) -> None:
        self.write_entry("async func main(): Future<int> {\n"
                   "  await sleep(1);\n  print('resumed');\n  return 42;\n}\n")
        completed = self.invoke("debug", self.entry, input="break 3\nc\nc\n")
        self.assertEqual(completed.stdout, "resumed\n42\n")
        self.assertRegex(completed.stderr, r"main pc=\d+ at [^\r\n]+:3:")
        stopped = self.invoke("debug", self.entry, input="break 3\nc\nquit\n")
        self.assertEqual(stopped.stdout, "")
        self.assertIn("debugger stopped", stopped.stderr)
        self.assertNotIn("idle/deadlock", stopped.stderr)

    def test_function_breakpoint_stack_registers_and_finish(self) -> None:
        self.write_entry("func child(value: int): int {\n  return value + 1;\n}\n"
                   "func main(): int {\n  let value = 40;\n  value = child(value);\n  return value + 1;\n}\n")
        result = self.invoke("debug", self.entry,
                              input="break child\ncontinue\nstack\nregisters\nprint r0\nfinish\ncontinue\n")
        self.assertIn("#0 child pc=", result.stderr)
        self.assertIn("#1 main pc=", result.stderr)
        self.assertIn("r0 = 40", result.stderr)
        self.assertIn("debug> 40", result.stderr)
        self.assertEqual(result.stdout, "42\n")

    def test_source_breakpoint_stops_once_per_loop_iteration(self) -> None:
        self.write_entry("func work(): int {\n  let i = 0;\n  while (i < 3) {\n    i = i + 1;\n  }\n  return i;\n}\n"
                   "func main(): int { return work() + 39; }\n")
        result = self.invoke("debug", self.entry, input="break 4\nc\nc\nc\nc\n")
        self.assertEqual(result.stdout, "42\n")
        self.assertEqual(len(re.findall(r"work pc=\d+ at [^\r\n]+:4:", result.stderr)), 3, result.stderr)

    def test_next_skips_a_call_but_step_enters_it(self) -> None:
        self.write_entry("func child(value: int): int {\n  return value + 1;\n}\n"
                   "func main(): int {\n  let value = 40;\n  value = child(value);\n  return value + 1;\n}\n")
        skipped = self.invoke("debug", self.entry, input="next\nquit\n")
        self.assertNotIn("child pc=", skipped.stderr)
        self.assertIn("debugger stopped", skipped.stderr)
        stepped = self.invoke("debug", self.entry, input="step\nquit\n")
        self.assertIn("child pc=", stepped.stderr)

    def test_inspects_object_fields_and_array_elements(self) -> None:
        self.write_entry("class Box { value: int; }\n"
                   "func inspect(box: Box, values: int[]): int { return box.value + values[0]; }\n"
                   "func main(): int { return inspect(Box(value: 40), [2]); }\n")
        result = self.invoke("debug", self.entry,
                              input="break inspect\nc\nregisters\nfield r0 0\nelement r1 0\nc\n")
        self.assertEqual(result.stdout, "42\n")
        self.assertIn("r0 = object(fields=1)", result.stderr)
        self.assertIn("r1 = array(length=1)", result.stderr)
        self.assertIn("debug> 40", result.stderr)
        self.assertIn("debug> 2", result.stderr)

    def test_bad_debugger_commands_and_eof_never_execute_past_the_pause(self) -> None:
        self.write_entry('func main(): void { print("must not execute"); }')
        result = self.invoke("debug", self.entry,
                              input="print r999\nframe 99\ndelete 999\nbreak 999\nunknown\n")
        self.assertEqual(result.stdout, "")
        self.assertIn("register is out of range", result.stderr)
        self.assertIn("frame depth is out of range", result.stderr)
        self.assertIn("unknown breakpoint ID", result.stderr)
        self.assertIn("no executable line", result.stderr)
        self.assertIn("unknown debugger command", result.stderr)
        self.assertIn("debugger stopped", result.stderr)


if __name__ == "__main__":
    unittest.main()
