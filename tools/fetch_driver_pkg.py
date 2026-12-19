#!/usr/bin/env python3
"""Validate a pinned bundled Vulkan driver package and publish its library.

Used by tools/fetch_deps.sh for every bundled driver fetched in CI
(Turnip v26/v27/Gen8 V39, PanVK JimVulkan r11, ValkyrieVK malisx2):
direct release-tag URL (never resolved through the GitHub API), zip
sha256 AND extracted-library sha256 compared fatally, exact meta.json
name/driverVersion/packageVersion/vendor/libraryName (and author when
pinned), exact package file set (meta.json + the one pinned library +
only the pinned extra notice/license/provenance files, each hash
checked), ARM64 ELF, and refusal of any entry whose name contains
"adreno", "qcom" or "qualcomm" (a bundled open driver package must
never smuggle a proprietary Qualcomm library). The output is published
atomically only after every check passes, so a failed fetch never
leaves a partial/unverified .so behind.
"""
import hashlib
import io
import json
import os
import sys
import zipfile


class DriverPackageError(Exception):
    pass


def validate_and_publish(zpath, out, label, zip_sha, lib_sha, meta_name,
                         meta_driver, meta_package, meta_vendor, meta_lib,
                         meta_author=None, extras=None,
                         provenance_lib_sha=False):
    """extras: dict {basename: sha256} of the only extra files allowed
    besides meta.json + the library. provenance_lib_sha: when True the
    package must carry PROVENANCE.json whose driverSha256 equals the
    pinned library sha256."""
    extras = dict(extras or {})
    raw = open(zpath, "rb").read()
    got_zip_sha = hashlib.sha256(raw).hexdigest()
    if got_zip_sha != zip_sha:
        raise DriverPackageError(
            f"{label} zip sha256 mismatch: expected {zip_sha}, "
            f"got {got_zip_sha}; refusing unpinned package")
    z = zipfile.ZipFile(io.BytesIO(raw))
    names = [n for n in z.namelist() if not n.endswith("/")]
    for n in names:
        base = n.rsplit("/", 1)[-1].lower()
        if "adreno" in base or "qcom" in base or "qualcomm" in base:
            raise DriverPackageError(
                f"{label} package contains proprietary-looking Qualcomm "
                f"library {n!r}; bundled open driver packages must never "
                f"bundle one, refusing")
    bases = [n.rsplit("/", 1)[-1] for n in names]
    expected_bases = sorted(["meta.json", meta_lib] + list(extras))
    if sorted(bases) != expected_bases:
        raise DriverPackageError(
            f"{label} package must contain exactly {expected_bases}, "
            f"got {names}")
    by_base = {n.rsplit("/", 1)[-1]: n for n in names}
    mj = json.loads(z.read(by_base["meta.json"]))
    expected = {"schemaVersion": 1, "name": meta_name,
                "driverVersion": meta_driver,
                "packageVersion": meta_package, "vendor": meta_vendor,
                "libraryName": meta_lib}
    if meta_author is not None:
        expected["author"] = meta_author
    for key, want in expected.items():
        if mj.get(key) != want:
            raise DriverPackageError(
                f"{label} meta.json {key}={mj.get(key)!r}, "
                f"expected {want!r}; refusing")
    for base, want_sha in extras.items():
        got = hashlib.sha256(z.read(by_base[base])).hexdigest()
        if got != want_sha:
            raise DriverPackageError(
                f"{label} {base} sha256 mismatch: expected {want_sha}, "
                f"got {got}; refusing")
    if provenance_lib_sha:
        prov = json.loads(z.read(by_base["PROVENANCE.json"]))
        if prov.get("driverSha256") != lib_sha:
            raise DriverPackageError(
                f"{label} PROVENANCE.json driverSha256="
                f"{prov.get('driverSha256')!r}, expected {lib_sha!r}; "
                f"refusing")
    data = z.read(by_base[meta_lib])
    if len(data) < 20 or data[:4] != b"\x7fELF" or data[4] != 2 \
            or data[5] != 1 or (data[18] | (data[19] << 8)) != 183:
        raise DriverPackageError(
            f"{label} {meta_lib} is not an ARM64 ELF")
    got_lib_sha = hashlib.sha256(data).hexdigest()
    if got_lib_sha != lib_sha:
        raise DriverPackageError(
            f"{label} {meta_lib} sha256 mismatch: expected {lib_sha}, "
            f"got {got_lib_sha}; refusing unpinned library")
    tmp_out = f"{out}.tmp{os.getpid()}"
    with open(tmp_out, "wb") as f:
        f.write(data)
    os.replace(tmp_out, out)
    print(f"{label}: verified meta name={meta_name!r} "
          f"driverVersion={meta_driver!r} packageVersion={meta_package!r} "
          f"vendor={meta_vendor!r} lib={meta_lib} bytes={len(data)} "
          f"zip_sha256={got_zip_sha} lib_sha256={got_lib_sha}")


def main(argv):
    # Positional: zip out label zip_sha lib_sha meta_name meta_driver
    # meta_package meta_vendor meta_lib; options: --author NAME,
    # --extra BASENAME=SHA256 (repeatable), --provenance-lib-sha.
    args = []
    author = None
    extras = {}
    provenance = False
    i = 1
    while i < len(argv):
        a = argv[i]
        if a == "--author":
            author = argv[i + 1]
            i += 2
        elif a == "--extra":
            name, _, sha = argv[i + 1].partition("=")
            extras[name] = sha
            i += 2
        elif a == "--provenance-lib-sha":
            provenance = True
            i += 1
        else:
            args.append(a)
            i += 1
    if len(args) != 10:
        sys.exit("usage: fetch_driver_pkg.py ZIP OUT LABEL ZIP_SHA LIB_SHA "
                 "META_NAME META_DRIVER META_PACKAGE META_VENDOR META_LIB "
                 "[--author NAME] [--extra BASE=SHA ...] "
                 "[--provenance-lib-sha]")
    try:
        validate_and_publish(*args, meta_author=author, extras=extras,
                             provenance_lib_sha=provenance)
    except (DriverPackageError, zipfile.BadZipFile, ValueError,
            KeyError, OSError) as e:
        sys.exit(f"error: {e}")


if __name__ == "__main__":
    main(sys.argv)
