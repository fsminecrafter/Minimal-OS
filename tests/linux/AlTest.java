// A Java program with sound: OpenAL through LWJGL 3, as Java games use it. Plays 700 Hz for a second.
import static org.lwjgl.openal.AL11.*;
import static org.lwjgl.openal.ALC11.*;

import java.nio.ByteBuffer;
import java.nio.IntBuffer;
import org.lwjgl.openal.AL;
import org.lwjgl.openal.ALC;

public class AlTest {
    public static void main(String[] args) throws Exception {
        long device = alcOpenDevice((ByteBuffer) null);
        if (device == 0) { System.out.println("ALTEST FAIL: no device"); return; }
        long context = alcCreateContext(device, (IntBuffer) null);
        alcMakeContextCurrent(context);
        AL.createCapabilities(ALC.createCapabilities(device));
        System.out.println("AlTest: " + alGetString(AL_RENDERER) + " " + alGetString(AL_VERSION) + ", " + alcGetString(device, 0x1013));
        short[] wave = new short[32000];
        for (int i = 0; i < wave.length; i++) wave[i] = (short) (12000 * Math.sin(2 * Math.PI * 700 * i / 32000));
        int buffer = alGenBuffers(), source = alGenSources();
        alBufferData(buffer, AL_FORMAT_MONO16, wave, 32000);
        alSourcei(source, AL_BUFFER, buffer);
        long began = System.nanoTime();
        alSourcePlay(source);
        do Thread.sleep(20); while (alGetSourcei(source, AL_SOURCE_STATE) == AL_PLAYING && System.nanoTime() - began < 10e9);
        double took = (System.nanoTime() - began) / 1e9;
        boolean good = alGetError() == 0 && alcGetError(device) == 0 && took > 0.8 && took < 3;
        Thread.sleep(200);                                          // what is still on its way to the speakers
        alcMakeContextCurrent(0);
        alcDestroyContext(context);
        good &= alcCloseDevice(device);
        System.out.println("AlTest: " + took + " s");
        System.out.println(good ? "ALTEST PASS" : "ALTEST FAIL");
    }
}
