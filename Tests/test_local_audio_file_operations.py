"""Real file-helper checks, independent of BasicX and model environments."""
import importlib.util
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch
import wave

CLIENT = Path(__file__).resolve().parents[1] / 'tools/auralis_local_audio_client.py'
spec = importlib.util.spec_from_file_location('audio_client', CLIENT)
client = importlib.util.module_from_spec(spec)
spec.loader.exec_module(client)


class FileOperations(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.root = Path(self.temporary.name)
        self.results = self.root / '真实结果'
        self.results.mkdir()
        self.source = self.results / 'converted.wav'
        with wave.open(str(self.source), 'wb') as output:
            output.setnchannels(1)
            output.setsampwidth(2)
            output.setframerate(8000)
            output.writeframes(b'\x01\x00' * 800)
        self.base = dict(schema='auralis.file-operation.v1')

    def tearDown(self):
        self.temporary.cleanup()

    def test_invalid_service_port_fails_before_connecting(self):
        for port in (0, -1, 65536, True, '37977'):
            request = self.root / 'invalid-port.json'
            request.write_text(json.dumps(dict(service='probe', config=dict(
                services={'probe': {}}, basicxPython=str(self.root),
                basicxData=str(self.root), basicxPort=port))))
            completed = subprocess.run([sys.executable, str(CLIENT), str(request)],
                text=True, capture_output=True, timeout=5)
            self.assertNotEqual(completed.returncode, 0)
            self.assertIn('BasicX 本机服务端口无效', completed.stdout)

    def verify(self, paths):
        return client.file_operation(dict(self.base, operation='verify', directory=str(self.results), paths=[str(p) for p in paths]))

    def export(self, target):
        return client.file_operation(dict(self.base, operation='export', source=str(self.source), destination=str(target)))

    def test_entire_output_set_must_be_valid_and_contained(self):
        self.assertEqual(self.verify([self.source])['outputs'][0]['path'], str(self.source))
        invalid = self.results / 'invalid.wav'
        invalid.write_bytes(b'not audio')
        with self.assertRaises(ValueError):
            self.verify([self.source, invalid])
        outside = self.root / 'outside.wav'
        outside.write_bytes(self.source.read_bytes())
        with self.assertRaises(ValueError):
            self.verify([outside])
        with self.assertRaises(ValueError):
            self.verify([])

    def test_export_and_attribution_are_identical_and_never_overwrite(self):
        attribution = self.source.with_name('voice-attribution.txt')
        attribution.write_text('Synthetic test attribution', encoding='utf-8')
        target = self.root / '另存.wav'
        self.assertTrue(self.export(target)['ok'])
        self.assertEqual(target.read_bytes(), self.source.read_bytes())
        self.assertEqual(target.with_name('另存.voice-attribution.txt').read_bytes(), attribution.read_bytes())
        before = target.read_bytes()
        with self.assertRaises(ValueError):
            self.export(target)
        self.assertEqual(target.read_bytes(), before)
        with self.assertRaises(ValueError):
            self.export(self.root / 'conversion.mp3')
        self.assertEqual(list(self.root.glob('.auralis-export-*')), [])

    def test_export_rejects_changed_result_without_publishing(self):
        expected = self.verify([self.source])['outputs'][0]
        data = bytearray(self.source.read_bytes())
        data[-1] ^= 1  # Same format and length; only the task identity changes.
        self.source.write_bytes(data)
        target = self.root / 'changed.wav'
        with self.assertRaisesRegex(ValueError, '已变更'):
            client.file_operation(dict(self.base, operation='export', source=str(self.source),
                                       destination=str(target), expected=expected))
        self.assertFalse(target.exists())
        self.assertEqual(list(self.root.glob('.auralis-export-*')), [])

    def test_export_checks_copied_bytes_before_publishing(self):
        expected = self.verify([self.source])['outputs'][0]
        target = self.root / 'race.wav'
        self.source.with_name('voice-attribution.txt').write_text('test attribution')
        copy = client.shutil.copyfile

        def corrupt_copy(source, destination):
            copy(source, destination)
            if source == self.source:
                content = bytearray(destination.read_bytes())
                content[-1] ^= 1
                destination.write_bytes(content)

        with patch.object(client.shutil, 'copyfile', side_effect=corrupt_copy):
            with self.assertRaisesRegex(ValueError, '已变更'):
                client.file_operation(dict(self.base, operation='export', source=str(self.source),
                                           destination=str(target), expected=expected))
        self.assertFalse(target.exists())
        self.assertFalse(target.with_name('race.voice-attribution.txt').exists())
        self.assertEqual(list(self.root.glob('.auralis-export-*')), [])

    def test_export_accepts_verified_identity_without_changing_source(self):
        expected = self.verify([self.source])['outputs'][0]
        target = self.root / 'verified.wav'
        self.assertTrue(client.file_operation(dict(self.base, operation='export',
            source=str(self.source), destination=str(target), expected=expected))['ok'])
        self.assertEqual(target.read_bytes(), self.source.read_bytes())
        for invalid in (None, {}, dict(expected, path=str(target)), dict(expected, sha256='bad')):
            with self.assertRaises(ValueError):
                client.file_operation(dict(self.base, operation='export', source=str(self.source),
                    destination=str(self.root / 'invalid.wav'), expected=invalid))

    def test_export_binds_attribution_to_the_same_task(self):
        sidecar = self.source.with_name('voice-attribution.txt')
        sidecar.write_text('original credit')
        outputs = self.verify([self.source, sidecar])['outputs']
        target = self.root / 'credited.wav'
        request = dict(self.base, operation='export', source=str(self.source),
                       destination=str(target), expected=outputs[0], expectedAttribution=outputs[1])
        sidecar.write_text('modified credit')
        with self.assertRaisesRegex(ValueError, '已变更'):
            client.file_operation(request)
        self.assertFalse(target.exists())
        self.assertFalse(target.with_name('credited.voice-attribution.txt').exists())
        sidecar.write_text('original credit')
        self.assertTrue(client.file_operation(request)['ok'])
        self.assertEqual(target.with_name('credited.voice-attribution.txt').read_text(), 'original credit')

    def test_export_rejects_missing_or_unrecorded_attribution(self):
        sidecar = self.source.with_name('voice-attribution.txt')
        sidecar.write_text('task credit')
        outputs = self.verify([self.source, sidecar])['outputs']
        request = dict(self.base, operation='export', source=str(self.source),
                       destination=str(self.root / 'missing-credit.wav'),
                       expected=outputs[0], expectedAttribution=outputs[1])
        sidecar.unlink()
        with self.assertRaises((ValueError, FileNotFoundError)):
            client.file_operation(request)
        self.assertFalse(Path(request['destination']).exists())
        sidecar.write_text('not in original task')
        request['expectedAttribution'] = None
        with self.assertRaises(ValueError):
            client.file_operation(request)
        self.assertFalse(Path(request['destination']).exists())

    def test_restore_checks_original_content_identity(self):
        verified = self.verify([self.source])['outputs']
        self.assertEqual(verified[0]['size'], self.source.stat().st_size)
        self.assertEqual(verified[0]['sha256'], hashlib.sha256(self.source.read_bytes()).hexdigest())
        request = dict(self.base, operation='verify', directory=str(self.results),
                       paths=[str(self.source)], expected=verified)
        self.assertEqual(client.file_operation(request)['outputs'], verified)
        content = bytearray(self.source.read_bytes())
        content[-1] ^= 1
        self.source.write_bytes(content)
        with self.assertRaisesRegex(ValueError, '已变更'):
            client.file_operation(request)
        self.source.unlink()
        with self.assertRaises(FileNotFoundError):
            client.file_operation(request)

    def test_restore_rejects_symlink_and_mismatched_output_sets(self):
        verified = self.verify([self.source])['outputs']
        with self.assertRaises(ValueError):
            client.file_operation(dict(self.base, operation='verify', directory=str(self.results),
                                       paths=[str(self.source)], expected=[]))
        original = self.results / 'original.wav'
        self.source.rename(original)
        self.source.symlink_to(original)
        with self.assertRaises(ValueError):
            client.file_operation(dict(self.base, operation='verify', directory=str(self.results),
                                       paths=[str(self.source)], expected=verified))

    def test_collision_during_publication_preserves_existing_file(self):
        staged = self.root / 'staged'
        staged.write_bytes(b'new')
        target = self.root / 'existing'
        target.write_bytes(b'user data')
        with self.assertRaises(OSError):
            client.publish_new_file(staged, target)
        self.assertEqual(target.read_bytes(), b'user data')

    def test_copy_failure_does_not_publish_partial_audio(self):
        target = self.root / 'failed.wav'
        with patch.object(client.shutil, 'copyfile', side_effect=OSError('disk full')):
            with self.assertRaises(OSError):
                self.export(target)
        self.assertFalse(target.exists())
        self.assertEqual(list(self.root.glob('.auralis-export-*')), [])

    def test_late_audio_collision_rolls_back_only_our_attribution(self):
        self.source.with_name('voice-attribution.txt').write_text('test attribution')
        target = self.root / 'collision.wav'
        publish = client.publish_new_file

        def collide(temporary, destination):
            if destination == target:
                target.write_bytes(b'another application created this')
            publish(temporary, destination)

        with patch.object(client, 'publish_new_file', side_effect=collide):
            with self.assertRaises(OSError):
                self.export(target)
        self.assertEqual(target.read_bytes(), b'another application created this')
        self.assertFalse(target.with_name('collision.voice-attribution.txt').exists())

    def test_real_command_line_returns_only_verified_results(self):
        request = self.root / 'request.json'
        request.write_text(json.dumps(dict(self.base, operation='verify', directory=str(self.results), paths=[str(self.source)])), encoding='utf-8')
        result = subprocess.run([sys.executable, str(CLIENT), '--file-operation', str(request)], capture_output=True, text=True, timeout=5)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(json.loads(result.stdout)['ok'])
        request.write_text('{}')
        result = subprocess.run([sys.executable, str(CLIENT), '--file-operation', str(request)], capture_output=True, text=True, timeout=5)
        self.assertNotEqual(result.returncode, 0)
        self.assertFalse(json.loads(result.stdout)['ok'])


class RetirementLifecycle(unittest.TestCase):
    def test_zero_counters_or_other_terminal_jobs_do_not_prove_our_exit(self):
        snapshots = iter([
            {'active_jobs': 0, 'queued_jobs': 0, 'runs': [{'id': 'own', 'state': 'Finishing'}]},
            {'runs': [{'id': 'other', 'state': 'Cancelled'}]},
            {'runs': [{'id': 'own', 'state': 'Cancelled'}]},
        ])
        with patch.object(client.time, 'sleep'):
            self.assertTrue(client.wait_for_retirement('own', lambda: next(snapshots)))
        self.assertEqual(list(snapshots), [])

    def test_unknown_or_unreachable_state_does_not_authorize_cleanup(self):
        self.assertFalse(client.wait_for_retirement(None, lambda: self.fail('No run identity')))
        for query in (lambda: None, lambda: {'runs': []}, lambda: {'runs': [{'id': 'own', 'state': 'Unknown'}]}):
            self.assertFalse(client.wait_for_retirement('own', query, timeout=.001))
        def offline():
            raise OSError('offline')
        self.assertFalse(client.wait_for_retirement('own', offline, timeout=.001))

    def test_cleanup_is_limited_to_the_exact_owned_folder(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            owned = root / '.auralis-partial-owned'
            sibling = root / '.auralis-partial-other'
            unrelated = root / 'user-audio'
            for path in (owned, sibling, unrelated):
                path.mkdir()
                (path / 'audio.wav').write_bytes(b'preserve unless owned')
            self.assertFalse(client.cleanup_owned_staging(unrelated, root))
            link = root / '.auralis-partial-link'
            link.symlink_to(sibling, target_is_directory=True)
            self.assertFalse(client.cleanup_owned_staging(link, root))
            self.assertFalse(client.cleanup_owned_staging(owned, root / 'wrong'))
            self.assertTrue(client.cleanup_owned_staging(owned, root))
            self.assertFalse(owned.exists())
            self.assertTrue((sibling / 'audio.wav').exists())
            self.assertTrue((unrelated / 'audio.wav').exists())


if __name__ == '__main__':
    unittest.main()
