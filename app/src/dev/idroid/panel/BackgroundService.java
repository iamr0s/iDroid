// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ServiceInfo;
import android.os.Build;
import android.os.IBinder;
import android.util.Log;

import java.nio.ByteBuffer;

/**
 * Keeps the app's process, and with it iOS, running while the app is not on the screen: a
 * foreground service with a quiet notification. Without it the system ended the process
 * soon after the user went elsewhere (seen on the Galaxy S24 Ultra), so iOS's timers and
 * notifications stopped, and the next visit booted iOS again. Started once a boot has the
 * system running, while the app is in the foreground (a background start is refused), and
 * stopped when the system ends: a failed boot, its end, a shut down or a device switch.
 */
public final class BackgroundService extends Service {
    private static final String CHANNEL = "running";
    private static final int NOTIFICATION = 2;

    private static volatile BackgroundService running;
    private static volatile boolean panelVisible;
    private PanelLink headlessLink;

    private static final PanelLink.Listener NOOP_PANEL = new PanelLink.Listener() {
        @Override public boolean onFrame(int width, int height, ByteBuffer pixels) { return false; }
        @Override public void onPower(PanelLink source, boolean on, int refreshHz) {}
        @Override public void onConnection(PanelLink source, boolean connected) {}
    };

    static void setPanelVisible(Context c, boolean visible) {
        panelVisible = visible;
        BackgroundService s = running;
        if (s != null) s.syncHeadless();
    }

    private synchronized void syncHeadless() {
        boolean want = running == this && !panelVisible && Device.current(this).ios() && Kernel.panelAnswers(this);
        if (want) {
            if (headlessLink == null) {
                PanelLink l = new PanelLink(NOOP_PANEL, this);
                l.setHeadless(true);
                l.start(PanelLink.socketPath(this));
                headlessLink = l;
            }
        } else if (headlessLink != null) {
            headlessLink.stop();
            headlessLink = null;
        }
    }

    static void start(Context c) {
        try {
            c.startForegroundService(new Intent(c, BackgroundService.class));
        } catch (RuntimeException e) {  // ForegroundServiceStartNotAllowedException, and the like
            Log.w("iDroid", "cannot keep iOS running in the background", e);
        }
    }

    /** The system has ended: the notification goes, and the process is no longer held. */
    static void stop() {
        BackgroundService s = running;
        if (s != null) s.stopSelf();
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        running = this;
        CharSequence title = Device.current(this).words(getString(R.string.running_title));
        NotificationManager nm = getSystemService(NotificationManager.class);
        nm.createNotificationChannel(new NotificationChannel(CHANNEL, getString(R.string.running_channel),
                NotificationManager.IMPORTANCE_LOW));  // (MIN makes the system add a louder notice)
        PendingIntent open = PendingIntent.getActivity(this, 0,
                new Intent(this, MainActivity.class).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK),
                PendingIntent.FLAG_IMMUTABLE);
        Notification n = new Notification.Builder(this, CHANNEL)
                .setSmallIcon(R.drawable.ic_launcher_monochrome)
                .setContentTitle(title)
                .setContentText(getString(R.string.running_text))
                .setContentIntent(open)
                .setOngoing(true)
                .build();
        boolean startedFg = false;
        if (Build.VERSION.SDK_INT >= 29 && LocationLink.granted(this)) {
            try {
                startForeground(NOTIFICATION, n, ServiceInfo.FOREGROUND_SERVICE_TYPE_LOCATION);
                startedFg = true;
            } catch (RuntimeException e) {
                Log.w("iDroid", "cannot promote BackgroundService to location FGS", e);
            }
        }
        if (!startedFg) startForeground(NOTIFICATION, n);
        if (Device.current(this).ios()) {
            LocationLink.start(this);
            syncHeadless();
        }
        // Not restarted by the system: a new process has no system running until a boot.
        return START_NOT_STICKY;
    }

    @Override
    public void onDestroy() {
        if (running == this) running = null;
        synchronized (this) {
            if (headlessLink != null) {
                headlessLink.stop();
                headlessLink = null;
            }
        }
        LocationLink.stop(this);
        super.onDestroy();
    }

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }
}
