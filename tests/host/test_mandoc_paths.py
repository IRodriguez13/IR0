#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Contract: Make's manual viewers use the generator's output paths."""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]
DOCS_MK = (ROOT / "scripts" / "make" / "docs.mk").read_text(encoding="utf-8")

assert 'built="$(KERNEL_ROOT)/build/mandoc/$(MAN_LANG)"' in DOCS_MK
assert 'Documentation/mandocs/build/$(MAN_LANG)' not in DOCS_MK
assert "build/mandoc/$$lang/IR0-krnl.7" in DOCS_MK
assert "build/mandoc/$$lang/ir0-krnl.7" not in DOCS_MK

print("mandoc path contract ok")
