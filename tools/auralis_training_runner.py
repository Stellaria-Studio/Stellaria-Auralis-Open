#!/usr/bin/env python3
"""Auralis dataset frontend; training commands execute in BasicX ProviderRegions."""

from __future__ import annotations

import argparse
from contextlib import closing
import json
import math
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import sys
import time

SUPPORTED_AUDIO = {".wav", ".flac", ".mp3", ".m4a", ".opus", ".ogg", ".aac"}


def emit(stage: str, progress: float, message: str, **extra: object) -> None:
    payload: dict[str, object] = {
        "stage": stage,
        "progress": max(0.0, min(1.0, progress)),
        "message": message,
    }
    payload.update(extra)
    encoded = json.dumps(payload, ensure_ascii=True)
    print(encoded, flush=True)
    progress_name = os.environ.get("AURALIS_PROGRESS_FILE", "")
    if progress_name:
        try:
            progress_path = Path(progress_name)
            staging = progress_path.with_name(progress_path.name + ".tmp")
            staging.write_text(encoded, encoding="utf-8")
            os.replace(staging, progress_path)
        except OSError:
            pass


def fail(message: str) -> "NoReturn":
    emit("failed", 1.0, message)
    raise SystemExit(message)


def find_executable(name: str) -> str | None:
    resolved = shutil.which(name)
    if resolved:
        return resolved
    for prefix in (Path("/opt/homebrew/bin"), Path("/usr/local/bin")):
        candidate = prefix / name
        if candidate.is_file() and os.access(candidate, os.X_OK):
            return str(candidate)
    return None


def terminate_child(_signum: int, _frame: object) -> None:
    # Unwinding closes the common process client's ephemeral connection.
    # The Resident cancels the process tree and fences its device lease.
    emit("cancelled", 1.0, "训练已取消；已有检查点保持不变")
    raise SystemExit(130)


def run(command: list[str], *, cwd: Path | None = None,
        max_steps: int = 0, extra_env: dict[str, str] | None = None,
        label: str = "模型", device: str = "gpu") -> None:
    from auralis_basicx_client import managed_process
    environment = {"HF_HUB_DISABLE_XET": "1", "HF_HUB_DOWNLOAD_TIMEOUT": "60",
                   "PYTHONUNBUFFERED": "1", "PYTORCH_ENABLE_MPS_FALLBACK": "1"}
    if cwd is not None:
        environment["PYTHONPATH"] = str(cwd) + os.pathsep + os.environ.get("PYTHONPATH", "")
    environment.update(extra_env or {})
    with closing(managed_process(command, cwd=cwd, environment=environment, device=device)) as events:
        for event in events:
            if event["state"] in {"queued", "admitted"}:
                emit("training", .23, f"BasicX {event['state']} · {label}")
            elif event["state"] == "output":
                for line in event.get("text", "").splitlines():
                    if not line: continue
                    print(json.dumps({"stage": "provider", "log": line}, ensure_ascii=True), flush=True)
                    match = re.search(r"(?:step|iters?)[^0-9]{0,8}([0-9]+)", line, re.IGNORECASE)
                    if match and max_steps > 0:
                        step = min(max_steps, int(match.group(1)))
                        emit("training", .25 + .70 * step / max_steps,
                             f"{label}训练 · {step}/{max_steps}", step=step)
            elif event["state"] in {"failed", "error"}:
                fail(f"BasicX 训练失败：{event.get('message', event.get('exit_code'))}")


def media_duration(path: Path, ffprobe: str) -> float:
    result = subprocess.run(
        [ffprobe, "-v", "error", "-show_entries", "format=duration",
         "-of", "default=noprint_wrappers=1:nokey=1", str(path)],
        capture_output=True, text=True, errors="replace", check=False,
    )
    try:
        value = float(result.stdout.strip())
        return value if math.isfinite(value) else 0.0
    except ValueError:
        return 0.0


def prepare_dataset(source: Path, destination: Path) -> tuple[list[Path], dict[str, object]]:
    ffmpeg = find_executable("ffmpeg")
    ffprobe = find_executable("ffprobe")
    if not ffmpeg or not ffprobe:
        fail("数据准备需要 FFmpeg 与 FFprobe")
    inputs = sorted(
        path for path in source.rglob("*")
        if path.is_file() and path.suffix.lower() in SUPPORTED_AUDIO
    )
    if not inputs:
        fail("数据集目录没有可用音频")
    destination.mkdir(parents=True, exist_ok=True)
    prepared: list[Path] = []
    rejected: list[str] = []
    for input_index, path in enumerate(inputs):
        duration = media_duration(path, ffprobe)
        if duration < 1.0:
            rejected.append(path.name)
            continue
        chunk_count = max(1, math.ceil(duration / 20.0))
        for chunk_index in range(chunk_count):
            start = chunk_index * 20.0
            length = min(20.0, duration - start)
            if length < 1.0:
                continue
            output = destination / f"clip-{input_index:04d}-{chunk_index:03d}.wav"
            command = [
                ffmpeg, "-hide_banner", "-loglevel", "error", "-y",
                "-ss", f"{start:.3f}", "-t", f"{length:.3f}", "-i", str(path),
                "-vn", "-ac", "1", "-ar", "44100",
                "-af", "highpass=f=45,loudnorm=I=-20:TP=-2:LRA=11",
                "-c:a", "pcm_f32le", str(output),
            ]
            result = subprocess.run(command, check=False)
            if result.returncode == 0 and output.is_file():
                prepared.append(output)
        emit(
            "dataset", 0.05 + 0.15 * (input_index + 1) / len(inputs),
            f"正在准备训练音频 · {input_index + 1}/{len(inputs)}",
        )
    if not prepared:
        fail("没有生成符合 1–30 秒要求的训练片段")
    manifest: dict[str, object] = {
        "schema": "stellaria.auralis.training-dataset.v1",
        "createdAtUnix": int(time.time()),
        "source": str(source),
        "sampleRateHz": 44100,
        "channels": 1,
        "clipCount": len(prepared),
        "rejected": rejected,
        "rightsConfirmed": True,
    }
    (destination.parent / "dataset.json").write_text(
        json.dumps(manifest, ensure_ascii=False, indent=2) + "\n", encoding="utf-8"
    )
    return prepared, manifest


def guided_dataset(manifest_path: Path, destination: Path,
                   require_text: bool) -> tuple[list[Path], dict[str, object], list[dict[str, object]]]:
    try:
        document = json.loads(manifest_path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as error:
        fail(f"无法读取已校对数据集：{error}")
    if document.get("schema") != "stellaria.auralis.guided-dataset.v1":
        fail("训练数据集版本不受支持")
    raw_clips = document.get("clips")
    if not isinstance(raw_clips, list):
        fail("训练数据集缺少片段清单")
    destination.mkdir(parents=True, exist_ok=True)
    prepared: list[Path] = []
    accepted: list[dict[str, object]] = []
    for raw in raw_clips:
        if not isinstance(raw, dict) or not raw.get("enabled", True):
            continue
        source = Path(str(raw.get("audioPath", ""))).expanduser().resolve()
        text = str(raw.get("text", "")).strip()
        length = float(raw.get("durationSeconds", 0))
        if not source.is_file() or not 1.0 <= length <= 20.0:
            fail("已启用片段中有音频丢失或时长异常")
        if require_text and not text:
            fail("GPT-SoVITS 训练需要先校对所有启用片段的文本")
        identifier = safe_run_name(str(raw.get("id", source.stem)))
        output = destination / f"{identifier}.wav"
        if source != output:
            shutil.copy2(source, output)
        prepared.append(output)
        copied = dict(raw)
        copied["audioPath"] = str(output)
        copied["text"] = text
        accepted.append(copied)
    if not prepared:
        fail("至少保留一个训练片段")
    manifest: dict[str, object] = {
        "schema": "stellaria.auralis.training-dataset.v1",
        "createdAtUnix": int(time.time()),
        "source": str(manifest_path),
        "sampleRateHz": 44100,
        "channels": 1,
        "clipCount": len(prepared),
        "rejected": [],
        "rightsConfirmed": True,
        "guidedReview": True,
    }
    (destination.parent / "dataset.json").write_text(
        json.dumps(manifest, ensure_ascii=False, indent=2) + "\n", encoding="utf-8"
    )
    return prepared, manifest, accepted


def safe_run_name(value: str) -> str:
    result = re.sub(r"[^0-9A-Za-z._-]+", "-", value).strip(".-")
    if not result:
        fail("训练名称不能为空")
    return result[:64]


def write_result(result_root: Path, *, route: str, run_name: str,
                 dataset: dict[str, object], outputs: list[Path],
                 provider_license: str, extra: dict[str, object] | None = None) -> None:
    result: dict[str, object] = {
        "schema": "stellaria.auralis.training-result.v1",
        "route": route,
        "runName": run_name,
        "dataset": dataset,
        "providerLicense": provider_license,
        "outputs": [str(path) for path in outputs],
    }
    if extra:
        result.update(extra)
    (result_root / "result.json").write_text(
        json.dumps(result, ensure_ascii=False, indent=2) + "\n", encoding="utf-8"
    )


def train_seed(provider_root: Path, run_workspace: Path, run_name: str,
               prepared_root: Path, clips: list[Path], manifest: dict[str, object],
               max_steps: int, batch_size: int) -> Path:
    seed_root = provider_root / "seed-vc"
    seed_python = provider_root / "seed-vc-env/bin/python"
    if not seed_python.is_file() or not (seed_root / ".auralis-provider-ready").is_file():
        fail("Seed-VC Provider 未安装或未通过自检")
    config = seed_root / "configs/presets/config_dit_mel_seed_uvit_whisper_base_f0_44k.yml"
    if not config.is_file() or not (seed_root / "train.py").is_file():
        fail("Seed-VC 44 kHz 训练入口不完整")
    emit("training", 0.22, f"正在启动 Seed-VC 44 kHz 微调 · {len(clips)} clips")
    command = [
        str(seed_python), str(seed_root / "train.py"),
        "--config", str(config), "--dataset-dir", str(prepared_root),
        "--run-name", run_name, "--batch-size", str(batch_size),
        "--max-steps", str(max_steps), "--max-epochs", str(max(1000, max_steps)),
        "--save-every", str(max(1, min(500, max_steps))), "--num-workers", "0",
    ]
    cached_v2 = sorted((seed_root / "checkpoints").glob(
        "models--Plachta--Seed-VC/snapshots/*/"
        "DiT_seed_v2_uvit_whisper_base_f0_44k_bigvgan_pruned_ft_ema_v2.pth"
    ))
    if cached_v2 and cached_v2[-1].is_file():
        command += ["--pretrained-ckpt", str(cached_v2[-1])]
        emit("training", 0.24, "正在复用已缓存的 Seed-VC 44 kHz v2 基座")
    run(command, cwd=seed_root, max_steps=max_steps, label="Seed-VC")
    provider_results = seed_root / "runs" / run_name
    checkpoints = sorted(provider_results.glob("*.pth"), key=lambda path: path.stat().st_mtime)
    if not checkpoints:
        fail("训练结束但没有生成 Seed-VC 检查点")
    result_root = run_workspace / "result"
    result_root.mkdir(parents=True, exist_ok=True)
    checkpoint = result_root / checkpoints[-1].name
    shutil.copy2(checkpoints[-1], checkpoint)
    config_copy = result_root / config.name
    shutil.copy2(config, config_copy)
    write_result(result_root, route="seed-vc-singing-44k", run_name=run_name,
                 dataset=manifest, outputs=[checkpoint, config_copy],
                 provider_license="GPL-3.0-only",
                 extra={"checkpoint": str(checkpoint), "config": str(config_copy)})
    return result_root


def train_rvc(provider_root: Path, run_workspace: Path, run_name: str,
              prepared_root: Path, manifest: dict[str, object],
              max_steps: int, batch_size: int) -> Path:
    root = provider_root / "rvc-webui"
    python = provider_root / "rvc-env/bin/python"
    if not python.is_file() or not (root / ".auralis-training-ready").is_file():
        fail("RVC v2 训练资源未安装，请运行 Provider 安装器的 --rvc-training")
    experiment = root / "logs" / run_name
    experiment.mkdir(parents=True, exist_ok=True)
    (root / "assets/weights").mkdir(parents=True, exist_ok=True)
    emit("features", 0.20, "RVC 正在切分并建立 48 kHz / 16 kHz 训练对")
    run([str(python), "-m", "train.preprocess", str(prepared_root), "48000", "2",
         str(experiment), "True", "3.7"], cwd=root, label="RVC 数据", device="cpu")
    run([str(python), "-m", "train.dataset.extract_f0", "cpu", str(experiment),
         "2", "rmvpe"], cwd=root, label="RVC RMVPE", device="cpu")
    run([str(python), "-m", "train.dataset.extract_hubert_feature", "cpu", "1", "0",
         str(experiment), "v2", "False"], cwd=root, label="RVC ContentVec", device="cpu")
    gt = experiment / "0_gt_wavs"
    feature = experiment / "3_feature768"
    f0 = experiment / "2a_f0"
    f0nsf = experiment / "2b-f0nsf"
    names = sorted({path.stem for path in gt.glob("*.wav")} &
                   {path.stem for path in feature.glob("*.npy")} &
                   {path.name.removesuffix(".wav.npy") for path in f0.glob("*.wav.npy")} &
                   {path.name.removesuffix(".wav.npy") for path in f0nsf.glob("*.wav.npy")})
    if not names:
        fail("RVC 特征提取后没有可训练片段")
    lines = [f"{gt / (name + '.wav')}|{feature / (name + '.npy')}|"
             f"{f0 / (name + '.wav.npy')}|{f0nsf / (name + '.wav.npy')}|0"
             for name in names]
    (experiment / "filelist.txt").write_text("\n".join(lines) + "\n", encoding="utf-8")
    shutil.copy2(root / "configs/v2/48k.json", experiment / "config.json")
    generator = root / "assets/pretrained_v2/f0G48k.pth"
    discriminator = root / "assets/pretrained_v2/f0D48k.pth"
    started = time.time()
    run([str(python), "-m", "train.train", "-e", run_name, "-sr", "48k", "-f0", "1",
         "-bs", str(batch_size), "-te", str(max_steps), "-se", str(max(1, min(10, max_steps))),
         "-pg", str(generator), "-pd", str(discriminator), "-g", "0", "-l", "1",
         "-c", "0", "-sw", "1", "-v", "v2"], cwd=root,
        max_steps=max_steps, label="RVC v2")
    result_root = run_workspace / "result"
    result_root.mkdir(parents=True, exist_ok=True)
    weights = sorted((root / "assets/weights").glob(f"{run_name}*.pth"),
                     key=lambda path: path.stat().st_mtime)
    if not weights or weights[-1].stat().st_mtime < started:
        fail("RVC 训练结束但没有生成可推理权重")
    checkpoint = result_root / weights[-1].name
    shutil.copy2(weights[-1], checkpoint)
    run([str(python), "-m", "train.train_index", run_name, "v2", str(result_root), "2"],
        cwd=root, label="RVC FAISS", device="cpu")
    indexes = sorted(result_root.glob("*.index"), key=lambda path: path.stat().st_mtime)
    outputs = [checkpoint] + indexes[-1:]
    write_result(result_root, route="rvc-v2-48k", run_name=run_name,
                 dataset=manifest, outputs=outputs, provider_license="MIT",
                 extra={"checkpoint": str(checkpoint),
                        "index": str(indexes[-1]) if indexes else ""})
    return result_root


def train_gpt_sovits(provider_root: Path, run_workspace: Path, run_name: str,
                     prepared_root: Path, reviewed: list[dict[str, object]],
                     manifest: dict[str, object], max_steps: int,
                     batch_size: int) -> Path:
    root = provider_root / "GPT-SoVITS"
    python = provider_root / "gpt-sovits-env/bin/python"
    if not python.is_file() or not (root / ".auralis-training-ready").is_file():
        fail("GPT-SoVITS 训练资源未安装，请重新运行 --gpt-sovits Provider 安装")
    experiment = root / "logs" / run_name
    experiment.mkdir(parents=True, exist_ok=True)
    list_path = experiment / "reviewed.list"
    rows = []
    for clip in reviewed:
        audio = Path(str(clip["audioPath"]))
        language = str(clip.get("language", "zh")).upper()
        if language == "JA":
            language = "JP"
        rows.append(f"{audio}|{run_name}|{language}|{str(clip.get('text', '')).strip()}")
    list_path.write_text("\n".join(rows) + "\n", encoding="utf-8")
    common = {
        "inp_text": str(list_path), "inp_wav_dir": str(prepared_root),
        "exp_name": run_name, "opt_dir": str(experiment), "i_part": "0",
        "all_parts": "1", "_CUDA_VISIBLE_DEVICES": "0", "is_half": "False",
        "version": "v2",
        "PYTHONPATH": os.pathsep.join((str(root), str(root / "GPT_SoVITS"))),
    }
    pretrained = root / "GPT_SoVITS/pretrained_models"
    emit("features", 0.20, "GPT-SoVITS 正在生成 BERT 文本特征")
    run([str(python), "-s", "GPT_SoVITS/prepare_datasets/1-get-text.py"], cwd=root,
        extra_env=common | {"bert_pretrained_dir": str(pretrained / "chinese-roberta-wwm-ext-large")},
        label="GPT-SoVITS BERT")
    part_text = experiment / "2-name2text-0.txt"
    if part_text.is_file():
        part_text.replace(experiment / "2-name2text.txt")
    run([str(python), "-s", "GPT_SoVITS/prepare_datasets/2-get-hubert-wav32k.py"], cwd=root,
        extra_env=common | {"cnhubert_base_dir": str(pretrained / "chinese-hubert-base")},
        label="GPT-SoVITS SSL")
    s2g = pretrained / "gsv-v2final-pretrained/s2G2333k.pth"
    run([str(python), "-s", "GPT_SoVITS/prepare_datasets/3-get-semantic.py"], cwd=root,
        extra_env=common | {"pretrained_s2G": str(s2g),
                            "s2config_path": "GPT_SoVITS/configs/s2.json"},
        label="GPT-SoVITS Semantic")
    part_semantic = experiment / "6-name2semantic-0.tsv"
    if part_semantic.is_file():
        content = part_semantic.read_text(encoding="utf-8").strip()
        (experiment / "6-name2semantic.tsv").write_text(
            "item_name\tsemantic_audio\n" + content + "\n", encoding="utf-8")
    import yaml
    result_root = run_workspace / "result"
    result_root.mkdir(parents=True, exist_ok=True)
    s2_config = json.loads((root / "GPT_SoVITS/configs/s2.json").read_text())
    s2_config["train"].update({
        "fp16_run": False, "batch_size": batch_size, "epochs": max_steps,
        "pretrained_s2G": str(s2g),
        "pretrained_s2D": str(pretrained / "gsv-v2final-pretrained/s2D2333k.pth"),
        "if_save_latest": True, "if_save_every_weights": True,
        "save_every_epoch": max(1, min(5, max_steps)), "gpu_numbers": "0",
    })
    s2_config["data"]["exp_dir"] = str(experiment)
    s2_config["s2_ckpt_dir"] = str(experiment)
    s2_config["save_weight_dir"] = str(result_root)
    s2_config["name"] = run_name
    s2_config["version"] = "v2"
    s2_config["model"]["version"] = "v2"
    # Upstream's CLI assumes its WebUI has already created this directory.
    # Auralis launches the trainer directly, so establish the same invariant.
    (experiment / "logs_s2_v2").mkdir(parents=True, exist_ok=True)
    s2_path = experiment / "auralis-s2.json"
    s2_path.write_text(json.dumps(s2_config, ensure_ascii=False, indent=2) + "\n")
    run([str(python), "-s", "GPT_SoVITS/s2_train.py", "--config", str(s2_path)],
        cwd=root, max_steps=max_steps, label="SoVITS")
    s1_path = root / "GPT_SoVITS/configs/s1longer-v2.yaml"
    s1_config = yaml.safe_load(s1_path.read_text())
    s1_config["train"].update({
        "precision": "32", "batch_size": batch_size, "epochs": max_steps,
        "save_every_n_epoch": max(1, min(5, max_steps)),
        "if_save_every_weights": True, "if_save_latest": True,
        "half_weights_save_dir": str(result_root), "exp_name": run_name,
    })
    s1_config["pretrained_s1"] = str(
        pretrained / "gsv-v2final-pretrained/s1bert25hz-5kh-longer-epoch=12-step=369668.ckpt")
    s1_config["train_semantic_path"] = str(experiment / "6-name2semantic.tsv")
    s1_config["train_phoneme_path"] = str(experiment / "2-name2text.txt")
    s1_config["output_dir"] = str(experiment / "logs_s1_v2")
    (experiment / "logs_s1_v2").mkdir(parents=True, exist_ok=True)
    s1_out = experiment / "auralis-s1.yaml"
    s1_out.write_text(yaml.safe_dump(s1_config, allow_unicode=True), encoding="utf-8")
    run([str(python), "-s", "GPT_SoVITS/s1_train.py", "--config_file", str(s1_out)],
        cwd=root, max_steps=max_steps, label="GPT Semantic")
    gpt = sorted(result_root.glob("*.ckpt"), key=lambda path: path.stat().st_mtime)
    sovits = sorted(result_root.glob("*.pth"), key=lambda path: path.stat().st_mtime)
    if not gpt or not sovits:
        fail("GPT-SoVITS 训练结束但没有同时生成 GPT/SoVITS 权重")
    outputs = [gpt[-1], sovits[-1]]
    write_result(result_root, route="gpt-sovits-v2", run_name=run_name,
                 dataset=manifest, outputs=outputs, provider_license="MIT",
                 extra={"gptCheckpoint": str(gpt[-1]), "sovitsCheckpoint": str(sovits[-1])})
    return result_root


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--route", choices=("rvc-v2", "gpt-sovits"),
                        default="rvc-v2")
    parser.add_argument("--dataset", type=Path)
    parser.add_argument("--manifest", type=Path)
    parser.add_argument("--workspace", type=Path, required=True)
    parser.add_argument("--run-name", required=True)
    parser.add_argument("--provider-root", type=Path, default=Path.home() /
                        "Library/Application Support/Stellaria Auralis/Providers")
    parser.add_argument("--max-steps", type=int, default=100)
    parser.add_argument("--batch-size", type=int, default=1)
    parser.add_argument("--prepare-only", action="store_true")
    parser.add_argument("--rights-confirmed", action="store_true")
    args = parser.parse_args()

    signal.signal(signal.SIGINT, terminate_child)
    signal.signal(signal.SIGTERM, terminate_child)
    if not args.rights_confirmed:
        fail("必须确认拥有训练音频与目标音色的使用权")
    if not 1 <= args.max_steps <= 100000:
        fail("训练步数必须在 1 到 100000 之间")
    if not 1 <= args.batch_size <= 16:
        fail("批大小必须在 1 到 16 之间")

    workspace = args.workspace.expanduser().resolve()
    provider_root = args.provider_root.expanduser().resolve()
    run_name = safe_run_name(args.run_name)
    run_workspace = workspace / run_name
    prepared_root = run_workspace / "dataset" / "audio"
    run_workspace.mkdir(parents=True, exist_ok=True)

    emit("dataset", 0.02, "正在检查并准备训练数据")
    reviewed: list[dict[str, object]] = []
    if args.manifest:
        manifest_path = args.manifest.expanduser().resolve()
        if not manifest_path.is_file():
            fail("已校对训练清单不存在")
        clips, manifest, reviewed = guided_dataset(
            manifest_path, prepared_root, require_text=args.route == "gpt-sovits")
    else:
        if not args.dataset:
            fail("请提供训练数据目录或已校对清单")
        source = args.dataset.expanduser().resolve()
        if not source.is_dir():
            fail("训练数据集目录不存在")
        clips, manifest = prepare_dataset(source, prepared_root)
    if args.prepare_only:
        emit("complete", 1.0, "数据集准备完成", outputs=[str(prepared_root)])
        return 0
    if args.route == "rvc-v2":
        result_root = train_rvc(provider_root, run_workspace, run_name,
                                prepared_root, manifest,
                                args.max_steps, args.batch_size)
        message = "RVC v2 训练与索引建立完成"
    else:
        if not reviewed:
            fail("GPT-SoVITS 需要使用已识别、已校对的训练清单")
        result_root = train_gpt_sovits(provider_root, run_workspace, run_name,
                                       prepared_root, reviewed, manifest,
                                       args.max_steps, args.batch_size)
        message = "GPT-SoVITS v2 GPT/SoVITS 微调完成"
    emit("complete", 1.0, message, outputs=[str(result_root)])
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
