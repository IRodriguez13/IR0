#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Validate the explicit English/Spanish documentation mirror contract."""

from pathlib import Path
import re

ROOT = Path(__file__).resolve().parents[2]
EN = ROOT / "Documentation"
ES = EN / "esp"


def main() -> None:
    errors = []
    for page in sorted(ES.glob("*.md")):
        if page.name == "README.md":
            continue
        if not (EN / page.name).exists():
            errors.append(f"{page.relative_to(ROOT)} has no English source")

        text = page.read_text(encoding="utf-8")
        for target in re.findall(r"\]\(([^)#]+)", text):
            if "://" in target or target.startswith("#"):
                continue
            resolved = (page.parent / target).resolve()
            if not resolved.exists():
                errors.append(f"{page.relative_to(ROOT)}: broken link {target}")

    if errors:
        raise SystemExit("docs mirror check failed:\n- " + "\n- ".join(errors))
    print(f"docs mirror contract ok ({len(list(ES.glob('*.md')))} Spanish pages)")


if __name__ == "__main__":
    main()
