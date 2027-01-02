// Pictures drawn with OpenGL. Built twice: with libGL + FarcadeGL (gl_tests), which compares them
// with the files in tests/host/gl/expected, and with Mesa (-DMESA), which writes those files.
//   gl_tests DIR            compare, exit status 1 when one differs
//   gl_tests -w DIR [name]  write the pictures
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "gl_api.h"

#define W 128
#define H 128
static const char* scene;
static int failures;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s: ", scene); printf(__VA_ARGS__); printf(" (line %d)\n", __LINE__); failures++; } } while (0)

static GLuint shader(GLenum type, const char* text) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &text, NULL);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) { char log[1024]; glGetShaderInfoLog(s, sizeof(log), NULL, log); CHECK(0, "compile: %s", log); }
    return s;
}
static GLuint program(const char* vs, const char* fs) {
    GLuint p = glCreateProgram();
    if (vs) glAttachShader(p, shader(GL_VERTEX_SHADER, vs));
    if (fs) glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
    glBindAttribLocation(p, 0, "pos");
    glLinkProgram(p);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) { char log[1024]; glGetProgramInfoLog(p, sizeof(log), NULL, log); CHECK(0, "link: %s", log); }
    glUseProgram(p);
    return p;
}
static GLint loc(const char* name) { GLint p; glGetIntegerv(GL_CURRENT_PROGRAM, &p); return glGetUniformLocation((GLuint)p, name); }
static void quad(float x0, float y0, float x1, float y1) {
    glBegin(GL_QUADS);
    glTexCoord2f(0, 0); glVertex2f(x0, y0);
    glTexCoord2f(1, 0); glVertex2f(x1, y0);
    glTexCoord2f(1, 1); glVertex2f(x1, y1);
    glTexCoord2f(0, 1); glVertex2f(x0, y1);
    glEnd();
}
static GLuint checker(int size, GLenum internal) {
    GLuint t;
    glGenTextures(1, &t);
    glBindTexture(GL_TEXTURE_2D, t);
    uint8_t* p = malloc((size_t)(size * size * 4));
    for (int y = 0; y < size; y++) for (int x = 0; x < size; x++) {
        uint8_t* q = p + (y * size + x) * 4;
        int on = ((x / 4) ^ (y / 4)) & 1;
        q[0] = (uint8_t)(on ? 255 : x * 255 / size); q[1] = (uint8_t)(y * 255 / size); q[2] = on ? 40 : 200; q[3] = (uint8_t)(on ? 255 : 90);
    }
    glTexImage2D(GL_TEXTURE_2D, 0, (GLint)internal, size, size, 0, GL_RGBA, GL_UNSIGNED_BYTE, p);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    free(p);
    return t;
}
static void perspective(float n, float f) { glMatrixMode(GL_PROJECTION); glFrustum(-n * 0.6, n * 0.6, -n * 0.6, n * 0.6, n, f); glMatrixMode(GL_MODELVIEW); }
static void sphere(float r, int n) {
    for (int i = 0; i < n; i++) {
        glBegin(GL_TRIANGLE_STRIP);
        for (int j = 0; j <= 2 * n; j++)
            for (int k = 0; k < 2; k++) {
                float a = (float)(i + 1 - k) * 3.14159265f / (float)n, b = (float)j * 3.14159265f / (float)n;
                float x = sinf(a) * cosf(b), y = cosf(a), z = -sinf(a) * sinf(b);
                glNormal3f(x, y, z);
                glTexCoord2f((float)j / (float)n, (float)(i + 1 - k) / (float)n);
                glVertex3f(x * r, y * r, z * r);
            }
        glEnd();
    }
}

static void s_triangle(void) { glBegin(GL_TRIANGLES); glColor3f(1, 0, 0); glVertex2f(-0.9f, -0.8f); glColor3f(0, 1, 0); glVertex2f(0.8f, -0.7f); glColor3f(0, 0, 1); glVertex2f(0.1f, 0.9f); glEnd(); }
static void s_primitives(void) {
    glColor3ub(255, 200, 0);
    glBegin(GL_TRIANGLE_FAN); glVertex2f(-0.5f, 0.5f); for (int i = 0; i <= 8; i++) { glColor3ub((GLubyte)(i * 30), 200, 90); glVertex2f(-0.5f + 0.4f * cosf((float)i * 0.785f), 0.5f + 0.4f * sinf((float)i * 0.785f)); } glEnd();
    glBegin(GL_QUAD_STRIP); for (int i = 0; i < 5; i++) { glColor3f((float)i / 4, 0.3f, 1); glVertex2f(0.1f + 0.2f * (float)i, 0.2f); glVertex2f(0.1f + 0.2f * (float)i, 0.5f + 0.1f * (float)i); } glEnd();
    glBegin(GL_POLYGON); glColor3f(1, 1, 1); glVertex2f(-0.9f, -0.2f); glVertex2f(-0.8f, -0.9f); glVertex2f(-0.2f, -0.8f); glVertex2f(-0.1f, -0.3f); glVertex2f(-0.5f, -0.1f); glEnd();
    glRectf(0.2f, -0.9f, 0.9f, -0.4f);
}
static void s_lines(void) {
    glBegin(GL_LINES); glColor3f(1, 1, 0); glVertex2f(-0.9f, -0.9f); glVertex2f(0.9f, 0.3f); glVertex2f(-0.9f, 0.1f); glVertex2f(0.9f, 0.1f); glVertex2f(0.1f, -0.9f); glVertex2f(0.1f, 0.9f); glEnd();
    glColor3f(0, 1, 1);
    glBegin(GL_LINE_LOOP); glVertex2f(-0.7f, 0.3f); glVertex2f(-0.2f, 0.4f); glVertex2f(-0.4f, 0.8f); glEnd();
}
static void s_points(void) {
    for (int i = 0; i < 4; i++) { glPointSize((float)(1 + i * 4)); glBegin(GL_POINTS); glColor3f(1, (float)i / 4, 0); glVertex2f(-0.75f + 0.5f * (float)i, 0.5f); glEnd(); }
    glEnable(GL_POINT_SPRITE); checker(8, GL_RGBA); glEnable(GL_TEXTURE_2D); glTexEnvi(GL_POINT_SPRITE, GL_COORD_REPLACE, 1); glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
    glPointSize(48); glBegin(GL_POINTS); glVertex2f(0, -0.4f); glEnd();
}
static void s_depth(void) {
    glEnable(GL_DEPTH_TEST);
    glColor3f(1, 0, 0); glBegin(GL_TRIANGLES); glVertex3f(-0.9f, -0.9f, -0.8f); glVertex3f(0.9f, -0.5f, 0.8f); glVertex3f(-0.3f, 0.9f, 0); glEnd();
    glColor3f(0, 0, 1); glBegin(GL_TRIANGLES); glVertex3f(0.9f, -0.9f, -0.8f); glVertex3f(0.3f, 0.9f, 0); glVertex3f(-0.9f, -0.5f, 0.8f); glEnd();
    glDepthFunc(GL_GREATER); glDepthMask(0); glColor3f(0, 1, 0); quad(-0.6f, -0.3f, 0.6f, 0.3f);
    glDepthFunc(GL_ALWAYS); glDepthRange(0.5, 0.6); glDepthMask(1); glColor3f(1, 1, 0); quad(-1, 0.8f, 1, 1);
    glDepthRange(0, 1); glDepthFunc(GL_LEQUAL); glColor3f(1, 0, 1); glBegin(GL_QUADS); glVertex3f(-1, 0.7f, -1); glVertex3f(1, 0.7f, 1); glVertex3f(1, 1, 1); glVertex3f(-1, 1, -1); glEnd();
}
static void s_cull(void) {
    glEnable(GL_CULL_FACE);
    for (int i = 0; i < 8; i++) {
        glCullFace(i & 1 ? GL_FRONT : GL_BACK); glFrontFace(i & 2 ? GL_CW : GL_CCW); glColor3f((float)(i & 1), (float)((i >> 1) & 1), 1);
        float x = -0.9f + 0.45f * (float)(i & 3), y = i & 4 ? 0.1f : -0.8f;
        glBegin(GL_TRIANGLES); glVertex2f(x, y); if (i & 4) { glVertex2f(x + 0.2f, y + 0.6f); glVertex2f(x + 0.4f, y); } else { glVertex2f(x + 0.4f, y); glVertex2f(x + 0.2f, y + 0.6f); } glEnd();
    }
}
static void s_blend(void) {
    static const GLenum f[][2] = { { GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA }, { GL_ONE, GL_ONE }, { GL_ZERO, GL_SRC_COLOR }, { GL_DST_COLOR, GL_ZERO }, { GL_ONE_MINUS_DST_COLOR, GL_ONE }, { GL_ONE, GL_ONE_MINUS_SRC_ALPHA },
                                   { GL_CONSTANT_COLOR, GL_ONE_MINUS_CONSTANT_ALPHA }, { GL_ONE, GL_ONE }, { GL_ONE, GL_ONE }, { GL_ONE, GL_ONE }, { GL_ONE, GL_ONE }, { GL_SRC_ALPHA, GL_ONE } };
    static const GLenum e[] = { GL_FUNC_ADD, GL_FUNC_ADD, GL_FUNC_ADD, GL_FUNC_ADD, GL_FUNC_ADD, GL_FUNC_ADD, GL_FUNC_ADD, GL_FUNC_SUBTRACT, GL_FUNC_REVERSE_SUBTRACT, GL_MIN, GL_MAX, GL_FUNC_ADD };
    glBegin(GL_QUADS); glColor3f(0.9f, 0.2f, 0.1f); glVertex2f(-1, -1); glVertex2f(1, -1); glColor3f(0.1f, 0.3f, 0.8f); glVertex2f(1, 1); glVertex2f(-1, 1); glEnd();
    glEnable(GL_BLEND); glBlendColor(0.7f, 0.5f, 0.2f, 0.4f);
    for (int i = 0; i < 12; i++) { glBlendFunc(f[i][0], f[i][1]); glBlendEquation(e[i]); glColor4f(0.3f, 0.8f, 0.5f, 0.6f); float x = -0.95f + 0.5f * (float)(i % 4), y = -0.95f + 0.65f * (float)(i / 4); quad(x, y, x + 0.4f, y + 0.55f); }
}
static void s_mask_scissor(void) {
    glColorMask(1, 0, 1, 1); glColor3f(1, 1, 1); quad(-0.9f, -0.9f, 0, 0.9f); glColorMask(1, 1, 1, 1);
    glEnable(GL_SCISSOR_TEST); glScissor(50, 20, 40, 70); glClearColor(0, 0.5f, 0.2f, 1); glClear(GL_COLOR_BUFFER_BIT); glColor3f(1, 1, 0); quad(-0.1f, -1, 0.1f, 1);
    glScissor(100, 100, 10, 10); glColorMask(0, 1, 0, 0); glClearColor(1, 1, 1, 1); glClear(GL_COLOR_BUFFER_BIT); glColorMask(1, 1, 1, 1); glDisable(GL_SCISSOR_TEST);
    glViewport(90, 5, 30, 50); glColor3f(1, 0, 0); quad(-0.8f, -0.8f, 0.8f, 0.8f); glViewport(-20, 90, 60, 60); s_triangle();
}
static void s_texture(void) {
    static const GLenum wrap[] = { GL_REPEAT, GL_CLAMP_TO_EDGE, GL_MIRRORED_REPEAT, GL_REPEAT };
    checker(16, GL_RGBA); glEnable(GL_TEXTURE_2D); glColor3f(1, 1, 1);
    for (int i = 0; i < 4; i++) {
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, (GLint)wrap[i]); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, (GLint)wrap[(i + 1) % 4]);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, i & 1 ? GL_LINEAR : GL_NEAREST);
        glMatrixMode(GL_TEXTURE); glLoadIdentity(); glTranslatef(-0.5f, -0.5f, 0); glScalef(2, 2, 1); glMatrixMode(GL_MODELVIEW);
        float x = i & 1 ? 0.02f : -0.98f, y = i & 2 ? 0.02f : -0.98f; quad(x, y, x + 0.95f, y + 0.95f);
    }
}
// More textures than MOS_GL_TEXTURES_MB has room for: kept packed, unpacked for the draws, and the same after that.
static uint32_t noise(uint32_t* s) { *s = *s * 1664525u + 1013904223u; return *s >> 16; }
static void s_many(void) {
    enum { N = 128 };
    static uint32_t px[36][N * N], back[N * N];
    GLuint name[36];
    glGenTextures(36, name);
    glEnable(GL_TEXTURE_2D); glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA); glColor3f(1, 1, 1);
    for (int i = 0; i < 36; i++) {
        uint32_t s = (uint32_t)i + 1, v = 0xFF808080u;
        for (int k = 0; k < N * N; k++) {       // runs, small and large steps, changing alpha
            uint32_t r = noise(&s);
            if (i % 6 == 5) v = noise(&s) << 16 | r;
            else if (r % 7 == 0) v = (r & 64) ? 0 : 0xFF000000u | noise(&s) << 8 | (r & 255);
            else if (r % 3 == 0) { uint32_t m = r % 5 ? 3 : 15; v = (v & 0xFF000000u) | ((v + ((r & m) << 16 | (r >> 4 & m) << 8 | (r >> 8 & m)) - (m / 2) * 0x010101u) & 0xFFFFFFu); }
            px[i][k] = v;
        }
    }
    for (int i = 0; i < 36; i++) {
        glBindTexture(GL_TEXTURE_2D, name[i]);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, i % 3 ? GL_NEAREST_MIPMAP_NEAREST : GL_NEAREST);
        glTexImage2D(GL_TEXTURE_2D, 0, i % 6 == 3 ? GL_RGB : GL_RGBA, N, N, 0, GL_BGRA, GL_UNSIGNED_BYTE, px[i]);
        if (i % 3 == 1) glGenerateMipmap(GL_TEXTURE_2D);
        if (i % 3 == 2) for (int l = 1; l <= 7; l++) glTexImage2D(GL_TEXTURE_2D, l, GL_RGBA, N >> l, N >> l, 0, GL_BGRA, GL_UNSIGNED_BYTE, px[(i + l) % 36]);
    }
    uint32_t part[64];
    for (int i = 0; i < 64; i++) part[i] = 0xFF00FF00u + (uint32_t)i;
    for (int turn = 0; turn < 2; turn++) {
        for (int i = 0; i < 36; i++) {
            glBindTexture(GL_TEXTURE_2D, name[i]);
            float x = -0.98f + 0.33f * (float)(i % 6), y = -0.98f + 0.33f * (float)(i / 6), u = i % 3 ? 1 : 20.0f / N;
            glBegin(GL_QUADS); glTexCoord2f(0, 0); glVertex2f(x, y); glTexCoord2f(u, 0); glVertex2f(x + 0.3125f, y); glTexCoord2f(u, u); glVertex2f(x + 0.3125f, y + 0.3125f); glTexCoord2f(0, u); glVertex2f(x, y + 0.3125f); glEnd();
        }
        glBindTexture(GL_TEXTURE_2D, name[3]);          // a change of a part, and a new image
        glTexSubImage2D(GL_TEXTURE_2D, 0, 4, 4, 8, 8, GL_BGRA, GL_UNSIGNED_BYTE, part);
        glBindTexture(GL_TEXTURE_2D, name[6]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, N, N, 0, GL_BGRA, GL_UNSIGNED_BYTE, px[7 + turn]);
    }
    for (int i = 0; i < 36; i++) {
        if (i % 6 == 3 || i == 6) continue;
        glBindTexture(GL_TEXTURE_2D, name[i]);
        glGetTexImage(GL_TEXTURE_2D, 0, GL_BGRA, GL_UNSIGNED_BYTE, back);
        CHECK(!memcmp(back, px[i], sizeof(back)), "texture %d has changed", i);
    }
    glDeleteTextures(36, name);
}
static void s_mipmap(void) {
    perspective(1, 50); checker(64, GL_RGBA); glEnable(GL_TEXTURE_2D); glGenerateMipmap(GL_TEXTURE_2D); glColor3f(1, 1, 1);
    static const GLenum f[] = { GL_LINEAR_MIPMAP_NEAREST, GL_NEAREST_MIPMAP_NEAREST };
    for (int i = 0; i < 2; i++) {
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, (GLint)f[i]); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        float y = i ? 1 : -1; glBegin(GL_QUADS); glTexCoord2f(0, 0); glVertex3f(-3, y, -1.5f); glTexCoord2f(4, 0); glVertex3f(3, y, -1.5f); glTexCoord2f(4, 16); glVertex3f(3, y, -30); glTexCoord2f(0, 16); glVertex3f(-3, y, -30); glEnd();
    }
}
static void s_env(void) {
    static const GLenum m[] = { GL_MODULATE, GL_REPLACE, GL_DECAL, GL_BLEND, GL_ADD }; static const GLenum fmt[] = { GL_RGBA, GL_RGB, GL_ALPHA, GL_LUMINANCE, GL_LUMINANCE_ALPHA };
    glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA); glEnable(GL_TEXTURE_2D);
    for (int i = 0; i < 5; i++) { checker(16, fmt[i]); for (int j = 0; j < 5; j++) {
        if (m[j] == GL_DECAL && i > 1) continue;
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, (GLint)m[j]); GLfloat c[4] = { 0.9f, 0.3f, 0.6f, 0.5f }; glTexEnvfv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, c); glColor4f(0.4f, 0.7f, 0.9f, 0.8f);
        float x = -0.98f + 0.4f * (float)i, y = -0.98f + 0.4f * (float)j; quad(x, y, x + 0.35f, y + 0.35f); } }
}
static void s_combine(void) {
    checker(16, GL_RGBA); glEnable(GL_TEXTURE_2D); glActiveTexture(GL_TEXTURE1); checker(8, GL_RGBA); glEnable(GL_TEXTURE_2D);
    static const GLenum f[] = { GL_MODULATE, GL_ADD, GL_ADD_SIGNED, GL_INTERPOLATE, GL_SUBTRACT, GL_DOT3_RGB, GL_REPLACE, GL_MODULATE, GL_INTERPOLATE };
    GLfloat c[4] = { 0.9f, 0.3f, 0.6f, 0.5f }; glTexEnvfv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, c); glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_COMBINE); glColor4f(0.4f, 0.7f, 0.9f, 0.8f);
    for (int i = 0; i < 9; i++) {
        glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, (GLint)f[i]); glTexEnvi(GL_TEXTURE_ENV, GL_SRC1_RGB, i == 7 ? GL_TEXTURE0 : GL_PREVIOUS); glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND0_RGB, i & 1 ? GL_ONE_MINUS_SRC_COLOR : GL_SRC_COLOR); glTexEnvf(GL_TEXTURE_ENV, GL_RGB_SCALE, i == 8 ? 2 : 1);
        float x = -0.98f + 0.66f * (float)(i % 3), y = -0.98f + 0.66f * (float)(i / 3);
        glBegin(GL_QUADS); for (int k = 0; k < 4; k++) { float u = (float)((k == 1) | (k == 2)), v = (float)(k >> 1); glMultiTexCoord2f(GL_TEXTURE0, u, v); glMultiTexCoord2f(GL_TEXTURE1, v, u); glVertex2f(x + 0.6f * u, y + 0.6f * v); } glEnd();
    }
}
static void lights(void) {
    glEnable(GL_LIGHTING); glEnable(GL_LIGHT0); glEnable(GL_LIGHT1); glEnable(GL_LIGHT2); glEnable(GL_DEPTH_TEST); glEnable(GL_NORMALIZE);
    GLfloat p0[] = { 1, 1, 1, 0 }, p1[] = { -2, 1, -2, 1 }, d1[] = { 1, 0.2f, 0.2f, 1 }, p2[] = { 0, 0, 0, 1 }, d2[] = { 0, 1, 0.5f, 1 }, dir[] = { 0.1f, -0.2f, -1 }, sp[] = { 1, 1, 1, 1 }, a[] = { 0.1f, 0.1f, 0.3f, 1 }, em[] = { 0.05f, 0, 0, 1 };
    glLightfv(GL_LIGHT0, GL_POSITION, p0); glLightfv(GL_LIGHT1, GL_POSITION, p1); glLightfv(GL_LIGHT1, GL_DIFFUSE, d1); glLightf(GL_LIGHT1, GL_LINEAR_ATTENUATION, 0.3f); glLightf(GL_LIGHT1, GL_QUADRATIC_ATTENUATION, 0.1f);
    glLightfv(GL_LIGHT2, GL_POSITION, p2); glLightfv(GL_LIGHT2, GL_DIFFUSE, d2); glLightfv(GL_LIGHT2, GL_SPOT_DIRECTION, dir); glLightf(GL_LIGHT2, GL_SPOT_CUTOFF, 12); glLightf(GL_LIGHT2, GL_SPOT_EXPONENT, 8);
    glMaterialfv(GL_FRONT_AND_BACK, GL_SPECULAR, sp); glMaterialf(GL_FRONT_AND_BACK, GL_SHININESS, 20); glMaterialfv(GL_FRONT, GL_AMBIENT, a); glMaterialfv(GL_FRONT, GL_EMISSION, em);
}
static void s_light(void) { perspective(1, 20); lights(); glTranslatef(0, 0, -4); glRotatef(20, 1, 0, 0); glScalef(1.3f, 1.3f, 1.3f); sphere(1.3f, 12); }
static void s_light2(void) {
    perspective(1, 20); lights(); glEnable(GL_COLOR_MATERIAL); glColor3f(0.9f, 0.8f, 0.1f); glLightModeli(GL_LIGHT_MODEL_TWO_SIDE, 1); glLightModeli(GL_LIGHT_MODEL_LOCAL_VIEWER, 1);
    GLfloat bd[] = { 0, 0.3f, 1, 1 }; glColorMaterial(GL_FRONT, GL_DIFFUSE); glColor3f(0.9f, 0.8f, 0.1f); glMaterialfv(GL_BACK, GL_DIFFUSE, bd);
    glTranslatef(0, 0, -3); glRotatef(30, 1, 1, 0); for (int i = 0; i < 2; i++) { glPushMatrix(); glRotatef(180.0f * (float)i, 0, 1, 0); glTranslatef(0.5f, 0, 0.3f * (float)i); glNormal3f(0, 0, 1); glBegin(GL_TRIANGLES); glVertex2f(-1, -1); glVertex2f(1, -1); glVertex2f(0, 1); glEnd(); glPopMatrix(); }
}
static void s_separate(void) { perspective(1, 20); lights(); glLightModeli(GL_LIGHT_MODEL_COLOR_CONTROL, GL_SEPARATE_SPECULAR_COLOR); checker(16, GL_RGB); glEnable(GL_TEXTURE_2D); glTranslatef(0, 0, -4); sphere(1.7f, 12); }
static void s_fog(void) {
    perspective(1, 30); glEnable(GL_FOG); GLfloat c[] = { 0.5f, 0.6f, 0.9f, 1 }; glFogfv(GL_FOG_COLOR, c); glFogf(GL_FOG_START, 2); glFogf(GL_FOG_END, 20); glFogf(GL_FOG_DENSITY, 0.15f);
    static const GLenum m[] = { GL_LINEAR, GL_EXP, GL_EXP2 };
    for (int i = 0; i < 3; i++) { glFogi(GL_FOG_MODE, (GLint)m[i]); glColor3f(1, 0.2f, 0); float x = -3.0f + 2.2f * (float)i; glBegin(GL_QUADS); glVertex3f(x, -1, -2); glVertex3f(x + 1.5f, -1, -2); glVertex3f(x + 1.5f, 4, -25); glVertex3f(x, 4, -25); glEnd(); }
}
static void s_stencil(void) {
    glEnable(GL_STENCIL_TEST); glColorMask(0, 0, 0, 0); glStencilFunc(GL_ALWAYS, 1, 255); glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE); quad(-0.7f, -0.7f, 0.5f, 0.5f);
    glStencilOp(GL_KEEP, GL_KEEP, GL_INCR); quad(-0.3f, -0.3f, 0.9f, 0.9f); glColorMask(1, 1, 1, 1); glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
    for (int i = 0; i < 3; i++) { glStencilFunc(GL_EQUAL, i, 255); glColor3f(i == 0, i == 1, i == 2); quad(-1, -1, 1, 1); }
    glStencilFunc(GL_ALWAYS, 0, 255); glStencilOpSeparate(GL_FRONT, GL_KEEP, GL_KEEP, GL_INVERT); glStencilMask(0x80); glBegin(GL_TRIANGLES); glVertex2f(-0.2f, -0.2f); glVertex2f(0.4f, 0); glVertex2f(0, 0.5f); glEnd();
    glStencilFunc(GL_EQUAL, 0x80, 0x80); glColor3f(1, 1, 1); quad(-1, -1, 1, 1);
}
static void s_alpha_offset(void) {
    checker(16, GL_RGBA); glEnable(GL_TEXTURE_2D); glEnable(GL_ALPHA_TEST); glAlphaFunc(GL_GREATER, 0.5f); glColor4f(1, 1, 1, 1); quad(-0.9f, -0.9f, 0.9f, 0); glDisable(GL_ALPHA_TEST); glDisable(GL_TEXTURE_2D);
    glEnable(GL_DEPTH_TEST); glColor3f(0, 0.6f, 0); glBegin(GL_TRIANGLES); glVertex3f(-0.9f, 0.1f, -0.5f); glVertex3f(0.9f, 0.1f, 0.5f); glVertex3f(0, 0.9f, 0); glEnd();
    glEnable(GL_POLYGON_OFFSET_FILL); glPolygonOffset(-1, -2); glColor3f(1, 1, 0); glBegin(GL_TRIANGLES); glVertex3f(-0.6f, 0.2f, -0.3333f); glVertex3f(0.6f, 0.2f, 0.3333f); glVertex3f(0, 0.7f, 0); glEnd();
}
static void s_flat(void) {
    glShadeModel(GL_FLAT); glBegin(GL_TRIANGLE_STRIP); for (int i = 0; i < 8; i++) { glColor3f((float)(i & 1), (float)((i >> 1) & 1), (float)((i >> 2) & 1)); glVertex2f(-0.9f + 0.25f * (float)i, i & 1 ? 0.8f : -0.1f); } glEnd();
    glBegin(GL_QUADS); for (int i = 0; i < 4; i++) { glColor3f((float)(i == 0), (float)(i == 3), (float)(i == 2)); glVertex2f(-0.5f + (float)((i == 1) | (i == 2)), -0.9f + 0.6f * (float)(i >> 1)); } glEnd();
}
static void s_texgen(void) {
    perspective(1, 20); checker(16, GL_RGB); glEnable(GL_TEXTURE_2D); glTranslatef(0, 0, -4); glRotatef(30, 1, 0, 0); glEnable(GL_TEXTURE_GEN_S); glEnable(GL_TEXTURE_GEN_T); glEnable(GL_DEPTH_TEST);
    GLfloat ps[] = { 1, 0, 0.5f, 0.1f }, pt[] = { 0, 1, 0, 0 };
    for (int i = 0; i < 3; i++) { GLenum m = i == 0 ? GL_OBJECT_LINEAR : i == 1 ? GL_EYE_LINEAR : GL_SPHERE_MAP; glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, (GLint)m); glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, (GLint)m); glTexGenfv(GL_S, GL_OBJECT_PLANE, ps); glTexGenfv(GL_T, GL_OBJECT_PLANE, pt); glTexGenfv(GL_S, GL_EYE_PLANE, ps); glTexGenfv(GL_T, GL_EYE_PLANE, pt);
        glPushMatrix(); glTranslatef(-1.4f + 1.4f * (float)i, 0, 0); sphere(0.7f, 10); glPopMatrix(); }
}
static void s_clip(void) { GLdouble e[] = { 1, 0.5, 0, 0.2 }; glRotatef(20, 0, 0, 1); glClipPlane(GL_CLIP_PLANE0, e); glEnable(GL_CLIP_PLANE0); s_triangle(); }

static const float k_tri[] = { -0.9f, -0.9f, 1, 0, 0,  0.9f, -0.9f, 0, 1, 0,  0.9f, 0.9f, 0, 0, 1,  -0.9f, 0.9f, 1, 1, 1 };
static GLuint buffer(GLenum t, const void* d, size_t n) { GLuint b; glGenBuffers(1, &b); glBindBuffer(t, b); glBufferData(t, (GLsizeiptr)n, d, GL_STATIC_DRAW); return b; }
static void s_vbo330(void) {
    GLuint va; glGenVertexArrays(1, &va); glBindVertexArray(va); buffer(GL_ARRAY_BUFFER, k_tri, sizeof(k_tri)); static const GLushort ix[] = { 9, 0, 1, 2, 0, 2, 3 }; buffer(GL_ELEMENT_ARRAY_BUFFER, ix, sizeof(ix));
    program("#version 330\nlayout(location = 0) in vec2 pos; layout(location = 1) in vec3 col; uniform mat2 rot; out vec3 c; void main() { c = col; gl_Position = vec4(rot * pos, 0, 1); }",
            "#version 330\nin vec3 c; layout(location = 0) out vec4 o; uniform float k[3]; uniform vec4 tint; void main() { vec3 s = vec3(0); for (int i = 0; i < 3; ++i) s[i] = c[i] * k[i]; o = vec4(s, 1) * tint; }");
    float r[] = { 0.8f, 0.3f, -0.3f, 0.8f }, k[] = { 1, 0.5f, 0.8f }; glUniformMatrix2fv(loc("rot"), 1, 0, r); glUniform1fv(loc("k"), 3, k); glUniform1f(loc("k[1]"), 0.9f); glUniform4f(loc("tint"), 1, 1, 0.5f, 1);
    glVertexAttribPointer(0, 2, GL_FLOAT, 0, 20, NULL); glVertexAttribPointer(1, 3, GL_FLOAT, 0, 20, (void*)8); glEnableVertexAttribArray(0); glEnableVertexAttribArray(1);
    glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, (void*)2);
}
static void s_instanced(void) {
    GLuint va; glGenVertexArrays(1, &va); glBindVertexArray(va); buffer(GL_ARRAY_BUFFER, k_tri, sizeof(k_tri));
    program("#version 330\nlayout(location = 0) in vec2 pos; layout(location = 1) in vec3 off; layout(location = 2) in vec4 col; flat out vec4 c; void main() { c = col; gl_Position = vec4(pos * 0.2 + off.xy + vec2(0.1 * gl_InstanceID, 0.05 * gl_VertexID), 0, 1); }",
            "#version 330\nflat in vec4 c; out vec4 o; void main() { o = c; }");
    glVertexAttribPointer(0, 2, GL_FLOAT, 0, 20, NULL); glEnableVertexAttribArray(0);
    static const float off[] = { -0.7f, -0.7f, 0, -0.5f, 0, 0, -0.6f, 0.6f, 0, 0.2f, -0.5f, 0, 0.3f, 0.3f, 0 }; static const GLubyte col[] = { 255, 0, 0, 255, 0, 255, 0, 255, 0, 128, 255, 255 };
    buffer(GL_ARRAY_BUFFER, off, sizeof(off)); glVertexAttribPointer(1, 3, GL_FLOAT, 0, 0, NULL); glEnableVertexAttribArray(1); glVertexAttribDivisor(1, 1);
    buffer(GL_ARRAY_BUFFER, col, sizeof(col)); glVertexAttribPointer(2, GL_BGRA, GL_UNSIGNED_BYTE, 1, 0, NULL); glEnableVertexAttribArray(2); glVertexAttribDivisor(2, 2); glDrawArraysInstanced(GL_TRIANGLE_FAN, 0, 4, 5);
}
static void s_client_arrays(void) {
    static const GLshort v[] = { 0, 0, 100, 0, 100, 100, 0, 100, 50, 150 }; static const GLubyte c[] = { 255, 0, 0, 0, 255, 0, 0, 0, 255, 255, 255, 0, 255, 255, 255 }; static const GLubyte ix[] = { 0, 1, 2, 3, 0, 255, 3, 2, 4 };
    glLoadIdentity(); glOrtho(-20, 130, -20, 170, -1, 1); glEnableClientState(GL_VERTEX_ARRAY); glEnableClientState(GL_COLOR_ARRAY); glVertexPointer(2, GL_SHORT, 0, v); glColorPointer(3, GL_UNSIGNED_BYTE, 0, c);
    glEnable(GL_PRIMITIVE_RESTART); glPrimitiveRestartIndex(255); glDrawElements(GL_TRIANGLE_FAN, 9, GL_UNSIGNED_BYTE, ix); glDisable(GL_PRIMITIVE_RESTART);
    glTranslatef(60, -15, 0); glScalef(0.3f, 0.3f, 1); glDrawElementsBaseVertex(GL_TRIANGLES, 3, GL_UNSIGNED_BYTE, ix, 1);
}
static void s_fbo(void) {
    GLuint fb, tx, rb; glGenFramebuffers(1, &fb); glGenTexturesEXT(1, &tx); glGenRenderbuffers(1, &rb); glBindTexture(GL_TEXTURE_2D, tx); glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 64, 48, 0, GL_BGRA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST); glBindRenderbufferEXT(GL_RENDERBUFFER, rb); glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, 64, 48);
    glBindFramebufferEXT(GL_FRAMEBUFFER, fb); glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tx, 0); glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, rb);
    CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "framebuffer"); CHECK(glIsTextureEXT(tx), "the EXT names do the same");
    glViewport(0, 0, 64, 48); glClearColor(0, 0, 0.3f, 0.5f); glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT); glEnable(GL_SCISSOR_TEST); glScissor(4, 2, 50, 40); glEnable(GL_CULL_FACE); s_depth(); glDisable(GL_CULL_FACE); glDisable(GL_SCISSOR_TEST);
    glEnable(GL_BLEND); glDisable(GL_DEPTH_TEST); glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA); glColor4f(1, 1, 1, 0.4f); quad(-0.5f, 0.1f, 0.2f, 0.6f);
    GLubyte px[4 * 4]; glReadPixels(20, 30, 2, 2, GL_RGBA, GL_UNSIGNED_BYTE, px); glBindFramebufferEXT(GL_FRAMEBUFFER, 0); glViewport(0, 0, W, H); glDisable(GL_BLEND); glEnable(GL_TEXTURE_2D); glColor3f(1, 1, 1); glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE); glClearColor(0.2f, 0.2f, 0.2f, 1); glClear(GL_COLOR_BUFFER_BIT); quad(-0.9f, -0.9f, 0.9f, 0.3f);
    glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA); quad(-0.9f, 0.4f, 0.1f, 0.95f); glDisable(GL_TEXTURE_2D); glDisable(GL_BLEND); glColor4ubv(px); quad(0.3f, 0.5f, 0.9f, 0.9f); glColor3f(px[3] / 255.0f, 0, 0); quad(0.3f, 0.3f, 0.9f, 0.45f);
}
static void s_targets(void) {          // the viewport stays when another target is bound, also where it is smaller than both
    GLuint fb[2], tx[2]; glGenFramebuffers(2, fb); glGenTextures(2, tx); glViewport(0, 0, 64, 48);
    for (int i = 0; i < 2; i++) {
        glBindTexture(GL_TEXTURE_2D, tx[i]); glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 64 << i, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glBindFramebuffer(GL_FRAMEBUFFER, fb[i]); glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tx[i], 0); glClearColor(0, 0, 0.4f, 1); glClear(GL_COLOR_BUFFER_BIT);
    }
    glBindTexture(GL_TEXTURE_2D, 0);
    for (int i = 0; i < 4; i++) { float y = -1 + 0.5f * (float)i; glBindFramebuffer(GL_FRAMEBUFFER, fb[i & 1]); glColor3f(1, (float)i / 3, 0); quad(-1, y, 1, y + 0.4f); }
    glBindFramebuffer(GL_FRAMEBUFFER, 0); glColor3f(0, 1, 1); quad(-1, -1, 1, 1); glViewport(0, 0, W, H); glEnable(GL_TEXTURE_2D); glColor3f(1, 1, 1);
    for (int i = 0; i < 2; i++) { glBindTexture(GL_TEXTURE_2D, tx[i]); quad(-0.9f + (float)i, -0.1f, (float)i - 0.1f, 0.9f); }
}
static void s_blit(void) {
    s_triangle(); GLuint fb, rb; glGenFramebuffers(1, &fb); glGenRenderbuffers(1, &rb); glBindRenderbuffer(GL_RENDERBUFFER, rb); glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, 64, 64); glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fb); glFramebufferRenderbuffer(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb);
    glBlitFramebuffer(20, 10, 84, 74, 0, 0, 64, 64, GL_COLOR_BUFFER_BIT, GL_NEAREST); glBindFramebuffer(GL_FRAMEBUFFER, 0); glClear(GL_COLOR_BUFFER_BIT); glBindFramebuffer(GL_READ_FRAMEBUFFER, fb);
    glBlitFramebuffer(0, 0, 64, 64, 60, 60, 124, 124, GL_COLOR_BUFFER_BIT, GL_NEAREST); glBlitFramebuffer(0, 0, 64, 64, 4, 4, 36, 52, GL_COLOR_BUFFER_BIT, GL_NEAREST); glBlitFramebuffer(0, 0, 32, 64, 120, 50, 56, 4, GL_COLOR_BUFFER_BIT, GL_NEAREST);
}
static void s_copytex(void) {
    s_triangle(); GLuint t; glGenTextures(1, &t); glBindTexture(GL_TEXTURE_2D, t); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glCopyTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 30, 10, 64, 64, 0); glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 5, 40, 40, 30, 20, 10); GLuint red[64]; for (int i = 0; i < 64; i++) red[i] = 0xFF0000FFu; glTexSubImage2D(GL_TEXTURE_2D, 0, 50, 50, 8, 8, GL_RGBA, GL_UNSIGNED_BYTE, red);
    glClear(GL_COLOR_BUFFER_BIT); glEnable(GL_TEXTURE_2D); glColor3f(1, 1, 1); quad(-0.9f, -0.9f, 0.9f, 0.9f);
}
static void s_formats(void) {
    static const struct { GLenum f, t, in; int b; } k[] = { { GL_RGB, GL_UNSIGNED_BYTE, GL_RGB8, 3 }, { GL_BGR, GL_UNSIGNED_BYTE, GL_RGB8, 3 }, { GL_RGB, GL_UNSIGNED_SHORT_5_6_5, GL_RGB, 2 }, { GL_RGBA, GL_UNSIGNED_SHORT_4_4_4_4, GL_RGBA, 2 }, { GL_RGBA, GL_UNSIGNED_SHORT_5_5_5_1, GL_RGBA, 2 }, { GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, GL_RGBA8, 4 }, { GL_BGRA, GL_UNSIGNED_SHORT_1_5_5_5_REV, GL_RGBA, 2 },
        { GL_RED, GL_UNSIGNED_BYTE, GL_R8, 1 }, { GL_RG, GL_UNSIGNED_BYTE, GL_RG8, 2 }, { GL_LUMINANCE, GL_UNSIGNED_BYTE, GL_LUMINANCE8, 1 }, { GL_LUMINANCE_ALPHA, GL_UNSIGNED_BYTE, GL_LUMINANCE8_ALPHA8, 2 }, { GL_RGBA, GL_UNSIGNED_INT_8_8_8_8, GL_RGBA, 4 }, { GL_RGB, GL_UNSIGNED_BYTE_3_3_2, GL_RGB, 1 }, { GL_RGBA, GL_UNSIGNED_INT_2_10_10_10_REV, GL_RGBA, 4 }, { GL_RGBA, GL_UNSIGNED_SHORT, GL_RGBA, 8 }, { GL_ALPHA, GL_UNSIGNED_BYTE, GL_ALPHA8, 1 } };
    GLubyte d[8 * 8 * 8 + 64]; unsigned s = 1; for (size_t i = 0; i < sizeof(d); i++) { s = s * 1103515245u + 12345u; d[i] = (GLubyte)(s >> 16); }
    glEnable(GL_TEXTURE_2D); glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE); glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ZERO); glPixelStorei(GL_UNPACK_ALIGNMENT, 2);
    for (int i = 0; i < 16; i++) { GLuint t; glGenTextures(1, &t); glBindTexture(GL_TEXTURE_2D, t); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 8); glPixelStorei(GL_UNPACK_SKIP_PIXELS, 1); glPixelStorei(GL_UNPACK_SKIP_ROWS, 2); glTexImage2D(GL_TEXTURE_2D, 0, (GLint)k[i].in, 5, 5, 0, k[i].f, k[i].t, d); glColor4f(0.5f, 0.6f, 0.7f, 1); float x = -1 + 0.5f * (float)(i & 3), y = -1 + 0.5f * (float)(i >> 2); quad(x, y, x + 0.45f, y + 0.45f); }
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0); glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0); glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
}
static void s_dxt(void) {
    GLubyte d[256]; unsigned s = 7; for (int i = 0; i < 256; i++) { s = s * 1103515245u + 12345u; d[i] = (GLubyte)(s >> 16); } glEnable(GL_TEXTURE_2D); glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE); glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ZERO);
    for (int i = 0; i < 4; i++) { GLuint t; glGenTextures(1, &t); glBindTexture(GL_TEXTURE_2D, t); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST); glCompressedTexImage2D(GL_TEXTURE_2D, 0, GL_COMPRESSED_RGB_S3TC_DXT1_EXT + (GLenum)i, 16, 16, 0, i < 2 ? 128 : 256, d); float x = i & 1 ? 0 : -1, y = i & 2 ? 0 : -1; quad(x, y, x + 0.95f, y + 0.95f); }
}
static void s_mandel(void) {
    program("#version 120\nvarying vec2 p; void main() { gl_Position = gl_Vertex; p = gl_Vertex.xy * 1.4 - vec2(0.6, 0.0); }",
            "#version 120\nvarying vec2 p; uniform int limit; void main() { vec2 z = vec2(0.0); int n = 0; while (n < limit) { z = vec2(z.x * z.x - z.y * z.y, 2.0 * z.x * z.y) + p; if (dot(z, z) > 4.0) break; n++; } float t = float(n) / float(limit); gl_FragColor = vec4(t, t * t, n == limit ? 0.0 : sqrt(t), 1.0); }");
    glUniform1i(loc("limit"), 24); quad(-1, -1, 1, 1);
}
static void s_shader_math(void) {
    program("#version 330 compatibility\nout vec2 p; void main() { gl_Position = gl_Vertex; p = gl_Vertex.xy; }",
            "#version 330\nin vec2 p; out vec4 o; struct S { vec3 a; float b[4]; }; const vec3 tab[4] = vec3[4](vec3(1, 0, 0), vec3(0, 1, 0), vec3(0, 0, 1), vec3(1, 1, 0));\n"
            "float h(vec2 v) { return fract(sin(dot(floor(v), vec2(12.9898, 4.1414))) * 43.5); } mat3 rot(float a) { float c = cos(a), s = sin(a); return mat3(c, s, 0, -s, c, 0, 0, 0, 1); }\n"
            "void split(in float x, out int i, inout vec3 acc) { i = int(floor(x)); acc += 0.1 * vec3(x - float(i)); }\n"
            "void main() { S s; s.a = vec3(p, 0.5); for (int i = 0; i < 4; i++) s.b[i] = float(i) * 0.1; int cell = int(mod(floor(p.x * 4.0) + 8.0, 4.0)); vec3 c = tab[cell] * s.b[cell] * 2.0; int k; split(p.y * 3.0, k, c);\n"
            " switch (k) { case -3: c.r += 0.5; break; case -2: c.g += 0.5; case -1: c.b += 0.3; break; case 0: discard; default: c *= 1.5; } vec3 r = rot(p.x * 3.0) * s.a; c += 0.2 * abs(r); c = mix(c, c.zyx, step(0.0, p.x * p.y)); uint u = uint(k + 5); u = (u << 2u) | 1u; if ((u & 8u) != 0u) c.g += 0.2; c += 0.1 * smoothstep(0.2, 0.8, length(p));\n"
            " mat3 m = inverse(rot(0.7)) * rot(0.7); c *= m[0][0] * determinant(rot(1.0)); c.r += float(k / 2) * 0.1 + float(7 % 4) * 0.02; bvec3 b = greaterThan(c, vec3(0.9)); if (any(b)) c *= 0.9; o = vec4(c, all(b) ? 0.0 : 1.0); }");
    quad(-1, -1, 1, 1);
}
static void s_deriv(void) {
    program("#version 120\nvarying vec2 p; void main() { gl_Position = gl_ModelViewProjectionMatrix * gl_Vertex; p = gl_MultiTexCoord0.xy; }",
            "#version 120\nvarying vec2 p; void main() { vec2 q = p * 8.0; vec2 w = fwidth(q); vec2 g = abs(fract(q - 0.5) - 0.5) / w; float l = min(min(g.x, g.y), 1.0); gl_FragColor = vec4(l, dFdx(p.x) * 30.0, dFdy(p.y) * 30.0, 1.0); }");
    glRotatef(15, 0, 0, 1); quad(-0.8f, -0.8f, 0.8f, 0.8f);
}
static void s_ubo(void) {
    GLuint p = program("#version 330 compatibility\nlayout(std140) uniform B { float a; vec3 v; int n; mat4 m; vec4 arr[3]; bool flag; float f[2]; }; out vec4 c; void main() { gl_Position = m * gl_Vertex; c = arr[n] + vec4(v * a, 0) + (flag ? vec4(f[1]) : vec4(0)); }", "#version 330\nin vec4 c; out vec4 o; void main() { o = c; }");
    union { float f[64]; int i[64]; } d; memset(&d, 0, sizeof(d)); GLuint b = glGetUniformBlockIndex(p, "B"); glUniformBlockBinding(p, b, 3); GLint size; glGetActiveUniformBlockiv(p, b, GL_UNIFORM_BLOCK_DATA_SIZE, &size);
    const GLchar* names[] = { "a", "v", "n", "m", "arr", "flag", "f" }; GLuint ix[7]; GLint at[7]; glGetUniformIndices(p, 7, names, ix); glGetActiveUniformsiv(p, 7, ix, GL_UNIFORM_OFFSET, at); CHECK(at[0] == 0 && at[1] == 16 && at[2] == 28 && at[3] == 32 && at[4] == 96 && at[5] == 144 && at[6] == 160, "std140 offsets %d %d %d %d %d %d %d", at[0], at[1], at[2], at[3], at[4], at[5], at[6]); CHECK(size == 192, "block size %d", size);
    d.f[0] = 0.5f; d.f[4] = 0.4f; d.f[5] = 0.2f; d.i[7] = 2; d.f[8] = 0.7f; d.f[13] = 0.7f; d.f[18] = d.f[23] = 1; d.f[20] = 0.2f; d.f[32] = 0.1f; d.f[33] = 0.5f; d.f[34] = 0.3f; d.i[36] = 1; d.f[44] = 0.15f;
    GLuint bo; glGenBuffers(1, &bo); glBindBuffer(GL_UNIFORM_BUFFER, bo); glBufferData(GL_UNIFORM_BUFFER, 512, NULL, GL_DYNAMIC_DRAW); glBufferSubData(GL_UNIFORM_BUFFER, 256, 192, &d); glBindBufferRange(GL_UNIFORM_BUFFER, 3, bo, 256, 192); quad(-1, -1, 1, 1);
}
static void s_half_programs(void) {     // one shader with the fixed pipeline for the other half
    checker(16, GL_RGBA); glEnable(GL_TEXTURE_2D); program(NULL, "uniform sampler2D t; void main() { gl_FragColor = texture2D(t, gl_TexCoord[0].st).bgra * gl_Color; }"); glColor3f(1, 1, 0.5f); quad(-0.9f, -0.9f, 0, 0.9f);
    program("void main() { gl_Position = ftransform() * vec4(1.0, 0.5, 1.0, 1.0); gl_FrontColor = gl_Color.gbra; gl_TexCoord[0] = gl_MultiTexCoord0 * 2.0; }", NULL); quad(0.1f, -0.9f, 0.9f, 0.9f); glUseProgram(0);
}
static void s_shadow(void) {
    GLuint t; glGenTextures(1, &t); glBindTexture(GL_TEXTURE_2D, t); float d[64]; for (int i = 0; i < 64; i++) d[i] = (float)i / 63.0f; glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT24, 8, 8, 0, GL_DEPTH_COMPONENT, GL_FLOAT, d);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
    program("varying vec3 p; void main() { gl_Position = gl_Vertex; p = vec3(gl_MultiTexCoord0.xy, gl_MultiTexCoord0.x); }", "uniform sampler2DShadow s; varying vec3 p; void main() { gl_FragColor = vec4(shadow2D(s, p).rrr, 1.0); }"); quad(-0.9f, -0.9f, 0.9f, 0.9f);
}
static void s_texfetch(void) {
    checker(16, GL_RGBA); glGenerateMipmap(GL_TEXTURE_2D); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    program("#version 330 compatibility\nout vec2 p; void main() { gl_Position = gl_Vertex; p = gl_MultiTexCoord0.xy; }", "#version 330\nin vec2 p; out vec4 o; uniform sampler2D t; void main() { ivec2 s = textureSize(t, 1); if (p.y < 0.5) o = texelFetch(t, ivec2(p * vec2(s)), 1); else o = textureLod(t, p, p.x * 4.0); o.r += float(s.x) * 0.01; o.a = 1.0; }"); quad(-1, -1, 1, 1);
}
static void s_fragdepth(void) { glEnable(GL_DEPTH_TEST); program("varying vec2 p; void main() { gl_Position = gl_Vertex; p = gl_Vertex.xy; gl_FrontColor = gl_Color; }", "varying vec2 p; void main() { gl_FragColor = gl_Color; gl_FragDepth = 0.5 + 0.4 * sin(p.x * 6.0) * gl_Color.r + 0.3 * p.y * gl_Color.g; }"); glColor3f(1, 0, 0); quad(-1, -1, 1, 1); glColor3f(0, 1, 0); quad(-1, -1, 1, 1); }
static void s_fragcoord(void) { program("void main() { gl_Position = gl_Vertex; }", "void main() { gl_FragColor = vec4(gl_FragCoord.xy / 128.0, gl_FrontFacing ? 1.0 : 0.3, 1.0); }"); quad(-1, -1, 0, 1); quad(1, -1, 0.1f, 1); }
static void s_dynamic(void) {          // one buffer that changes between draws
    GLuint b; glGenBuffers(1, &b); glBindBuffer(GL_ARRAY_BUFFER, b); glBufferData(GL_ARRAY_BUFFER, 64, NULL, GL_STREAM_DRAW); glEnableClientState(GL_VERTEX_ARRAY); glVertexPointer(2, GL_FLOAT, 0, NULL);
    for (int i = 0; i < 16; i++) { float x = -0.95f + 0.48f * (float)(i & 3), y = -0.95f + 0.48f * (float)(i >> 2); float v[] = { x, y, x + 0.4f, y, x + 0.4f, y + 0.4f, x, y + 0.4f }; if (i & 1) { float* p = glMapBuffer(GL_ARRAY_BUFFER, GL_WRITE_ONLY); memcpy(p, v, 32); glUnmapBuffer(GL_ARRAY_BUFFER); } else glBufferSubData(GL_ARRAY_BUFFER, 0, 32, v); glColor3f((float)(i & 3) / 3, (float)(i >> 2) / 3, 1); glDrawArrays(GL_QUADS, 0, 4); }
}

static const struct { const char* name; void (*draw)(void); int allowed; } k_scenes[] = {     // allowed: pixels that may differ
    { "triangle", s_triangle, 60 }, { "primitives", s_primitives, 60 }, { "lines", s_lines, 60 }, { "points", s_points, 60 }, { "depth", s_depth, 60 }, { "cull", s_cull, 60 }, { "blend", s_blend, 60 }, { "mask_scissor", s_mask_scissor, 60 },
    { "texture", s_texture, 100 }, { "mipmap", s_mipmap, 900 }, { "many", s_many, 150 }, { "env", s_env, 60 }, { "combine", s_combine, 60 }, { "light", s_light, 100 }, { "light2", s_light2, 60 }, { "separate", s_separate, 200 }, { "fog", s_fog, 60 }, { "stencil", s_stencil, 60 },
    { "alpha_offset", s_alpha_offset, 60 }, { "flat", s_flat, 60 }, { "texgen", s_texgen, 200 }, { "clip", s_clip, 100 }, { "vbo330", s_vbo330, 60 }, { "instanced", s_instanced, 60 }, { "client_arrays", s_client_arrays, 60 }, { "fbo", s_fbo, 60 }, { "targets", s_targets, 60 }, { "blit", s_blit, 200 },
    { "copytex", s_copytex, 60 }, { "formats", s_formats, 60 }, { "dxt", s_dxt, 60 }, { "mandel", s_mandel, 200 }, { "shader_math", s_shader_math, 100 }, { "deriv", s_deriv, 300 }, { "ubo", s_ubo, 60 }, { "half_programs", s_half_programs, 60 }, { "shadow", s_shadow, 60 },
    { "texfetch", s_texfetch, 100 }, { "fragdepth", s_fragdepth, 60 }, { "fragcoord", s_fragcoord, 60 }, { "dynamic", s_dynamic, 60 } };

#ifdef MESA
typedef struct osmesa_context* OSMesaContext;
OSMesaContext OSMesaCreateContextExt(GLenum format, GLint depth, GLint stencil, GLint accum, OSMesaContext share);
GLboolean OSMesaMakeCurrent(OSMesaContext c, void* buffer, GLenum type, GLsizei w, GLsizei h);
static uint32_t k_screen[W * H];
static void context(void) { OSMesaContext c = OSMesaCreateContextExt(GL_RGBA, 24, 8, 0, NULL); if (!c || !OSMesaMakeCurrent(c, k_screen, GL_UNSIGNED_BYTE, W, H)) { puts("no context"); exit(1); } }
#else
#include "mosgl.h"
static void context(void) { mosgl_context_t* old = mosgl_current(); mosgl_make_current(NULL); mosgl_destroy(old); mosgl_context_t* c = mosgl_create(0, W, H, NULL); if (!c) { puts("no context"); exit(1); } mosgl_make_current(c); }
#endif

static uint8_t image[W * H * 4], want[W * H * 3];

int main(int argc, char** argv) {
    bool write = argc > 2 && !strcmp(argv[1], "-w");
    const char *dir = write ? argv[2] : argc > 1 ? argv[1] : ".", *only = write ? argv[3] : argc > 2 ? argv[2] : NULL;
    setenv("MOS_GL_TEXTURES_MB", "1", 1);
    for (size_t i = 0; i < sizeof(k_scenes) / sizeof(k_scenes[0]); i++) {
        scene = k_scenes[i].name;
        if (only && strcmp(only, scene)) continue;
        context();
        glClearColor(0.1f, 0.1f, 0.1f, 1);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
        k_scenes[i].draw();
        glUseProgram(0);
        memset(image, 0, sizeof(image));
        glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, image);
        GLenum e = glGetError();
        CHECK(!e, "GL error 0x%x", e);
        char path[512];
        snprintf(path, sizeof(path), "%s/%s.ppm", dir, scene);
        FILE* f = fopen(path, write ? "wb" : "rb");
        if (!f) { CHECK(0, "cannot open %s", path); continue; }
        if (write) {
            fprintf(f, "P6\n%d %d\n255\n", W, H);
            for (int y = H - 1; y >= 0; y--) for (int x = 0; x < W; x++) fwrite(image + (y * W + x) * 4, 1, 3, f);
        } else {
            int w, h, bad = 0, worst = 0;
            if (fscanf(f, "P6 %d %d 255", &w, &h) != 2 || w != W || h != H || fgetc(f) < 0 || fread(want, 3, W * H, f) != W * H) { CHECK(0, "bad file %s", path); fclose(f); continue; }
            for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) {
                int d = 0;
                for (int k = 0; k < 3; k++) { int v = abs(want[(y * W + x) * 3 + k] - image[((H - 1 - y) * W + x) * 4 + k]); if (v > d) d = v; }
                if (d > 6) bad++;
                if (d > worst) worst = d;
            }
            if (bad > k_scenes[i].allowed) CHECK(0, "%d of %d pixels differ (worst %d)", bad, W * H, worst);
            else if (getenv("VERBOSE")) printf("ok %s: %d pixels differ (worst %d)\n", scene, bad, worst);
        }
        fclose(f);
    }
    if (!failures) puts("gl_tests: PASS");
    return failures != 0;
}
