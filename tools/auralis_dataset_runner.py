#!/usr/bin/env python3
"""Prepare and transcribe an editable Auralis voice-training dataset.

This runner owns the safe, model-neutral stages used by Seed-VC, RVC and
GPT-SoVITS.  It never modifies source recordings.  The editable JSON manifest
is the hand-off boundary between automatic ASR and human transcript review.
"""

from __future__ import annotations

import argparse
import json
import math
import os
from pathlib import Path
import re
import shutil
import subprocess
import time


SUPPORTED_AUDIO = {".wav", ".flac", ".mp3", ".m4a", ".opus", ".ogg", ".aac"}
SCHEMA = "stellaria.auralis.guided-dataset.v1"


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
            destination = Path(progress_name)
            staging = destination.with_name(destination.name + ".tmp")
            staging.write_text(encoded, encoding="utf-8")
            os.replace(staging, destination)
        except OSError:
            pass


def fail(message: str) -> "NoReturn":
    emit("failed", 1.0, message)
    raise SystemExit(message)


def executable(name: str) -> str:
    candidate = shutil.which(name)
    if candidate:
        return candidate
    for prefix in (Path("/opt/homebrew/bin"), Path("/usr/local/bin")):
        path = prefix / name
        if path.is_file() and os.access(path, os.X_OK):
            return str(path)
    fail(f"找不到 {name}")


def duration(path: Path, ffprobe: str) -> float:
    result = subprocess.run(
        [ffprobe, "-v", "error", "-show_entries", "format=duration",
         "-of", "default=noprint_wrappers=1:nokey=1", str(path)],
        capture_output=True, text=True, errors="replace", check=False,
    )
    try:
        value = float(result.stdout.strip())
        return value if math.isfinite(value) and value > 0 else 0.0
    except ValueError:
        return 0.0


def silence_points(path: Path, ffmpeg: str, total: float) -> list[float]:
    result = subprocess.run(
        [ffmpeg, "-hide_banner", "-nostats", "-i", str(path), "-vn",
         "-af", "silencedetect=noise=-42dB:d=0.32", "-f", "null", "-"],
        capture_output=True, text=True, errors="replace", check=False,
    )
    starts = [float(value) for value in re.findall(
        r"silence_start:\s*([0-9.]+)", result.stderr)]
    ends = [float(value) for value in re.findall(
        r"silence_end:\s*([0-9.]+)", result.stderr)]
    points: list[float] = []
    for start, end in zip(starts, ends):
        midpoint = (start + end) * 0.5
        if 0.5 < midpoint < total - 0.5:
            points.append(midpoint)
    return points


def segment_ranges(total: float, silences: list[float]) -> list[tuple[float, float]]:
    if total < 1.0:
        return []
    result: list[tuple[float, float]] = []
    cursor = 0.0
    while total - cursor > 18.0:
        candidates = [point for point in silences if cursor + 5.0 <= point <= cursor + 18.0]
        boundary = min(candidates, key=lambda point: abs(point - (cursor + 12.0))) \
            if candidates else cursor + 16.0
        result.append((cursor, boundary - cursor))
        cursor = boundary
    if total - cursor >= 1.0:
        result.append((cursor, total - cursor))
    elif result:
        start, length = result[-1]
        result[-1] = (start, total - start)
    return result


def audio_inputs(source: Path) -> list[Path]:
    if source.is_file() and source.suffix.lower() in SUPPORTED_AUDIO:
        return [source]
    if source.is_dir():
        return sorted(path for path in source.rglob("*")
                      if path.is_file() and path.suffix.lower() in SUPPORTED_AUDIO)
    return []


def write_manifest(path: Path, document: dict[str, object]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    staging = path.with_name(path.name + ".tmp")
    staging.write_text(json.dumps(document, ensure_ascii=False, indent=2) + "\n",
                       encoding="utf-8")
    os.replace(staging, path)


def load_manifest(path: Path) -> dict[str, object]:
    try:
        document = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as error:
        fail(f"无法读取训练清单：{error}")
    if not isinstance(document, dict) or document.get("schema") != SCHEMA:
        fail("训练清单版本不受支持")
    return document


def prepare(args: argparse.Namespace) -> int:
    source = args.source.expanduser().resolve()
    workspace = args.workspace.expanduser().resolve()
    run_name = re.sub(r"[^0-9A-Za-z._-]+", "-", args.run_name).strip(".-")[:64]
    if not run_name:
        fail("训练名称不能为空")
    inputs = audio_inputs(source)
    if not inputs:
        fail("没有找到可读取的音频")
    ffmpeg, ffprobe = executable("ffmpeg"), executable("ffprobe")
    dataset_root = workspace / run_name / "guided-dataset"
    clips_root = dataset_root / "clips"
    clips_root.mkdir(parents=True, exist_ok=True)
    clips: list[dict[str, object]] = []
    for source_index, item in enumerate(inputs):
        total = duration(item, ffprobe)
        if total < 1.0:
            continue
        ranges = segment_ranges(total, silence_points(item, ffmpeg, total))
        for segment_index, (start, length) in enumerate(ranges):
            clip_id = f"clip-{source_index:04d}-{segment_index:03d}"
            output = clips_root / f"{clip_id}.wav"
            command = [
                ffmpeg, "-hide_banner", "-loglevel", "error", "-y",
                "-ss", f"{start:.3f}", "-t", f"{length:.3f}", "-i", str(item),
                "-vn", "-ac", "1", "-ar", "44100",
                "-af", "highpass=f=45,loudnorm=I=-20:TP=-2:LRA=11",
                "-c:a", "pcm_f32le", str(output),
            ]
            if subprocess.run(command, check=False).returncode != 0 or not output.is_file():
                continue
            clips.append({
                "id": clip_id,
                "audioPath": str(output),
                "sourceName": item.name,
                "startSeconds": round(start, 3),
                "durationSeconds": round(length, 3),
                "language": args.language,
                "text": "",
                "enabled": True,
                "reviewed": False,
            })
        emit("splitting", 0.05 + 0.75 * (source_index + 1) / len(inputs),
             f"正在智能切分音频 · {source_index + 1}/{len(inputs)}")
    if not clips:
        fail("没有生成符合要求的 1–18 秒音频片段")
    manifest = dataset_root / "dataset.json"
    write_manifest(manifest, {
        "schema": SCHEMA,
        "createdAtUnix": int(time.time()),
        "source": str(source),
        "sampleRateHz": 44100,
        "channels": 1,
        "clipCount": len(clips),
        "rightsConfirmed": bool(args.rights_confirmed),
        "clips": clips,
    })
    emit("complete", 1.0, f"切分完成 · {len(clips)} 个片段",
         outputs=[str(manifest)])
    return 0


def transcribe(args: argparse.Namespace) -> int:
    manifest = args.manifest.expanduser().resolve()
    document = load_manifest(manifest)
    try:
        import mlx_whisper
    except ImportError:
        fail("语音识别组件未安装，请运行 Provider 安装器的 --training-tools")
    clips = document.get("clips")
    if not isinstance(clips, list) or not clips:
        fail("训练清单中没有音频片段")
    enabled = [clip for clip in clips if isinstance(clip, dict) and clip.get("enabled", True)]
    for index, clip in enumerate(enabled):
        audio = Path(str(clip.get("audioPath", ""))).resolve()
        if not audio.is_file():
            fail(f"片段不存在：{audio.name}")
        language = str(clip.get("language") or args.language)
        result = mlx_whisper.transcribe(
            str(audio), path_or_hf_repo=args.asr_model,
            language=language if language != "auto" else None,
            condition_on_previous_text=False,
        )
        clip["text"] = str(result.get("text", "")).strip()
        clip["language"] = str(result.get("language") or language)
        clip["reviewed"] = False
        write_manifest(manifest, document)
        emit("transcribing", 0.05 + 0.90 * (index + 1) / len(enabled),
             f"正在识别文字 · {index + 1}/{len(enabled)}")
    emit("complete", 1.0, "自动识别完成，请逐条校对",
         outputs=[str(manifest)])
    return 0


def validate(args: argparse.Namespace) -> int:
    manifest = args.manifest.expanduser().resolve()
    document = load_manifest(manifest)
    clips = document.get("clips")
    if not isinstance(clips, list):
        fail("训练清单缺少片段")
    accepted = 0
    for clip in clips:
        if not isinstance(clip, dict) or not clip.get("enabled", True):
            continue
        audio = Path(str(clip.get("audioPath", ""))).resolve()
        text = str(clip.get("text", "")).strip()
        length = float(clip.get("durationSeconds", 0))
        if not audio.is_file() or not 1.0 <= length <= 20.0:
            fail("启用的片段中有音频丢失或时长异常")
        if args.require_text and not text:
            fail("请先补全所有启用片段的识别文本")
        accepted += 1
    if accepted < 1:
        fail("至少保留一个训练片段")
    emit("complete", 1.0, f"数据检查通过 · {accepted} 个片段",
         outputs=[str(manifest)])
    return 0


def main() -> int:
    parser = argparse.ArgumentParser()
    subparsers = parser.add_subparsers(dest="action", required=True)
    prepare_parser = subparsers.add_parser("prepare")
    prepare_parser.add_argument("--source", type=Path, required=True)
    prepare_parser.add_argument("--workspace", type=Path, required=True)
    prepare_parser.add_argument("--run-name", required=True)
    prepare_parser.add_argument("--language", choices=("zh", "en", "ja", "ko", "auto"), default="zh")
    prepare_parser.add_argument("--rights-confirmed", action="store_true")
    transcribe_parser = subparsers.add_parser("transcribe")
    transcribe_parser.add_argument("--manifest", type=Path, required=True)
    transcribe_parser.add_argument("--language", choices=("zh", "en", "ja", "ko", "auto"), default="zh")
    transcribe_parser.add_argument("--asr-model", default="mlx-community/whisper-small-mlx")
    validate_parser = subparsers.add_parser("validate")
    validate_parser.add_argument("--manifest", type=Path, required=True)
    validate_parser.add_argument("--require-text", action="store_true")
    args = parser.parse_args()
    if args.action == "prepare":
        return prepare(args)
    if args.action == "transcribe":
        return transcribe(args)
    return validate(args)


if __name__ == "__main__":
    raise SystemExit(main())
