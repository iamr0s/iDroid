// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.ContentResolver;
import android.content.Context;
import android.hardware.Sensor;
import android.hardware.SensorEvent;
import android.hardware.SensorEventListener;
import android.hardware.SensorManager;
import android.os.Build;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.SystemClock;
import android.provider.Settings;
import android.view.Display;
import android.view.Surface;
import android.view.WindowManager;

/**
 * This phone's accelerometer, gyroscope and magnetometer as the iPhone's (kernel/hostlink.h):
 * each is on while iOS wants its samples, at the rate it wants them, and its samples go over the
 * panel link in iOS's terms. Android's and iOS's axes are the same (x to the right, y to the top
 * of the screen, z out of it); Android's accelerometer gives the force that holds the phone up in
 * m/s², iOS's the acceleration in g, the other way round. Gyroscope and magnetometer are the
 * uncalibrated ones where the phone has them: CoreMotion's gyro and magnetometer data are the
 * sensors' own, and its device motion takes the bias out itself.
 *
 * What the iPhone's motion coprocessor works out from them comes from Android's sensor fusion:
 * device motion (attitude from the game rotation vector, with the calibrated gyroscope's rotation
 * rate and the linear acceleration) and which way up the phone is held, from gravity.
 */
final class MotionSensors implements SensorEventListener {
    static final int ACCELEROMETER = 1, GYRO = 2, MAGNETOMETER = 3, DEVICE_MOTION = 4, ORIENTATION = 5,
            COMPASS_MOTION = 6;
    // 200 Hz: faster needs HIGH_SAMPLING_RATE_SENSORS (Android 12), and iOS asks 100 at most.
    private static final int FASTEST_US = 5000;
    private static final float G = SensorManager.GRAVITY_EARTH;

    private final Context context;
    private final SensorManager manager;
    private final ContentResolver resolver;
    private final PanelLink link;
    private final Sensor[] sensors = new Sensor[4];
    private final int[] micros = new int[7];  // what each is on at; 0: off
    private final HandlerThread thread = new HandlerThread("motion-sensors");
    private final Handler handler;

    MotionSensors(Context context, PanelLink link) {
        this.context = context;
        this.link = link;
        resolver = context.getContentResolver();
        manager = (SensorManager) context.getSystemService(Context.SENSOR_SERVICE);
        sensors[ACCELEROMETER] = manager.getDefaultSensor(Sensor.TYPE_ACCELEROMETER);
        sensors[GYRO] = first(Sensor.TYPE_GYROSCOPE_UNCALIBRATED, Sensor.TYPE_GYROSCOPE);
        // Prefer calibrated TYPE_MAGNETIC_FIELD so iOS locationd / CLHeading receives hard-iron
        // compensated microteslas immediately without 150-250 uT raw PCB bias.
        sensors[MAGNETOMETER] = first(Sensor.TYPE_MAGNETIC_FIELD, Sensor.TYPE_MAGNETIC_FIELD_UNCALIBRATED);
        // 6-axis device motion (0xFF0C / 0x05) uses game rotation vector; 9-axis SPU compass
        // device motion (0xFF0C / 0x04) uses north-referenced TYPE_ROTATION_VECTOR + magnetometer.
        rotation = first(Sensor.TYPE_GAME_ROTATION_VECTOR, Sensor.TYPE_ROTATION_VECTOR);
        compassRotation = first(Sensor.TYPE_ROTATION_VECTOR, Sensor.TYPE_GEOMAGNETIC_ROTATION_VECTOR);
        compassMag = sensors[MAGNETOMETER];
        rate = manager.getDefaultSensor(Sensor.TYPE_GYROSCOPE);
        userAcceleration = manager.getDefaultSensor(Sensor.TYPE_LINEAR_ACCELERATION);
        gravity = sensors[ACCELEROMETER];
        thread.start();
        handler = new Handler(thread.getLooper());
    }

    private Sensor first(int type, int otherwise) {
        Sensor s = manager.getDefaultSensor(type);
        return s != null ? s : manager.getDefaultSensor(otherwise);
    }

    /** iOS wants a sample of `sensor` every `us` microseconds; 0: none. */
    synchronized void rate(int sensor, int us) {
        if (sensor < 1 || sensor >= micros.length || micros[sensor] == us) return;
        if (sensor == DEVICE_MOTION) {
            if (rotation == null) return;
            if (micros[sensor] != 0) manager.unregisterListener(motion);
            micros[sensor] = us;
            if (us == 0) return;
            int at = Math.max(us, FASTEST_US);
            manager.registerListener(motion, rotation, at, handler);
            if (rate != null) manager.registerListener(motion, rate, at, handler);
            if (userAcceleration != null) manager.registerListener(motion, userAcceleration, at, handler);
        } else if (sensor == COMPASS_MOTION) {
            if (compassRotation == null && (gravity == null || compassMag == null)) return;
            if (micros[sensor] != 0) manager.unregisterListener(compass);
            micros[sensor] = us;
            if (us == 0) return;
            int at = Math.max(us, FASTEST_US);
            if (compassRotation != null) manager.registerListener(compass, compassRotation, at, handler);
            else manager.registerListener(compass, gravity, at, handler);
            if (compassMag != null) manager.registerListener(compass, compassMag, at, handler);
            if (rate != null) manager.registerListener(compass, rate, at, handler);
            if (userAcceleration != null) manager.registerListener(compass, userAcceleration, at, handler);
        } else if (sensor == ORIENTATION) {
            if (gravity == null) return;
            if (micros[sensor] != 0) manager.unregisterListener(orientation);
            micros[sensor] = us;
            held = 0;
            if (us != 0) manager.registerListener(orientation, gravity, SensorManager.SENSOR_DELAY_UI, handler);
        } else {
            if (sensors[sensor] == null) return;
            if (micros[sensor] != 0) manager.unregisterListener(this, sensors[sensor]);
            micros[sensor] = us;
            if (us != 0) manager.registerListener(this, sensors[sensor], Math.max(us, FASTEST_US), handler);
        }
    }

    /** All off: the link is gone (a new one says again what it wants). */
    synchronized void off() {
        manager.unregisterListener(this);
        manager.unregisterListener(motion);
        manager.unregisterListener(compass);
        manager.unregisterListener(orientation);
        java.util.Arrays.fill(micros, 0);
    }

    void quit() {
        off();
        thread.quitSafely();
    }

    private Display currentDisplay() {
        Display d = null;
        if (Build.VERSION.SDK_INT >= 30) {
            try {
                d = context.getDisplay();
            } catch (UnsupportedOperationException ignored) {
                // Non-visual context; fall back to the default display below.
            }
        }
        if (d == null) {
            WindowManager wm = (WindowManager) context.getSystemService(Context.WINDOW_SERVICE);
            if (wm != null) d = wm.getDefaultDisplay();
        }
        return d;
    }

    private int displayRotation() {
        Display d = currentDisplay();
        return d != null ? d.getRotation() : Surface.ROTATION_0;
    }

    private int portraitSensorRotation() {
        Display d = currentDisplay();
        if (d != null) {
            Display.Mode mode = d.getMode();
            if (mode != null && mode.getPhysicalWidth() > mode.getPhysicalHeight()) {
                return Surface.ROTATION_270;
            }
        }
        return Surface.ROTATION_0;
    }

    @Override
    public void onSensorChanged(SensorEvent e) {
        float[] v = e.values;
        // Sensor events are stamped on elapsedRealtimeNanos' clock, the link's is the
        // monotonic one (System.nanoTime), which stops while the phone sleeps.
        long nanos = e.timestamp - (SystemClock.elapsedRealtimeNanos() - System.nanoTime());
        int rot = portraitSensorRotation();
        Sensor s = e.sensor;
        float vx = v[0];
        float vy = v[1];
        float vz = v[2];
        if (s == sensors[MAGNETOMETER] && s.getType() == Sensor.TYPE_MAGNETIC_FIELD_UNCALIBRATED && v.length >= 6) {
            vx -= v[3];
            vy -= v[4];
            vz -= v[5];
        }
        float sx = MotionAxes.remapX(rot, vx, vy);
        float sy = MotionAxes.remapY(rot, vx, vy);
        if (s == sensors[ACCELEROMETER]) link.sensor(nanos, ACCELEROMETER, -sx / G, -sy / G, -vz / G);
        else if (s == sensors[GYRO]) link.sensor(nanos, GYRO, sx, sy, vz);
        else if (s == sensors[MAGNETOMETER]) link.sensor(nanos, MAGNETOMETER, sx, sy, vz);
    }

    @Override
    public void onAccuracyChanged(Sensor sensor, int accuracy) {
    }

    // Device motion: a sample with each attitude, with the latest rotation rate and user
    // acceleration (none if older than a tenth of a second: that sensor is not reporting).
    private final Sensor rotation, compassRotation, compassMag, rate, userAcceleration;
    private final float[] lastRate = new float[3], lastAcceleration = new float[3];
    private long rateTime, accelerationTime;
    private final float[] quaternion = new float[4];
    private final SensorEventListener motion = new SensorEventListener() {
        @Override
        public void onSensorChanged(SensorEvent e) {
            // Keep cached rate and userAcceleration in natural sensor coordinates and
            // remap them with the same display rotation as the attitude when emitting,
            // so a live display rotation never mixes two coordinate frames in one sample.
            if (e.sensor == rate) {
                System.arraycopy(e.values, 0, lastRate, 0, 3);
                rateTime = e.timestamp;
                return;
            }
            if (e.sensor == userAcceleration) {
                // iOS's is in g, and the acceleration itself (Android's is the force).
                for (int i = 0; i < 3; ++i) lastAcceleration[i] = -e.values[i] / G;
                accelerationTime = e.timestamp;
                return;
            }
            int rot = portraitSensorRotation();
            SensorManager.getQuaternionFromVector(quaternion, e.values);  // w, x, y, z
            float[] m = new float[10];
            MotionAxes.remapQuaternion(rot, quaternion, m);
            if (Math.abs(e.timestamp - rateTime) < 100_000_000L) {
                m[4] = MotionAxes.remapX(rot, lastRate[0], lastRate[1]);
                m[5] = MotionAxes.remapY(rot, lastRate[0], lastRate[1]);
                m[6] = lastRate[2];
            }
            if (Math.abs(e.timestamp - accelerationTime) < 100_000_000L) {
                m[7] = MotionAxes.remapX(rot, lastAcceleration[0], lastAcceleration[1]);
                m[8] = MotionAxes.remapY(rot, lastAcceleration[0], lastAcceleration[1]);
                m[9] = lastAcceleration[2];
            }
            link.deviceMotion(e.timestamp - (SystemClock.elapsedRealtimeNanos() - System.nanoTime()), m);
        }

        @Override
        public void onAccuracyChanged(Sensor sensor, int accuracy) {
        }
    };

    // 9-axis SPU compass device motion (0xFF0C / 0x04): fuses Android's north-referenced
    // TYPE_ROTATION_VECTOR (ENU -> NWU), calibrated magnetometer (uT), gyroscope (rad/s),
    // and linear acceleration (g) into iOS's 108-byte CMDeviceMotionReport::Compass.
    private final float[] compassRate = new float[3], compassAccel = new float[3];
    private final float[] compassMagRaw = new float[3], compassMagBias = new float[3];
    private final float[] fallbackGravity = new float[3], rotMatrix = new float[9];
    private final float[] compassQuat = new float[4], enuQuat = new float[4];
    private long compassRateTime, compassAccelTime, compassMagTime;
    private boolean hasCompassMag, hasFallbackGravity;
    private int compassMagStatus = SensorManager.SENSOR_STATUS_ACCURACY_HIGH;
    private final SensorEventListener compass = new SensorEventListener() {
        @Override
        public void onSensorChanged(SensorEvent e) {
            if (e.sensor == rate) {
                System.arraycopy(e.values, 0, compassRate, 0, 3);
                compassRateTime = e.timestamp;
                return;
            }
            if (e.sensor == userAcceleration) {
                for (int i = 0; i < 3; ++i) compassAccel[i] = -e.values[i] / G;
                compassAccelTime = e.timestamp;
                return;
            }
            if (e.sensor == compassMag) {
                if (e.sensor.getType() == Sensor.TYPE_MAGNETIC_FIELD_UNCALIBRATED && e.values.length >= 6) {
                    System.arraycopy(e.values, 0, compassMagRaw, 0, 3);
                    System.arraycopy(e.values, 3, compassMagBias, 0, 3);
                } else {
                    System.arraycopy(e.values, 0, compassMagRaw, 0, 3);
                    compassMagBias[0] = compassMagBias[1] = compassMagBias[2] = 0f;
                }
                if (e.accuracy > SensorManager.SENSOR_STATUS_UNRELIABLE) {
                    compassMagStatus = e.accuracy;
                }
                compassMagTime = e.timestamp;
                hasCompassMag = true;
                if (compassRotation != null || !hasFallbackGravity) return;
                if (!quaternionFromRotationMatrix()) return;
            } else if (e.sensor == gravity && compassRotation == null) {
                System.arraycopy(e.values, 0, fallbackGravity, 0, 3);
                hasFallbackGravity = true;
                if (!hasCompassMag || !quaternionFromRotationMatrix()) return;
            } else {
                SensorManager.getQuaternionFromVector(compassQuat, e.values);  // w, x, y, z
            }

            int rot = portraitSensorRotation();
            MotionAxes.remapQuaternion(rot, compassQuat, enuQuat);
            float[] m = new float[18];
            MotionAxes.enuToNwuQuaternion(enuQuat, m);  // m[0..3] = NWU x, y, z, w

            if (Math.abs(e.timestamp - compassRateTime) < 100_000_000L) {
                m[4] = MotionAxes.remapX(rot, compassRate[0], compassRate[1]);
                m[5] = MotionAxes.remapY(rot, compassRate[0], compassRate[1]);
                m[6] = compassRate[2];
            }
            if (Math.abs(e.timestamp - compassAccelTime) < 100_000_000L) {
                m[7] = MotionAxes.remapX(rot, compassAccel[0], compassAccel[1]);
                m[8] = MotionAxes.remapY(rot, compassAccel[0], compassAccel[1]);
                m[9] = compassAccel[2];
            }

            if (hasCompassMag && Math.abs(e.timestamp - compassMagTime) < 500_000_000L) {
                m[10] = MotionAxes.remapX(rot, compassMagRaw[0], compassMagRaw[1]);
                m[11] = MotionAxes.remapY(rot, compassMagRaw[0], compassMagRaw[1]);
                m[12] = compassMagRaw[2];
                m[13] = MotionAxes.remapX(rot, compassMagBias[0], compassMagBias[1]);
                m[14] = MotionAxes.remapY(rot, compassMagBias[0], compassMagBias[1]);
                m[15] = compassMagBias[2];
            } else {
                // Synthesize plausible 35 uT North / -35 uT Down field in device frame until the
                // first hardware magnetometer sample arrives, so CLCompass7's |B_horiz| > 0 gate passes.
                float qx = m[0], qy = m[1], qz = m[2], qw = m[3];
                float nx = 1f - 2f * (qy * qy + qz * qz);
                float ny = 2f * (qx * qy - qw * qz);
                float nz = 2f * (qx * qz + qw * qy);
                float ux = 2f * (qx * qz - qw * qy);
                float uy = 2f * (qy * qz + qw * qx);
                float uz = 1f - 2f * (qx * qx + qy * qy);
                m[10] = 35f * (nx - ux);
                m[11] = 35f * (ny - uy);
                m[12] = 35f * (nz - uz);
            }

            m[16] = MotionAxes.headingFromEnuQuaternion(enuQuat);

            int calLevel = compassMagStatus >= SensorManager.SENSOR_STATUS_ACCURACY_HIGH ? 5
                    : (compassMagStatus == SensorManager.SENSOR_STATUS_ACCURACY_MEDIUM ? 4 : 2);
            float accDeg = calLevel == 5 ? 10f : (calLevel == 4 ? 15f : 25f);
            if (e.sensor == compassRotation && e.values.length >= 5 && e.values[4] > 0f) {
                float estDeg = (float) Math.toDegrees(e.values[4]);
                if (estDeg <= 45f) {
                    accDeg = Math.max(10f, estDeg);
                    calLevel = accDeg <= 15f ? 5 : (accDeg <= 25f ? 4 : 2);
                }
            }
            m[17] = accDeg;
            link.compassMotion(e.timestamp - (SystemClock.elapsedRealtimeNanos() - System.nanoTime()), m, calLevel);
        }

        @Override
        public void onAccuracyChanged(Sensor sensor, int accuracy) {
            if (sensor == compassMag && accuracy > SensorManager.SENSOR_STATUS_UNRELIABLE) {
                compassMagStatus = accuracy;
            }
        }

        private boolean quaternionFromRotationMatrix() {
            float mx = compassMagRaw[0] - compassMagBias[0];
            float my = compassMagRaw[1] - compassMagBias[1];
            float mz = compassMagRaw[2] - compassMagBias[2];
            if (!SensorManager.getRotationMatrix(rotMatrix, null, fallbackGravity, new float[]{mx, my, mz})) {
                return false;
            }
            // SensorManager.getRotationMatrix returns world-to-device R^T in row-major order;
            // transpose to device-to-world R before extracting [w, x, y, z].
            float r00 = rotMatrix[0], r01 = rotMatrix[3], r02 = rotMatrix[6];
            float r10 = rotMatrix[1], r11 = rotMatrix[4], r12 = rotMatrix[7];
            float r20 = rotMatrix[2], r21 = rotMatrix[5], r22 = rotMatrix[8];
            float tr = r00 + r11 + r22;
            if (tr > 0f) {
                float s = (float) Math.sqrt(tr + 1f) * 2f;
                compassQuat[0] = 0.25f * s;
                compassQuat[1] = (r21 - r12) / s;
                compassQuat[2] = (r02 - r20) / s;
                compassQuat[3] = (r10 - r01) / s;
            } else if (r00 > r11 && r00 > r22) {
                float s = (float) Math.sqrt(1f + r00 - r11 - r22) * 2f;
                compassQuat[0] = (r21 - r12) / s;
                compassQuat[1] = 0.25f * s;
                compassQuat[2] = (r01 + r10) / s;
                compassQuat[3] = (r02 + r20) / s;
            } else if (r11 > r22) {
                float s = (float) Math.sqrt(1f + r11 - r00 - r22) * 2f;
                compassQuat[0] = (r02 - r20) / s;
                compassQuat[1] = (r01 + r10) / s;
                compassQuat[2] = 0.25f * s;
                compassQuat[3] = (r12 + r21) / s;
            } else {
                float s = (float) Math.sqrt(1f + r22 - r00 - r11) * 2f;
                compassQuat[0] = (r10 - r01) / s;
                compassQuat[1] = (r02 + r20) / s;
                compassQuat[2] = (r12 + r21) / s;
                compassQuat[3] = 0.25f * s;
            }
            return true;
        }
    };

    void refreshOrientation() {
        handler.post(() -> reportOrientation = true);
    }

    // Which way up, sent on change or refresh. UIDeviceOrientation's numbers: 1 portrait,
    // 2 upside down, 3 landscape with the top to the left, 4 to the right, 5 face up, 6 face
    // down. Held up (gravity half or more in the screen's plane), the one whose way down is
    // nearest gravity's, kept until gravity is 60 degrees from it (15 past halfway to the next):
    // a phone held for reading leans back a long way. Lying (0.9 g across the screen): face up
    // or down. In between: what it was.
    private final Sensor gravity;
    private int held;  // what was sent last; 0: none since it was turned on
    private boolean reportOrientation;
    private final SensorEventListener orientation = new SensorEventListener() {
        @Override
        public void onSensorChanged(SensorEvent e) {
            int now = Settings.System.getInt(resolver, Settings.System.ACCELEROMETER_ROTATION, 0) == 0
                    ? 1 : MotionAxes.fromGravity(e.values, G, displayRotation(), held);
            if (now == 0 || (now == held && !reportOrientation)) return;
            reportOrientation = false;
            held = now;
            link.sensor(e.timestamp - (SystemClock.elapsedRealtimeNanos() - System.nanoTime()), ORIENTATION, now, 0, 0);
        }

        @Override
        public void onAccuracyChanged(Sensor sensor, int accuracy) {
        }
    };
}
