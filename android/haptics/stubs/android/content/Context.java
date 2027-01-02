package android.content;

import android.os.Vibrator;
import android.os.VibratorManager;

public class Context {
    public Vibrator vibrator = new Vibrator();
    public VibratorManager manager;
    public int permission;

    public ContentResolver getContentResolver() { return null; }
    public int checkSelfPermission(String name) {
        if (!"android.permission.VIBRATE".equals(name)) throw new AssertionError(name);
        return permission;
    }
    public <T> T getSystemService(Class<T> type) {
        return type.cast(type == VibratorManager.class ? manager : vibrator);
    }
}
