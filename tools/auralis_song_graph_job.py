#!/usr/bin/env python3
"""Transactional, resumable executor for BasicX-planned Auralis Song Graph jobs."""

from __future__ import annotations

import argparse
import fcntl
import hashlib
import json
import os
import shutil
import signal
import subprocess
import sys
import time
import urllib.error
import urllib.parse
import urllib.request
import uuid
from pathlib import Path
from typing import Any


SCHEMA_VERSION = 1
TERMINAL = {"succeeded", "failed", "cancelled"}
DEFAULT_ROOT = (
    Path.home() / "Library/Application Support/Stellaria Auralis/SongGraphJobs"
)
ALLOWED_OPERATIONS = {
    "studio", "ace-step", "lyrics-align", "diffsinger", "audio-to-midi",
    "multi-stem", "song-graph"
}
PROVIDER_OPERATIONS = ALLOWED_OPERATIONS - {"song-graph"}


def atomic_json(path: Path, value: dict[str, Any]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_suffix(path.suffix + ".partial")
    temporary.write_text(
        json.dumps(value, ensure_ascii=False, indent=2) + "\n",
        encoding="utf-8",
    )
    os.replace(temporary, path)


def read_json(path: Path) -> dict[str, Any]:
    value = json.loads(path.read_text(encoding="utf-8"))
    if not isinstance(value, dict):
        raise ValueError(f"{path} must contain a JSON object")
    return value


def safe_job_id(value: str | None) -> str:
    candidate = value or f"auralis-{uuid.uuid4()}"
    if not candidate or len(candidate) > 96 or any(
        character not in "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_."
        for character in candidate
    ):
        raise ValueError("job_id contains unsupported characters")
    return candidate


def resolved_file(value: Any, label: str, suffixes: set[str] | None = None) -> Path:
    path = Path(str(value or "")).expanduser().resolve()
    if not path.is_file():
        raise ValueError(f"{label} does not exist: {path}")
    if suffixes and path.suffix.lower() not in suffixes:
        raise ValueError(f"{label} has an unsupported file type")
    return path


def resolved_directory(value: Any, label: str, create: bool = False) -> Path:
    path = Path(str(value or "")).expanduser().resolve()
    if create:
        path.mkdir(parents=True, exist_ok=True)
    if not path.is_dir():
        raise ValueError(f"{label} is not a directory: {path}")
    return path


def validate_spec(raw: dict[str, Any]) -> dict[str, Any]:
    if int(raw.get("schema_version", 0)) != SCHEMA_VERSION:
        raise ValueError("unsupported Song Graph job schema")
    operation = str(raw.get("operation", ""))
    if operation not in ALLOWED_OPERATIONS:
        raise ValueError(f"unsupported operation: {operation}")
    parameters = raw.get("parameters") or {}
    if not isinstance(parameters, dict):
        raise ValueError("parameters must be an object")
    if operation == "song-graph":
        validate_stages(parameters.get("stages"))
    output = resolved_directory(raw.get("output_directory"), "output_directory", True)
    return {
        "schema_version": SCHEMA_VERSION,
        "job_id": safe_job_id(raw.get("job_id")),
        "operation": operation,
        "output_directory": str(output),
        "parameters": parameters,
    }


def validate_stages(value: Any) -> None:
    if not isinstance(value, list) or not value:
        raise ValueError("song-graph requires a non-empty stages array")
    known: set[str] = set()
    for stage in value:
        if not isinstance(stage, dict):
            raise ValueError("each Song Graph stage must be an object")
        raw_identifier = stage.get("id")
        if not isinstance(raw_identifier, str) or not raw_identifier:
            raise ValueError("each Song Graph stage requires an id")
        identifier = safe_job_id(raw_identifier)
        if identifier in known:
            raise ValueError(f"duplicate Song Graph stage: {identifier}")
        operation = str(stage.get("operation") or "")
        if operation not in PROVIDER_OPERATIONS:
            raise ValueError(f"unsupported Song Graph stage operation: {operation}")
        parameters = stage.get("parameters") or {}
        if not isinstance(parameters, dict):
            raise ValueError(f"stage {identifier} parameters must be an object")
        dependencies = stage.get("dependencies") or []
        if not isinstance(dependencies, list) or any(
            not isinstance(item, str) for item in dependencies
        ):
            raise ValueError(f"stage {identifier} dependencies must be strings")
        missing = [item for item in dependencies if item not in known]
        if missing:
            raise ValueError(
                f"stage {identifier} has unordered or unknown dependencies: {missing}")
        known.add(identifier)


def append_value(command: list[str], key: str, value: Any) -> None:
    if value is not None and value != "":
        command += [key, str(value)]


def studio_command(spec: dict[str, Any], staging: Path, tools: Path) -> list[str]:
    parameters = spec["parameters"]
    source = resolved_file(parameters.get("source"), "source")
    runner = tools / "auralis_studio_runner.py"
    if not runner.is_file():
        raise ValueError("Auralis Studio runner is missing")
    command = [sys.executable, str(runner), "--source", str(source),
               "--output", str(staging)]
    provider_root = parameters.get("provider_root")
    if provider_root:
        command += [
            "--provider-root",
            str(resolved_directory(provider_root, "provider_root")),
        ]
    for key, option in (
        ("reference", "--reference"),
        ("checkpoint", "--checkpoint"),
        ("config", "--config"),
        ("rvc_model", "--rvc-model"),
        ("rvc_index", "--rvc-index"),
        ("rvc_runner", "--rvc-runner"),
        ("mel_roformer_runner", "--mel-roformer-runner"),
        ("singer_identity_runner", "--singer-identity-runner"),
        ("vocal_refiner", "--vocal-refiner"),
    ):
        value = parameters.get(key)
        if value:
            append_value(command, option, resolved_file(value, key))
    for key, option in (
        ("separate", "--separate"),
        ("separate_only", "--separate-only"),
        ("export_dry", "--export-dry"),
        ("export_remix", "--export-remix"),
        ("export_separated", "--export-separated"),
        ("preserve_f0", "--preserve-f0"),
    ):
        if bool(parameters.get(key, False)):
            command.append(option)
    for key, option in (
        ("separator", "--separator"),
        ("vocal_gain_db", "--vocal-gain-db"),
        ("accompaniment_gain_db", "--accompaniment-gain-db"),
        ("master_gain_db", "--master-gain-db"),
        ("rvc_index_rate", "--rvc-index-rate"),
        ("rvc_rms_mix", "--rvc-rms-mix"),
        ("rvc_protect", "--rvc-protect"),
        ("pitch", "--pitch"),
        ("segment_start", "--segment-start"),
        ("segment_end", "--segment-end"),
        ("diffusion_steps", "--diffusion-steps"),
    ):
        append_value(command, option, parameters.get(key))
    return command


def lyrics_command(spec: dict[str, Any], staging: Path, tools: Path) -> list[str]:
    parameters = spec["parameters"]
    provider_root = Path(
        str(parameters.get("provider_root") or
            Path.home() / "Library/Application Support/Stellaria Auralis/Providers")
    ).expanduser().resolve()
    python = provider_root / "training-tools-env/bin/python"
    runner = tools / "auralis_lyrics_align.py"
    if not python.is_file() or not runner.is_file():
        raise ValueError("local lyrics alignment Provider is not installed")
    audio = resolved_file(parameters.get("audio"), "audio")
    lyrics = resolved_file(parameters.get("lyrics"), "lyrics", {".txt", ".lrc"})
    command = [
        str(python), str(runner), "--audio", str(audio),
        "--lyrics", str(lyrics), "--output", str(staging),
    ]
    append_value(command, "--model", parameters.get("model"))
    append_value(command, "--language", parameters.get("language"))
    return command


def diffsinger_command(
    spec: dict[str, Any], staging: Path
) -> tuple[list[str], Path]:
    parameters = spec["parameters"]
    provider_root = Path(
        str(parameters.get("provider_root") or
            Path.home() / "Library/Application Support/Stellaria Auralis/Providers")
    ).expanduser().resolve()
    python = provider_root / "diffsinger-env/bin/python"
    source_root = provider_root / "DiffSinger"
    entrypoint = source_root / "scripts/infer.py"
    if not python.is_file() or not entrypoint.is_file():
        raise ValueError("DiffSinger Provider is not installed")
    project = resolved_file(
        parameters.get("project"), "DiffSinger project",
        {".ds", ".json", ".yaml", ".yml"})
    model = resolved_directory(parameters.get("model"), "DiffSinger model")
    checkpoints = (source_root / "checkpoints").resolve()
    try:
        relative_model = model.relative_to(checkpoints)
    except ValueError as error:
        raise ValueError(
            "DiffSinger model must be imported under the Provider checkpoints directory"
        ) from error
    if len(relative_model.parts) != 1:
        raise ValueError("DiffSinger model must be one experiment directory")
    return ([
        str(python), str(entrypoint), "acoustic", str(project),
        "--exp", relative_model.name, "--out", str(staging),
    ], source_root)


def ace_command(spec: dict[str, Any], staging: Path, tools: Path) -> list[str]:
    parameters = spec["parameters"]
    client = tools / "auralis_ace_step_client.py"
    if not client.is_file():
        raise ValueError("ACE-Step client is missing")
    command = [sys.executable, str(client)]
    append_value(command, "--base-url", parameters.get("base_url"))
    command.append("submit")
    for key, option in (
        ("task_type", "--task-type"),
        ("prompt", "--prompt"),
        ("lyrics", "--lyrics"),
        ("language", "--language"),
        ("duration", "--duration"),
        ("format", "--format"),
        ("batch_size", "--batch-size"),
        ("seed", "--seed"),
        ("model", "--model"),
        ("source", "--source"),
        ("reference", "--reference"),
        ("cover_strength", "--cover-strength"),
        ("repaint_start", "--repaint-start"),
        ("repaint_end", "--repaint-end"),
    ):
        append_value(command, option, parameters.get(key))
    if bool(parameters.get("thinking", False)):
        command.append("--thinking")
    # The actual task wait/download is handled specially after submission.
    return command


def audio_to_midi_command(
    spec: dict[str, Any], staging: Path, tools: Path
) -> list[str]:
    parameters = spec["parameters"]
    runner = tools / "auralis_audio_to_midi.py"
    python = (
        Path.home()
        / "Library/Application Support/Stellaria Auralis/Providers/"
        "basic-pitch-env/bin/python"
    )
    if not runner.is_file() or not python.is_file():
        raise ValueError("Basic Pitch Provider is not installed")
    audio = resolved_file(
        parameters.get("audio"), "audio-to-MIDI source",
        {".wav", ".flac", ".aiff", ".aif", ".m4a", ".mp3", ".ogg"})
    command = [
        str(python), str(runner), "--audio", str(audio),
        "--output", str(staging / f"{audio.stem}.mid"),
    ]
    for key, option in (
        ("onset_threshold", "--onset-threshold"),
        ("frame_threshold", "--frame-threshold"),
        ("minimum_note_length_ms", "--minimum-note-length-ms"),
        ("minimum_frequency", "--minimum-frequency"),
        ("maximum_frequency", "--maximum-frequency"),
    ):
        append_value(command, option, parameters.get(key))
    if bool(parameters.get("pitch_bends", True)):
        command.append("--pitch-bends")
    return command


def multi_stem_command(
    spec: dict[str, Any], staging: Path, tools: Path
) -> list[str]:
    parameters = spec["parameters"]
    provider_root = Path(
        str(
            parameters.get("provider_root")
            or Path.home()
            / "Library/Application Support/Stellaria Auralis/Providers"
        )
    ).expanduser().resolve()
    runner = tools / "auralis_multistem_separator.py"
    python = provider_root / "demucs-env/bin/python"
    if not runner.is_file() or not python.is_file():
        raise ValueError("Demucs HT 6-track Provider is not installed")
    source = resolved_file(
        parameters.get("source"), "multi-stem source",
        {".wav", ".flac", ".aiff", ".aif", ".m4a", ".mp3", ".ogg"})
    command = [
        str(python), str(runner),
        "--source", str(source),
        "--output", str(staging),
        "--provider-root", str(provider_root),
        "--model", str(parameters.get("model") or "htdemucs_6s"),
    ]
    for key, option in (
        ("shifts", "--shifts"),
        ("overlap", "--overlap"),
        ("device", "--device"),
    ):
        append_value(command, option, parameters.get(key))
    return command


def discover_outputs(directory: Path) -> list[Path]:
    return sorted(
        path for path in directory.rglob("*")
        if path.is_file() and not path.name.endswith(".partial")
    )


def choose_artifact(root: Path, role: str) -> Path:
    files = [
        path for path in discover_outputs(root)
        if path.name != "_stage.json"
    ]
    if not files:
        raise ValueError(f"stage produced no artifact for role {role}")
    audio_suffixes = {".wav", ".flac", ".mp3", ".m4a", ".aac", ".opus"}
    if role == "notes":
        candidates = [
            path for path in files
            if path.suffix.lower() in {".ds", ".json", ".lrc", ".mid", ".midi"}
        ]
    else:
        candidates = [path for path in files if path.suffix.lower() in audio_suffixes]
    if not candidates:
        raise ValueError(f"stage has no {role} artifact")
    names = {
        "vocals": ("auralis_vocal", "separated_vocal", "_vocals", "vocal"),
        "accompaniment": ("instrumental", "no_vocals", "accompaniment"),
        "mix": ("remix", "mix"),
        "audio": ("remix", "mix", "ace-step"),
        "notes": ("alignment",),
    }.get(role, ())
    for token in names:
        match = next(
            (path for path in candidates if token in path.stem.lower()), None)
        if match is not None:
            return match
    return candidates[0]


def resolve_stage_references(value: Any, artifacts: Path) -> Any:
    if isinstance(value, dict):
        return {
            key: resolve_stage_references(item, artifacts)
            for key, item in value.items()
        }
    if isinstance(value, list):
        return [resolve_stage_references(item, artifacts) for item in value]
    if not isinstance(value, str) or not value.startswith("@stage:"):
        return value
    parts = value.split(":", 3)
    if len(parts) != 3 or not parts[1] or not parts[2]:
        raise ValueError(f"invalid Song Graph artifact reference: {value}")
    stage_root = artifacts / safe_job_id(parts[1])
    if not (stage_root / "_stage.json").is_file():
        raise ValueError(f"referenced Song Graph stage is incomplete: {parts[1]}")
    return str(choose_artifact(stage_root, parts[2]))


class JobExecutor:
    def __init__(self, job: Path):
        self.job = job
        self.spec = read_json(job / "spec.json")
        self.state_path = job / "state.json"
        self.state = read_json(self.state_path)
        self.child: subprocess.Popen[str] | None = None
        self.cancel_requested = False
        self.progress_base = 0.0
        self.progress_span = 1.0
        self.stage_id = ""

    def update(self, status: str, **extra: Any) -> None:
        # Independent BasicX DAG waves may finish at the same time. Merge each
        # update under a tiny state-file lock so parallel Provider regions do
        # not overwrite another region's progress or cancellation state.
        lock_path = self.job / "state.lock"
        with lock_path.open("a+") as lock:
            fcntl.flock(lock.fileno(), fcntl.LOCK_EX)
            current = read_json(self.state_path)
            current.update(extra)
            current["status"] = status
            current["updated_at"] = time.time()
            atomic_json(self.state_path, current)
            self.state = current

    def request_cancel(self, _signal: int, _frame: Any) -> None:
        self.cancel_requested = True
        if self.child and self.child.poll() is None:
            os.killpg(self.child.pid, signal.SIGTERM)

    def run_command(
        self, command: list[str], staging: Path, cwd: Path | None = None
    ) -> None:
        log = self.job / f"attempt-{self.state['attempt']}.log"
        environment = os.environ.copy()
        environment["AURALIS_PROGRESS_FILE"] = str(self.job / "progress.json")
        environment["PYTHONUNBUFFERED"] = "1"
        environment.setdefault("HF_HUB_DISABLE_XET", "1")
        environment.setdefault("HF_HUB_DOWNLOAD_TIMEOUT", "60")
        with log.open("a", encoding="utf-8") as stream:
            stream.write(json.dumps({"command": command}, ensure_ascii=False) + "\n")
            stream.flush()
            self.child = subprocess.Popen(
                command,
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True,
                errors="replace",
                env=environment,
                cwd=cwd,
                start_new_session=True,
            )
            self.update("running", pid=os.getpid(), provider_pid=self.child.pid)
            assert self.child.stdout is not None
            for line in self.child.stdout:
                stream.write(line)
                stream.flush()
                print(line, end="", flush=True)
                try:
                    event = json.loads(line)
                except json.JSONDecodeError:
                    event = None
                if isinstance(event, dict):
                    progress = event.get("progress")
                    if isinstance(progress, (int, float)):
                        provider_progress = max(
                            0.0, min(0.99, float(progress)))
                        self.update(
                            "running",
                            progress=min(
                                0.99,
                                self.progress_base
                                + provider_progress * self.progress_span),
                            stage=self.stage_id
                            or str(event.get("stage") or "provider"),
                            provider_stage=str(event.get("stage") or "provider"),
                            message=str(event.get("message") or ""),
                        )
            result = self.child.wait()
        if self.cancel_requested:
            raise InterruptedError("job cancelled")
        if result != 0:
            raise RuntimeError(f"Provider exited with status {result}")

    def run_ace(
        self, command: list[str], staging: Path, tools: Path,
        task_key: str = "__root__",
        parameters: dict[str, Any] | None = None,
    ) -> None:
        parameters = parameters or self.spec["parameters"]
        self.ensure_ace_server(parameters, tools)
        client = str(tools / "auralis_ace_step_client.py")
        connection = [sys.executable, client]
        append_value(connection, "--base-url", parameters.get("base_url"))
        provider_tasks = dict(self.state.get("provider_tasks") or {})
        task_id = str(provider_tasks.get(task_key) or "")
        if task_key == "__root__" and not task_id:
            task_id = str(self.state.get("provider_task_id") or "")
        if task_id:
            query = subprocess.run(
                connection + ["query", task_id],
                check=False, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                text=True, errors="replace",
            )
            try:
                tasks = json.loads(query.stdout) if query.returncode == 0 else []
                reusable = bool(tasks) and int(tasks[0].get("status", -1)) != 2
            except (json.JSONDecodeError, TypeError, ValueError):
                reusable = False
            if not reusable:
                task_id = ""
        if not task_id:
            capture = subprocess.run(
                command, check=False, stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT, text=True, errors="replace")
            (self.job / f"attempt-{self.state['attempt']}.log").write_text(
                capture.stdout, encoding="utf-8")
            if capture.returncode:
                raise RuntimeError(
                    capture.stdout.strip() or "ACE-Step submission failed")
            submitted = json.loads(capture.stdout)
            task_id = str(submitted.get("task_id", ""))
            if not task_id:
                raise RuntimeError("ACE-Step returned no task id")
            provider_tasks[task_key] = task_id
            update = {"provider_tasks": provider_tasks}
            if task_key == "__root__":
                update["provider_task_id"] = task_id
            self.update("running", **update)
        wait = [sys.executable, str(tools / "auralis_ace_step_client.py")]
        append_value(wait, "--base-url", parameters.get("base_url"))
        wait += [
            "wait", task_id, "--output-directory", str(staging),
            "--poll", str(parameters.get("poll", 2.0)),
            "--deadline", str(parameters.get("deadline", 1800.0)),
        ]
        self.run_command(wait, staging)

    def ensure_ace_server(
        self, parameters: dict[str, Any], tools: Path
    ) -> None:
        base_url = str(parameters.get("base_url") or "http://127.0.0.1:8001")
        parsed = urllib.parse.urlparse(base_url)
        if parsed.hostname not in {"127.0.0.1", "::1", "localhost"}:
            return

        def healthy() -> bool:
            try:
                with urllib.request.urlopen(
                    f"{base_url.rstrip('/')}/health", timeout=2.0
                ) as response:
                    payload = json.loads(response.read())
                if not isinstance(payload, dict):
                    return False
                data = payload.get("data", payload)
                return isinstance(data, dict) and data.get("status") == "ok"
            except (
                OSError, urllib.error.URLError, json.JSONDecodeError, TimeoutError
            ):
                return False

        if healthy():
            return
        launcher = tools / "setup_ace_step_provider.sh"
        if not launcher.is_file():
            raise ValueError("ACE-Step Provider launcher is missing")
        log_path = self.job / "ace-step-server.log"
        log = log_path.open("a", encoding="utf-8")
        service = subprocess.Popen(
            [str(launcher), "start"],
            stdout=log,
            stderr=subprocess.STDOUT,
            text=True,
            errors="replace",
            start_new_session=True,
        )
        self.update(
            "preparing", provider_service_pid=service.pid,
            message="正在启动本地 ACE-Step MLX 服务")
        deadline = time.monotonic() + 180.0
        while time.monotonic() < deadline:
            if healthy():
                log.close()
                return
            if service.poll() is not None:
                log.close()
                raise RuntimeError(
                    f"ACE-Step service exited with status {service.returncode}; "
                    f"see {log_path}")
            if self.cancel_requested:
                log.close()
                raise InterruptedError("job cancelled while starting ACE-Step")
            time.sleep(0.5)
        log.close()
        raise RuntimeError("ACE-Step service did not become healthy within 180 seconds")

    def run_provider(
        self, spec: dict[str, Any], staging: Path, tools: Path,
        task_key: str = "__root__",
    ) -> None:
        operation = spec["operation"]
        if operation == "studio":
            self.run_command(studio_command(spec, staging, tools), staging)
        elif operation == "lyrics-align":
            self.run_command(lyrics_command(spec, staging, tools), staging)
        elif operation == "diffsinger":
            command, cwd = diffsinger_command(spec, staging)
            self.run_command(command, staging, cwd)
        elif operation == "ace-step":
            self.run_ace(
                ace_command(spec, staging, tools), staging, tools, task_key,
                spec["parameters"])
        elif operation == "audio-to-midi":
            self.run_command(
                audio_to_midi_command(spec, staging, tools), staging)
        elif operation == "multi-stem":
            self.run_command(
                multi_stem_command(spec, staging, tools), staging)
        else:
            raise ValueError(f"unsupported Provider operation: {operation}")

    def run_song_graph(self, staging: Path, tools: Path) -> None:
        stages = self.spec["parameters"]["stages"]
        artifacts = self.job / "artifacts"
        artifacts.mkdir(exist_ok=True)
        completed: list[str] = []
        total = len(stages)
        for index, stage in enumerate(stages):
            identifier = safe_job_id(stage.get("id"))
            destination = artifacts / identifier
            marker = destination / "_stage.json"
            if marker.is_file():
                completed.append(identifier)
                continue
            for dependency in stage.get("dependencies") or []:
                if not (artifacts / dependency / "_stage.json").is_file():
                    raise RuntimeError(
                        f"stage {identifier} dependency is incomplete: {dependency}")
            parameters = resolve_stage_references(
                stage.get("parameters") or {}, artifacts)
            stage_spec = {
                "schema_version": SCHEMA_VERSION,
                "job_id": self.spec["job_id"],
                "operation": stage["operation"],
                "output_directory": self.spec["output_directory"],
                "parameters": parameters,
            }
            stage_staging = staging / identifier
            stage_staging.mkdir(parents=True)
            self.progress_base = index / total
            self.progress_span = 1.0 / total
            self.stage_id = identifier
            self.update(
                "running", progress=self.progress_base, stage=identifier,
                message=f"正在执行 {identifier}",
                completed_stages=completed,
            )
            self.run_provider(
                stage_spec, stage_staging, tools, task_key=identifier)
            if not discover_outputs(stage_staging):
                raise RuntimeError(f"stage {identifier} produced no files")
            atomic_json(stage_staging / "_stage.json", {
                "schema_version": SCHEMA_VERSION,
                "id": identifier,
                "operation": stage["operation"],
                "completed_at": time.time(),
            })
            destination.parent.mkdir(exist_ok=True)
            if destination.exists():
                raise RuntimeError(
                    f"incomplete stage destination already exists: {destination}")
            os.replace(stage_staging, destination)
            completed.append(identifier)
            self.update(
                "running", progress=(index + 1) / total,
                stage=identifier, completed_stages=completed,
            )
        self.progress_base = 0.0
        self.progress_span = 1.0
        self.stage_id = ""
        final_stages = staging / "stages"
        final_stages.mkdir()
        for stage in stages:
            identifier = safe_job_id(stage.get("id"))
            shutil.copytree(artifacts / identifier, final_stages / identifier)

    def run_song_graph_stage(self, identifier: str, tools: Path) -> None:
        stages = self.spec["parameters"]["stages"]
        stage_by_id = {safe_job_id(stage.get("id")): stage for stage in stages}
        if identifier not in stage_by_id:
            raise ValueError(f"unknown Song Graph stage: {identifier}")
        stage = stage_by_id[identifier]
        artifacts = self.job / "artifacts"
        artifacts.mkdir(exist_ok=True)
        destination = artifacts / identifier
        marker = destination / "_stage.json"
        if marker.is_file():
            return
        for dependency in stage.get("dependencies") or []:
            if not (artifacts / dependency / "_stage.json").is_file():
                raise RuntimeError(
                    f"stage {identifier} dependency is incomplete: {dependency}")
        parameters = resolve_stage_references(
            stage.get("parameters") or {}, artifacts)
        stage_spec = {
            "schema_version": SCHEMA_VERSION,
            "job_id": self.spec["job_id"],
            "operation": stage["operation"],
            "output_directory": self.spec["output_directory"],
            "parameters": parameters,
        }
        attempt = int(self.state.get("attempt", 1))
        stage_staging = (
            self.job / "staging" / f"attempt-{attempt}" /
            f"{identifier}.partial"
        )
        if stage_staging.exists():
            shutil.rmtree(stage_staging)
        stage_staging.mkdir(parents=True)
        index = next(
            position for position, item in enumerate(stages)
            if safe_job_id(item.get("id")) == identifier)
        total = len(stages)
        self.progress_base = index / total
        self.progress_span = 1.0 / total
        self.stage_id = identifier
        self.update(
            "running", stage=identifier,
            message=f"正在执行 {identifier}",
        )
        self.run_provider(stage_spec, stage_staging, tools, task_key=identifier)
        if not discover_outputs(stage_staging):
            raise RuntimeError(f"stage {identifier} produced no files")
        atomic_json(stage_staging / "_stage.json", {
            "schema_version": SCHEMA_VERSION,
            "id": identifier,
            "operation": stage["operation"],
            "completed_at": time.time(),
        })
        if destination.exists():
            if (destination / "_stage.json").is_file():
                shutil.rmtree(stage_staging)
                return
            raise RuntimeError(
                f"incomplete stage destination already exists: {destination}")
        os.replace(stage_staging, destination)
        completed = [
            safe_job_id(item.get("id")) for item in stages
            if (artifacts / safe_job_id(item.get("id")) / "_stage.json").is_file()
        ]
        self.update(
            "running", progress=min(0.95, len(completed) / total),
            stage=identifier, completed_stages=completed,
        )

    def finalize_song_graph(self) -> list[str]:
        stages = self.spec["parameters"]["stages"]
        artifacts = self.job / "artifacts"
        missing = [
            safe_job_id(stage.get("id")) for stage in stages
            if not (artifacts / safe_job_id(stage.get("id")) /
                    "_stage.json").is_file()
        ]
        if missing:
            raise RuntimeError(f"cannot finalize incomplete stages: {missing}")
        attempt = int(self.state.get("attempt", 1))
        staging = self.job / "staging" / f"finalize-{attempt}.partial"
        if staging.exists():
            shutil.rmtree(staging)
        final_stages = staging / "stages"
        final_stages.mkdir(parents=True)
        for stage in stages:
            identifier = safe_job_id(stage.get("id"))
            shutil.copytree(artifacts / identifier, final_stages / identifier)
        outputs = self.commit(staging)
        self.update(
            "succeeded", progress=1.0, outputs=outputs, stage="commit",
            provider_pid=None, pid=None,
        )
        return outputs

    def commit(self, staging: Path) -> list[str]:
        outputs = discover_outputs(staging)
        if not outputs:
            raise RuntimeError("Provider produced no files")
        destination_root = Path(self.spec["output_directory"])
        destination_root.mkdir(parents=True, exist_ok=True)
        final = destination_root / self.spec["job_id"]
        temporary = destination_root / f".{self.spec['job_id']}.partial-{uuid.uuid4()}"
        temporary.mkdir()
        manifest_outputs: list[str] = []
        for source in outputs:
            relative = source.relative_to(staging)
            destination = temporary / relative
            destination.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(source, destination)
            manifest_outputs.append(str(final / relative))
        manifest = {
            "schema_version": SCHEMA_VERSION,
            "job_id": self.spec["job_id"],
            "operation": self.spec["operation"],
            "attempt": self.state["attempt"],
            "created_at": time.time(),
            "outputs": manifest_outputs,
            "sha256": {
                str(path.relative_to(temporary)): hashlib.sha256(
                    path.read_bytes()).hexdigest()
                for path in discover_outputs(temporary)
            },
        }
        atomic_json(temporary / "manifest.json", manifest)
        if final.exists():
            backup = destination_root / (
                f".{self.spec['job_id']}.previous-{int(time.time())}")
            os.replace(final, backup)
        os.replace(temporary, final)
        return manifest_outputs + [str(final / "manifest.json")]

    def execute(self) -> int:
        signal.signal(signal.SIGTERM, self.request_cancel)
        signal.signal(signal.SIGINT, self.request_cancel)
        attempt = int(self.state.get("attempt", 0)) + 1
        staging = self.job / "staging" / f"attempt-{attempt}"
        if staging.exists():
            shutil.rmtree(staging)
        staging.mkdir(parents=True)
        self.state["attempt"] = attempt
        self.update("preparing", error=None, outputs=[])
        tools = Path(__file__).resolve().parent
        try:
            operation = self.spec["operation"]
            if operation == "song-graph":
                self.run_song_graph(staging, tools)
            else:
                self.run_provider(self.spec, staging, tools)
            outputs = self.commit(staging)
            self.update("succeeded", progress=1.0, outputs=outputs,
                        provider_pid=None, pid=None)
            return 0
        except InterruptedError as error:
            self.update("cancelled", error=str(error), provider_pid=None, pid=None)
            return 130
        except Exception as error:
            self.update("failed", error=str(error), provider_pid=None, pid=None)
            print(json.dumps({"error": str(error)}, ensure_ascii=False), file=sys.stderr)
            return 1


def create_job(spec_path: Path, root: Path, run_now: bool) -> int:
    spec = validate_spec(read_json(spec_path.expanduser().resolve()))
    root = root.expanduser().resolve()
    root.mkdir(parents=True, exist_ok=True)
    job = root / spec["job_id"]
    try:
        job.mkdir()
    except FileExistsError as error:
        raise ValueError(f"job already exists: {job}") from error
    atomic_json(job / "spec.json", spec)
    atomic_json(job / "state.json", {
        "schema_version": SCHEMA_VERSION,
        "job_id": spec["job_id"],
        "status": "queued",
        "attempt": 0,
        "created_at": time.time(),
        "updated_at": time.time(),
        "progress": 0.0,
        "outputs": [],
    })
    print(json.dumps({"job": str(job), "status": "queued"}, ensure_ascii=False))
    return JobExecutor(job).execute() if run_now else 0


def begin_song_graph(spec_path: Path, root: Path) -> int:
    spec = validate_spec(read_json(spec_path.expanduser().resolve()))
    if spec["operation"] != "song-graph":
        raise ValueError("stage DAG execution requires a song-graph specification")
    root = root.expanduser().resolve()
    root.mkdir(parents=True, exist_ok=True)
    job = root / spec["job_id"]
    if not job.exists():
        create_job(spec_path, root, False)
    stored = read_json(job / "spec.json")
    if stored != spec:
        raise ValueError("existing Song Graph job has a different specification")
    executor = JobExecutor(job)
    attempt = int(executor.state.get("attempt", 0)) + 1
    executor.update(
        "preparing", attempt=attempt, progress=0.0, outputs=[], error=None,
        stage="prepare", completed_stages=[
            safe_job_id(stage.get("id"))
            for stage in spec["parameters"]["stages"]
            if (job / "artifacts" / safe_job_id(stage.get("id")) /
                "_stage.json").is_file()
        ],
    )
    print(json.dumps({"job": str(job), "attempt": attempt}, ensure_ascii=False))
    return 0


def execute_song_graph_stage(job: Path, identifier: str) -> int:
    executor = JobExecutor(job)
    signal.signal(signal.SIGTERM, executor.request_cancel)
    signal.signal(signal.SIGINT, executor.request_cancel)
    try:
        executor.run_song_graph_stage(safe_job_id(identifier),
                                      Path(__file__).resolve().parent)
        return 0
    except InterruptedError as error:
        executor.update("cancelled", error=str(error), provider_pid=None, pid=None)
        return 130
    except Exception as error:
        executor.update("failed", error=str(error), provider_pid=None, pid=None)
        print(json.dumps({"error": str(error)}, ensure_ascii=False), file=sys.stderr)
        return 1


def finalize_song_graph(job: Path) -> int:
    executor = JobExecutor(job)
    try:
        executor.finalize_song_graph()
        return 0
    except Exception as error:
        executor.update("failed", error=str(error), provider_pid=None, pid=None)
        print(json.dumps({"error": str(error)}, ensure_ascii=False), file=sys.stderr)
        return 1


def cancel_job(job: Path) -> int:
    state_path = job / "state.json"
    state = read_json(state_path)
    if state.get("status") in TERMINAL:
        print(json.dumps(state, ensure_ascii=False, indent=2))
        return 0
    provider_pid = state.get("provider_pid")
    if provider_pid:
        try:
            os.killpg(int(provider_pid), signal.SIGTERM)
        except ProcessLookupError:
            pass
    state.update({
        "status": "cancelling",
        "cancel_requested_at": time.time(),
        "updated_at": time.time(),
    })
    atomic_json(state_path, state)
    print(json.dumps(state, ensure_ascii=False, indent=2))
    return 0


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--job-root", type=Path, default=DEFAULT_ROOT)
    commands = parser.add_subparsers(dest="command", required=True)
    create = commands.add_parser("create")
    create.add_argument("spec", type=Path)
    create.add_argument("--run", action="store_true")
    begin = commands.add_parser("begin")
    begin.add_argument("spec", type=Path)
    stage = commands.add_parser("run-stage")
    stage.add_argument("job", type=Path)
    stage.add_argument("stage_id")
    finalize = commands.add_parser("finalize")
    finalize.add_argument("job", type=Path)
    resume = commands.add_parser("resume")
    resume.add_argument("job", type=Path)
    cancel = commands.add_parser("cancel")
    cancel.add_argument("job", type=Path)
    status = commands.add_parser("status")
    status.add_argument("job", type=Path)
    arguments = parser.parse_args()

    if arguments.command == "create":
        return create_job(arguments.spec, arguments.job_root, arguments.run)
    if arguments.command == "begin":
        return begin_song_graph(arguments.spec, arguments.job_root)
    job = arguments.job.expanduser().resolve()
    if arguments.command == "run-stage":
        return execute_song_graph_stage(job, arguments.stage_id)
    if arguments.command == "finalize":
        return finalize_song_graph(job)
    if arguments.command == "status":
        print(json.dumps(read_json(job / "state.json"), ensure_ascii=False, indent=2))
        return 0
    if arguments.command == "cancel":
        return cancel_job(job)
    lock_path = job / "job.lock"
    with lock_path.open("a+") as lock:
        try:
            fcntl.flock(lock.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            raise SystemExit("job is already running")
        state = read_json(job / "state.json")
        if state.get("status") == "succeeded":
            print(json.dumps(state, ensure_ascii=False, indent=2))
            return 0
        return JobExecutor(job).execute()


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (ValueError, OSError, json.JSONDecodeError) as error:
        print(json.dumps({"error": str(error)}, ensure_ascii=False), file=sys.stderr)
        raise SystemExit(2)
