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
import android.os.Handler;
import android.os.Looper;
import android.util.Log;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.List;

/**
 * Event-driven, on-demand Android LocationManager bridge for ikernel (48-byte 'IDLC' records
 * over battery.sock; kernel/hostlink.h, kernel/sensors.h):
 * - On start(), seeds ikernel once with the freshest cached getLastKnownLocation fix (0 mW) so
 *   locationd's CLCompass7 immediately computes WMM magnetic declination (CLHeading.trueHeading),
 *   and listens passively via PASSIVE_PROVIDER (zero GNSS power drain while iOS is idle).
 * - Switches active 4 Hz (250 ms) FUSED_PROVIDER + GPS_PROVIDER updates ON immediately whenever
 *   iOS locationd signals active location clients/technologies ('IDLR' from guest/location) OR
 *   requests compass/device-motion attitude, and tears active GNSS down after a 5 s idle cooldown.
 */
final class LocationLink {
    private static final String TAG = "iDroid";
    static final int MAGIC = 0x434c4449;               // 'IDLC' (client -> server)
    static final int DEMAND_MAGIC = 0x524c4449;        // 'IDLR' (server -> client)
    static final int REQUEST = 41;                     // Activity.requestPermissions' code
    private static final long ACTIVE_INTERVAL_MS = 250;   // 4 Hz smooth navigation tracking
    private static final long PASSIVE_INTERVAL_MS = 1000; // 0 mW piggyback when idle
    private static final long IDLE_COOLDOWN_MS = 5000;    // avoids GNSS cold-start thrash on tab switch
    private static final String ASKED = "location-asked";

    private static final Handler MAIN = new Handler(Looper.getMainLooper());
    private static Context appContext;
    private static LocationListener passiveListener;
    private static LocationListener activeListener;
    private static boolean enabled;
    private static boolean guestDemand;
    private static boolean motionDemand;

    private static final Runnable STOP_ACTIVE_DEFERRED = () -> {
        synchronized (LocationLink.class) {
            if (!guestDemand && !motionDemand) {
                stopActiveLocked();
            }
        }
    };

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
        appContext = c.getApplicationContext();
        if (!granted(appContext)) return;
        enabled = true;
        LocationManager lm = appContext.getSystemService(LocationManager.class);
        if (lm == null) return;
        if (passiveListener == null) {
            seedLastKnownLocked(appContext, lm);
            registerPassiveLocked(appContext, lm);
        }
        syncDemandLocked();
    }

    static synchronized void stop(Context c) {
        enabled = false;
        motionDemand = false;
        MAIN.removeCallbacks(STOP_ACTIVE_DEFERRED);
        stopActiveLocked();
        if (passiveListener != null) {
            Context ctx = appContext != null ? appContext : c.getApplicationContext();
            LocationManager lm = ctx.getSystemService(LocationManager.class);
            if (lm != null) lm.removeUpdates(passiveListener);
            passiveListener = null;
        }
    }

    /** Event-driven demand from guest/location ('IDLR' over battery.sock). */
    static synchronized void setGuestDemand(Context c, boolean active) {
        if (appContext == null && c != null) appContext = c.getApplicationContext();
        if (guestDemand == active) return;
        guestDemand = active;
        syncDemandLocked();
    }

    /** Event-driven demand from active compass / device-motion sensors in MotionSensors. */
    static synchronized void setMotionDemand(Context c, boolean active) {
        if (appContext == null && c != null) appContext = c.getApplicationContext();
        if (motionDemand == active) return;
        motionDemand = active;
        syncDemandLocked();
    }

    private static void syncDemandLocked() {
        MAIN.removeCallbacks(STOP_ACTIVE_DEFERRED);
        if (!enabled || appContext == null || !granted(appContext)) {
            stopActiveLocked();
            return;
        }
        if (guestDemand || motionDemand) {
            startActiveLocked(appContext);
        } else if (activeListener != null) {
            MAIN.postDelayed(STOP_ACTIVE_DEFERRED, IDLE_COOLDOWN_MS);
        }
    }

    private static LocationListener newListener(Context app) {
        return new LocationListener() {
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
    }

    private static void seedLastKnownLocked(Context app, LocationManager lm) {
        try {
            boolean fine = app.checkSelfPermission(Manifest.permission.ACCESS_FINE_LOCATION)
                    == PackageManager.PERMISSION_GRANTED;
            String[] candidates = Build.VERSION.SDK_INT >= 31
                    ? new String[] {LocationManager.FUSED_PROVIDER, LocationManager.GPS_PROVIDER,
                            LocationManager.NETWORK_PROVIDER}
                    : new String[] {LocationManager.GPS_PROVIDER, LocationManager.NETWORK_PROVIDER};
            List<String> all = lm.getAllProviders();
            Location best = null;
            for (String p : candidates) {
                if (all == null || !all.contains(p)) continue;
                if (LocationManager.GPS_PROVIDER.equals(p) && !fine) continue;
                Location known = lm.getLastKnownLocation(p);
                if (known != null && (best == null || known.getElapsedRealtimeNanos() > best.getElapsedRealtimeNanos())) {
                    best = known;
                }
            }
            if (best != null) send(app, best);
        } catch (SecurityException | IllegalArgumentException e) {
            Log.w(TAG, "cannot read last known location", e);
        }
    }

    private static void registerPassiveLocked(Context app, LocationManager lm) {
        try {
            List<String> all = lm.getAllProviders();
            if (all == null || !all.contains(LocationManager.PASSIVE_PROVIDER)) return;
            LocationListener l = newListener(app);
            lm.requestLocationUpdates(LocationManager.PASSIVE_PROVIDER, PASSIVE_INTERVAL_MS, 0f,
                    l, Looper.getMainLooper());
            passiveListener = l;
        } catch (SecurityException | IllegalArgumentException e) {
            Log.w(TAG, "no passive location updates", e);
        }
    }

    private static void startActiveLocked(Context app) {
        if (activeListener != null) return;
        LocationManager lm = app.getSystemService(LocationManager.class);
        if (lm == null) return;
        LocationListener l = newListener(app);
        boolean any = false;
        try {
            boolean fine = app.checkSelfPermission(Manifest.permission.ACCESS_FINE_LOCATION)
                    == PackageManager.PERMISSION_GRANTED;
            String[] providers = Build.VERSION.SDK_INT >= 31 && lm.hasProvider(LocationManager.FUSED_PROVIDER)
                    ? (fine ? new String[] {LocationManager.FUSED_PROVIDER, LocationManager.GPS_PROVIDER}
                            : new String[] {LocationManager.FUSED_PROVIDER})
                    : new String[] {LocationManager.GPS_PROVIDER, LocationManager.NETWORK_PROVIDER};
            List<String> all = lm.getAllProviders();
            for (String p : providers) {
                if (all == null || !all.contains(p)) continue;
                if (LocationManager.GPS_PROVIDER.equals(p) && !fine) continue;
                lm.requestLocationUpdates(p, ACTIVE_INTERVAL_MS, 0f, l, Looper.getMainLooper());
                any = true;
            }
        } catch (SecurityException | IllegalArgumentException e) {
            Log.w(TAG, "no active location updates", e);
        }
        if (any) activeListener = l;
    }

    private static void stopActiveLocked() {
        if (activeListener == null) return;
        if (appContext != null) {
            LocationManager lm = appContext.getSystemService(LocationManager.class);
            if (lm != null) lm.removeUpdates(activeListener);
        }
        activeListener = null;
    }

    private static void send(Context app, Location loc) {
        if (loc == null) return;
        boolean hasSpeed = loc.hasSpeed();
        float rawSpeed = hasSpeed ? loc.getSpeed() : -1f;
        float speed = MotionAxes.filterSpeed(hasSpeed, rawSpeed);
        float course = MotionAxes.filterCourse(loc.hasBearing(), loc.hasBearing() ? loc.getBearing() : -1f,
                hasSpeed, rawSpeed);
        ByteBuffer b = ByteBuffer.allocate(48).order(ByteOrder.LITTLE_ENDIAN);
        b.putInt(MAGIC);
        b.putDouble(loc.getLatitude());
        b.putDouble(loc.getLongitude());
        b.putFloat(loc.hasAltitude() ? (float) loc.getAltitude() : Float.NaN);
        b.putFloat(loc.hasAccuracy() && loc.getAccuracy() > 0 ? loc.getAccuracy() : 65f);
        b.putFloat(Build.VERSION.SDK_INT >= 26 && loc.hasVerticalAccuracy() ? loc.getVerticalAccuracyMeters() : -1f);
        b.putFloat(speed);
        b.putFloat(course);
        b.putLong(loc.getElapsedRealtimeNanos());
        BatteryLink.post(app, b.array());
    }
}
