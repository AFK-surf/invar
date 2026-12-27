package android.view;

public class Surface {
    public static int createdCount;
    public static int releasedCount;

    private boolean valid = true;

    public Surface() {
        createdCount++;
    }

    public Surface(android.graphics.SurfaceTexture surfaceTexture) {
        createdCount++;
    }

    public static void resetCounters() {
        createdCount = 0;
        releasedCount = 0;
    }

    public boolean isValid() {
        return valid;
    }

    public void release() {
        if (valid) {
            valid = false;
            releasedCount++;
        }
    }
}
