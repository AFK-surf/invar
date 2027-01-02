package android.provider;

import android.content.ContentResolver;

public class Settings {
    public static class System {
        public static int enabled = 1;
        public static int getInt(ContentResolver resolver, String key, int fallback) {
            if (!"haptic_feedback_enabled".equals(key)) throw new AssertionError(key);
            return enabled;
        }
    }
}
