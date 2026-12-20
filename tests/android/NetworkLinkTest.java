// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.util.Arrays;
import java.util.Collections;
import java.util.HashSet;
import java.util.List;

public final class NetworkLinkTest {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }

    public static void main(String[] args) {
        // Validated VPN not on unvalidated Wi-Fi takes priority for en1.
        check("vpn-cell".equals(NetworkLink.selectEn1Target(
                Collections.singletonList("vpn-cell"),
                Collections.emptySet(),
                Collections.singletonList("cell"),
                "cell",
                Collections.singletonList("cell"),
                "wifi")), "validated VPN preferred");

        // VPN whose underlying network is unvalidated CarPlay Wi-Fi is skipped in favor of cellular.
        check("cell".equals(NetworkLink.selectEn1Target(
                Arrays.asList("vpn-carplay", "vpn-other"),
                new HashSet<>(Arrays.asList("vpn-carplay", "vpn-other")),
                Collections.singletonList("cell"),
                "cell",
                Collections.singletonList("cell"),
                "wifi")), "skip VPN over unvalidated Wi-Fi");

        // Ethernet / validated non-Wi-Fi fallback when no VPN exists.
        check("eth".equals(NetworkLink.selectEn1Target(
                Collections.emptyList(),
                Collections.emptySet(),
                Collections.singletonList("eth"),
                null,
                Collections.singletonList("eth"),
                "wifi")), "validated non-Wi-Fi fallback");

        // en1 must NEVER bind to Wi-Fi even if wifiNet is the only network passed.
        check(NetworkLink.selectEn1Target(
                Collections.singletonList("wifi"),
                Collections.emptySet(),
                Collections.singletonList("wifi"),
                "wifi",
                Collections.singletonList("wifi"),
                "wifi") == null, "en1 never binds to Wi-Fi");

        // en1 must NEVER fall back to unvalidated cellular or non-Wi-Fi networks.
        check(NetworkLink.selectEn1Target(
                Collections.emptyList(),
                Collections.emptySet(),
                Collections.emptyList(),
                "cell-unvalidated",
                Collections.singletonList("cell-unvalidated"),
                "wifi") == null, "en1 requires validated WAN");

        // orderNetworksForWan puts validated non-Wi-Fi VPN first when Wi-Fi is unvalidated,
        // matching selectEn1Target() even if an unvalidated VPN exists.
        List<String> order = NetworkLink.orderNetworksForWan(
                "wifi", "wifi", false, "cell",
                Collections.singletonList("cell"),
                Arrays.asList("vpn-unvalidated", "vpn-carplay", "vpn-cell"),
                Arrays.asList("vpn-carplay", "vpn-cell"),
                Collections.singleton("vpn-carplay"));
        check(!order.isEmpty() && "vpn-cell".equals(order.get(0)),
                "orderNetworksForWan prefers validated VPN not on unvalidated Wi-Fi");
        check(!order.contains("vpn-unvalidated"),
                "orderNetworksForWan skips unvalidated VPN when Wi-Fi is unvalidated");
        check(!order.contains("wifi"),
                "orderNetworksForWan excludes unvalidated Wi-Fi from WAN");

        // When only unvalidated cellular exists while Wi-Fi is unvalidated, publication and
        // socket binding both return empty/null consistently.
        List<String> unvalidatedOnly = NetworkLink.orderNetworksForWan(
                "wifi", "wifi", false, "cell-unvalidated",
                Collections.emptyList(),
                Collections.singletonList("vpn-unvalidated"),
                Collections.emptyList(),
                Collections.emptySet());
        check(unvalidatedOnly.isEmpty(),
                "orderNetworksForWan returns empty when no validated WAN exists");
        // When Wi-Fi is validated, standby cellular must NOT be selected for en1.
        check(NetworkLink.selectEn1Target(
                Collections.emptyList(),
                Collections.emptySet(),
                Collections.singletonList("cell"),
                "cell",
                Collections.singletonList("cell"),
                "wifi",
                true) == null, "standby cellular excluded when Wi-Fi is validated");

        // When Wi-Fi is validated, an eligible validated VPN still takes en1.
        check("vpn-wifi".equals(NetworkLink.selectEn1Target(
                Collections.singletonList("vpn-wifi"),
                Collections.emptySet(),
                Collections.singletonList("cell"),
                "cell",
                Collections.singletonList("cell"),
                "wifi",
                true)), "eligible VPN still allowed when Wi-Fi is validated");

        // When Wi-Fi is validated and Ethernet is Android's active default, both publication
        // and socket binding select Ethernet consistently instead of returning null.
        check("eth".equals(NetworkLink.selectEn1Target(
                Collections.emptyList(),
                Collections.emptySet(),
                Arrays.asList("eth", "cell"),
                "cell",
                Arrays.asList("eth", "cell"),
                "wifi",
                true,
                "eth")), "active Ethernet default selected when Wi-Fi is validated");
        List<String> ethOrder = NetworkLink.orderNetworksForWan(
                "eth", "wifi", true, "cell",
                Arrays.asList("eth", "cell"),
                Collections.emptyList(),
                Collections.emptyList(),
                Collections.emptySet());
        check(ethOrder.size() == 2 && "eth".equals(ethOrder.get(0)) && "wifi".equals(ethOrder.get(1)),
                "orderNetworksForWan keeps active Ethernet default before validated Wi-Fi");

        // When Wi-Fi is validated with an unvalidated full-tunnel VPN and no eligible
        // non-Wi-Fi default, the unvalidated VPN must NOT be published for en1.
        List<String> unvalidatedVpnOrder = NetworkLink.orderNetworksForWan(
                "vpn-unvalidated", "wifi", true, "cell",
                Collections.singletonList("cell"),
                Collections.singletonList("vpn-unvalidated"),
                Collections.emptyList(),
                Collections.emptySet());
        check(!unvalidatedVpnOrder.contains("vpn-unvalidated") && !unvalidatedVpnOrder.contains("cell")
                        && unvalidatedVpnOrder.size() == 1 && "wifi".equals(unvalidatedVpnOrder.get(0)),
                "orderNetworksForWan excludes unvalidated VPN when Wi-Fi is validated");

        // Without Wi-Fi, when cellular is registered before Ethernet and Ethernet becomes Android's
        // active default, selectEn1Target() and orderNetworksForWan() both pick Ethernet.
        check("eth".equals(NetworkLink.selectEn1Target(
                Collections.emptyList(),
                Collections.emptySet(),
                Arrays.asList("cell", "eth"),
                "cell",
                Arrays.asList("cell", "eth"),
                null,
                false,
                "eth")), "active Ethernet default beats earlier-registered cellular without Wi-Fi");
        List<String> noWifiEthOrder = NetworkLink.orderNetworksForWan(
                "eth", null, false, "cell",
                Arrays.asList("cell", "eth"),
                Collections.emptyList(),
                Collections.emptyList(),
                Collections.emptySet());
        check(noWifiEthOrder.size() == 2 && "eth".equals(noWifiEthOrder.get(0)) && "cell".equals(noWifiEthOrder.get(1)),
                "orderNetworksForWan matches selectEn1Target when Ethernet is default without Wi-Fi");

        // Finding #3: without Wi-Fi, an unvalidated Ethernet default must NOT precede
        // validated cellular in WAN DNS/route publication.
        List<String> unvalEthOrder = NetworkLink.orderNetworksForWan(
                "eth-unval", null, false, "cell",
                Collections.singletonList("cell"),
                Collections.emptyList(), Collections.emptyList(), Collections.emptySet());
        check(unvalEthOrder.size() == 2 && "cell".equals(unvalEthOrder.get(0))
                && "eth-unval".equals(unvalEthOrder.get(1)),
                "validated cellular must precede unvalidated Ethernet default when Wi-Fi absent: "
                        + unvalEthOrder);

        // Finding #4: deterministic Wi-Fi candidate selection shared with WifiLink.
        java.util.LinkedHashMap<String, Boolean> wifiCands = new java.util.LinkedHashMap<>();
        wifiCands.put("ap-val", true);
        wifiCands.put("ap-car", false);
        check("ap-car".equals(NetworkLink.selectWifiCandidate(wifiCands, "ap-car")),
                "active Wi-Fi candidate should be selected");
        check("ap-val".equals(NetworkLink.selectWifiCandidate(wifiCands, "cell")),
                "validated Wi-Fi candidate should beat unvalidated fallback");
        wifiCands.remove("ap-val");
        check("ap-car".equals(NetworkLink.selectWifiCandidate(wifiCands, "cell")),
                "remaining Wi-Fi candidate must stay selected after losing another AP");

        // Two equally ranked unvalidated APs must pick the same winner regardless of insertion order.
        java.util.LinkedHashMap<String, Boolean> order1 = new java.util.LinkedHashMap<>();
        order1.put("ap-10", false);
        order1.put("ap-20", false);
        java.util.LinkedHashMap<String, Boolean> order2 = new java.util.LinkedHashMap<>();
        order2.put("ap-20", false);
        order2.put("ap-10", false);
        check("ap-20".equals(NetworkLink.selectWifiCandidate(order1, "cell"))
                && "ap-20".equals(NetworkLink.selectWifiCandidate(order2, "cell")),
                "tie-breaker must be independent of insertion order");

        // LOCAL_NETWORK Wi-Fi (e.g. Android 16+ wlan2 hotspot/P2P) must be excluded, while
        // regular TRANSPORT_WIFI (with or without INTERNET, e.g. CarPlay SoftAP) stays eligible.
        check(NetworkLink.isUsableWifi(true, false),
                "regular TRANSPORT_WIFI (including no-internet CarPlay SoftAP) must be kept");
        check(!NetworkLink.isUsableWifi(true, true),
                "LOCAL_NETWORK Wi-Fi must be excluded");
        check(!NetworkLink.isUsableWifi(false, false),
                "non-Wi-Fi transport must be excluded");
        check(!NetworkLink.isUsableWifi(false, true),
                "non-Wi-Fi LOCAL_NETWORK must be excluded");

        // DNS suppression matches the active default snapshot: when an unvalidated VPN
        // becomes the active default before the callback updates defaultNetwork, DNS is
        // suppressed even though the stale cached defaultNetwork was validated Wi-Fi.
        List<String> staleWan = NetworkLink.orderNetworksForWan(
                "vpn-unval", "wifi", true, "cell",
                Collections.singletonList("cell"),
                Collections.singletonList("vpn-unval"),
                Collections.emptyList(),
                Collections.emptySet());
        check(NetworkLink.shouldSuppressDnsForUnvalidatedVpn(
                "vpn-unval", Collections.singletonList("vpn-unval"), staleWan),
                "DNS suppressed when active default is unvalidated VPN");
        check(!NetworkLink.shouldSuppressDnsForUnvalidatedVpn(
                "wifi", Collections.singletonList("vpn-unval"), staleWan),
                "stale Wi-Fi default would have missed unvalidated VPN suppression");
    }
}
