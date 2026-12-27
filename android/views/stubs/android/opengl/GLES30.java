package android.opengl;

import java.nio.Buffer;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Deque;
import java.util.HashMap;
import java.util.List;
import java.util.Map;

public final class GLES30 {
    public static final int GL_NO_ERROR = 0;
    public static final int GL_TRIANGLES = 0x0004;
    public static final int GL_BLEND = 0x0BE2;
    public static final int GL_SCISSOR_TEST = 0x0C11;
    public static final int GL_UNPACK_ROW_LENGTH = 0x0CF2;
    public static final int GL_TEXTURE_2D = 0x0DE1;
    public static final int GL_UNSIGNED_BYTE = 0x1401;
    public static final int GL_RGBA = 0x1908;
    public static final int GL_TEXTURE0 = 0x84C0;
    public static final int GL_TEXTURE1 = 0x84C1;
    public static final int GL_TEXTURE3 = 0x84C3;
    public static final int GL_FRAGMENT_SHADER = 0x8B30;
    public static final int GL_VERTEX_SHADER = 0x8B31;
    public static final int GL_COMPILE_STATUS = 0x8B81;
    public static final int GL_LINK_STATUS = 0x8B82;
    public static final int GL_FRAMEBUFFER_COMPLETE = 0x8CD5;
    public static final int GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT = 0x8CD6;
    public static final int GL_COLOR_ATTACHMENT0 = 0x8CE0;
    public static final int GL_FRAMEBUFFER = 0x8D40;
    public static final int GL_SYNC_GPU_COMMANDS_COMPLETE = 0x9117;
    public static final int GL_SYNC_FLUSH_COMMANDS_BIT = 0x0001;
    public static final int GL_ALREADY_SIGNALED = 0x911A;
    public static final int GL_TIMEOUT_EXPIRED = 0x911B;
    public static final int GL_CONDITION_SATISFIED = 0x911C;
    public static final int GL_WAIT_FAILED = 0x911D;

    private static int nextObj = 1;
    private static long nextSync = 100L;
    private static final Map<Long, Integer> syncCtx = new HashMap<>();
    private static final Map<Integer, Integer> liveTexCtx = new HashMap<>();
    private static final Deque<Integer> waitScript = new ArrayDeque<>();

    public static int currentContext;
    public static int defaultWaitStatus = GL_CONDITION_SATISFIED;
    public static boolean fenceReturnZero;
    public static int fbStatusOverride = GL_FRAMEBUFFER_COMPLETE;
    public static int finishCount;
    public static int flushCount;
    public static int waitCalls;
    public static int blockingWaitCalls;
    public static int deleteSyncCalls;
    public static int deleteTexCalls;
    public static int wrongCtxOps;
    public static int drawCalls;
    public static int uploadCalls;
    public static Buffer lastUploadBuffer;
    public static Runnable onDraw;
    public static final List<Integer> lastDeletedTextures = new ArrayList<>();

    private GLES30() {}

    public static void reset() {
        nextObj = 1;
        nextSync = 100L;
        syncCtx.clear();
        liveTexCtx.clear();
        waitScript.clear();
        defaultWaitStatus = GL_CONDITION_SATISFIED;
        fenceReturnZero = false;
        fbStatusOverride = GL_FRAMEBUFFER_COMPLETE;
        finishCount = 0;
        flushCount = 0;
        waitCalls = 0;
        blockingWaitCalls = 0;
        deleteSyncCalls = 0;
        deleteTexCalls = 0;
        wrongCtxOps = 0;
        drawCalls = 0;
        uploadCalls = 0;
        lastUploadBuffer = null;
        onDraw = null;
        lastDeletedTextures.clear();
    }

    public static void queueWaitStatus(int status) {
        waitScript.addLast(status);
    }

    public static int allocTextureForCurrentCtx() {
        int id = nextObj++;
        liveTexCtx.put(id, currentContext);
        return id;
    }

    public static boolean hasLiveTexture(int id) {
        return liveTexCtx.containsKey(id);
    }

    public static int liveSyncCount() {
        return syncCtx.size();
    }

    public static int liveTextureCountForCurrentCtx() {
        int cur = currentContext;
        int n = 0;
        for (int ctx : liveTexCtx.values()) {
            if (ctx == cur) n++;
        }
        return n;
    }

    public static void clearContextHandles() {
        nextObj = 1;
        syncCtx.clear();
        liveTexCtx.clear();
    }

    public static int glCreateShader(int type) { return nextObj++; }
    public static void glShaderSource(int shader, String src) {}
    public static void glCompileShader(int shader) {}
    public static void glGetShaderiv(int shader, int pname, int[] params, int offset) { params[offset] = 1; }
    public static String glGetShaderInfoLog(int shader) { return ""; }
    public static void glDeleteShader(int shader) {}

    public static int glCreateProgram() { return nextObj++; }
    public static void glAttachShader(int program, int shader) {}
    public static void glLinkProgram(int program) {}
    public static void glGetProgramiv(int program, int pname, int[] params, int offset) { params[offset] = 1; }
    public static String glGetProgramInfoLog(int program) { return ""; }
    public static void glDeleteProgram(int program) {}
    public static int glGetUniformLocation(int program, String name) { return 1; }
    public static void glUseProgram(int program) {}
    public static void glUniform1i(int loc, int v) {}
    public static void glUniformMatrix4fv(int loc, int count, boolean transpose, float[] value, int offset) {}

    public static void glGenFramebuffers(int n, int[] fbs, int offset) {
        for (int i = 0; i < n; i++) fbs[offset + i] = nextObj++;
    }

    public static void glBindFramebuffer(int target, int fb) {}
    public static void glFramebufferTexture2D(int target, int att, int textarget, int tex, int level) {}
    public static int glCheckFramebufferStatus(int target) { return fbStatusOverride; }

    public static void glViewport(int x, int y, int w, int h) {}
    public static void glDisable(int cap) {}
    public static void glEnable(int cap) {}
    public static void glActiveTexture(int unit) {}
    public static void glBindTexture(int target, int tex) {}
    public static void glBindVertexArray(int vao) {}

    public static void glDrawArrays(int mode, int first, int count) {
        drawCalls++;
        if (onDraw != null) {
            Runnable hook = onDraw;
            onDraw = null;
            hook.run();
        }
    }

    public static void glPixelStorei(int pname, int param) {}

    public static void glTexSubImage2D(int target, int level, int x, int y, int w, int h,
                                       int format, int type, Buffer pixels) {
        uploadCalls++;
        lastUploadBuffer = pixels;
    }

    public static void glDeleteTextures(int n, int[] texs, int offset) {
        int cur = currentContext;
        for (int i = 0; i < n; i++) {
            int id = texs[offset + i];
            deleteTexCalls++;
            lastDeletedTextures.add(id);
            Integer owner = liveTexCtx.remove(id);
            if (owner == null || owner != cur) wrongCtxOps++;
        }
    }

    public static long glFenceSync(int condition, int flags) {
        if (fenceReturnZero) return 0L;
        long h = nextSync++;
        syncCtx.put(h, currentContext);
        return h;
    }

    public static void glFlush() {
        flushCount++;
    }

    public static void glFinish() {
        finishCount++;
    }

    public static int glClientWaitSync(long sync, int flags, long timeout) {
        waitCalls++;
        if (timeout > 0L) blockingWaitCalls++;
        Integer owner = syncCtx.get(sync);
        if (owner == null || owner != currentContext) {
            wrongCtxOps++;
            return GL_WAIT_FAILED;
        }
        Integer next = waitScript.pollFirst();
        return next != null ? next : defaultWaitStatus;
    }

    public static void glDeleteSync(long sync) {
        deleteSyncCalls++;
        Integer owner = syncCtx.remove(sync);
        if (owner == null || owner != currentContext) {
            wrongCtxOps++;
        }
    }
}
