#!/usr/bin/env python3
"""Offline RVC v1/v2 conversion through the isolated upstream MIT Provider."""

from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import subprocess
import sys
from typing import NoReturn


def emit(stage: str, progress: float, message: str, **extra: object) -> None:
    payload: dict[str, object] = {
        "stage": stage, "progress": progress, "message": message, **extra
    }
    encoded = json.dumps(payload, ensure_ascii=False)
    print(encoded, flush=True)
    progress_name = os.environ.get("AURALIS_PROGRESS_FILE", "")
    if progress_name:
        try:
            progress = Path(progress_name)
            staging = progress.with_name(progress.name + ".tmp")
            staging.write_text(encoded, encoding="utf-8")
            os.replace(staging, progress)
        except OSError:
            pass


def fail(message: str) -> NoReturn:
    emit("failed", 1.0, message)
    raise SystemExit(message)


def run_isolated(command: list[str]) -> subprocess.CompletedProcess[str]:
    """Run one conversion attempt while retaining the provider diagnostic.

    The progress side channel is written by the child itself, so buffering its
    terminal output here does not make the SwiftUI progress indicator stale.
    Keeping the text lets the supervisor report the actual upstream failure
    instead of reducing every Python exception to an unhelpful status code 1.
    """
    result = subprocess.run(
        command,
        check=False,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        errors="replace",
    )
    if result.stdout:
        print(result.stdout, end="" if result.stdout.endswith("\n") else "\n",
              flush=True)
    return result


def failure_detail(output: str) -> str:
    lines = [line.strip() for line in output.splitlines() if line.strip()]
    for line in reversed(lines):
        try:
            payload = json.loads(line)
        except json.JSONDecodeError:
            continue
        if payload.get("stage") == "failed" and payload.get("message"):
            return str(payload["message"])[:800]
    ignored = ("FutureWarning:", "WeightNorm.apply(", "Traceback (")
    for line in reversed(lines):
        if not line.startswith(ignored):
            return line[:800]
    return "Provider 未返回可用诊断"


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--provider-root", type=Path, required=True)
    parser.add_argument("--source", type=Path, required=True)
    parser.add_argument("--model", type=Path, required=True)
    parser.add_argument("--index", type=Path)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--pitch", type=int, default=0)
    parser.add_argument("--index-rate", type=float, default=0.45)
    parser.add_argument("--rms-mix", type=float, default=0.35)
    parser.add_argument("--protect", type=float, default=0.25)
    parser.add_argument("--internal-convert", action="store_true",
                        help=argparse.SUPPRESS)
    args = parser.parse_args()
    from auralis_basicx_client import rvc
    return rvc(args, emit)


if __name__ == "__main__":
    raise SystemExit(main())
