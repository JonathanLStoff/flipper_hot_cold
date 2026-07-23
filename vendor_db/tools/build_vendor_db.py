#!/usr/bin/env python3
"""Builds a single, sorted, streaming-lookup-friendly vendor CSV out of the
raw IEEE OUI registry files in mac-address-vendor-database/data/raw/.

Output (vendor_db/oui_vendors.csv) has NO header row and NO real CSV quoting -
each line is just:

    <HEXPREFIX>,<Vendor Name>

- HEXPREFIX is 6 hex chars for MA-L/CID (the classic 24-bit OUI), 7 for
  MA-M, or 9 for MA-S/IAB (IEEE's newer smaller allocation blocks).
- The file is sorted ascending by HEXPREFIX. That's what lets the Flipper
  app's helpers/vendor_lookup.c do a single sequential read with an early
  exit, instead of ever loading the whole ~50k line file into RAM - see the
  comment at the top of that file for the matching lookup algorithm.
- Splitting is done on the *first* comma only, so vendor names containing
  commas don't need quoting/escaping on either the write or read side.
"""
import csv
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
RAW_DIR = ROOT / "mac-address-vendor-database" / "data" / "raw"
OUT_FILE = ROOT / "vendor_db" / "oui_vendors.csv"

# Order matters only for which source "wins" when two files somehow claim
# the same prefix (shouldn't happen with real IEEE data, but be defensive).
SOURCES = ["ma-l.csv", "ma-m.csv", "ma-s.csv", "iab.csv", "cid.csv"]
HEX_RE = re.compile(r"^[0-9A-F]+$")
VALID_LENGTHS = (6, 7, 9)


def load(path: Path):
    entries = []
    if not path.exists():
        print(f"  ! skipping missing {path.name}", file=sys.stderr)
        return entries

    with path.open(newline="", encoding="utf-8-sig") as f:
        reader = csv.DictReader(f)
        for row in reader:
            prefix = (row.get("Assignment") or "").strip().upper()
            vendor = (row.get("Organization Name") or "").strip()
            if not prefix or not vendor:
                continue
            if len(prefix) not in VALID_LENGTHS or not HEX_RE.match(prefix):
                continue
            vendor = " ".join(vendor.split())  # collapse embedded whitespace/newlines
            entries.append((prefix, vendor))
    return entries


def main():
    if not RAW_DIR.exists():
        print(
            f"error: {RAW_DIR} not found.\n"
            "Did you clone the mac-address-vendor-database submodule/folder?",
            file=sys.stderr,
        )
        sys.exit(1)

    all_entries = []
    for name in SOURCES:
        entries = load(RAW_DIR / name)
        print(f"  {name}: {len(entries)} entries")
        all_entries.extend(entries)

    if not all_entries:
        print("error: no vendor entries found in any source file", file=sys.stderr)
        sys.exit(1)

    merged = {}
    for prefix, vendor in all_entries:
        merged.setdefault(prefix, vendor)  # first source wins on duplicate prefix
    sorted_entries = sorted(merged.items(), key=lambda kv: kv[0])

    OUT_FILE.parent.mkdir(parents=True, exist_ok=True)
    with OUT_FILE.open("w", newline="\n", encoding="ascii", errors="replace") as f:
        for prefix, vendor in sorted_entries:
            f.write(f"{prefix},{vendor}\n")

    print(f"Wrote {len(sorted_entries)} vendor entries to {OUT_FILE}")


if __name__ == "__main__":
    main()
