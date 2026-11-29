#!/usr/bin/env python3
"""Apply Auralis safety constraints to the isolated upstream RVC Provider."""

from __future__ import annotations

from pathlib import Path
import sys


def main() -> int:
    if len(sys.argv) != 2:
        raise SystemExit("usage: prepare_rvc_provider.py <rvc-provider-root>")
    root = Path(sys.argv[1]).expanduser().resolve()
    module = root / "infer/vc/modules.py"
    source = module.read_text(encoding="utf-8")
    old = 'torch.load(person, map_location="cpu")'
    new = 'torch.load(person, map_location="cpu", weights_only=True)'
    if new not in source:
        if old not in source:
            raise SystemExit("unsupported upstream RVC model-loading contract")
        module.write_text(source.replace(old, new, 1), encoding="utf-8")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
