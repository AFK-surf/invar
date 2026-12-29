package android.os;

import java.util.HashMap;
import java.util.Map;

public class Bundle {
    private final Map<String, Object> all = new HashMap<>();
    public void putLong(String key, long value) { all.put(key, value); }
    public long getLong(String key) { return (Long) all.getOrDefault(key, 0L); }
    public void putBoolean(String key, boolean value) { all.put(key, value); }
    public boolean getBoolean(String key) { return (Boolean) all.getOrDefault(key, false); }
}
