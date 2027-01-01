#!/usr/bin/env python3
"""Runs Linux programs on Minimal-OS in QEMU (docs/linux-programs.md).

  tools/debug/ci_linux.py           tests/linux/lxtest.c with 1 and with 4 CPUs
  tools/debug/ci_linux.py --java    also compiles and runs tests/linux/JTest.java
  tools/debug/ci_linux.py --no-build   takes dist/x86_64/kernel.bin as it is

The Linux C library and Java come from tools/java/build.sh, which downloads them
once. Needs gcc, qemu-system-x86_64 and grub-mkrescue. The serial logs are in
build/ci_linux/. Exit status 0 when everything passed.
"""
import argparse
import concurrent.futures
import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import time

TOP = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
OUT = os.path.join(TOP, 'build', 'ci_linux')
GRUB = '''set timeout=0
insmod all_video
set gfxpayload=1024x768x32
menuentry "test" {
  multiboot2 /boot/kernel.bin ramfs=%d nobootanim
  module2 /boot/mostools.mpkg mostools
}
'''


def image(name, files, ramfs_mb):
    """An ISO with the kernel and a drive that holds `files` (place: source)."""
    root, iso = os.path.join(OUT, name + '.drive'), os.path.join(OUT, name + '.tree')
    for place, source in files.items():
        to = os.path.join(root, place)
        if os.path.isdir(source):
            shutil.copytree(source, to, dirs_exist_ok=True)
        else:
            os.makedirs(os.path.dirname(to), exist_ok=True)
            shutil.copy2(source, to)
    os.makedirs(os.path.join(iso, 'boot', 'grub'), exist_ok=True)
    shutil.copy2(os.path.join(TOP, 'dist', 'x86_64', 'kernel.bin'), os.path.join(iso, 'boot'))
    with open(os.path.join(iso, 'boot', 'grub', 'grub.cfg'), 'w') as f:
        f.write(GRUB % ramfs_mb)
    subprocess.run([sys.executable, os.path.join(TOP, 'tools', 'mkpkg', 'mkpkg.py'), root,
                    os.path.join(iso, 'boot', 'mostools.mpkg'), '--store'], check=True, stdout=subprocess.DEVNULL)
    out = os.path.join(OUT, name + '.iso')
    subprocess.run(['grub-mkrescue', '-o', out, iso], check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return out


def run(label, iso, cpus, memory, commands, verdict, seconds):
    """Boots `iso`, types `commands` on the serial line and waits for `verdict`."""
    began = time.time()
    with tempfile.TemporaryDirectory() as tmp, open(os.path.join(OUT, label + '.log'), 'wb') as log:
        path = os.path.join(tmp, 'serial')
        accel = ['-accel', 'kvm', '-cpu', 'host'] if os.access('/dev/kvm', os.W_OK) else ['-cpu', 'max']
        vm = subprocess.Popen(['qemu-system-x86_64', *accel, '-smp', str(cpus), '-m', memory, '-cdrom', iso,
                               '-boot', 'd', '-display', 'none', '-monitor', 'none', '-no-reboot',
                               '-serial', 'unix:%s,server=on,wait=on' % path],
                              stdin=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        line, seen = None, b''
        try:
            while line is None:
                try:
                    line = socket.socket(socket.AF_UNIX)
                    line.connect(path)
                except OSError:
                    line = None
                    if vm.poll() is not None or time.time() - began > 20:
                        return label, False, 'QEMU did not start', 0
                    time.sleep(0.1)
            line.settimeout(0.2)

            def wait(pattern, limit, start):
                nonlocal seen
                end = time.time() + limit
                while time.time() < end:
                    if re.search(pattern, seen[start:]):
                        return True
                    try:
                        part = line.recv(65536)
                    except socket.timeout:
                        continue
                    if not part:
                        return False
                    seen += part
                    log.write(part)
                return False

            if not wait(rb'TERMINAL READY|skipping terminal UI', 120, 0):
                return label, False, 'the terminal did not start', time.time() - began
            time.sleep(3)
            for command in commands:
                at = len(seen)
                for c in command.encode():
                    line.send(bytes([c]))
                    time.sleep(0.01)
                line.send(b'\r')
                # The program itself ends after its threads ("#thread").
                if not wait(rb'Exiting process: 0:/[^\n#]*\n', seconds, at):
                    return label, False, 'no end of "%s"' % command, time.time() - began
            at = max(0, len(seen) - 1)
            wait(verdict, 5, 0)
            text = seen.decode('latin1')
            bad = [l.strip() for l in text.split('\n') if 'FAIL' in l]
            good = re.search(verdict, seen) is not None and not bad
            return label, good, '; '.join(bad[:5]) if bad else ('' if good else 'no verdict'), time.time() - began
        finally:
            if line:
                line.close()
            vm.kill()
            vm.wait()


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--java', action='store_true')
    p.add_argument('--no-build', action='store_true')
    a = p.parse_args()
    os.makedirs(OUT, exist_ok=True)
    if not a.no_build:
        subprocess.run(['make', '-C', TOP, 'TOOLS=0', 'build-x86_64'], check=True, stdout=subprocess.DEVNULL)
    java = subprocess.run([os.path.join(TOP, 'tools', 'java', 'build.sh')], check=True,
                          stdout=subprocess.PIPE, text=True).stdout.split()[-1]
    program = os.path.join(OUT, 'lxtest')
    subprocess.run(['gcc', '-O1', '-Wall', '-pthread', '-o', program,
                    os.path.join(TOP, 'tests', 'linux', 'lxtest.c')], check=True)
    base = {'linux': os.path.join(java, 'linux'), 't/lxtest': program}
    small = image('small', base, 128)
    jobs = [('lxtest-%dcpu' % n, small, n, '1024M', ['run 0:/t/lxtest'] * 3, rb'LXTEST PASS', 60) for n in (1, 4)]
    with concurrent.futures.ThreadPoolExecutor(2) as pool:
        results = list(pool.map(lambda j: run(*j), jobs))
    if a.java:
        big = image('java', {**base, 'java': os.path.join(java, 'java'),
                             't/JTest.java': os.path.join(TOP, 'tests', 'linux', 'JTest.java')}, 700)
        results.append(run('java-4cpu', big, 4, '3000M',
                           ['run 0:/java/bin/javac -d 0:/t/c 0:/t/JTest.java', 'run 0:/java/bin/java -cp 0:/t/c JTest'],
                           rb'JTEST PASS', 150))
    for label, good, why, took in results:
        print('%-14s %s  %.0f s  %s' % (label, 'PASS' if good else 'FAIL', took, why))
    sys.exit(0 if all(r[1] for r in results) else 1)


if __name__ == '__main__':
    main()
