#!/usr/bin/env python3
"""Small, dependency-free client for a local ACE-Step 1.5 task service.

The client deliberately defaults to loopback-only access. Auralis keeps the
provider behind a BasicX task boundary; a provider result is not described as
SPX-native until its candidate regions pass the Model Intake quality gates.
"""

from __future__ import annotations

import argparse
import http.client
import json
import mimetypes
import os
import pathlib
import secrets
import sys
import time
import urllib.error
import urllib.parse
import urllib.request
from dataclasses import dataclass
from typing import Any


DEFAULT_BASE_URL = "http://127.0.0.1:8001"
TERMINAL_SUCCEEDED = 1
TERMINAL_FAILED = 2
TASK_TYPES = ("text2music", "cover", "repaint", "lego", "extract", "complete")
AUDIO_FORMATS = ("flac", "mp3", "opus", "aac", "wav", "wav32")


class AceStepError(RuntimeError):
    """Raised for transport errors or an unsuccessful ACE-Step response."""


def _is_loopback(hostname: str | None) -> bool:
    return hostname in {"127.0.0.1", "::1", "localhost"}


def validate_base_url(base_url: str, allow_remote: bool = False) -> str:
    parsed = urllib.parse.urlparse(base_url)
    if parsed.scheme not in {"http", "https"} or not parsed.hostname:
        raise AceStepError("ACE-Step base URL must be an HTTP(S) URL")
    if parsed.username or parsed.password or parsed.query or parsed.fragment:
        raise AceStepError("ACE-Step base URL cannot contain credentials or query data")
    if not allow_remote and not _is_loopback(parsed.hostname):
        raise AceStepError(
            "remote ACE-Step endpoints are disabled; pass --allow-remote explicitly"
        )
    return base_url.rstrip("/")


def _unwrap(response: Any) -> Any:
    if not isinstance(response, dict):
        raise AceStepError("ACE-Step returned a non-object response")
    # `/v1/models` follows the OpenAI list shape instead of the task API's
    # `{code, data}` envelope.
    if response.get("object") == "list" and isinstance(response.get("data"), list):
        return response
    code = response.get("code")
    if code != 200:
        detail = response.get("error") or f"API code {code!r}"
        raise AceStepError(f"ACE-Step request failed: {detail}")
    return response.get("data")


@dataclass
class AceStepClient:
    base_url: str = DEFAULT_BASE_URL
    api_key: str | None = None
    allow_remote: bool = False
    timeout_seconds: float = 30.0

    def __post_init__(self) -> None:
        self.base_url = validate_base_url(self.base_url, self.allow_remote)
        if self.timeout_seconds <= 0:
            raise AceStepError("timeout must be positive")

    def _headers(self, content_type: str | None = None) -> dict[str, str]:
        headers = {"Accept": "application/json"}
        if content_type:
            headers["Content-Type"] = content_type
        if self.api_key:
            headers["Authorization"] = f"Bearer {self.api_key}"
        return headers

    def _request_json(
        self, method: str, path: str, payload: dict[str, Any] | None = None
    ) -> Any:
        body = None
        content_type = None
        if payload is not None:
            body = json.dumps(payload, ensure_ascii=False).encode("utf-8")
            content_type = "application/json"
        request = urllib.request.Request(
            f"{self.base_url}{path}",
            data=body,
            method=method,
            headers=self._headers(content_type),
        )
        try:
            with urllib.request.urlopen(request, timeout=self.timeout_seconds) as reply:
                raw = reply.read()
        except urllib.error.HTTPError as error:
            detail = error.read().decode("utf-8", errors="replace")
            raise AceStepError(
                f"ACE-Step HTTP {error.code}: {detail[:500]}"
            ) from error
        except urllib.error.URLError as error:
            raise AceStepError(f"cannot reach ACE-Step at {self.base_url}: {error.reason}") from error
        try:
            return _unwrap(json.loads(raw))
        except json.JSONDecodeError as error:
            raise AceStepError("ACE-Step returned invalid JSON") from error

    def _request_multipart(
        self,
        path: str,
        fields: dict[str, Any],
        files: dict[str, pathlib.Path],
    ) -> Any:
        """Stream local audio into ACE-Step without exposing filesystem paths."""

        boundary = f"auralis-{secrets.token_hex(16)}"
        field_parts: list[bytes] = []
        for name, value in fields.items():
            if value is None:
                continue
            if isinstance(value, bool):
                rendered = "true" if value else "false"
            else:
                rendered = str(value)
            field_parts.append(
                (
                    f"--{boundary}\r\n"
                    f'Content-Disposition: form-data; name="{name}"\r\n\r\n'
                    f"{rendered}\r\n"
                ).encode("utf-8")
            )

        file_parts: list[tuple[bytes, pathlib.Path]] = []
        for name, source in files.items():
            content_type = (
                mimetypes.guess_type(source.name)[0]
                or "application/octet-stream"
            )
            safe_name = source.name.replace('"', "_")
            preamble = (
                f"--{boundary}\r\n"
                f'Content-Disposition: form-data; name="{name}"; '
                f'filename="{safe_name}"\r\n'
                f"Content-Type: {content_type}\r\n\r\n"
            ).encode("utf-8")
            file_parts.append((preamble, source))

        closing = f"--{boundary}--\r\n".encode("ascii")
        content_length = sum(len(part) for part in field_parts)
        content_length += sum(
            len(preamble) + source.stat().st_size + 2
            for preamble, source in file_parts
        )
        content_length += len(closing)

        parsed = urllib.parse.urlparse(self.base_url)
        target = f"{parsed.path.rstrip('/')}{path}" or "/"
        if parsed.query:
            target = f"{target}?{parsed.query}"
        connection_type = (
            http.client.HTTPSConnection
            if parsed.scheme == "https"
            else http.client.HTTPConnection
        )
        connection = connection_type(
            parsed.hostname,
            parsed.port,
            timeout=self.timeout_seconds,
        )
        try:
            connection.putrequest("POST", target)
            connection.putheader("Accept", "application/json")
            connection.putheader(
                "Content-Type", f"multipart/form-data; boundary={boundary}"
            )
            connection.putheader("Content-Length", str(content_length))
            if self.api_key:
                connection.putheader("Authorization", f"Bearer {self.api_key}")
            connection.endheaders()
            for part in field_parts:
                connection.send(part)
            for preamble, source in file_parts:
                connection.send(preamble)
                with source.open("rb") as stream:
                    while chunk := stream.read(1024 * 1024):
                        connection.send(chunk)
                connection.send(b"\r\n")
            connection.send(closing)
            reply = connection.getresponse()
            raw = reply.read()
            if reply.status >= 400:
                detail = raw.decode("utf-8", errors="replace")
                raise AceStepError(
                    f"ACE-Step HTTP {reply.status}: {detail[:500]}"
                )
        except (OSError, http.client.HTTPException) as error:
            raise AceStepError(
                f"cannot upload audio to ACE-Step at {self.base_url}: {error}"
            ) from error
        finally:
            connection.close()
        try:
            return _unwrap(json.loads(raw))
        except json.JSONDecodeError as error:
            raise AceStepError("ACE-Step returned invalid JSON") from error

    def health(self) -> dict[str, Any]:
        data = self._request_json("GET", "/health")
        if not isinstance(data, dict):
            raise AceStepError("ACE-Step health response has no object payload")
        return data

    def models(self) -> dict[str, Any]:
        data = self._request_json("GET", "/v1/models")
        if not isinstance(data, dict):
            raise AceStepError("ACE-Step model response has no object payload")
        return data

    def submit(self, payload: dict[str, Any]) -> dict[str, Any]:
        normalized = normalize_submit_payload(payload)
        files: dict[str, pathlib.Path] = {}
        source = normalized.pop("src_audio_path", None)
        reference = normalized.pop("reference_audio_path", None)
        if source:
            files["ctx_audio"] = pathlib.Path(str(source))
        if reference:
            files["ref_audio"] = pathlib.Path(str(reference))
        data = (
            self._request_multipart("/release_task", normalized, files)
            if files
            else self._request_json("POST", "/release_task", normalized)
        )
        if not isinstance(data, dict) or not data.get("task_id"):
            raise AceStepError("ACE-Step accepted no task identifier")
        return data

    def query(self, task_ids: list[str]) -> list[dict[str, Any]]:
        if not task_ids or any(not item.strip() for item in task_ids):
            raise AceStepError("at least one non-empty task id is required")
        data = self._request_json("POST", "/query_result", {"task_id_list": task_ids})
        if not isinstance(data, list):
            raise AceStepError("ACE-Step query response has no task list")
        return [decode_task_result(item) for item in data]

    def wait(
        self,
        task_id: str,
        poll_seconds: float = 2.0,
        deadline_seconds: float = 1800.0,
        progress_callback: Any = None,
    ) -> dict[str, Any]:
        if poll_seconds <= 0 or deadline_seconds <= 0:
            raise AceStepError("poll interval and deadline must be positive")
        deadline = time.monotonic() + deadline_seconds
        while True:
            tasks = self.query([task_id])
            if not tasks:
                raise AceStepError(f"ACE-Step returned no state for task {task_id}")
            task = tasks[0]
            if progress_callback is not None:
                progress_callback(task)
            status = task.get("status")
            if status == TERMINAL_SUCCEEDED:
                return task
            if status == TERMINAL_FAILED:
                raise AceStepError(
                    f"ACE-Step task {task_id} failed: "
                    f"{task.get('error') or task.get('result') or 'unknown error'}"
                )
            if time.monotonic() >= deadline:
                raise AceStepError(f"ACE-Step task {task_id} exceeded wait deadline")
            time.sleep(min(poll_seconds, max(0.01, deadline - time.monotonic())))

    def download_results(
        self, task: dict[str, Any], output_directory: pathlib.Path
    ) -> list[pathlib.Path]:
        output_directory.mkdir(parents=True, exist_ok=True)
        downloaded: list[pathlib.Path] = []
        for index, result in enumerate(task.get("results") or []):
            file_ref = result.get("file")
            if not isinstance(file_ref, str) or not file_ref:
                continue
            parsed = urllib.parse.urlparse(file_ref)
            if parsed.scheme or parsed.netloc:
                if (
                    parsed.scheme not in {"http", "https"}
                    or parsed.hostname
                    != urllib.parse.urlparse(self.base_url).hostname
                ):
                    raise AceStepError("ACE-Step returned a non-local result URL")
                url = file_ref
            else:
                url = urllib.parse.urljoin(f"{self.base_url}/", file_ref.lstrip("/"))
            query = urllib.parse.parse_qs(urllib.parse.urlparse(url).query)
            source_name = pathlib.Path(query.get("path", [parsed.path])[0]).name
            suffix = pathlib.Path(source_name).suffix or ".wav"
            destination = output_directory / f"ace-step-{index + 1}{suffix}"
            partial = destination.with_suffix(destination.suffix + ".partial")
            request = urllib.request.Request(url, headers=self._headers())
            try:
                with urllib.request.urlopen(request, timeout=self.timeout_seconds) as reply:
                    with partial.open("wb") as stream:
                        while chunk := reply.read(1024 * 1024):
                            stream.write(chunk)
                partial.replace(destination)
            except Exception:
                partial.unlink(missing_ok=True)
                raise
            downloaded.append(destination)
        return downloaded


def normalize_submit_payload(payload: dict[str, Any]) -> dict[str, Any]:
    result = {key: value for key, value in payload.items() if value is not None}
    task_type = str(result.get("task_type", "text2music"))
    if task_type not in TASK_TYPES:
        raise AceStepError(f"unsupported ACE-Step task type: {task_type}")
    result["task_type"] = task_type

    duration = float(result.get("audio_duration", 30.0))
    if duration < 10 or duration > 600:
        raise AceStepError("audio duration must be between 10 and 600 seconds")
    result["audio_duration"] = duration

    batch_size = int(result.get("batch_size", 1))
    if batch_size < 1 or batch_size > 8:
        raise AceStepError("batch size must be between 1 and 8")
    result["batch_size"] = batch_size

    audio_format = str(result.get("audio_format", "flac"))
    if audio_format not in AUDIO_FORMATS:
        raise AceStepError(f"unsupported audio format: {audio_format}")
    result["audio_format"] = audio_format

    if not str(result.get("prompt", "")).strip() and not str(
        result.get("sample_query", "")
    ).strip():
        raise AceStepError("prompt or sample_query is required")

    source = result.get("src_audio_path")
    if task_type in {"cover", "repaint", "extract", "lego", "complete"}:
        if not source:
            raise AceStepError(f"{task_type} requires src_audio_path")
        source_path = pathlib.Path(str(source)).expanduser().resolve()
        if not source_path.is_file():
            raise AceStepError(f"source audio does not exist: {source_path}")
        result["src_audio_path"] = str(source_path)

    reference = result.get("reference_audio_path")
    if reference:
        reference_path = pathlib.Path(str(reference)).expanduser().resolve()
        if not reference_path.is_file():
            raise AceStepError(f"reference audio does not exist: {reference_path}")
        result["reference_audio_path"] = str(reference_path)

    seed = result.get("seed")
    if seed is not None and int(seed) >= 0:
        result["seed"] = int(seed)
        result["use_random_seed"] = False
    return result


def decode_task_result(task: Any) -> dict[str, Any]:
    if not isinstance(task, dict):
        raise AceStepError("ACE-Step returned a malformed task")
    decoded = dict(task)
    raw_result = decoded.get("result")
    if isinstance(raw_result, str) and raw_result:
        try:
            decoded["results"] = json.loads(raw_result)
        except json.JSONDecodeError as error:
            raise AceStepError("ACE-Step task result contains invalid JSON") from error
    elif isinstance(raw_result, list):
        decoded["results"] = raw_result
    else:
        decoded["results"] = []
    return decoded


def _add_connection_arguments(parser: argparse.ArgumentParser) -> None:
    parser.add_argument(
        "--base-url",
        default=os.environ.get("AURALIS_ACE_STEP_URL", DEFAULT_BASE_URL),
    )
    parser.add_argument(
        "--api-key", default=os.environ.get("AURALIS_ACE_STEP_API_KEY")
    )
    parser.add_argument("--allow-remote", action="store_true")
    parser.add_argument("--timeout", type=float, default=30.0)


def _client_from_arguments(arguments: argparse.Namespace) -> AceStepClient:
    return AceStepClient(
        base_url=arguments.base_url,
        api_key=arguments.api_key,
        allow_remote=arguments.allow_remote,
        timeout_seconds=arguments.timeout,
    )


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__)
    _add_connection_arguments(parser)
    commands = parser.add_subparsers(dest="command", required=True)
    commands.add_parser("health")
    commands.add_parser("models")

    submit = commands.add_parser("submit")
    submit.add_argument("--task-type", choices=TASK_TYPES, default="text2music")
    submit.add_argument("--prompt", default="")
    submit.add_argument("--lyrics", default="")
    submit.add_argument("--language", default="zh")
    submit.add_argument("--duration", type=float, default=30.0)
    submit.add_argument("--format", choices=AUDIO_FORMATS, default="flac")
    submit.add_argument("--batch-size", type=int, default=1)
    submit.add_argument("--seed", type=int)
    submit.add_argument("--model")
    submit.add_argument("--source")
    submit.add_argument("--reference")
    submit.add_argument("--cover-strength", type=float, default=1.0)
    submit.add_argument("--repaint-start", type=float, default=0.0)
    submit.add_argument("--repaint-end", type=float)
    submit.add_argument("--thinking", action="store_true")
    submit.add_argument("--format-input", action="store_true")

    query = commands.add_parser("query")
    query.add_argument("task_ids", nargs="+")

    wait = commands.add_parser("wait")
    wait.add_argument("task_id")
    wait.add_argument("--poll", type=float, default=2.0)
    wait.add_argument("--deadline", type=float, default=1800.0)
    wait.add_argument("--output-directory", type=pathlib.Path)
    return parser


def main() -> int:
    arguments = build_parser().parse_args()
    client = _client_from_arguments(arguments)
    if arguments.command == "health":
        output: Any = client.health()
    elif arguments.command == "models":
        output = client.models()
    elif arguments.command == "submit":
        output = client.submit(
            {
                "task_type": arguments.task_type,
                "prompt": arguments.prompt,
                "lyrics": arguments.lyrics,
                "vocal_language": arguments.language,
                "audio_duration": arguments.duration,
                "audio_format": arguments.format,
                "batch_size": arguments.batch_size,
                "seed": arguments.seed,
                "model": arguments.model,
                "src_audio_path": arguments.source,
                "reference_audio_path": arguments.reference,
                "audio_cover_strength": arguments.cover_strength,
                "repainting_start": arguments.repaint_start,
                "repainting_end": arguments.repaint_end,
                "thinking": arguments.thinking,
                "use_format": arguments.format_input,
            }
        )
    elif arguments.command == "query":
        output = client.query(arguments.task_ids)
    else:
        def report_progress(task: dict[str, Any]) -> None:
            results = task.get("results") or []
            latest = results[0] if results else {}
            progress = latest.get("progress", task.get("progress", 0.0))
            stage = latest.get("stage", task.get("stage", "ace-step"))
            print(json.dumps({
                "progress": float(progress or 0.0),
                "stage": str(stage or "ace-step"),
                "message": str(task.get("progress_text") or "ACE-Step 正在生成"),
            }, ensure_ascii=False), flush=True)

        output = client.wait(
            arguments.task_id, arguments.poll, arguments.deadline,
            progress_callback=report_progress,
        )
        if arguments.output_directory:
            output["downloaded"] = [
                str(path)
                for path in client.download_results(
                    output, arguments.output_directory.expanduser().resolve()
                )
            ]
    print(json.dumps(output, ensure_ascii=False, indent=2))
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except AceStepError as error:
        print(json.dumps({"error": str(error)}, ensure_ascii=False))
        raise SystemExit(2)
