"""Run with python3 -m unittest discover -s tools/tests."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tools'))
import package_pc
import publish_pages
import run_qemu
import system_image
from targets import PAGES, TARGETS
import wpt


class Display(unittest.TestCase):
    def test_only_vga_rounds_width_to_multiple_of_eight(self):
        self.assertEqual(run_qemu.screen_size('854x480'), (854, 480))
        for width, expected in ((854, 856), (1366, 1368), (1280, 1280), (1281, 1280)):
            self.assertEqual(run_qemu.screen_size(f'{width}x480', vga=True), (expected, 480))


class Releases(unittest.TestCase):
    def test_system_bundle_rejects_embedded_apps(self):
        bundle = system_image.sorb({b'/apps/example/program': b'program'})
        with self.assertRaisesRegex(system_image.PackagingError, 'apps belong on userdata'):
            system_image.device_files(bundle, 'arm32')

    def test_first_install_files_required(self):
        for device, target in TARGETS.items():
            with self.subTest(device=device):
                files = {target.update_file: {}} if target.system_update else {}
                with self.assertRaises(RuntimeError):
                    publish_pages.check_update_target(PAGES, device, {'board': target.board, 'files': files})

    def test_update_matches_release_and_flash_image(self):
        target = TARGETS['gta7lite']
        boot = b'x' * 4112
        padded = boot.ljust(6144, b'\0')
        update = system_image.update_header('release', padded, target.board.encode()) + padded
        files = {'flash-boot.img': boot, target.update_file: update,
                 'userdata.img': b'data', 'vbmeta-disabled.img': b'vbmeta'}
        with tempfile.TemporaryDirectory() as tmp:
            directory = Path(tmp)

            def load(release, **changes):
                # Recompute the outer checksums even for inconsistent releases.
                outputs = {**files, **changes}
                for name, data in outputs.items():
                    (directory / name).write_bytes(data)
                manifest = json.loads(package_pc.manifest_file(release, target.board, outputs, '', []))
                manifest['wifi_firmware'] = True
                (directory / 'install.json').write_text(json.dumps(manifest))
                return publish_pages.load(directory, target.name, PAGES)

            self.assertEqual(load('release')[1][target.update_file], update)
            with self.assertRaises(RuntimeError):
                load('different')
            with self.assertRaises(RuntimeError):
                load('release', **{target.update_file: update[:-1] + b'!'})
            with self.assertRaises(RuntimeError):
                load('release', **{'flash-boot.img': boot[:-1] + b'!'})


class WptSelection(unittest.TestCase):
    def test_generated_urls(self):
        source = 'sample/focus.any.js'
        urls = ['sample/focus.any.html?variant', 'sample/focus.any.worker.html']
        variants = ['hash', *[[url, {}] for url in urls], ['sample/other.html', {'testdriver': True}]]
        tests = {'sample': {'focus.any.js': variants, 'unrelated.html': ['hash', [None, {}]]}}
        with patch.object(wpt, 'manifest', return_value={'items': {'testharness': tests}}):
            self.assertEqual([t['test'] for t in wpt.select([source])], ['/' + u for u in urls])
            self.assertEqual([t['test'] for t in wpt.select([urls[1]])], ['/' + urls[1]])
            results = {'/' + u: {'status': 'OK', 'subtests': []} for u in urls}
            sources = {url: src for url, _, src in wpt.testharness_tests()}
            self.assertEqual(wpt.summarize(results, [source], sources), [(source, 2, 2, 0, 0)])


class FileImage(unittest.TestCase):
    @unittest.skipUnless(Path('/dev/full').exists(), 'needs /dev/full')
    def test_buffered_output_failure(self):
        subprocess.run(['make', 'build/host/mkfs', 'build/host/fs-image'], cwd=ROOT, check=True)
        with tempfile.TemporaryDirectory() as tmp:
            disk = Path(tmp) / 'data.img'
            disk.write_bytes(system_image.fresh_userdata())
            source = Path(tmp) / 'source'
            source.write_bytes(b'short output')
            tool = [ROOT / 'build/host/fs-image', disk, 'shell']
            subprocess.run([*tool, 'put', '/test', source], check=True)
            get = [*tool, 'get', '/test']
            self.assertEqual(subprocess.check_output(get), source.read_bytes())
            with open('/dev/full', 'wb') as full:
                result = subprocess.run(get, stdout=full, stderr=subprocess.PIPE)
            self.assertNotEqual(result.returncode, 0)
