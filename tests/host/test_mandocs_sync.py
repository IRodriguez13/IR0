#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Contract: sync-mandocs refreshes pages and prunes only its stale output."""

from __future__ import annotations

import importlib.util
import sys
import tempfile
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "scripts" / "build_mandocs.py"
SPEC = importlib.util.spec_from_file_location("build_mandocs", SCRIPT)
assert SPEC and SPEC.loader
mandocs = importlib.util.module_from_spec(SPEC)
sys.modules[SPEC.name] = mandocs
SPEC.loader.exec_module(mandocs)


def main() -> int:
    with tempfile.TemporaryDirectory() as tmp:
        prefix = Path(tmp)
        mandocs.MANDOC_ROOT = prefix / ".state"
        out_dir = prefix / "generated"
        out_dir.mkdir()
        (out_dir / "IR0-current.7").write_text("new page\n", encoding="utf-8")

        man7 = prefix / "share" / "man" / "man7"
        man7.mkdir(parents=True)
        stale = man7 / "IR0-stale.7"
        stale.write_text("old page\n", encoding="utf-8")
        unrelated = man7 / "local.7"
        unrelated.write_text("keep me\n", encoding="utf-8")

        manifest = mandocs.manifest_path("en")
        manifest.parent.mkdir(parents=True, exist_ok=True)
        manifest.write_text(
            f"prefix={prefix}\nlang=en\npages=IR0-current.7,IR0-stale.7,../escape.7\n",
            encoding="utf-8",
        )

        _, installed = mandocs.install_pages("en", out_dir, prefix)
        removed = mandocs.prune_stale_installed_pages("en", prefix, installed)
        mandocs.write_install_manifest("en", prefix, installed)

        assert (man7 / "IR0-current.7").read_text(encoding="utf-8") == "new page\n"
        assert not stale.exists()
        assert unrelated.read_text(encoding="utf-8") == "keep me\n"
        assert removed == [stale]
        assert "IR0-stale.7" not in manifest.read_text(encoding="utf-8")

    print("mandocs sync contract ok")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
