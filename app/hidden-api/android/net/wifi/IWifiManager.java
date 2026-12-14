// SPDX-License-Identifier: GPL-3.0-or-later

package android.net.wifi;

import android.net.Network;
import android.os.Binder;
import android.os.Bundle;
import android.os.IBinder;
import android.os.IInterface;
import android.os.RemoteException;

public interface IWifiManager extends IInterface {
    boolean setWifiEnabled(String packageName, boolean enable) throws RemoteException;
    boolean startScan(String packageName, String featureId) throws RemoteException;
    boolean startScan(String packageName) throws RemoteException;
    Network getCurrentNetwork() throws RemoteException;
    WifiInfo getConnectionInfo(String callingPackage, String callingFeatureId) throws RemoteException;
    WifiInfo getConnectionInfo(String callingPackage) throws RemoteException;
    void connect(WifiConfiguration config, int netId, IActionListener listener, String packageName, Bundle extras) throws RemoteException;
    void connect(WifiConfiguration config, int netId, IActionListener listener) throws RemoteException;
    int addOrUpdateNetwork(WifiConfiguration config, String packageName, Bundle extras) throws RemoteException;
    int addOrUpdateNetwork(WifiConfiguration config, String packageName) throws RemoteException;
    boolean enableNetwork(int netId, boolean disableOthers, String packageName) throws RemoteException;
    void allowAutojoin(int netId, boolean allowAutojoin) throws RemoteException;
    boolean disconnect(String packageName) throws RemoteException;
    boolean removeNetwork(int netId, String packageName) throws RemoteException;

    abstract class Stub extends Binder implements IWifiManager {
        public static IWifiManager asInterface(IBinder obj) {
            throw new RuntimeException("Stub!");
        }
    }
}
