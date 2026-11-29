#!/usr/bin/env python3
"""Local MLX Mel-Band RoFormer vocal-boundary Provider.

The Provider is deliberately two-stem and conservative: the model predicts
total vocals, while accompaniment is always the exact mixture residual.  It
does not attempt LeadFocus's separate lead/backing role assignment.
"""

from __future__ import annotations

import argparse
import hashlib
import json
from pathlib import Path


SAMPLE_RATE = 44_100
DEFAULT_CHUNK_FRAMES = 352_800
EXPECTED_WEIGHT_SHA256 = (
    "312c38e5b698f8dfaa4d6064e8f79010744825828917871a9d22673a43eb7fe5"
)


def fail(message: str) -> None:
    raise SystemExit(message)


def emit(stage: str, progress: float, message: str, **values) -> None:
    print(json.dumps({
        "stage": stage,
        "progress": max(0.0, min(1.0, progress)),
        "message": message,
        **values,
    }, ensure_ascii=False), flush=True)


def sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        while block := stream.read(4 << 20):
            digest.update(block)
    return digest.hexdigest()


def protect_instrument_phase(mixture, vocal, strength: float):
    """Return a confidence-bounded vocal estimate for a single model chunk.

    A waveform separator can reconstruct the mix exactly while subtracting an
    instrument with the wrong phase from the residual accompaniment.  A
    mixture-phase Wiener estimate is more conservative in uncertain bins.  We
    blend it only into the exported stem boundary; lead/backing routing still
    receives one complementary total-vocal waveform.
    """
    if strength <= 0.0:
        return vocal
    import numpy as np
    from scipy.signal import istft, stft

    protected = np.zeros_like(vocal)
    for channel in range(vocal.shape[0]):
        _, _, mixture_spec = stft(
            mixture[channel], fs=SAMPLE_RATE, window="hann",
            nperseg=2048, noverlap=1536, boundary="zeros", padded=True,
        )
        _, _, vocal_spec = stft(
            vocal[channel], fs=SAMPLE_RATE, window="hann",
            nperseg=2048, noverlap=1536, boundary="zeros", padded=True,
        )
        residual_spec = mixture_spec - vocal_spec
        vocal_power = np.abs(vocal_spec) ** 1.5
        residual_power = np.abs(residual_spec) ** 1.5
        confidence = vocal_power / np.maximum(
            vocal_power + residual_power, 1.0e-10,
        )
        conservative_spec = confidence * mixture_spec
        blended_spec = (
            (1.0 - strength) * vocal_spec
            + strength * conservative_spec
        )
        _, waveform = istft(
            blended_spec, fs=SAMPLE_RATE, window="hann",
            nperseg=2048, noverlap=1536, input_onesided=True,
            boundary=True,
        )
        protected[channel] = waveform[:vocal.shape[1]]
    return protected


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--model", type=Path, required=True)
    parser.add_argument("--source", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--chunk-frames", type=int,
                        default=DEFAULT_CHUNK_FRAMES)
    parser.add_argument("--overlap-ratio", type=float, default=0.5)
    # Experimental only. Mixture-phase Wiener projection damaged guitar,
    # bass and keyboard transients in the V14 listening gate, so production
    # keeps the model's original float estimate and exact residual.
    parser.add_argument("--instrument-protection", type=float, default=0.0)
    parser.add_argument("--skip-integrity-check", action="store_true")
    args = parser.parse_args()

    import mlx.core as mx
    import numpy as np
    import soundfile as sf
    from mlx_audio.sts.models.mel_roformer import (
        MelRoFormer,
        MelRoFormerConfig,
    )

    model_root = args.model.expanduser().resolve()
    weights = model_root / "model.safetensors"
    config = model_root / "config.json"
    license_path = model_root / "LICENSE"
    if not all(path.is_file() for path in (weights, config, license_path)):
        fail("Mel-RoFormer 模型目录不完整")
    if not args.skip_integrity_check:
        actual_sha256 = sha256(weights)
        if actual_sha256 != EXPECTED_WEIGHT_SHA256:
            fail(
                "Mel-RoFormer 权重完整性校验失败："
                f"{actual_sha256}"
            )

    source_path = args.source.expanduser().resolve()
    audio, rate = sf.read(
        source_path, dtype="float32", always_2d=True,
    )
    if rate != SAMPLE_RATE:
        fail("Mel-RoFormer 输入必须先规范化为 44.1 kHz")
    if audio.shape[1] == 1:
        audio = np.repeat(audio, 2, axis=1)
    if audio.shape[1] != 2:
        fail("Mel-RoFormer 输入必须是单声道或双声道")
    mixture = np.ascontiguousarray(audio[:, :2].T)
    total = mixture.shape[-1]
    chunk = max(44_100, int(args.chunk_frames))
    if chunk % 2:
        fail("Mel-RoFormer chunk 必须为偶数")
    if not 0.25 <= args.overlap_ratio <= 0.75:
        fail("Mel-RoFormer 重叠比例必须位于 0.25 到 0.75")
    if not 0.0 <= args.instrument_protection <= 1.0:
        fail("乐器相位保护强度必须位于 0 到 1")
    overlap = int(round(chunk * args.overlap_ratio))
    stride = chunk - overlap
    starts = list(range(0, max(1, total), stride))

    emit("loading", 0.01, "正在加载 MLX Mel-Band RoFormer")
    model = MelRoFormer.from_pretrained(
        str(model_root),
        config=MelRoFormerConfig.kim_vocal_2(),
    )
    model.eval()
    output = np.zeros((2, total), dtype=np.float32)
    weights_sum = np.zeros(total, dtype=np.float32)
    ramp_up = np.sin(
        np.linspace(0.0, np.pi / 2.0, overlap, dtype=np.float32)
    ) ** 2
    ramp_down = np.cos(
        np.linspace(0.0, np.pi / 2.0, overlap, dtype=np.float32)
    ) ** 2
    emit(
        "inference", 0.03,
        f"Mel-RoFormer 开始总人声分离 · {len(starts)} 段 · MLX",
    )
    for index, start in enumerate(starts):
        length = min(chunk, total - start)
        block = np.zeros((2, chunk), dtype=np.float32)
        block[:, :length] = mixture[:, start:start + length]
        predicted = model(mx.array(block[None]))[0]
        mx.eval(predicted)
        vocal = np.asarray(predicted, dtype=np.float32)[:, :length]
        vocal = protect_instrument_phase(
            block[:, :length], vocal, args.instrument_protection,
        )
        window = np.ones(length, dtype=np.float32)
        ramp = min(overlap, length // 2)
        if ramp and start != 0:
            window[:ramp] = ramp_up[:ramp]
        if ramp and start + length < total:
            window[-ramp:] = ramp_down[-ramp:]
        output[:, start:start + length] += vocal * window[None]
        weights_sum[start:start + length] += window
        emit(
            "inference",
            0.03 + 0.93 * (index + 1) / len(starts),
            f"Mel-RoFormer 总人声分离 {index + 1}/{len(starts)}",
        )
    vocals = output / np.maximum(weights_sum[None], 1e-6)
    accompaniment = mixture - vocals
    destination = args.output.expanduser().resolve()
    destination.mkdir(parents=True, exist_ok=True)
    vocal_path = destination / f"{source_path.stem}_vocals.wav"
    accompaniment_path = (
        destination / f"{source_path.stem}_accompaniment.wav"
    )
    reconstruction_path = (
        destination / f"{source_path.stem}_reconstruction.wav"
    )
    sf.write(
        vocal_path, vocals.T, SAMPLE_RATE, subtype="FLOAT",
    )
    sf.write(
        accompaniment_path, accompaniment.T, SAMPLE_RATE, subtype="FLOAT",
    )
    sf.write(
        reconstruction_path, (vocals + accompaniment).T,
        SAMPLE_RATE, subtype="FLOAT",
    )
    emit(
        "complete", 1.0, "Mel-RoFormer 总人声与伴奏分离完成",
        outputs=[
            str(vocal_path),
            str(accompaniment_path),
            str(reconstruction_path),
        ],
        mixtureConsistencyMAE=float(
            np.mean(np.abs(vocals + accompaniment - mixture))
        ),
        overlapRatio=args.overlap_ratio,
        instrumentProtection=args.instrument_protection,
        vocalPeak=float(np.max(np.abs(vocals))),
        accompanimentPeak=float(np.max(np.abs(accompaniment))),
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
