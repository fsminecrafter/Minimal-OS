// A Linux program with a window: GLFW and OpenGL, as games use them.
//   glcube              a turning cube. Arrows turn it, F is full screen, G the same with 640 x 480 enlarged, M takes the mouse, Esc ends
//   glcube -n FRAMES    that many frames as fast as it can, then checks the picture and ends
//   glcube -e           prints every event
// gcc -O2 glcube.c -o glcube -I linuxlibs/glfw -I linuxlibs/gl libglfw.so.3 libGL.so.1 -lm
#define GLFW_INCLUDE_NONE
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "gl_api.h"
#include "glfw3.h"

static int events;
static float turn_x = 0.5f, turn_y = 0.7f;

static void on_error(int code, const char* text) { printf("glcube: GLFW error 0x%x: %s\n", code, text); }
static void on_key(GLFWwindow* w, int key, int code, int action, int mods) {
    if (events) printf("key %d code %d action %d mods %d name %s\n", key, code, action, mods, glfwGetKeyName(key, code) ? glfwGetKeyName(key, code) : "-");
    if (action == GLFW_RELEASE) return;
    if (key == GLFW_KEY_ESCAPE) glfwSetWindowShouldClose(w, 1);
    if (key == GLFW_KEY_LEFT) turn_y -= 0.1f;
    if (key == GLFW_KEY_RIGHT) turn_y += 0.1f;
    if (key == GLFW_KEY_UP) turn_x -= 0.1f;
    if (key == GLFW_KEY_DOWN) turn_x += 0.1f;
    if (key == GLFW_KEY_M && action == GLFW_PRESS) glfwSetInputMode(w, GLFW_CURSOR, glfwGetInputMode(w, GLFW_CURSOR) == GLFW_CURSOR_DISABLED ? GLFW_CURSOR_NORMAL : GLFW_CURSOR_DISABLED);
    if (key == GLFW_KEY_G && action == GLFW_PRESS) glfwSetWindowMonitor(w, glfwGetWindowMonitor(w) ? NULL : glfwGetPrimaryMonitor(), 100, 100, 640, 480, GLFW_DONT_CARE);
    if (key == GLFW_KEY_F && action == GLFW_PRESS) {
        const GLFWvidmode* d = glfwGetVideoMode(glfwGetPrimaryMonitor());
        int full = glfwGetWindowMonitor(w) != NULL;
        glfwSetWindowMonitor(w, full ? NULL : glfwGetPrimaryMonitor(), 100, 100, full ? 640 : d->width, full ? 480 : d->height, GLFW_DONT_CARE);
    }
}
static void on_char(GLFWwindow* w, unsigned c) { (void)w; if (events) printf("char %u\n", c); }
static void on_button(GLFWwindow* w, int b, int action, int mods) { double x, y; glfwGetCursorPos(w, &x, &y); if (events) printf("button %d action %d mods %d at %.0f %.0f\n", b, action, mods, x, y); }
static void on_cursor(GLFWwindow* w, double x, double y) { (void)w; if (events) printf("cursor %.0f %.0f\n", x, y); }
static void on_scroll(GLFWwindow* w, double x, double y) { (void)w; if (events) printf("scroll %.0f %.0f\n", x, y); }
static void on_size(GLFWwindow* w, int x, int y) { (void)w; if (events) printf("size %d %d\n", x, y); }
static void on_focus(GLFWwindow* w, int f) { (void)w; if (events) printf("focus %d\n", f); }

static GLuint shader(GLenum type, const char* text) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &text, NULL);
    glCompileShader(s);
    GLint ok;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) { char log[1000]; glGetShaderInfoLog(s, sizeof(log), NULL, log); printf("glcube: %s\n", log); exit(1); }
    return s;
}

static GLFWwindow* window;
static void* check_thread(void* unused) {       // the window belongs to the program, not to a thread
    (void)unused;
    glfwMakeContextCurrent(window);
    glClearColor(0, 1, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    unsigned char p[4] = { 0 };
    glReadPixels(1, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, p);
    glfwSwapBuffers(window);
    glfwMakeContextCurrent(NULL);
    return (void*)(intptr_t)(p[0] == 0 && p[1] == 255 && p[2] == 0 && !glfwGetError(NULL));
}

int main(int argc, char** argv) {
    int frames = 0;
    for (int i = 1; i < argc; i++) { if (!strcmp(argv[i], "-e")) events = 1; if (!strcmp(argv[i], "-n") && i + 1 < argc) frames = atoi(argv[++i]); }
    setvbuf(stdout, NULL, _IOLBF, 0);
    glfwSetErrorCallback(on_error);
    if (!glfwInit()) return 1;
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 3);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
    // The user cannot change this one's size; the program can.
    glfwWindowHint(GLFW_RESIZABLE, GLFW_FALSE);
    GLFWwindow* fixed = glfwCreateWindow(320, 240, "fixed", NULL, NULL);
    int fixed_w = 0, fixed_h = 0;
    if (fixed) { glfwSetWindowSize(fixed, 400, 300); glfwGetWindowSize(fixed, &fixed_w, &fixed_h); }
    if (fixed_w != 400 || fixed_h != 300 || glfwGetWindowAttrib(fixed, GLFW_RESIZABLE)) { printf("GLCUBE FAIL: the window of a fixed size is %d x %d\n", fixed_w, fixed_h); return 1; }
    // Full screen in a size of its own: the program draws that size, the window shows it enlarged.
    fixed_w = fixed_h = 0;
    glfwSetWindowMonitor(fixed, glfwGetPrimaryMonitor(), 0, 0, 320, 200, GLFW_DONT_CARE);
    glfwGetFramebufferSize(fixed, &fixed_w, &fixed_h);
    glfwMakeContextCurrent(fixed);
    glEnable(GL_SCISSOR_TEST);
    glScissor(0, 0, 10, 10);
    for (int i = 0; i < 3; i++) { glClearColor(1, 0, 0, 1); glClear(GL_COLOR_BUFFER_BIT); glfwSwapBuffers(fixed); glfwPollEvents(); }
    unsigned char red[4] = { 0 }, none[4] = { 9 };
    glReadPixels(9, 9, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, red);
    glReadPixels(10, 10, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, none);
    if (fixed_w != 320 || fixed_h != 200 || red[0] != 255 || none[0] || glGetError() || glfwGetError(NULL)) { printf("GLCUBE FAIL: full screen draws %d x %d, %d %d\n", fixed_w, fixed_h, red[0], none[0]); return 1; }
    glfwDestroyWindow(fixed);
    glfwWindowHint(GLFW_RESIZABLE, GLFW_TRUE);
    window = glfwCreateWindow(640, 480, "glcube", NULL, NULL);
    if (!window) return 1;
    glfwSetKeyCallback(window, on_key); glfwSetCharCallback(window, on_char); glfwSetMouseButtonCallback(window, on_button); glfwSetCursorPosCallback(window, on_cursor);
    glfwSetScrollCallback(window, on_scroll); glfwSetFramebufferSizeCallback(window, on_size); glfwSetWindowFocusCallback(window, on_focus);
    glfwMakeContextCurrent(window);
    glfwSwapInterval(frames ? 0 : 1);
    printf("glcube: %s, %s\n", glGetString(GL_RENDERER), glGetString(GL_VERSION));

    static const float face[6][3] = { { 1, 0.3f, 0.2f }, { 0.2f, 0.8f, 0.3f }, { 0.2f, 0.4f, 1 }, { 1, 0.8f, 0.2f }, { 0.8f, 0.3f, 0.9f }, { 0.2f, 0.8f, 0.9f } };
    float v[36 * 8];
    int n = 0;
    for (int f = 0; f < 6; f++) for (int k = 0; k < 6; k++) {
        static const int corner[6][2] = { { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 0 }, { 1, 1 }, { 0, 1 } };
        int a = f / 2, s = f & 1, q = s ? k : 5 - k;
        float p[3];
        p[a] = s ? 1 : -1; p[(a + 1) % 3] = (float)corner[q][0] * 2 - 1; p[(a + 2) % 3] = (float)corner[q][1] * 2 - 1;
        memcpy(v + n, p, 12); memcpy(v + n + 3, face[f], 12); v[n + 6] = (float)corner[q][0]; v[n + 7] = (float)corner[q][1];
        n += 8;
    }
    GLuint va, vb;
    glGenVertexArrays(1, &va); glBindVertexArray(va); glGenBuffers(1, &vb); glBindBuffer(GL_ARRAY_BUFFER, vb); glBufferData(GL_ARRAY_BUFFER, sizeof(v), v, GL_STATIC_DRAW);
    for (int i = 0; i < 3; i++) { glVertexAttribPointer((GLuint)i, i == 2 ? 2 : 3, GL_FLOAT, 0, 32, (void*)(intptr_t)(i * 12)); glEnableVertexAttribArray((GLuint)i); }
    GLuint p = glCreateProgram();
    glAttachShader(p, shader(GL_VERTEX_SHADER, "#version 330 core\nlayout(location = 0) in vec3 pos; layout(location = 1) in vec3 color; layout(location = 2) in vec2 uv; uniform mat4 m; out vec3 c; out vec2 t; void main() { c = color; t = uv; gl_Position = m * vec4(pos, 1.0); }"));
    glAttachShader(p, shader(GL_FRAGMENT_SHADER, "#version 330 core\nin vec3 c; in vec2 t; out vec4 o; void main() { vec2 g = abs(fract(t * 4.0) - 0.5); float line = smoothstep(0.40, 0.46, max(g.x, g.y)); o = vec4(c * (1.0 - 0.6 * line), 1.0); }"));
    glLinkProgram(p);
    GLint ok;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) { puts("glcube: the program does not link"); return 1; }
    glUseProgram(p);
    glEnable(GL_DEPTH_TEST);
    glEnable(GL_CULL_FACE);

    double start = glfwGetTime(), shown = start;
    int count = 0, since = 0;
    while (!glfwWindowShouldClose(window)) {
        int w, h;
        glfwGetFramebufferSize(window, &w, &h);
        glViewport(0, 0, w, h);
        glClearColor(0.08f, 0.09f, 0.12f, 1);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        float t = frames ? 0 : (float)(glfwGetTime() - start) * 0.5f, a = turn_x + t * 0.6f, b = turn_y + t, sx = sinf(a), cx = cosf(a), sy = sinf(b), cy = cosf(b), z = 5, s = 1.8f, r = s * (float)h / (float)w, near = 1, far = 20;
        float f = (far + near) / (near - far), g = 2 * far * near / (near - far);
        float e[3][3] = { { cy, sx * sy, -cx * sy }, { 0, cx, sx }, { sy, -sx * cy, cx * cy } };      // columns
        float m[16];
        for (int i = 0; i < 3; i++) { m[i * 4] = e[i][0] * r; m[i * 4 + 1] = e[i][1] * s; m[i * 4 + 2] = e[i][2] * f; m[i * 4 + 3] = -e[i][2]; }
        m[12] = m[13] = 0; m[14] = -z * f + g; m[15] = z;
        glUniformMatrix4fv(glGetUniformLocation(p, "m"), 1, 0, m);
        glDrawArrays(GL_TRIANGLES, 0, 36);
        count++; since++;
        if (frames && count >= frames) break;
        glfwSwapBuffers(window);
        glfwPollEvents();
        double now = glfwGetTime();
        if (now - shown > 2) { char title[64]; snprintf(title, sizeof(title), "glcube, %.0f frames a second", since / (now - shown)); glfwSetWindowTitle(window, title); if (events) puts(title); shown = now; since = 0; }
    }
    int good = 1;
    if (frames) {
        int w, h;
        glfwGetFramebufferSize(window, &w, &h);
        unsigned char c[4], k[4];
        glReadPixels(2, 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, k);
        glReadPixels(w / 2, h / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, c);
        double d = glfwGetTime() - start;
        good = abs(k[0] - 20) < 3 && abs(k[2] - 31) < 3 && c[0] + c[1] + c[2] > 200 && !glGetError();
        glfwMakeContextCurrent(NULL);
        pthread_t th;
        void* result = NULL;
        pthread_create(&th, NULL, check_thread, NULL);
        pthread_join(th, &result);
        glfwMakeContextCurrent(window);
        glfwSwapBuffers(window);                // still there after that thread ended
        good = good && result && !glfwGetError(NULL);
        printf("glcube: %d frames in %.2f s, corner %d %d %d, middle %d %d %d, %s\n", count, d, k[0], k[1], k[2], c[0], c[1], c[2], good ? "GLCUBE PASS" : "GLCUBE FAIL");
    }
    glfwDestroyWindow(window);
    glfwTerminate();
    return !good;
}
