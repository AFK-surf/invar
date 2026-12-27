package android.net;

public class Uri {
    private final java.net.URI value;
    public Uri(String url) { value = java.net.URI.create(url); }
    public String getScheme() { return value.getScheme(); }
    public String getHost() { return value.getHost(); }
    public String toString() { return value.toString(); }
}
