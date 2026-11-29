#!/usr/bin/env python3
"""GPT-SoVITS frontend for the shared BasicX service."""

from __future__ import annotations

import argparse
import io
import json
import math
import os
from pathlib import Path
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.parse
import urllib.request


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


def fail(message: str) -> "NoReturn":
    emit("failed", 1.0, message)
    raise SystemExit(message)


def validate_tuning(args: argparse.Namespace) -> None:
    checks = (
        (1 <= args.top_k <= 100, "Top K 必须在 1–100 之间"),
        (0.05 <= args.top_p <= 1.0, "Top P 必须在 0.05–1.0 之间"),
        (0.1 <= args.temperature <= 1.5, "随机度必须在 0.1–1.5 之间"),
        (1.0 <= args.repetition_penalty <= 2.0,
         "重复抑制必须在 1.0–2.0 之间"),
        (0.6 <= args.speed_factor <= 1.4, "语速必须在 0.6–1.4 之间"),
        (0.0 <= args.fragment_interval <= 2.0, "句间停顿必须在 0–2 秒之间"),
        (-36.0 <= args.target_lufs <= -9.0, "目标响度必须在 -36 至 -9 dB 之间"),
        (-12.0 <= args.output_gain_db <= 12.0, "输出增益必须在 ±12 dB 以内"),
        (0.0 <= args.high_frequency_protection <= 1.0,
         "高频保护必须在 0–1 之间"),
        (-3.0 <= args.peak_ceiling_db <= -0.1,
         "峰值上限必须在 -3 至 -0.1 dB 之间"),
    )
    for valid, message in checks:
        if not valid:
            fail(message)


def inference_request(args: argparse.Namespace, reference: Path) -> dict[str, object]:
    return {
        "text": args.text.strip(),
        "text_lang": args.text_language,
        "ref_audio_path": str(reference),
        "aux_ref_audio_paths": [],
        "prompt_text": args.prompt_text.strip(),
        "prompt_lang": args.prompt_language,
        "top_k": args.top_k,
        "top_p": args.top_p,
        "temperature": args.temperature,
        "text_split_method": args.text_split_method,
        "batch_size": 1,
        "split_bucket": True,
        "speed_factor": args.speed_factor,
        "fragment_interval": args.fragment_interval,
        "seed": args.seed,
        "parallel_infer": True,
        "repetition_penalty": args.repetition_penalty,
        "streaming_mode": False,
    }


def postprocess_audio(audio: object, sample_rate: int, args: argparse.Namespace,
                      np: object) -> object:
    samples = np.asarray(audio, dtype=np.float32).reshape(-1)
    if not samples.size:
        fail("GPT-SoVITS 生成了空音频")
    samples = np.nan_to_num(samples, copy=False, nan=0.0, posinf=0.0, neginf=0.0)
    samples -= float(np.mean(samples))

    protection = float(args.high_frequency_protection)
    if protection > 0.0 and samples.size >= 1_024 and sample_rate > 16_000:
        spectrum = np.fft.rfft(samples)
        frequencies = np.fft.rfftfreq(samples.size, 1.0 / sample_rate)
        start = min(7_000.0, sample_rate * 0.32)
        span = max(1.0, sample_rate * 0.5 - start)
        transition = np.clip((frequencies - start) / span, 0.0, 1.0)
        # At maximum protection the extreme top end is reduced by 4 dB.  The
        # speech band and pitch contour are untouched; this only damps the
        # brittle ultrasonic edge common in small cross-language fine-tunes.
        gain = np.power(10.0, (-4.0 * protection * transition) / 20.0)
        samples = np.fft.irfft(spectrum * gain, n=samples.size).astype(np.float32)

    rms = math.sqrt(float(np.mean(samples * samples)) + 1.0e-12)
    target = math.pow(10.0, float(args.target_lufs) / 20.0)
    loudness_gain = min(math.pow(10.0, 6.0 / 20.0), target / max(rms, 1.0e-6))
    output_gain = math.pow(10.0, float(args.output_gain_db) / 20.0)
    samples *= loudness_gain * output_gain

    ceiling = math.pow(10.0, float(args.peak_ceiling_db) / 20.0)
    peak = float(np.max(np.abs(samples)))
    if peak > ceiling:
        # Continuous soft limiting avoids the hard-edged crackle caused by a
        # simple sample clamp, then an exact ceiling protects PCM export.
        drive = max(1.0, peak / max(ceiling, 1.0e-6))
        samples = (
            np.tanh(samples * drive / ceiling) /
            math.tanh(drive) * ceiling
        ).astype(np.float32)
        final_peak = float(np.max(np.abs(samples)))
        if final_peak > ceiling:
            samples *= ceiling / final_peak
    return samples


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--provider-root", type=Path, required=True)
    parser.add_argument("--reference", type=Path, required=True)
    parser.add_argument("--prompt-text", required=True)
    parser.add_argument("--text", required=True)
    parser.add_argument("--prompt-language", choices=("zh", "en", "ja"), default="zh")
    parser.add_argument("--text-language", choices=("zh", "en", "ja", "auto"), default="zh")
    parser.add_argument("--gpt-checkpoint", type=Path)
    parser.add_argument("--sovits-checkpoint", type=Path)
    parser.add_argument("--resident-url", default="")
    parser.add_argument("--resident-session", default="")
    parser.add_argument("--top-k", type=int, default=8)
    parser.add_argument("--top-p", type=float, default=0.90)
    parser.add_argument("--temperature", type=float, default=0.75)
    parser.add_argument(
        "--text-split-method",
        choices=("cut0", "cut1", "cut2", "cut3", "cut4", "cut5"),
        default="cut2",
    )
    parser.add_argument("--speed-factor", type=float, default=1.0)
    parser.add_argument("--fragment-interval", type=float, default=0.25)
    parser.add_argument("--seed", type=int, default=-1)
    parser.add_argument("--repetition-penalty", type=float, default=1.30)
    parser.add_argument("--target-lufs", type=float, default=-18.0)
    parser.add_argument("--output-gain-db", type=float, default=0.0)
    parser.add_argument("--high-frequency-protection", type=float, default=0.35)
    parser.add_argument("--peak-ceiling-db", type=float, default=-1.0)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    validate_tuning(args)
    from auralis_basicx_client import tts
    return tts(args, emit, postprocess_audio)


if __name__ == "__main__":
    raise SystemExit(main())
