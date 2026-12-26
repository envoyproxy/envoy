#!/usr/bin/env python3
"""Prepare an opt-in, hardened copy of Envoy's resolved Abseil module."""

import argparse
import pathlib
import re
import subprocess
import tempfile


def prepare(output: pathlib.Path) -> None:
    if output.exists() or output.is_symlink():
        raise FileExistsError(f'{output} already exists, choose a new directory')

    # Vendor leaves links in the output base pointing at the vendor directory.
    # Isolate those links so that deleting the staging area cannot break a build.
    with tempfile.TemporaryDirectory(dir=output.parent) as tmp:
        staging = pathlib.Path(tmp)
        vendor = staging / 'vendor'
        subprocess.run([
            'bazel', '--batch', f'--output_base={staging / "output"}', 'vendor',
            '--repo=@abseil-cpp', '--lockfile_mode=error', f'--vendor_dir={vendor}'
        ], check=True)
        repos = [
            p for p in vendor.iterdir()
            if not p.is_symlink() and (p / 'absl/base/options.h').is_file()
        ]
        if len(repos) != 1:
            raise ValueError('Expected exactly one vendored Abseil repository')
        header = repos[0] / 'absl/base/options.h'
        contents = header.read_bytes()
        option = re.compile(rb'^[ \t]*#[ \t]*define[ \t]+ABSL_OPTION_HARDENED\b.*$', re.MULTILINE)
        if option.findall(contents) != [b'#define ABSL_OPTION_HARDENED 0']:
            raise ValueError('Unexpected ABSL_OPTION_HARDENED definition in Abseil')

        # Replace the file even if the vendor implementation uses hard links.
        replacement = header.with_suffix('.tmp')
        replacement.write_bytes(option.sub(b'#define ABSL_OPTION_HARDENED 1', contents))
        replacement.replace(header)
        repos[0].rename(output)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('output', type=pathlib.Path, help='New directory outside the source tree')
    prepare(parser.parse_args().output.absolute())
