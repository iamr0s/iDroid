// SPDX-License-Identifier: GPL-3.0-or-later

package android.bluetooth;

import android.content.AttributionSource;
import android.os.Binder;
import android.os.IBinder;
import android.os.IInterface;
import android.os.RemoteException;

public interface IBluetoothManager extends IInterface {
    String getAddress() throws RemoteException;
    String getAddress(AttributionSource attributionSource) throws RemoteException;
    String getName() throws RemoteException;
    String getName(AttributionSource attributionSource) throws RemoteException;
    boolean enable() throws RemoteException;
    boolean enable(String callingPackage) throws RemoteException;
    boolean enable(AttributionSource attributionSource) throws RemoteException;
    boolean enableNoAutoConnect(AttributionSource attributionSource) throws RemoteException;
    boolean disable() throws RemoteException;
    boolean disable(String callingPackage, boolean persist) throws RemoteException;
    boolean disable(AttributionSource attributionSource, boolean persist) throws RemoteException;

    abstract class Stub extends Binder implements IBluetoothManager {
        public static IBluetoothManager asInterface(IBinder obj) {
            throw new RuntimeException("Stub!");
        }
    }
}
