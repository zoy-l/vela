"""Keep the assistant reference synchronized with the language and SDK contracts."""

from pathlib import Path
import tempfile
import unittest

from tools.config import ROOT
from tools.llms import render_reference


class ReferenceTest(unittest.TestCase):
    def test_generated_reference_matches_canonical_sources(self) -> None:
        self.assertEqual((ROOT / "llms-full.txt").read_text(encoding="utf-8"), render_reference())

    def test_english_reference_retains_topics_and_sdk_sources(self) -> None:
        reference = (ROOT / "llms-full.txt").read_text(encoding="utf-8")
        self.assertNotRegex(reference, r"zh-CN/|[\u3400-\u4dbf\u4e00-\u9fff]")
        self.assertNotIn("# Source file docs/README.md", reference)
        for topic in ("program_lifecycle", "reflection", "testing", "native_class_bindings"):
            self.assertEqual(reference.count(f"# Source file docs/en/{topic}.md\n"), 1)
        for module in ("test", "mock"):
            path = ROOT / "compiler" / "sdk" / f"{module}.vela"
            self.assertIn("~~~vela\n" + path.read_text(encoding="utf-8").rstrip() + "\n~~~", reference)


class ReferenceInputTest(unittest.TestCase):
    def setUp(self) -> None:
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.index = self.root / "llms.txt"

    def test_omits_only_edition_navigation_and_deduplicates_sections(self) -> None:
        self.index.write_text("[Topic](docs/en/topic.md)\n[Part](docs/en/topic.md#part)\n"
                              "[Examples](examples/README.md)", encoding="utf-8")
        page = self.root / "docs/en/topic.md"
        page.parent.mkdir(parents=True)
        page.write_text("# Topic\n\n[**English**](topic.md) | [简体中文](../zh-CN/topic.md)\n"
                        "\n## Part\n\nUTF-8: café 😀\n", encoding="utf-8")
        reference = render_reference(self.root)
        self.assertEqual(reference.count("# Source file "), 1)
        self.assertTrue(reference.endswith("# Topic\n\n## Part\n\nUTF-8: café 😀\n"))

    def test_rejects_non_english_document_inputs(self) -> None:
        for target in ("docs/README.md", "docs/zh-CN/topic.md", "docs/fr/topic.md"):
            with self.subTest(target=target):
                self.index.write_text(f"[Topic]({target})", encoding="utf-8")
                with self.assertRaises(ValueError):
                    render_reference(self.root)

    def test_missing_translation_is_an_error(self) -> None:
        self.index.write_text("[Topic](docs/en/topic.md)", encoding="utf-8")
        with self.assertRaises(FileNotFoundError):
            render_reference(self.root)

    def test_reports_source_line_for_untranslated_content(self) -> None:
        for target in ("llms.txt", "docs/en/topic.md", "compiler/sdk/topic.vela"):
            with self.subTest(target=target):
                self.index.write_text(f"[Topic]({target})", encoding="utf-8")
                path = self.root / target
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text("First line\n// 中文\n", encoding="utf-8")
                with self.assertRaises(ValueError) as raised:
                    render_reference(self.root)
                self.assertIn(f"{target}:2:", str(raised.exception))


if __name__ == "__main__":
    unittest.main()
