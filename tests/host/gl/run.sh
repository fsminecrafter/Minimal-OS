#!/bin/bash
# Draws tests/host/gl/scenes.c with libGL (linuxlibs/gl) on the kernel's FarcadeGL, compiled for
# this computer, and compares the pictures with Mesa's (tests/host/gl/expected). Once with the
# shader JIT and once with the interpreter.
#   tests/host/gl/run.sh                 everything
#   SAN=1 tests/host/gl/run.sh           with the address and undefined behaviour sanitizers
# New scenes: gcc -DMESA scenes.c libOSMesa.so.8 (Debian, Ubuntu: libosmesa6), then -w expected NAME.
set -euo pipefail
root=$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)
out=$root/build/tests/host/gl${SAN:+-san}
cc=${HOSTCC:-gcc}
san=${SAN:+-fsanitize=address,undefined -fno-sanitize=alignment}
mkdir -p "$out"

# One core here: no interrupts to switch off, no lock to wait for.
sed 's/__asm__ volatile("\(sti\|cli\)");//' "$root/src/modules/GPU/fgpu.c" > "$out/fgpu_host.c"
cat > "$out/spinlock.h" <<'END'
#ifndef SPINLOCK_H
#define SPINLOCK_H
#include <stdint.h>
typedef struct { volatile uint32_t locked; } spinlock_t;
#define SPINLOCK_INIT { 0 }
static inline void spinlock_init(spinlock_t* l) { l->locked = 0; }
static inline uint64_t spinlock_acquire(spinlock_t* l) { (void)l; return 0; }
static inline void spinlock_release(spinlock_t* l, uint64_t f) { (void)l; (void)f; }
#endif
END

kernel="$cc -O2 -g -std=gnu11 $san -I$root/src/intf"
library="$cc -O1 -g -Wall -Wextra -Werror $san -DMOS_GL_HOST -I$root/src/intf/x86_64"
{
    echo "$kernel -include $out/spinlock.h -c $out/fgpu_host.c -o $out/fgpu.o"
    echo "$kernel -c $root/tests/host/gl/host_kernel.c -o $out/host_kernel.o"
    echo "$kernel -c $root/src/modules/GPU/fgpu_ir.c -o $out/fgpu_ir.o"
    echo "$kernel -DFGPU_ENABLE_JIT -c $root/src/modules/GPU/fgpu_raster.c -o $out/raster_jit.o"
    echo "$kernel -c $root/src/modules/GPU/fgpu_raster.c -o $out/raster_plain.o"
    echo "$kernel -DFGPU_ENABLE_JIT -c $root/src/modules/GPU/fgpu_jit_x64.c -o $out/fgpu_jit.o"
    echo "$kernel -DFGPU_ENABLE_JIT -c $root/src/modules/GPU/fgpu_shader.c -o $out/shader_jit.o"
    echo "$kernel -c $root/src/modules/GPU/fgpu_shader.c -o $out/shader_plain.o"
    for f in "$root"/linuxlibs/gl/*.c; do echo "$library -c $f -o $out/$(basename "$f" .c).lib.o"; done
    echo "$cc -O1 -g -Wall -Wextra -Werror $san -I$root/linuxlibs/gl -c $root/tests/host/gl/scenes.c -o $out/scenes.o"
} | tr '\n' '\0' | xargs -0 -P "$(nproc)" -I{} bash -c '{}'
common="$out/scenes.o $out/*.lib.o $out/fgpu.o $out/host_kernel.o $out/fgpu_ir.o $out/fgpu_jit.o"
$cc $san $common $out/shader_jit.o $out/raster_jit.o -lm -lpthread -o "$out/gl_tests_jit"
$cc $san $common $out/shader_plain.o $out/raster_plain.o -lm -lpthread -o "$out/gl_tests_plain"
"$out/gl_tests_jit" "$root/tests/host/gl/expected"
"$out/gl_tests_plain" "$root/tests/host/gl/expected"
