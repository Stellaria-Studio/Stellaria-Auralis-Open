"""Model selection must fail before upstream can silently use default weights."""
import importlib.util
from pathlib import Path
import tempfile
import unittest
import sys
import json
import os
import subprocess

spec = importlib.util.spec_from_file_location('audio_worker',
    Path(__file__).resolve().parents[1] / 'tools/auralis_local_audio_worker.py')
worker = importlib.util.module_from_spec(spec)
spec.loader.exec_module(worker)


class TTSSelection(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.root = Path(self.temporary.name)
        self.weights = self.root / 'GPT_SoVITS/pretrained_models'
        for name in ('gsv-v2final-pretrained/s1bert25hz-5kh-longer-epoch=12-step=369668.ckpt',
                     'gsv-v2final-pretrained/s2G2333k.pth',
                     'chinese-roberta-wwm-ext-large/pytorch_model.bin',
                     'chinese-hubert-base/pytorch_model.bin'):
            self.asset(name)

    def tearDown(self):
        self.temporary.cleanup()

    def asset(self, name):
        path = self.weights / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(b'configuration fixture, never used for inference')

    def test_existing_manifest_keeps_v2(self):
        config = worker.tts_runtime_config({'root': str(self.root)})
        self.assertEqual(config['version'], 'v2')
        self.assertEqual(Path(config['vits_weights_path']).name, 's2G2333k.pth')

    def test_pro_requires_pro_weights_and_speaker_model(self):
        provider = {'root': str(self.root), 'modelVersion': 'v2Pro'}
        with self.assertRaisesRegex(ValueError, 'v2Pro'):
            worker.tts_runtime_config(provider)
        for name in ('s1v3.ckpt', 'v2Pro/s2Gv2Pro.pth'):
            self.asset(name)
        with self.assertRaisesRegex(ValueError, 'v2Pro'):
            worker.tts_runtime_config(provider)
        self.asset('sv/pretrained_eres2netv2w24s4ep4.ckpt')
        config = worker.tts_runtime_config(provider)
        self.assertEqual(config['version'], 'v2Pro')
        self.assertEqual(Path(config['vits_weights_path']).name, 's2Gv2Pro.pth')
        (self.weights / 'v2Pro/s2Gv2Pro.pth').write_bytes(b'')
        with self.assertRaisesRegex(ValueError, 'v2Pro'):
            worker.tts_runtime_config(provider)

    def test_unknown_version_is_not_a_v2_fallback(self):
        with self.assertRaisesRegex(ValueError, '版本'):
            worker.tts_runtime_config({'root': str(self.root), 'modelVersion': 'v2ProPlus'})


class TTSSpeedContract(unittest.TestCase):
    def test_default_boundaries_and_numeric_conversion_match_qt_admission(self):
        self.assertEqual(worker.validated_tts_speed({}),1.)
        for value,expected in ((.5,.5),(1.,1.),(2.,2.),('1.25',1.25)):
            with self.subTest(value=value):
                self.assertEqual(worker.validated_tts_speed({'speed':value}),expected)

    def test_invalid_speed_is_rejected_before_provider_use(self):
        for value in (.499,2.001,0,-1,float('nan'),float('inf'),float('-inf'),'fast',None,{}):
            with self.subTest(value=value),self.assertRaisesRegex(ValueError,'0.5–2'):
                worker.validated_tts_speed({'speed':value})


class RVCPitchContract(unittest.TestCase):
    def test_default_and_integer_steps_match_qt_contract(self):
        self.assertEqual(worker.validated_rvc_pitch({}), 0)
        for value in (-24, 0, 24, -8., '3'):
            self.assertEqual(worker.validated_rvc_pitch({'pitch': value}), int(value))

    def test_fractional_or_nonfinite_pitch_is_not_silently_truncated(self):
        for value in (-24.1, 24.1, .5, -.5, float('nan'), float('inf'), 'high', None, {}):
            with self.subTest(value=value), self.assertRaises(ValueError):
                worker.validated_rvc_pitch({'pitch': value})

    def test_invalid_request_fails_before_model_runtime_import(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            source = root / 'input.wav'
            source.write_bytes(b'no decoding required')
            (root / 'numpy.py').write_text("raise RuntimeError('unexpected runtime import')\n")
            request = root / 'request.json'
            request.write_text(json.dumps(dict(service='offline-rvc', input=str(source),
                outputDirectory=str(root), parameters={'pitch': .5})))
            result = subprocess.run([sys.executable, str(Path(worker.__file__)), str(request)],
                env={**os.environ, 'PYTHONPATH': str(root)}, encoding='utf-8',
                capture_output=True, timeout=5)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn('移调', result.stdout)
            self.assertNotIn('unexpected runtime import', result.stdout + result.stderr)
            self.assertEqual(list(root.glob('.auralis-partial-*')), [])


class RoFormerContract(unittest.TestCase):
    """Test provider boundaries without importing or mocking MLX numerics."""
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.root = Path(self.temporary.name)
        self.model = self.root / 'model'
        self.model.mkdir()
        for name in ('model.safetensors', 'config.json', 'LICENSE'):
            (self.model / name).write_text('contract fixture, not inference weights')
        self.staging = self.root / 'staging'
        self.staging.mkdir()
        self.decoded = self.staging / 'input.wav'
        self.decoded.write_bytes(b'input fixture')
        self.runner = self.root / 'provider.py'
        self.provider = {'root': str(self.model), 'runner': str(self.runner)}

    def tearDown(self):
        self.temporary.cleanup()

    def test_incomplete_provider_is_rejected(self):
        self.runner.write_text('def main(): return 0')
        (self.model / 'LICENSE').unlink()
        with self.assertRaisesRegex(ValueError, '不完整'):
            worker.separate_roformer(self.provider, self.decoded, self.staging)

    def test_only_vocals_and_instrumental_are_exposed(self):
        self.runner.write_text('''from pathlib import Path
import sys
def main():
    assert '--skip-integrity-check' not in sys.argv
    out = Path(sys.argv[sys.argv.index('--output') + 1])
    for name in ('input_vocals.wav', 'input_accompaniment.wav', 'input_reconstruction.wav'):
        (out / name).write_bytes(b'provider boundary fixture')
    return 0
''')
        previous = sys.argv
        outputs = worker.separate_roformer(self.provider, self.decoded, self.staging)
        self.assertEqual(outputs, ['vocals.wav', 'instrumental.wav'])
        self.assertTrue(all((self.staging / name).is_file() for name in outputs))
        self.assertFalse((self.staging / 'input_reconstruction.wav').exists())
        self.assertIs(sys.argv, previous)
        self.assertEqual(self.decoded.read_bytes(), b'input fixture')

    def test_provider_error_does_not_change_host_arguments(self):
        self.runner.write_text("def main(): raise RuntimeError('provider failed')")
        previous = sys.argv
        with self.assertRaisesRegex(RuntimeError, 'provider failed'):
            worker.separate_roformer(self.provider, self.decoded, self.staging)
        self.assertIs(sys.argv, previous)


class ProviderInitialization(unittest.TestCase):
    def test_telemetry_opt_out_precedes_third_party_imports(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            source = root / 'input.wav'
            source.write_bytes(b'not decoded: provider import sentinel runs first')
            (root / 'numpy.py').write_text(
                "import os\nassert os.environ.get('ORT_DISABLE_TELEMETRY') == '1'\n"
                "raise RuntimeError('provider import reached with telemetry disabled')\n")
            request = root / 'request.json'
            request.write_text(json.dumps(dict(service='tts', input=str(source), outputDirectory=str(root))), encoding='utf-8')
            completed = subprocess.run([sys.executable, str(Path(worker.__file__)), str(request)],
                env={**os.environ, 'PYTHONPATH': str(root), 'ORT_DISABLE_TELEMETRY': '0'},
                encoding='utf-8', capture_output=True, timeout=5)
            self.assertNotEqual(completed.returncode, 0)
            self.assertIn('provider import reached with telemetry disabled', completed.stdout)
            self.assertNotIn('AssertionError', completed.stderr)


if __name__ == '__main__':
    unittest.main()
