#!/usr/bin/env python3
"""Runs Linux programs on Minimal-OS in QEMU (docs/linux-programs.md).

  tools/debug/ci_linux.py           tests/linux/lxtest.c, glcube.c (a window with OpenGL)
                                    and sndtest.c (sound), with 1 and with 4 CPUs
  tools/debug/ci_linux.py --java    also compiles and runs tests/linux/JTest.java, and
                                    GlTest.java and AlTest.java: a window and sound
                                    with LWJGL, as Java games use it
  tools/debug/ci_linux.py --no-build   takes dist/x86_64/kernel.bin as it is

The Linux C library and Java come from tools/java/build.sh, which downloads them
once; LWJGL comes from Maven Central, once. Needs gcc, qemu-system-x86_64 and grub-mkrescue. The serial logs are in
build/ci_linux/. Exit status 0 when everything passed.
"""
import argparse
import array
import concurrent.futures
import hashlib
import math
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


LWJGL = {      # version 3.3.6, by its authors' builds on Maven Central
    'lwjgl/lwjgl-3.3.6.jar': 'b00e2781b74cc829db9d39fb68746b25bb7b94ce61d46293457dbccddabd999c',
    'lwjgl/lwjgl-3.3.6-natives-linux.jar': '2f0e65d6985d602c0e5e5aab6576db113a9a378a36f8144ec93b77a4fde5876c',
    'lwjgl-glfw/lwjgl-glfw-3.3.6.jar': 'b29c938ecc4997ce256a831aeca2033dab9829b5c21e72ebeb64aecd9e08450c',
    'lwjgl-glfw/lwjgl-glfw-3.3.6-natives-linux.jar': 'a1b60014597bc0e45bf39089f4d838c3aa87fd668f6fe4e7326aa314d2ec87c0',
    'lwjgl-opengl/lwjgl-opengl-3.3.6.jar': 'bb0430e0a5fd7b7b5770ae517960b2ea9887bb08d04f3a0cb1aae145332e1310',
    'lwjgl-opengl/lwjgl-opengl-3.3.6-natives-linux.jar': '8c0b5c081a7872a3cdb02b6448921da5ae5c23ab49656f299edc7a09b7e99b74',
    'lwjgl-openal/lwjgl-openal-3.3.6.jar': '5d8669ee52325080f500cf0060785a13135a10c602286cefc8ba285805fa8468',
    'lwjgl-openal/lwjgl-openal-3.3.6-natives-linux.jar': 'd30c407c1182f507c70ad12e21bac98189c767bf5c7a592dbfaa4f11d139545c',
}


def lwjgl():
    """The LWJGL files, downloaded once: {name: path}."""
    cache = os.path.expanduser('~/.cache/minimal-os/lwjgl')
    os.makedirs(cache, exist_ok=True)
    files = {}
    for path, want in LWJGL.items():
        module, name = path.split('/')
        files[name] = at = os.path.join(cache, name)
        if not os.path.exists(at):
            subprocess.run(['curl', '-fsSL', '--retry', '5', '-o', at + '.part',
                            'https://repo1.maven.org/maven2/org/lwjgl/%s/3.3.6/%s' % (module, name)], check=True)
            os.replace(at + '.part', at)
        with open(at, 'rb') as f:
            if hashlib.sha256(f.read()).hexdigest() != want:
                sys.exit('%s is not what it should be. Delete it and try again.' % at)
    return files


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


def drive(files, mb):
    """A second drive, made by tools/mkdisk, for tests/linux/drvtest.c."""
    top, out = os.path.join(OUT, 'game'), os.path.join(OUT, 'game.img')
    town = os.path.join(top, 'media', 'maps', 'Some Town, KY')
    shutil.rmtree(top, ignore_errors=True)
    os.makedirs(town)
    for n in range(files):
        with open(os.path.join(town, 'lot_%d.bin' % n), 'w') as f:
            f.write(str(n))
    with open(os.path.join(top, 'large.bin'), 'wb') as f:
        for n in range(mb):
            f.write(array.array('Q', range(n << 17, (n + 1) << 17)).tobytes())
    subprocess.run([sys.executable, os.path.join(TOP, 'tools', 'mkdisk', 'mkdisk.py'), top, out, '--free', '100M'],
                   check=True, stdout=subprocess.DEVNULL)
    shutil.rmtree(top)
    return out


def listen(path, tones):
    """What is wrong with the sound in the WAV file `path` (16-bit stereo): each of `tones`
    (Hz) has to be in it for about a second without a gap, and nothing else."""
    with open(path, 'rb') as f:
        data = f.read()
    rate, left = int.from_bytes(data[24:28], 'little'), array.array('h')
    left.frombytes(data[44:44 + (len(data) - 44) // 4 * 4])
    left = left[::2]
    step, heard, strange = rate // 20, {t: 0 for t in tones}, 0       # 50 ms at a time
    for at in range(0, len(left) - step, step):
        part = left[at:at + step]
        power = sum(v * v for v in part) / step
        if power < 1000:
            continue
        known = 0
        for tone in tones:
            turn = 2 * math.pi * tone / rate
            a = sum(v * math.cos(turn * i) for i, v in enumerate(part)) * 2 / step
            b = sum(v * math.sin(turn * i) for i, v in enumerate(part)) * 2 / step
            heard[tone] += a * a + b * b > 2e6
            known += (a * a + b * b) / 2
        strange += known < 0.9 * power
    wrong = ['%d Hz for %.2f s' % (t, n / 20) for t, n in heard.items() if not 18 <= n <= 23]
    return wrong + (['other sound for %.2f s' % (strange / 20)] if strange > 4 else [])


def run(label, iso, cpus, memory, commands, verdict, seconds, tones=(), disk=None):
    """Boots `iso`, types `commands` on the serial line and waits for `verdict`.
    With `tones` the PC has a sound card, and those have to come out of it. `disk` is the
    image of a second drive; nothing of it is changed."""
    wav = os.path.join(OUT, label + '.wav')
    sound = ['-audiodev', 'wav,id=snd,path=' + wav, '-device', 'AC97,audiodev=snd'] if tones else []
    more = ['-drive', 'file=%s,format=raw,if=none,id=game,snapshot=on' % disk,
            '-device', 'ahci,id=sata', '-device', 'ide-hd,drive=game,bus=sata.0'] if disk else []
    began = time.time()
    with tempfile.TemporaryDirectory() as tmp, open(os.path.join(OUT, label + '.log'), 'wb') as log:
        path = os.path.join(tmp, 'serial')
        accel = ['-accel', 'kvm', '-cpu', 'host'] if os.access('/dev/kvm', os.W_OK) else ['-cpu', 'max']
        vm = subprocess.Popen([os.environ.get('QEMU', 'qemu-system-x86_64'), *accel, '-smp', str(cpus), '-m', memory, '-cdrom', iso,
                               '-boot', 'd', '-display', 'none', '-monitor', 'none', '-no-reboot', *sound, *more,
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
            if disk and not wait(rb'disks probed for the installer', 20, 0):
                return label, False, 'the disks were not looked at', time.time() - began
            time.sleep(3)
            for command in commands:
                at = len(seen)
                for c in command.encode():
                    line.send(bytes([c]))
                    time.sleep(0.01)
                line.send(b'\r')
                # The program itself ends after its threads ("#thread").
                end = rb'Exiting process: 0:/[^\n#]*\n' if command.startswith('run ') else rb'mounted as drive'
                if not wait(end, seconds, at):
                    return label, False, 'no end of "%s"' % command, time.time() - began
                time.sleep(0 if command.startswith('run ') else 1)
            at = max(0, len(seen) - 1)
            wait(verdict, 5, 0)
            text = seen.decode('latin1')
            bad = [l.strip() for l in text.split('\n') if 'FAIL' in l]
            if tones:
                time.sleep(2)           # a card that goes on with old sound
                vm.terminate()          # it completes the WAV file
                vm.wait()
                bad += listen(wav, tones)
            good = re.search(verdict, seen) is not None and not bad
            return label, good, '; '.join(bad[:5]) if bad else ('' if good else 'no verdict'), time.time() - began
        finally:
            if line:
                line.close()
            vm.kill()
            vm.wait()


def run_java(label, *rest):
    """run(), and again when QEMU broke the program (docs/linux-programs.md, "Tests").

    Java writes over instructions that other processors are running; a real one reads
    each in one piece. QEMU without KVM reads them byte by byte and now and then runs half
    of the old and half of the new one, and Java stops with a fatal error."""
    broken = 0
    while True:
        result = run(label, *rest)
        with open(os.path.join(OUT, label + '.log'), 'rb') as f:
            crash = b'A fatal error has been detected by the Java' in f.read()
        if result[1] or not crash or os.access('/dev/kvm', os.W_OK) or broken == 3:
            break
        broken += 1
        os.replace(os.path.join(OUT, label + '.log'), os.path.join(OUT, '%s.crash%d.log' % (label, broken)))
    note = 'after %d crash(es) in Java, see %s.crash1.log' % (broken, label) if broken else ''
    return (*result[:2], '; '.join(filter(None, (result[2], note))), result[3])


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
    libs, cube = os.path.join(OUT, 'libs'), os.path.join(OUT, 'glcube')
    subprocess.run([os.path.join(TOP, 'linuxlibs', 'build.sh'), libs], check=True)
    gl, glfw = os.path.join(libs, 'libGL.so.1'), os.path.join(libs, 'libglfw.so.3')
    subprocess.run(['gcc', '-O1', '-Wall', '-Wextra', '-I' + os.path.join(TOP, 'linuxlibs', 'glfw'),
                    '-I' + os.path.join(TOP, 'linuxlibs', 'gl'), os.path.join(TOP, 'tests', 'linux', 'glcube.c'),
                    glfw, gl, '-lm', '-lpthread', '-o', cube], check=True)
    alsa, sound = os.path.join(libs, 'libasound.so.2'), os.path.join(OUT, 'sndtest')
    subprocess.run(['gcc', '-O1', '-Wall', '-Wextra', os.path.join(TOP, 'tests', 'linux', 'sndtest.c'), alsa,
                    '-lm', '-lpthread', '-o', sound], check=True)
    drv = os.path.join(OUT, 'drvtest')
    subprocess.run(['gcc', '-O1', '-Wall', '-Wextra', os.path.join(TOP, 'tests', 'linux', 'drvtest.c'), '-o', drv], check=True)
    place = 'linux/lib/x86_64-linux-gnu/'
    base = {'linux': os.path.join(java, 'linux'), 't/lxtest': program, 't/glcube': cube, 't/sndtest': sound, 't/drvtest': drv,
            place + 'libGL.so.1': gl, place + 'libglfw.so.3': glfw, place + 'libasound.so.2': alsa}
    small = image('small', base, 128)
    jobs = [('lxtest-%dcpu' % n, small, n, '1024M', ['run 0:/t/lxtest'] * 3, rb'LXTEST PASS', 60) for n in (1, 4)]
    jobs.append(('memory-4cpu', small, 4, '1024M', ['run 0:/t/lxtest use-up'] * 3 + ['run 0:/t/lxtest'], rb'LXTEST PASS', 60))
    jobs += [('glcube-%dcpu' % n, small, n, '1024M', ['run 0:/t/glcube -n 30'] * 2,
              rb'(?s)GLCUBE PASS.*GLCUBE PASS', 60) for n in (1, 4)]
    jobs += [('sound-%dcpu' % n, small, n, '1024M', ['run 0:/t/sndtest'], rb'SNDTEST PASS', 60, (440, 1000)) for n in (1, 4)]
    jobs.append(('drive-4cpu', small, 4, '1024M', ['mount sata0 1', 'run 0:/t/drvtest 12000 64'], rb'DRVTEST PASS', 60, (), drive(12000, 64)))
    with concurrent.futures.ThreadPoolExecutor(2) as pool:
        results = list(pool.map(lambda j: run(*j), jobs))
    if a.java:
        jars = lwjgl()
        big = image('java', {**base, 'java': os.path.join(java, 'java'),
                             't/JTest.java': os.path.join(TOP, 'tests', 'linux', 'JTest.java'),
                             't/GlTest.java': os.path.join(TOP, 'tests', 'linux', 'GlTest.java'),
                             't/AlTest.java': os.path.join(TOP, 'tests', 'linux', 'AlTest.java'),
                             **{'t/jars/' + name: path for name, path in jars.items()}}, 700)
        results.append(run_java('java-4cpu', big, 4, '3000M',
                                ['run 0:/java/bin/javac -d 0:/t/c 0:/t/JTest.java', 'run 0:/java/bin/java -cp 0:/t/c JTest'],
                                rb'JTEST PASS', 150))
        results.append(run_java('lwjgl-4cpu', big, 4, '3000M',
                                ['run 0:/java/bin/javac -cp /t/jars/* -d /t/c /t/GlTest.java',
                                 'run 0:/java/bin/java --enable-native-access=ALL-UNNAMED -cp /t/c:/t/jars/* GlTest 10'],
                                rb'GLTEST PASS', 150))
        results.append(run_java('openal-4cpu', big, 4, '3000M',
                                ['run 0:/java/bin/javac -cp /t/jars/* -d /t/c /t/AlTest.java',
                                 'run 0:/java/bin/java --enable-native-access=ALL-UNNAMED -cp /t/c:/t/jars/* AlTest'],
                                rb'ALTEST PASS', 150, (700,)))
    for label, good, why, took in results:
        print('%-14s %s  %.0f s  %s' % (label, 'PASS' if good else 'FAIL', took, why))
    sys.exit(0 if all(r[1] for r in results) else 1)


if __name__ == '__main__':
    main()
