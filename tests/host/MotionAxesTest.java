// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

/**
 * Host JVM unit tests for MotionAxes display-rotation remapping (vectors, quaternions,
 * and gravity-derived UIDeviceOrientation).
 */
public final class MotionAxesTest {
    private static final float G = 9.80665f;
    private static final float S2 = (float) Math.sqrt(0.5);
    private static int failures;

    private static void check(boolean cond, String msg) {
        if (!cond) {
            System.err.println("FAIL: " + msg);
            failures++;
        } else {
            System.out.println("ok " + msg);
        }
    }

    private static boolean near(float a, float b) {
        return Math.abs(a - b) < 1e-5f;
    }

    private static void testVectorRemap() {
        check(near(MotionAxes.remapX(MotionAxes.ROTATION_0, 2, 3), 2) &&
              near(MotionAxes.remapY(MotionAxes.ROTATION_0, 2, 3), 3),
              "ROTATION_0 is identity");
        check(near(MotionAxes.remapX(MotionAxes.ROTATION_90, 2, 3), -3) &&
              near(MotionAxes.remapY(MotionAxes.ROTATION_90, 2, 3), 2),
              "ROTATION_90 maps natural (+x, +y) to screen (+y, -x)");
        check(near(MotionAxes.remapX(MotionAxes.ROTATION_180, 2, 3), -2) &&
              near(MotionAxes.remapY(MotionAxes.ROTATION_180, 2, 3), -3),
              "ROTATION_180 negates both screen axes");
        check(near(MotionAxes.remapX(MotionAxes.ROTATION_270, 2, 3), 3) &&
              near(MotionAxes.remapY(MotionAxes.ROTATION_270, 2, 3), -2),
              "ROTATION_270 maps natural (+x, +y) to screen (-y, +x)");
    }

    private static void testFoldablePortraitAndLandscapeGravity() {
        // Portrait-natural phone (ROTATION_0): gravity up along +y is portrait (1),
        // +x is landscape left (3), -x is landscape right (4), -y is upside down (2).
        check(MotionAxes.fromGravity(new float[]{0, G, 0}, G, MotionAxes.ROTATION_0, 0) == 1,
              "ROTATION_0 +Y gravity is portrait (1)");
        check(MotionAxes.fromGravity(new float[]{0, -G, 0}, G, MotionAxes.ROTATION_0, 0) == 2,
              "ROTATION_0 -Y gravity is upside down (2)");
        check(MotionAxes.fromGravity(new float[]{G, 0, 0}, G, MotionAxes.ROTATION_0, 0) == 3,
              "ROTATION_0 +X gravity is landscape left (3)");
        check(MotionAxes.fromGravity(new float[]{-G, 0, 0}, G, MotionAxes.ROTATION_0, 0) == 4,
              "ROTATION_0 -X gravity is landscape right (4)");

        // Landscape-natural foldable/tablet held upright in Android portrait (ROTATION_90):
        // natural +X points up along the portrait display, so accelerometer reads (+G, 0, 0).
        check(MotionAxes.fromGravity(new float[]{G, 0, 0}, G, MotionAxes.ROTATION_90, 0) == 1,
              "ROTATION_90 +X gravity (upright portrait on landscape-natural display) is portrait (1)");
        // Same display rotated to ROTATION_270: natural -X points up -> (-G, 0, 0) is portrait (1).
        check(MotionAxes.fromGravity(new float[]{-G, 0, 0}, G, MotionAxes.ROTATION_270, 0) == 1,
              "ROTATION_270 -X gravity is portrait (1)");
        // Turned 90° sideways while display stays locked at ROTATION_90: natural -Y points up -> landscape left (3).
        check(MotionAxes.fromGravity(new float[]{0, -G, 0}, G, MotionAxes.ROTATION_90, 0) == 3,
              "ROTATION_90 -Y gravity is landscape left (3)");
        // Face up / face down are unaffected by display rotation around Z.
        check(MotionAxes.fromGravity(new float[]{0, 0, G}, G, MotionAxes.ROTATION_90, 0) == 5,
              "ROTATION_90 +Z gravity stays face up (5)");
        check(MotionAxes.fromGravity(new float[]{0, 0, -G}, G, MotionAxes.ROTATION_270, 0) == 6,
              "ROTATION_270 -Z gravity stays face down (6)");
        // Hysteresis holds current portrait within 60° tilt on a rotated display.
        float tilt = (float) Math.toRadians(50);
        check(MotionAxes.fromGravity(new float[]{G * (float) Math.cos(tilt), G * (float) Math.sin(tilt), 0},
                G, MotionAxes.ROTATION_90, 1) == 1,
              "ROTATION_90 preserves 60-degree hysteresis");
    }

    private static void testFoldingDisplay() {
        // Same natural sample before, during and after switching to a landscape panel.
        float[] q = {S2, 0, 0, -S2}, out = new float[4];
        for (int width : new int[]{1080, 2400, 1080}) {
            int rot = MotionAxes.portraitRotation(width, 1800);
            MotionAxes.remapQuaternion(rot, q, out);
            float x = MotionAxes.remapX(rot, -G, 0), y = MotionAxes.remapY(rot, -G, 0);
            boolean inner = width == 2400;
            check(near(x, inner ? 0 : -G) && near(y, inner ? G : 0) &&
                  near(out[2], inner ? 0 : -S2) && near(out[3], inner ? 1 : S2),
                  "portrait vectors and attitude for physical width " + width);
        }
    }

    private static void testQuaternionRemap() {
        float[] out = new float[10];
        // Device rotated +90° CCW in world space -> q_dev = (cos 45°, 0, 0, +sin 45°).
        // At ROTATION_90 the screen aligns with world, so screen attitude must be identity (0, 0, 0, 1).
        MotionAxes.remapQuaternion(MotionAxes.ROTATION_90, new float[]{S2, 0, 0, S2}, out);
        check(near(out[0], 0) && near(out[1], 0) && near(out[2], 0) && near(Math.abs(out[3]), 1),
              "ROTATION_90 cancels +90° Z natural attitude to identity");

        // Device rotated -90° CW in world space -> q_dev = (cos 45°, 0, 0, -sin 45°).
        // At ROTATION_270 the screen aligns with world -> identity.
        MotionAxes.remapQuaternion(MotionAxes.ROTATION_270, new float[]{S2, 0, 0, -S2}, out);
        check(near(out[0], 0) && near(out[1], 0) && near(out[2], 0) && near(Math.abs(out[3]), 1),
              "ROTATION_270 cancels -90° Z natural attitude to identity");

        // Device rotated 180° in world space -> q_dev = (0, 0, 0, 1).
        // At ROTATION_180 the screen aligns with world -> identity (sign +/-1).
        MotionAxes.remapQuaternion(MotionAxes.ROTATION_180, new float[]{0, 0, 0, 1}, out);
        check(near(out[0], 0) && near(out[1], 0) && near(out[2], 0) && near(Math.abs(out[3]), 1),
              "ROTATION_180 cancels 180° Z natural attitude to identity");

        // Mixed-axis attitude verification: pitch +90° around natural X -> q_dev = (c, c, 0, 0),
        // which maps natural (+X, +Y, +Z) -> world (+X, +Z, -Y).
        // For every display rotation, rotating screen basis vectors e_x, e_y, e_z by q_screen
        // must match rotating their natural counterparts by q_dev:
        //   ROTATION_90:  screen +X = nat -Y -> -Z_w; screen +Y = nat +X -> +X_w; screen +Z = nat +Z -> -Y_w
        //   ROTATION_180: screen +X = nat -X -> -X_w; screen +Y = nat -Y -> -Z_w; screen +Z = nat +Z -> -Y_w
        //   ROTATION_270: screen +X = nat +Y -> +Z_w; screen +Y = nat -X -> -X_w; screen +Z = nat +Z -> -Y_w
        float[] pitchX90 = {S2, S2, 0, 0};
        checkScreenBasis(MotionAxes.ROTATION_0,   pitchX90,  1,  0,  0,   0,  0,  1,   0, -1,  0);
        checkScreenBasis(MotionAxes.ROTATION_90,  pitchX90,  0,  0, -1,   1,  0,  0,   0, -1,  0);
        checkScreenBasis(MotionAxes.ROTATION_180, pitchX90, -1,  0,  0,   0,  0, -1,   0, -1,  0);
        checkScreenBasis(MotionAxes.ROTATION_270, pitchX90,  0,  0,  1,  -1,  0,  0,   0, -1,  0);

        // Arbitrary unit quaternion preserves unit norm across every rotation.
        float[] q = {0.5f, 0.5f, 0.5f, 0.5f};
        for (int rot = 0; rot <= 3; ++rot) {
            MotionAxes.remapQuaternion(rot, q, out);
            float norm2 = out[0] * out[0] + out[1] * out[1] + out[2] * out[2] + out[3] * out[3];
            check(near(norm2, 1f), "rotation " + rot + " preserves quaternion unit norm");
        }
    }

    private static void checkScreenBasis(
            int rot, float[] qDev,
            float ex0, float ex1, float ex2,
            float ey0, float ey1, float ey2,
            float ez0, float ez1, float ez2) {
        float[] out = new float[10];
        MotionAxes.remapQuaternion(rot, qDev, out);
        float x = out[0], y = out[1], z = out[2], w = out[3];
        // Columns of rotation matrix R(q) = images of screen basis e_x, e_y, e_z in world space.
        float rx0 = 1 - 2 * (y * y + z * z), rx1 = 2 * (x * y + w * z), rx2 = 2 * (x * z - w * y);
        float ry0 = 2 * (x * y - w * z),     ry1 = 1 - 2 * (x * x + z * z), ry2 = 2 * (y * z + w * x);
        float rz0 = 2 * (x * z + w * y),     rz1 = 2 * (y * z - w * x),     rz2 = 1 - 2 * (x * x + y * y);
        check(near(rx0, ex0) && near(rx1, ex1) && near(rx2, ex2) &&
              near(ry0, ey0) && near(ry1, ey1) && near(ry2, ey2) &&
              near(rz0, ez0) && near(rz1, ez1) && near(rz2, ez2),
              "mixed-axis pitchX90 rotation " + rot + " maps screen basis to expected world axes");
    }

    private static boolean nearDeg(float got, float want) {
        float d = Math.abs(got - want) % 360f;
        if (d > 180f) d = 360f - d;
        return d < 1e-2f;
    }

    private static void testEnuToNwuAndCompassHeading() {
        float[] enu = new float[4];
        float[] nwu = new float[4];

        // 1. Flat face-up pointing Magnetic North (ENU identity [w=1, 0, 0, 0]):
        //    - Heading must be 0°.
        //    - In iOS NWU (+X=North, +Y=West, +Z=Up), locationd's Row 0 of R(q_nwu)
        //      (Magnetic North in device frame) must point along +Y_screen (0, +1, 0),
        //      and -Row 2 (gravity in device frame) must be (0, 0, -1).
        MotionAxes.remapQuaternion(MotionAxes.ROTATION_0, new float[]{1, 0, 0, 0}, enu);
        MotionAxes.enuToNwuQuaternion(enu, nwu);
        check(nearDeg(MotionAxes.headingFromEnuQuaternion(enu), 0f), "flat North heading is 0°");
        float qx = nwu[0], qy = nwu[1], qz = nwu[2], qw = nwu[3];
        float northDevX = 1f - 2f * (qy * qy + qz * qz);
        float northDevY = 2f * (qx * qy - qw * qz);
        float northDevZ = 2f * (qx * qz + qw * qy);
        float gravDevX = -2f * (qx * qz - qw * qy);
        float gravDevY = -2f * (qy * qz + qw * qx);
        float gravDevZ = -(1f - 2f * (qx * qx + qy * qy));
        check(near(northDevX, 0f) && near(northDevY, 1f) && near(northDevZ, 0f),
              "NWU attitude Row 0 places Magnetic North along +Y_screen");
        check(near(gravDevX, 0f) && near(gravDevY, 0f) && near(gravDevZ, -1f),
              "NWU attitude -Row 2 places gravity along -Z_screen when flat face-up");

        // 2. Flat face-up rotated clockwise to East (90°), South (180°), West (270°):
        //    Turning phone CW by H around +Z corresponds to q_dev = (cos(-H/2), 0, 0, sin(-H/2)).
        float[] headings = {0f, 45f, 90f, 135f, 180f, 225f, 270f, 315f};
        for (float h : headings) {
            double half = Math.toRadians(-h * 0.5);
            float[] qDev = {(float) Math.cos(half), 0f, 0f, (float) Math.sin(half)};
            MotionAxes.remapQuaternion(MotionAxes.ROTATION_0, qDev, enu);
            MotionAxes.enuToNwuQuaternion(enu, nwu);
            float norm2 = nwu[0] * nwu[0] + nwu[1] * nwu[1] + nwu[2] * nwu[2] + nwu[3] * nwu[3];
            check(near(norm2, 1f), "NWU quaternion preserves unit norm at " + h + "°");
            check(nearDeg(MotionAxes.headingFromEnuQuaternion(enu), h),
                  "flat compass heading matches " + h + "°");
        }

        // 3. Upright 90° portrait (user holding phone vertically looking at screen):
        //    q_enu = q_z(-H) * q_x(+90°). Sightline out of back camera (-Z_screen) points along H,
        //    and screen +Y points straight up (+Z_world).
        for (float h : new float[]{0f, 45f, 90f, 180f, 270f}) {
            double half = Math.toRadians(-h * 0.5);
            float cz = (float) Math.cos(half), sz = (float) Math.sin(half);
            // Hamilton product (cz, 0, 0, sz) * (S2, S2, 0, 0) in [w, x, y, z] order:
            float[] qUpright = {cz * S2, cz * S2, sz * S2, sz * S2};
            MotionAxes.remapQuaternion(MotionAxes.ROTATION_0, qUpright, enu);
            // World Z component of screen +Y axis: 2 * (y*z + w*x) in [x, y, z, w] order.
            float screenYWorldZ = 2f * (enu[1] * enu[2] + enu[3] * enu[0]);
            check(near(screenYWorldZ, 1f),
                  "upright 90° portrait screen +Y points upward at " + h + "°");
            check(nearDeg(MotionAxes.headingFromEnuQuaternion(enu), h),
                  "upright 90° portrait compass heading avoids gimbal lock at " + h + "°");
        }

        // 4. Verify R_z(-90 deg) ENU -> NWU conversion preserves device-frame gravity [0, 0, -1]
        //    identically across arbitrary 3D pitch/roll/yaw attitudes (so switching 6-axis
        //    DEVICE_MOTION 0xFF0C/0x05 to north-referenced NWU for Amap 2D/3D keeps identical
        //    pitch/roll/gravity for non-compass 6-axis apps).
        float[] tilted = {0.8535534f, 0.3535534f, 0.3535534f, 0.1464466f};
        MotionAxes.remapQuaternion(MotionAxes.ROTATION_0, tilted, enu);
        MotionAxes.enuToNwuQuaternion(enu, nwu);
        float ex = enu[0], ey = enu[1], ez = enu[2], ew = enu[3];
        float nx = nwu[0], ny = nwu[1], nz = nwu[2], nw = nwu[3];
        float gEnuX = -2f * (ex * ez - ew * ey);
        float gEnuY = -2f * (ey * ez + ew * ex);
        float gEnuZ = -(1f - 2f * (ex * ex + ey * ey));
        float gNwuX = -2f * (nx * nz - nw * ny);
        float gNwuY = -2f * (ny * nz + nw * nx);
        float gNwuZ = -(1f - 2f * (nx * nx + ny * ny));
        check(near(gEnuX, gNwuX) && near(gEnuY, gNwuY) && near(gEnuZ, gNwuZ),
              "ENU -> NWU preserves device-frame gravity vector identically");
    }

    private static void testGnssCourseAndSpeedFilter() {
        check(near(MotionAxes.filterSpeed(false, 5f), -1f), "missing speed reports -1");
        check(near(MotionAxes.filterSpeed(true, 0.2f), 0.2f), "valid low speed is preserved");
        check(near(MotionAxes.filterSpeed(true, 3.5f), 3.5f), "moving speed passes through");
        check(near(MotionAxes.filterCourse(true, 180f, true, 0.2f), -1f),
              "low-speed bearing is suppressed while low speed survives");

        // Stationary or slow walk (< 1.0 m/s): stale Android bearing must NOT override compass heading.
        check(near(MotionAxes.filterCourse(true, 247f, true, 0f), -1f),
              "stationary stale Android bearing is suppressed (-1) so Amap uses compass heading");
        check(near(MotionAxes.filterCourse(true, 132f, true, 0.6f), -1f),
              "sub-1 m/s noisy bearing is suppressed (-1)");
        check(near(MotionAxes.filterCourse(true, 90f, false, 0f), -1f),
              "bearing without speed is suppressed (-1)");
        check(near(MotionAxes.filterCourse(false, 90f, true, 8f), -1f),
              "missing bearing reports -1");
        check(near(MotionAxes.filterCourse(true, 275.5f, true, 1.5f), 275.5f),
              "moving >= 1.0 m/s emits normalized true course");
        check(near(MotionAxes.filterCourse(true, -15f, true, 5.0f), 345f),
              "negative bearing wraps to [0, 360)");

        // Compass calibration gating: uncalibrated default HIGH without heading estimate must suppress.
        float[] accOut = new float[1];
        check(MotionAxes.compassCalibration(3, false, 3, -1f, accOut) == 0,
              "uncalibrated mag default HIGH without heading estimate is suppressed");
        check(MotionAxes.compassCalibration(0, true, 3, -1f, accOut) == 0,
              "unreliable calibrated mag is suppressed");
        check(MotionAxes.compassCalibration(0, true, 3, 0.1f, accOut) == 0,
              "unreliable calibrated mag suppresses even with heading estimate");
        check(MotionAxes.compassCalibration(3, true, 3, -1f, accOut) == 5 && near(accOut[0], 10f),
              "calibrated mag HIGH maps to level 5 / 10 deg");
        check(MotionAxes.compassCalibration(3, false, 3, (float) Math.toRadians(20.0), accOut) == 4
                  && near(accOut[0], 20f),
              "explicit 20 deg heading estimate maps to level 4 even without calibrated mag");
    }

    public static void main(String[] args) {
        testVectorRemap();
        testFoldablePortraitAndLandscapeGravity();
        testFoldingDisplay();
        testQuaternionRemap();
        testEnuToNwuAndCompassHeading();
        testGnssCourseAndSpeedFilter();
        if (failures > 0) {
            System.err.println(failures + " failed");
            System.exit(1);
        }
        System.out.println("all passed");
    }
}
