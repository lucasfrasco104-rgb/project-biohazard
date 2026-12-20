#!/usr/bin/env python3
"""Host test for prepare_321.py step 18 (UAV swizzle warn-once).

Extracts the exact helper/anchor strings from prepare_321.py via AST
(so the tested code is the shipped code, not a copy), then:
  1. checks the upstream warn anchor exists exactly once in the
     local DXVK 3.1.1 source when present (~/workspace/dxvk311-src;
     the real 3.2.1 anchor proof is CI -- prepare fails loud if an
     anchor moves);
  2. compiles the helper with a stub main and verifies bitmask
     behavior: warn once per format < 64, format >= 64 always
     warns, HP_DXVK_UAV_WARN_ONCE=0 restores warn-every-time.

Run: python3 tools/test_uav_warn_once.py
"""
import ast
import os
import pathlib
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
PREPARE = ROOT / "gfx" / "dxvk" / "prepare_321.py"
SRC311 = pathlib.Path.home() / "workspace" / "dxvk311-src"


def extract(name):
    tree = ast.parse(PREPARE.read_text())
    for node in tree.body:
        if isinstance(node, ast.Assign) and len(node.targets) == 1:
            tgt = node.targets[0]
            if isinstance(tgt, ast.Name) and tgt.id == name:
                return ast.literal_eval(node.value)
    sys.exit(f"{name} not found in {PREPARE}")


def main():
    helper = extract("HP_UAV_HELPER")
    old_warn = extract("HP_UAV_OLD_WARN")
    new_warn = extract("HP_UAV_NEW_WARN")
    assert "hpUavWarnOnce(uint32_t(pDesc->Format))" in new_warn
    assert "Logger::warn" in new_warn and "Logger::warn" in old_warn

    uav = SRC311 / "src" / "d3d11" / "d3d11_view_uav.cpp"
    if uav.is_file():
        text = uav.read_text()
        assert text.count(old_warn) == 1, "warn anchor count != 1 in 3.1.1"
        assert text.count('#include "d3d11_view_uav.h"\n') == 1
        assert text.count("namespace dxvk {\n") == 1
        print("anchors ok against local DXVK 3.1.1 source")
    else:
        print("SKIP anchor check: ~/workspace/dxvk311-src not present")

    main_cpp = r"""
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cassert>
namespace dxvk {
""" + helper + r"""
}
int main() {
  using dxvk::hpUavWarnOnce;
  // Format 26 (the spam source): warn once, then silent.
  assert(hpUavWarnOnce(26));
  assert(!hpUavWarnOnce(26));
  assert(!hpUavWarnOnce(26));
  // Other formats < 64 independent; 0 and 63 are valid bits.
  assert(hpUavWarnOnce(0));
  assert(!hpUavWarnOnce(0));
  assert(hpUavWarnOnce(63));
  assert(!hpUavWarnOnce(63));
  assert(hpUavWarnOnce(25));
  // Format >= 64: upstream behavior, always warn, no UB shift.
  assert(hpUavWarnOnce(64));
  assert(hpUavWarnOnce(64));
  assert(hpUavWarnOnce(115));
  assert(hpUavWarnOnce(0xFFFFFFFFu));
  std::printf("bitmask ok\n");
  return 0;
}
"""
    kill_cpp = r"""
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cassert>
namespace dxvk {
""" + helper + r"""
}
int main() {
  using dxvk::hpUavWarnOnce;
  // Kill-switch: every call warns (exact upstream behavior).
  assert(hpUavWarnOnce(26));
  assert(hpUavWarnOnce(26));
  assert(hpUavWarnOnce(26));
  std::printf("kill-switch ok\n");
  return 0;
}
"""
    with tempfile.TemporaryDirectory() as td:
        for name, src, env in (
            ("bitmask", main_cpp, {}),
            ("killswitch", kill_cpp, {"HP_DXVK_UAV_WARN_ONCE": "0"}),
        ):
            cpp = pathlib.Path(td) / f"{name}.cpp"
            exe = pathlib.Path(td) / name
            cpp.write_text(src)
            subprocess.run(
                ["c++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                 "-fsanitize=address,undefined", str(cpp), "-o", str(exe)],
                check=True,
            )
            run_env = dict(os.environ)
            run_env.pop("HP_DXVK_UAV_WARN_ONCE", None)
            run_env.update(env)
            subprocess.run([str(exe)], check=True, env=run_env)
    print("test_uav_warn_once PASS")


if __name__ == "__main__":
    main()
