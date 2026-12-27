package android.net;

/** Minimal Uri stub so NativeViews.open() for Browser can run in pure-JDK host state tests. */
public final class Uri {
    private final String raw;
    private final String scheme;
    private final String authority;
    private final String host;

    private Uri(String raw, String scheme, String authority, String host) {
        this.raw = raw;
        this.scheme = scheme;
        this.authority = authority;
        this.host = host;
    }

    public static Uri parse(String s) {
        if (s == null) return new Uri("", null, null, null);
        int sc = s.indexOf("://");
        if (sc <= 0) return new Uri(s, null, null, null);
        String scheme = s.substring(0, sc);
        int authStart = sc + 3;
        int pathStart = s.length();
        for (int i = authStart; i < s.length(); i++) {
            char c = s.charAt(i);
            if (c == '/' || c == '?' || c == '#') {
                pathStart = i;
                break;
            }
        }
        String auth = s.substring(authStart, pathStart);
        String host = auth;
        if (auth.startsWith("[")) {
            int close = auth.indexOf(']');
            if (close > 1) host = auth.substring(0, close + 1);
        } else {
            int colon = auth.indexOf(':');
            if (colon >= 0) host = auth.substring(0, colon);
        }
        return new Uri(s, scheme, auth, host);
    }

    public String getScheme() { return scheme; }
    public String getEncodedAuthority() { return authority; }
    public String getHost() { return host; }
    @Override public String toString() { return raw; }
}
