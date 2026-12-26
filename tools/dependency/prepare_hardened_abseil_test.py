"""Tests for the opt-in Abseil configuration."""

import pathlib
import subprocess
import tempfile
import unittest
from unittest import mock

from tools.dependency import prepare_hardened_abseil

DEFAULT = b'#define ABSL_OPTION_HARDENED 0\n'


class PrepareTest(unittest.TestCase):

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = pathlib.Path(tmp.name)
        self.output = self.root / 'configured copy'
        self.source = self.root / 'options.h'
        self.source.write_bytes(b'// keep this\n' + DEFAULT)
        patch = mock.patch.object(subprocess, 'run', side_effect=self.vendor)
        self.run_bazel = patch.start()
        self.addCleanup(patch.stop)

    def vendor(self, command, check):
        self.assertTrue(check)
        self.assertEqual(command[:2], ['bazel', '--batch'])
        self.assertEqual(command[3:6], ['vendor', '--repo=@abseil-cpp', '--lockfile_mode=error'])
        output_base = pathlib.Path(command[2].removeprefix('--output_base='))
        vendor = pathlib.Path(command[-1].removeprefix('--vendor_dir='))
        self.assertEqual(output_base.parent, vendor.parent)
        self.assertNotEqual(output_base, vendor)
        root = vendor / 'abseil-cpp+'
        header = root / 'absl/base/options.h'
        header.parent.mkdir(parents=True)
        header.hardlink_to(self.source)
        (root / 'MODULE.bazel').touch()

    def test_preserves_shared_file_and_module(self):
        prepare_hardened_abseil.prepare(self.output)
        header = self.output / 'absl/base/options.h'
        self.assertEqual(header.read_bytes(), b'// keep this\n#define ABSL_OPTION_HARDENED 1\n')
        self.assertEqual(self.source.read_bytes(), b'// keep this\n' + DEFAULT)
        self.assertTrue((self.output / 'MODULE.bazel').is_file())

    def test_missing_or_multiple_repositories(self):
        for count in (0, 2):

            def vendor(command, check):
                root = pathlib.Path(command[-1].removeprefix('--vendor_dir='))
                root.mkdir()
                for index in range(count):
                    folder = root / str(index) / 'absl/base'
                    folder.mkdir(parents=True)
                    (folder / 'options.h').write_bytes(DEFAULT)

            with self.subTest(count=count):
                self.run_bazel.side_effect = vendor
                with self.assertRaises(ValueError):
                    prepare_hardened_abseil.prepare(self.output)
                self.assertFalse(self.output.exists())

    def test_unknown_layout_is_not_published(self):
        for header in (b'', DEFAULT * 2, b'#define ABSL_OPTION_HARDENED 2\n'):
            with self.subTest(header=header):
                self.source.write_bytes(header)
                with self.assertRaises(ValueError):
                    prepare_hardened_abseil.prepare(self.output)
                self.assertFalse(self.output.exists())

    def test_refuses_existing_directory(self):
        self.output.mkdir()
        with self.assertRaises(FileExistsError):
            prepare_hardened_abseil.prepare(self.output)
        self.run_bazel.assert_not_called()

    def test_refuses_dangling_symlink(self):
        target = self.root / 'missing'
        self.output.symlink_to(target)
        with self.assertRaises(FileExistsError):
            prepare_hardened_abseil.prepare(self.output)
        self.assertEqual(self.output.readlink(), target)
        self.run_bazel.assert_not_called()

    def test_propagates_vendor_failure(self):
        self.run_bazel.side_effect = subprocess.CalledProcessError(1, 'bazel')
        with self.assertRaises(subprocess.CalledProcessError):
            prepare_hardened_abseil.prepare(self.output)
        self.assertFalse(self.output.exists())


if __name__ == '__main__':
    unittest.main()
