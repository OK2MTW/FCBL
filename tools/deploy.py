#!/usr/bin/env python3
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Copy the latest released bootloader into projects that use it.

  python tools/deploy.py C:/Dev/CRSF-PWM-Stabilizer C:/Dev/MyFlightControler/iomodule

For each project: writes <project>/bootloader/fcbl-X.Y.Z.bin, removes older
fcbl-*.bin there and writes <project>/bootloader/README.md (version, size,
SHA256, where the source is). The project's own build script then only reads
the binary - it never compiles the bootloader.
"""
import glob, hashlib, os, re, sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SOURCE_URL = 'https://github.com/OK2MTW/FCBL'

README = """# Bootloader FCBL {v} (binary only)

This folder holds only the released binary of the **FCBL** bootloader. It is
not built here. Source, specification and releases live in the FCBL project:
{url} (local copy `C:\\Dev\\FCBL`): `src/bl.c`, `SPEC.md`, `release/`.

| File | Version | Size | SHA256 |
| --- | --- | --- | --- |
| `{name}` | {v} (protocol {proto}) | {size} B | `{sha}` |

The binary goes to flash address `0x08000000` (the build script of this
project puts it in front of the firmware in the `-stlink` image).

Release: {url}/releases/tag/v{v}

To change the bootloader: edit it in the FCBL project, raise `VERSION`,
`python tools/build.py --release` there, then
`python tools/deploy.py <this project>` - never edit or rebuild it here.

License: PolyForm Noncommercial 1.0.0 (see the FCBL project).
"""


def semver(p):
    m = re.search(r'fcbl-(\d+)\.(\d+)\.(\d+)\.bin$', p)
    return tuple(int(x) for x in m.groups()) if m else (-1, -1, -1)


def latest():
    rel = sorted(glob.glob(os.path.join(ROOT, 'release', 'fcbl-*.bin')), key=semver)
    if not rel or semver(rel[-1])[0] < 0:
        sys.exit('no release in release/ - run tools/build.py --release first')
    return rel[-1], '%d.%d.%d' % semver(rel[-1])


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    src, v = latest()
    data = open(src, 'rb').read()
    name = os.path.basename(src)
    sha = hashlib.sha256(data).hexdigest()
    for proj in sys.argv[1:]:
        d = os.path.join(proj, 'bootloader')
        os.makedirs(d, exist_ok=True)
        for old in glob.glob(os.path.join(d, 'fcbl-*.bin')):
            if os.path.basename(old) != name:
                os.remove(old)
        open(os.path.join(d, name), 'wb').write(data)
        with open(os.path.join(d, 'README.md'), 'w', encoding='utf-8', newline='\n') as f:
            f.write(README.format(v=v, proto=data[0x44], url=SOURCE_URL, name=name, size=len(data), sha=sha))
        print('%s -> %s' % (name, d))


if __name__ == '__main__':
    main()
