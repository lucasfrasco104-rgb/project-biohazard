#!/usr/bin/env python3
"""Host test for the DXVK 3.2.1 hot-first helper (prepare_321.py
steps 16+17: local recording + master catalog merge).

Extracts the exact C++ helper text the prepare script inserts
into dxvk_pipemanager.cpp (AST literal, so what is tested is
what ships), compiles it isolated with stubs for Logger/str/
mutex/DxvkPipelinePriority, and runs merge scenarios in fresh
processes (the helper state is a process static, like on device).

This proves merge/priority/record logic only. Compilation of the
patched DXVK 3.2.1 itself is CI proof (anchors verified 3/3
against the local 3.1.1 tree separately); behaviour on the phone
is the owner's test.

Run: python3 tools/test_hotfirst_catalog.py
"""
import ast
import os
import pathlib
import subprocess
import sys
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parent.parent

STUBS = r"""
#include <cstdint>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
namespace dxvk {
  using mutex = std::mutex;
  enum class DxvkPipelinePriority { High, Normal, Low };
  struct Logger {
    static void info(const std::string& m) {
      std::cout << "INFO " << m << "\n"; }
    static void warn(const std::string& m) {
      std::cout << "WARN " << m << "\n"; }
  };
  namespace str {
    template <typename... A>
    std::string format(A&&... a) {
      std::ostringstream o;
      (o << ... << a);
      return o.str();
    }
  }
}
"""

MAIN = r"""
} // namespace dxvk (opened by the extracted helper)
int main(int argc, char** argv) {
  for (int i = 1; i < argc; i++) {
    std::string a = argv[i];
    if (a.compare(0, 7, "RECORD:") == 0) {
      dxvk::hpHotFirstRecord(a.substr(7));
      std::cout << "RECORDED " << a.substr(7) << "\n";
    } else {
      auto p = dxvk::hpHotFirstPriority(a);
      std::cout << "PRIO " << a << "="
        << (p == dxvk::DxvkPipelinePriority::High ? "H"
          : p == dxvk::DxvkPipelinePriority::Low ? "L" : "N")
        << "\n";
    }
  }
  return 0;
}
"""


def extract_helper():
    src = (ROOT / "gfx/dxvk/prepare_321.py").read_text()
    tree = ast.parse(src)

    def lit(node):
        try:
            return ast.literal_eval(node)
        except Exception:
            return None

    calls = [n for n in ast.walk(tree)
             if isinstance(n, ast.Call)
             and isinstance(n.func, ast.Name) and n.func.id == "replace"
             and len(n.args) >= 3
             and lit(n.args[0]) == "src/dxvk/dxvk_pipemanager.cpp"
             and isinstance(lit(n.args[1]), str)]
    calls.sort(key=lambda c: c.lineno)
    assert len(calls) == 3, f"expected 3 pipemanager anchors, {len(calls)}"
    helper = lit(calls[0].args[2])
    # Drop only the DXVK-internal includes (stubbed above); the
    # std includes the helper declares are kept and proven here.
    body = "\n".join(l for l in helper.splitlines()
                     if not l.startswith('#include "dxvk_'))
    return body


def name(i):
    return "fs.%032x" % i


def catalog(entries, version=1):
    lines = [n + ((" " + p) if p else "") for n, p in entries]
    return ("# hp-hotfirst-master v1\n"
            f"# catalog_version: {version}\n"
            "# dxvk: 3.2.1\n"
            f"# entries: {len(lines)}\n"
            "# sha256: " + "0" * 64 + "\n"  # launcher checks; DXVK is structural
            + "\n".join(lines) + "\n")


class HotFirstCatalogTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp(prefix="hp-hotfirst-test-")
        cpp = pathlib.Path(cls.tmp) / "harness.cpp"
        cpp.write_text(STUBS + extract_helper() + MAIN)
        cls.exe = str(pathlib.Path(cls.tmp) / "harness")
        r = subprocess.run(
            ["g++", "-std=c++17", "-Wall", "-Wextra", "-o", cls.exe,
             str(cpp)], capture_output=True, text=True)
        if r.returncode != 0:
            raise AssertionError("helper does not compile:\n" + r.stderr)

    def run_case(self, local=None, master=None, queries=(),
                 gate="1"):
        d = tempfile.mkdtemp(dir=self.tmp)
        if local is not None:
            pathlib.Path(d, "hp_hotfirst.txt").write_text(local)
        if master is not None:
            pathlib.Path(d, "hp_hotfirst_master.txt").write_text(master)
        env = dict(os.environ, HP_DXVK_HOTFIRST=gate,
                   DXVK_STATE_CACHE_PATH=d)
        r = subprocess.run([self.exe, *queries], env=env,
                           capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        prio = {}
        for line in r.stdout.splitlines():
            if line.startswith("PRIO "):
                k, v = line[5:].rsplit("=", 1)
                prio[k] = v
        return prio, r.stdout, d

    def test_new_user_gameplay_first(self):
        # 600 menu-tagged listed first, 600 gameplay after: the
        # 1024 High slots go to all gameplay + first 424 menu.
        entries = [(name(i), "m") for i in range(600)] + \
                  [(name(1000 + i), "g") for i in range(600)]
        prio, out, _ = self.run_case(
            master=catalog(entries),
            queries=[name(1599), name(423), name(424), name(9999)])
        self.assertEqual(prio[name(1599)], "H")   # last gameplay
        self.assertEqual(prio[name(423)], "H")    # menu filling rest
        self.assertEqual(prio[name(424)], "N")    # budget exhausted
        self.assertEqual(prio[name(9999)], "N")   # unknown: Normal
        self.assertIn("master catalog v1", out)
        self.assertIn("1024 granted High", out)

    def test_local_priority_absolute(self):
        local = "\n".join(name(i) for i in range(1000)) + "\n"
        entries = [(name(5000 + i), "g") for i in range(100)]
        prio, out, _ = self.run_case(
            local=local, master=catalog(entries),
            queries=[name(999), name(5023), name(5024)])
        self.assertEqual(prio[name(999)], "H")    # local rank 999
        self.assertEqual(prio[name(5023)], "H")   # 24 slots remain
        self.assertEqual(prio[name(5024)], "N")
        self.assertIn("24 granted High", out)

    def test_local_full_master_grants_nothing(self):
        local = "\n".join(name(i) for i in range(2000)) + "\n"
        prio, out, _ = self.run_case(
            local=local, master=catalog([(name(9000), "g")]),
            queries=[name(1023), name(1024), name(9000)])
        self.assertEqual(prio[name(1023)], "H")
        self.assertEqual(prio[name(1024)], "N")   # never Low
        self.assertEqual(prio[name(9000)], "N")   # no slots left
        self.assertIn("0 granted High", out)

    def test_corrupt_master_ignored_local_kept(self):
        local = name(1) + " 42\n" + name(2) + "\n"  # new + old format
        for bad in ("garbage\n" + name(7) + " g\n",
                    catalog([(name(7), "g"), (name(7), "g")]),
                    catalog([(name(7), "x")])):
            prio, out, _ = self.run_case(
                local=local, master=bad,
                queries=[name(1), name(2), name(7)])
            self.assertEqual(prio[name(1)], "H")
            self.assertEqual(prio[name(2)], "H")
            self.assertEqual(prio[name(7)], "N")
            self.assertIn("master catalog ignored", out)

    def test_placeholder_master_no_effect(self):
        asset = (ROOT / "android/app/src/main/assets"
                 / "hp_hotfirst_master.txt").read_text()
        prio, out, _ = self.run_case(
            master=asset, queries=[name(1)])
        self.assertEqual(prio[name(1)], "N")
        self.assertIn("master catalog v0", out)
        self.assertIn("0 granted High", out)

    def test_gate_off_touches_no_file(self):
        prio, out, d = self.run_case(
            local=name(1) + "\n",
            master=catalog([(name(2), "g")]),
            queries=[name(1), name(2), "RECORD:" + name(3)],
            gate="0")
        self.assertEqual(prio[name(1)], "N")
        self.assertEqual(prio[name(2)], "N")
        self.assertEqual(
            pathlib.Path(d, "hp_hotfirst.txt").read_text(),
            name(1) + "\n")  # record wrote nothing

    def test_record_format_and_reload(self):
        _, _, d = self.run_case(queries=["RECORD:" + name(5)])
        recorded = pathlib.Path(d, "hp_hotfirst.txt").read_text()
        parts = recorded.strip().split()
        self.assertEqual(parts[0], name(5))
        self.assertTrue(parts[1].isdigit(), recorded)
        # Next boot parses "<name> <elapsed>" back as rank 0.
        env = dict(os.environ, HP_DXVK_HOTFIRST="1",
                   DXVK_STATE_CACHE_PATH=d)
        r = subprocess.run([self.exe, name(5)], env=env,
                           capture_output=True, text=True)
        self.assertIn(f"PRIO {name(5)}=H", r.stdout)


if __name__ == "__main__":
    unittest.main(verbosity=2)
