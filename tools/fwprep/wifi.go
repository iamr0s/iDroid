// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"flag"
	"fmt"
	"os"
	"path/filepath"
	"reflect"
	"strings"

	"github.com/blacktop/go-plist"
)

const (
	wifiServiceID  = "dev.idroid.en0"
	wanServiceID   = "dev.idroid.en1"
	scPrefsRelPath = "private/var/preferences/SystemConfiguration/preferences.plist"
)

func wifiCmd(args []string) error {
	fl := flag.NewFlagSet("wifi", flag.ExitOnError)
	root := fl.String("root", "", "the root")
	remove := fl.Bool("remove", false, "remove the dev.idroid.en0 Wi-Fi service")
	fl.Parse(args)
	if *root == "" || fl.NArg() != 0 {
		usage()
	}
	return syncWifiService(*root, !*remove)
}

// syncWifiService registers or removes Setup:/Network/Service/dev.idroid.en0 in iOS's
// SystemConfiguration preferences.plist so wifid recognizes idroid-dns's
// State:/Network/Service/dev.idroid.en0/IPv4 as en0's primary IPv4 service.
// On a first boot before iOS creates preferences.plist, this is a no-op.
func syncWifiService(root string, enable bool) error {
	path := filepath.Join(root, scPrefsRelPath)
	raw, err := os.ReadFile(path)
	if err != nil {
		if os.IsNotExist(err) {
			return nil
		}
		return err
	}
	doc := map[string]any{}
	if _, err := plist.Unmarshal(raw, &doc); err != nil {
		return fmt.Errorf("read %s: %w", scPrefsRelPath, err)
	}
	curSet, _ := doc["CurrentSet"].(string)
	setID := strings.TrimPrefix(curSet, "/Sets/")
	if setID == "" {
		return nil
	}
	sets, _ := doc["Sets"].(map[string]any)
	set, _ := sets[setID].(map[string]any)
	if set == nil {
		return nil
	}

	changed := false
	services, _ := doc["NetworkServices"].(map[string]any)
	if services == nil && enable {
		services = map[string]any{}
		doc["NetworkServices"] = services
		changed = true
	}
	netMap, _ := set["Network"].(map[string]any)
	if netMap == nil && enable {
		netMap = map[string]any{}
		set["Network"] = netMap
		changed = true
	}

	if enable {
		staleIDs := map[string]bool{}
		for k, v := range services {
			if k == wifiServiceID || k == wanServiceID {
				continue
			}
			if sm, ok := v.(map[string]any); ok {
				if ifm, ok := sm["Interface"].(map[string]any); ok {
					if dn, ok := ifm["DeviceName"].(string); ok && (dn == "en0" || dn == "en1") {
						staleIDs[k] = true
					}
				}
			}
		}
		if len(staleIDs) > 0 {
			setSvc, _ := netMap["Service"].(map[string]any)
			for sid := range staleIDs {
				delete(services, sid)
				if setSvc != nil {
					delete(setSvc, sid)
				}
			}
			changed = true
		}

		ensureNetService := func(svcID, devName, hw, userLabel string) {
			svc, _ := services[svcID].(map[string]any)
			if svc == nil {
				svc = map[string]any{}
				services[svcID] = svc
				changed = true
			}
			iface, _ := svc["Interface"].(map[string]any)
			if iface == nil {
				iface = map[string]any{}
				svc["Interface"] = iface
				changed = true
			}
			for key, value := range map[string]string{
				"DeviceName": devName,
				"Hardware":   hw,
				"Type":       "Ethernet",
			} {
				if iface[key] != value {
					iface[key] = value
					changed = true
				}
			}
			for _, entry := range []map[string]any{svc, iface} {
				if _, exists := entry["UserDefinedName"]; !exists {
					entry["UserDefinedName"] = userLabel
					changed = true
				}
			}
			if _, ok := svc["DNS"].(map[string]any); !ok {
				svc["DNS"] = map[string]any{}
				changed = true
			}
			ipv4Proto, _ := svc["IPv4"].(map[string]any)
			if ipv4Proto == nil {
				ipv4Proto = map[string]any{}
				svc["IPv4"] = ipv4Proto
				changed = true
			}
			if ipv4Proto["ConfigMethod"] != "DHCP" {
				ipv4Proto["ConfigMethod"] = "DHCP"
				changed = true
			}
			if _, ok := svc["IPv6"].(map[string]any); !ok {
				svc["IPv6"] = map[string]any{"ConfigMethod": "Automatic"}
				changed = true
			}
			if _, ok := svc["Proxies"].(map[string]any); !ok {
				svc["Proxies"] = map[string]any{
					"ExceptionsList": []any{"*.local", "169.254/16"},
					"FTPPassive":     1,
				}
				changed = true
			}
			setSvc, _ := netMap["Service"].(map[string]any)
			if setSvc == nil {
				setSvc = map[string]any{}
				netMap["Service"] = setSvc
				changed = true
			}
			wantLink := map[string]any{"__LINK__": "/NetworkServices/" + svcID}
			if !reflect.DeepEqual(setSvc[svcID], wantLink) {
				setSvc[svcID] = wantLink
				changed = true
			}
		}

		// Register both en1 (built-in virtual Ethernet WAN) and en0 (Wi-Fi / CarPlay),
		// prioritizing en1 ahead of en0 in ServiceOrder so CarPlay SoftAP joins never drop WAN.
		ensureNetService(wanServiceID, "en1", "Ethernet", "Ethernet")
		ensureNetService(wifiServiceID, "en0", "AirPort", "Wi-Fi")

		global, _ := netMap["Global"].(map[string]any)
		if global == nil {
			global = map[string]any{}
			netMap["Global"] = global
			changed = true
		}
		ipv4, _ := global["IPv4"].(map[string]any)
		if ipv4 == nil {
			ipv4 = map[string]any{}
			global["IPv4"] = ipv4
			changed = true
		}
		curOrder, _ := ipv4["ServiceOrder"].([]any)
		newOrder := make([]any, 0, len(curOrder)+2)
		newOrder = append(newOrder, wanServiceID, wifiServiceID)
		for _, item := range curOrder {
			if s, ok := item.(string); ok && (s == wanServiceID || s == wifiServiceID || staleIDs[s]) {
				continue
			}
			newOrder = append(newOrder, item)
		}
		if !reflect.DeepEqual(curOrder, newOrder) {
			ipv4["ServiceOrder"] = newOrder
			changed = true
		}
	} else {
		if services != nil {
			if _, ok := services[wifiServiceID]; ok {
				delete(services, wifiServiceID)
				changed = true
			}
		}
		if netMap != nil {
			if setSvc, _ := netMap["Service"].(map[string]any); setSvc != nil {
				if _, ok := setSvc[wifiServiceID]; ok {
					delete(setSvc, wifiServiceID)
					changed = true
				}
			}
			if global, _ := netMap["Global"].(map[string]any); global != nil {
				if ipv4, _ := global["IPv4"].(map[string]any); ipv4 != nil {
					if curOrder, _ := ipv4["ServiceOrder"].([]any); len(curOrder) > 0 {
						newOrder := make([]any, 0, len(curOrder))
						for _, item := range curOrder {
							if s, ok := item.(string); ok && s == wifiServiceID {
								continue
							}
							newOrder = append(newOrder, item)
						}
						if len(newOrder) != len(curOrder) {
							ipv4["ServiceOrder"] = newOrder
							changed = true
						}
					}
				}
			}
		}
	}

	if !changed {
		return nil
	}
	out, err := plist.Marshal(doc, plist.BinaryFormat)
	if err != nil {
		return fmt.Errorf("marshal %s: %w", scPrefsRelPath, err)
	}
	st, err := os.Stat(path)
	if err != nil {
		return err
	}
	return writeFileAtomicMode(path, out, st.Mode().Perm())
}
