"""Auralis client for the BasicX v1 job and artifact wire protocol."""

from __future__ import annotations

import json
import math
import os
from pathlib import Path
import re
import shutil
import tempfile
import time
import urllib.parse
import urllib.request


class _RejectRedirects(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, request, fp, code, message, headers, new_url):
        return None


def _identifier(value):
    if not isinstance(value, str) or not re.fullmatch(r"[A-Za-z0-9_-]+", value):
        raise ValueError("Invalid BasicX job or artifact identifier")
    return value


class AudioJobs:
    def __init__(self, base=None, token=None):
        self.base = (base or os.environ.get("BASICX_HTTP_URL", "http://127.0.0.1:37978")).rstrip("/")
        route = urllib.parse.urlsplit(self.base)
        if (route.scheme not in {"https", "http"} or not route.hostname or
                route.username or route.password or route.path or route.query or route.fragment or
                (route.scheme == "http" and route.hostname not in {"localhost", "127.0.0.1", "::1"})):
            raise ValueError("BasicX needs a loopback HTTP or an HTTPS base URL")
        data_root = Path(os.environ.get("BASICX_DATA_DIR", str(Path.home() / ".basicx")))
        self._token = token or os.environ.get("BASICX_SERVICE_TOKEN") or (data_root / "service.token").read_text().strip()
        self._http = urllib.request.build_opener(urllib.request.ProxyHandler({}), _RejectRedirects())

    def _open(self, path, body=None, method=None, mime="application/json", timeout=30):
        data = body if isinstance(body, bytes) else json.dumps(body, allow_nan=False).encode() if body is not None else None
        request = urllib.request.Request(
            self.base + path, data=data, method=method,
            headers={"Authorization": "Bearer " + self._token, "Content-Type": mime},
        )
        return self._http.open(request, timeout=timeout)

    def request(self, path, body=None, method=None, mime="application/json", timeout=30):
        with self._open(path, body, method, mime, timeout) as response:
            return json.load(response)

    def upload(self, path):
        with Path(path).open("rb") as stream:
            limit = 64 * 1024 * 1024
            audio = stream.read(limit + 1)
        if not audio or len(audio) > limit:
            raise ValueError("Audio input must be between 1 byte and 64 MiB")
        result = self.request("/basicx/v1/artifacts", audio, "POST", "audio/wav")
        return {"artifact": _identifier(result["id"])}

    def run(self, task, model, inputs, parameters=None, timeout=1200, progress=None):
        if not math.isfinite(timeout) or timeout <= 0:
            raise ValueError("BasicX job timeout must be positive")
        deadline = time.monotonic() + timeout
        job = self.request("/basicx/v1/jobs", {
            "task": task, "model": model, "inputs": inputs, "parameters": parameters or {}
        }, "POST", timeout=min(30, timeout))
        route = "/basicx/v1/jobs/" + _identifier(job["id"])
        previous = None
        try:
            while (remaining := deadline - time.monotonic()) > 0:
                job = self.request(route, timeout=min(30, remaining))
                current = job["status"], job.get("progress")
                if progress and current != previous:
                    progress(job)
                previous = current
                if current[0] == "completed":
                    return job
                if current[0] in {"failed", "cancelled", "error"}:
                    raise RuntimeError("BasicX job failed: " + str(job.get("error", current[0])))
                time.sleep(min(.3, max(0, deadline - time.monotonic())))
            raise TimeoutError("BasicX job exceeded the client timeout")
        finally:
            if previous is None or previous[0] not in {"completed", "failed", "cancelled", "error"}:
                try:
                    self.request(route + "/cancel", {}, "POST", timeout=5)
                except Exception:
                    pass

    def download(self, artifact, destination):
        destination = Path(destination)
        temporary = None
        try:
            with self._open("/basicx/v1/artifacts/" + _identifier(artifact)) as response:
                content_length = response.headers.get("Content-Length")
                with tempfile.NamedTemporaryFile(dir=destination.parent, delete=False) as stream:
                    temporary = Path(stream.name)
                    shutil.copyfileobj(response, stream)
                    if content_length is not None and stream.tell() != int(content_length):
                        raise OSError("Incomplete BasicX artifact response")
            temporary.replace(destination)
        finally:
            if temporary is not None:
                temporary.unlink(missing_ok=True)
