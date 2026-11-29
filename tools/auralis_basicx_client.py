"""Product frontends for the BasicX model job API; no device runtime here."""
from __future__ import annotations
import os
from pathlib import Path
import sys
import signal

from auralis_audio_jobs import AudioJobs

def client():
    if hasattr(signal, "SIGTERM") and signal.getsignal(signal.SIGTERM) == signal.SIG_DFL:
        signal.signal(signal.SIGTERM, lambda *_: (_ for _ in ()).throw(KeyboardInterrupt()))
    return AudioJobs()


def add_managed_process_sdk():
    root = os.environ.get("AURALIS_BASICX_PYTHON_ROOT") or os.environ.get("BASICX_PYTHON_ROOT")
    candidates = [Path(root)] if root else [Path(__file__).resolve().parents[2] / "Stellaria-BasicX/python",
        Path(__file__).parent / "BasicX/python"]
    for candidate in candidates:
        if (candidate / "basicx_workload/http_client.py").is_file():
            sys.path.insert(0, str(candidate)); break

def infer(model, task, audio, output, parameters=None, emit=None):
    api = client()
    if emit: emit("queued", .05, "任务已提交至 BasicX")
    job = api.run(task, model, {"audio": api.upload(audio)}, parameters,
        progress=(lambda j: emit("inference", .5, "BasicX · " + j["status"])) if emit else None)
    output = Path(output)
    output.mkdir(parents=True, exist_ok=True)
    paths = {}
    for artifact in job["outputs"]:
        path = output / Path(artifact["name"]).name
        api.download(artifact["artifact"], path)
        paths[path.stem] = path
    return paths


def managed_process(command, *, cwd=None, environment=None, device='gpu', service='training'):
    add_managed_process_sdk()
    from basicx_workload.process_client import stream_process
    return stream_process(command, cwd=cwd, environment=environment, device=device,
                          service=service, owner='auralis', project='auralis')


def tts(args, emit, postprocess):
    if args.gpt_checkpoint or args.sovits_checkpoint:
        raise ValueError("Custom voices must first be registered in BasicX; this endpoint uses v2Pro zero-shot")
    import numpy as np
    import soundfile as sf
    import tempfile
    with tempfile.TemporaryDirectory(prefix="auralis-reference-") as temporary:
        reference, rate = sf.read(args.reference, dtype="float32")
        if reference.ndim == 2:
            reference = reference.mean(axis=1)
        normalized = Path(temporary) / "reference.wav"
        sf.write(normalized, reference, rate, subtype="PCM_16")
        api = client()
        job = api.run("audio.tts", "gpt-sovits-v2pro-zero-shot", {
            "reference_audio": api.upload(normalized), "reference_text": args.prompt_text, "text": args.text},
            {"language": args.text_language, "reference_language": args.prompt_language,
             "speed": args.speed_factor, "seed": max(0, args.seed), "top_k": args.top_k,
             "top_p": args.top_p, "temperature": args.temperature,
             "text_split_method": args.text_split_method, "repetition_penalty": args.repetition_penalty},
            progress=lambda j: emit("synthesis", .5, "BasicX · " + j["status"]))
        rendered = Path(temporary) / "speech.wav"
        api.download(job["outputs"][0]["artifact"], rendered)
        samples, rate = sf.read(rendered, dtype="float32")
        samples = postprocess(samples, rate, args, np)
        args.output.parent.mkdir(parents=True, exist_ok=True)
        sf.write(args.output, samples, rate, subtype="PCM_24")
    emit("complete", 1, "BasicX 语音合成完成", outputs=[str(args.output)])
    return 0


def registered_rvc(voice=None, index=None):
    if index:
        raise ValueError("Register the retrieval index with the BasicX voice model before using it")
    model = os.environ.get("AURALIS_BASICX_RVC_MODEL", "rvc-cmu-slt-v2-48k")
    if voice and Path(voice).name != "avf-cmu-slt-v2-48k.pth" and not os.environ.get("AURALIS_BASICX_RVC_MODEL"):
        raise ValueError("Register this voice with BasicX and set AURALIS_BASICX_RVC_MODEL to its model ID")
    return model


def rvc(args, emit):
    import tempfile
    model = registered_rvc(args.model, args.index)
    with tempfile.TemporaryDirectory(prefix="auralis-rvc-") as temporary:
        paths = infer(model, "audio.voice_convert", args.source, temporary,
            {"pitch": args.pitch, "rms_mix": args.rms_mix, "protect": args.protect}, emit)
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_bytes(paths["voice"].read_bytes())
    emit("complete", 1, "BasicX RVC 离线转换完成", outputs=[str(args.output)])
    return 0


def studio(args, emit):
    import tempfile
    import numpy as np
    import soundfile as sf
    from auralis_studio_runner import ffmpeg, extract_segment, stitch_segment
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    paths = []
    with tempfile.TemporaryDirectory(prefix="auralis-basicx-") as temporary:
        workspace = Path(temporary)
        source = args.source.resolve(strict=True)
        accompaniment = None
        if args.separate or args.separate_only:
            if args.separator not in {"htdemucs", "mel-roformer"}:
                raise ValueError("BasicX currently qualifies htdemucs and mel-roformer separation")
            model = "mel-band-roformer-kj" if args.separator == "mel-roformer" else "htdemucs-pytorch"
            stems = infer(model, "audio.separate", source, workspace / "stems", emit=emit)
            source = stems["vocals"]
            if model.startswith("htdemucs"):
                values = [sf.read(stems[key], dtype="float32") for key in ("drums", "bass", "other")]
                accompaniment = workspace / "instrumental.wav"
                sf.write(accompaniment, sum(v[0] for v in values), values[0][1], subtype="FLOAT")
            else: accompaniment = stems["other"]
            if args.export_separated or args.separate_only:
                for name, path in (("separated_vocal", source), ("instrumental", accompaniment)):
                    target = output / (args.source.stem + "_" + name + ".wav")
                    target.write_bytes(path.read_bytes()); paths.append(str(target))
        if not args.separate_only:
            converted_source = source
            segment = args.segment_end > args.segment_start and args.segment_end > 0
            if segment:
                converted_source = workspace / "segment.wav"
                extract_segment(source, converted_source, args.segment_start, args.segment_end)
            model = registered_rvc(args.rvc_model, args.rvc_index)
            converted = infer(model, "audio.voice_convert", converted_source, workspace / "rvc",
                {"pitch": args.pitch, "rms_mix": args.rvc_rms_mix, "protect": args.rvc_protect}, emit)["voice"]
            if segment:
                stitched = workspace / "stitched.wav"
                stitch_segment(source, converted, stitched, args.segment_start, args.segment_end)
                converted = stitched
            if args.export_dry:
                target = output / (args.source.stem + "_auralis_vocal.wav")
                target.write_bytes(converted.read_bytes()); paths.append(str(target))
            if args.export_remix:
                target = output / (args.source.stem + "_auralis_remix.wav")
                if accompaniment:
                    ffmpeg("-i", str(converted), "-i", str(accompaniment), "-filter_complex",
                        f"[0:a]volume={args.vocal_gain_db}dB[v];[1:a]volume={args.accompaniment_gain_db}dB[m];"
                        f"[v][m]amix=inputs=2:normalize=0,volume={args.master_gain_db}dB,alimiter=limit=0.95:level=false[out]",
                        "-map", "[out]", "-c:a", "pcm_s24le", str(target))
                else: ffmpeg("-i", str(converted), "-af", f"volume={args.vocal_gain_db + args.master_gain_db}dB,alimiter=limit=0.95:level=false", "-c:a", "pcm_s24le", str(target))
                paths.append(str(target))
    emit("complete", 1, "BasicX 音频制作完成", outputs=paths)
    return 0
