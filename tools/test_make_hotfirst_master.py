#!/usr/bin/env python3
"""Host tests for tools/make_hotfirst_master.py (stdlib unittest).

Run: python3 -m unittest tools.test_make_hotfirst_master
 or: python3 tools/test_make_hotfirst_master.py
"""
import os
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import make_hotfirst_master as m

FS = "fs." + "a" * 32
VS = "vs." + "0123456789abcdef" * 2
GS = "gs." + "f" * 32


class TestRecording(unittest.TestCase):
    def test_sanitizes_and_dedupes(self):
        rec, dropped, dupes = m.parse_recording(
            f"{FS} 12\n"
            f"/home/user/secret/path\n"
            f"{VS}\n"
            f"{FS} 99\n"               # duplicate: first wins
            f"fs.nothex\n"
            f"{GS} notanumber\n"
            f"# comment\n\n")
        self.assertEqual(rec, [(FS, 12), (VS, None)])
        self.assertEqual(dropped, 3)
        self.assertEqual(dupes, 1)

    def test_no_personal_data_passes(self):
        rec, dropped, _ = m.parse_recording(
            "lucasfrasco104@gmail.com\n"
            "C:\\Users\\someone\\re7.exe\n")
        self.assertEqual(rec, [])
        self.assertEqual(dropped, 2)


class TestCatalog(unittest.TestCase):
    def test_roundtrip_with_phases(self):
        text = m.build_catalog([(FS, "g"), (VS, "m"), (GS, None)], 3, None)
        version, entries = m.parse_catalog(text)
        self.assertEqual(version, 3)
        self.assertEqual(entries, [(FS, "g"), (VS, "m"), (GS, None)])

    def test_placeholder_asset_is_valid_and_empty(self):
        path = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                            "..", "android", "app", "src", "main",
                            "assets", "hp_hotfirst_master.txt")
        with open(path, encoding="utf-8") as f:
            version, entries = m.parse_catalog(f.read())
        self.assertEqual(version, 0)
        self.assertEqual(entries, [])

    def test_corruption_rejected(self):
        text = m.build_catalog([(FS, "g")], 1, None)
        with self.assertRaises(ValueError):  # flipped hash digit
            m.parse_catalog(text.replace("a" * 32, "b" + "a" * 31))
        with self.assertRaises(ValueError):  # count lie
            m.parse_catalog(text.replace("# entries: 1", "# entries: 2"))
        with self.assertRaises(ValueError):  # bad magic
            m.parse_catalog(text.replace("v1", "v9", 1))
        with self.assertRaises(ValueError):  # duplicate entry
            m.parse_catalog(m.build_catalog([(FS, None), (FS, None)], 1, None)
                            .replace("# entries: 2", "# entries: 2"))


class TestCli(unittest.TestCase):
    def run_cli(self, argv):
        import io
        from contextlib import redirect_stdout, redirect_stderr
        out, err = io.StringIO(), io.StringIO()
        with redirect_stdout(out), redirect_stderr(err):
            try:
                code = m.main(argv)
            except SystemExit as e:
                code = e.code
        return code, out.getvalue(), err.getvalue()

    def test_threshold_split(self):
        import tempfile
        with tempfile.TemporaryDirectory() as d:
            src = os.path.join(d, "hp_hotfirst.txt")
            with open(src, "w") as f:
                f.write(f"{VS} 5\n{FS} 300\n{GS}\n")
            code, out, _ = self.run_cli(
                ["--catalog-version", "1",
                 "--gameplay-after-seconds", "180", src])
        self.assertEqual(code, 0)
        _, entries = m.parse_catalog(out)
        self.assertEqual(entries, [(VS, "m"), (FS, "g"), (GS, None)])

    def test_two_session_split(self):
        import tempfile
        with tempfile.TemporaryDirectory() as d:
            menu = os.path.join(d, "menu.txt")
            game = os.path.join(d, "game.txt")
            with open(menu, "w") as f:
                f.write(f"{VS} 5\n{FS} 20\n")
            with open(game, "w") as f:
                f.write(f"{VS} 5\n{GS} 400\n")
            code, out, _ = self.run_cli(
                ["--catalog-version", "2",
                 "--menu-file", menu, "--gameplay-file", game])
        self.assertEqual(code, 0)
        _, entries = m.parse_catalog(out)
        # The gameplay session also passed through the menu, so
        # VS (in both) and FS (menu only) are 'm' in menu order;
        # GS (gameplay only) first appeared after the menu: 'g'.
        # 'g' block first (consumer buckets by phase; see
        # make_hotfirst_master.py), order kept within each phase.
        self.assertEqual(entries, [(GS, "g"), (VS, "m"), (FS, "m")])

    def test_version_zero_refused_for_real_catalog(self):
        import tempfile
        with tempfile.TemporaryDirectory() as d:
            src = os.path.join(d, "hp_hotfirst.txt")
            with open(src, "w") as f:
                f.write(f"{FS} 1\n")
            code, _, _ = self.run_cli(["--catalog-version", "0", src])
        self.assertNotEqual(code, 0)


if __name__ == "__main__":
    unittest.main()
