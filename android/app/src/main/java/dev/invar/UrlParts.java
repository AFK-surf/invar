package dev.invar;

/**
 * The parts of an address the host looks at without keeping the rest (pure JDK: android/url/UrlPartsTest.java; the
 * same as packages/host/native/url_parts.h and ui's native.pion): a host name as zones and hosts are compared, whether
 * an address is in a browser's leave_zones, what a log says of an address, whether a partition may be one.
 */
final class UrlParts {
    private UrlParts() {}

    /**
     * The IPv6 address `s` (no brackets) in one form (url_parts.h's mb_ip6_canon, ui's browser_ip6): its eight groups in
     * lower case hex, none with a leading zero, a colon between; a last IPv4 part as its two groups; null where it is none.
     */
    static String ip6Canon(String s) {
        int n = s.length();
        int[] g = new int[8];
        int ng = 0, gap = -1, i = 0;
        if (n >= 2 && s.charAt(0) == ':' && s.charAt(1) == ':') {
            gap = 0;
            i = 2;
        } else if (n >= 1 && s.charAt(0) == ':') {
            return null;
        }
        while (i < n) {
            int j = s.indexOf(':', i);
            if (j < 0) j = n;
            if (j == n && s.indexOf('.', i) >= 0) {
                String[] b = s.substring(i).split("\\.", -1);
                if (b.length != 4 || ng > 6) return null;
                int[] v = new int[4];
                for (int k = 0; k < 4; k++) {
                    String p = b[k];
                    if (p.isEmpty() || p.length() > 3 || (p.length() > 1 && p.charAt(0) == '0')) return null;
                    for (int q = 0; q < p.length(); q++) if (p.charAt(q) < '0' || p.charAt(q) > '9') return null;
                    v[k] = Integer.parseInt(p);
                    if (v[k] > 255) return null;
                }
                g[ng++] = v[0] << 8 | v[1];
                g[ng++] = v[2] << 8 | v[3];
                i = n;
                break;
            }
            if (j == i || j - i > 4 || ng >= 8) return null;
            int val = 0;
            for (int k = i; k < j; k++) {
                int h = Character.digit(s.charAt(k), 16);
                if (h < 0) return null;
                val = val << 4 | h;
            }
            g[ng++] = val;
            if (j == n) {
                i = n;
                break;
            }
            i = j + 1;
            if (i < n && s.charAt(i) == ':') {
                if (gap >= 0) return null;
                gap = ng;
                i++;
            } else if (i == n) {
                return null;
            }
        }
        if (gap < 0 ? ng != 8 : ng > 7) return null;
        int[] full = new int[8];
        if (gap < 0) System.arraycopy(g, 0, full, 0, 8);
        else {
            System.arraycopy(g, 0, full, 0, gap);
            for (int k = gap; k < ng; k++) full[8 - (ng - k)] = g[k];
        }
        StringBuilder o = new StringBuilder();
        for (int k = 0; k < 8; k++) o.append(k == 0 ? "" : ":").append(Integer.toHexString(full[k]));
        return o.toString();
    }

    /**
     * A host name (a URL's host, a zone as the app gave it) as hosts are compared (url_parts.h's mb_host_canon, ui's
     * browser_zone): lower case, the brackets of an IPv6 address and any final dot let go, an IPv6 address in ip6Canon's
     * form; null where it is no host name: only ASCII letters, digits, - . and _ in one (an international name as its
     * punycode, as a browser says it), and one that ends in a number (WHATWG URL: its last label all decimal digits, or 0x
     * and hex digits) only a standard IPv4 address (four decimal numbers 0-255, no leading zero: "010.0.0.1", "1.2.3",
     * "0x7f000001", "0x7f.0.0.1" and "foo.0x1" are none).
     */
    static String hostCanon(String h) {
        if (h == null) return null;
        String z = h.toLowerCase(java.util.Locale.ROOT);
        if (z.length() >= 2 && z.startsWith("[") && z.endsWith("]")) z = z.substring(1, z.length() - 1);
        while (z.endsWith(".")) z = z.substring(0, z.length() - 1);
        if (z.isEmpty()) return null;
        if (z.indexOf(':') >= 0) return ip6Canon(z);
        for (int i = 0; i < z.length(); i++) {
            char c = z.charAt(i);
            if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_')) return null;
        }
        String last = z.substring(z.lastIndexOf('.') + 1);
        boolean number = !last.isEmpty();
        int from = last.startsWith("0x") ? 2 : 0;
        for (int i = from; i < last.length(); i++) {
            if (from == 2 ? Character.digit(last.charAt(i), 16) < 0 : (last.charAt(i) < '0' || last.charAt(i) > '9')) number = false;
        }
        if (number) {
            // (a standard IPv4 address or none: four decimal numbers 0-255, no leading zero)
            if (!hostIsIp(z)) return null;
            String[] parts = z.split("\\.", -1);
            if (parts.length != 4) return null;
            for (String p : parts) {
                if (p.isEmpty() || p.length() > 3 || (p.length() > 1 && p.charAt(0) == '0') || Integer.parseInt(p) > 255) return null;
            }
        }
        return z;
    }

    /** Whether the host name `h` (hostCanon's) is an IP address: IPv6 (a colon), or digits and dots alone. */
    static boolean hostIsIp(String h) {
        if (h.isEmpty()) return false;
        if (h.indexOf(':') >= 0) return true;
        for (int i = 0; i < h.length(); i++) {
            char c = h.charAt(i);
            if (!((c >= '0' && c <= '9') || c == '.')) return false;
        }
        return true;
    }

    /**
     * The authority of `url` past its "://" (its user and password before its last @ let go) split into its host (an IPv6
     * one with its brackets) and its port ("" none): null where it has none, or it is malformed (a bracket not closed, a
     * port not all digits).
     */
    static String[] hostPort(String url) {
        int sep = url.indexOf("://");
        if (sep <= 0) return null;
        for (int i = 0; i < sep; i++) {
            char c = Character.toLowerCase(url.charAt(i));
            if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.')) return null;
        }
        int from = sep + 3, to = url.length();
        for (int i = from; i < url.length(); i++) {
            char c = url.charAt(i);
            if (c == '/' || c == '?' || c == '#' || c == '\\') {
                to = i;
                break;
            }
        }
        int at = url.lastIndexOf('@', to - 1);
        if (at >= from) from = at + 1;
        String a = url.substring(from, to);
        int h = a.length();
        if (a.startsWith("[")) {
            int close = a.indexOf(']');
            if (close < 0) return null;
            h = close + 1;
            if (h < a.length() && a.charAt(h) != ':') return null;
        } else {
            int colon = a.indexOf(':');
            if (colon >= 0) h = colon;
        }
        String port = h < a.length() ? a.substring(h + 1) : "";
        for (int i = 0; i < port.length(); i++) if (port.charAt(i) < '0' || port.charAt(i) > '9') return null;
        return new String[] {a.substring(0, h), port};
    }

    /**
     * What the log says of the address `url` handed to the system (url_parts.h's mb_url_said): "scheme://host" or
     * "scheme://host:port" for one with an authority, its host as hostCanon has it ("scheme://-" where it is none),
     * "scheme:" for any other, "-" where it has no scheme; never its path, query or fragment (an OAuth code, a token, a
     * share link's key may be in any of them), a user or password before an @, nor a character no host has.
     */
    static String said(String url) {
        if (url == null) return "-";
        int sl = 0;
        while (sl < url.length() && sl < 32) {
            char c = Character.toLowerCase(url.charAt(sl));
            if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.')) break;
            sl++;
        }
        if (sl == 0 || sl >= url.length() || url.charAt(sl) != ':') return "-";
        String scheme = url.substring(0, sl).toLowerCase(java.util.Locale.ROOT);
        if (!url.startsWith("://", sl)) return scheme + ":";
        String[] hp = hostPort(url);
        String host = hp == null ? null : hostCanon(hp[0]);
        if (host == null || hp[1].length() > 5) return scheme + "://-";
        if (host.indexOf(':') >= 0) host = "[" + host + "]";
        return scheme + "://" + host + (hp[1].isEmpty() ? "" : ":" + hp[1]);
    }

    /** The system event (hostapi's system.pion) for a `url` nothing took. `said` holds no character JSON escapes. */
    static String failed(String url) {
        return "{\"url_failed\":true,\"url_said\":\"" + said(url) + "\"}";
    }

    /**
     * Whether `p` may name a browser's partition: no control character in it (ui's browser_partition_ok), and no
     * surrogate alone (one of a pair is none of a character: its UTF-8 would be a "?", so that two partitions, each
     * with another such, would be one profile on the device).
     */
    static boolean partitionOk(String p) {
        for (int i = 0; i < p.length(); i++) {
            char c = p.charAt(i);
            if (c < 0x20 || c == 0x7f) return false;
            // (a surrogate alone, no character: its UTF-8 would be "?", two partitions one name on the device)
            if (Character.isHighSurrogate(c) && i + 1 < p.length() && Character.isLowSurrogate(p.charAt(i + 1))) i++;
            else if (Character.isSurrogate(c)) return false;
        }
        return true;
    }

    /** The host of the http(s) address `u` as zones are matched against it (hostCanon's); null where none. */
    static String httpHost(String u) {
        if (u == null) return null;
        String l = u.toLowerCase(java.util.Locale.ROOT);
        if (!l.startsWith("https://") && !l.startsWith("http://")) return null;
        String[] hp = hostPort(u);
        return hp == null ? null : hostCanon(hp[0]);
    }

    /**
     * Whether the address `u` is in one of `zones` (ui's browser_in_zones): a zone's host itself or a name under it;
     * where either is an IP address (an IPv6 one in any of its forms), only itself.
     */
    static boolean inZones(String u, String[] zones) {
        if (zones.length == 0) return false;
        String h = httpHost(u);
        if (h == null) return false;
        boolean ip = hostIsIp(h);
        for (String z0 : zones) {
            String z = hostCanon(z0);
            if (z == null) continue;
            if (h.equals(z)) return true;
            if (!ip && !hostIsIp(z) && h.length() > z.length() + 1 && h.endsWith(z)
                    && h.charAt(h.length() - z.length() - 1) == '.')
                return true;
        }
        return false;
    }

    /**
     * Whether the address `u` may be told to the app as a page's or a site's link left by, not followed (url_parts.h
     * mb_url_leave_ok): one with a scheme (an ASCII letter, then ASCII letters, digits, + - .) and no control character
     * (below U+0020, or U+007F) in it; never about:, data:, blob:, javascript: nor file: (in any case), and never one of
     * `own` (null or "": none): a scheme with its colon (any address of it, in any case) or an http(s) origin (any http
     * or https address of its host as httpHost has it: any case, user, port or final dot; one whose host httpHost cannot
     * read none either, fail-closed).
     */
    static boolean leaveOk(String u, String own) {
        if (u == null || u.isEmpty() || !asciiLetter(u.charAt(0))) return false;
        int sl = 0;
        while (sl < u.length() && u.charAt(sl) != ':') {
            char c = u.charAt(sl);
            if (!(asciiLetter(c) || (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.')) return false;
            sl++;
        }
        if (sl == u.length()) return false;
        for (int i = 0; i < u.length(); i++) {
            char c = u.charAt(i);
            if (c < 0x20 || c == 0x7f) return false;
        }
        String sc = u.substring(0, sl).toLowerCase(java.util.Locale.ROOT);
        if (sc.equals("about") || sc.equals("data") || sc.equals("blob") || sc.equals("javascript") || sc.equals("file"))
            return false;
        if (own != null && !own.isEmpty()) {
            if (own.charAt(own.length() - 1) == ':') {
                if (own.length() == sl + 1 && u.regionMatches(true, 0, own, 0, sl)) return false;
            } else if (sc.equals("http") || sc.equals("https")) {
                String oh = httpHost(own);
                if (oh != null) {
                    String uh = httpHost(u);
                    if (uh == null || uh.equals(oh)) return false;
                }
            }
        }
        return true;
    }

    /**
     * Whether a frame of an unbridged site (NativeView::site bridged=false: an untrusted offline preview) may go to `u`
     * beside the site's own pages (url_parts.h's mb_site_unbridged_local_url): about:blank and about:srcdoc (then
     * nothing, or a query or fragment), and blob: with something after it, in any ASCII case; never any other scheme,
     * nor an address with a control character (below U+0020, or U+007F) in it.
     */
    static boolean siteUnbridgedLocalUrl(String u) {
        if (u == null || u.isEmpty() || hasControl(u)) return false;
        for (String local : new String[] {"about:blank", "about:srcdoc"}) {
            if (asciiStartsWith(u, local)) {
                if (u.length() == local.length()) return true;
                char c = u.charAt(local.length());
                if (c == '?' || c == '#') return true;
            }
        }
        return asciiStartsWith(u, "blob:") && u.length() > 5;
    }

    /**
     * Whether `u` is an https address of the site's own host `ownHost` and nothing else: "https://" (any ASCII case;
     * never http:), no user (no @) and no backslash in its authority, its host as hostCanon has it the same as
     * ownHost's, its port none or 443, then its end, a path, a query or a fragment; no control character in it.
     */
    static boolean siteOwnHttpsUrl(String u, String ownHost) {
        if (u == null || ownHost == null || hasControl(u) || !asciiStartsWith(u, "https://")) return false;
        int from = 8, to = u.length();
        for (int i = from; i < u.length(); i++) {
            char c = u.charAt(i);
            if (c == '/' || c == '?' || c == '#') {
                to = i;
                break;
            }
        }
        String a = u.substring(from, to);
        if (a.indexOf('@') >= 0 || a.indexOf('\\') >= 0) return false;
        String host, port = null;
        if (a.startsWith("[")) {
            int close = a.indexOf(']');
            if (close < 0) return false;
            host = a.substring(0, close + 1);
            String rest = a.substring(close + 1);
            if (!rest.isEmpty()) {
                if (rest.charAt(0) != ':') return false;
                port = rest.substring(1);
            }
        } else {
            int colon = a.indexOf(':');
            host = colon < 0 ? a : a.substring(0, colon);
            if (colon >= 0) port = a.substring(colon + 1);
        }
        if (port != null && !port.equals("443")) return false;
        String h = hostCanon(host), own = hostCanon(ownHost);
        return h != null && own != null && h.equals(own);
    }

    /** Whether `u` holds a control character (below U+0020, or U+007F). */
    private static boolean hasControl(String u) {
        for (int i = 0; i < u.length(); i++) {
            char c = u.charAt(i);
            if (c < 0x20 || c == 0x7f) return true;
        }
        return false;
    }

    /** Whether `u` starts with `prefix` (lower case ASCII) in any ASCII case (no other letter folded into one). */
    private static boolean asciiStartsWith(String u, String prefix) {
        if (u.length() < prefix.length()) return false;
        for (int i = 0; i < prefix.length(); i++) {
            char c = u.charAt(i);
            if (c >= 'A' && c <= 'Z') c = (char) (c - 'A' + 'a');
            if (c != prefix.charAt(i)) return false;
        }
        return true;
    }

    /** Whether `c` is an ASCII letter (no other letter folds into one here, as Character.toLowerCase would fold one). */
    private static boolean asciiLetter(char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
    }
}
