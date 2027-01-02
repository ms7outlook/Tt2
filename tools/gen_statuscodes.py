#!/usr/bin/env python3
"""Generate the OPC UA StatusCode X-macro table from the OPC Foundation CSV.

The gateway uses OPC UA StatusCode as its native quality type so that quality
survives the trip from a field device to a northbound OPC UA client without a
lossy translation step. That makes this table correctness-critical: a wrong
value here silently mislabels data quality everywhere. It is therefore
generated from the authoritative list rather than typed by hand.

Source:  third_party/opcua/StatusCode.csv
         (OPCFoundation/UA-Nodeset, Schema/StatusCode.csv)
Output:  libs/common/include/otgate/common/statuscode_table.inc

Regenerate with:  python3 tools/gen_statuscodes.py
"""

from __future__ import annotations

import csv
import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
CSV_PATH = ROOT / "third_party" / "opcua" / "StatusCode.csv"
OUT_PATH = ROOT / "libs" / "common" / "include" / "otgate" / "common" / "statuscode_table.inc"

HEADER = """\
// GENERATED FILE - DO NOT EDIT.
//
// Regenerate with:  python3 tools/gen_statuscodes.py
// Source:           third_party/opcua/StatusCode.csv
//                   (OPCFoundation/UA-Nodeset, Schema/StatusCode.csv)
//
// X-macro table of OPC UA status codes. Define OTGATE_STATUSCODE(name, value,
// description) before including, and undefine it afterwards.
//
//   #define OTGATE_STATUSCODE(name, value, desc) name = value,
//   #include "otgate/common/statuscode_table.inc"
//   #undef OTGATE_STATUSCODE
//
// {count} codes: {good} Good, {uncertain} Uncertain, {bad} Bad.

// clang-format off
"""


def escape(text: str) -> str:
    return text.replace("\\", "\\\\").replace('"', '\\"')


def main() -> int:
    if not CSV_PATH.is_file():
        print(f"error: missing {CSV_PATH}", file=sys.stderr)
        return 1

    rows: list[tuple[str, int, str]] = []
    with CSV_PATH.open(newline="", encoding="utf-8") as handle:
        for lineno, record in enumerate(csv.reader(handle), start=1):
            if not record or not record[0].strip():
                continue
            if len(record) < 2:
                print(f"error: {CSV_PATH}:{lineno}: too few fields", file=sys.stderr)
                return 1
            name = record[0].strip()
            try:
                value = int(record[1].strip(), 16)
            except ValueError:
                print(f"error: {CSV_PATH}:{lineno}: bad hex {record[1]!r}", file=sys.stderr)
                return 1
            description = record[2].strip() if len(record) > 2 else ""
            rows.append((name, value, description))

    if not rows:
        print("error: no status codes parsed", file=sys.stderr)
        return 1

    # Duplicate names would produce an ill-formed enum; duplicate values would
    # break the reverse lookup. Both are worth failing loudly on.
    seen_names: dict[str, int] = {}
    seen_values: dict[int, str] = {}
    for name, value, _ in rows:
        if name in seen_names:
            print(f"error: duplicate status name {name}", file=sys.stderr)
            return 1
        if value in seen_values:
            print(
                f"error: duplicate status value 0x{value:08X} "
                f"({name} and {seen_values[value]})",
                file=sys.stderr,
            )
            return 1
        seen_names[name] = value
        seen_values[value] = name

    good = sum(1 for _, v, _ in rows if v >> 30 == 0b00)
    uncertain = sum(1 for _, v, _ in rows if v >> 30 == 0b01)
    bad = sum(1 for _, v, _ in rows if v >> 30 == 0b10)

    width = max(len(name) for name, _, _ in rows)
    lines = [
        HEADER.format(count=len(rows), good=good, uncertain=uncertain, bad=bad)
    ]
    for name, value, description in rows:
        lines.append(
            f"OTGATE_STATUSCODE({name:<{width}}, 0x{value:08X}u, "
            f'"{escape(description)}")'
        )
    lines.append("")
    lines.append("// clang-format on")
    lines.append("")

    OUT_PATH.parent.mkdir(parents=True, exist_ok=True)
    OUT_PATH.write_text("\n".join(lines), encoding="utf-8")
    print(
        f"wrote {OUT_PATH.relative_to(ROOT)}: {len(rows)} codes "
        f"({good} good, {uncertain} uncertain, {bad} bad)"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
