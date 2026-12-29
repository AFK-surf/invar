package android.content;

import android.net.Uri;

public class Intent {
    public static final int FLAG_ACTIVITY_NEW_TASK = 0x10000000;
    public static final int FLAG_ACTIVITY_LAUNCHED_FROM_HISTORY = 0x00100000;
    private Uri data;
    private int flags;
    public Intent(String url) { data = new Uri(url); }
    public Uri getData() { return data; }
    public Intent setData(Uri uri) { data = uri; return this; }
    public int getFlags() { return flags; }
    public Intent addFlags(int more) { flags |= more; return this; }
}
