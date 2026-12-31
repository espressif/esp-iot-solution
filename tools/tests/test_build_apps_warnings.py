# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Apache-2.0

"""Host-only regressions for IDF v6.1/v6.2 partition warning handling in tools/build_apps.py."""

import importlib.util
from pathlib import Path
import re
import sys
import tempfile
import types
import unittest
from unittest import mock


BUILD_APPS = Path(__file__).resolve().parents[1] / 'build_apps.py'
SIMPLE_OTA_DIR = Path(__file__).resolve().parents[2] / 'examples' / 'ota' / 'simple_ota_example'


class FakeCMakeApp:
    LOG_ERROR_WARNING_REGEX = re.compile(r'(?:error|warning):', re.MULTILINE | re.IGNORECASE)
    IGNORE_WARNS_REGEXES = []

    def is_error_or_warning(self, line):
        if not self.LOG_ERROR_WARNING_REGEX.search(line):
            return False, False
        is_ignored = any(re.search(ignored, line) for ignored in self.IGNORE_WARNS_REGEXES)
        return True, is_ignored


def load_build_apps():
    pkg = types.ModuleType('idf_build_apps')
    pkg.__path__ = []
    pkg.build_apps = mock.Mock()
    pkg.find_apps = mock.Mock()
    pkg.setup_logging = mock.Mock()
    cmake = types.ModuleType('idf_build_apps.app')
    cmake.CMakeApp = FakeCMakeApp
    spec = importlib.util.spec_from_file_location('warnings_build_apps_under_test', BUILD_APPS)
    module = importlib.util.module_from_spec(spec)
    with mock.patch.dict(sys.modules, {'idf_build_apps': pkg, 'idf_build_apps.app': cmake}):
        spec.loader.exec_module(module)
    FakeCMakeApp.IGNORE_WARNS_REGEXES = [re.compile(p.strip()) for p in module.IGNORE_WARNINGS if p.strip()]
    return module


class BuildAppsWarningHandlingTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.build_apps = load_build_apps()

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.build_dir = self.root / 'build'
        self.build_dir.mkdir()
        self.sdkconfig = self.build_dir / 'sdkconfig'
        self.build_log = self.build_dir / 'build_log.txt'
        self.app = self.build_apps.CustomApp()
        self.app.app_dir = str(SIMPLE_OTA_DIR)
        self.app.work_dir = str(self.root)
        self.app.build_path = str(self.build_dir)
        self.app.build_log_path = str(self.build_log)

    def _write_diff_ota_files(self, log_text, *, enable_diff_ota=True):
        self.sdkconfig.write_text(
            'CONFIG_BOOTLOADER_DIFF_DDELTA=y\n' if enable_diff_ota else '# CONFIG_BOOTLOADER_DIFF_DDELTA is not set\n',
            encoding='utf-8',
        )
        self.build_log.write_text(log_text, encoding='utf-8')

    def test_ignores_diff_ota_staging_warning_for_idf61_and_idf62_casing(self):
        for header in (
            'Warning: 1/3 app partitions are too small for binary simple_ota.bin size 0x110000:',
            'WARNING: 1/3 app partitions are too small for binary simple_ota.bin size 0x100000:',
        ):
            with self.subTest(header=header):
                self._write_diff_ota_files(
                    f'{header}\n'
                    "  - Part 'ota_2' 0/18 @ 0x2e0000 size 0xa0000 (overflow 0x60000)\n"
                )
                self.assertEqual(self.app.is_error_or_warning(header), (True, True))

    def test_rejects_non_staging_or_multi_partition_overflow(self):
        cases = [
            (
                'WARNING: 1/3 app partitions are too small for binary simple_ota.bin size 0x170000:',
                "  - Part 'ota_1' 0/17 @ 0x180000 size 0x160000 (overflow 0x10000)\n",
                True,
                SIMPLE_OTA_DIR,
            ),
            (
                'WARNING: 1/3 app partitions are too small for binary simple_ota.bin size 0x170000:',
                "  - Part 'ota_2' 0/18 @ 0x2e0000 size 0xa0000 (overflow 0xd0000)\n"
                "  - Part 'ota_1' 0/17 @ 0x180000 size 0x160000 (overflow 0x10000)\n",
                True,
                SIMPLE_OTA_DIR,
            ),
            (
                'WARNING: 1/3 app partitions are too small for binary simple_ota.bin size 0x100000:',
                "  - Part 'ota_2' 0/18 @ 0x2e0000 size 0xa0000 (overflow 0x60000)\n",
                False,
                SIMPLE_OTA_DIR,
            ),
            (
                'WARNING: 1/3 app partitions are too small for binary simple_ota.bin size 0x100000:',
                "  - Part 'ota_2' 0/18 @ 0x2e0000 size 0xa0000 (overflow 0x60000)\n",
                True,
                self.root / 'other_example',
            ),
        ]
        for header, parts, diff_ota_enabled, app_dir in cases:
            with self.subTest(header=header, diff_ota_enabled=diff_ota_enabled, app_dir=app_dir):
                self.app.app_dir = str(app_dir)
                self._write_diff_ota_files(f'{header}\n{parts}', enable_diff_ota=diff_ota_enabled)
                self.assertEqual(self.app.is_error_or_warning(header), (True, False))

    def test_ignores_nearly_full_warning_for_idf61_and_idf62_casing(self):
        for line in (
            'Warning: The smallest app partition is nearly full (3% free space left)!',
            'WARNING: The smallest app partition is nearly full (3% free space left)!',
        ):
            with self.subTest(line=line):
                self.assertEqual(self.app.is_error_or_warning(line), (True, True))


if __name__ == '__main__':
    unittest.main()
