#!/usr/bin/env python3
"""Build/validate a hp_hotfirst master catalog (DXVK 3.2.1 hot-first).

The master catalog is a heat map recorded by playing: shader
debugNames (stage + 32-hex hash, e.g. fs.<32 hex>) in compile-miss
order, optionally tagged by phase ('g' = gameplay, 'm' = menu/early).
It contains ONLY shader hashes and order -- no personal data, no
paths, no dates. A new install uses it to queue the main shaders at
High compile priority on the very first boot; the user's own
hp_hotfirst.txt always has priority over it (see
CATALOGO_MESTRE_REPORT.md).

Recording a real catalog from a device:
  1. Play with HP_DXVK_HOTFIRST on (default in the AOT tree) --
     boot through the menus into real gameplay, ideally more than
     one area. The order accumulates in
     Android/data/ch.plum.re7recomp.aot/files/user/dxvk321_cache/hp_hotfirst.txt
  2. Copy that file to this machine and run e.g.:
       python3 tools/make_hotfirst_master.py \\
           --catalog-version 1 --gameplay-after-seconds 180 \\
           --out hp_hotfirst_master.txt hp_hotfirst.txt
     Lines recorded >= 180 s after boot are tagged 'g', earlier
     ones 'm'. Pick the threshold from the actual session (when
     gameplay really started); it is a curation choice, not a
     detected menu signal -- there is no reliable one (hp_wave3.h).
     Old recordings without the elapsed field stay untagged.
     Alternatively record two sessions and use
     --menu-file A --gameplay-file B: entries in A are 'm' (they
     already appeared by the menu), entries in B but not in A are
     'g' (they only appeared after the menu -- a session reaching
     gameplay also passed through boot/menu, so shared entries
     are menu/early, not gameplay).
  3. Ship it either by replacing
     android/app/src/main/assets/hp_hotfirst_master.txt (bump
     catalog_version every time; the launcher never downgrades an
     installed newer catalog) or by giving the file to a user to
     drop as user/hp_hotfirst_master_update.txt.

Sanitization: every input line must be exactly a shader debugName
plus an optional elapsed-seconds integer. Anything else (paths,
names, free text) is dropped and counted, never copied through.
"""
import argparse
import hashlib
import re
import sys

MAGIC = "# hp-hotfirst-master v1"
NAME_RE = re.compile(r"^(vs|tcs|tes|gs|fs|cs|shdr|xfb)\.[0-9a-f]{32}$")
ENTRY_RE = re.compile(
    r"^((?:vs|tcs|tes|gs|fs|cs|shdr|xfb)\.[0-9a-f]{32})(?: ([gm]))?$")
MAX_ENTRIES = 16384
MAX_BYTES = 1024 * 1024


def parse_recording(text):
    """hp_hotfirst.txt -> [(name, elapsed_sec_or_None)], stats.

    Invalid lines are dropped (sanitization), duplicates keep the
    first occurrence (that is the compile-miss order)."""
    out, seen = [], set()
    dropped = dupes = 0
    for raw in text.splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        parts = line.split()
        if len(parts) > 2 or not NAME_RE.match(parts[0]):
            dropped += 1
            continue
        elapsed = None
        if len(parts) == 2:
            if not parts[1].isdigit():
                dropped += 1
                continue
            elapsed = int(parts[1])
        if parts[0] in seen:
            dupes += 1
            continue
        seen.add(parts[0])
        out.append((parts[0], elapsed))
        if len(out) >= MAX_ENTRIES:
            break
    return out, dropped, dupes


def build_catalog(entries, catalog_version, note):
    """entries: [(name, phase_or_None)] -> catalog text."""
    lines = [name + ((" " + phase) if phase else "")
             for name, phase in entries]
    digest = hashlib.sha256(
        "".join(l + "\n" for l in lines).encode()).hexdigest()
    head = [
        MAGIC,
        f"# catalog_version: {catalog_version}",
        "# dxvk: 3.2.1",
        f"# entries: {len(lines)}",
        f"# sha256: {digest}",
        "# note: shader hashes + compile-miss order only; "
        "phase g=gameplay m=menu/early (curated at generation).",
    ]
    if note:
        head.append("# note: " + note)
    return "\n".join(head + lines) + "\n"


def parse_catalog(text):
    """Validate catalog text. Returns (version, [(name, phase)])
    or raises ValueError. Mirrors HotFirstCatalog.java."""
    if len(text.encode()) > MAX_BYTES:
        raise ValueError("catalog too large")
    lines = [l.rstrip("\r") for l in text.split("\n")]
    if lines and lines[-1] == "":
        lines.pop()
    if not lines or lines[0] != MAGIC:
        raise ValueError("bad magic header")
    meta, entries, seen = {}, [], set()
    for line in lines[1:]:
        if line.startswith("#"):
            if entries:
                raise ValueError("header line after entries")
            m = re.match(r"^# ([a-z0-9_]+): (.*)$", line)
            if m:
                meta[m.group(1)] = m.group(2).strip()
            continue
        m = ENTRY_RE.match(line)
        if not m:
            raise ValueError(f"bad entry line: {line[:60]!r}")
        if m.group(1) in seen:
            raise ValueError("duplicate entry")
        seen.add(m.group(1))
        entries.append((m.group(1), m.group(2)))
        if len(entries) > MAX_ENTRIES:
            raise ValueError("too many entries")
    try:
        version = int(meta["catalog_version"])
        count = int(meta["entries"])
    except (KeyError, ValueError):
        raise ValueError("missing/invalid catalog_version or entries")
    if version < 0 or count != len(entries):
        raise ValueError("entries count mismatch")
    digest = hashlib.sha256("".join(
        name + ((" " + phase) if phase else "") + "\n"
        for name, phase in entries).encode()).hexdigest()
    if meta.get("sha256") != digest:
        raise ValueError("sha256 mismatch (corrupt catalog)")
    return version, entries


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("input", nargs="?",
                    help="recorded hp_hotfirst.txt (single session)")
    ap.add_argument("--menu-file",
                    help="recording of boot->menu session; its "
                         "entries are phase m")
    ap.add_argument("--gameplay-file",
                    help="recording reaching gameplay; entries "
                         "absent from --menu-file are phase g")
    ap.add_argument("--gameplay-after-seconds", type=int, default=None,
                    help="single-session split: elapsed >= N tags 'g', "
                         "earlier tags 'm' (choose from the session)")
    ap.add_argument("--catalog-version", type=int, default=None)
    ap.add_argument("--out", help="output catalog path (default stdout)")
    ap.add_argument("--check", metavar="FILE",
                    help="validate an existing catalog and exit")
    ap.add_argument("--placeholder", action="store_true",
                    help="allow catalog_version 0 / zero entries")
    args = ap.parse_args(argv)

    if args.check:
        with open(args.check, encoding="utf-8") as f:
            version, entries = parse_catalog(f.read())
        phases = {p: sum(1 for _, q in entries if q == p)
                  for p in ("g", "m", None)}
        print(f"OK catalog_version={version} entries={len(entries)} "
              f"g={phases['g']} m={phases['m']} untagged={phases[None]}")
        return 0

    if args.catalog_version is None:
        ap.error("--catalog-version is required (bump it every time; "
                 "the launcher never downgrades)")
    if args.catalog_version == 0 and not args.placeholder:
        ap.error("catalog_version 0 is the placeholder; a real catalog "
                 "starts at 1")

    entries = []
    if args.menu_file or args.gameplay_file:
        if not (args.menu_file and args.gameplay_file):
            ap.error("--menu-file and --gameplay-file go together")
        if args.input or args.gameplay_after_seconds is not None:
            ap.error("two-session mode takes no input/threshold")
        with open(args.gameplay_file, encoding="utf-8") as f:
            game, d1, _ = parse_recording(f.read())
        with open(args.menu_file, encoding="utf-8") as f:
            menu, d2, _ = parse_recording(f.read())
        # A session reaching gameplay also passed through
        # boot/menu, so anything already in the menu recording is
        # menu/early ('m'); only gameplay entries absent from the
        # menu recording first appeared after the menu ('g').
        # Recording order is preserved within each phase. The
        # 'g' block is emitted first: HotFirstCatalog.java only
        # validates/installs, and the DXVK consumer fills the
        # High slots by phase bucket (g, then untagged, then m)
        # regardless of file order, using file order only within
        # a phase -- so block order is compatible either way,
        # and g-first keeps the MAX_ENTRIES truncation below
        # dropping the 'm' tail instead of gameplay entries.
        menu_names = {n for n, _ in menu}
        game_only = [(n, "g") for n, _ in game
                     if n not in menu_names]
        entries = game_only + [(n, "m") for n, _ in menu]
        print(f"menu={len(menu)} gameplay-only={len(game_only)} "
              f"dropped-invalid={d1 + d2}", file=sys.stderr)
    elif args.input:
        with open(args.input, encoding="utf-8") as f:
            rec, dropped, dupes = parse_recording(f.read())
        for name, elapsed in rec:
            phase = None
            if args.gameplay_after_seconds is not None \
                    and elapsed is not None:
                phase = "g" if elapsed >= args.gameplay_after_seconds \
                    else "m"
            entries.append((name, phase))
        untagged = sum(1 for _, p in entries if p is None)
        print(f"recorded={len(rec)} dropped-invalid={dropped} "
              f"duplicates={dupes} untagged={untagged}",
              file=sys.stderr)
        if args.gameplay_after_seconds is not None and untagged:
            print("warning: lines without elapsed seconds stay "
                  "untagged (old recording format)", file=sys.stderr)
    else:
        ap.error("give an input recording or --menu-file/--gameplay-file")

    entries = entries[:MAX_ENTRIES]
    if not entries and not args.placeholder:
        ap.error("zero valid entries; refusing to build an empty "
                 "catalog (wrong input file?)")
    text = build_catalog(entries, args.catalog_version, None)
    # Self-check: what we emit must pass the same validation the
    # launcher applies, or it would be silently ignored on device.
    parse_catalog(text)
    if args.out:
        with open(args.out, "w", encoding="utf-8") as f:
            f.write(text)
        print(f"wrote {args.out}: catalog_version="
              f"{args.catalog_version} entries={len(entries)}",
              file=sys.stderr)
    else:
        sys.stdout.write(text)
    return 0


if __name__ == "__main__":
    sys.exit(main())
