// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.app.Application;
import android.content.Context;
import android.os.Build;
import android.util.Log;

import org.lsposed.hiddenapibypass.HiddenApiBypass;

/**
 * Unlocks Android hidden-API linking in attachBaseContext before ART loads or verifies
 * HostShizuku or any Shizuku ContentProvider / Activity class.
 */
public final class IdroidApp extends Application {
    @Override
    protected void attachBaseContext(Context base) {
        super.attachBaseContext(base);
        if (Build.VERSION.SDK_INT >= 28) {
            try {
                HiddenApiBypass.addHiddenApiExemptions("");
            } catch (Throwable t) {
                Log.w("iDroid", "HiddenApiBypass attachBaseContext failed", t);
            }
        }
    }

    @Override
    public void onCreate() {
        super.onCreate();
        CarPlayTrace.init(this);
        HostShizuku.init(this);
    }
}
