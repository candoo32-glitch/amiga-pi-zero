#!/usr/bin/env python3
"""Build a JSON catalog of standard DD Amiga ADFs from a local media directory."""

import argparse
import json
import os
from pathlib import Path

ADF_BYTES = 901_120


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "root", nargs="?", type=Path,
        default=Path(os.environ.get("AMIGA_ADF_ROOT", "media")),
        help="Amiga ADF asset root (or set AMIGA_ADF_ROOT)",
    )
    parser.add_argument(
        "output", nargs="?", type=Path,
        default=Path("emulator/pi/disk_catalog.json"),
    )
    args = parser.parse_args()
    root = args.root.resolve(strict=True)
    entries = []
    for directory, subdirs, filenames in os.walk(root, followlinks=False):
        subdirs.sort(key=str.casefold)
        for filename in filenames:
            if Path(filename).suffix.casefold() != ".adf":
                continue
            path = Path(directory, filename)
            try:
                target = path.resolve(strict=True)
                target.relative_to(root)
                if not target.is_file() or target.stat().st_size != ADF_BYTES:
                    continue
            except (OSError, ValueError):
                continue
            relative = path.relative_to(root).as_posix()
            top = relative.partition("/")[0]
            category = (
                "Workbench" if top.casefold() == "workbench"
                else "Games" if top.casefold() == "games"
                else "Other"
            )
            entries.append({"name": path.stem, "path": relative, "category": category})
    category_order = {"Workbench": 0, "Games": 1, "Other": 2}
    entries.sort(key=lambda item: (
        category_order[item["category"]], item["path"].casefold(), item["path"]
    ))
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(
        json.dumps(entries, ensure_ascii=True, separators=(",", ":")) + "\n",
        encoding="ascii",
    )
    counts = {name: sum(item["category"] == name for item in entries)
              for name in ("Workbench", "Games", "Other")}
    print(f"Wrote {len(entries)} standard ADF entries to {args.output}: {counts}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
