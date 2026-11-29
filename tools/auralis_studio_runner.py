#!/usr/bin/env python3
"""Isolated offline audio-production runner for Stellaria Auralis.

The runner intentionally invokes GPL providers as separate programs. It owns
only orchestration, safe paths, progress reporting, FFmpeg stitching and export.
"""

from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time
from typing import Callable


def emit(stage: str, progress: float, message: str, **extra: object) -> None:
    payload: dict[str, object] = {
        "stage": stage,
        "progress": max(0.0, min(1.0, progress)),
        "message": message,
    }
    payload.update(extra)
    encoded = json.dumps(payload, ensure_ascii=False)
    print(encoded, flush=True)
    progress_name = os.environ.get("AURALIS_PROGRESS_FILE", "")
    if progress_name:
        try:
            progress_path = Path(progress_name)
            staging = progress_path.with_name(progress_path.name + ".tmp")
            staging.write_text(encoded, encoding="utf-8")
            os.replace(staging, progress_path)
        except OSError:
            # Progress telemetry must never fail the audio production job.
            pass


def fail(message: str) -> "NoReturn":
    emit("failed", 1.0, message)
    raise SystemExit(message)


def run(
    command: list[str], *, cwd: Path | None = None,
    on_output: Callable[[str], None] | None = None,
) -> None:
    environment = os.environ.copy()
    # The regular Hugging Face HTTP transport has proved much more stable than
    # Xet on macOS beta networks and still downloads from the official host.
    environment.setdefault("HF_HUB_DISABLE_XET", "1")
    environment.setdefault("HF_HUB_DOWNLOAD_TIMEOUT", "60")
    environment.setdefault("PYTHONUNBUFFERED", "1")
    process = subprocess.Popen(
        command,
        cwd=cwd,
        env=environment,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        errors="replace",
        bufsize=1,
    )
    assert process.stdout is not None
    for line in process.stdout:
        line = line.strip()
        if line:
            print(json.dumps({"stage": "provider", "log": line}, ensure_ascii=False), flush=True)
            if on_output is not None:
                on_output(line)
    result = process.wait()
    if result != 0:
        fail(f"Provider 进程退出，状态码 {result}")


def newest_wave(directory: Path, after: float = 0.0) -> Path:
    candidates = [
        path for path in directory.rglob("*.wav")
        if path.is_file() and path.stat().st_mtime >= after
    ]
    if not candidates:
        fail(f"Provider 没有在 {directory} 生成 WAV")
    return max(candidates, key=lambda path: path.stat().st_mtime)


def safe_stem(path: Path) -> str:
    stem = re.sub(r"[^0-9A-Za-z._-]+", "_", path.stem).strip("._")
    return stem[:80] or "auralis"


def find_executable(name: str) -> str | None:
    resolved = shutil.which(name)
    if resolved:
        return resolved
    for prefix in (Path("/opt/homebrew/bin"), Path("/usr/local/bin")):
        candidate = prefix / name
        if candidate.is_file() and os.access(candidate, os.X_OK):
            return str(candidate)
    return None


def ffmpeg(*arguments: str) -> None:
    executable = find_executable("ffmpeg")
    if not executable:
        fail("找不到 FFmpeg；请先安装 FFmpeg")
    run([executable, "-hide_banner", "-loglevel", "warning", "-y", *arguments])


def normalize_separator_input(source: Path, destination: Path) -> Path:
    """Create the one canonical waveform accepted by every separator.

    ACE-Step exports 48 kHz while Mel-RoFormer and the downstream singer
    router are trained at 44.1 kHz.  Keeping the conversion at this provider
    boundary also makes resume deterministic: the original source is never
    modified and the normalized file lives only inside the job staging area.
    """
    emit("normalization", 0.03, "正在规范化分离输入为 44.1 kHz 双声道")
    ffmpeg(
        "-i", str(source), "-vn", "-ar", "44100", "-ac", "2",
        "-c:a", "pcm_f32le", str(destination),
    )
    return destination


def linear_headroom_gain_db(source: Path, ceiling_dbfs: float = -0.45) -> float:
    """Measure a float stem and return one constant, waveform-safe gain."""
    executable = find_executable("ffmpeg")
    if not executable:
        fail("找不到 FFmpeg；请先安装 FFmpeg")
    result = subprocess.run(
        [
            executable, "-hide_banner", "-nostats", "-i", str(source),
            "-vn", "-af", "astats=metadata=1:reset=0",
            "-f", "null", "-",
        ],
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        errors="replace",
        check=False,
    )
    peaks = [
        float(value) for value in re.findall(
            r"Peak level dB:\s*(-?\d+(?:\.\d+)?)", result.stdout,
        )
    ]
    if not peaks:
        return -6.0
    peak_dbfs = max(peaks)
    return min(0.0, ceiling_dbfs - peak_dbfs)


def export_stem(source: Path, destination: Path, codec: str = "pcm_f32le") -> None:
    # Neural separators may reconstruct a mathematically valid mixture while
    # individual float stems exceed 0 dBFS and crack in ordinary players.
    # A dynamic limiter audibly roughened guitar, bass and keyboard transients
    # in V14. Apply one constant gain to the whole stem instead: it changes
    # level only and preserves every sample-to-sample waveform relationship.
    gain_db = linear_headroom_gain_db(source)
    ffmpeg(
        "-i", str(source), "-vn",
        "-af", f"volume={gain_db:.3f}dB",
        "-ar", "44100", "-c:a", codec, str(destination),
    )


def extract_segment(source: Path, destination: Path, start: float, end: float) -> None:
    ffmpeg(
        "-ss", f"{start:.3f}", "-to", f"{end:.3f}", "-i", str(source),
        "-vn", "-ac", "1", "-ar", "44100", "-c:a", "pcm_f32le", str(destination),
    )


def stitch_segment(original: Path, converted: Path, destination: Path,
                   start: float, end: float) -> None:
    # Seed-VC length-adjust=1 keeps musical timing. Clamp the regenerated
    # segment to its source duration and join it between untouched regions.
    duration = max(0.01, end - start)
    graph = (
        "[0:a]aformat=sample_rates=44100:channel_layouts=mono,"
        "asplit=2[prein][postin];"
        f"[prein]atrim=0:{start:.6f},asetpts=PTS-STARTPTS[pre];"
        "[1:a]aformat=sample_rates=44100:channel_layouts=mono,"
        f"atrim=0:{duration:.6f},asetpts=PTS-STARTPTS[replacement];"
        f"[postin]atrim=start={end:.6f},asetpts=PTS-STARTPTS[post];"
        "[pre][replacement][post]concat=n=3:v=0:a=1[out]"
    )
    ffmpeg(
        "-i", str(original), "-i", str(converted),
        "-filter_complex", graph, "-map", "[out]",
        "-ar", "44100", "-c:a", "pcm_f32le", str(destination),
    )


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--source", type=Path, required=True)
    parser.add_argument("--reference", type=Path)
    parser.add_argument("--checkpoint", type=Path)
    parser.add_argument("--config", type=Path)
    parser.add_argument("--rvc-model", type=Path)
    parser.add_argument("--rvc-index", type=Path)
    parser.add_argument("--rvc-runner", type=Path)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--provider-root", type=Path, default=Path.home() /
                        "Library/Application Support/Stellaria Auralis/Providers")
    parser.add_argument("--separate", action="store_true")
    parser.add_argument("--separate-only", action="store_true")
    parser.add_argument(
        "--separator", choices=("mel-roformer", "leadfocus", "auralis-ensemble", "htdemucs-ft", "htdemucs"),
        default="mel-roformer",
    )
    parser.add_argument("--leadfocus-model", type=Path)
    parser.add_argument("--leadfocus-runner", type=Path)
    parser.add_argument("--mel-roformer-runner", type=Path)
    parser.add_argument("--singer-identity-runner", type=Path)
    parser.add_argument("--vocal-refiner", type=Path)
    parser.add_argument("--export-dry", action="store_true")
    parser.add_argument("--export-remix", action="store_true")
    parser.add_argument("--export-separated", action="store_true")
    parser.add_argument("--vocal-gain-db", type=float, default=4.0)
    parser.add_argument("--accompaniment-gain-db", type=float, default=0.0)
    parser.add_argument("--master-gain-db", type=float, default=0.0)
    parser.add_argument("--rvc-index-rate", type=float, default=0.45)
    parser.add_argument("--rvc-rms-mix", type=float, default=0.35)
    parser.add_argument("--rvc-protect", type=float, default=0.25)
    parser.add_argument("--preserve-f0", action="store_true")
    parser.add_argument("--pitch", type=int, default=0)
    parser.add_argument("--segment-start", type=float, default=0.0)
    parser.add_argument("--segment-end", type=float, default=0.0)
    parser.add_argument("--diffusion-steps", type=int, default=30)
    args = parser.parse_args()
    from auralis_basicx_client import studio
    return studio(args, emit)


if __name__ == "__main__":
    raise SystemExit(main())
