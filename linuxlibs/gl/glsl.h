#ifndef MOS_GLSL_H
#define MOS_GLSL_H

#include <stdbool.h>
#include <stdint.h>

/*
 * GLSL compiler for libGL: GLSL 1.10 to 3.30 in, a version-2 FGPU shader
 * program (fgpu_abi.h) out. All functions are inlined, loops with a known
 * count are unrolled, integers and booleans live in floats.
 *
 * Not supported (a compile error says so): cube, 3D and array samplers,
 * bit casts, geometry and tessellation shaders, row_major blocks.
 */

enum { GLSL_VERTEX = 0, GLSL_FRAGMENT = 1 };

typedef struct glsl_unit glsl_unit_t;       // one parsed shader

// NULL: *log (malloc) says why. The log is always set (maybe "").
glsl_unit_t* glsl_parse(int stage, const char* source, char** log);
void glsl_unit_free(glsl_unit_t* unit);

enum { GLSL_BOOL = 1, GLSL_INT, GLSL_UINT, GLSL_FLOAT, GLSL_SAMPLER };
enum { GLSL_SAMPLER_1D = 0, GLSL_SAMPLER_2D, GLSL_SAMPLER_2D_SHADOW, GLSL_SAMPLER_RECT };

// A uniform of a basic type ("name", "s.field", "a[2].field"; arrays once).
typedef struct {
    char* name;                 // without "[0]"
    int base;                   // GLSL_BOOL ...
    int rows, cols;             // vec3: 3, 1; mat4: 4, 4
    int count;                  // array length, 1 if none
    bool is_array;
    int reg;                    // first vec4 register; an element takes `cols`. Samplers: first slot
    int sampler;                // GLSL_SAMPLER_*
    int block;                  // index in blocks, -1 = none
    int offset, stride;         // blocks: std140 bytes
    float init[16];             // value before the first glUniform (the first element)
} glsl_uniform_t;

typedef struct {
    char* name;
    int size;                   // bytes, std140
    int reg;                    // its registers: size / 16 rounded up
} glsl_block_t;

typedef struct {
    char* name;
    int base, rows, cols;
    int location;               // `cols` locations
} glsl_attrib_t;

typedef struct {
    uint32_t* blob;
    uint32_t bytes;
    glsl_uniform_t* uniforms;
    int uniform_count;
    glsl_block_t* blocks;
    int block_count;
    glsl_attrib_t* attribs;
    int attrib_count;
    int registers;              // uniform registers used
    int samplers;               // sampler slots used
    bool point_size;            // the vertex shader writes gl_PointSize
    char* log;
} glsl_program_t;

typedef struct { const char* name; int location; } glsl_binding_t;

// Links parsed shaders (several per stage are allowed). False: out->log says why.
bool glsl_link(glsl_unit_t* const* units, int count, const glsl_binding_t* bindings, int binding_count,
               glsl_program_t* out);
void glsl_program_free(glsl_program_t* p);

#endif
