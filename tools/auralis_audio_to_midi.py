#!/usr/bin/env python3
"""Transcribe local audio to MIDI through the isolated Basic Pitch provider."""

from __future__ import annotations

import argparse
import json
import os
from pathlib import Path


def emit(stage: str, progress: float, message: str, **extra: object) -> None:
    payload = {
        "stage": stage,
        "progress": progress,
        "message": message,
        **extra,
    }
    encoded = json.dumps(payload, ensure_ascii=False)
    print(encoded, flush=True)
    progress_path = os.environ.get("AURALIS_PROGRESS_FILE")
    if progress_path:
        target = Path(progress_path)
        temporary = target.with_suffix(target.suffix + ".partial")
        temporary.write_text(encoded, encoding="utf-8")
        os.replace(temporary, target)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--audio", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--onset-threshold", type=float, default=0.5)
    parser.add_argument("--frame-threshold", type=float, default=0.3)
    parser.add_argument("--minimum-note-length-ms", type=float, default=80)
    parser.add_argument("--minimum-frequency", type=float, default=55)
    parser.add_argument("--maximum-frequency", type=float, default=1760)
    parser.add_argument("--pitch-bends", action="store_true")
    arguments = parser.parse_args()

    audio = arguments.audio.expanduser().resolve()
    output = arguments.output.expanduser().resolve()
    if not audio.is_file():
        raise SystemExit("歌曲转 MIDI 的输入文件不存在")
    if not 0 < arguments.onset_threshold < 1:
        raise SystemExit("onset threshold must be between 0 and 1")
    if not 0 < arguments.frame_threshold < 1:
        raise SystemExit("frame threshold must be between 0 and 1")
    if arguments.minimum_frequency >= arguments.maximum_frequency:
        raise SystemExit("minimum frequency must be below maximum frequency")

    emit("loading", 0.08, "正在加载 Basic Pitch ONNX 模型")
    from basic_pitch import ICASSP_2022_MODEL_PATH
    from basic_pitch.inference import predict

    emit("transcription", 0.22, "正在识别音符、力度与弯音")
    _model_output, midi, note_events = predict(
        str(audio),
        ICASSP_2022_MODEL_PATH,
        onset_threshold=arguments.onset_threshold,
        frame_threshold=arguments.frame_threshold,
        minimum_note_length=arguments.minimum_note_length_ms,
        minimum_frequency=arguments.minimum_frequency,
        maximum_frequency=arguments.maximum_frequency,
        multiple_pitch_bends=arguments.pitch_bends,
    )
    output.parent.mkdir(parents=True, exist_ok=True)
    partial = output.with_suffix(output.suffix + ".partial")
    midi.write(str(partial))
    os.replace(partial, output)
    emit(
        "complete", 1.0, "MIDI 已生成",
        outputs=[str(output)], notes=len(note_events))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
