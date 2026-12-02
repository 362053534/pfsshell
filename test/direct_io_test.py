#!/usr/bin/env python3
"""Disposable-image integration checks for this fork's native client interfaces.

The only CLI input is the executable, never a device or preexisting image path.
"""
import hashlib
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile


def run(tool, script, *, environment=None):
    env = os.environ.copy()
    env.pop('APA_EXPORT_STREAM_V1', None)
    env.pop('APA_NATIVE_SESSION', None)
    env.update(environment or {})
    return subprocess.run([str(tool)], input=script, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, env=env, timeout=30)


def main():
    if len(sys.argv) != 2:
        raise SystemExit('Usage: python3 test/direct_io_test.py /path/to/pfsshell')
    tool = Path(sys.argv[1]).resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix='pfsshell-direct-io-') as directory:
        root = Path(directory)
        image = root / 'disposable.img'
        with image.open('wb') as stream:
            stream.truncate(1024**3)
        payload = bytes(range(256)) * 4096 + b'\x00\x1a\xff\r\n'
        source = root / 'source unicode.iso'
        empty = root / 'empty.iso'
        source.write_bytes(payload)
        empty.write_bytes(b'')
        remote = '游戏 空格.iso'
        script = (f'device "{image}"\ninitialize yes\nmkpart +Direct 128M PFS\n'
                  f'mount +Direct\nput "{source}" "{remote}"\n'
                  f'put "{empty}" "empty.iso"\numount\nexit\n').encode('utf-8')
        setup = run(tool, script)
        assert setup.returncode == 0, setup.stderr.decode('utf-8', errors='replace')

        def export(path, partition='+Direct'):
            request = f'{image}\n{partition}\n{path}\n'.encode('utf-8')
            return run(tool, request, environment={'APA_EXPORT_STREAM_V1': '1'})

        def image_digest():
            h = hashlib.sha256()
            with image.open("rb") as file:
                for block in iter(lambda: file.read(1024*1024), b""):
                    h.update(block)
            return h.digest()
        before = image_digest()
        result = export('/' + remote)
        assert result.returncode == 0, result.stderr.decode('utf-8', errors='replace')
        assert result.stdout[:8] == b'APASTR01', 'binary stdout polluted by banner/driver logs'
        size, = struct.unpack('<Q', result.stdout[8:16])
        assert size == len(payload) and len(result.stdout) == 16 + size
        assert hashlib.sha256(result.stdout[16:]).digest() == hashlib.sha256(payload).digest()
        assert b'hdd:' not in result.stdout[:16]
        print('PASS binary export: explicit remote put name, UTF-8, NUL/0x1A, exact length and SHA256')

        result = export('/empty.iso')
        assert result.returncode == 0 and result.stdout == b'APASTR01' + struct.pack('<Q', 0)
        print('PASS empty binary file')
        for path, partition in [('/missing.iso', '+Direct'), ('/', '+Direct'),
                                ('/../outside', '+Direct'), ('/x/..', '+Direct'),
                                ('/empty.iso', '../Direct')]:
            result = export(path, partition)
            assert result.returncode != 0, f'invalid request accepted: {partition}:{path}'
        malformed = run(tool, b'no newline', environment={'APA_EXPORT_STREAM_V1': '1'})
        assert malformed.returncode != 0
        assert image_digest() == before, 'read-only exports changed image bytes'
        print('PASS read-only export rejects directory, missing file, traversal and truncated request')

        token = 'native-direct-io-check'
        script = f'device "{image}"\nmount +Direct\napa_sync\nls -l\numount\n'.encode('utf-8')
        result = run(tool, script, environment={'APA_NATIVE_SESSION': token})
        assert result.returncode == 0
        prefix = f'__APA_NATIVE_SESSION_V1__{token}:'.encode()
        assert prefix + b'READY' in result.stdout
        codes = re.findall(re.escape(prefix) + rb'(-?[0-9]+)', result.stdout)
        assert codes == [b'0'] * 5, (codes, result.stderr)
        assert remote.encode('utf-8') in result.stdout
        print('PASS opt-in session: READY, five exact command results and apa_sync')

        result = run(tool, script)
        assert result.returncode == 0 and b'__APA_NATIVE_SESSION_V1__' not in result.stdout
        print('PASS legacy interactive mode remains unframed')
    print('5 checks, 0 failures; only disposable fixtures were used')


if __name__ == '__main__':
    main()
