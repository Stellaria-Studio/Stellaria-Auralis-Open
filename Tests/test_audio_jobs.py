"""Exercise the Auralis client boundary with a local BasicX-shaped test service."""

import http.server
import json
from pathlib import Path
import sys
import tempfile
import threading
import unittest
import wave

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from auralis_audio_jobs import AudioJobs


class JobHandler(http.server.BaseHTTPRequestHandler):
    def log_message(self, fmt, *args):
        pass

    def send(self, value, status=200):
        if isinstance(value, bytes):
            payload = value
            mime = "audio/wav"
        else:
            payload = json.dumps(value).encode()
            mime = "application/json"
        self.send_response(status)
        self.send_header("Content-Length", str(len(payload)))
        self.send_header("Content-Type", mime)
        self.end_headers()
        self.wfile.write(payload)

    def do_POST(self):
        if self.headers.get("Authorization") != "Bearer fixture":
            self.send({}, 401)
            return
        body = self.rfile.read(int(self.headers["Content-Length"]))
        if self.path == "/basicx/v1/artifacts":
            self.server.audio = body
            self.send({"id": "artifact_input"}, 201)
        elif self.path == "/basicx/v1/jobs":
            self.server.request = json.loads(body)
            self.send({"id": "job_01"}, 202)
        elif self.path == "/basicx/v1/jobs/job_01/cancel":
            self.server.cancelled = True
            self.send({"status": "cancelled"})
        else:
            self.send({}, 404)

    def do_GET(self):
        if self.headers.get("Authorization") != "Bearer fixture":
            self.send({}, 401)
        elif self.path == "/basicx/v1/jobs/job_01":
            if self.server.hold:
                self.send({"status": "running"})
            else:
                self.send({"status": "completed", "outputs": [{"artifact": "artifact_output", "name": "voice.wav"}]})
        elif self.path == "/basicx/v1/artifacts/artifact_truncated":
            self.send_response(200)
            self.send_header("Content-Length", "16")
            self.end_headers()
            self.wfile.write(b"short")
        elif self.path == "/basicx/v1/artifacts/artifact_output":
            self.send(self.server.audio)
        else:
            self.send({}, 404)


class AudioJobTests(unittest.TestCase):
    def setUp(self):
        self.server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), JobHandler)
        self.server.hold = False
        self.server.cancelled = False
        self.thread = threading.Thread(target=self.server.serve_forever)
        self.thread.start()
        self.client = AudioJobs(f"http://127.0.0.1:{self.server.server_port}", "fixture")

    def tearDown(self):
        self.server.shutdown()
        self.server.server_close()
        self.thread.join()

    def test_pcm_round_trip_and_job(self):
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / "clip.wav"
            destination = Path(directory) / "voice.wav"
            with wave.open(str(source), "wb") as pcm:
                pcm.setparams((1, 2, 48000, 0, "NONE", "not compressed"))
                pcm.writeframes(bytes([0, 1]) * 480)
            result = self.client.run("audio.voice_convert", "fixture_rvc",
                                     {"audio": self.client.upload(source)}, {"pitch": 0})
            self.client.download(result["outputs"][0]["artifact"], destination)
            self.assertEqual(destination.read_bytes(), source.read_bytes())
            self.assertEqual(self.server.request["inputs"], {"audio": {"artifact": "artifact_input"}})
            self.assertFalse(self.server.cancelled)

    def test_cancel_after_timeout(self):
        self.server.hold = True
        with self.assertRaises(TimeoutError):
            self.client.run("audio.voice_convert", "fixture_rvc", {}, timeout=.1)
        self.assertTrue(self.server.cancelled)

    def test_incomplete_artifact_preserves_previous_output(self):
        with tempfile.TemporaryDirectory() as directory:
            destination = Path(directory) / "voice.wav"
            destination.write_bytes(b"existing")
            with self.assertRaises(OSError):
                self.client.download("artifact_truncated", destination)
            self.assertEqual(destination.read_bytes(), b"existing")
            self.assertEqual(list(Path(directory).iterdir()), [destination])

    def test_reject_invalid_paths(self):
        with self.assertRaises(ValueError):
            self.client.download("../job", Path("never-written"))
        with self.assertRaises(ValueError):
            AudioJobs("http://example.test", "fixture")


if __name__ == "__main__":
    unittest.main()
