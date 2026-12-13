// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.app.Activity;
import android.os.Build;
import android.os.Bundle;
import android.view.KeyEvent;
import android.view.View;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import android.window.BackEvent;
import android.window.OnBackAnimationCallback;
import android.window.OnBackInvokedDispatcher;

/**
 * The iPhone that runs on this device: boots it (Kernel) and shows its screen, on the whole
 * of this one's, with its sound. The Android volume keys are the phone's volume keys; there
 * is no side button (iOS is set not to lock: tools/fwprep/data.go).
 */
public final class MainActivity extends Activity {
    private static final long IMMERSIVE_REHIDE_DELAY_MS = 2000;

    private PanelLink link;
    private AudioLink sound;
    private PanelView panel;
    private HomeReady homeReady;
    private HostSensors sensors;
    private HostNetwork hostNetwork;
    private HostBluetooth hostBluetooth;
    private HostWifi hostWifi;
    private final Runnable reapplyImmersive = () -> {
        if (!hasWindowFocus() || isFinishing() || isInMultiWindowMode()) return;
        if (Build.VERSION.SDK_INT >= 30 && !shouldRehideSystemBarsApi30()) return;
        applyImmersiveMode();
    };

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        if (Setup.needed(this)) {  // a device not set up yet: the guide first
            startActivity(new android.content.Intent(this, SetupActivity.class));
            finish();
            return;
        }
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        if (Build.VERSION.SDK_INT >= 27 && getIntent() != null
                && getIntent().getBooleanExtra("show_when_locked", false)) {
            setShowWhenLocked(true);
            setTurnScreenOn(true);
        }
        if (Build.VERSION.SDK_INT >= 28) configureDisplayCutout();
        if (Build.VERSION.SDK_INT >= 30) getWindow().setDecorFitsSystemWindows(false);

        HostShizuku.init(this);
        panel = new PanelView(this);
        sensors = new HostSensors(this);
        hostNetwork = new HostNetwork(this);
        hostBluetooth = HostBluetooth.getInstance(this);
        hostWifi = HostWifi.getInstance(this);
        hostBluetooth.start();
        hostWifi.start();
        HostVideoEncoder.getInstance().start();
        IdroidKeepAliveService.start(this);
        link = new PanelLink(panelListener());
        panel.setLink(link);
        sensors.setLink(link);
        hostNetwork.setLink(link);
        homeReady = new HomeReady(this, panel);
        setContentView(panel);
        if (Build.VERSION.SDK_INT >= 30) installImmersiveInsetsListener();
        applyImmersiveMode();
        if (Build.VERSION.SDK_INT >= 34) followBackGestures();
        else if (Build.VERSION.SDK_INT >= 33) takeBack();
        if (savedInstanceState == null) {
            Installer.handle(this, getIntent());  // IPA files (InstallActivity)
            requestBluetoothPermissionsIfNeeded();
        }
        UpdateCheck.onLaunch(this);  // a newer release on GitHub: offered in a dialog
    }

    private void requestBluetoothPermissionsIfNeeded() {
        java.util.ArrayList<String> need = new java.util.ArrayList<>();
        if (android.os.Build.VERSION.SDK_INT >= 31) {
            if (checkSelfPermission(android.Manifest.permission.BLUETOOTH_CONNECT)
                    != android.content.pm.PackageManager.PERMISSION_GRANTED) {
                need.add(android.Manifest.permission.BLUETOOTH_CONNECT);
            }
            if (checkSelfPermission(android.Manifest.permission.BLUETOOTH_SCAN)
                    != android.content.pm.PackageManager.PERMISSION_GRANTED) {
                need.add(android.Manifest.permission.BLUETOOTH_SCAN);
            }
        }
        if (checkSelfPermission(android.Manifest.permission.ACCESS_FINE_LOCATION)
                != android.content.pm.PackageManager.PERMISSION_GRANTED) {
            need.add(android.Manifest.permission.ACCESS_FINE_LOCATION);
        }
        if (android.os.Build.VERSION.SDK_INT >= 33
                && checkSelfPermission(android.Manifest.permission.NEARBY_WIFI_DEVICES)
                != android.content.pm.PackageManager.PERMISSION_GRANTED) {
            need.add(android.Manifest.permission.NEARBY_WIFI_DEVICES);
        }
        if (android.os.Build.VERSION.SDK_INT >= 33
                && checkSelfPermission(android.Manifest.permission.POST_NOTIFICATIONS)
                != android.content.pm.PackageManager.PERMISSION_GRANTED) {
            need.add(android.Manifest.permission.POST_NOTIFICATIONS);
        }
        if (!need.isEmpty()) {
            requestPermissions(need.toArray(new String[0]), 27044);
        }
        HostShizuku.requestPermissionOnceIfRunning();
    }

    @Override
    public void onRequestPermissionsResult(int requestCode, String[] permissions, int[] grantResults) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults);
        if (requestCode == 27044) {
            if (hostBluetooth != null) hostBluetooth.onPermissionsGranted();
            if (hostWifi != null) hostWifi.onPermissionsGranted();
        }
    }

    @Override
    protected void onNewIntent(android.content.Intent intent) {
        super.onNewIntent(intent);
        setIntent(intent);
        if (Build.VERSION.SDK_INT >= 27 && intent != null
                && intent.getBooleanExtra("show_when_locked", false)) {
            setShowWhenLocked(true);
            setTurnScreenOn(true);
        }
        Installer.handle(this, intent);
    }

    /** A back from the right edge or navigation button: Home on iOS, or out of the app while booting. */
    private void backWithoutGesture() {
        if (panel.showsIos()) {
            link.key(PanelLink.USAGE_HOME, true);
            link.key(PanelLink.USAGE_HOME, false);
        } else {
            moveTaskToBack(true);
        }
    }

    private void backUnseen() {
        if (!panel.showsIos()) {
            moveTaskToBack(true);
            return;
        }
        int edge = panel.takenEdge();
        if (edge == PanelView.EDGE_RIGHT || (edge == PanelView.EDGE_NONE && hasBackButton())) {
            backWithoutGesture();
        }
    }

    private boolean hasBackButton() {
        if (Build.VERSION.SDK_INT < 29) return true;
        int id = getResources().getIdentifier("config_navBarInteractionMode", "integer", "android");
        return id != 0 && getResources().getInteger(id) != 2;
    }

    /**
     * Android's back gesture from the left edge is iOS's, as it happens: the system tells how
     * the finger moves from the moment it takes the gesture, and the panel's finger moves with
     * it (PanelView.backStart). One from the right edge (iOS has none there) and a back with
     * no gesture (the button: onBackInvoked alone, or from Android 16 a gesture of no edge) go
     * through backWithoutGesture: Home, or with no iOS on the panel, out of the app.
     */
    @android.annotation.TargetApi(34)
    private void followBackGestures() {
        getOnBackInvokedDispatcher().registerOnBackInvokedCallback(OnBackInvokedDispatcher.PRIORITY_DEFAULT,
                new OnBackAnimationCallback() {
                    private boolean following;
                    private boolean fromLeft;

                    @Override
                    public void onBackStarted(BackEvent e) {
                        fromLeft = e.getSwipeEdge() == BackEvent.EDGE_LEFT;
                        following = fromLeft && panel.backStart(e.getTouchX(), e.getTouchY());
                    }

                    @Override
                    public void onBackProgressed(BackEvent e) {
                        if (following) panel.backMove(e.getTouchX(), e.getTouchY());
                    }

                    @Override
                    public void onBackCancelled() {
                        if (following) panel.backEnd(false);
                        following = fromLeft = false;
                    }

                    @Override
                    public void onBackInvoked() {
                        boolean wasFollowing = following, wasFromLeft = fromLeft;
                        following = fromLeft = false;
                        if (wasFollowing) panel.backEnd(true);
                        else if (!wasFromLeft || !panel.showsIos()) backWithoutGesture();
                    }
                });
    }

    /** Android 13: back is a callback, with nothing of the gesture before its end. */
    @android.annotation.TargetApi(33)
    private void takeBack() {
        getOnBackInvokedDispatcher().registerOnBackInvokedCallback(OnBackInvokedDispatcher.PRIORITY_DEFAULT,
                this::backUnseen);
    }

    @Override
    public boolean dispatchKeyEvent(KeyEvent e) {
        // Before Android 13 back is a key (from 13 on, onCreate's callback has it), with nothing
        // of the gesture before its end.
        if (e.getKeyCode() == KeyEvent.KEYCODE_BACK) {
            if (e.getAction() == KeyEvent.ACTION_UP && !e.isCanceled()) backUnseen();
            return true;
        }
        int usage;
        switch (e.getKeyCode()) {
            case KeyEvent.KEYCODE_VOLUME_UP: usage = PanelLink.USAGE_VOLUME_UP; break;
            case KeyEvent.KEYCODE_VOLUME_DOWN: usage = PanelLink.USAGE_VOLUME_DOWN; break;
            default: return super.dispatchKeyEvent(e);
        }
        if (e.getRepeatCount() == 0 && (e.getAction() == KeyEvent.ACTION_DOWN || e.getAction() == KeyEvent.ACTION_UP))
            link.key(usage, e.getAction() == KeyEvent.ACTION_DOWN);
        return true;
    }

    @android.annotation.TargetApi(28)
    private void configureDisplayCutout() {
        WindowManager.LayoutParams attrs = getWindow().getAttributes();
        attrs.layoutInDisplayCutoutMode = Build.VERSION.SDK_INT >= 30
                ? WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS
                : WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES;
        getWindow().setAttributes(attrs);
    }

    @android.annotation.TargetApi(30)
    private void installImmersiveInsetsListener() {
        View decor = getWindow().getDecorView();
        decor.setOnApplyWindowInsetsListener((v, insets) -> {
            if (hasWindowFocus() && !isInMultiWindowMode()
                    && (insets.isVisible(WindowInsets.Type.statusBars())
                        || insets.isVisible(WindowInsets.Type.navigationBars()))
                    && !insets.isVisible(WindowInsets.Type.ime())) {
                v.removeCallbacks(reapplyImmersive);
                v.postDelayed(reapplyImmersive, IMMERSIVE_REHIDE_DELAY_MS);
            } else {
                v.removeCallbacks(reapplyImmersive);
            }
            return v.onApplyWindowInsets(insets);
        });
    }

    @android.annotation.TargetApi(30)
    private boolean shouldRehideSystemBarsApi30() {
        View decor = getWindow().peekDecorView();
        WindowInsets insets = decor != null ? decor.getRootWindowInsets() : null;
        if (insets == null) return true;
        if (insets.isVisible(WindowInsets.Type.ime())) return false;
        return insets.isVisible(WindowInsets.Type.statusBars())
                || insets.isVisible(WindowInsets.Type.navigationBars());
    }

    @SuppressWarnings("deprecation")
    private void applyImmersiveMode() {
        if (Build.VERSION.SDK_INT >= 30) {
            WindowInsetsController c = getWindow().getInsetsController();
            if (c != null) {
                c.hide(WindowInsets.Type.systemBars());
                c.setSystemBarsBehavior(WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
            }
        } else {
            getWindow().getDecorView().setSystemUiVisibility(
                    View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
                            | View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                            | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
                            | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                            | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                            | View.SYSTEM_UI_FLAG_FULLSCREEN);
        }
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        View decor = getWindow().peekDecorView();
        if (decor != null) decor.removeCallbacks(reapplyImmersive);
        if (hasFocus && !isInMultiWindowMode()) applyImmersiveMode();
    }

    @Override
    protected void onStart() {
        super.onStart();
        final android.content.Context app = getApplicationContext();
        new Thread(() -> {  // (it looks for a running system over the network first)
            boolean first = Setup.firstBoot(app);  // before the boot: it makes what tells
            Kernel.State state = Kernel.boot(app);
            if (state == Kernel.State.RUNNING) {
                Kernel.watchEnd(app, () -> runOnUiThread(() -> {
                    if (!isFinishing()) finishAndRemoveTask();
                }));
            }
            homeReady.start();  // after the boot: a new one has removed what the last said
            if (state == Kernel.State.FAILED)
                panel.setStatus(app.getString(R.string.status_failed), app.getString(R.string.status_failed_detail));
            else if (first)
                panel.setStatus(app.getString(R.string.status_first_boot), app.getString(R.string.status_first_boot_detail));
        }, "boot").start();
        link.start();
        sensors.start();
        hostNetwork.start();
        hostBluetooth.start();
        hostWifi.start();
        sound = new AudioLink();
        sound.start();
    }

    @Override
    protected void onStop() {
        // Keep hostWifi (port 27045) and hostBluetooth (port 27044) alive across Activity
        // pauses/stops (such as Android's WifiNetworkSpecifier or Bluetooth pairing dialogs)
        // because ikernel and guest daemons continue running in the background.
        hostNetwork.stop();
        sensors.stop();
        sound.stop();
        link.stop();
        homeReady.stop();
        link = new PanelLink(panelListener());
        panel.setLink(link);
        sensors.setLink(link);
        hostNetwork.setLink(link);
        super.onStop();
    }

    private PanelLink.Listener panelListener() {
        return new PanelLink.Listener() {
            @Override
            public void onFrame(int width, int height, java.nio.ByteBuffer pixels) {
                panel.onFrame(width, height, pixels);
            }

            @Override
            public void onPower(boolean on) {
                panel.onPower(on);
            }

            @Override
            public void onRefreshRate(int hz) {
                panel.onRefreshRate(hz);
            }

            @Override
            public void onConnection(PanelLink from, boolean connected) {
                panel.onConnection(from, connected);
                if (connected) { sensors.onLinkConnected(); hostNetwork.onLinkConnected(); }
            }
        };
    }
}
