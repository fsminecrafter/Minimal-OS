// A Java program with a window: LWJGL 3, as Java games use it (docs/linux-programs.md).
//   java -cp 'lwjgl.jar:...' GlTest [frames]
// Without a number it runs until its window is closed.
import static org.lwjgl.glfw.Callbacks.glfwFreeCallbacks;
import static org.lwjgl.glfw.GLFW.*;
import static org.lwjgl.opengl.GL33C.*;

import java.nio.ByteBuffer;
import org.lwjgl.BufferUtils;
import org.lwjgl.Version;
import org.lwjgl.glfw.GLFWErrorCallback;
import org.lwjgl.opengl.GL;

public class GlTest {
    static final String VS = "#version 330 core\nlayout(location = 0) in vec2 p; uniform float a; out vec3 c;\n"
        + "void main() { c = vec3(p * 0.5 + 0.5, 1.0 - p.x); gl_Position = vec4(p.x * cos(a) - p.y * sin(a), p.x * sin(a) + p.y * cos(a), 0.0, 1.0); }";
    static final String FS = "#version 330 core\nin vec3 c; out vec4 o; void main() { o = vec4(c, 1.0); }";

    static int shader(int type, String text) {
        int s = glCreateShader(type);
        glShaderSource(s, text);
        glCompileShader(s);
        if (glGetShaderi(s, GL_COMPILE_STATUS) == 0) throw new RuntimeException(glGetShaderInfoLog(s));
        return s;
    }

    static boolean draw(long window, int frames) {
        glfwMakeContextCurrent(window);
        GL.createCapabilities();
        glfwSwapInterval(frames > 0 ? 0 : 1);
        System.out.println("GlTest: LWJGL " + Version.getVersion() + ", " + glGetString(GL_RENDERER) + ", " + glGetString(GL_VERSION));
        int p = glCreateProgram();
        glAttachShader(p, shader(GL_VERTEX_SHADER, VS));
        glAttachShader(p, shader(GL_FRAGMENT_SHADER, FS));
        glLinkProgram(p);
        if (glGetProgrami(p, GL_LINK_STATUS) == 0) throw new RuntimeException(glGetProgramInfoLog(p));
        glBindVertexArray(glGenVertexArrays());
        glBindBuffer(GL_ARRAY_BUFFER, glGenBuffers());
        glBufferData(GL_ARRAY_BUFFER, new float[] { -0.7f, -0.7f, 0.7f, -0.7f, 0, 0.8f }, GL_STATIC_DRAW);
        glVertexAttribPointer(0, 2, GL_FLOAT, false, 0, 0);
        glEnableVertexAttribArray(0);
        boolean good = true;
        for (int i = 0; !glfwWindowShouldClose(window) && (frames == 0 || i < frames); i++) {
            glClearColor(0, 0, 0.5f, 1);
            glClear(GL_COLOR_BUFFER_BIT);
            glUseProgram(p);
            glUniform1f(glGetUniformLocation(p, "a"), frames > 0 ? 0 : (float) glfwGetTime());
            glDrawArrays(GL_TRIANGLES, 0, 3);
            if (i == 0) {
                ByteBuffer b = BufferUtils.createByteBuffer(4);
                glReadPixels(1, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, b);
                good &= b.get(0) == 0 && Math.abs((b.get(2) & 255) - 128) < 2;
                glReadPixels(320, 240, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, b);
                good &= Math.abs((b.get(0) & 255) - 128) < 3 && (b.get(2) & 255) > 250;
            }
            glfwSwapBuffers(window);
            if (Thread.currentThread().getName().equals("main")) glfwPollEvents();
        }
        good &= glGetError() == 0;
        glfwMakeContextCurrent(0);
        return good;
    }

    public static void main(String[] args) throws Exception {
        int frames = args.length > 0 ? Integer.parseInt(args[0]) : 0;
        GLFWErrorCallback.createPrint(System.out).set();
        if (!glfwInit()) throw new IllegalStateException("glfwInit");
        glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 3);
        glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
        long window = glfwCreateWindow(640, 480, "Java and LWJGL", 0, 0);
        if (window == 0) throw new IllegalStateException("no window");
        glfwSetKeyCallback(window, (w, key, code, action, mods) -> { if (key == GLFW_KEY_ESCAPE && action == GLFW_RELEASE) glfwSetWindowShouldClose(w, true); });
        boolean[] good = { true };
        if (frames > 0) {       // in a thread of its own, as many games do
            Thread t = new Thread(() -> good[0] = draw(window, frames), "render");
            t.start();
            while (t.isAlive()) { glfwPollEvents(); t.join(10); }
        }
        good[0] &= draw(window, frames);
        glfwFreeCallbacks(window);
        glfwDestroyWindow(window);
        glfwTerminate();
        System.out.println(good[0] ? "GLTEST PASS" : "GLTEST FAIL");
        System.exit(good[0] ? 0 : 1);
    }
}
