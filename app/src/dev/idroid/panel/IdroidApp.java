// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.app.Application;
import android.content.Context;

/**
 * Unlocks non-SDK hidden API reflection exemptions before providers initialize and starts the
 * optional privilege backend listener without blocking startup.
 */
public final class IdroidApp extends Application {
    @Override
    protected void attachBaseContext(Context base) {
        super.attachBaseContext(base);
        HostPrivilege.unlockHiddenApis();
    }

    @Override
    public void onCreate() {
        super.onCreate();
        HostPrivilege.init(this);
    }
}
