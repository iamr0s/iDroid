// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.Manifest;
import android.app.Activity;
import android.content.Context;
import android.content.pm.PackageManager;
import android.location.Location;
import android.location.LocationListener;
import android.location.LocationManager;
import android.os.Build;
import android.os.Bundle;
import android.os.Looper;
import android.util.Log;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;

/**
 * Streams Android LocationManager fixes (fused + GNSS) to ikernel as 48-byte 'IDLC' records
 * over the battery link (kernel/hostlink.h, kernel/sensors.h), where guest/location
 * (idroid-location) wakes immediately via futex and feeds locationd's CLSimulationManager.
 */
final class LocationLink {
    private static final String TAG = "iDroid";
    static final int MAGIC = 0x434c4449;          // 'IDLC'
    static final int REQUEST = 41;                // Activity.requestPermissions' code
    private static final long INTERVAL_MS = 250;  // 4 Hz smooth navigation tracking
    private static final String ASKED = "location-asked";

    private static LocationListener listener;

    private LocationLink() {}

    static void ask(Activity a) {
        if (granted(a)) return;
        android.content.SharedPreferences prefs = a.getSharedPreferences("panel", Context.MODE_PRIVATE);
        if (prefs.getBoolean(ASKED, false)) return;
        prefs.edit().putBoolean(ASKED, true).apply();
        a.requestPermissions(new String[] {Manifest.permission.ACCESS_FINE_LOCATION,
                Manifest.permission.ACCESS_COARSE_LOCATION}, REQUEST);
    }

    static boolean granted(Context c) {
        return c.checkSelfPermission(Manifest.permission.ACCESS_FINE_LOCATION) == PackageManager.PERMISSION_GRANTED
                || c.checkSelfPermission(Manifest.permission.ACCESS_COARSE_LOCATION) == PackageManager.PERMISSION_GRANTED;
    }

    static synchronized void start(Context c) {
        if (listener != null || !granted(c)) return;
        Context app = c.getApplicationContext();
        LocationManager lm = app.getSystemService(LocationManager.class);
        if (lm == null) return;
        LocationListener l = new LocationListener() {
            @Override
            public void onLocationChanged(Location loc) {
                send(app, loc);
            }

            @Override
            public void onStatusChanged(String provider, int status, Bundle extras) {}

            @Override
            public void onProviderEnabled(String provider) {}

            @Override
            public void onProviderDisabled(String provider) {}
        };
        boolean any = false;
        try {
            boolean fine = app.checkSelfPermission(Manifest.permission.ACCESS_FINE_LOCATION)
                    == PackageManager.PERMISSION_GRANTED;
            String[] providers = Build.VERSION.SDK_INT >= 31 && lm.hasProvider(LocationManager.FUSED_PROVIDER)
                    ? (fine ? new String[] {LocationManager.FUSED_PROVIDER, LocationManager.GPS_PROVIDER}
                            : new String[] {LocationManager.FUSED_PROVIDER})
                    : new String[] {LocationManager.GPS_PROVIDER, LocationManager.NETWORK_PROVIDER};
            Location best = null;
            java.util.List<String> all = lm.getAllProviders();
            for (String p : providers) {
                if (all == null || !all.contains(p)) continue;
                if (LocationManager.GPS_PROVIDER.equals(p) && !fine) continue;
                lm.requestLocationUpdates(p, INTERVAL_MS, 0f, l, Looper.getMainLooper());
                any = true;
                Location known = lm.getLastKnownLocation(p);
                if (known != null && (best == null || known.getElapsedRealtimeNanos() > best.getElapsedRealtimeNanos()))
                    best = known;
            }
            if (best != null) send(app, best);
        } catch (SecurityException | IllegalArgumentException e) {
            Log.w(TAG, "no location updates", e);
        }
        if (any) listener = l;
    }

    static synchronized void stop(Context c) {
        if (listener == null) return;
        LocationManager lm = c.getApplicationContext().getSystemService(LocationManager.class);
        if (lm != null) lm.removeUpdates(listener);
        listener = null;
    }

    private static void send(Context app, Location loc) {
        if (loc == null) return;
        ByteBuffer b = ByteBuffer.allocate(48).order(ByteOrder.LITTLE_ENDIAN);
        b.putInt(MAGIC);
        b.putDouble(loc.getLatitude());
        b.putDouble(loc.getLongitude());
        b.putFloat(loc.hasAltitude() ? (float) loc.getAltitude() : Float.NaN);
        b.putFloat(loc.hasAccuracy() && loc.getAccuracy() > 0 ? loc.getAccuracy() : 65f);
        b.putFloat(Build.VERSION.SDK_INT >= 26 && loc.hasVerticalAccuracy() ? loc.getVerticalAccuracyMeters() : -1f);
        b.putFloat(loc.hasSpeed() ? loc.getSpeed() : -1f);
        b.putFloat(loc.hasBearing() ? loc.getBearing() : -1f);
        b.putLong(loc.getElapsedRealtimeNanos());
        BatteryLink.post(app, b.array());
    }
}
