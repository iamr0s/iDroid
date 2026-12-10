// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.hardware.Sensor;
import android.hardware.SensorEvent;
import android.hardware.SensorEventListener;
import android.hardware.SensorManager;
import android.os.BatteryManager;
import android.os.SystemClock;

/**
 * Bridges non-root Android host sensors (battery state, accelerometer, gyroscope, magnetometer,
 * and proximity sensor) over {@link PanelLink} into ikernel's IOKit services (AppleSmartBattery
 * and IOHIDEventDriver). Runs only while the activity is in the foreground.
 */
final class HostSensors implements SensorEventListener {
    private static final float GRAVITY_MS2 = 9.80665f;
    private static final float RAD_TO_DEG = (float) (180.0 / Math.PI);
    private static final long MOTION_MIN_INTERVAL_MS = 33;   // ~30 Hz max for accel & gyro
    private static final long COMPASS_MIN_INTERVAL_MS = 66;  // ~15 Hz max for magnetometer

    private final Context context;
    private final SensorManager sensors;
    private final Sensor accel, gyro, compass, proximity;
    private final float proximityMax;

    private volatile PanelLink link;
    private boolean started;
    private long lastAccelMs, lastGyroMs, lastCompassMs;

    // Cached last battery state so we can push it immediately when PanelLink reconnects.
    private int batteryLevel = 100;
    private boolean batteryExternal, batteryCharging, batteryFull;
    private int batteryVoltageMv = 4000;
    private int batteryTempC100 = 2950;
    private boolean haveBattery;

    private final BroadcastReceiver batteryReceiver = new BroadcastReceiver() {
        @Override
        public void onReceive(Context c, Intent intent) {
            if (intent == null) return;
            updateBattery(intent);
        }
    };

    HostSensors(Context context) {
        this.context = context.getApplicationContext();
        this.sensors = (SensorManager) this.context.getSystemService(Context.SENSOR_SERVICE);
        if (sensors != null) {
            accel = sensors.getDefaultSensor(Sensor.TYPE_ACCELEROMETER);
            gyro = sensors.getDefaultSensor(Sensor.TYPE_GYROSCOPE);
            compass = sensors.getDefaultSensor(Sensor.TYPE_MAGNETIC_FIELD);
            proximity = sensors.getDefaultSensor(Sensor.TYPE_PROXIMITY);
            proximityMax = proximity != null ? proximity.getMaximumRange() : 0f;
        } else {
            accel = gyro = compass = proximity = null;
            proximityMax = 0f;
        }
    }

    void setLink(PanelLink link) {
        this.link = link;
    }

    void start() {
        if (started) return;
        started = true;
        Intent sticky = context.registerReceiver(batteryReceiver, new IntentFilter(Intent.ACTION_BATTERY_CHANGED));
        if (sticky != null) updateBattery(sticky);
        if (sensors != null) {
            if (accel != null) sensors.registerListener(this, accel, SensorManager.SENSOR_DELAY_GAME);
            if (gyro != null) sensors.registerListener(this, gyro, SensorManager.SENSOR_DELAY_GAME);
            if (compass != null) sensors.registerListener(this, compass, SensorManager.SENSOR_DELAY_UI);
            if (proximity != null) sensors.registerListener(this, proximity, SensorManager.SENSOR_DELAY_NORMAL);
        }
    }

    void stop() {
        if (!started) return;
        started = false;
        try {
            context.unregisterReceiver(batteryReceiver);
        } catch (IllegalArgumentException ignored) {
        }
        if (sensors != null) sensors.unregisterListener(this);
    }

    /** Called when PanelLink connects so iOS immediately receives the current battery state. */
    void onLinkConnected() {
        PanelLink l = link;
        if (l != null && haveBattery) {
            l.battery(batteryLevel, batteryExternal, batteryCharging, batteryFull, batteryVoltageMv, batteryTempC100);
        }
    }

    private void updateBattery(Intent intent) {
        int level = intent.getIntExtra(BatteryManager.EXTRA_LEVEL, -1);
        int scale = intent.getIntExtra(BatteryManager.EXTRA_SCALE, 100);
        if (level >= 0 && scale > 0) {
            batteryLevel = Math.max(0, Math.min(100, (level * 100) / scale));
        }
        int status = intent.getIntExtra(BatteryManager.EXTRA_STATUS, BatteryManager.BATTERY_STATUS_UNKNOWN);
        int plugged = intent.getIntExtra(BatteryManager.EXTRA_PLUGGED, 0);
        batteryExternal = plugged != 0;
        batteryCharging = status == BatteryManager.BATTERY_STATUS_CHARGING;
        batteryFull = status == BatteryManager.BATTERY_STATUS_FULL;
        int mv = intent.getIntExtra(BatteryManager.EXTRA_VOLTAGE, 4000);
        if (mv > 0) batteryVoltageMv = mv;
        int tempTenthsC = intent.getIntExtra(BatteryManager.EXTRA_TEMPERATURE, 295);
        batteryTempC100 = tempTenthsC * 10;
        haveBattery = true;

        PanelLink l = link;
        if (l != null) {
            l.battery(batteryLevel, batteryExternal, batteryCharging, batteryFull, batteryVoltageMv, batteryTempC100);
        }
    }

    @Override
    public void onSensorChanged(SensorEvent event) {
        PanelLink l = link;
        if (l == null || event == null || event.values == null) return;
        long now = SystemClock.uptimeMillis();
        switch (event.sensor.getType()) {
            case Sensor.TYPE_ACCELEROMETER:
                if (now - lastAccelMs < MOTION_MIN_INTERVAL_MS || event.values.length < 3) return;
                lastAccelMs = now;
                // Android reports m/s^2 with +g opposing gravity; iOS IOHIDAccelerometer uses g with opposite sign.
                l.sensor(PanelLink.SENSOR_ACCEL,
                        -event.values[0] / GRAVITY_MS2,
                        -event.values[1] / GRAVITY_MS2,
                        -event.values[2] / GRAVITY_MS2);
                break;
            case Sensor.TYPE_GYROSCOPE:
                if (now - lastGyroMs < MOTION_MIN_INTERVAL_MS || event.values.length < 3) return;
                lastGyroMs = now;
                // Android reports rad/s; iOS IOHIDGyro expects deg/s.
                l.sensor(PanelLink.SENSOR_GYRO,
                        event.values[0] * RAD_TO_DEG,
                        event.values[1] * RAD_TO_DEG,
                        event.values[2] * RAD_TO_DEG);
                break;
            case Sensor.TYPE_MAGNETIC_FIELD:
                if (now - lastCompassMs < COMPASS_MIN_INTERVAL_MS || event.values.length < 3) return;
                lastCompassMs = now;
                l.sensor(PanelLink.SENSOR_COMPASS, event.values[0], event.values[1], event.values[2]);
                break;
            case Sensor.TYPE_PROXIMITY:
                if (event.values.length < 1) return;
                boolean near = event.values[0] < Math.min(proximityMax, 5.0f);
                l.proximity(near);
                break;
            default:
                break;
        }
    }

    @Override
    public void onAccuracyChanged(Sensor sensor, int accuracy) {
    }
}
