package dev.invar;

import android.content.Context;
import android.content.pm.PackageManager;
import android.net.ConnectivityManager;
import android.net.Network;
import android.net.NetworkCapabilities;

/**
 * The default network, followed: said to the app when it becomes
 * another one than before (Wi-Fi to mobile data, back online after none: src/hostapi/system.mbt `network`), and
 * whether it is cellular (`cellular`, said as first seen and whenever it changes). Every
 * connection the app had was on the old one and is dead with nothing said. The first network seen is the one the app
 * started on, so nothing is said of `network` for it. Only with ACCESS_NETWORK_STATE in the app's manifest. One for the process, however
 * many activities are alive (MainActivity and OverActivity both, a share sheet over another app while the app is in
 * the background): the first one made starts it, the last one gone stops it, so a change is said once. Whether the
 * default network is metered is pushed to Updates as it is seen (Updates.onMeteredChanged).
 */
final class NetworkWatch extends ConnectivityManager.NetworkCallback {
    private final ConnectivityManager connectivity;
    private Network current;
    private boolean seen;
    private Boolean cellular;

    private NetworkWatch(ConnectivityManager connectivity) {
        this.connectivity = connectivity;
    }

    /** The process's watch, and how many activities hold it (the main thread's). */
    private static NetworkWatch shared;
    private static int holders;

    /** Held by an activity as it is made: started by the first. */
    static void hold(Context context) {
        if (holders++ == 0) shared = start(context.getApplicationContext());
    }

    /** Let go as an activity is destroyed: stopped with the last. */
    static void release() {
        if (holders == 0 || --holders > 0) return;
        if (shared != null) shared.stop();
        shared = null;
    }

    /** Followed from now on; null when the app may not (no permission) or the system will not (too many callbacks). */
    private static NetworkWatch start(Context context) {
        if (context.checkSelfPermission(android.Manifest.permission.ACCESS_NETWORK_STATE) != PackageManager.PERMISSION_GRANTED) return null;
        ConnectivityManager c = context.getSystemService(ConnectivityManager.class);
        if (c == null) return null;
        NetworkWatch w = new NetworkWatch(c);
        try {
            c.registerDefaultNetworkCallback(w);
        } catch (RuntimeException e) {
            return null;
        }
        return w;
    }

    private void stop() {
        try {
            connectivity.unregisterNetworkCallback(this);
        } catch (RuntimeException e) {
            // never registered, or gone already
        }
    }

    @Override
    public void onAvailable(Network network) {
        boolean changed;
        synchronized (this) {
            changed = seen && !network.equals(current);
            current = network;
            seen = true;
        }
        if (changed) {
            Native.post("system", "{\"network\":true}");
        }
    }

    @Override
    public void onCapabilitiesChanged(Network network, NetworkCapabilities caps) {
        boolean now = caps.hasTransport(NetworkCapabilities.TRANSPORT_CELLULAR);
        boolean tell;
        synchronized (this) {
            if (current != null && !network.equals(current)) return;
            tell = cellular == null || cellular != now;
            cellular = now;
        }
        if (tell) {
            Native.post("system", now ? "{\"cellular\":true}" : "{\"cellular\":false}");
        }
        // (whether it is metered, for Updates: what it shows the person at once, no Binder call on the app's thread)
        Updates.onMeteredChanged(!caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_NOT_METERED));
    }

    @Override
    public void onLost(Network network) {
        synchronized (this) {
            if (network.equals(current)) current = null;
        }
    }
}
