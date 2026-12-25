package dev.invar;

import java.util.HashMap;
import java.util.Map;

final class Env {
    static final Map<String, String> values = new HashMap<>();

    static String get(String key) {
        return values.get(key);
    }
}
