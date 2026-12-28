package dev.invar;

/**
 * A browser's settings (ui's browser_settings: what a kind 5 view_open's arg holds past its address and a line break),
 * read as the other hosts read them (packages/host/native/browser_settings.h, mini_json.h; pure JDK:
 * android/url/BrowserSettingsTest.java). Read whole or refused: no control character anywhere in it, raw or as a JSON
 * string's escape of one (url_parts.h's mb_text_has_control), strict RFC 8259 JSON (no single quotes, comments, keys
 * unquoted, escapes of its own, nothing after it), one object, `partition` (if there) a string, `leave_zones` (if
 * there) an array of strings, `persistent`, `open_tab`, `hover`, `download` and `media_ask` (if there) true or false,
 * `bg` (if there) a whole number from 0 to 0xFFFFFFFF written in digits alone (0xRRGGBBAA), `bridge` (if there) true
 * or false, `preload_b64` (if there) standard padded base64 of at most 256 KiB of UTF-8 with no NUL in it
 * (browser_bridge.h's mb_browser_preload_decode: preloadDecode); anything else refuses the
 * view, never opened with what was not asked (a default partition, no zones). Other fields, any JSON, are let be.
 * `persistent` is a named partition's alone: none for the default (""). (`hover` is read only to refuse what the other hosts refuse: Android's
 * WebView says no link the pointer is over, so none is ever told to the app here, as on Apple.)
 */
final class BrowserSettings {
    final String partition;
    final String[] zones;
    /** Its partition kept on the device (a named one's alone), new windows told to the app, its downloads told. */
    final boolean persistent, openTab, hover, download;
    /** Whether a site's camera or microphone requests are asked of the app (`media_ask`) instead of denied. */
    final boolean mediaAsk, dialogAsk;
    /** Whether hidden playback stays active (`background_playback`), initial app mute (`muted`), and scroll events (`scroll`). */
    final boolean backgroundPlayback, muted, scroll;
    /** Whether a background was given, and it (0xRRGGBBAA). */
    final boolean hasBg;
    final long bg;
    /** Optional printable-ASCII User-Agent application suffix (<= 256 chars; "" none). */
    final String userAgentApp;
    /** Its page's way to the app asked for (`bridge`), and its preload script ("" none): neither by default. */
    final boolean bridge;
    final String preload;

    /** The most bytes of UTF-8 a preload script may have (browser_bridge.h's MB_BROWSER_PRELOAD_MAX). */
    static final int PRELOAD_MAX = 256 * 1024;

    private BrowserSettings(String partition, String[] zones, boolean persistent, boolean openTab, boolean hover,
            boolean download, boolean mediaAsk, boolean dialogAsk, boolean backgroundPlayback, boolean muted,
            boolean scroll, boolean hasBg, long bg, String userAgentApp, boolean bridge, String preload) {
        this.partition = partition;
        this.zones = zones;
        this.persistent = persistent;
        this.openTab = openTab;
        this.hover = hover;
        this.download = download;
        this.mediaAsk = mediaAsk;
        this.dialogAsk = dialogAsk;
        this.backgroundPlayback = backgroundPlayback;
        this.muted = muted;
        this.scroll = scroll;
        this.hasBg = hasBg;
        this.bg = bg;
        this.userAgentApp = userAgentApp;
        this.bridge = bridge;
        this.preload = preload;
    }

    /** A standard base64 digit's value, -1 none (no URL-safe one). */
    private static int b64Digit(char c) {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    }

    /**
     * `preload_b64` decoded as browser_bridge.h's mb_browser_preload_decode decodes it: standard padded base64 alone (a
     * length a multiple of 4, `=` only as the last one or two, the bits it leaves over zero), at most PRELOAD_MAX bytes
     * of valid UTF-8 with no NUL in them: the script ("" an empty one), or null where it is refused.
     */
    static String preloadDecode(String b64) {
        if (b64 == null) return null;
        int n = b64.length();
        if (n % 4 != 0) return null;
        int pad = (n >= 1 && b64.charAt(n - 1) == '=' ? 1 : 0) + (n >= 2 && b64.charAt(n - 2) == '=' ? 1 : 0);
        long total = (long) n / 4 * 3 - pad;
        if (total > PRELOAD_MAX) return null;
        byte[] out = new byte[(int) total];
        int w = 0;
        for (int g = 0; g < n; g += 4) {
            boolean last = g + 4 == n;
            int[] d = new int[4];
            for (int k = 0; k < 4; k++) {
                char c = b64.charAt(g + k);
                if (c == '=' && last && k >= 4 - pad) continue;
                d[k] = b64Digit(c);
                if (d[k] < 0) return null;
            }
            if (last && pad == 1 && (d[2] & 3) != 0) return null;
            if (last && pad == 2 && (d[1] & 15) != 0) return null;
            int v = d[0] << 18 | d[1] << 12 | d[2] << 6 | d[3];
            int take = last ? 3 - pad : 3;
            if (take >= 1) out[w++] = (byte) (v >> 16);
            if (take >= 2) out[w++] = (byte) (v >> 8);
            if (take >= 3) out[w++] = (byte) v;
        }
        for (byte b : out)
            if (b == 0) return null;
        try {
            return java.nio.charset.StandardCharsets.UTF_8.newDecoder()
                    .onMalformedInput(java.nio.charset.CodingErrorAction.REPORT)
                    .onUnmappableCharacter(java.nio.charset.CodingErrorAction.REPORT)
                    .decode(java.nio.ByteBuffer.wrap(out)).toString();
        } catch (java.nio.charset.CharacterCodingException e) {
            return null;
        }
    }

    /** Printable ASCII (0x20..0x7E) at most 256 chars (empty allowed), matching browser_settings.h's mb_bs_ua_app_ok. */
    static boolean uaAppOk(String s) {
        if (s == null || s.length() > 256) return false;
        for (int i = 0; i < s.length(); i++) {
            char c = s.charAt(i);
            if (c < 0x20 || c >= 0x7f) return false;
        }
        return true;
    }

    /** Parse view_tell 10 ("<ask>:0" or "<ask>:1"): returns {ask, grant(0|1)}, or null if invalid. */
    static int[] parseMediaAnswer(String s) {
        if (s == null || s.length() < 3) return null;
        char c0 = s.charAt(0);
        if (c0 < '1' || c0 > '9') return null;
        int colon = s.indexOf(':');
        if (colon < 1 || colon + 2 != s.length()) return null;
        char g = s.charAt(colon + 1);
        if (g != '0' && g != '1') return null;
        long n = 0;
        for (int i = 0; i < colon; i++) {
            char c = s.charAt(i);
            if (c < '0' || c > '9') return null;
            n = n * 10 + (c - '0');
            if (n > Integer.MAX_VALUE) return null;
        }
        return new int[] {(int) n, g == '1' ? 1 : 0};
    }

    /**
     * A site's settings (ui's NativeView::site: what a kind 3 view_open's arg holds past its start and a line break,
     * `{"media_ask":true,"bridged":false}`), read as browser_settings.h's mb_site_settings_opts: no control character,
     * strict JSON, one object whose `media_ask` (default false) and `bridged` (default true), if there, are true or
     * false and nothing else in it. Bit 0 = media_ask, bit 1 = unbridged (bridged == false); -1 where refused.
     */
    static int siteSettings(String json) {
        if (json == null || hasControl(json)) return -1;
        Reader r = new Reader(json);
        Object v;
        try {
            v = r.value(0);
            r.ws();
            if (r.at != json.length()) return -1;
        } catch (IllegalArgumentException e) {
            return -1;
        }
        if (!(v instanceof java.util.Map)) return -1;
        java.util.Map<?, ?> o = (java.util.Map<?, ?>) v;
        for (Object k : o.keySet())
            if (!"media_ask".equals(k) && !"bridged".equals(k)) return -1;
        if (o.containsKey("media_ask") && !(o.get("media_ask") instanceof Boolean)) return -1;
        if (o.containsKey("bridged") && !(o.get("bridged") instanceof Boolean)) return -1;
        int flags = 0;
        if (Boolean.TRUE.equals(o.get("media_ask"))) flags |= 1;
        if (Boolean.FALSE.equals(o.get("bridged"))) flags |= 2;
        return flags;
    }

    /**
     * A page's settings (ui's NativeView::page: the line a kind 7 view_open's arg begins with,
     * `{"media_needs_tap":true}`), read as browser_settings.h's mb_page_settings_opts: 1 where it needs a tap to sound,
     * 0 where not (the default), -1 where refused.
     */
    static int pageNeedsTap(String json) {
        if (json == null || hasControl(json)) return -1;
        Reader r = new Reader(json);
        Object v;
        try {
            v = r.value(0);
            r.ws();
            if (r.at != json.length()) return -1;
        } catch (IllegalArgumentException e) {
            return -1;
        }
        if (!(v instanceof java.util.Map)) return -1;
        java.util.Map<?, ?> o = (java.util.Map<?, ?>) v;
        for (Object k : o.keySet()) if (!"media_needs_tap".equals(k)) return -1;
        Object tap = o.get("media_needs_tap");
        if (o.containsKey("media_needs_tap") && !(tap instanceof Boolean)) return -1;
        return Boolean.TRUE.equals(tap) ? 1 : 0;
    }

    static int siteMediaAsk(String json) {
        int s = siteSettings(json);
        return s < 0 ? -1 : (s & 1);
    }

    static final class DialogAnswer {
        final int ask;
        final boolean accept;
        final String text;

        DialogAnswer(int ask, boolean accept, String text) {
            this.ask = ask;
            this.accept = accept;
            this.text = text;
        }
    }

    static DialogAnswer parseDialogAnswer(String json) {
        if (json == null || json.length() > 131072) return null;
        for (int i = 0; i < json.length(); i++) if (json.charAt(i) < 32) return null;
        Reader r = new Reader(json);
        try {
            Object v = r.value(0);
            r.ws();
            if (r.duplicate || r.at != json.length() || !(v instanceof java.util.Map)) return null;
            java.util.Map<?, ?> o = (java.util.Map<?, ?>) v;
            long id = colour(o.get("ask"));
            if (o.size() != 3 || id < 1 || id > Integer.MAX_VALUE || !(o.get("accept") instanceof Boolean)
                    || !(o.get("text") instanceof String)) return null;
            String text = (String) o.get("text");
            if (text.indexOf(0) >= 0 || !java.nio.charset.StandardCharsets.UTF_8.newEncoder().canEncode(text)
                    || text.getBytes(java.nio.charset.StandardCharsets.UTF_8).length > 65536) return null;
            return new DialogAnswer((int) id, (Boolean) o.get("accept"), text);
        } catch (IllegalArgumentException e) {
            return null;
        }
    }

    /** `json` read: its settings (empty zones left out), or null where it is refused. */
    static BrowserSettings parse(String json) {
        if (json == null || hasControl(json)) return null;
        Reader r = new Reader(json);
        Object v;
        try {
            v = r.value(0);
            r.ws();
            if (r.at != json.length()) return null;
        } catch (IllegalArgumentException e) {
            return null;
        }
        if (!(v instanceof java.util.Map)) return null;
        java.util.Map<?, ?> o = (java.util.Map<?, ?>) v;
        Object p = o.get("partition"), zl = o.get("leave_zones");
        if (o.containsKey("partition") && !(p instanceof String)) return null;
        if (o.containsKey("leave_zones") && !(zl instanceof java.util.List)) return null;
        for (String f : new String[] {"persistent", "open_tab", "hover", "download", "media_ask", "dialog_ask",
                "background_playback", "muted", "scroll", "bridge", "isolated_bridge"})
            if (o.containsKey(f) && !(o.get(f) instanceof Boolean)) return null;
        long bg = 0;
        boolean hasBg = o.containsKey("bg");
        if (hasBg) {
            bg = colour(o.get("bg"));
            if (bg < 0) return null;
        }
        Object uao = o.get("user_agent_app");
        if (o.containsKey("user_agent_app") && !(uao instanceof String)) return null;
        String userAgentApp = uao == null ? "" : (String) uao;
        if (!uaAppOk(userAgentApp)) return null;
        // No isolated script world here. Refuse the view before creating any page scripts.
        if (Boolean.TRUE.equals(o.get("isolated_bridge"))
                || (o.containsKey("isolated_preload_b64") && !"".equals(o.get("isolated_preload_b64")))) return null;
        String preload = "";
        if (o.containsKey("preload_b64")) {
            Object pb = o.get("preload_b64");
            if (!(pb instanceof String)) return null;
            preload = preloadDecode((String) pb);
            if (preload == null) return null;
        }
        String partition = p == null ? "" : (String) p;
        if (!UrlParts.partitionOk(partition)) return null;
        java.util.ArrayList<String> zones = new java.util.ArrayList<>();
        if (zl != null) {
            for (Object z : (java.util.List<?>) zl) {
                if (!(z instanceof String)) return null;
                if (!((String) z).isEmpty()) zones.add((String) z);
            }
        }
        // (the default partition is never kept on the device)
        boolean persistent = Boolean.TRUE.equals(o.get("persistent")) && !partition.isEmpty();
        return new BrowserSettings(partition, zones.toArray(new String[0]), persistent,
                Boolean.TRUE.equals(o.get("open_tab")), Boolean.TRUE.equals(o.get("hover")),
                Boolean.TRUE.equals(o.get("download")), Boolean.TRUE.equals(o.get("media_ask")),
                Boolean.TRUE.equals(o.get("dialog_ask")),
                Boolean.TRUE.equals(o.get("background_playback")), Boolean.TRUE.equals(o.get("muted")),
                Boolean.TRUE.equals(o.get("scroll")),
                hasBg, bg, userAgentApp, Boolean.TRUE.equals(o.get("bridge")), preload);
    }

    /** `v` a whole number from 0 to 0xFFFFFFFF in digits alone (no sign, point or exponent): it, else -1. */
    static long colour(Object v) {
        if (!(v instanceof Num)) return -1;
        String s = ((Num) v).text;
        if (s.isEmpty() || s.length() > 10) return -1;
        long n = 0;
        for (int i = 0; i < s.length(); i++) {
            char c = s.charAt(i);
            if (c < '0' || c > '9') return -1;
            n = n * 10 + (c - '0');
        }
        return n > 0xFFFFFFFFL ? -1 : n;
    }

    /** 0xRRGGBBAA as Android's colour (0xAARRGGBB). */
    static int argb(long rgba) {
        return (int) (((rgba & 0xFF) << 24) | ((rgba >>> 8) & 0xFFFFFF));
    }

    /**
     * Whether `s` holds a control character (below U+0020, or U+007F): raw, or as a JSON string's escape of one (a
     * backslash then b, f, n, r or t, or u then 0000 to 001f or 007f): url_parts.h's mb_text_has_control.
     */
    static boolean hasControl(String s) {
        for (int i = 0; i < s.length(); i++) {
            char c = s.charAt(i);
            if (c < 0x20 || c == 0x7f) return true;
            if (c != '\\' || i + 1 >= s.length()) continue;
            char e = s.charAt(i + 1);
            if (e == 'b' || e == 'f' || e == 'n' || e == 'r' || e == 't') return true;
            if (e == 'u' && i + 5 < s.length() && s.charAt(i + 2) == '0' && s.charAt(i + 3) == '0') {
                int hi = Character.digit(s.charAt(i + 4), 16), lo = Character.digit(s.charAt(i + 5), 16);
                if (hi == 0 || hi == 1 || (hi == 7 && lo == 15)) return true;
            }
            i++;
        }
        return false;
    }

    /** A JSON number as written (its digits checked by the reader). */
    static final class Num {
        final String text;

        Num(String text) {
            this.text = text;
        }
    }

    /** A strict RFC 8259 reader: objects (a field's first value kept), arrays, strings, numbers, true, false, null. */
    private static final class Reader {
        final String s;
        int at;
        boolean duplicate;
        static final Object NULL = new Object();

        Reader(String s) {
            this.s = s;
        }

        void ws() {
            while (at < s.length()) {
                char c = s.charAt(at);
                if (c != ' ' && c != '\t' && c != '\n' && c != '\r') break;
                at++;
            }
        }

        IllegalArgumentException bad() {
            return new IllegalArgumentException("not JSON at " + at);
        }

        char next() {
            if (at >= s.length()) throw bad();
            return s.charAt(at++);
        }

        void word(String w) {
            if (!s.startsWith(w, at)) throw bad();
            at += w.length();
        }

        Object value(int depth) {
            if (depth > 32) throw bad();
            ws();
            if (at >= s.length()) throw bad();
            char c = s.charAt(at);
            if (c == '{') {
                at++;
                java.util.LinkedHashMap<String, Object> m = new java.util.LinkedHashMap<>();
                ws();
                if (at < s.length() && s.charAt(at) == '}') {
                    at++;
                    return m;
                }
                for (;;) {
                    ws();
                    if (at >= s.length() || s.charAt(at) != '"') throw bad();
                    String k = string();
                    ws();
                    if (next() != ':') throw bad();
                    Object v = value(depth + 1);
                    if (!m.containsKey(k)) m.put(k, v);
                    else duplicate = true;
                    ws();
                    char e = next();
                    if (e == '}') return m;
                    if (e != ',') throw bad();
                }
            }
            if (c == '[') {
                at++;
                java.util.ArrayList<Object> a = new java.util.ArrayList<>();
                ws();
                if (at < s.length() && s.charAt(at) == ']') {
                    at++;
                    return a;
                }
                for (;;) {
                    a.add(value(depth + 1));
                    ws();
                    char e = next();
                    if (e == ']') return a;
                    if (e != ',') throw bad();
                }
            }
            if (c == '"') return string();
            if (c == 't') {
                word("true");
                return Boolean.TRUE;
            }
            if (c == 'f') {
                word("false");
                return Boolean.FALSE;
            }
            if (c == 'n') {
                word("null");
                return NULL;
            }
            if (c == '-' || (c >= '0' && c <= '9')) return number();
            throw bad();
        }

        String string() {
            if (next() != '"') throw bad();
            StringBuilder b = new StringBuilder();
            for (;;) {
                char c = next();
                if (c == '"') return b.toString();
                if (c < 0x20) throw bad();
                if (c != '\\') {
                    b.append(c);
                    continue;
                }
                char e = next();
                switch (e) {
                    case '"': case '\\': case '/': b.append(e); break;
                    case 'b': b.append('\b'); break;
                    case 'f': b.append('\f'); break;
                    case 'n': b.append('\n'); break;
                    case 'r': b.append('\r'); break;
                    case 't': b.append('\t'); break;
                    case 'u': {
                        int v = 0;
                        for (int i = 0; i < 4; i++) {
                            char h = next();
                            int d = h < 0x80 ? Character.digit(h, 16) : -1;
                            if (d < 0) throw bad();
                            v = v << 4 | d;
                        }
                        b.append((char) v);
                        break;
                    }
                    default: throw bad();
                }
            }
        }

        Num number() {
            int from = at;
            if (s.charAt(at) == '-') at++;
            if (at >= s.length()) throw bad();
            if (s.charAt(at) == '0') at++;
            else if (s.charAt(at) >= '1' && s.charAt(at) <= '9') digits();
            else throw bad();
            if (at < s.length() && s.charAt(at) == '.') {
                at++;
                if (digits() == 0) throw bad();
            }
            if (at < s.length() && (s.charAt(at) == 'e' || s.charAt(at) == 'E')) {
                at++;
                if (at < s.length() && (s.charAt(at) == '+' || s.charAt(at) == '-')) at++;
                if (digits() == 0) throw bad();
            }
            return new Num(s.substring(from, at));
        }

        int digits() {
            int n = 0;
            while (at < s.length() && s.charAt(at) >= '0' && s.charAt(at) <= '9') {
                at++;
                n++;
            }
            return n;
        }
    }
}
