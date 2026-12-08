#!/usr/bin/env python3
"""Package the two complete v0.1.5 builds without including stale extra files."""
from pathlib import Path
import zipfile
import struct
import zlib
import re

ROOT = Path(__file__).resolve().parent
VERSION = '0.1.5'
FILES = ('dvplogger.bin', 'bootloader.bin', 'partition-table.bin',
         'subcpu/app0.bin', 'subcpu/bootload.bin', 'subcpu/partitio.bin',
         'subcpu/spiffs.bin', 'CRC32SUMS.txt')


def check_app(data, expected_project, path):
    # ESP-IDF app descriptor at image header + first segment header.
    if len(data) < 112 or data[0] != 0xE9 or struct.unpack_from('<I', data, 32)[0] != 0xABCD5432:
        raise ValueError(f'{path}: missing ESP-IDF app descriptor')
    version = data[48:80].split(b'\0', 1)[0].decode('ascii')
    project = data[80:112].split(b'\0', 1)[0].decode('ascii')
    if (version, project) != (VERSION, expected_project):
        raise ValueError(f'{path}: unexpected version/project: {version}/{project}')


def main():
    for project in ('dvplogger', 'dvplogger_ext'):
        cmake = (ROOT / project / 'CMakeLists.txt').read_text()
        if not re.search(r'set\(PROJECT_VER\s+"' + re.escape(VERSION) + r'"\)', cmake):
            raise ValueError(f'{project}: release version mismatch')
    entries = {}
    for model, hw in (('mini', 1), ('Wide', 3)):
        base = ROOT / 'binaries' / model
        data = {name: (base / name).read_bytes() for name in FILES}
        if any(not d for d in data.values()):
            raise ValueError(f'{model}: empty release file')
        check_app(data['dvplogger.bin'], f'dvplogger-hw{hw}', base / 'dvplogger.bin')
        check_app(data['subcpu/app0.bin'], 'jk1dvplog_ext', base / 'subcpu/app0.bin')
        manifest = {}
        for line in data['CRC32SUMS.txt'].decode('utf-8').splitlines():
            if line and not line.startswith('#'):
                name, size, crc = line.split('\t')
                manifest[name] = (int(size), int(crc, 16))
        for name in FILES[:-1]:
            if manifest.get(name) != (len(data[name]), zlib.crc32(data[name]) & 0xffffffff):
                raise ValueError(f'{model}/{name}: CRC32 manifest mismatch')
        for name, content in data.items():
            entries[f'binaries/{model}/{name}'] = content
    target = ROOT / 'binaries.zip'
    temp = ROOT / 'binaries.zip.tmp'
    try:
        with zipfile.ZipFile(temp, 'w', compression=zipfile.ZIP_DEFLATED) as z:
            for name, data in entries.items():
                z.writestr(name, data)
        with zipfile.ZipFile(temp) as z:
            if z.testzip() is not None:
                raise ValueError('ZIP CRC check failed')
        temp.replace(target)
    finally:
        if temp.exists():
            temp.unlink()
    print(f'Created {target} ({VERSION}, {len(entries)} files)')


if __name__ == '__main__':
    main()
