// libGL: the fixed pipeline. Matrices, lights, glBegin, and the GLSL text that stands for its state.
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "gl_int.h"

#define ERR(code, ...) do { gl_fail(c, code, __VA_ARGS__); return; } while (0)

/* ---- matrices ---- */

static void identity(float m[16]) { memset(m, 0, 64); m[0] = m[5] = m[10] = m[15] = 1.0f; }
static void multiply(float out[16], const float a[16], const float b[16]) {
    float r[16];
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) r[i * 4 + j] = a[j] * b[i * 4] + a[4 + j] * b[i * 4 + 1] + a[8 + j] * b[i * 4 + 2] + a[12 + j] * b[i * 4 + 3];
    memcpy(out, r, 64);
}
static void transposed(float out[16], const float a[16]) { float r[16]; for (int i = 0; i < 16; i++) r[i] = a[(i % 4) * 4 + i / 4]; memcpy(out, r, 64); }
static void inverse(float out[16], const float a[16]) {
    double m[4][8];
    for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) { m[i][j] = a[j * 4 + i]; m[i][4 + j] = i == j; }
    for (int i = 0; i < 4; i++) {
        int p = i;
        for (int k = i + 1; k < 4; k++) if (fabs(m[k][i]) > fabs(m[p][i])) p = k;
        if (m[p][i] == 0.0) { identity(out); return; }
        if (p != i) for (int j = 0; j < 8; j++) { double t = m[i][j]; m[i][j] = m[p][j]; m[p][j] = t; }
        double d = 1.0 / m[i][i];
        for (int j = 0; j < 8; j++) m[i][j] *= d;
        for (int k = 0; k < 4; k++) if (k != i) { double f = m[k][i]; for (int j = 0; j < 8; j++) m[k][j] -= f * m[i][j]; }
    }
    for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) out[j * 4 + i] = (float)m[i][4 + j];
}
static void transform(float out[4], const float m[16], const float v[4]) {
    float r[4];
    for (int j = 0; j < 4; j++) r[j] = m[j] * v[0] + m[4 + j] * v[1] + m[8 + j] * v[2] + m[12 + j] * v[3];
    memcpy(out, r, 16);
}

#define TOP(s) ((s).m[(s).top])
static stack_t_* stack(context_t* c) { return c->matrix_mode == GL_MODELVIEW ? &c->modelview : c->matrix_mode == GL_PROJECTION ? &c->projection : &c->texture[c->active < FF_UNITS ? c->active : 0]; }
static void mul_top(const float m[16]) { CTX; stack_t_* s = stack(c); multiply(TOP(*s), TOP(*s), m); }

void glMatrixMode(GLenum m) { CTX; if (m < GL_MODELVIEW || m > GL_TEXTURE) ERR(GL_INVALID_ENUM, "glMatrixMode 0x%x", m); c->matrix_mode = m; }
void glPushMatrix(void) { CTX; stack_t_* s = stack(c); if (s->top == 31) ERR(GL_STACK_OVERFLOW, "glPushMatrix"); memcpy(s->m[s->top + 1], s->m[s->top], 64); s->top++; }
void glPopMatrix(void) { CTX; stack_t_* s = stack(c); if (!s->top) ERR(GL_STACK_UNDERFLOW, "glPopMatrix"); s->top--; }
void glLoadIdentity(void) { CTX; identity(TOP(*stack(c))); }
void glLoadMatrixf(const GLfloat* m) { CTX; memcpy(TOP(*stack(c)), m, 64); }
void glLoadMatrixd(const GLdouble* m) { float f[16]; for (int i = 0; i < 16; i++) f[i] = (float)m[i]; glLoadMatrixf(f); }
void glMultMatrixf(const GLfloat* m) { mul_top(m); }
void glMultMatrixd(const GLdouble* m) { float f[16]; for (int i = 0; i < 16; i++) f[i] = (float)m[i]; mul_top(f); }
void glLoadTransposeMatrixf(const GLfloat* m) { float f[16]; transposed(f, m); glLoadMatrixf(f); }
void glMultTransposeMatrixf(const GLfloat* m) { float f[16]; transposed(f, m); mul_top(f); }
void glLoadTransposeMatrixd(const GLdouble* m) { float f[16]; for (int i = 0; i < 16; i++) f[i] = (float)m[i]; glLoadTransposeMatrixf(f); }
void glMultTransposeMatrixd(const GLdouble* m) { float f[16]; for (int i = 0; i < 16; i++) f[i] = (float)m[i]; glMultTransposeMatrixf(f); }
void glTranslatef(GLfloat x, GLfloat y, GLfloat z) { float m[16]; identity(m); m[12] = x; m[13] = y; m[14] = z; mul_top(m); }
void glTranslated(GLdouble x, GLdouble y, GLdouble z) { glTranslatef((float)x, (float)y, (float)z); }
void glScalef(GLfloat x, GLfloat y, GLfloat z) { float m[16]; identity(m); m[0] = x; m[5] = y; m[10] = z; mul_top(m); }
void glScaled(GLdouble x, GLdouble y, GLdouble z) { glScalef((float)x, (float)y, (float)z); }
void glRotatef(GLfloat a, GLfloat x, GLfloat y, GLfloat z) {
    float l = sqrtf(x * x + y * y + z * z);
    if (l == 0.0f) return;
    x /= l; y /= l; z /= l;
    float s = sinf(a * 0.017453292519943295f), k = cosf(a * 0.017453292519943295f), t = 1.0f - k;
    float m[16] = { x * x * t + k, y * x * t + z * s, x * z * t - y * s, 0, x * y * t - z * s, y * y * t + k, y * z * t + x * s, 0, x * z * t + y * s, y * z * t - x * s, z * z * t + k, 0, 0, 0, 0, 1 };
    mul_top(m);
}
void glRotated(GLdouble a, GLdouble x, GLdouble y, GLdouble z) { glRotatef((float)a, (float)x, (float)y, (float)z); }
void glOrtho(GLdouble l, GLdouble r, GLdouble b, GLdouble t, GLdouble n, GLdouble f) {
    CTX;
    if (l == r || b == t || n == f) ERR(GL_INVALID_VALUE, "glOrtho");
    float m[16] = { (float)(2 / (r - l)), 0, 0, 0, 0, (float)(2 / (t - b)), 0, 0, 0, 0, (float)(-2 / (f - n)), 0, (float)(-(r + l) / (r - l)), (float)(-(t + b) / (t - b)), (float)(-(f + n) / (f - n)), 1 };
    mul_top(m);
}
void glFrustum(GLdouble l, GLdouble r, GLdouble b, GLdouble t, GLdouble n, GLdouble f) {
    CTX;
    if (l == r || b == t || n == f || n <= 0 || f <= 0) ERR(GL_INVALID_VALUE, "glFrustum");
    float m[16] = { (float)(2 * n / (r - l)), 0, 0, 0, 0, (float)(2 * n / (t - b)), 0, 0, (float)((r + l) / (r - l)), (float)((t + b) / (t - b)), (float)(-(f + n) / (f - n)), -1, 0, 0, (float)(-2 * f * n / (f - n)), 0 };
    mul_top(m);
}

/* ---- lights, materials, fog, texture environment ---- */

void gl_fixed_init(context_t* c) {
    c->matrix_mode = GL_MODELVIEW;
    identity(c->modelview.m[0]);
    identity(c->projection.m[0]);
    for (int i = 0; i < FF_UNITS; i++) {
        identity(c->texture[i].m[0]);
        texenv_t* e = &c->env[i];
        e->mode = e->combine_rgb = e->combine_a = GL_MODULATE;
        e->src_rgb[0] = e->src_a[0] = GL_TEXTURE;
        e->src_rgb[1] = e->src_a[1] = GL_PREVIOUS;
        e->src_rgb[2] = e->src_a[2] = GL_CONSTANT;
        e->op_rgb[0] = e->op_rgb[1] = GL_SRC_COLOR;
        e->op_rgb[2] = e->op_a[0] = e->op_a[1] = e->op_a[2] = GL_SRC_ALPHA;
        e->scale_rgb = e->scale_a = 1.0f;
        for (int k = 0; k < 4; k++) e->gen_mode[k] = GL_EYE_LINEAR;
        e->gen_object[0][0] = e->gen_eye[0][0] = e->gen_object[1][1] = e->gen_eye[1][1] = 1.0f;
    }
    for (int i = 0; i < LIGHTS; i++) {
        light_t* l = &c->lights[i];
        l->ambient[3] = l->diffuse[3] = l->specular[3] = 1.0f;
        if (!i) for (int k = 0; k < 3; k++) l->diffuse[k] = l->specular[k] = 1.0f;
        l->position[2] = 1.0f;
        l->direction[2] = -1.0f;
        l->cutoff = 180.0f;
        l->constant = 1.0f;
    }
    for (int i = 0; i < 2; i++) {
        material_t* m = &c->material[i];
        for (int k = 0; k < 3; k++) { m->ambient[k] = 0.2f; m->diffuse[k] = 0.8f; }
        m->ambient[3] = m->diffuse[3] = m->specular[3] = m->emission[3] = 1.0f;
    }
    c->color_material_face = GL_FRONT_AND_BACK;
    c->color_material_mode = GL_AMBIENT_AND_DIFFUSE;
    c->light_ambient[0] = c->light_ambient[1] = c->light_ambient[2] = 0.2f;
    c->light_ambient[3] = 1.0f;
    c->fog_mode = GL_EXP;
    c->fog_density = c->fog_end = 1.0f;
    c->fog_coord = GL_FRAGMENT_DEPTH;
}

void glLightfv(GLenum l, GLenum what, const GLfloat* v) {
    CTX;
    if (l - GL_LIGHT0 >= LIGHTS) ERR(GL_INVALID_ENUM, "glLight 0x%x", l);
    light_t* t = &c->lights[l - GL_LIGHT0];
    switch (what) {
        case GL_AMBIENT: memcpy(t->ambient, v, 16); break;
        case GL_DIFFUSE: memcpy(t->diffuse, v, 16); break;
        case GL_SPECULAR: memcpy(t->specular, v, 16); break;
        case GL_POSITION: transform(t->position, TOP(c->modelview), v); break;
        case GL_SPOT_DIRECTION: { float d[4] = { v[0], v[1], v[2], 0 }; transform(d, TOP(c->modelview), d); memcpy(t->direction, d, 12); break; }
        case GL_SPOT_EXPONENT: t->exponent = v[0]; break;
        case GL_SPOT_CUTOFF: t->cutoff = v[0]; break;
        case GL_CONSTANT_ATTENUATION: t->constant = v[0]; break;
        case GL_LINEAR_ATTENUATION: t->linear = v[0]; break;
        case GL_QUADRATIC_ATTENUATION: t->quadratic = v[0]; break;
        default: ERR(GL_INVALID_ENUM, "glLight 0x%x", what);
    }
}
static float int_color(GLint v) { return (float)(((double)v * 2.0 + 1.0) / 4294967295.0); }
void glLightf(GLenum l, GLenum what, GLfloat v) { glLightfv(l, what, (GLfloat[4]){ v }); }
void glLighti(GLenum l, GLenum what, GLint v) { glLightf(l, what, (GLfloat)v); }
void glLightiv(GLenum l, GLenum what, const GLint* v) {
    float f[4] = { 0 };
    bool color = what == GL_AMBIENT || what == GL_DIFFUSE || what == GL_SPECULAR;
    for (int i = 0; i < (color || what == GL_POSITION ? 4 : what == GL_SPOT_DIRECTION ? 3 : 1); i++) f[i] = color ? int_color(v[i]) : (float)v[i];
    glLightfv(l, what, f);
}
void glGetLightfv(GLenum l, GLenum what, GLfloat* out) {
    CTX;
    if (l - GL_LIGHT0 >= LIGHTS) ERR(GL_INVALID_ENUM, "glGetLight 0x%x", l);
    const light_t* t = &c->lights[l - GL_LIGHT0];
    switch (what) {
        case GL_AMBIENT: memcpy(out, t->ambient, 16); break;
        case GL_DIFFUSE: memcpy(out, t->diffuse, 16); break;
        case GL_SPECULAR: memcpy(out, t->specular, 16); break;
        case GL_POSITION: memcpy(out, t->position, 16); break;
        case GL_SPOT_DIRECTION: memcpy(out, t->direction, 12); break;
        case GL_SPOT_EXPONENT: *out = t->exponent; break;
        case GL_SPOT_CUTOFF: *out = t->cutoff; break;
        case GL_CONSTANT_ATTENUATION: *out = t->constant; break;
        case GL_LINEAR_ATTENUATION: *out = t->linear; break;
        case GL_QUADRATIC_ATTENUATION: *out = t->quadratic; break;
        default: ERR(GL_INVALID_ENUM, "glGetLight 0x%x", what);
    }
}
void glLightModelfv(GLenum what, const GLfloat* v) {
    CTX;
    switch (what) {
        case GL_LIGHT_MODEL_AMBIENT: memcpy(c->light_ambient, v, 16); break;
        case GL_LIGHT_MODEL_LOCAL_VIEWER: c->local_viewer = v[0] != 0; break;
        case GL_LIGHT_MODEL_TWO_SIDE: c->two_side = v[0] != 0; break;
        case GL_LIGHT_MODEL_COLOR_CONTROL: c->separate_specular = (GLenum)v[0] == GL_SEPARATE_SPECULAR_COLOR; break;
        default: ERR(GL_INVALID_ENUM, "glLightModel 0x%x", what);
    }
}
void glLightModelf(GLenum what, GLfloat v) { glLightModelfv(what, (GLfloat[4]){ v }); }
void glLightModeli(GLenum what, GLint v) { glLightModelf(what, (GLfloat)v); }
void glLightModeliv(GLenum what, const GLint* v) { float f[4]; for (int i = 0; i < 4; i++) f[i] = what == GL_LIGHT_MODEL_AMBIENT ? int_color(v[i]) : i ? 0 : (float)v[0]; glLightModelfv(what, f); }
void glMaterialfv(GLenum face, GLenum what, const GLfloat* v) {
    CTX;
    for (int i = face == GL_BACK; i <= (face != GL_FRONT); i++) {
        material_t* m = &c->material[i];
        switch (what) {
            case GL_AMBIENT: memcpy(m->ambient, v, 16); break;
            case GL_DIFFUSE: memcpy(m->diffuse, v, 16); break;
            case GL_AMBIENT_AND_DIFFUSE: memcpy(m->ambient, v, 16); memcpy(m->diffuse, v, 16); break;
            case GL_SPECULAR: memcpy(m->specular, v, 16); break;
            case GL_EMISSION: memcpy(m->emission, v, 16); break;
            case GL_SHININESS: m->shininess = v[0]; break;
            default: ERR(GL_INVALID_ENUM, "glMaterial 0x%x", what);
        }
    }
}
void glMaterialf(GLenum face, GLenum what, GLfloat v) { glMaterialfv(face, what, (GLfloat[4]){ v }); }
void glMateriali(GLenum face, GLenum what, GLint v) { glMaterialf(face, what, (GLfloat)v); }
void glMaterialiv(GLenum face, GLenum what, const GLint* v) { float f[4] = { (float)v[0], 0, 0, 0 }; if (what != GL_SHININESS) for (int i = 0; i < 4; i++) f[i] = int_color(v[i]); glMaterialfv(face, what, f); }
void glGetMaterialfv(GLenum face, GLenum what, GLfloat* out) {
    CTX;
    const material_t* m = &c->material[face == GL_BACK];
    switch (what) {
        case GL_AMBIENT: memcpy(out, m->ambient, 16); break;
        case GL_DIFFUSE: memcpy(out, m->diffuse, 16); break;
        case GL_SPECULAR: memcpy(out, m->specular, 16); break;
        case GL_EMISSION: memcpy(out, m->emission, 16); break;
        case GL_SHININESS: *out = m->shininess; break;
        default: ERR(GL_INVALID_ENUM, "glGetMaterial 0x%x", what);
    }
}
static void follow_color(context_t* c) {        // glColor changes the material while GL_COLOR_MATERIAL is on
    for (int i = c->color_material_face == GL_BACK; i <= (c->color_material_face != GL_FRONT); i++) {
        material_t* m = &c->material[i];
        GLenum k = c->color_material_mode;
        if (k == GL_AMBIENT || k == GL_AMBIENT_AND_DIFFUSE) memcpy(m->ambient, c->attrib[3], 16);
        if (k == GL_DIFFUSE || k == GL_AMBIENT_AND_DIFFUSE) memcpy(m->diffuse, c->attrib[3], 16);
        if (k == GL_SPECULAR) memcpy(m->specular, c->attrib[3], 16);
        if (k == GL_EMISSION) memcpy(m->emission, c->attrib[3], 16);
    }
}
void glColorMaterial(GLenum face, GLenum mode) { CTX; c->color_material_face = face; c->color_material_mode = mode; }

void glFogfv(GLenum what, const GLfloat* v) {
    CTX;
    switch (what) {
        case GL_FOG_MODE: c->fog_mode = (GLenum)v[0]; break;
        case GL_FOG_DENSITY: c->fog_density = v[0]; break;
        case GL_FOG_START: c->fog_start = v[0]; break;
        case GL_FOG_END: c->fog_end = v[0]; break;
        case GL_FOG_COLOR: memcpy(c->fog_color, v, 16); break;
        case GL_FOG_COORD_SRC: c->fog_coord = (GLenum)v[0]; break;
        case GL_FOG_INDEX: break;
        default: ERR(GL_INVALID_ENUM, "glFog 0x%x", what);
    }
}
void glFogf(GLenum what, GLfloat v) { glFogfv(what, (GLfloat[4]){ v }); }
void glFogi(GLenum what, GLint v) { glFogf(what, (GLfloat)v); }
void glFogiv(GLenum what, const GLint* v) { float f[4] = { (float)v[0], 0, 0, 0 }; if (what == GL_FOG_COLOR) for (int i = 0; i < 4; i++) f[i] = int_color(v[i]); glFogfv(what, f); }

void glClipPlane(GLenum p, const GLdouble* e) {
    CTX;
    if (p - GL_CLIP_PLANE0 >= 6) ERR(GL_INVALID_ENUM, "glClipPlane");
    float i[16], f[4] = { (float)e[0], (float)e[1], (float)e[2], (float)e[3] };
    inverse(i, TOP(c->modelview));
    transposed(i, i);
    transform(c->clip_plane[p - GL_CLIP_PLANE0], i, f);
}
void glGetClipPlane(GLenum p, GLdouble* e) { CTX; if (p - GL_CLIP_PLANE0 < 6) for (int i = 0; i < 4; i++) e[i] = c->clip_plane[p - GL_CLIP_PLANE0][i]; }

void glTexEnvfv(GLenum target, GLenum what, const GLfloat* v) {
    CTX;
    if (c->active >= FF_UNITS) return;
    texenv_t* e = &c->env[c->active];
    GLint i = (GLint)v[0];
    if (target == GL_POINT_SPRITE) { if (what == GL_COORD_REPLACE) e->coord_replace = i != 0; return; }
    if (target == GL_TEXTURE_FILTER_CONTROL) return;
    switch (what) {
        case GL_TEXTURE_ENV_MODE: e->mode = i; break;
        case GL_TEXTURE_ENV_COLOR: memcpy(e->color, v, 16); break;
        case GL_COMBINE_RGB: e->combine_rgb = i; break;
        case GL_COMBINE_ALPHA: e->combine_a = i; break;
        case GL_SRC0_RGB: case GL_SRC1_RGB: case GL_SRC2_RGB: e->src_rgb[what - GL_SRC0_RGB] = i; break;
        case GL_SRC0_ALPHA: case GL_SRC1_ALPHA: case GL_SRC2_ALPHA: e->src_a[what - GL_SRC0_ALPHA] = i; break;
        case GL_OPERAND0_RGB: case GL_OPERAND1_RGB: case GL_OPERAND2_RGB: e->op_rgb[what - GL_OPERAND0_RGB] = i; break;
        case GL_OPERAND0_ALPHA: case GL_OPERAND1_ALPHA: case GL_OPERAND2_ALPHA: e->op_a[what - GL_OPERAND0_ALPHA] = i; break;
        case GL_RGB_SCALE: e->scale_rgb = v[0]; break;
        case GL_ALPHA_SCALE: e->scale_a = v[0]; break;
        default: ERR(GL_INVALID_ENUM, "glTexEnv 0x%x", what);
    }
}
void glTexEnvf(GLenum t, GLenum what, GLfloat v) { glTexEnvfv(t, what, (GLfloat[4]){ v }); }
void glTexEnvi(GLenum t, GLenum what, GLint v) { glTexEnvf(t, what, (GLfloat)v); }
void glTexEnviv(GLenum t, GLenum what, const GLint* v) { float f[4] = { (float)v[0], 0, 0, 0 }; if (what == GL_TEXTURE_ENV_COLOR) for (int i = 0; i < 4; i++) f[i] = int_color(v[i]); glTexEnvfv(t, what, f); }
void glGetTexEnviv(GLenum t, GLenum what, GLint* out) { CTX; (void)t; if (c->active < FF_UNITS) *out = what == GL_TEXTURE_ENV_MODE ? c->env[c->active].mode : 0; }
void glGetTexEnvfv(GLenum t, GLenum what, GLfloat* out) { CTX; (void)t; if (c->active >= FF_UNITS) return; if (what == GL_TEXTURE_ENV_COLOR) memcpy(out, c->env[c->active].color, 16); else *out = (GLfloat)c->env[c->active].mode; }
void glTexGenfv(GLenum coord, GLenum what, const GLfloat* v) {
    CTX;
    if (c->active >= FF_UNITS || coord - GL_S > 3) return;
    texenv_t* e = &c->env[c->active];
    int k = (int)(coord - GL_S);
    if (what == GL_TEXTURE_GEN_MODE) e->gen_mode[k] = (GLenum)v[0];
    else if (what == GL_OBJECT_PLANE) memcpy(e->gen_object[k], v, 16);
    else if (what == GL_EYE_PLANE) { float i[16]; inverse(i, TOP(c->modelview)); transposed(i, i); transform(e->gen_eye[k], i, v); }
}
void glTexGenf(GLenum a, GLenum b, GLfloat v) { glTexGenfv(a, b, (GLfloat[4]){ v }); }
void glTexGeni(GLenum a, GLenum b, GLint v) { glTexGenf(a, b, (GLfloat)v); }
void glTexGend(GLenum a, GLenum b, GLdouble v) { glTexGenf(a, b, (GLfloat)v); }
void glTexGendv(GLenum a, GLenum b, const GLdouble* v) { float f[4] = { (float)v[0], 0, 0, 0 }; if (b != GL_TEXTURE_GEN_MODE) for (int i = 1; i < 4; i++) f[i] = (float)v[i]; glTexGenfv(a, b, f); }
void glTexGeniv(GLenum a, GLenum b, const GLint* v) { float f[4] = { (float)v[0], 0, 0, 0 }; if (b != GL_TEXTURE_GEN_MODE) for (int i = 1; i < 4; i++) f[i] = (float)v[i]; glTexGenfv(a, b, f); }

bool gl_fixed_get(context_t* c, GLenum what, float* out, int* n) {
    #define V(e, p, k) case e: memcpy(out, p, (k) * 4); *n = k; return true
    #define S(e, v) case e: *out = (float)(v); *n = 1; return true
    const float* tex = TOP(c->texture[c->active < FF_UNITS ? c->active : 0]);
    switch (what) {
        V(GL_MODELVIEW_MATRIX, TOP(c->modelview), 16); V(GL_PROJECTION_MATRIX, TOP(c->projection), 16); V(GL_TEXTURE_MATRIX, tex, 16);
        case GL_TRANSPOSE_MODELVIEW_MATRIX: transposed(out, TOP(c->modelview)); *n = 16; return true;
        case GL_TRANSPOSE_PROJECTION_MATRIX: transposed(out, TOP(c->projection)); *n = 16; return true;
        S(GL_MATRIX_MODE, c->matrix_mode); S(GL_MODELVIEW_STACK_DEPTH, c->modelview.top + 1); S(GL_PROJECTION_STACK_DEPTH, c->projection.top + 1);
        S(GL_TEXTURE_STACK_DEPTH, c->texture[c->active < FF_UNITS ? c->active : 0].top + 1);
        V(GL_CURRENT_COLOR, c->attrib[3], 4); V(GL_CURRENT_NORMAL, c->attrib[2], 3); V(GL_CURRENT_TEXTURE_COORDS, c->attrib[8 + (c->active & 7)], 4); V(GL_CURRENT_SECONDARY_COLOR, c->attrib[4], 4);
        V(GL_FOG_COLOR, c->fog_color, 4); S(GL_FOG_DENSITY, c->fog_density); S(GL_FOG_START, c->fog_start); S(GL_FOG_END, c->fog_end); S(GL_FOG_MODE, c->fog_mode);
        V(GL_LIGHT_MODEL_AMBIENT, c->light_ambient, 4); S(GL_LIGHT_MODEL_LOCAL_VIEWER, c->local_viewer); S(GL_LIGHT_MODEL_TWO_SIDE, c->two_side);
        S(GL_COLOR_MATERIAL_FACE, c->color_material_face); S(GL_COLOR_MATERIAL_PARAMETER, c->color_material_mode);
        S(GL_POINT_SIZE_MIN, c->point_min); S(GL_POINT_SIZE_MAX, c->point_max); V(GL_POINT_DISTANCE_ATTENUATION, c->point_att, 3);
        default: return false;
    }
}

/* ---- current values and glBegin ---- */

static void vertex(context_t* c) {
    if (!c->begin) return;
    if (c->im_count == c->im_cap) {
        int cap = c->im_cap ? c->im_cap * 2 : 256;
        float* p = realloc(c->im, (size_t)cap * sizeof(c->attrib));
        if (!p) return;
        c->im = p;
        c->im_cap = cap;
    }
    memcpy(c->im + (size_t)c->im_count++ * ATTRIBS * 4, c->attrib, sizeof(c->attrib));
}
static void attr(GLuint i, float x, float y, float z, float w) {
    CTX;
    if (i >= ATTRIBS) ERR(GL_INVALID_VALUE, "glVertexAttrib %u", i);
    float* a = c->attrib[i];
    a[0] = x; a[1] = y; a[2] = z; a[3] = w;
    if (!i) vertex(c);
    else if (i == 3 && c->on.color_material) follow_color(c);
}
void glBegin(GLenum mode) { CTX; if (c->begin) ERR(GL_INVALID_OPERATION, "glBegin twice"); if (mode > GL_POLYGON) ERR(GL_INVALID_ENUM, "glBegin 0x%x", mode); c->begin = mode + 1; c->im_count = 0; }
void glEnd(void) {
    CTX;
    if (!c->begin) ERR(GL_INVALID_OPERATION, "glEnd without glBegin");
    GLenum mode = c->begin - 1;
    c->begin = 0;
    if (!c->im_count) return;
    vao_t v = { 0 }, *old = c->vao;
    for (int i = 0; i < ATTRIBS; i++) v.a[i] = (array_t){ .on = true, .size = 4, .type = GL_FLOAT, .stride = sizeof(c->attrib), .ptr = (const uint8_t*)(c->im + i * 4) };
    c->vao = &v;
    gl_draw(c, mode, 0, c->im_count, 0, NULL, 0, 1, 0);
    c->vao = old;
}
void glArrayElement(GLint i) {
    CTX;
    for (int k = ATTRIBS - 1; k >= 0; k--) {
        const array_t* a = &c->vao->a[k];
        if (!a->on) continue;
        const uint8_t* p = (a->buffer ? a->buffer->data + (uintptr_t)a->ptr : a->ptr) + (size_t)i * (size_t)(a->stride ? a->stride : a->size * gl_type_bytes(a->type));
        float v[4] = { 0, 0, 0, 1 };
        for (int j = 0; j < a->size; j++) {
            if (a->type == GL_FLOAT) memcpy(&v[j], p + 4 * j, 4);
            else if (a->type == GL_UNSIGNED_BYTE) v[j] = (float)p[j] * (a->normalized ? 1.0f / 255.0f : 1.0f);
            else if (a->type == GL_SHORT) { int16_t x; memcpy(&x, p + 2 * j, 2); v[j] = (float)x * (a->normalized ? 1.0f / 32767.0f : 1.0f); }
            else if (a->type == GL_DOUBLE) { double x; memcpy(&x, p + 8 * j, 8); v[j] = (float)x; }
        }
        attr((GLuint)k, v[0], v[1], v[2], v[3]);
    }
}

#define NUM(x) ((float)(x))
#define SETS(T, s, N, C) \
    void glVertex2##s(T x, T y) { attr(0, NUM(x), NUM(y), 0, 1); } \
    void glVertex3##s(T x, T y, T z) { attr(0, NUM(x), NUM(y), NUM(z), 1); } \
    void glVertex4##s(T x, T y, T z, T w) { attr(0, NUM(x), NUM(y), NUM(z), NUM(w)); } \
    void glVertex2##s##v(const T* v) { attr(0, NUM(v[0]), NUM(v[1]), 0, 1); } \
    void glVertex3##s##v(const T* v) { attr(0, NUM(v[0]), NUM(v[1]), NUM(v[2]), 1); } \
    void glVertex4##s##v(const T* v) { attr(0, NUM(v[0]), NUM(v[1]), NUM(v[2]), NUM(v[3])); } \
    void glTexCoord1##s(T x) { attr(8, NUM(x), 0, 0, 1); } \
    void glTexCoord2##s(T x, T y) { attr(8, NUM(x), NUM(y), 0, 1); } \
    void glTexCoord3##s(T x, T y, T z) { attr(8, NUM(x), NUM(y), NUM(z), 1); } \
    void glTexCoord4##s(T x, T y, T z, T w) { attr(8, NUM(x), NUM(y), NUM(z), NUM(w)); } \
    void glTexCoord1##s##v(const T* v) { attr(8, NUM(v[0]), 0, 0, 1); } \
    void glTexCoord2##s##v(const T* v) { attr(8, NUM(v[0]), NUM(v[1]), 0, 1); } \
    void glTexCoord3##s##v(const T* v) { attr(8, NUM(v[0]), NUM(v[1]), NUM(v[2]), 1); } \
    void glTexCoord4##s##v(const T* v) { attr(8, NUM(v[0]), NUM(v[1]), NUM(v[2]), NUM(v[3])); } \
    void glMultiTexCoord1##s(GLenum t, T x) { attr(8 + ((t - GL_TEXTURE0) & 7), NUM(x), 0, 0, 1); } \
    void glMultiTexCoord2##s(GLenum t, T x, T y) { attr(8 + ((t - GL_TEXTURE0) & 7), NUM(x), NUM(y), 0, 1); } \
    void glMultiTexCoord3##s(GLenum t, T x, T y, T z) { attr(8 + ((t - GL_TEXTURE0) & 7), NUM(x), NUM(y), NUM(z), 1); } \
    void glMultiTexCoord4##s(GLenum t, T x, T y, T z, T w) { attr(8 + ((t - GL_TEXTURE0) & 7), NUM(x), NUM(y), NUM(z), NUM(w)); } \
    void glMultiTexCoord1##s##v(GLenum t, const T* v) { glMultiTexCoord1##s(t, v[0]); } \
    void glMultiTexCoord2##s##v(GLenum t, const T* v) { glMultiTexCoord2##s(t, v[0], v[1]); } \
    void glMultiTexCoord3##s##v(GLenum t, const T* v) { glMultiTexCoord3##s(t, v[0], v[1], v[2]); } \
    void glMultiTexCoord4##s##v(GLenum t, const T* v) { glMultiTexCoord4##s(t, v[0], v[1], v[2], v[3]); } \
    void glRect##s(T a, T b, T d, T e) { glBegin(GL_QUADS); glVertex2##s(a, b); glVertex2##s(d, b); glVertex2##s(d, e); glVertex2##s(a, e); glEnd(); } \
    void glRect##s##v(const T* a, const T* b) { glRect##s(a[0], a[1], b[0], b[1]); }
SETS(GLfloat, f, , ) SETS(GLdouble, d, , ) SETS(GLint, i, , ) SETS(GLshort, s, , )

#define COLORS(T, s, scale) \
    void glColor3##s(T r, T g, T b) { attr(3, (float)(r * (scale)), (float)(g * (scale)), (float)(b * (scale)), 1); } \
    void glColor4##s(T r, T g, T b, T a) { attr(3, (float)(r * (scale)), (float)(g * (scale)), (float)(b * (scale)), (float)(a * (scale))); } \
    void glColor3##s##v(const T* v) { glColor3##s(v[0], v[1], v[2]); } \
    void glColor4##s##v(const T* v) { glColor4##s(v[0], v[1], v[2], v[3]); } \
    void glSecondaryColor3##s(T r, T g, T b) { attr(4, (float)(r * (scale)), (float)(g * (scale)), (float)(b * (scale)), 1); } \
    void glSecondaryColor3##s##v(const T* v) { glSecondaryColor3##s(v[0], v[1], v[2]); }
COLORS(GLfloat, f, 1.0f) COLORS(GLdouble, d, 1.0) COLORS(GLubyte, ub, 1.0f / 255.0f) COLORS(GLbyte, b, 1.0f / 127.0f) COLORS(GLushort, us, 1.0f / 65535.0f) COLORS(GLshort, s, 1.0f / 32767.0f)
COLORS(GLuint, ui, 1.0 / 4294967295.0) COLORS(GLint, i, 1.0 / 2147483647.0)
#define NORMALS(T, s, scale) \
    void glNormal3##s(T x, T y, T z) { attr(2, (float)(x * (scale)), (float)(y * (scale)), (float)(z * (scale)), 1); } \
    void glNormal3##s##v(const T* v) { glNormal3##s(v[0], v[1], v[2]); }
NORMALS(GLfloat, f, 1.0f) NORMALS(GLdouble, d, 1.0) NORMALS(GLbyte, b, 1.0f / 127.0f) NORMALS(GLshort, s, 1.0f / 32767.0f) NORMALS(GLint, i, 1.0 / 2147483647.0)
void glFogCoordf(GLfloat x) { attr(5, x, 0, 0, 1); }
void glFogCoordd(GLdouble x) { attr(5, (float)x, 0, 0, 1); }
void glFogCoordfv(const GLfloat* x) { glFogCoordf(*x); }
void glFogCoorddv(const GLdouble* x) { glFogCoordd(*x); }
void glEdgeFlag(GLboolean f) { (void)f; }
void glEdgeFlagv(const GLboolean* f) { (void)f; }
void glEdgeFlagPointer(GLsizei s, const void* p) { (void)s; (void)p; }

#define ATTRS(T, s) \
    void glVertexAttrib1##s(GLuint i, T x) { attr(i, NUM(x), 0, 0, 1); } \
    void glVertexAttrib2##s(GLuint i, T x, T y) { attr(i, NUM(x), NUM(y), 0, 1); } \
    void glVertexAttrib3##s(GLuint i, T x, T y, T z) { attr(i, NUM(x), NUM(y), NUM(z), 1); } \
    void glVertexAttrib4##s(GLuint i, T x, T y, T z, T w) { attr(i, NUM(x), NUM(y), NUM(z), NUM(w)); } \
    void glVertexAttrib1##s##v(GLuint i, const T* v) { attr(i, NUM(v[0]), 0, 0, 1); } \
    void glVertexAttrib2##s##v(GLuint i, const T* v) { attr(i, NUM(v[0]), NUM(v[1]), 0, 1); } \
    void glVertexAttrib3##s##v(GLuint i, const T* v) { attr(i, NUM(v[0]), NUM(v[1]), NUM(v[2]), 1); } \
    void glVertexAttrib4##s##v(GLuint i, const T* v) { attr(i, NUM(v[0]), NUM(v[1]), NUM(v[2]), NUM(v[3])); }
ATTRS(GLfloat, f) ATTRS(GLdouble, d) ATTRS(GLshort, s)
#define ATTR4(name, T, k) void glVertexAttrib4##name(GLuint i, const T* v) { attr(i, (float)(v[0] * (k)), (float)(v[1] * (k)), (float)(v[2] * (k)), (float)(v[3] * (k))); }
ATTR4(bv, GLbyte, 1.0f) ATTR4(ubv, GLubyte, 1.0f) ATTR4(usv, GLushort, 1.0f) ATTR4(iv, GLint, 1.0) ATTR4(uiv, GLuint, 1.0)
ATTR4(Nbv, GLbyte, 1.0f / 127.0f) ATTR4(Nubv, GLubyte, 1.0f / 255.0f) ATTR4(Nsv, GLshort, 1.0f / 32767.0f) ATTR4(Nusv, GLushort, 1.0f / 65535.0f) ATTR4(Niv, GLint, 1.0 / 2147483647.0) ATTR4(Nuiv, GLuint, 1.0 / 4294967295.0)
void glVertexAttrib4Nub(GLuint i, GLubyte x, GLubyte y, GLubyte z, GLubyte w) { GLubyte v[4] = { x, y, z, w }; glVertexAttrib4Nubv(i, v); }
void glVertexAttribI1i(GLuint i, GLint x) { attr(i, NUM(x), 0, 0, 1); }
void glVertexAttribI2i(GLuint i, GLint x, GLint y) { attr(i, NUM(x), NUM(y), 0, 1); }
void glVertexAttribI3i(GLuint i, GLint x, GLint y, GLint z) { attr(i, NUM(x), NUM(y), NUM(z), 1); }
void glVertexAttribI4i(GLuint i, GLint x, GLint y, GLint z, GLint w) { attr(i, NUM(x), NUM(y), NUM(z), NUM(w)); }
void glVertexAttribI1ui(GLuint i, GLuint x) { attr(i, NUM(x), 0, 0, 1); }
void glVertexAttribI2ui(GLuint i, GLuint x, GLuint y) { attr(i, NUM(x), NUM(y), 0, 1); }
void glVertexAttribI3ui(GLuint i, GLuint x, GLuint y, GLuint z) { attr(i, NUM(x), NUM(y), NUM(z), 1); }
void glVertexAttribI4ui(GLuint i, GLuint x, GLuint y, GLuint z, GLuint w) { attr(i, NUM(x), NUM(y), NUM(z), NUM(w)); }
void glVertexAttribI4iv(GLuint i, const GLint* v) { glVertexAttrib4iv(i, v); }
void glVertexAttribI4uiv(GLuint i, const GLuint* v) { glVertexAttrib4uiv(i, v); }

/* ---- what gl_ uniforms hold ---- */

enum { B_MV = 1, B_P, B_MVP, B_MV_I, B_P_I, B_MVP_I, B_MV_T, B_P_T, B_MVP_T, B_MV_IT, B_P_IT, B_MVP_IT, B_NORMAL, B_NORMAL_SCALE, B_TEX, B_TEX_I, B_TEX_T, B_TEX_IT,
       B_CLIP, B_DR_NEAR, B_DR_FAR, B_DR_DIFF, B_POINT, B_MATERIAL, B_LIGHT = 32, B_AMBIENT, B_SCENE, B_PRODUCT, B_ENV, B_FOG_COLOR, B_FOG, B_GEN_O, B_GEN_E };

static int member(const char* name, const char* const* list) {
    const char* dot = strrchr(name, '.');
    if (dot) for (int i = 0; list[i]; i++) if (!strcmp(dot + 1, list[i])) return i;
    return 0;
}
int gl_builtin_code(const char* name) {
    static const struct { const char* n; int c; } k[] = {
        { "gl_ModelViewMatrix", B_MV }, { "gl_ProjectionMatrix", B_P }, { "gl_ModelViewProjectionMatrix", B_MVP }, { "gl_ftransformMatrix", B_MVP },
        { "gl_ModelViewMatrixInverse", B_MV_I }, { "gl_ProjectionMatrixInverse", B_P_I }, { "gl_ModelViewProjectionMatrixInverse", B_MVP_I },
        { "gl_ModelViewMatrixTranspose", B_MV_T }, { "gl_ProjectionMatrixTranspose", B_P_T }, { "gl_ModelViewProjectionMatrixTranspose", B_MVP_T },
        { "gl_ModelViewMatrixInverseTranspose", B_MV_IT }, { "gl_ProjectionMatrixInverseTranspose", B_P_IT }, { "gl_ModelViewProjectionMatrixInverseTranspose", B_MVP_IT },
        { "gl_NormalMatrix", B_NORMAL }, { "gl_NormalScale", B_NORMAL_SCALE }, { "gl_TextureMatrix", B_TEX }, { "gl_TextureMatrixInverse", B_TEX_I }, { "gl_TextureMatrixTranspose", B_TEX_T },
        { "gl_TextureMatrixInverseTranspose", B_TEX_IT }, { "gl_ClipPlane", B_CLIP }, { "gl_DepthRange.near", B_DR_NEAR }, { "gl_DepthRange.far", B_DR_FAR }, { "gl_DepthRange.diff", B_DR_DIFF },
        { "gl_LightModel.ambient", B_AMBIENT }, { "gl_FrontLightModelProduct.sceneColor", B_SCENE }, { "gl_BackLightModelProduct.sceneColor", B_SCENE | 1 << 8 },
        { "gl_TextureEnvColor", B_ENV }, { "gl_Fog.color", B_FOG_COLOR } };
    static const char* const point[] = { "size", "sizeMin", "sizeMax", "fadeThresholdSize", "distanceConstantAttenuation", "distanceLinearAttenuation", "distanceQuadraticAttenuation", NULL };
    static const char* const mat[] = { "emission", "ambient", "diffuse", "specular", "shininess", NULL };
    static const char* const light[] = { "ambient", "diffuse", "specular", "position", "halfVector", "spotDirection", "spotExponent", "spotCutoff", "spotCosCutoff", "constantAttenuation", "linearAttenuation", "quadraticAttenuation", NULL };
    static const char* const fog[] = { "color", "density", "start", "end", "scale", NULL };
    for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); i++) if (!strcmp(name, k[i].n)) return k[i].c;
    const char* b = strchr(name, '[');
    int index = b ? atoi(b + 1) : 0;
    if (!strncmp(name, "gl_Point.", 9)) return B_POINT | member(name, point) << 8;
    if (!strncmp(name, "gl_FrontMaterial.", 17)) return B_MATERIAL | member(name, mat) << 8;
    if (!strncmp(name, "gl_BackMaterial.", 16)) return B_MATERIAL | member(name, mat) << 8 | 1 << 16;
    if (!strncmp(name, "gl_LightSource[", 15)) return B_LIGHT | member(name, light) << 8 | index << 16;
    if (!strncmp(name, "gl_FrontLightProduct[", 21)) return B_PRODUCT | member(name, light) << 8 | index << 16;
    if (!strncmp(name, "gl_BackLightProduct[", 20)) return B_PRODUCT | member(name, light) << 8 | index << 16 | 1 << 24;
    if (!strncmp(name, "gl_Fog.", 7)) return B_FOG | member(name, fog) << 8;
    return 0;
}

static void matrix_value(context_t* c, int kind, int index, float m[16]) {
    const float *mv = TOP(c->modelview), *p = TOP(c->projection);
    int which, form;        // 0 mv, 1 p, 2 mvp, 3 texture; 0 plain, 1 inverse, 2 transpose, 3 both
    if (kind >= B_TEX) { which = 3; form = kind - B_TEX; }
    else { which = (kind - B_MV) % 3; form = (kind - B_MV) / 3; }
    if (which == 2) multiply(m, p, mv);
    else memcpy(m, which == 0 ? mv : which == 1 ? p : TOP(c->texture[index & 7]), 64);
    if (form & 1) inverse(m, m);
    if (form & 2) transposed(m, m);
}

void gl_builtins(context_t* c, program_t* p) {
    for (int i = 0; i < p->p.uniform_count; i++) {
        int code = p->builtin[i];
        if (!code) continue;
        const glsl_uniform_t* u = &p->p.uniforms[i];
        int kind = code & 255, sub = (code >> 8) & 255, index = (code >> 16) & 255, back = code >> 24;
        for (int e = 0; e < u->count; e++) {
            float v[16] = { 0 };
            if (kind <= B_MVP_IT || (kind >= B_TEX && kind <= B_TEX_IT)) matrix_value(c, kind, e, v);
            else if (kind == B_NORMAL) {
                float m[16];
                inverse(m, TOP(c->modelview));
                transposed(m, m);
                for (int a = 0; a < 3; a++) for (int b = 0; b < 3; b++) v[a * 3 + b] = m[a * 4 + b];
            } else if (kind == B_NORMAL_SCALE) {
                float m[16];
                inverse(m, TOP(c->modelview));
                float l = sqrtf(m[2] * m[2] + m[6] * m[6] + m[10] * m[10]);
                v[0] = l > 0 ? 1.0f / l : 1.0f;
            } else if (kind == B_CLIP) memcpy(v, c->clip_plane[e], 16);
            else if (kind == B_DR_NEAR) v[0] = c->depth_range[0];
            else if (kind == B_DR_FAR) v[0] = c->depth_range[1];
            else if (kind == B_DR_DIFF) v[0] = c->depth_range[1] - c->depth_range[0];
            else if (kind == B_POINT) { const float q[7] = { c->point_size, c->point_min, c->point_max, c->point_fade, c->point_att[0], c->point_att[1], c->point_att[2] }; v[0] = q[sub]; }
            else if (kind == B_MATERIAL) {
                const material_t* m = &c->material[index & 1];
                if (sub == 4) v[0] = m->shininess;
                else memcpy(v, sub == 0 ? m->emission : sub == 1 ? m->ambient : sub == 2 ? m->diffuse : m->specular, 16);
            } else if (kind == B_LIGHT) {
                const light_t* l = &c->lights[index & 7];
                switch (sub) {
                    case 0: memcpy(v, l->ambient, 16); break;
                    case 1: memcpy(v, l->diffuse, 16); break;
                    case 2: memcpy(v, l->specular, 16); break;
                    case 3: memcpy(v, l->position, 16); break;
                    case 4: {
                        float n = sqrtf(l->position[0] * l->position[0] + l->position[1] * l->position[1] + l->position[2] * l->position[2]);
                        float h[3] = { l->position[0] / (n > 0 ? n : 1), l->position[1] / (n > 0 ? n : 1), l->position[2] / (n > 0 ? n : 1) + 1.0f };
                        n = sqrtf(h[0] * h[0] + h[1] * h[1] + h[2] * h[2]);
                        for (int k = 0; k < 3; k++) v[k] = h[k] / (n > 0 ? n : 1);
                        v[3] = 1;
                        break;
                    }
                    case 5: memcpy(v, l->direction, 12); break;
                    case 6: v[0] = l->exponent; break;
                    case 7: v[0] = l->cutoff; break;
                    case 8: v[0] = l->cutoff == 180.0f ? -1.0f : cosf(l->cutoff * 0.017453292519943295f); break;
                    case 9: v[0] = l->constant; break;
                    case 10: v[0] = l->linear; break;
                    default: v[0] = l->quadratic;
                }
            } else if (kind == B_AMBIENT) memcpy(v, c->light_ambient, 16);
            else if (kind == B_SCENE) { const material_t* m = &c->material[sub]; for (int k = 0; k < 4; k++) v[k] = m->emission[k] + m->ambient[k] * c->light_ambient[k]; v[3] = m->diffuse[3]; }
            else if (kind == B_PRODUCT) {
                const light_t* l = &c->lights[index & 7];
                const material_t* m = &c->material[back & 1];
                for (int k = 0; k < 4; k++) v[k] = sub == 0 ? m->ambient[k] * l->ambient[k] : sub == 1 ? m->diffuse[k] * l->diffuse[k] : m->specular[k] * l->specular[k];
            } else if (kind == B_ENV) memcpy(v, c->env[e & 7].color, 16);
            else if (kind == B_FOG_COLOR) memcpy(v, c->fog_color, 16);
            else if (kind == B_FOG) v[0] = sub == 1 ? c->fog_density : sub == 2 ? c->fog_start : sub == 3 ? c->fog_end : c->fog_end != c->fog_start ? 1.0f / (c->fog_end - c->fog_start) : 0.0f;
            for (int k = 0; k < u->cols; k++) gl_reg_set(p, u->reg + e * u->cols + k, v + k * u->rows, u->rows);
        }
    }
}

/* ---- the fixed pipeline as a program ---- */

typedef struct {
    uint8_t lighting, two_side, local, separate, normalize, rescale, color_material, cm_mode, cm_face, fog, fog_coord, color_sum, flat, points, clip, whole;
    uint8_t light[LIGHTS];          // 1 on, 2 with a position, 4 a spot
    struct { uint8_t on, mode, texture, matrix, replace, gen[4], rgb, a, sr[3], sa[3], or[3], oa[3], scale_rgb, scale_a; } t[FF_UNITS];
} ffkey_t;
typedef struct ff_program { struct ff_program* next; ffkey_t key; program_t* p; int gen[FF_UNITS][4][2]; } ff_t;

static uint8_t source_code(GLint s) { return s == GL_TEXTURE ? 0 : s == GL_CONSTANT ? 1 : s == GL_PRIMARY_COLOR ? 2 : s >= GL_TEXTURE0 && s < GL_TEXTURE0 + 8 ? (uint8_t)(16 + s - GL_TEXTURE0) : 3; }
static uint8_t op_code(GLint o) { return o == GL_ONE_MINUS_SRC_COLOR ? 1 : o == GL_SRC_ALPHA ? 2 : o == GL_ONE_MINUS_SRC_ALPHA ? 3 : 0; }
static uint8_t combine_code(GLint m) { return m == GL_REPLACE ? 0 : m == GL_MODULATE ? 1 : m == GL_ADD ? 2 : m == GL_ADD_SIGNED ? 3 : m == GL_INTERPOLATE ? 4 : m == GL_SUBTRACT ? 5 : m == GL_DOT3_RGB ? 6 : 7; }

static void make_key(context_t* c, ffkey_t* k, bool whole, bool points) {
    memset(k, 0, sizeof(*k));
    k->whole = whole;
    if (c->on.lighting) {
        k->lighting = 1;
        k->two_side = c->two_side;
        k->local = c->local_viewer;
        k->separate = c->separate_specular;
        k->color_material = c->on.color_material;
        if (k->color_material) k->cm_mode = c->color_material_mode == GL_AMBIENT ? 1 : c->color_material_mode == GL_DIFFUSE ? 2 : c->color_material_mode == GL_AMBIENT_AND_DIFFUSE ? 3 : c->color_material_mode == GL_SPECULAR ? 4 : 8;
        if (k->color_material) k->cm_face = c->color_material_face == GL_FRONT ? 1 : c->color_material_face == GL_BACK ? 2 : 3;
        for (int i = 0; i < LIGHTS; i++) if (c->on.light[i]) k->light[i] = (uint8_t)(1 | (c->lights[i].position[3] != 0.0f) << 1 | (c->lights[i].cutoff != 180.0f) << 2);
    }
    k->normalize = c->on.normalize;
    k->rescale = c->on.rescale && !c->on.normalize;
    k->color_sum = c->on.color_sum || (k->lighting && k->separate);
    k->flat = c->shade_model == GL_FLAT;
    if (c->on.fog) { k->fog = c->fog_mode == GL_LINEAR ? 1 : c->fog_mode == GL_EXP2 ? 3 : 2; k->fog_coord = c->fog_coord == GL_FOG_COORD; }
    for (int i = 0; i < 6; i++) if (c->on.clip[i]) k->clip |= (uint8_t)(1 << i);
    k->points = points && (c->point_att[1] != 0 || c->point_att[2] != 0 || c->point_att[0] != 1);
    for (int i = 0; i < FF_UNITS; i++) {
        if (!c->on.texture_2d[i] || !gl_has_image(c->tex[i])) continue;
        const texenv_t* e = &c->env[i];
        const texture_t* t = c->tex[i];
        k->t[i].on = 1;
        k->t[i].texture = t->depth || !t->alpha ? 1 : t->format == GL_ALPHA || (t->format >= GL_ALPHA4 && t->format <= GL_ALPHA16) ? 2 : 0;
        k->t[i].replace = points && c->on.point_sprite && e->coord_replace;
        float id[16];
        identity(id);
        k->t[i].matrix = memcmp(id, TOP(c->texture[i]), 64) != 0;
        for (int j = 0; j < 4; j++) if (e->texgen[j]) k->t[i].gen[j] = e->gen_mode[j] == GL_OBJECT_LINEAR ? 1 : e->gen_mode[j] == GL_SPHERE_MAP ? 3 : e->gen_mode[j] == GL_REFLECTION_MAP ? 4 : e->gen_mode[j] == GL_NORMAL_MAP ? 5 : 2;
        k->t[i].mode = e->mode == GL_REPLACE ? 0 : e->mode == GL_MODULATE ? 1 : e->mode == GL_ADD ? 2 : e->mode == GL_DECAL ? 3 : e->mode == GL_BLEND ? 4 : 5;
        if (k->t[i].mode != 5) continue;
        k->t[i].rgb = combine_code(e->combine_rgb);
        k->t[i].a = combine_code(e->combine_a);
        k->t[i].scale_rgb = (uint8_t)e->scale_rgb;
        k->t[i].scale_a = (uint8_t)e->scale_a;
        for (int j = 0; j < 3; j++) { k->t[i].sr[j] = source_code(e->src_rgb[j]); k->t[i].sa[j] = source_code(e->src_a[j]); k->t[i].or[j] = op_code(e->op_rgb[j]); k->t[i].oa[j] = op_code(e->op_a[j]); }
    }
}

typedef struct { char* s; size_t n, cap; } text_t;
static void add(text_t* t, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
static void add(text_t* t, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int l = vsnprintf(t->s + t->n, t->cap - t->n, fmt, ap);
    va_end(ap);
    if (l > 0) t->n += (size_t)l < t->cap - t->n ? (size_t)l : t->cap - t->n - 1;
}

static void light_side(text_t* t, const ffkey_t* k, bool back) {
    const char* m = back ? "gl_BackMaterial" : "gl_FrontMaterial";
    int cm = k->cm_face & (back ? 2 : 1) ? k->cm_mode : 0;
    add(t, "{ vec3 N = %sn; ", back ? "-" : "");
    add(t, "vec4 ma = %s; vec4 md = %s; ", cm & 1 ? "gl_Color" : back ? "gl_BackMaterial.ambient" : "gl_FrontMaterial.ambient", cm & 2 ? "gl_Color" : back ? "gl_BackMaterial.diffuse" : "gl_FrontMaterial.diffuse");
    add(t, "vec3 sp = vec3(0.0); ");
    if (cm & 4) add(t, "vec3 ms = gl_Color.rgb; "); else add(t, "vec3 ms = %s.specular.rgb; ", m);
    if (cm & 8) add(t, "vec3 col = gl_Color.rgb"); else add(t, "vec3 col = %s.emission.rgb", m);
    add(t, " + ma.rgb * gl_LightModel.ambient.rgb;\n");
    for (int i = 0; i < LIGHTS; i++) {
        if (!k->light[i]) continue;
        add(t, "{ float att = 1.0; ");
        if (k->light[i] & 2) {
            add(t, "vec3 L = gl_LightSource[%d].position.xyz / gl_LightSource[%d].position.w - e.xyz / e.w; float d = length(L); L /= d; ", i, i);
            add(t, "att = 1.0 / (gl_LightSource[%d].constantAttenuation + d * (gl_LightSource[%d].linearAttenuation + d * gl_LightSource[%d].quadraticAttenuation)); ", i, i, i);
        } else add(t, "vec3 L = normalize(gl_LightSource[%d].position.xyz); ", i);
        if (k->light[i] & 4) add(t, "float s = dot(-L, normalize(gl_LightSource[%d].spotDirection)); att *= s >= gl_LightSource[%d].spotCosCutoff ? (gl_LightSource[%d].spotExponent == 0.0 ? 1.0 : pow(s, gl_LightSource[%d].spotExponent)) : 0.0; ", i, i, i, i);
        add(t, "float df = max(dot(N, L), 0.0); vec3 H = normalize(L + %s); ", k->local ? "normalize(-e.xyz)" : "vec3(0.0, 0.0, 1.0)");
        add(t, "float nh = max(dot(N, H), 0.0); float sf = df > 0.0 ? (%s.shininess == 0.0 ? 1.0 : pow(nh, %s.shininess)) : 0.0; ", m, m);
        add(t, "col += att * (ma.rgb * gl_LightSource[%d].ambient.rgb + df * md.rgb * gl_LightSource[%d].diffuse.rgb); sp += att * sf * ms * gl_LightSource[%d].specular.rgb; }\n", i, i, i);
    }
    const char* out = back ? (k->whole ? "ff_back" : "gl_BackColor") : k->whole && k->flat ? "ff_color" : "gl_FrontColor";
    if (k->separate) add(t, "%s = vec4(clamp(col, 0.0, 1.0), clamp(md.a, 0.0, 1.0)); %s = vec4(clamp(sp, 0.0, 1.0), 1.0); }\n", out, back ? (k->whole ? "ff_back2" : "gl_BackSecondaryColor") : "gl_FrontSecondaryColor");
    else add(t, "%s = vec4(clamp(col + sp, 0.0, 1.0), clamp(md.a, 0.0, 1.0)); }\n", out);
}

static void vertex_text(text_t* t, const ffkey_t* k) {
    bool eye = k->clip || k->points || (k->fog && !k->fog_coord), normal = k->lighting;
    for (int i = 0; i < LIGHTS; i++) if (k->light[i] & 2) eye = true;
    if (k->lighting && k->local) eye = true;
    for (int i = 0; i < FF_UNITS; i++) for (int j = 0; j < 4; j++) { if (k->t[i].gen[j] >= 2) eye = true; if (k->t[i].gen[j] >= 3) normal = true; }
    add(t, "#version 130\n");
    if (k->whole && k->flat) add(t, "flat out vec4 ff_color;\n");
    if (k->clip) add(t, "varying vec4 ff_eye;\n");
    if (k->whole && k->two_side && !k->flat) add(t, "varying vec4 ff_back, ff_back2;\n");
    for (int i = 0; i < FF_UNITS; i++) for (int j = 0; j < 4; j++) if (k->t[i].gen[j] == 1 || k->t[i].gen[j] == 2) add(t, "uniform vec4 ff_gen%d%d;\n", i, j);
    add(t, "void main() {\ngl_Position = ftransform();\n");
    if (eye) add(t, "vec4 e = gl_ModelViewMatrix * gl_Vertex;\n");
    if (normal) add(t, "vec3 n = gl_NormalMatrix * gl_Normal;\n");
    if (normal && k->normalize) add(t, "n = normalize(n);\n");
    if (normal && k->rescale) add(t, "n *= gl_NormalScale;\n");
    if (k->clip) add(t, "ff_eye = e;\n");
    if (k->lighting) { light_side(t, k, false); if (k->two_side && !(k->whole && k->flat)) light_side(t, k, true); else if (!k->whole) add(t, "gl_BackColor = gl_FrontColor;%s\n", k->separate ? " gl_BackSecondaryColor = gl_FrontSecondaryColor;" : ""); }
    else {
        if (k->whole && k->flat) add(t, "ff_color = clamp(gl_Color, 0.0, 1.0);\n");
        else add(t, "gl_FrontColor = %sclamp(gl_Color, 0.0, 1.0);\n", k->whole ? "" : "gl_BackColor = ");
        if (k->color_sum || !k->whole) add(t, "gl_FrontSecondaryColor = %sgl_SecondaryColor;\n", k->whole ? "" : "gl_BackSecondaryColor = ");
    }
    for (int i = 0; i < FF_UNITS; i++) {
        if (k->whole ? !k->t[i].on : (i > 0 && !k->t[i].on)) continue;
        bool gen = k->t[i].gen[0] || k->t[i].gen[1] || k->t[i].gen[2] || k->t[i].gen[3];
        if (!gen) { if (k->t[i].matrix || !k->whole) add(t, "gl_TexCoord[%d] = gl_TextureMatrix[%d] * gl_MultiTexCoord%d;\n", i, i, i); else add(t, "gl_TexCoord[%d] = gl_MultiTexCoord%d;\n", i, i); continue; }
        add(t, "{ vec4 g = gl_MultiTexCoord%d; ", i);
        if (k->t[i].gen[0] >= 3 || k->t[i].gen[1] >= 3) add(t, "vec3 u = normalize(e.xyz), r = reflect(u, n); float m = 2.0 * sqrt(r.x * r.x + r.y * r.y + (r.z + 1.0) * (r.z + 1.0)); ");
        for (int j = 0; j < 4; j++) {
            char x = "xyzw"[j];
            switch (k->t[i].gen[j]) {
                case 1: add(t, "g.%c = dot(gl_Vertex, ff_gen%d%d); ", x, i, j); break;
                case 2: add(t, "g.%c = dot(e, ff_gen%d%d); ", x, i, j); break;
                case 3: add(t, "g.%c = r.%c / m + 0.5; ", x, x); break;
                case 4: if (j < 3) add(t, "g.%c = r.%c; ", x, x); break;
                case 5: if (j < 3) add(t, "g.%c = n.%c; ", x, x); break;
            }
        }
        if (k->t[i].matrix) add(t, "gl_TexCoord[%d] = gl_TextureMatrix[%d] * g; }\n", i, i); else add(t, "gl_TexCoord[%d] = g; }\n", i);
    }
    if (k->fog) add(t, k->fog_coord ? "gl_FogFragCoord = gl_FogCoord;\n" : "gl_FogFragCoord = abs(e.z);\n");
    if (k->points) add(t, "float dist = length(e.xyz); gl_PointSize = clamp(gl_Point.size * inversesqrt(gl_Point.distanceConstantAttenuation + dist * (gl_Point.distanceLinearAttenuation + dist * gl_Point.distanceQuadraticAttenuation)), gl_Point.sizeMin, gl_Point.sizeMax);\n");
    add(t, "}\n");
}

static void argument(text_t* t, const ffkey_t* k, int unit, int n, bool alpha) {
    int s = alpha ? k->t[unit].sa[n] : k->t[unit].sr[n], o = alpha ? k->t[unit].oa[n] : k->t[unit].or[n];
    char src[40];
    if (s == 0) snprintf(src, sizeof(src), "t%d", unit);
    else if (s == 1) snprintf(src, sizeof(src), "gl_TextureEnvColor[%d]", unit);
    else if (s == 2) snprintf(src, sizeof(src), "pc");
    else if (s == 3) snprintf(src, sizeof(src), "c");
    else if (k->t[s - 16].on) snprintf(src, sizeof(src), "texture2D(tex%d, gl_TexCoord[%d].xy)", s - 16, s - 16);
    else snprintf(src, sizeof(src), "vec4(1.0)");
    const char* w = alpha ? ".a" : o >= 2 ? ".aaa" : ".rgb";
    if (o & 1) add(t, "(%s - %s%s)", alpha ? "1.0" : "vec3(1.0)", src, w); else add(t, "%s%s", src, w);
}
static void combine(text_t* t, const ffkey_t* k, int i, bool alpha) {
    int f = alpha ? k->t[i].a : k->t[i].rgb;
    if (f >= 6) { add(t, "4.0 * dot("); argument(t, k, i, 0, false); add(t, " - 0.5, "); argument(t, k, i, 1, false); add(t, " - 0.5)"); return; }
    argument(t, k, i, 0, alpha);
    if (!f) return;
    add(t, f == 1 ? " * " : f == 5 ? " - " : f == 4 ? " * " : " + ");
    if (f == 4) { argument(t, k, i, 2, alpha); add(t, " + "); }
    argument(t, k, i, 1, alpha);
    if (f == 3) add(t, " - 0.5");
    if (f == 4) { add(t, " * (1.0 - "); argument(t, k, i, 2, alpha); add(t, ")"); }
}

static void fragment_text(text_t* t, const ffkey_t* k) {
    add(t, "#version 130\n");
    if (k->whole && k->flat) add(t, "flat in vec4 ff_color;\n");
    if (k->clip) add(t, "varying vec4 ff_eye;\n");
    if (k->whole && k->two_side && !k->flat) add(t, "varying vec4 ff_back, ff_back2;\n");
    for (int i = 0; i < FF_UNITS; i++) if (k->t[i].on) add(t, "uniform sampler2D tex%d;\n", i);
    add(t, "void main() {\n");
    for (int i = 0; i < 6; i++) if (k->clip & (1 << i)) add(t, "if (dot(ff_eye, gl_ClipPlane[%d]) < 0.0) discard;\n", i);
    add(t, "vec4 pc = %s, c = pc;\n", !k->whole ? "gl_Color" : k->flat ? "ff_color" : k->two_side ? "gl_FrontFacing ? gl_Color : ff_back" : "gl_Color");
    for (int i = 0; i < FF_UNITS; i++) {
        if (!k->t[i].on) continue;
        if (k->t[i].replace) add(t, "vec4 t%d = texture2D(tex%d, gl_PointCoord);\n", i, i);
        else add(t, "vec4 t%d = texture2DProj(tex%d, gl_TexCoord[%d]);\n", i, i, i);
        int a = k->t[i].texture;        // 0 color and alpha, 1 color only, 2 alpha only
        switch (k->t[i].mode) {
            case 0: add(t, a == 1 ? "c.rgb = t%d.rgb;\n" : a == 2 ? "c.a = t%d.a;\n" : "c = t%d;\n", i); break;
            case 1: add(t, a == 1 ? "c.rgb *= t%d.rgb;\n" : a == 2 ? "c.a *= t%d.a;\n" : "c *= t%d;\n", i); break;
            case 2: if (a != 2) add(t, "c.rgb = min(c.rgb + t%d.rgb, 1.0);\n", i); if (a != 1) add(t, "c.a *= t%d.a;\n", i); break;
            case 3: add(t, "c.rgb = mix(c.rgb, t%d.rgb, t%d.a);\n", i, i); break;
            case 4: if (a != 2) add(t, "c.rgb = mix(c.rgb, gl_TextureEnvColor[%d].rgb, t%d.rgb);\n", i, i); if (a != 1) add(t, "c.a *= t%d.a;\n", i); break;
            default:
                add(t, "{ vec3 cr = clamp((vec3(");
                combine(t, k, i, false);
                add(t, ")) * %d.0, 0.0, 1.0); float ca = ", k->t[i].scale_rgb);
                if (k->t[i].rgb == 7) add(t, "cr.r; ");
                else { add(t, "clamp(("); combine(t, k, i, true); add(t, ") * %d.0, 0.0, 1.0); ", k->t[i].scale_a); }
                add(t, "c = vec4(cr, ca); }\n");
        }
    }
    if (k->color_sum) add(t, "c.rgb = min(c.rgb + %s, 1.0);\n", k->whole && k->two_side && k->separate && !k->flat ? "(gl_FrontFacing ? gl_SecondaryColor.rgb : ff_back2.rgb)" : "gl_SecondaryColor.rgb");
    if (k->fog == 1) add(t, "float f = (gl_Fog.end - gl_FogFragCoord) * gl_Fog.scale;\n");
    else if (k->fog == 2) add(t, "float f = exp(-gl_Fog.density * gl_FogFragCoord);\n");
    else if (k->fog == 3) add(t, "float f = gl_Fog.density * gl_FogFragCoord; f = exp(-f * f);\n");
    if (k->fog) add(t, "c.rgb = mix(gl_Fog.color.rgb, c.rgb, clamp(f, 0.0, 1.0));\n");
    add(t, "gl_FragColor = c;\n}\n");
}

static char* make_text(const ffkey_t* k, int stage) {
    text_t t = { malloc(32768), 0, 32768 };
    if (!t.s) abort();
    t.s[0] = 0;
    if (stage == GLSL_VERTEX) vertex_text(&t, k);
    else fragment_text(&t, k);
    return t.s;
}
char* gl_fixed_source(context_t* c, int stage) { ffkey_t k; make_key(c, &k, false, false); k.clip = 0; return make_text(&k, stage); }

program_t* gl_fixed_program(context_t* c, bool points) {
    ffkey_t k;
    make_key(c, &k, true, points);
    ff_t **at = &c->ff, *f;
    for (; (f = *at); at = &f->next) if (!memcmp(&f->key, &k, sizeof(k))) break;
    if (!f) {
        f = calloc(1, sizeof(*f));
        if (!f) return NULL;
        f->key = k;
        char *vs = make_text(&k, GLSL_VERTEX), *fs = make_text(&k, GLSL_FRAGMENT);
        f->p = gl_internal_program(c, vs, fs);
        free(vs);
        free(fs);
        memset(f->gen, -1, sizeof(f->gen));
        if (f->p)
            for (int i = 0; i < f->p->p.uniform_count; i++) {
                const glsl_uniform_t* u = &f->p->p.uniforms[i];
                if (u->base == GLSL_SAMPLER) f->p->units[u->reg] = u->name[3] - '0';
                else if (!strncmp(u->name, "ff_gen", 6)) f->gen[u->name[6] - '0'][u->name[7] - '0'][0] = u->reg;
            }
    } else *at = f->next;
    f->next = c->ff;            // the last one used comes first
    c->ff = f;
    if (f->p)
        for (int i = 0; i < FF_UNITS; i++) for (int j = 0; j < 4; j++) if (f->gen[i][j][0] >= 0) gl_reg_set(f->p, f->gen[i][j][0], k.t[i].gen[j] == 1 ? c->env[i].gen_object[j] : c->env[i].gen_eye[j], 4);
    return f->p;
}
void gl_fixed_free(context_t* c) { while (c->ff) { ff_t* f = c->ff; c->ff = f->next; if (f->p) gl_program_free(c, f->p); free(f); } }
