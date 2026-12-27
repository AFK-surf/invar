package android.content;

import android.net.Uri;

public class Intent {
    private Uri data;
    public Intent(String url) { data = new Uri(url); }
    public Uri getData() { return data; }
    public Intent setData(Uri uri) { data = uri; return this; }
}
