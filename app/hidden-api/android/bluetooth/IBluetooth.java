// SPDX-License-Identifier: GPL-3.0-or-later

package android.bluetooth;

import android.content.AttributionSource;
import android.os.Binder;
import android.os.IBinder;
import android.os.IInterface;
import android.os.RemoteException;

public interface IBluetooth extends IInterface {
    boolean connectAllEnabledProfiles(BluetoothDevice device) throws RemoteException;
    int connectAllEnabledProfiles(BluetoothDevice device, AttributionSource attributionSource) throws RemoteException;

    abstract class Stub extends Binder implements IBluetooth {
        public static IBluetooth asInterface(IBinder obj) {
            throw new RuntimeException("Stub!");
        }
    }
}
