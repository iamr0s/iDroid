// SPDX-License-Identifier: GPL-3.0-or-later

package android.net.wifi;

import android.os.Binder;
import android.os.IBinder;
import android.os.IInterface;
import android.os.RemoteException;

public interface IActionListener extends IInterface {
    void onSuccess() throws RemoteException;
    void onFailure(int reason) throws RemoteException;

    abstract class Stub extends Binder implements IActionListener {
        public Stub() {
            throw new RuntimeException("Stub!");
        }

        public static IActionListener asInterface(IBinder obj) {
            throw new RuntimeException("Stub!");
        }

        @Override
        public IBinder asBinder() {
            throw new RuntimeException("Stub!");
        }
    }
}
