#!/usr/bin/env python3
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Build the FCBL bootloader, optionally make a release file.

  python tools/build.py              # build/fcbl.bin (+ .elf, .map)
  python tools/build.py --release    # + release/fcbl-X.Y.Z.bin, release/SHA256SUMS.txt

Build only when the source changes; projects use the released binary
(tools/deploy.py copies it). The release version X.Y.Z is in the file VERSION;
the protocol number BL_VERSION in src/bl.c is what the binary reports. A
release refuses to overwrite an existing release/fcbl-X.Y.Z.bin with different
content: raise VERSION (and BL_VERSION when the protocol changes).

Needs arm-none-eabi-gcc (Arm GNU Toolchain) in PATH, or the xPack GCC installed
with the Arduino STM32 core (found automatically on Windows).
"""
import glob, hashlib, os, re, shutil, subprocess, sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MAX_SIZE = 10 * 1024 - 2048          # bootloader area 10 kB minus the reserve below the request page
CFLAGS = ['-mcpu=cortex-m0plus', '-mthumb', '-Os', '-g', '-Wall', '-Wextra', '-ffreestanding',
          '-fno-builtin', '-ffunction-sections', '-fdata-sections', '-nostdlib']


def gcc_bin():
    g = shutil.which('arm-none-eabi-gcc')
    if g:
        return os.path.dirname(g)
    la = os.environ.get('LOCALAPPDATA', '')
    cand = sorted(glob.glob(os.path.join(la, 'Arduino15', 'packages', 'STMicroelectronics', 'tools',
                                         'xpack-arm-none-eabi-gcc', '*', 'bin')), reverse=True)
    if cand:
        return cand[0]
    sys.exit('arm-none-eabi-gcc not found - install the Arm GNU Toolchain and add it to PATH')


def protocol():
    s = open(os.path.join(ROOT, 'src', 'bl.c'), encoding='utf-8').read()
    return int(re.search(r'#define BL_VERSION\s+(\d+)u?', s).group(1))


def version():
    v = open(os.path.join(ROOT, 'VERSION'), encoding='utf-8').read().strip()
    assert re.fullmatch(r'\d+\.\d+\.\d+', v), 'VERSION must be X.Y.Z'
    return v


def build():
    b = gcc_bin()
    out = os.path.join(ROOT, 'build')
    os.makedirs(out, exist_ok=True)
    elf = os.path.join(out, 'fcbl.elf')
    t = lambda n: os.path.join(b, 'arm-none-eabi-' + n)
    subprocess.run([t('gcc')] + CFLAGS + ['-T', os.path.join(ROOT, 'src', 'bl.ld'), '-Wl,--gc-sections',
                    '-Wl,-Map=' + os.path.join(out, 'fcbl.map'), '-o', elf,
                    os.path.join(ROOT, 'src', 'bl.c'), '-lgcc'], check=True)
    binf = os.path.join(out, 'fcbl.bin')
    subprocess.run([t('objcopy'), '-O', 'binary', elf, binf], check=True)
    subprocess.run([t('size'), elf], check=True)
    data = open(binf, 'rb').read()
    assert len(data) <= MAX_SIZE, 'bootloader too big'
    assert data[0x40:0x45] == b'FCBL' + bytes([protocol()]), 'info block not at 0x08000040'
    return data


def main():
    data = build()
    v = version()
    print('fcbl.bin %s (protocol %d), %d B, SHA256 %s' % (v, protocol(), len(data), hashlib.sha256(data).hexdigest()))
    if '--release' not in sys.argv:
        return
    rel = os.path.join(ROOT, 'release')
    os.makedirs(rel, exist_ok=True)
    name = 'fcbl-%s.bin' % v
    path = os.path.join(rel, name)
    if os.path.exists(path):
        if open(path, 'rb').read() == data:
            print('%s already released, identical' % name)
        else:
            sys.exit('%s exists with different content - raise VERSION' % name)
    else:
        open(path, 'wb').write(data)
        print('released %s' % path)
    with open(os.path.join(rel, 'SHA256SUMS.txt'), 'w', newline='\n') as s:
        for n in sorted(os.listdir(rel)):
            if n.endswith('.bin'):
                s.write('%s  %s\n' % (hashlib.sha256(open(os.path.join(rel, n), 'rb').read()).hexdigest(), n))


if __name__ == '__main__':
    main()
