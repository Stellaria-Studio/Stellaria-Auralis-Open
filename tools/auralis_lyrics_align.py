#!/usr/bin/env python3
"""Align fixed lyrics to local Whisper word timestamps.

This is the recoverable alignment Provider used by Song Graph.  It never
rewrites the source audio and writes JSON/LRC into the caller's staging
directory so the job controller can commit them atomically.
"""

from __future__ import annotations

import argparse
import difflib
import json
import re
import unicodedata
from pathlib import Path


def normalized_characters(value: str) -> list[str]:
    result: list[str] = []
    for character in unicodedata.normalize("NFKC", value).lower():
        if character.isalnum() or "\u3400" <= character <= "\u9fff":
            result.append(character)
    return result


def timestamped_characters(result: dict) -> tuple[list[str], list[tuple[float, float]]]:
    characters: list[str] = []
    times: list[tuple[float, float]] = []
    for segment in result.get("segments") or []:
        words = segment.get("words") or []
        if not words:
            words = [{
                "word": segment.get("text", ""),
                "start": segment.get("start", 0.0),
                "end": segment.get("end", segment.get("start", 0.0)),
            }]
        for word in words:
            normalized = normalized_characters(str(word.get("word", "")))
            if not normalized:
                continue
            start = float(word.get("start", segment.get("start", 0.0)))
            end = float(word.get("end", segment.get("end", start)))
            duration = max(0.0, end - start)
            for index, character in enumerate(normalized):
                character_start = start + duration * index / len(normalized)
                character_end = start + duration * (index + 1) / len(normalized)
                characters.append(character)
                times.append((character_start, character_end))
    return characters, times


def align_lines(lyrics: str, recognized: list[str],
                timestamps: list[tuple[float, float]]) -> list[dict]:
    lines = [line.strip() for line in lyrics.splitlines() if line.strip()]
    target = [character for line in lines for character in normalized_characters(line)]
    matcher = difflib.SequenceMatcher(a=target, b=recognized, autojunk=False)
    target_to_recognized: dict[int, int] = {}
    for block in matcher.get_matching_blocks():
        for offset in range(block.size):
            target_to_recognized[block.a + offset] = block.b + offset

    output: list[dict] = []
    target_offset = 0
    previous_end = 0.0
    for index, line in enumerate(lines):
        line_characters = normalized_characters(line)
        mapped = [
            target_to_recognized[position]
            for position in range(target_offset, target_offset + len(line_characters))
            if position in target_to_recognized
        ]
        if mapped:
            start = timestamps[min(mapped)][0]
            end = timestamps[max(mapped)][1]
            confidence = len(mapped) / max(1, len(line_characters))
        else:
            start = previous_end
            end = previous_end
            confidence = 0.0
        start = max(previous_end, start)
        end = max(start, end)
        output.append({
            "index": index,
            "text": line,
            "start": round(start, 4),
            "end": round(end, 4),
            "confidence": round(confidence, 4),
        })
        previous_end = end
        target_offset += len(line_characters)
    return output


def lrc_timestamp(seconds: float) -> str:
    centiseconds = max(0, round(seconds * 100))
    return f"{centiseconds // 6000:02d}:{(centiseconds % 6000) / 100:05.2f}"


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--audio", type=Path, required=True)
    parser.add_argument("--lyrics", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--model", default="mlx-community/whisper-small-mlx")
    parser.add_argument("--language")
    arguments = parser.parse_args()

    audio = arguments.audio.expanduser().resolve()
    lyrics_path = arguments.lyrics.expanduser().resolve()
    output = arguments.output.expanduser().resolve()
    if not audio.is_file() or not lyrics_path.is_file():
        raise SystemExit("audio or lyrics file is missing")

    import mlx_whisper

    options = {
        "path_or_hf_repo": arguments.model,
        "word_timestamps": True,
        "verbose": False,
    }
    if arguments.language:
        options["language"] = arguments.language
    recognition = mlx_whisper.transcribe(str(audio), **options)
    recognized, timestamps = timestamped_characters(recognition)
    lyrics = lyrics_path.read_text(encoding="utf-8")
    lines = align_lines(lyrics, recognized, timestamps)
    if not lines:
        raise SystemExit("lyrics contain no alignable lines")

    output.mkdir(parents=True, exist_ok=True)
    report = {
        "schema_version": 1,
        "provider": "mlx-whisper-fixed-lyrics",
        "source": str(audio),
        "model": arguments.model,
        "recognized_text": recognition.get("text", "").strip(),
        "average_confidence": round(
            sum(line["confidence"] for line in lines) / len(lines), 4),
        "lines": lines,
    }
    (output / "lyrics-alignment.json").write_text(
        json.dumps(report, ensure_ascii=False, indent=2) + "\n",
        encoding="utf-8",
    )
    (output / "lyrics-alignment.lrc").write_text(
        "".join(
            f"[{lrc_timestamp(line['start'])}]{line['text']}\n"
            for line in lines
        ),
        encoding="utf-8",
    )
    print(json.dumps({
        "stage": "complete",
        "progress": 1.0,
        "outputs": [
            str(output / "lyrics-alignment.json"),
            str(output / "lyrics-alignment.lrc"),
        ],
    }, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
