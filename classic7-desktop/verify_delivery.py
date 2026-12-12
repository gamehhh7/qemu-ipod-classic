"""Read-only R142 check. Does not boot the guest or access storage, USB or firmware."""
from pathlib import Path, PurePosixPath
import hashlib
import re
import sys

ROOT = Path(__file__).resolve().parent
FOLDER = ROOT / 'acceptance' / 'recovery-20261212'
RUNTIME = {
    'bin/iPodClassic7.exe', 'engine/qemu-system-arm-classic7.exe',
    'engine/avcodec-63.dll', 'engine/avutil-61.dll', 'engine/swresample-7.dll',
}

def verify():
    manifest = FOLDER / 'SHA256SUMS'
    if not manifest.is_file():
        print('Missing local release manifest. For a source checkout, run build_engine.py with --ffmpeg-prefix.')
        return 2
    checked = set()
    errors = []
    for line in manifest.read_text(encoding='utf-8').splitlines():
        m = re.fullmatch(r'([a-f0-9]{64})  ([a-zA-Z0-9_./-]+)', line)
        if not m:
            raise ValueError('Malformed checksum manifest')
        want, name = m.groups()
        rel = PurePosixPath(name)
        file = ROOT / rel
        if (not rel.parts or rel.is_absolute() or '..' in rel.parts or name in checked
                or name != rel.as_posix() or rel.parts[0] not in {
                    'acceptance', 'bin', 'engine', 'src', 'Classic7.cs', 'CHANGELOG.md',
                    'build_engine.py', 'verify_delivery.py', 'R141-20261212.md', 'R142-20261213.md',
                    'README.md', 'CONTINUE-HERE.md', 'WORK-STATE.json'
                } or not file.resolve().is_relative_to(ROOT)):
            raise ValueError('Invalid package path')
        checked.add(name)
        if not file.is_file():
            errors.append('Missing ' + name)
            continue
        hasher = hashlib.sha256()
        with file.open('rb') as stream:
            for block in iter(lambda: stream.read(1024*1024), b''):
                hasher.update(block)
        if hasher.hexdigest() != want:
            errors.append('Changed ' + name)
    for name in sorted(RUNTIME - checked):
        errors.append('Missing runtime entry ' + name)
    if errors:
        print('\n'.join(errors))
        return 1
    print('R142 OK: %d files, including the launcher, native core and 3 decoder DLLs.' % len(checked))
    return 0

if __name__ == '__main__':
    sys.exit(verify())
