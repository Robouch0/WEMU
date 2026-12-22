"""Run with python3 -m unittest discover -s scratchpad."""
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest

from session_probe import updated_title


class UpdatePairing(unittest.TestCase):
    def setUp(self):
        directory = TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)

    def title(self, name, kind, version, title="101c9500"):
        code = self.root / name / "code"
        code.mkdir(parents=True)
        (code.parent / "content").mkdir()
        (code / "app.xml").write_text(
            f"<app><title_id>{kind}{title}</title_id><title_version>{version}</title_version></app>",
            encoding="utf-8-sig",
        )
        rpx = code / "program.rpx"
        rpx.touch()
        return rpx

    def test_select_latest_hex_version_and_preserve_base_content(self):
        base = self.title("base", "00050000", "0000")
        update = self.title("a", "0005000E", "00D0")
        self.title("b", "0005000e", "00A0")
        self.title("foreign", "0005000e", "00FF", "101c9400")
        self.title("dlc", "0005000c", "00FF")
        for path in (base, update):
            self.assertEqual(updated_title(path), (update, base.parent.parent / "content"))

    def test_ignore_incomplete_and_ambiguous_updates(self):
        base = self.title("base", "00050000", "0001")
        self.title("older", "0005000e", "0000")
        self.title("two", "0005000e", "0002").with_name("other.rpx").touch()
        self.title("broken", "0005000e", "0003").with_name("app.xml").write_text("<app>")
        self.title("missing", "0005000e", "0004").unlink()
        self.assertEqual(updated_title(base), (base, None))


if __name__ == "__main__":
    unittest.main()
