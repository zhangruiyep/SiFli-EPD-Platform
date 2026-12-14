"""Host unit tests for single-source versioning, release bundling, and release notes."""

import json
import os
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock
from zipfile import ZipFile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.dont_write_bytecode = True
sys.path.insert(0, str(ROOT / 'tools'))

import build_release
import render_release_notes
import version_info


class VersionInfoTests(unittest.TestCase):
    def test_repo_version_file_is_valid_semver(self):
        version_file = ROOT / 'VERSION'
        self.assertTrue(version_file.is_file(), 'Repo root VERSION file must exist')
        raw = version_file.read_text(encoding='utf-8').splitlines()[0].strip()
        info = version_info.parse_semver(raw)
        self.assertEqual(info['version'], raw)
        self.assertEqual(info['tag'], f'v{raw}')
        self.assertGreater(info['version_code'], 20502)

    def test_monotonic_version_code_ordering(self):
        ordered = [
            '0.6.0-alpha.1',
            '0.6.0-alpha.2',
            '0.6.0-beta.1',
            '0.6.0-beta.29',
            '0.6.0-rc.1',
            '0.6.0-rc.2',
            '0.6.0-rc.39',
            '0.6.0',
            '0.6.1-alpha.1',
            '0.6.1',
            '0.7.0-rc.1',
            '1.0.0-alpha.1',
            '1.0.0',
        ]
        codes = [version_info.parse_semver(v)['version_code'] for v in ordered]
        self.assertEqual(codes, sorted(codes))
        self.assertEqual(len(codes), len(set(codes)))

        rc1 = version_info.parse_semver('v0.6.0-rc.1')
        self.assertEqual(rc1['version'], '0.6.0-rc.1')
        self.assertEqual(rc1['tag'], 'v0.6.0-rc.1')
        self.assertEqual(rc1['version_code'], 60060)
        self.assertTrue(rc1['is_prerelease'])

        stable = version_info.parse_semver('v0.6.0')
        self.assertEqual(stable['version'], '0.6.0')
        self.assertEqual(stable['version_code'], 60099)
        self.assertFalse(stable['is_prerelease'])

    def test_rejects_invalid_versions(self):
        for bad in ('', '0.6', 'v0.6.0-rc.0', 'v0.6.0-rc.40', 'v0.6.0-beta.30',
                    'v0.100.0', 'v0.6.100', 'v0.6.0-dev.1', 'foo'):
            with self.assertRaises(ValueError, msg=f'Should reject {bad!r}'):
                version_info.parse_semver(bad)

    def test_release_board_slug_strips_hcpu_only(self):
        self.assertEqual(
            version_info.release_board_slug('sf32lb57-epd-gyd7n6_hcpu'),
            'sf32lb57-epd-gyd7n6',
        )
        self.assertEqual(
            version_info.release_board_slug('sf32lb57-epd-gyd7n6'),
            'sf32lb57-epd-gyd7n6',
        )

    def test_resolve_version_priority(self):
        with tempfile.TemporaryDirectory(prefix='epd-ver-') as tmp:
            repo = Path(tmp)
            (repo / 'VERSION').write_text('0.6.0-rc.1\n', encoding='utf-8')
            # 1. Fallback to VERSION when not a git tag
            env_clean = {'PATH': os.environ.get('PATH', '')}
            info = version_info.resolve_version(repo, git_env=env_clean)
            self.assertEqual(info['version'], '0.6.0-rc.1')
            self.assertFalse(info['is_release_tag'])
            self.assertEqual(info['source'], 'VERSION')

            # 2. GITHUB_REF_TYPE=tag + GITHUB_REF_NAME promotes to release tag
            env_ci = dict(env_clean, GITHUB_REF_TYPE='tag', GITHUB_REF_NAME='v0.6.0-rc.2')
            info_ci = version_info.resolve_version(repo, git_env=env_ci)
            self.assertEqual(info_ci['version'], '0.6.0-rc.2')
            self.assertTrue(info_ci['is_release_tag'])
            self.assertEqual(info_ci['source'], 'override')

            # 3. Explicit override wins over CI env and VERSION
            info_ov = version_info.resolve_version(repo, override='v0.6.0', git_env=env_ci)
            self.assertEqual(info_ov['version'], '0.6.0')
            self.assertEqual(info_ov['version_code'], 60099)
            self.assertTrue(info_ov['is_release_tag'])


class ReleaseBundlerTests(unittest.TestCase):
    def _create_mock_firmware(self, fw_dir: Path, version: str = '0.6.0-rc.1'):
        board = 'sf32lb57-epd-gyd7n6_hcpu'
        for rel in (
            'ftab/ftab.bin',
            'bootloader/bootloader.bin',
            'main.bin/ER_IROM1.bin',
            'main.bin/ER_IROM2.bin',
            'acpu/acpu.bin',
            'dfu/dfu.bin',
            'fs_root.bin',
            'waveform/epd_waveform.bin',
            'main.elf',
            'main.map',
            'acpu/acpu.elf',
            'dfu/dfu.elf',
            'app-resources/books/books.so',
        ):
            p = fw_dir / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_bytes(f'mock:{rel}'.encode('utf-8'))

        profile = {
            'profile_format': 1,
            'board': board,
            'build_id': 'a1b2c3d4' * 8,
            'platform_commit': '1234567890abcdef' * 2,
            'sdk_commit': 'fedcba0987654321' * 2,
            'version': version,
            'version_code': version_info.parse_semver(version)['version_code'],
            'is_release_tag': True,
        }
        (fw_dir / 'app-profile.json').write_text(json.dumps(profile), encoding='utf-8')
        (fw_dir / 'epd_app_profile.h').write_text('#define EPD_FW_VERSION "0.6.0-rc.1"\n', encoding='utf-8')

        sftool_cfg = {
            'chip': 'SF32LB57',
            'write_flash': {
                'verify': False,
                'files': [
                    {'path': 'ftab/ftab.bin', 'address': '0x12000000'},
                    {'path': 'bootloader/bootloader.bin', 'address': '0x12010000'},
                    {'path': 'main.bin/ER_IROM1.bin', 'address': '0x12020000'},
                    {'path': 'main.bin/ER_IROM2.bin', 'address': '0x12320000'},
                    {'path': 'acpu/acpu.bin', 'address': '0x12820000'},
                    {'path': 'dfu/dfu.bin', 'address': '0x12920000'},
                    {'path': 'fs_root.bin', 'address': '0x129a0000'},
                    {'path': '../src/boards/epd_e0470a03_57x/waveform/epd_waveform.bin', 'address': '0x12e00000'},
                ],
            },
        }
        (fw_dir / 'sftool_param.json').write_text(json.dumps(sftool_cfg), encoding='utf-8')

    def test_bundle_release_outputs_exact_public_assets_and_isolated_symbols(self):
        with tempfile.TemporaryDirectory(prefix='epd-rel-test-') as tmp:
            root = Path(tmp)
            fw_dir = root / 'build_sf32lb57-epd-gyd7n6_hcpu'
            pub_dir = root / 'public'
            sym_dir = root / 'symbols'
            self._create_mock_firmware(fw_dir, version='0.6.0-rc.1')

            def fake_build_sdk(firmware_dir, output_zip=None, output_dir=None, nm=None):
                output_zip = Path(output_zip)
                output_zip.parent.mkdir(parents=True, exist_ok=True)
                with ZipFile(output_zip, 'w') as zf:
                    zf.writestr('sdk-manifest.json', '{"version": "0.6.0-rc.1"}\n')
                return {
                    'zip': str(output_zip),
                    'zip_sha256': build_release.sha256_file(output_zip),
                }

            with mock.patch.object(build_release, 'build_sdk', side_effect=fake_build_sdk):
                manifest = build_release.bundle_release(
                    fw_dir, pub_dir, version='v0.6.0-rc.1', symbols_dir=sym_dir)

            # Exact 4 public assets, no _hcpu suffix, no debug symbols leaked
            public_names = sorted(p.name for p in pub_dir.iterdir())
            self.assertEqual(public_names, [
                'SHA256SUMS.txt',
                'epd-app-sdk-sf32lb57-epd-gyd7n6-v0.6.0-rc.1.zip',
                'epd-firmware-sf32lb57-epd-gyd7n6-v0.6.0-rc.1.zip',
                'release-manifest.json',
            ])
            self.assertEqual(manifest['version'], '0.6.0-rc.1')
            self.assertEqual(manifest['tag'], 'v0.6.0-rc.1')
            self.assertEqual(manifest['version_code'], 60060)
            self.assertTrue(manifest['is_prerelease'])
            self.assertEqual(manifest['board'], 'sf32lb57-epd-gyd7n6_hcpu')
            self.assertEqual(manifest['board_slug'], 'sf32lb57-epd-gyd7n6')
            self.assertTrue(manifest['has_factory_fs_image'])

            # Written release-manifest.json must NOT contain private _symbols_archive
            disk_manifest = json.loads((pub_dir / 'release-manifest.json').read_text(encoding='utf-8'))
            self.assertNotIn('_symbols_archive', disk_manifest)

            # Verify SHA256SUMS.txt matches every public file
            sums_text = (pub_dir / 'SHA256SUMS.txt').read_text(encoding='utf-8')
            sums_lines = [line for line in sums_text.splitlines() if line.strip()]
            self.assertEqual(len(sums_lines), 3)
            for line in sums_lines:
                digest, fname = line.split('  ', 1)
                self.assertEqual(digest, build_release.sha256_file(pub_dir / fname))

            # Verify firmware ZIP contents & sftool configs
            fw_zip = pub_dir / 'epd-firmware-sf32lb57-epd-gyd7n6-v0.6.0-rc.1.zip'
            with ZipFile(fw_zip, 'r') as zf:
                names = set(zf.namelist())
                self.assertIn('sftool_param.json', names)
                self.assertIn('sftool_param_preserve_data.json', names)
                self.assertIn('fs_root.bin', names)
                self.assertIn('waveform/epd_waveform.bin', names)
                self.assertNotIn('main.elf', names)
                full_cfg = json.loads(zf.read('sftool_param.json').decode('utf-8'))
                pres_cfg = json.loads(zf.read('sftool_param_preserve_data.json').decode('utf-8'))
                self.assertTrue(full_cfg['write_flash']['verify'])
                self.assertTrue(any('fs_root' in f['path'] for f in full_cfg['write_flash']['files']))
                self.assertFalse(any('fs_root' in f['path'] for f in pres_cfg['write_flash']['files']))

            # Verify private debug symbols ZIP in symbols_dir
            sym_names = sorted(p.name for p in sym_dir.iterdir())
            self.assertEqual(sym_names, ['epd-debug-symbols-sf32lb57-epd-gyd7n6-v0.6.0-rc.1.zip'])
            with ZipFile(sym_dir / sym_names[0], 'r') as zf:
                sfiles = set(zf.namelist())
                self.assertIn('main.elf', sfiles)
                self.assertIn('main.map', sfiles)
                self.assertIn('acpu/acpu.elf', sfiles)
                self.assertIn('dfu/dfu.elf', sfiles)
                self.assertIn('app-resources/books/books.so', sfiles)

            # Verify release notes renderer
            notes = render_release_notes.render_notes(disk_manifest, sums_text)
            self.assertIn('epd-firmware-sf32lb57-epd-gyd7n6-v0.6.0-rc.1.zip', notes)
            self.assertIn('epd-app-sdk-sf32lb57-epd-gyd7n6-v0.6.0-rc.1.zip', notes)
            self.assertIn('sftool_param.json', notes)
            self.assertIn('0.6.0-rc.1', notes)
            self.assertNotIn('开源离线构建', notes)
            self.assertNotIn('本地 TF 卡升级', notes)
            self.assertNotIn('epd-dfu-', notes)
            self.assertNotIn('epd-apps-', notes)

            # Version mismatch between --version and app-profile.json must fail fast
            with mock.patch.object(build_release, 'build_sdk', side_effect=fake_build_sdk):
                with self.assertRaises(ValueError):
                    build_release.bundle_release(fw_dir, pub_dir, version='v0.6.0')


if __name__ == '__main__':
    suite = unittest.defaultTestLoader.loadTestsFromModule(sys.modules[__name__])
    result = unittest.TextTestRunner(verbosity=2).run(suite)
    raise SystemExit(0 if result.wasSuccessful() else 1)
