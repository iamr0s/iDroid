// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.Manifest;
import android.annotation.SuppressLint;
import android.content.Context;
import android.content.pm.PackageManager;
import android.net.ConnectivityManager;
import android.net.Network;
import android.net.NetworkCapabilities;
import android.net.NetworkRequest;
import android.net.wifi.ScanResult;
import android.net.wifi.WifiInfo;
import android.net.wifi.WifiManager;
import android.net.wifi.WifiNetworkSpecifier;
import android.os.Build;
import android.util.Log;

import java.io.BufferedReader;
import java.io.IOException;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.net.InetAddress;
import java.net.ServerSocket;
import java.net.Socket;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Collections;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

/**
 * Non-root Android Wi-Fi compatibility bridge on 127.0.0.1:27045.
 * Exposes real Android WifiManager state, nearby SSID scan list, and Android 10+
 * WifiNetworkSpecifier peer/SoftAP association (needed for Wi-Fi list & Wireless CarPlay)
 * to ikernel / guest daemons over newline-delimited JSON.
 */
final class HostWifi {
    private static final String TAG = "iDroid";
    static final int PORT = 27045;
    private static HostWifi instance;

    static synchronized HostWifi getInstance(Context context) {
        if (instance == null) {
            instance = new HostWifi(context.getApplicationContext());
        }
        return instance;
    }

    private final Context context;
    private final WifiManager wifi;
    private final ConnectivityManager cm;

    private volatile boolean running;
    private ServerSocket server;
    private Thread acceptThread;
    private ConnectivityManager.NetworkCallback activeNetworkCb;

    HostWifi(Context context) {
        this.context = context.getApplicationContext();
        this.wifi = (WifiManager) this.context.getSystemService(Context.WIFI_SERVICE);
        this.cm = (ConnectivityManager) this.context.getSystemService(Context.CONNECTIVITY_SERVICE);
    }

    void start() {
        if (running) return;
        running = true;
        acceptThread = new Thread(this::acceptLoop, "wifi-bridge");
        acceptThread.start();
    }

    void stop() {
        running = false;
        releaseRequestedNetwork();
        ServerSocket s = server;
        server = null;
        if (s != null) {
            try { s.close(); } catch (IOException ignored) { }
        }
        if (acceptThread != null) acceptThread.interrupt();
    }

    private boolean hasLocationOrNearbyWifi() {
        boolean fine = context.checkSelfPermission(Manifest.permission.ACCESS_FINE_LOCATION)
                == PackageManager.PERMISSION_GRANTED;
        if (Build.VERSION.SDK_INT >= 33) {
            boolean nearby = context.checkSelfPermission(Manifest.permission.NEARBY_WIFI_DEVICES)
                    == PackageManager.PERMISSION_GRANTED;
            return fine || nearby;
        }
        return fine;
    }

    private void acceptLoop() {
        try {
            ServerSocket ss = new ServerSocket(PORT, 8, InetAddress.getByName("127.0.0.1"));
            ss.setReuseAddress(true);
            server = ss;
            while (running) {
                Socket client = ss.accept();
                client.setTcpNoDelay(true);
                new Thread(() -> handleClient(client), "wifi-client").start();
            }
        } catch (IOException e) {
            if (running) Log.w(TAG, "wifi-bridge stopped: " + e.getMessage());
        }
    }

    private void handleClient(Socket sock) {
        try (Socket s = sock;
             BufferedReader in = new BufferedReader(new InputStreamReader(s.getInputStream(), StandardCharsets.UTF_8));
             OutputStream out = s.getOutputStream()) {
            String line;
            while (running && (line = in.readLine()) != null) {
                line = line.trim();
                if (line.isEmpty()) continue;
                String resp = dispatch(line);
                out.write((resp + "\n").getBytes(StandardCharsets.UTF_8));
                out.flush();
            }
        } catch (IOException ignored) {
        }
    }

    private String dispatch(String json) {
        String op = jsonString(json, "op");
        if (op == null) return "{\"ok\":false,\"error\":\"missing_op\"}";
        switch (op) {
            case "state":
                return handleState();
            case "scan":
                return handleScan();
            case "connect":
                return handleConnect(jsonString(json, "ssid"), jsonString(json, "psk"));
            case "disconnect":
                releaseRequestedNetwork();
                return "{\"ok\":true}";
            default:
                return "{\"ok\":false,\"error\":\"unsupported_op\"}";
        }
    }

    @SuppressLint("MissingPermission")
    private String handleState() {
        if (wifi == null) {
            return "{\"ok\":true,\"enabled\":false,\"connected\":false,\"ssid\":\"\",\"bssid\":\"00:00:00:00:00:00\",\"rssi\":-100,\"freq\":0,\"channel\":0,\"link_speed\":0,\"ip\":\"0.0.0.0\"}";
        }
        boolean enabled = wifi.isWifiEnabled();
        String ssid = "";
        String bssid = "00:00:00:00:00:00";
        int rssi = -100;
        int freq = 0;
        int linkSpeed = 0;
        int ipInt = 0;
        boolean connected = false;

        WifiInfo info = getActiveWifiInfo();
        if (info != null && info.getNetworkId() != -1) {
            connected = true;
            String rawSsid = info.getSSID();
            if (rawSsid != null && !"<unknown ssid>".equals(rawSsid)) {
                ssid = stripQuotes(rawSsid);
            }
            if (info.getBSSID() != null) bssid = info.getBSSID();
            rssi = info.getRssi();
            freq = info.getFrequency();
            linkSpeed = info.getLinkSpeed();
            ipInt = info.getIpAddress();
        } else if (enabled && cm != null) {
            Network active = cm.getActiveNetwork();
            NetworkCapabilities caps = active != null ? cm.getNetworkCapabilities(active) : null;
            if (caps != null && caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI)) {
                connected = true;
                if (info != null) {
                    String rawSsid = info.getSSID();
                    if (rawSsid != null && !"<unknown ssid>".equals(rawSsid)) ssid = stripQuotes(rawSsid);
                    if (info.getBSSID() != null) bssid = info.getBSSID();
                    rssi = info.getRssi();
                    freq = info.getFrequency();
                    linkSpeed = info.getLinkSpeed();
                    ipInt = info.getIpAddress();
                }
            }
        }
        int channel = freqToChannel(freq);
        String ip = String.format("%d.%d.%d.%d", ipInt & 0xff, (ipInt >> 8) & 0xff, (ipInt >> 16) & 0xff, (ipInt >> 24) & 0xff);
        return "{\"ok\":true,\"enabled\":" + enabled
                + ",\"connected\":" + connected
                + ",\"ssid\":\"" + esc(ssid) + "\""
                + ",\"bssid\":\"" + esc(bssid) + "\""
                + ",\"rssi\":" + rssi
                + ",\"freq\":" + freq
                + ",\"channel\":" + channel
                + ",\"link_speed\":" + linkSpeed
                + ",\"ip\":\"" + ip + "\""
                + ",\"perm\":" + hasLocationOrNearbyWifi() + "}";
    }

    @SuppressLint("MissingPermission")
    private WifiInfo getActiveWifiInfo() {
        if (cm != null && Build.VERSION.SDK_INT >= 29) {
            Network active = cm.getActiveNetwork();
            NetworkCapabilities caps = active != null ? cm.getNetworkCapabilities(active) : null;
            if (caps != null && caps.getTransportInfo() instanceof WifiInfo) {
                return (WifiInfo) caps.getTransportInfo();
            }
        }
        return wifi != null ? wifi.getConnectionInfo() : null;
    }

    @SuppressLint("MissingPermission")
    @SuppressWarnings("deprecation")
    private String handleScan() {
        if (wifi == null || !wifi.isWifiEnabled()) {
            return "{\"ok\":true,\"networks\":[]}";
        }
        if (!hasLocationOrNearbyWifi()) {
            return "{\"ok\":false,\"error\":\"permission_denied\",\"networks\":[]}";
        }
        try {
            wifi.startScan();
        } catch (Throwable ignored) {
        }
        List<ScanResult> raw;
        try {
            raw = wifi.getScanResults();
        } catch (SecurityException e) {
            return "{\"ok\":false,\"error\":\"permission_denied\",\"networks\":[]}";
        }
        if (raw == null) raw = Collections.emptyList();

        // Deduplicate by SSID, keeping the strongest AP per SSID.
        Map<String, ScanResult> best = new LinkedHashMap<>();
        for (ScanResult sr : raw) {
            String ssid = sr.SSID;
            if (ssid == null || ssid.isEmpty()) continue;
            ScanResult prev = best.get(ssid);
            if (prev == null || sr.level > prev.level) best.put(ssid, sr);
        }
        List<ScanResult> sorted = new ArrayList<>(best.values());
        sorted.sort((a, b) -> Integer.compare(b.level, a.level));

        StringBuilder sb = new StringBuilder("{\"ok\":true,\"networks\":[");
        boolean first = true;
        int count = 0;
        for (ScanResult sr : sorted) {
            if (count++ >= 48) break;
            if (!first) sb.append(',');
            first = false;
            String sec = securityOf(sr.capabilities);
            sb.append("{\"ssid\":\"").append(esc(sr.SSID))
              .append("\",\"bssid\":\"").append(esc(sr.BSSID != null ? sr.BSSID : "00:00:00:00:00:00"))
              .append("\",\"rssi\":").append(sr.level)
              .append(",\"freq\":").append(sr.frequency)
              .append(",\"channel\":").append(freqToChannel(sr.frequency))
              .append(",\"security\":\"").append(sec).append("\"}");
        }
        sb.append("]}");
        return sb.toString();
    }

    private String handleConnect(String ssid, String psk) {
        if (ssid == null || ssid.isEmpty()) return "{\"ok\":false,\"error\":\"missing_ssid\"}";
        if (cm == null || Build.VERSION.SDK_INT < 29) {
            return "{\"ok\":false,\"error\":\"unsupported_android_version\"}";
        }
        releaseRequestedNetwork();
        try {
            WifiNetworkSpecifier.Builder b = new WifiNetworkSpecifier.Builder().setSsid(ssid);
            if (psk != null && !psk.isEmpty()) b.setWpa2Passphrase(psk);
            NetworkRequest req = new NetworkRequest.Builder()
                    .addTransportType(NetworkCapabilities.TRANSPORT_WIFI)
                    .setNetworkSpecifier(b.build())
                    .build();
            ConnectivityManager.NetworkCallback cb = new ConnectivityManager.NetworkCallback() {
                @Override
                public void onAvailable(Network network) {
                    Log.i(TAG, "wifi-bridge: joined " + ssid);
                }
                @Override
                public void onUnavailable() {
                    Log.w(TAG, "wifi-bridge: failed to join " + ssid);
                }
            };
            activeNetworkCb = cb;
            cm.requestNetwork(req, cb);
            return "{\"ok\":true,\"status\":\"connecting\"}";
        } catch (Throwable t) {
            return "{\"ok\":false,\"error\":\"" + esc(t.getMessage() != null ? t.getMessage() : "connect_failed") + "\"}";
        }
    }

    private void releaseRequestedNetwork() {
        ConnectivityManager.NetworkCallback cb = activeNetworkCb;
        activeNetworkCb = null;
        if (cb != null && cm != null) {
            try { cm.unregisterNetworkCallback(cb); } catch (Throwable ignored) { }
        }
    }

    private static String securityOf(String caps) {
        if (caps == null) return "OPEN";
        if (caps.contains("SAE") || caps.contains("WPA3")) return "WPA3";
        if (caps.contains("WPA2") || caps.contains("RSN")) return "WPA2";
        if (caps.contains("WPA")) return "WPA";
        if (caps.contains("WEP")) return "WEP";
        return "OPEN";
    }

    private static int freqToChannel(int freq) {
        if (freq == 2484) return 14;
        if (freq >= 2412 && freq <= 2472) return (freq - 2407) / 5;
        if (freq >= 5170 && freq <= 5825) return (freq - 5000) / 5;
        if (freq >= 5955 && freq <= 7115) return (freq - 5950) / 5;
        return 0;
    }

    private static String stripQuotes(String s) {
        if (s.length() >= 2 && s.startsWith("\"") && s.endsWith("\"")) {
            return s.substring(1, s.length() - 1);
        }
        return s;
    }

    private static String esc(String s) {
        if (s == null) return "";
        StringBuilder sb = new StringBuilder(s.length());
        for (int i = 0; i < s.length(); i++) {
            char c = s.charAt(i);
            if (c == '\\') sb.append("\\\\");
            else if (c == '"') sb.append("\\\"");
            else if (c == '\n') sb.append("\\n");
            else if (c == '\r') sb.append("\\r");
            else if (c >= 0x20) sb.append(c);
        }
        return sb.toString();
    }

    private static String jsonString(String json, String key) {
        String pat = "\"" + key + "\"";
        int idx = json.indexOf(pat);
        if (idx < 0) return null;
        int colon = json.indexOf(':', idx + pat.length());
        if (colon < 0) return null;
        int q1 = json.indexOf('"', colon + 1);
        if (q1 < 0) return null;
        StringBuilder sb = new StringBuilder();
        for (int i = q1 + 1; i < json.length(); i++) {
            char c = json.charAt(i);
            if (c == '\\' && i + 1 < json.length()) {
                sb.append(json.charAt(++i));
            } else if (c == '"') {
                return sb.toString();
            } else {
                sb.append(c);
            }
        }
        return null;
    }
}
