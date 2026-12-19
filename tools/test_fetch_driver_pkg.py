#!/usr/bin/env python3
"""Synthetic good/bad tests for tools/fetch_driver_pkg.py.

Run: python3 tools/test_fetch_driver_pkg.py
Builds throwaway driver packages in a temp dir (never a real .so) and
checks that the pinned validation accepts exactly the good package and
refuses every tampered variant without publishing output.
"""
import hashlib
import io
import json
import os
import sys
import tempfile
import zipfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from fetch_driver_pkg import DriverPackageError, validate_and_publish

LIB = b"\x7fELF" + bytes([2, 1, 1, 0]) + bytes(8) + bytes([3, 0, 183, 0]) + b"fake-arm64-driver"
NOTICE = b"MIT notice text\n"
META = {"schemaVersion": 1, "name": "Test Driver", "description": "d",
        "author": "Tester", "packageVersion": "1", "vendor": "Mesa",
        "driverVersion": "Vulkan 1.4.0", "minApi": 28,
        "libraryName": "libvulkan_test.so"}


def make_zip(entries):
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w") as z:
        for name, data in entries.items():
            z.writestr(name, data)
    return buf.getvalue()


def sha(data):
    return hashlib.sha256(data).hexdigest()


def run_case(tmp, label, entries, expect_ok, **overrides):
    raw = make_zip(entries)
    zpath = os.path.join(tmp, label + ".zip")
    out = os.path.join(tmp, label + ".so")
    with open(zpath, "wb") as f:
        f.write(raw)
    kw = dict(zip_sha=sha(raw), lib_sha=sha(LIB), meta_name="Test Driver",
              meta_driver="Vulkan 1.4.0", meta_package="1",
              meta_vendor="Mesa", meta_lib="libvulkan_test.so",
              meta_author="Tester", extras={"NOTICE.txt": sha(NOTICE)})
    kw.update(overrides)
    try:
        validate_and_publish(zpath, out, label, **kw)
        ok = True
    except DriverPackageError:
        ok = False
    published = os.path.exists(out)
    status = "PASS" if ok == expect_ok and published == expect_ok else "FAIL"
    print(f"{status} {label}: accepted={ok} published={published} "
          f"expected_ok={expect_ok}")
    return status == "PASS"


def main():
    good = {"meta.json": json.dumps(META).encode(),
            "libvulkan_test.so": LIB, "NOTICE.txt": NOTICE}
    results = []
    with tempfile.TemporaryDirectory() as tmp:
        results.append(run_case(tmp, "good", good, True))
        results.append(run_case(tmp, "bad-zip-sha", good, False,
                                zip_sha="0" * 64))
        results.append(run_case(tmp, "bad-lib-sha", good, False,
                                lib_sha="0" * 64))
        bad_meta = dict(good)
        m = dict(META, name="Other Driver")
        bad_meta["meta.json"] = json.dumps(m).encode()
        results.append(run_case(tmp, "bad-meta-name", bad_meta, False))
        bad_vendor = dict(good)
        bad_vendor["meta.json"] = json.dumps(
            dict(META, vendor="Qualcomm")).encode()
        results.append(run_case(tmp, "bad-meta-vendor", bad_vendor, False))
        extra = dict(good)
        extra["surprise.txt"] = b"x"
        results.append(run_case(tmp, "extra-file", extra, False))
        smuggled = dict(good)
        smuggled["vulkan.adreno.so"] = LIB
        results.append(run_case(tmp, "qualcomm-smuggled", smuggled, False))
        missing_notice = {k: v for k, v in good.items()
                          if k != "NOTICE.txt"}
        results.append(run_case(tmp, "missing-notice", missing_notice,
                                False))
        bad_notice = dict(good, **{"NOTICE.txt": b"tampered\n"})
        results.append(run_case(tmp, "bad-notice-sha", bad_notice, False))
        x86 = dict(good)
        x86["libvulkan_test.so"] = LIB[:18] + bytes([62, 0]) + LIB[20:]
        results.append(run_case(tmp, "x86-elf", x86, False,
                                lib_sha=sha(x86["libvulkan_test.so"])))
        # Provenance variant (ValkyrieVK shape).
        prov = {"driverSha256": sha(LIB)}
        prov_entries = {"meta.json": json.dumps(META).encode(),
                        "libvulkan_test.so": LIB,
                        "PROVENANCE.json": json.dumps(prov).encode()}
        results.append(run_case(
            tmp, "good-provenance", prov_entries, True,
            extras={"PROVENANCE.json": sha(prov_entries["PROVENANCE.json"])},
            provenance_lib_sha=True))
        bad_prov = dict(prov_entries)
        bad_prov["PROVENANCE.json"] = json.dumps(
            {"driverSha256": "0" * 64}).encode()
        results.append(run_case(
            tmp, "bad-provenance", bad_prov, False,
            extras={"PROVENANCE.json": sha(bad_prov["PROVENANCE.json"])},
            provenance_lib_sha=True))
    passed = sum(results)
    print(f"{passed}/{len(results)} synthetic fetch-driver tests passed")
    return 0 if passed == len(results) else 1


if __name__ == "__main__":
    sys.exit(main())
