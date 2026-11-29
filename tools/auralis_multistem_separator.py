#!/usr/bin/env python3
"""Run an isolated, transactional multi-instrument Demucs separation."""

from __future__ import annotations

import argparse
import json
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path


STEMS = ("vocals", "drums", "bass", "guitar", "piano", "other")


def emit(stage: str, progress: float, message: str, **extra: object) -> None:
    payload: dict[str, object] = {
        "stage": stage,
        "progress": progress,
        "message": message,
    }
    payload.update(extra)
    print(json.dumps(payload, ensure_ascii=False), flush=True)


def run_demucs(
    python: Path,
    source: Path,
    output: Path,
    model: str,
    shifts: int,
    overlap: float,
    device: str,
) -> subprocess.CompletedProcess[str]:
    command = [
        str(python), "-m", "demucs",
        "-n", model,
        "--float32",
        "--shifts", str(shifts),
        "--overlap", str(overlap),
        "--clip-mode", "rescale",
        "-d", device,
        "-o", str(output),
        str(source),
    ]
    return subprocess.run(
        command,
        check=False,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        errors="replace",
    )


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--source", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--provider-root", type=Path, required=True)
    parser.add_argument("--model", default="htdemucs_6s")
    parser.add_argument("--shifts", type=int, default=1)
    parser.add_argument("--overlap", type=float, default=0.25)
    parser.add_argument("--device", choices=("auto", "mps", "cpu"), default="auto")
    args = parser.parse_args()

    source = args.source.expanduser().resolve()
    output = args.output.expanduser().resolve()
    provider_root = args.provider_root.expanduser().resolve()
    python = provider_root / "demucs-env/bin/python"
    ready = provider_root / "demucs.ready"
    if not source.is_file():
        raise ValueError(f"source audio does not exist: {source}")
    if not python.is_file() or not ready.is_file():
        raise ValueError("Demucs Provider is not installed or qualified")
    if args.model != "htdemucs_6s":
        raise ValueError("only the audited htdemucs_6s model is accepted")
    if not 0 <= args.shifts <= 5:
        raise ValueError("shifts must be between 0 and 5")
    if not 0.05 <= args.overlap <= 0.75:
        raise ValueError("overlap must be between 0.05 and 0.75")

    output.mkdir(parents=True, exist_ok=True)
    requested_device = args.device
    if requested_device == "auto":
        probe = subprocess.run(
            [
                str(python), "-c",
                "import torch; print('mps' if torch.backends.mps.is_available() else 'cpu')",
            ],
            check=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        requested_device = probe.stdout.strip() or "cpu"

    with tempfile.TemporaryDirectory(prefix="auralis-multistem-") as temporary:
        root = Path(temporary)
        raw = root / "raw"
        emit(
            "multi-stem", 0.04,
            f"Demucs HT 6轨正在使用 {requested_device.upper()} 分析歌曲")
        result = run_demucs(
            python, source, raw, args.model,
            args.shifts, args.overlap, requested_device)
        if result.returncode and requested_device == "mps":
            emit(
                "multi-stem", 0.08,
                "当前 PyTorch 算子未通过 MPS 执行，正在回退可靠 CPU 路径")
            shutil.rmtree(raw, ignore_errors=True)
            result = run_demucs(
                python, source, raw, args.model,
                args.shifts, args.overlap, "cpu")
        if result.returncode:
            raise RuntimeError(
                result.stdout.strip()
                or f"Demucs exited with status {result.returncode}")

        candidates = [
            path for path in raw.rglob("*")
            if path.is_dir() and all((path / f"{stem}.wav").is_file()
                                     for stem in STEMS)
        ]
        if len(candidates) != 1:
            raise RuntimeError(
                "Demucs did not produce one complete six-stem directory")
        separated = candidates[0]
        outputs: list[str] = []
        for index, stem in enumerate(STEMS):
            source_stem = separated / f"{stem}.wav"
            destination = output / f"{source.stem}_{stem}.wav"
            temporary_destination = destination.with_suffix(".wav.partial")
            shutil.copy2(source_stem, temporary_destination)
            os.replace(temporary_destination, destination)
            outputs.append(str(destination))
            emit(
                "multi-stem",
                0.82 + 0.15 * ((index + 1) / len(STEMS)),
                f"正在提交 {stem} 轨")

    emit(
        "complete", 1.0, "六轨分离完成",
        outputs=outputs,
        model=args.model,
    )
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except Exception as error:
        print(
            json.dumps({"error": str(error)}, ensure_ascii=False),
            file=sys.stderr,
        )
        raise SystemExit(1)
