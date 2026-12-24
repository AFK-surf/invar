package android.opengl;

/** GLES30 as far as Images uploads with it, counting textures: ImagesNowTest's, ahead of android.jar's on its class path. */
public final class GLES30 {
    public static final int GL_NO_ERROR = 0, GL_TEXTURE_2D = 0x0DE1, GL_TEXTURE_MIN_FILTER = 0x2801,
            GL_TEXTURE_MAG_FILTER = 0x2800, GL_TEXTURE_WRAP_S = 0x2802, GL_TEXTURE_WRAP_T = 0x2803, GL_LINEAR = 0x2601,
            GL_CLAMP_TO_EDGE = 0x812F, GL_UNPACK_ALIGNMENT = 0x0CF5, GL_RGBA8 = 0x8058, GL_RGBA = 0x1908,
            GL_UNSIGNED_BYTE = 0x1401;
    public static int uploads;
    /** How many of the next uploads are refused (out of memory). */
    public static int refuseNext;
    private static int next = 1;
    private static int error;

    private GLES30() {}

    public static int glGetError() {
        int e = error;
        error = GL_NO_ERROR;
        return e;
    }

    public static void glGenTextures(int n, int[] t, int at) { t[at] = next++; }

    public static void glDeleteTextures(int n, int[] t, int at) {}

    public static void glBindTexture(int target, int t) {}

    public static void glTexParameteri(int target, int name, int v) {}

    public static void glPixelStorei(int name, int v) {}

    public static void glGenerateMipmap(int target) {}

    public static void glTexImage2D(int target, int level, int internal, int w, int h, int border, int format, int type,
                                    java.nio.Buffer px) {
        if (px.remaining() != w * h * 4) throw new AssertionError("pixels of " + w + "x" + h + ": " + px.remaining());
        uploads++;
        if (refuseNext > 0) {
            refuseNext--;
            error = 0x0505;
        }
    }
}
