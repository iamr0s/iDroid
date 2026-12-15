// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.Context;
import android.hardware.Sensor;
import android.hardware.SensorEvent;
import android.hardware.SensorEventListener;
import android.hardware.SensorManager;
import android.hardware.display.DisplayManager;
import android.os.Build;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.SystemClock;
import android.view.Display;
import android.view.Surface;
import android.view.WindowManager;

/**
 * Event-driven, strictly on-demand bridge from Android's SensorManager to iOS's virtual
 * IOHIDEventSystem services (kernel/hostlink.h, kernel/iokit.cpp):
 * - Every sensor stays completely unregistered (0% CPU/power) until iOS sets ReportInterval > 0,
 *   and screen-rotation gravity (ORIENTATION) also suspends while the iOS screen is dark or
 *   running headless in the background.
 * - Both 6-axis DEVICE_MOTION (0xFF0C/0x05, opened by Amap 2D/3D and locationd dead-reckoning)
 *   and 9-axis COMPASS_MOTION (0xFF0C/0x04, opened by Compass.app and CLCompass7) share a single
 *   deduplicated north-referenced NWU sensor-fusion listener capped at 60 Hz, preventing
 *   duplicate 200 Hz sensor/IPC floods during heavy 3D Metal rendering while giving Amap true
 *   Magnetic North yaw.
 */
final class MotionSensors implements SensorEventListener {
    static final int ACCELEROMETER = 1, GYRO = 2, MAGNETOMETER = 3, DEVICE_MOTION = 4, ORIENTATION = 5,
            COMPASS_MOTION = 6;
    // Cap fused attitude at 60 Hz (16.67 ms) and raw IMU streams at 50 Hz (20 ms) so dual
    // CoreMotion + CLHeading subscribers never flood PanelLink / backboardd Mach IPC.
    private static final int FASTEST_FUSED_US = 16667;
    private static final int FASTEST_RAW_US = 20000;
    private static final float G = SensorManager.GRAVITY_EARTH;

    private final Context context;
    private final SensorManager manager;
    private final DisplayManager displayManager;
    private final PanelLink link;
    private final Sensor[] sensors = new Sensor[4];
    private final int[] micros = new int[7];  // what each is on at; 0: off
    private final HandlerThread thread = new HandlerThread("motion-sensors");
    private final Handler handler;
    private final DisplayManager.DisplayListener displayListener;
    // Read and written on `handler` only.
    private int cachedPortraitRotation = Surface.ROTATION_0;

    private final Sensor fusedRotation;
    private final boolean fusedIsNorthReferenced;
    private final Sensor compassMag, rate, userAcceleration, gravity;

    private boolean fusedRegistered;
    private int fusedRegisteredUs;
    private boolean fusedWithMag;
    private boolean orientationRegistered;
    private boolean screenActive = true;
    private boolean reportedLocationDemand;

    private volatile int dmTargetUs;
    private volatile int cmTargetUs;
    private long lastDmTimestamp;
    private long lastCmTimestamp;

    MotionSensors(Context context, PanelLink link) {
        this.context = context;
        this.link = link;
        manager = (SensorManager) context.getSystemService(Context.SENSOR_SERVICE);
        displayManager = (DisplayManager) context.getSystemService(Context.DISPLAY_SERVICE);
        sensors[ACCELEROMETER] = manager.getDefaultSensor(Sensor.TYPE_ACCELEROMETER);
        sensors[GYRO] = first(Sensor.TYPE_GYROSCOPE_UNCALIBRATED, Sensor.TYPE_GYROSCOPE);
        // Prefer calibrated TYPE_MAGNETIC_FIELD so iOS locationd / CLHeading receives hard-iron
        // compensated microteslas immediately without 150-250 uT raw PCB bias.
        sensors[MAGNETOMETER] = first(Sensor.TYPE_MAGNETIC_FIELD, Sensor.TYPE_MAGNETIC_FIELD_UNCALIBRATED);
        // Use north-referenced TYPE_ROTATION_VECTOR (converted ENU -> iOS NWU) for both
        // DEVICE_MOTION (0xFF0C/0x05, used by Amap 2D/3D) and COMPASS_MOTION (0xFF0C/0x04, used by
        // Compass.app & CLCompass7). Because R_z(-90 deg) leaves world +Z [0, 0, 1] invariant,
        // device-frame gravity, pitch, roll, gyro rate, and linear acceleration remain identical.
        Sensor northRot = first(Sensor.TYPE_ROTATION_VECTOR, Sensor.TYPE_GEOMAGNETIC_ROTATION_VECTOR);
        fusedRotation = northRot != null ? northRot : manager.getDefaultSensor(Sensor.TYPE_GAME_ROTATION_VECTOR);
        fusedIsNorthReferenced = northRot != null;
        compassMag = sensors[MAGNETOMETER];
        rate = manager.getDefaultSensor(Sensor.TYPE_GYROSCOPE);
        userAcceleration = manager.getDefaultSensor(Sensor.TYPE_LINEAR_ACCELERATION);
        gravity = sensors[ACCELEROMETER];
        thread.start();
        handler = new Handler(thread.getLooper());
        displayListener = new DisplayManager.DisplayListener() {
            @Override public void onDisplayAdded(int id) { cachedPortraitRotation = readPortraitSensorRotation(); }
            @Override public void onDisplayRemoved(int id) { cachedPortraitRotation = readPortraitSensorRotation(); }
            @Override public void onDisplayChanged(int id) { cachedPortraitRotation = readPortraitSensorRotation(); }
        };
        if (displayManager != null) displayManager.registerDisplayListener(displayListener, handler);
        handler.post(() -> cachedPortraitRotation = readPortraitSensorRotation());
    }

    private Sensor first(int type, int otherwise) {
        Sensor s = manager.getDefaultSensor(type);
        return s != null ? s : manager.getDefaultSensor(otherwise);
    }

    /** Suspends screen-rotation gravity sampling while the iOS screen is dark or headless. */
    synchronized void setScreenActive(boolean active) {
        if (screenActive == active) return;
        screenActive = active;
        syncOrientationLocked();
    }

    /** iOS wants a sample of `sensor` every `us` microseconds; 0: none. */
    synchronized void rate(int sensor, int us) {
        if (sensor < 1 || sensor >= micros.length || micros[sensor] == us) return;
        if (us != 0) refreshDisplayRotation();
        micros[sensor] = us;
        if (sensor == DEVICE_MOTION || sensor == COMPASS_MOTION) {
            dmTargetUs = micros[DEVICE_MOTION];
            cmTargetUs = micros[COMPASS_MOTION];
            if (dmTargetUs == 0) lastDmTimestamp = 0;
            if (cmTargetUs == 0) lastCmTimestamp = 0;
            syncFusedLocked();
        } else if (sensor == ORIENTATION) {
            flatOrientation = 0;
            syncOrientationLocked();
            if (us != 0) {
                if (pendingResync && displayOrientation != 1) {
                    pendingResync = false;
                    pulseOrientation();
                } else {
                    int cur = effectiveOrientation();
                    held = cur;
                    link.sensor(System.nanoTime(), ORIENTATION, held, 0, 0);
                }
            }
        } else {
            if (sensors[sensor] != null) {
                manager.unregisterListener(this, sensors[sensor]);
                if (us != 0) {
                    manager.registerListener(this, sensors[sensor], Math.max(us, FASTEST_RAW_US), handler);
                }
            }
        }
        syncLocationDemandLocked();
    }

    private void syncFusedLocked() {
        boolean wantDm = micros[DEVICE_MOTION] != 0;
        boolean wantCm = micros[COMPASS_MOTION] != 0;
        boolean canFallback = fusedRotation == null && gravity != null && compassMag != null;
        if ((!wantDm && !wantCm) || (fusedRotation == null && !canFallback)) {
            if (fusedRegistered) {
                manager.unregisterListener(fused);
                fusedRegistered = false;
                fusedRegisteredUs = 0;
                fusedWithMag = false;
            }
            return;
        }
        int minUs = Integer.MAX_VALUE;
        if (wantDm) minUs = Math.min(minUs, Math.max(micros[DEVICE_MOTION], FASTEST_FUSED_US));
        if (wantCm) minUs = Math.min(minUs, Math.max(micros[COMPASS_MOTION], FASTEST_FUSED_US));
        boolean needMag = (wantCm || fusedRotation == null) && compassMag != null;
        if (fusedRegistered && fusedRegisteredUs == minUs && fusedWithMag == needMag) return;

        if (fusedRegistered) manager.unregisterListener(fused);
        if (fusedRotation != null) {
            manager.registerListener(fused, fusedRotation, minUs, handler);
        } else {
            manager.registerListener(fused, gravity, minUs, handler);
        }
        if (needMag) manager.registerListener(fused, compassMag, minUs, handler);
        if (rate != null) manager.registerListener(fused, rate, minUs, handler);
        if (userAcceleration != null) manager.registerListener(fused, userAcceleration, minUs, handler);
        fusedRegistered = true;
        fusedRegisteredUs = minUs;
        fusedWithMag = needMag;
    }

    private void syncOrientationLocked() {
        boolean want = micros[ORIENTATION] != 0 && screenActive && gravity != null;
        if (want == orientationRegistered) return;
        if (orientationRegistered) {
            manager.unregisterListener(orientation);
            orientationRegistered = false;
        }
        held = 0;
        if (want) {
            manager.registerListener(orientation, gravity, SensorManager.SENSOR_DELAY_UI, handler);
            orientationRegistered = true;
        }
    }

    private void syncLocationDemandLocked() {
        boolean want = micros[MAGNETOMETER] != 0 || micros[DEVICE_MOTION] != 0 || micros[COMPASS_MOTION] != 0;
        if (want != reportedLocationDemand) {
            reportedLocationDemand = want;
            LocationLink.setMotionDemand(context, want);
        }
    }

    /** Refresh cached portrait sensor rotation (e.g. when the activity moves between displays). */
    void refreshDisplayRotation() {
        handler.post(() -> cachedPortraitRotation = readPortraitSensorRotation());
    }

    /** All off: the link is gone (a new one says again what it wants). */
    synchronized void off() {
        manager.unregisterListener(this);
        if (fusedRegistered) {
            manager.unregisterListener(fused);
            fusedRegistered = false;
            fusedRegisteredUs = 0;
            fusedWithMag = false;
        }
        if (orientationRegistered) {
            manager.unregisterListener(orientation);
            orientationRegistered = false;
        }
        handler.removeCallbacks(pulseFollowup);
        java.util.Arrays.fill(micros, 0);
        dmTargetUs = 0;
        cmTargetUs = 0;
        lastDmTimestamp = 0;
        lastCmTimestamp = 0;
        flatOrientation = 0;
        pendingResync = false;
        reportOrientation = false;
        syncLocationDemandLocked();
    }

    void quit() {
        off();
        if (displayManager != null) displayManager.unregisterDisplayListener(displayListener);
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

    /**
     * Fixed rotation from Android's hardware sensor axes to the guest's portrait device frame.
     * Independent of the current UI display rotation so CoreMotion stays device-relative when
     * the activity rotates freely (portrait-natural phones: ROTATION_0; landscape-natural
     * tablets/foldables where natural landscape is guest LandscapeLeft: ROTATION_270).
     */
    private int readPortraitSensorRotation() {
        Display d = currentDisplay();
        if (d != null) {
            Display.Mode mode = d.getMode();
            if (mode != null && mode.getPhysicalWidth() > mode.getPhysicalHeight()) {
                return Surface.ROTATION_270;
            }
        }
        return Surface.ROTATION_0;
    }

    private int portraitSensorRotation() {
        return cachedPortraitRotation;
    }

    @Override
    public void onSensorChanged(SensorEvent e) {
        float[] v = e.values;
        // Sensor events are stamped on elapsedRealtimeNanos' clock, the link's is the
        // monotonic one (System.nanoTime), which stops while the phone sleeps.
        long nanos = e.timestamp - (SystemClock.elapsedRealtimeNanos() - System.nanoTime());
        int rot = cachedPortraitRotation;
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

    // Unified 6-axis / 9-axis SPU sensor fusion listener shared by DEVICE_MOTION (0xFF0C / 0x05)
    // and COMPASS_MOTION (0xFF0C / 0x04), keeping cached rate, linear acceleration, and magnetic
    // field in natural sensor coordinates and remapping everything consistently at emission time.
    private final float[] fusedRate = new float[3], fusedAccel = new float[3];
    private final float[] compassMagRaw = new float[3], compassMagBias = new float[3];
    private final float[] fallbackGravity = new float[3], rotMatrix = new float[9];
    private final float[] fusedQuat = new float[4], enuQuat = new float[4], nwuQuat = new float[4];
    private long fusedRateTime, fusedAccelTime, compassMagTime;
    private boolean hasCompassMag, hasFallbackGravity;
    private int compassMagStatus = SensorManager.SENSOR_STATUS_ACCURACY_HIGH;

    private final SensorEventListener fused = new SensorEventListener() {
        @Override
        public void onSensorChanged(SensorEvent e) {
            if (e.sensor == rate) {
                System.arraycopy(e.values, 0, fusedRate, 0, 3);
                fusedRateTime = e.timestamp;
                return;
            }
            if (e.sensor == userAcceleration) {
                // iOS's is in g, and the acceleration itself (Android's is the force).
                for (int i = 0; i < 3; ++i) fusedAccel[i] = -e.values[i] / G;
                fusedAccelTime = e.timestamp;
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
                if (fusedRotation != null || !hasFallbackGravity) return;
                if (!quaternionFromRotationMatrix()) return;
            } else if (e.sensor == gravity && fusedRotation == null) {
                System.arraycopy(e.values, 0, fallbackGravity, 0, 3);
                hasFallbackGravity = true;
                if (!hasCompassMag || !quaternionFromRotationMatrix()) return;
            } else {
                SensorManager.getQuaternionFromVector(fusedQuat, e.values);  // w, x, y, z
            }

            int dmUs = dmTargetUs;
            int cmUs = cmTargetUs;
            boolean emitDm = dmUs != 0 && (lastDmTimestamp == 0
                    || e.timestamp - lastDmTimestamp >= Math.max(dmUs, FASTEST_FUSED_US) * 850L);
            boolean emitCm = cmUs != 0 && (lastCmTimestamp == 0
                    || e.timestamp - lastCmTimestamp >= Math.max(cmUs, FASTEST_FUSED_US) * 850L);
            if (!emitDm && !emitCm) return;

            int rot = portraitSensorRotation();
            MotionAxes.remapQuaternion(rot, fusedQuat, enuQuat);
            if (fusedIsNorthReferenced || fusedRotation == null) {
                MotionAxes.enuToNwuQuaternion(enuQuat, nwuQuat);
            } else {
                System.arraycopy(enuQuat, 0, nwuQuat, 0, 4);
            }

            float rx = 0f, ry = 0f, rz = 0f;
            if (Math.abs(e.timestamp - fusedRateTime) < 100_000_000L) {
                rx = MotionAxes.remapX(rot, fusedRate[0], fusedRate[1]);
                ry = MotionAxes.remapY(rot, fusedRate[0], fusedRate[1]);
                rz = fusedRate[2];
            }
            float ax = 0f, ay = 0f, az = 0f;
            if (Math.abs(e.timestamp - fusedAccelTime) < 100_000_000L) {
                ax = MotionAxes.remapX(rot, fusedAccel[0], fusedAccel[1]);
                ay = MotionAxes.remapY(rot, fusedAccel[0], fusedAccel[1]);
                az = fusedAccel[2];
            }
            long nanos = e.timestamp - (SystemClock.elapsedRealtimeNanos() - System.nanoTime());

            if (emitDm) {
                lastDmTimestamp = e.timestamp;
                float[] dm = new float[10];
                System.arraycopy(nwuQuat, 0, dm, 0, 4);
                dm[4] = rx;
                dm[5] = ry;
                dm[6] = rz;
                dm[7] = ax;
                dm[8] = ay;
                dm[9] = az;
                link.deviceMotion(nanos, dm);
            }

            if (emitCm) {
                lastCmTimestamp = e.timestamp;
                float[] cm = new float[18];
                System.arraycopy(nwuQuat, 0, cm, 0, 4);
                cm[4] = rx;
                cm[5] = ry;
                cm[6] = rz;
                cm[7] = ax;
                cm[8] = ay;
                cm[9] = az;
                if (hasCompassMag && Math.abs(e.timestamp - compassMagTime) < 500_000_000L) {
                    cm[10] = MotionAxes.remapX(rot, compassMagRaw[0], compassMagRaw[1]);
                    cm[11] = MotionAxes.remapY(rot, compassMagRaw[0], compassMagRaw[1]);
                    cm[12] = compassMagRaw[2];
                    cm[13] = MotionAxes.remapX(rot, compassMagBias[0], compassMagBias[1]);
                    cm[14] = MotionAxes.remapY(rot, compassMagBias[0], compassMagBias[1]);
                    cm[15] = compassMagBias[2];
                } else {
                    // Synthesize plausible 35 uT North / -35 uT Down field in device frame until
                    // the first hardware magnetometer sample arrives, passing CLCompass7's gate.
                    float qx = cm[0], qy = cm[1], qz = cm[2], qw = cm[3];
                    float nx = 1f - 2f * (qy * qy + qz * qz);
                    float ny = 2f * (qx * qy - qw * qz);
                    float nz = 2f * (qx * qz + qw * qy);
                    float ux = 2f * (qx * qz - qw * qy);
                    float uy = 2f * (qy * qz + qw * qx);
                    float uz = 1f - 2f * (qx * qx + qy * qy);
                    cm[10] = 35f * (nx - ux);
                    cm[11] = 35f * (ny - uy);
                    cm[12] = 35f * (nz - uz);
                }
                cm[16] = MotionAxes.headingFromEnuQuaternion(enuQuat);

                int calLevel = compassMagStatus >= SensorManager.SENSOR_STATUS_ACCURACY_HIGH ? 5
                        : (compassMagStatus == SensorManager.SENSOR_STATUS_ACCURACY_MEDIUM ? 4 : 2);
                float accDeg = calLevel == 5 ? 10f : (calLevel == 4 ? 15f : 25f);
                if (e.sensor == fusedRotation && e.values.length >= 5 && e.values[4] > 0f) {
                    float estDeg = (float) Math.toDegrees(e.values[4]);
                    if (estDeg <= 45f) {
                        accDeg = Math.max(10f, estDeg);
                        calLevel = accDeg <= 15f ? 5 : (accDeg <= 25f ? 4 : 2);
                    }
                }
                cm[17] = accDeg;
                link.compassMotion(nanos, cm, calLevel);
            }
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
            float r00 = rotMatrix[0], r01 = rotMatrix[3], r02 = rotMatrix[6];
            float r10 = rotMatrix[1], r11 = rotMatrix[4], r12 = rotMatrix[7];
            float r20 = rotMatrix[2], r21 = rotMatrix[5], r22 = rotMatrix[8];
            float tr = r00 + r11 + r22;
            if (tr > 0f) {
                float s = (float) Math.sqrt(tr + 1f) * 2f;
                fusedQuat[0] = 0.25f * s;
                fusedQuat[1] = (r21 - r12) / s;
                fusedQuat[2] = (r02 - r20) / s;
                fusedQuat[3] = (r10 - r01) / s;
            } else if (r00 > r11 && r00 > r22) {
                float s = (float) Math.sqrt(1f + r00 - r11 - r22) * 2f;
                fusedQuat[0] = (r21 - r12) / s;
                fusedQuat[1] = 0.25f * s;
                fusedQuat[2] = (r01 + r10) / s;
                fusedQuat[3] = (r02 + r20) / s;
            } else if (r11 > r22) {
                float s = (float) Math.sqrt(1f + r11 - r00 - r22) * 2f;
                fusedQuat[0] = (r02 - r20) / s;
                fusedQuat[1] = (r01 + r10) / s;
                fusedQuat[2] = 0.25f * s;
                fusedQuat[3] = (r12 + r21) / s;
            } else {
                float s = (float) Math.sqrt(1f + r22 - r00 - r11) * 2f;
                fusedQuat[0] = (r10 - r01) / s;
                fusedQuat[1] = (r02 + r20) / s;
                fusedQuat[2] = (r12 + r21) / s;
                fusedQuat[3] = 0.25f * s;
            }
            return true;
        }
    };

    void refreshOrientation() {
        handler.post(() -> {
            synchronized (MotionSensors.this) {
                if (gravity == null) {
                    if (micros[ORIENTATION] != 0) {
                        int cur = effectiveOrientation();
                        held = cur;
                        link.sensor(System.nanoTime(), ORIENTATION, cur, 0, 0);
                    }
                } else {
                    reportOrientation = true;
                }
            }
        });
    }

    // Which way up, sent on change or refresh. UIDeviceOrientation's numbers: 1 portrait,
    // 2 upside down, 3 landscape with the top to the left, 4 to the right, 5 face up, 6 face
    // down.
    private int displayOrientation = 1;  // UIDeviceOrientation synced to Android's display rotation (1..4)
    private int flatOrientation;         // 0=upright, 5=face up, 6=face down (from gravity Z)
    private int held;  // what was sent last; 0: none since it was turned on
    private boolean reportOrientation;
    private boolean pendingResync;  // resync requested before iOS enabled ORIENTATION
    private final Runnable pulseFollowup = this::completeOrientationPulse;

    private synchronized void completeOrientationPulse() {
        if (micros[ORIENTATION] == 0) return;
        // Always complete the synthetic portrait transition with the upright display
        // orientation (1..4), not face-up/face-down (5..6), so a landscape tablet lying flat
        // still delivers a real landscape transition to SpringBoard.
        int target = displayOrientation;
        held = target;
        link.sensor(System.nanoTime(), ORIENTATION, target, 0, 0);
    }

    private int effectiveOrientation() {
        return flatOrientation != 0 ? flatOrientation : displayOrientation;
    }

    /** Seeds the kernel's cached host orientation (for copyEvent) without emitting a HID event. */
    synchronized void seedHostOrientation() {
        link.sensor(0, ORIENTATION, effectiveOrientation(), 0, 1);
    }

    /** Syncs iOS's UIDeviceOrientation directly with Android's display quarter-turns (0..3). */
    synchronized void setDisplayQuarterTurns(int q) {
        int orient;
        switch (q & 3) {
            case 1:  orient = 3; break;  // LandscapeLeft (90 deg CCW)
            case 2:  orient = 2; break;  // PortraitUpsideDown (180 deg)
            case 3:  orient = 4; break;  // LandscapeRight (90 deg CW)
            default: orient = 1; break;  // Portrait
        }
        boolean changed = orient != displayOrientation;
        displayOrientation = orient;
        int cur = changed ? orient : effectiveOrientation();
        if (micros[ORIENTATION] != 0 && held != cur) {
            held = cur;
            link.sensor(System.nanoTime(), ORIENTATION, cur, 0, 0);
        } else {
            link.sensor(0, ORIENTATION, cur, 0, 1);
        }
    }

    /**
     * Re-emits a non-portrait orientation once SpringBoard actually shows the Home Screen.
     * Early boot sends the initial orientation as soon as locationd sets ReportInterval,
     * before SpringBoard is listening; pulsing portrait -> current orientation lets
     * SpringBoard pick up landscape on first boot without requiring a physical rotation.
     */
    synchronized void resyncOrientation() {
        if (displayOrientation == 1) return;
        if (micros[ORIENTATION] == 0) {
            pendingResync = true;
            return;
        }
        pendingResync = false;
        pulseOrientation();
    }

    private void pulseOrientation() {
        // Mark the temporary portrait transition pulse synthetic (y=1) so the kernel keeps
        // the real host orientation in copyEvent() throughout the 200 ms interval.
        handler.removeCallbacks(pulseFollowup);
        link.sensor(0, ORIENTATION, displayOrientation, 0, 1);
        held = 1;
        link.sensor(System.nanoTime(), ORIENTATION, 1, 1, 0);
        handler.postDelayed(pulseFollowup, 200);
    }
    private final SensorEventListener orientation = new SensorEventListener() {
        @Override
        public void onSensorChanged(SensorEvent e) {
            // Preserve UIDeviceOrientationFaceUp (5) and FaceDown (6) from gravity Z while
            // returning to Android's display-derived orientation (1..4) whenever upright.
            int fromG = MotionAxes.fromGravity(e.values, G, cachedPortraitRotation,
                    flatOrientation != 0 ? flatOrientation : displayOrientation);
            int nextFlat = (fromG == 5 || fromG == 6) ? fromG : 0;
            synchronized (MotionSensors.this) {
                if (nextFlat == flatOrientation && !reportOrientation) return;
                boolean forced = reportOrientation;
                reportOrientation = false;
                flatOrientation = nextFlat;
                int cur = effectiveOrientation();
                if (micros[ORIENTATION] != 0 && (cur != held || forced)) {
                    held = cur;
                    long nanos = e.timestamp - (SystemClock.elapsedRealtimeNanos() - System.nanoTime());
                    link.sensor(nanos, ORIENTATION, cur, 0, 0);
                } else {
                    link.sensor(0, ORIENTATION, cur, 0, 1);
                }
            }
        }

        @Override
        public void onAccuracyChanged(Sensor sensor, int accuracy) {
        }
    };
}
