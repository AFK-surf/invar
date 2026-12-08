package dev.invar;

import java.nio.charset.StandardCharsets;

/**
 * A download a browser's page sets off (NativeViews.Browser, `download` asked for): never written anywhere (its WebView
 * given a DownloadListener only where the app asked, which writes nothing), told to the app only for an http(s)
 * address, with the name its server or its address suggests made safe to show. The same rules as
 * packages/host/native/download_guard.h (Apple's, Linux's and Windows' hosts) and ui's browser_download_name, byte for
 * byte on its UTF-8; pure JDK (android/url/DownloadNamesTest.java).
 */
final class DownloadNames {
    private DownloadNames() {}

    /** The longest name told, in bytes of UTF-8 (download_guard.h's MB_DOWNLOAD_NAME_MAX). */
    static final int NAME_MAX = 255;

    /**
     * Whether the address `u` may be told to the app as a download's (mb_download_url_ok): `http://` or `https://` (any
     * case) with a host, no user or password before an `@` in it, and no control character, space or backslash in it.
     */
    static boolean urlOk(String u) {
        if (u == null) return false;
        for (int i = 0; i < u.length(); i++) {
            char c = u.charAt(i);
            if (c <= 0x20 || c == 0x7f || c == '\\') return false;
        }
        int sep = u.indexOf("://");
        if (sep <= 0) return false;
        // (mb_url_authority's: a scheme of letters, digits, + - . before it, no @ in its authority at all)
        for (int i = 0; i < sep; i++) {
            char c = Character.toLowerCase(u.charAt(i));
            if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.')) return false;
        }
        int from = sep + 3, to = u.length();
        for (int i = from; i < u.length(); i++) {
            char c = u.charAt(i);
            if (c == '/' || c == '?' || c == '#' || c == '\\') {
                to = i;
                break;
            }
        }
        if (to == from || u.substring(from, to).indexOf('@') >= 0) return false;
        String h = UrlParts.httpHost(u);
        return h != null && !h.isEmpty();
    }

    /** The name `in` made safe to show (mb_download_name_clean), on its UTF-8. */
    static String clean(String in) {
        if (in == null) return "";
        return clean(in.getBytes(StandardCharsets.UTF_8));
    }

    /**
     * The name `in` (UTF-8 bytes, a server's suggested name, a path's last part or a whole path) made safe to show: its
     * last part after any `/` or `\`, every character dropped() leaves out (and any byte that is no well formed UTF-8)
     * left out, the dots and spaces at either end let go, at most NAME_MAX bytes (cut at a character, then its end's
     * dots and spaces let go again); "" where nothing is left. A NUL ends it, as a C string's.
     */
    static String clean(byte[] in) {
        int n = 0;
        while (n < in.length && in[n] != 0) n++;
        int base = 0;
        for (int i = 0; i < n; i++)
            if (in[i] == '/' || in[i] == '\\') base = i + 1;
        byte[] out = new byte[NAME_MAX];
        int at = base, o = 0;
        int[] len = new int[1];
        while (at < n) {
            long c = utf8(in, at, n, len);
            if (c >= 0 && !dropped(c) && !(o == 0 && (c == '.' || c == ' '))) {
                if (o + len[0] > NAME_MAX) break;
                System.arraycopy(in, at, out, o, len[0]);
                o += len[0];
            }
            at += len[0];
        }
        while (o > 0 && (out[o - 1] == '.' || out[o - 1] == ' ')) o--;
        return new String(out, 0, o, StandardCharsets.UTF_8);
    }

    /** The next code point of `s` from `at` (to `n`) and its length in `len[0]`; -1 (one byte long) where malformed. */
    static long utf8(byte[] s, int at, int n, int[] len) {
        len[0] = 1;
        if (at >= n) return -1;
        int c = s[at] & 0xFF;
        if (c < 0x80) return c;
        int k = c >= 0xF0 && c <= 0xF4 ? 4 : c >= 0xE0 ? (c <= 0xEF ? 3 : 0) : c >= 0xC2 ? 2 : 0;
        if (k == 0 || k > n - at) return -1;
        long cp = c & (k == 2 ? 0x1F : k == 3 ? 0x0F : 0x07);
        for (int i = 1; i < k; i++) {
            int b = s[at + i] & 0xFF;
            if ((b & 0xC0) != 0x80) return -1;
            cp = cp << 6 | (b & 0x3F);
        }
        if ((k == 3 && cp < 0x800) || (k == 4 && (cp < 0x10000 || cp > 0x10FFFF)) || (cp >= 0xD800 && cp <= 0xDFFF))
            return -1;
        len[0] = k;
        return cp;
    }

    /**
     * Whether the code point `c` is left out of a name (mb_dl_dropped): a control character (C0, DEL, C1), a path's
     * separator, a character Windows refuses in a name, or one that turns text's direction round or hides in it.
     */
    static boolean dropped(long c) {
        if (c < 0x20 || (c >= 0x7F && c <= 0x9F)) return true;
        if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|'
                || c == 0x061C || c == 0xFEFF)
            return true;
        return (c >= 0x200B && c <= 0x200F) || (c >= 0x202A && c <= 0x202E) || (c >= 0x2060 && c <= 0x2069);
    }

    /**
     * The name the address `u` suggests (mb_download_name_from_url): its path's last part, its %XX decoded (a %2F or
     * %5C one a separator too), before any `?` or `#`, made safe as clean() makes it; "" where it has none.
     */
    static String fromUrl(String u) {
        if (u == null) return "";
        byte[] b = u.getBytes(StandardCharsets.UTF_8);
        String us = new String(b, StandardCharsets.ISO_8859_1);
        int sep = us.indexOf("://");
        if (sep <= 0) return "";
        for (int i = 0; i < sep; i++) {
            char c = Character.toLowerCase(us.charAt(i));
            if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.')) return "";
        }
        int from = sep + 3, to = b.length;
        for (int i = from; i < b.length; i++) {
            if (b[i] == '/' || b[i] == '?' || b[i] == '#' || b[i] == '\\') {
                to = i;
                break;
            }
        }
        if (to == from) return "";
        int path = to, end = b.length;
        for (int i = path; i < b.length; i++) {
            if (b[i] == '?' || b[i] == '#') {
                end = i;
                break;
            }
        }
        byte[] raw = new byte[4 * NAME_MAX];
        int r = 0;
        for (int i = path; i < end; i++) {
            byte c = b[i];
            if (c == '%' && i + 2 < end && hex(b[i + 1]) >= 0 && hex(b[i + 2]) >= 0) {
                c = (byte) (hex(b[i + 1]) << 4 | hex(b[i + 2]));
                i += 2;
            }
            if (c == '/' || c == '\\') {
                r = 0;
                continue;
            }
            if (c != 0 && r < raw.length) raw[r++] = c;
        }
        return clean(java.util.Arrays.copyOf(raw, r));
    }

    static int hex(byte c) {
        int l = c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c;
        return l >= '0' && l <= '9' ? l - '0' : l >= 'a' && l <= 'f' ? l - 'a' + 10 : -1;
    }

    /**
     * Whether a response's Content-Disposition `cd` (null: none) sends it as an attachment (mb_download_is_attachment):
     * its type, before any `;`, its spaces and tabs let go, "attachment" in any case.
     */
    static boolean isAttachment(String cd) {
        if (cd == null) return false;
        int a = 0, n = cd.indexOf(';');
        if (n < 0) n = cd.length();
        while (a < n && (cd.charAt(a) == ' ' || cd.charAt(a) == '\t')) a++;
        while (n > a && (cd.charAt(n - 1) == ' ' || cd.charAt(n - 1) == '\t')) n--;
        return cd.substring(a, n).equalsIgnoreCase("attachment");
    }

    /**
     * The name a Content-Disposition `cd` suggests (RFC 6266): its `filename*` (RFC 8187: UTF-8 or ISO-8859-1, its %XX
     * decoded) where it has one that reads, else its `filename` (a quoted string or a token; its text taken as UTF-8
     * where it is that, as a browser takes it, else as ISO-8859-1); null where it has neither. Not yet made safe.
     */
    static byte[] dispositionName(String cd) {
        if (cd == null) return null;
        byte[] plain = null, ext = null;
        int i = cd.indexOf(';');
        while (i >= 0 && i < cd.length()) {
            i++;
            while (i < cd.length() && (cd.charAt(i) == ' ' || cd.charAt(i) == '\t')) i++;
            int eq = i;
            while (eq < cd.length() && cd.charAt(eq) != '=' && cd.charAt(eq) != ';') eq++;
            if (eq >= cd.length() || cd.charAt(eq) == ';') {
                i = eq < cd.length() ? eq : -1;
                continue;
            }
            String key = cd.substring(i, eq).trim().toLowerCase(java.util.Locale.ROOT);
            int v = eq + 1;
            while (v < cd.length() && (cd.charAt(v) == ' ' || cd.charAt(v) == '\t')) v++;
            String val;
            int next;
            if (v < cd.length() && cd.charAt(v) == '"') {
                StringBuilder sb = new StringBuilder();
                int k = v + 1;
                for (; k < cd.length() && cd.charAt(k) != '"'; k++) {
                    if (cd.charAt(k) == '\\' && k + 1 < cd.length()) k++;
                    sb.append(cd.charAt(k));
                }
                val = sb.toString();
                next = cd.indexOf(';', Math.min(k + 1, cd.length()));
            } else {
                next = cd.indexOf(';', v);
                val = cd.substring(v, next < 0 ? cd.length() : next).trim();
            }
            if (key.equals("filename*") && ext == null) ext = extValue(val);
            else if (key.equals("filename") && plain == null) plain = latinOrUtf8(val);
            i = next;
        }
        return ext != null ? ext : plain;
    }

    /** An RFC 8187 value (charset'language'%XX…) decoded to UTF-8 bytes; null where its charset is none of ours. */
    static byte[] extValue(String v) {
        int q1 = v.indexOf('\''), q2 = q1 < 0 ? -1 : v.indexOf('\'', q1 + 1);
        if (q2 < 0) return null;
        String cs = v.substring(0, q1).toLowerCase(java.util.Locale.ROOT);
        boolean utf8 = cs.equals("utf-8");
        if (!utf8 && !cs.equals("iso-8859-1")) return null;
        java.io.ByteArrayOutputStream o = new java.io.ByteArrayOutputStream();
        for (int i = q2 + 1; i < v.length(); i++) {
            char c = v.charAt(i);
            if (c == '%' && i + 2 < v.length() && hex((byte) v.charAt(i + 1)) >= 0 && hex((byte) v.charAt(i + 2)) >= 0
                    && v.charAt(i + 1) < 0x80 && v.charAt(i + 2) < 0x80) {
                o.write(hex((byte) v.charAt(i + 1)) << 4 | hex((byte) v.charAt(i + 2)));
                i += 2;
            } else if (c < 0x80) {
                o.write(c);
            } else {
                return null;
            }
        }
        byte[] b = o.toByteArray();
        return utf8 ? b : new String(b, StandardCharsets.ISO_8859_1).getBytes(StandardCharsets.UTF_8);
    }

    /** A header's text (each character a byte, as HTTP has them): its bytes where they are UTF-8, else Latin-1's. */
    static byte[] latinOrUtf8(String v) {
        for (int i = 0; i < v.length(); i++)
            if (v.charAt(i) > 0xFF) return v.getBytes(StandardCharsets.UTF_8);
        byte[] b = v.getBytes(StandardCharsets.ISO_8859_1);
        int[] len = new int[1];
        for (int at = 0; at < b.length; at += len[0])
            if (utf8(b, at, b.length, len) < 0) return v.getBytes(StandardCharsets.UTF_8);
        return b;
    }

    /**
     * What a browser tells the app of a download (Apple's tellDownload): null where its address may not be told, else
     * the name its server suggests (Content-Disposition `cd`) made safe, or its address's where that leaves none.
     */
    static String told(String url, String cd) {
        if (!urlOk(url)) return null;
        byte[] raw = dispositionName(cd);
        String name = raw == null ? "" : clean(raw);
        return name.isEmpty() ? fromUrl(url) : name;
    }
}
