#!/usr/bin/env python3
"""Writes gl_api.h: the types, constants and functions of OpenGL 1.0 to 3.3 (compatibility) and
the extensions libGL offers, from the Khronos registry (gl.xml,
https://github.com/KhronosGroup/OpenGL-Registry, Apache-2.0).

    python3 gen_api.py path/to/gl.xml > gl_api.h
"""
import sys
import xml.etree.ElementTree as ET

EXTENSIONS = """
GL_ARB_framebuffer_object GL_EXT_framebuffer_object GL_EXT_framebuffer_blit GL_EXT_framebuffer_multisample
GL_ARB_vertex_buffer_object GL_ARB_vertex_array_object GL_ARB_shader_objects GL_ARB_vertex_shader
GL_ARB_fragment_shader GL_ARB_multitexture GL_ARB_texture_compression GL_EXT_texture_compression_s3tc
GL_ARB_map_buffer_range GL_ARB_draw_instanced GL_EXT_draw_instanced GL_ARB_instanced_arrays GL_ARB_draw_elements_base_vertex
GL_ARB_uniform_buffer_object GL_ARB_copy_buffer GL_ARB_sync GL_ARB_sampler_objects GL_ARB_occlusion_query
GL_EXT_blend_func_separate GL_EXT_blend_equation_separate GL_EXT_blend_color GL_EXT_blend_minmax GL_ARB_imaging
GL_ARB_texture_rg GL_ARB_texture_float GL_ARB_half_float_pixel GL_ARB_depth_texture GL_EXT_packed_depth_stencil
GL_EXT_bgra GL_ARB_vertex_program GL_EXT_texture_filter_anisotropic GL_ARB_texture_storage GL_ARB_debug_output GL_KHR_debug
GL_ARB_clear_texture GL_ARB_invalidate_subdata GL_ARB_texture_rectangle GL_ARB_timer_query GL_ARB_get_program_binary
GL_ARB_ES2_compatibility GL_NV_primitive_restart GL_ARB_color_buffer_float GL_ARB_vertex_type_2_10_10_10_rev
GL_ARB_point_parameters GL_ARB_transpose_matrix GL_ARB_window_pos GL_EXT_secondary_color GL_EXT_fog_coord
GL_EXT_draw_range_elements GL_EXT_multi_draw_arrays GL_EXT_texture_object
""".split()

root = ET.parse(sys.argv[1]).getroot()
enums = {e.get('name'): e.get('value') for g in root.findall('enums') for e in g.findall('enum') if e.get('api') in (None, 'gl')}
commands = {}
for c in root.find('commands').findall('command'):
    commands[c.find('proto').find('name').text] = c
want_enums, want_cmds = {}, {}


def take(node):
    for r in node.findall('require'):
        if r.get('api') not in (None, 'gl'):
            continue
        for e in r.findall('enum'):
            want_enums[e.get('name')] = 1
        for c in r.findall('command'):
            want_cmds[c.get('name')] = 1


for f in root.findall('feature'):
    if f.get('api') == 'gl' and float(f.get('number')) <= 3.3:
        take(f)
for x in root.find('extensions').findall('extension'):
    if x.get('name') in EXTENSIONS:
        take(x)


def text(node):
    return ' '.join(''.join(node.itertext()).split())


print('''// Made by gen_api.py from the Khronos OpenGL registry. Do not edit.
// Copyright 2013-2020 The Khronos Group Inc. SPDX-License-Identifier: Apache-2.0
#ifndef MOS_GL_API_H
#define MOS_GL_API_H
#include <stdint.h>
#include <stddef.h>
typedef unsigned int GLenum; typedef unsigned char GLboolean; typedef unsigned int GLbitfield; typedef void GLvoid;
typedef int8_t GLbyte; typedef uint8_t GLubyte; typedef int16_t GLshort; typedef uint16_t GLushort;
typedef int GLint; typedef unsigned int GLuint; typedef int GLsizei; typedef float GLfloat; typedef float GLclampf;
typedef double GLdouble; typedef double GLclampd; typedef char GLchar; typedef char GLcharARB; typedef unsigned int GLhandleARB;
typedef uint16_t GLhalf; typedef uint16_t GLhalfARB; typedef intptr_t GLintptr; typedef ptrdiff_t GLsizeiptr;
typedef intptr_t GLintptrARB; typedef ptrdiff_t GLsizeiptrARB; typedef int64_t GLint64; typedef uint64_t GLuint64;
typedef struct __GLsync *GLsync; struct _cl_context; struct _cl_event;
typedef void (*GLDEBUGPROC)(GLenum, GLenum, GLuint, GLenum, GLsizei, const GLchar*, const void*);
typedef GLDEBUGPROC GLDEBUGPROCARB;
''')
for n in want_enums:
    if n in enums:
        print('#define %s %s' % (n, enums[n]))
names = [n for n in want_cmds if n in commands]
print('\n#pragma GCC visibility push(default)')
for n in names:
    c = commands[n]
    params = ', '.join(text(p) for p in c.findall('param')) or 'void'
    print('%s(%s);' % (text(c.find('proto')), params))
print('#pragma GCC visibility pop')
print('\n// X(result, name, parameters) for every function; X is defined by who includes it.\n#define GL_FUNCTIONS(X) \\')
for n in names:
    c = commands[n]
    proto = c.find('proto')
    ret = text(proto)[:-len(n)].strip()
    params = ', '.join(text(p) for p in c.findall('param')) or 'void'
    print('    X(%s, %s, (%s)) \\' % (ret, n, params))
# The same function under an older name. The registry does not say so for these, since a name
# that was never generated is an error in the new functions only; they do the same here.
ALSO = {'glBindFramebufferEXT': 'glBindFramebuffer', 'glBindRenderbufferEXT': 'glBindRenderbuffer',
        'glDeleteTexturesEXT': 'glDeleteTextures', 'glGenTexturesEXT': 'glGenTextures',
        'glIsTextureEXT': 'glIsTexture'}
print('\n// Y(result, name, parameters, other name, arguments)\n#define GL_ALIASES(Y) \\')
for n in names:
    c = commands[n]
    a = c.find('alias')
    a = a.get('name') if a is not None else ALSO.get(n)
    if a not in names:
        continue
    b = commands[a]
    if len(b.findall('param')) != len(c.findall('param')):
        continue
    ret = text(c.find('proto'))[:-len(n)].strip()
    params = ', '.join(text(p) for p in c.findall('param')) or 'void'
    args = ', '.join('(void*)' * ('*' in text(p)) + p.find('name').text for p in c.findall('param'))
    print('    Y(%s, %s, (%s), %s, (%s)) \\' % (ret, n, params, a, args))
print('\n#endif')
