// SPDX-License-Identifier: GPL-3.0-or-later

#include "iokit.h"

#include <sys/mman.h>
#include <sys/stat.h>
#include <ctime>
#include <fcntl.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <new>
#include <string>
#include <utility>
#include <vector>

#include "commpage.h"
#include "gpu.h"
#include "hostlink.h"
#include "iosurface.h"
#include "ipc.h"
#include "shm.h"
#include "log.h"
#include "path.h"
#include "signals.h"
#include "vm.h"

namespace idroid { extern char g_exe_path[1024]; }
namespace idroid::trap { void set_host_network(bool online, uint32_t transport, uint32_t flags); }

namespace idroid::iokit {
namespace {

// Whether this process has met `key` before: for a diagnostic that says the same thing each
// time it is asked. (No lock: a fork may come at any moment. With no room left: no.)
bool said_before(uint64_t key) {
  static std::atomic<uint64_t> seen[512];
  key |= 1;
  for (uint32_t k = 0; k < 8; ++k) {
    std::atomic<uint64_t>& slot = seen[(key + k) % 512];
    uint64_t have = slot.load(std::memory_order_relaxed);
    if (have == key) return true;
    if (!have && slot.compare_exchange_strong(have, key)) return false;
    if (have == key) return true;
  }
  return false;
}

using mig::Kobj;
using mig::ReplySpec;
using mig::Request;

constexpr int32_t kIOReturnBadArgument = static_cast<int32_t>(0xe00002c2);
constexpr int32_t kIOReturnUnsupported = static_cast<int32_t>(0xe00002c7);
constexpr int32_t kIOReturnNotFound = static_cast<int32_t>(0xe00002f0);
constexpr int32_t kIOReturnNoResources = static_cast<int32_t>(0xe00002be);
constexpr int32_t kIOReturnIPCError = static_cast<int32_t>(0xe00002bf);
constexpr int32_t kIOReturnNoDevice = static_cast<int32_t>(0xe00002c0);
constexpr int32_t kIOReturnNoMemory = static_cast<int32_t>(0xe00002bd);
constexpr int32_t kIOReturnNoSpace = static_cast<int32_t>(0xe00002db);
constexpr uint32_t kWrappedKeyMagic = 0x574b4449;  // 'IDKW': AppleKeyStore wrapped keys

// The built-in panel the framebuffer service reports (iPhone14,7).
constexpr uint32_t kPanelWidth = 1170, kPanelHeight = 2532, kPanelPpi = 460;
bool g_panel_on = true;  // as iBoot leaves it, showing the logo

// ---- values (OSObject trees) ---------------------------------------------------------------

struct Value {
  enum T : uint8_t { kNone, kDict, kArray, kSet, kNumber, kString, kData, kBool } t = kNone;
  uint64_t num = 0;
  uint32_t bits = 64;
  bool b = false;
  std::string s;  // string or data bytes
  std::vector<std::pair<std::string, Value>> dict;
  std::vector<Value> arr;

  const Value* get(const char* key) const {
    for (const auto& kv : dict)
      if (kv.first == key) return &kv.second;
    return nullptr;
  }

  // IOKit's serializer marks a floating-point CFNumber by its size, 63 bits for a double and
  // 31 for a float, and sends its bits as they are (Flutter gives an IOSurface's width and
  // height as doubles).
  bool is_float() const { return bits == 63 || bits == 31; }

  double real() const {
    if (bits == 63) {
      double d;
      memcpy(&d, &num, 8);
      return d;
    }
    if (bits == 31) {
      float f;
      memcpy(&f, &num, 4);
      return f;
    }
    return static_cast<double>(static_cast<int64_t>(num));
  }

  uint64_t integer() const {
    if (!is_float()) return num;
    double d = real();
    return d > -9.2e18 && d < 9.2e18 ? static_cast<uint64_t>(static_cast<int64_t>(d)) : UINT64_MAX;
  }
};

bool equal(const Value& a, const Value& b) {
  if (a.t != b.t) {
    // a string matches data holding the same bytes (device tree properties are data)
    auto bytes = [](const Value& v, std::string* out) {
      if (v.t == Value::kString) { *out = v.s; return true; }
      if (v.t == Value::kData) {
        *out = v.s;
        while (!out->empty() && out->back() == 0) out->pop_back();
        return true;
      }
      return false;
    };
    std::string x, y;
    return bytes(a, &x) && bytes(b, &y) && x == y;
  }
  switch (a.t) {
    case Value::kNumber: return a.is_float() || b.is_float() ? a.real() == b.real() : a.num == b.num;
    case Value::kBool: return a.b == b.b;
    case Value::kString: case Value::kData: return a.s == b.s;
    case Value::kArray: case Value::kSet:
      if (a.arr.size() != b.arr.size()) return false;
      for (size_t i = 0; i < a.arr.size(); ++i)
        if (!equal(a.arr[i], b.arr[i])) return false;
      return true;
    case Value::kDict:
      if (a.dict.size() != b.dict.size()) return false;
      for (const auto& kv : a.dict) {
        const Value* o = b.get(kv.first.c_str());
        if (!o || !equal(kv.second, *o)) return false;
      }
      return true;
    default: return true;
  }
}

// OSSerializeBinary.
class BinParser {
 public:
  BinParser(const uint8_t* p, size_t n) : p_(p), n_(n) {}
  bool parse(Value* out) {
    if (n_ < 4 || (p_[0] != 0xd3 && p_[0] != 0xd4)) return false;
    pos_ = 4;
    bool end;
    return one(out, &end);
  }

 private:
  bool word(uint32_t* w) {
    if (pos_ + 4 > n_) return false;
    memcpy(w, p_ + pos_, 4);
    pos_ += 4;
    return true;
  }
  bool one(Value* v, bool* end) {
    uint32_t key;
    if (!word(&key)) return false;
    uint32_t type = key & 0x7F000000u, len = key & 0x00FFFFFFu;
    *end = key & 0x80000000u;
    size_t padded = (len + 3) & ~3u;
    size_t my_index = objs_.size();
    objs_.emplace_back();
    switch (type) {
      case 0x01000000: case 0x02000000: case 0x03000000: {
        v->t = type == 0x01000000 ? Value::kDict : type == 0x02000000 ? Value::kArray : Value::kSet;
        bool e = len == 0;
        while (!e) {
          if (v->t == Value::kDict) {
            Value k;
            bool ke;
            if (!one(&k, &ke)) return false;
            Value val;
            if (!one(&val, &e)) return false;
            std::string ks = k.s;
            if (k.t == Value::kString && !ks.empty() && ks.back() == 0) ks.pop_back();
            v->dict.emplace_back(ks, std::move(val));
          } else {
            Value val;
            if (!one(&val, &e)) return false;
            v->arr.push_back(std::move(val));
          }
        }
        break;
      }
      case 0x04000000:  // number: len = bits, 8 bytes follow
        if (pos_ + 8 > n_) return false;
        v->t = Value::kNumber;
        v->bits = len;
        memcpy(&v->num, p_ + pos_, 8);
        pos_ += 8;
        break;
      case 0x08000000:  // symbol (length includes the NUL)
        if (pos_ + padded > n_) return false;
        v->t = Value::kString;
        v->s.assign(reinterpret_cast<const char*>(p_ + pos_), len ? len - 1 : 0);
        pos_ += padded;
        break;
      case 0x09000000:  // string
      case 0x0A000000:  // data
        if (pos_ + padded > n_) return false;
        v->t = type == 0x09000000 ? Value::kString : Value::kData;
        v->s.assign(reinterpret_cast<const char*>(p_ + pos_), len);
        pos_ += padded;
        break;
      case 0x0B000000:
        v->t = Value::kBool;
        v->b = len != 0;
        break;
      case 0x0C000000:  // reference to an earlier object
        if (len >= my_index) return false;
        *v = objs_[len];
        objs_.pop_back();
        return true;
      default:
        return false;
    }
    objs_[my_index] = *v;
    return true;
  }
  const uint8_t* p_;
  size_t n_, pos_ = 0;
  std::vector<Value> objs_;
};

void ser(std::vector<uint8_t>& o, const Value& v, bool last) {
  auto word = [&](uint32_t w) { o.insert(o.end(), reinterpret_cast<uint8_t*>(&w), reinterpret_cast<uint8_t*>(&w) + 4); };
  auto bytes = [&](const void* p, size_t n) {
    o.insert(o.end(), static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + n);
    while (o.size() & 3) o.push_back(0);
  };
  uint32_t e = last ? 0x80000000u : 0;
  switch (v.t) {
    case Value::kDict: {
      word(0x01000000u | e | static_cast<uint32_t>(v.dict.size()));
      for (size_t i = 0; i < v.dict.size(); ++i) {
        word(0x08000000u | static_cast<uint32_t>(v.dict[i].first.size() + 1));
        bytes(v.dict[i].first.c_str(), v.dict[i].first.size() + 1);
        ser(o, v.dict[i].second, i + 1 == v.dict.size());
      }
      break;
    }
    case Value::kArray: case Value::kSet:
      word((v.t == Value::kArray ? 0x02000000u : 0x03000000u) | e | static_cast<uint32_t>(v.arr.size()));
      for (size_t i = 0; i < v.arr.size(); ++i) ser(o, v.arr[i], i + 1 == v.arr.size());
      break;
    case Value::kNumber:
      word(0x04000000u | e | v.bits);
      bytes(&v.num, 8);
      break;
    case Value::kString:
      word(0x09000000u | e | static_cast<uint32_t>(v.s.size()));
      bytes(v.s.data(), v.s.size());
      break;
    case Value::kData:
      word(0x0A000000u | e | static_cast<uint32_t>(v.s.size()));
      bytes(v.s.data(), v.s.size());
      break;
    case Value::kBool:
      word(0x0B000000u | e | (v.b ? 1 : 0));
      break;
    default:
      word(0x0A000000u | e);
      break;
  }
}

std::vector<uint8_t> serialize(const Value& v) {
  std::vector<uint8_t> o = {0xd3, 0, 0, 0};
  ser(o, v, true);
  return o;
}

// IOKit's XML (OSSerialize): no plist wrapper.
void xml(std::string& o, const Value& v) {
  auto esc = [&](const std::string& s) {
    for (char ch : s) {
      if (ch == '<') o += "&lt;";
      else if (ch == '>') o += "&gt;";
      else if (ch == '&') o += "&amp;";
      else o += ch;
    }
  };
  static const char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  switch (v.t) {
    case Value::kDict:
      o += "<dict>";
      for (const auto& kv : v.dict) {
        o += "<key>";
        esc(kv.first);
        o += "</key>";
        xml(o, kv.second);
      }
      o += "</dict>";
      break;
    case Value::kArray: case Value::kSet:
      o += v.t == Value::kArray ? "<array>" : "<set>";
      for (const auto& x : v.arr) xml(o, x);
      o += v.t == Value::kArray ? "</array>" : "</set>";
      break;
    case Value::kNumber: {
      char b[64];
      snprintf(b, sizeof b, "<integer size=\"%u\">0x%llx</integer>", v.bits, (unsigned long long)v.num);
      o += b;
      break;
    }
    case Value::kString: o += "<string>"; esc(v.s); o += "</string>"; break;
    case Value::kBool: o += v.b ? "<true/>" : "<false/>"; break;
    case Value::kData: {
      o += "<data>";
      const auto* d = reinterpret_cast<const uint8_t*>(v.s.data());
      size_t n = v.s.size();
      for (size_t i = 0; i < n; i += 3) {
        uint32_t x = d[i] << 16 | (i + 1 < n ? d[i + 1] << 8 : 0) | (i + 2 < n ? d[i + 2] : 0);
        o += kB64[(x >> 18) & 63];
        o += kB64[(x >> 12) & 63];
        o += i + 1 < n ? kB64[(x >> 6) & 63] : '=';
        o += i + 2 < n ? kB64[x & 63] : '=';
      }
      o += "</data>";
      break;
    }
    default: break;
  }
}

// A small XML reader for matching dictionaries.
class XmlParser {
 public:
  explicit XmlParser(const std::string& s) : s_(s) {}
  bool parse(Value* v) { skip(); return value(v); }

 private:
  void skip() { while (p_ < s_.size() && (s_[p_] == ' ' || s_[p_] == '\n' || s_[p_] == '\t' || s_[p_] == '\r')) ++p_; }
  bool tag(std::string* name, bool* close, bool* empty) {
    skip();
    if (p_ >= s_.size() || s_[p_] != '<') return false;
    size_t e = s_.find('>', p_);
    if (e == std::string::npos) return false;
    std::string t = s_.substr(p_ + 1, e - p_ - 1);
    p_ = e + 1;
    *close = !t.empty() && t[0] == '/';
    *empty = !t.empty() && t.back() == '/';
    if (*close) t = t.substr(1);
    if (*empty) t.pop_back();
    size_t sp = t.find_first_of(" \t");
    *name = sp == std::string::npos ? t : t.substr(0, sp);
    return true;
  }
  std::string text() {
    size_t e = s_.find('<', p_);
    std::string t = s_.substr(p_, e - p_);
    p_ = e;
    std::string r;
    for (size_t i = 0; i < t.size(); ++i) {
      if (t[i] == '&') {
        if (!t.compare(i, 4, "&lt;")) { r += '<'; i += 3; continue; }
        if (!t.compare(i, 4, "&gt;")) { r += '>'; i += 3; continue; }
        if (!t.compare(i, 5, "&amp;")) { r += '&'; i += 4; continue; }
      }
      r += t[i];
    }
    return r;
  }
  bool value(Value* v) {
    std::string name;
    bool close, empty;
    if (!tag(&name, &close, &empty) || close) return false;
    if (name == "true" || name == "false") { v->t = Value::kBool; v->b = name == "true"; return true; }
    if (name == "dict" || name == "array" || name == "set") {
      v->t = name == "dict" ? Value::kDict : name == "array" ? Value::kArray : Value::kSet;
      if (empty) return true;
      while (true) {
        size_t save = p_;
        std::string n2;
        bool c2, e2;
        if (!tag(&n2, &c2, &e2)) return false;
        if (c2) return true;
        if (v->t == Value::kDict) {
          if (n2 != "key") return false;
          std::string k = text();
          tag(&n2, &c2, &e2);
          Value val;
          if (!value(&val)) return false;
          v->dict.emplace_back(k, std::move(val));
        } else {
          p_ = save;
          Value val;
          if (!value(&val)) return false;
          v->arr.push_back(std::move(val));
        }
      }
    }
    std::string t = empty ? std::string() : text();
    if (!empty) { std::string n2; bool c2, e2; tag(&n2, &c2, &e2); }
    if (name == "string") { v->t = Value::kString; v->s = t; return true; }
    if (name == "integer") { v->t = Value::kNumber; v->num = strtoull(t.c_str(), nullptr, 0); return true; }
    if (name == "data") {
      v->t = Value::kData;
      uint32_t acc = 0;
      int nbits = 0;
      for (char ch : t) {
        const char* k = strchr("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/", ch);
        if (!k || !ch) continue;
        acc = acc << 6 | static_cast<uint32_t>(k - "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/");
        nbits += 6;
        if (nbits >= 8) { nbits -= 8; v->s += static_cast<char>((acc >> nbits) & 0xFF); }
      }
      return true;
    }
    v->t = Value::kString;
    v->s = t;
    return true;
  }
  const std::string& s_;
  size_t p_ = 0;
};

// ---- registry ---------------------------------------------------------------------------------

struct Node {
  std::string name, cls;
  std::vector<std::string> chain;
  uint64_t id = 0;
  int planes = 0;  // 1 IOService, 2 IODeviceTree
  Value props;
  int parent = -1;
  std::vector<int> children;
};

std::vector<Node> g_nodes;
int g_dt_root = -1;
bool g_loaded = false;

int add_node(const Value& v, int parent) {
  int idx = static_cast<int>(g_nodes.size());
  g_nodes.emplace_back();
  Node n;
  if (const Value* x = v.get("name")) n.name = x->s;
  if (const Value* x = v.get("class")) n.cls = x->s;
  if (const Value* x = v.get("chain"))
    for (const auto& c : x->arr) n.chain.push_back(c.s);
  if (const Value* x = v.get("id")) n.id = x->num;
  if (const Value* x = v.get("planes")) n.planes = static_cast<int>(x->num);
  if (const Value* x = v.get("props")) n.props = *x;
  n.parent = parent;
  g_nodes[idx] = std::move(n);
  if (const Value* x = v.get("children"))
    for (const auto& c : x->arr) {
      int ci = add_node(c, idx);
      g_nodes[idx].children.push_back(ci);
    }
  if (g_nodes[idx].name == "device-tree" && g_dt_root < 0) g_dt_root = idx;
  return idx;
}

// The GPU, as Metal looks for it: an IOAcceleratorES that names the bundle in
// /System/Library/Extensions to load and the device class in it (reims-vgpu's guest Metal
// bundle). Published only where there is a GPU device (kernel/gpu.cpp): Metal takes the
// hardware path in every process that finds one.
void add_accelerator() {
  if (!gpu::present()) return;
  int platform = -1;
  uint64_t top = 0;
  for (size_t i = 0; i < g_nodes.size(); ++i) {
    if (platform < 0 && g_nodes[i].cls == "AppleARMPE") platform = static_cast<int>(i);
    if (g_nodes[i].id > top) top = g_nodes[i].id;
  }
  if (platform < 0) return;
  auto str = [](const char* s) {
    Value v;
    v.t = Value::kString;
    v.s = s;
    return v;
  };
  Node n;
  n.name = n.cls = "RgfxAccelerator";
  n.chain = {"RgfxAccelerator", gpu::kServiceClass, "IOService", "IORegistryEntry", "OSObject"};
  n.id = top + 1;
  n.planes = 1;
  n.props.t = Value::kDict;
  n.props.dict = {{"IOClass", str("RgfxAccelerator")},
                  {"IOProviderClass", str("IOResources")},
                  {"IOMatchCategory", str(gpu::kServiceClass)},
                  {"MetalPluginName", str("reims-graphics")},
                  {"MetalPluginClassName", str("RgfxMetalDevice")}};
  n.parent = platform;
  g_nodes[platform].children.push_back(static_cast<int>(g_nodes.size()));
  g_nodes.push_back(std::move(n));
}

// Live host battery state updated atomically from Android BatteryManager over PanelLink.
struct HostBatteryState {
  std::atomic<uint32_t> level{100};
  std::atomic<uint32_t> flags{0};        // bit0=external, bit1=charging, bit2=full
  std::atomic<uint32_t> voltage_mv{4000};
  std::atomic<int32_t> temp_c100{2950};
};
HostBatteryState g_battery;
int g_battery_node = -1;
int g_carplay_hid_nodes[shm::HostState::kMaxCarPlayHidSlots] = {-1, -1, -1, -1, -1, -1, -1, -1};

inline int carplay_hid_slot(int n) {
  if (n < 0) return -1;
  for (uint32_t k = 0; k < shm::HostState::kMaxCarPlayHidSlots; ++k) {
    if (g_carplay_hid_nodes[k] == n) return static_cast<int>(k);
  }
  return -1;
}

inline bool is_carplay_hid_node(int n) {
  return carplay_hid_slot(n) >= 0;
}

Value make_str(const char* s) {
  Value v;
  v.t = Value::kString;
  v.s = s;
  return v;
}

Value make_bool(bool b) {
  Value v;
  v.t = Value::kBool;
  v.b = b;
  return v;
}

Value make_num(uint64_t n, uint32_t bits = 64) {
  Value v;
  v.t = Value::kNumber;
  v.num = n;
  v.bits = bits;
  return v;
}

Value battery_props() {
  auto* hs = shm::host_state();
  uint32_t level = hs ? hs->battery_level.load(std::memory_order_relaxed) : g_battery.level.load(std::memory_order_relaxed);
  if (level > 100) level = 100;
  uint32_t flags = hs ? hs->battery_flags.load(std::memory_order_relaxed) : g_battery.flags.load(std::memory_order_relaxed);
  bool external = (flags & 1u) != 0;
  bool charging = (flags & 2u) != 0;
  bool full = (flags & 4u) != 0;
  uint32_t mv = hs ? hs->battery_voltage_mv.load(std::memory_order_relaxed) : g_battery.voltage_mv.load(std::memory_order_relaxed);
  int32_t temp = hs ? hs->battery_temp_c100.load(std::memory_order_relaxed) : g_battery.temp_c100.load(std::memory_order_relaxed);
  constexpr uint64_t kDesignMah = 3279;
  uint64_t raw_mah = kDesignMah * level / 100;

  Value d;
  d.t = Value::kDict;
  d.dict = {
      {"IOClass", make_str("AppleSmartBattery")},
      {"IOProviderClass", make_str("IOResources")},
      {"IOMatchCategory", make_str("IOPMPowerSource")},
      {"BatteryInstalled", make_bool(true)},
      {"CurrentCapacity", make_num(level)},
      {"MaxCapacity", make_num(100)},
      {"DesignCapacity", make_num(kDesignMah)},
      {"AppleRawCurrentCapacity", make_num(raw_mah)},
      {"AppleRawMaxCapacity", make_num(kDesignMah)},
      {"ExternalConnected", make_bool(external)},
      {"IsCharging", make_bool(charging)},
      {"FullyCharged", make_bool(full)},
      {"Voltage", make_num(mv)},
      {"Temperature", make_num(static_cast<uint64_t>(static_cast<int64_t>(temp)))},
      {"InstantAmperage", make_num(charging ? 1000 : 0)},
      {"AdapterInfo", make_num(0)},
  };
  return d;
}

void set_or_replace_prop(Value* d, const char* key, Value val) {
  for (auto& kv : d->dict) {
    if (kv.first == key) {
      kv.second = std::move(val);
      return;
    }
  }
  d->dict.emplace_back(key, std::move(val));
}

bool parse_matching(const std::string& s, Value* m);

Value carplay_hid_props(int node) {
  Value d = g_nodes[node].props;
  int slot = carplay_hid_slot(node);
  auto* hs = shm::host_state();
  if (slot < 0 || !hs) return d;

  char uuid[64]{}, prod[64]{};
  uint16_t ppage = 0, pusage = 0;
  bool disp_int = false;
  uint8_t npairs = 0;
  shm::HostState::HidUsagePair pairs_snap[shm::HostState::kMaxHidUsagePairs]{};
  std::string raw_ser;
  {
    shm::Hold h(hs->carplay_hid_lock);
    const auto& s = hs->carplay_hid[slot];
    memcpy(uuid, s.display_uuid, sizeof uuid);
    if (!uuid[0]) {
      for (uint32_t k = 0; k < shm::HostState::kMaxCarPlayHidSlots; ++k) {
        if (hs->carplay_hid[k].active.load(std::memory_order_relaxed) != 0 &&
            hs->carplay_hid[k].display_uuid[0]) {
          memcpy(uuid, hs->carplay_hid[k].display_uuid, sizeof uuid);
          break;
        }
      }
    }
    memcpy(prod, s.product, sizeof prod);
    ppage = s.primary_page;
    pusage = s.primary_usage;
    disp_int = s.display_integrated;
    npairs = s.usage_pair_count;
    if (npairs > shm::HostState::kMaxHidUsagePairs) npairs = shm::HostState::kMaxHidUsagePairs;
    memcpy(pairs_snap, s.usage_pairs, npairs * sizeof(pairs_snap[0]));
    if (s.raw_props_len > 0 && s.raw_props_len <= shm::HostState::kMaxHidRawProps) {
      raw_ser.assign(reinterpret_cast<const char*>(s.raw_props), s.raw_props_len);
    }
  }

  set_or_replace_prop(&d, "DisplayIntegrated", make_bool(disp_int));
  if (prod[0]) set_or_replace_prop(&d, "Product", make_str(prod));

  // Merge all user properties passed to IOHIDUserDeviceCreateWithProperties / setProperties
  // verbatim (IAPHIDAccessoryCategory, Category, isCarPlayDevice, isApprovedCarPlayDevice,
  // Authenticated, SurfaceDimensions, AbsoluteAxisBoundsRemovalPercentage, ReportDescriptor, etc.).
  if (!raw_ser.empty()) {
    Value user_props;
    if (parse_matching(raw_ser, &user_props) && user_props.t == Value::kDict) {
      for (auto& kv : user_props.dict) {
        if (kv.first == "IOClass" || kv.first == "IOProviderClass" || kv.first == "IOUserClientClass")
          continue;
        set_or_replace_prop(&d, kv.first.c_str(), std::move(kv.second));
      }
    }
  }

  set_or_replace_prop(&d, "HIDServiceSupport", make_bool(true));
  set_or_replace_prop(&d, "Built-In", make_bool(false));

  if (ppage) {
    set_or_replace_prop(&d, "PrimaryUsagePage", make_num(ppage));
    set_or_replace_prop(&d, "PrimaryUsage", make_num(pusage));
  }
  if (npairs > 0) {
    Value pairs;
    pairs.t = Value::kArray;
    for (uint8_t i = 0; i < npairs; ++i) {
      Value pair;
      pair.t = Value::kDict;
      pair.dict = {
          {"DeviceUsagePage", make_num(pairs_snap[i].page)},
          {"DeviceUsage", make_num(pairs_snap[i].usage)},
      };
      pairs.arr.push_back(std::move(pair));
    }
    set_or_replace_prop(&d, "DeviceUsagePairs", std::move(pairs));
  } else if (ppage) {
    Value pair;
    pair.t = Value::kDict;
    pair.dict = {{"DeviceUsagePage", make_num(ppage)}, {"DeviceUsage", make_num(pusage)}};
    Value pairs;
    pairs.t = Value::kArray;
    pairs.arr.push_back(std::move(pair));
    set_or_replace_prop(&d, "DeviceUsagePairs", std::move(pairs));
  }
  if (uuid[0]) {
    set_or_replace_prop(&d, "DisplayUUID", make_str(uuid));
    set_or_replace_prop(&d, "displayUUID", make_str(uuid));
  }
  return d;
}

bool is_hw_mac_prop(const std::string& k) {
  return k == "IOMACAddress" || k == "mac-address-wifi0" ||
         k == "mac-address-bluetooth0" || k == "local-mac-address";
}

Value make_live_hw_mac_val() {
  uint8_t m[6];
  shm::get_hw_bt_mac(m);
  Value val;
  val.t = Value::kData;
  val.s.assign(reinterpret_cast<const char*>(m), 6);
  return val;
}

bool live_node_props(int node, Value* out) {
  if (node == g_battery_node) { *out = battery_props(); return true; }
  if (is_carplay_hid_node(node)) { *out = carplay_hid_props(node); return true; }
  return false;
}

// Publishes non-root host-bridged devices (AppleSmartBattery and motion/proximity HID
// sensors) directly at load time so existing registry.bin files receive them without
// re-extracting firmware.
void add_host_devices() {
  int platform = -1;
  uint64_t top = 0;
  for (size_t i = 0; i < g_nodes.size(); ++i) {
    if (platform < 0 && g_nodes[i].cls == "AppleARMPE") platform = static_cast<int>(i);
    if (g_nodes[i].id > top) top = g_nodes[i].id;
  }
  if (platform < 0) return;

  // 1. AppleSmartBattery (IOPMPowerSource)
  {
    Node n;
    n.name = n.cls = "AppleSmartBattery";
    n.chain = {"AppleSmartBattery", "IOPMPowerSource", "IOService", "IORegistryEntry", "OSObject"};
    n.id = ++top;
    n.planes = 1;
    n.props = battery_props();
    n.parent = platform;
    g_battery_node = static_cast<int>(g_nodes.size());
    g_nodes[platform].children.push_back(g_battery_node);
    g_nodes.push_back(std::move(n));
  }

  // 2. Host HID sensors (Accelerometer, Gyroscope, Compass, Proximity)
  auto add_hid_sensor = [&](const char* name, const char* product, uint32_t page, uint32_t usage) {
    Node n;
    n.name = name;
    n.cls = "IOHIDEventDriver";
    n.chain = {"IOHIDEventDriver", "IOHIDEventService", "IOService", "IORegistryEntry", "OSObject"};
    n.id = ++top;
    n.planes = 1;
    Value pair;
    pair.t = Value::kDict;
    pair.dict = {{"DeviceUsagePage", make_num(page)}, {"DeviceUsage", make_num(usage)}};
    Value pairs;
    pairs.t = Value::kArray;
    pairs.arr.push_back(std::move(pair));
    n.props.t = Value::kDict;
    n.props.dict = {
        {"IOClass", make_str("IOHIDEventDriver")},
        {"IOProviderClass", make_str("IOHIDInterface")},
        {"IOUserClientClass", make_str("IOHIDEventServiceUserClient")},
        {"HIDServiceSupport", make_bool(true)},
        {"Built-In", make_bool(true)},
        {"Transport", make_str("SPI")},
        {"Product", make_str(product)},
        {"Manufacturer", make_str("Apple Inc.")},
        {"VendorID", make_num(0x05AC)},
        {"ProductID", make_num(0)},
        {"LocationID", make_num(0)},
        {"PrimaryUsagePage", make_num(page)},
        {"PrimaryUsage", make_num(usage)},
        {"DeviceUsagePairs", std::move(pairs)},
        {"ReportInterval", make_num(33333)},
    };
    n.parent = platform;
    g_nodes[platform].children.push_back(static_cast<int>(g_nodes.size()));
    g_nodes.push_back(std::move(n));
  };
  add_hid_sensor("accelerometer", "Accelerometer", 0xFF00, 0x0003);
  add_hid_sensor("gyroscope", "Gyroscope", 0xFF00, 0x0009);
  add_hid_sensor("compass", "Compass", 0xFF00, 0x000A);
  add_hid_sensor("proximity", "Proximity", 0xFF00, 0x0008);

  // 3. Virtual Wi-Fi controller & IO80211Interface (en0) bridged to HostWifi (127.0.0.1:27045)
  // Publish "wlan" in both IOService (1) and IODeviceTree (2) so launchd's
  // LimitLoadToDeviceTree=["wlan", ...] loads /usr/sbin/wifid.
  {
    int dt_parent = platform;
    for (size_t i = 0; i < g_nodes.size(); ++i) {
      if (g_nodes[i].name == "arm-io" && (g_nodes[i].planes & 2)) {
        dt_parent = static_cast<int>(i);
        break;
      }
    }
    Node ctrl;
    ctrl.name = "wlan";
    ctrl.cls = "AppleBCMWLANCore";
    ctrl.chain = {"AppleBCMWLANCore", "IO80211Controller", "IONetworkController", "IOService", "IORegistryEntry", "OSObject"};
    ctrl.id = ++top;
    ctrl.planes = 3;
    Value ctrl_mac = make_live_hw_mac_val();
    ctrl.props.t = Value::kDict;
    ctrl.props.dict = {
        {"IOClass", make_str("AppleBCMWLANCore")},
        {"IOUserClientClass", make_str("IO80211APIUserClient")},
        {"IO80211HardwareVersion", make_str("Broadcom")},
        {"IO80211DriverVersion", make_str("1.0")},
        {"IOModel", make_str("Wireless Network Adapter (802.11 a/b/g/n/ac/ax)")},
        {"WiFiHardwareHealthy", make_bool(true)},
        {"IOMACAddress", std::move(ctrl_mac)},
    };
    ctrl.parent = dt_parent;
    int ctrl_idx = static_cast<int>(g_nodes.size());
    g_nodes[dt_parent].children.push_back(ctrl_idx);
    g_nodes.push_back(std::move(ctrl));

    Node iface;
    iface.name = "en0";
    iface.cls = "IO80211Interface";
    iface.chain = {"IO80211Interface", "IOEthernetInterface", "IONetworkInterface", "IOService", "IORegistryEntry", "OSObject"};
    iface.id = ++top;
    iface.planes = 1;
    Value mac = make_live_hw_mac_val();
    iface.props.t = Value::kDict;
    iface.props.dict = {
        {"IOClass", make_str("IO80211Interface")},
        {"IOUserClientClass", make_str("IO80211APIUserClient")},
        {"BSD Name", make_str("en0")},
        {"IOInterfaceName", make_str("en0")},
        {"IOInterfaceNamePrefix", make_str("en")},
        {"IOInterfaceType", make_num(6)},
        {"IOInterfaceUnit", make_num(0)},
        {"IOPrimaryInterface", make_bool(true)},
        {"IOBuiltin", make_bool(true)},
        {"IO80211InterfaceRole", make_str("Infrastructure")},
        {"WiFiHardwareHealthy", make_bool(true)},
        {"IO80211HardwareVersion", make_str("Broadcom")},
        {"IO80211DriverVersion", make_str("1.0")},
        {"IOMACAddress", std::move(mac)},
    };
    iface.parent = ctrl_idx;
    g_nodes[ctrl_idx].children.push_back(static_cast<int>(g_nodes.size()));
    g_nodes.push_back(std::move(iface));

    // Publish IONetworkStack so configd's InterfaceNamer names en0 immediately
    // instead of stalling SCNetworkInterfaceCopyAll() for WaitStackTimeout (60s).
    int res_parent = platform;
    for (size_t i = 0; i < g_nodes.size(); ++i) {
      if (g_nodes[i].name == "IOResources" || g_nodes[i].cls == "IOResources") {
        res_parent = static_cast<int>(i);
        break;
      }
    }
    Node ns;
    ns.name = ns.cls = "IONetworkStack";
    ns.chain = {"IONetworkStack", "IOService", "IORegistryEntry", "OSObject"};
    ns.id = ++top;
    ns.planes = 1;
    ns.props.t = Value::kDict;
    ns.props.dict = {
        {"IOClass", make_str("IONetworkStack")},
        {"IOProviderClass", make_str("IOResources")},
        {"IOMatchCategory", make_str("IONetworkStack")},
        {"IOUserClientClass", make_str("IONetworkStackUserClient")},
    };
    ns.parent = res_parent;
    g_nodes[res_parent].children.push_back(static_cast<int>(g_nodes.size()));
    g_nodes.push_back(std::move(ns));

    // Publish IOHIDResource so airplayd's IOHIDUserDeviceCreateWithProperties creates
    // virtual CarPlay touchscreen and hardware button/knob devices.
    Node hidres;
    hidres.name = hidres.cls = "IOHIDResource";
    hidres.chain = {"IOHIDResource", "IOService", "IORegistryEntry", "OSObject"};
    hidres.id = ++top;
    hidres.planes = 1;
    hidres.props.t = Value::kDict;
    hidres.props.dict = {
        {"IOClass", make_str("IOHIDResource")},
        {"IOProviderClass", make_str("IOResources")},
        {"IOMatchCategory", make_str("IOHIDResource")},
        {"IOUserClientClass", make_str("IOHIDResourceDeviceUserClient")},
    };
    hidres.parent = res_parent;
    g_nodes[res_parent].children.push_back(static_cast<int>(g_nodes.size()));
    g_nodes.push_back(std::move(hidres));
  }

  // 4. External CarPlay virtual HID services (published dynamically via IOServiceAddMatchingNotification
  // once airplayd creates an IOHIDUserDevice, isolated from Android's built-in panel input).
  auto add_carplay_hid = [&](const char* name, const char* product, uint32_t page, uint32_t usage, bool display_int) {
    Node n;
    n.name = name;
    n.cls = "IOHIDEventDriver";
    n.chain = {"IOHIDEventDriver", "IOHIDEventService", "IOService", "IORegistryEntry", "OSObject"};
    n.id = ++top;
    n.planes = 1;
    Value pair;
    pair.t = Value::kDict;
    pair.dict = {{"DeviceUsagePage", make_num(page)}, {"DeviceUsage", make_num(usage)}};
    Value pairs;
    pairs.t = Value::kArray;
    pairs.arr.push_back(std::move(pair));
    n.props.t = Value::kDict;
    n.props.dict = {
        {"IOClass", make_str("IOHIDEventDriver")},
        {"IOProviderClass", make_str("IOHIDInterface")},
        {"IOUserClientClass", make_str("IOHIDEventServiceUserClient")},
        {"HIDServiceSupport", make_bool(true)},
        {"Built-In", make_bool(false)},
        {"DisplayIntegrated", make_bool(display_int)},
        {"Transport", make_str("AirPlay")},
        {"Product", make_str(product)},
        {"Manufacturer", make_str("Apple Inc.")},
        {"VendorID", make_num(0x05AC)},
        {"ProductID", make_num(0)},
        {"LocationID", make_num(0)},
        {"PrimaryUsagePage", make_num(page)},
        {"PrimaryUsage", make_num(usage)},
        {"DeviceUsagePairs", std::move(pairs)},
        {"ReportInterval", make_num(16666)},
    };
    n.parent = platform;
    int idx = static_cast<int>(g_nodes.size());
    g_nodes[platform].children.push_back(idx);
    g_nodes.push_back(std::move(n));
    return idx;
  };
  static constexpr struct {
    const char* name;
    const char* prod;
    uint32_t page;
    uint32_t usage;
    bool disp_int;
  } kCarPlaySlots[shm::HostState::kMaxCarPlayHidSlots] = {
      {"carplay-hid-0", "CarPlay Touchscreen", 0x0D, 0x04, true},
      {"carplay-hid-1", "CarPlay Media", 0x0C, 0x01, false},
      {"carplay-hid-2", "CarPlay Knob", 0x01, 0x08, false},
      {"carplay-hid-3", "CarPlay Telephony", 0x0B, 0x01, false},
      {"carplay-hid-4", "CarPlay Keypad", 0x01, 0x06, false},
      {"carplay-hid-5", "CarPlay Touchpad", 0x0D, 0x22, true},
      {"carplay-hid-6", "CarPlay Controls", 0x0C, 0x01, false},
      {"carplay-hid-7", "CarPlay DPad", 0x01, 0x05, false},
  };
  for (uint32_t k = 0; k < shm::HostState::kMaxCarPlayHidSlots; ++k) {
    g_carplay_hid_nodes[k] = add_carplay_hid(kCarPlaySlots[k].name, kCarPlaySlots[k].prod,
                                             kCarPlaySlots[k].page, kCarPlaySlots[k].usage,
                                             kCarPlaySlots[k].disp_int);
  }

  // Publish an empty AppleSMCKeysEndpoint below IOResources so PerfPowerServices
  // terminates SMCGetKeyFromIndex immediately instead of spinning in key-walk storms.
  bool have_smc = false;
  int smc_parent = -1;
  for (size_t i = 0; i < g_nodes.size(); ++i) {
    if (g_nodes[i].cls == "AppleSMC" || g_nodes[i].cls == "AppleSMCKeysEndpoint") {
      have_smc = true;
      break;
    }
    if (smc_parent < 0 && (g_nodes[i].cls == "IOResources" || g_nodes[i].name == "IOResources")) {
      smc_parent = static_cast<int>(i);
    }
  }
  if (!have_smc && smc_parent >= 0) {
    Node smc;
    smc.name = smc.cls = "AppleSMCKeysEndpoint";
    smc.chain = {"AppleSMCKeysEndpoint", "AppleSMC", "IOService", "IORegistryEntry", "OSObject"};
    smc.id = ++top;
    smc.planes = 1;
    smc.props.t = Value::kDict;
    smc.props.dict = {
        {"IOClass", make_str("AppleSMCKeysEndpoint")},
        {"IOProviderClass", make_str("IOResources")},
        {"IOUserClientClass", make_str("AppleSMCClient")},
    };
    smc.parent = smc_parent;
    g_nodes[smc_parent].children.push_back(static_cast<int>(g_nodes.size()));
    g_nodes.push_back(std::move(smc));
  }

  // Ensure IOMobileFramebuffer nodes advertise Brightness_Scale so backboardd/CarPlay
  // display brightness scaling queries succeed without missing-property warnings.
  for (auto& n : g_nodes) {
    if (n.cls == "IOMobileFramebuffer" || n.cls == "IOMobileFramebufferShim" ||
        n.cls == "AppleCLCD2" || n.name.find("IOMobileFramebuffer") != std::string::npos) {
      if (n.props.t == Value::kDict && !n.props.get("Brightness_Scale")) {
        n.props.dict.emplace_back("Brightness_Scale", make_num(65536));
      }
    }
  }
}

void load() {
  if (g_loaded) return;
  g_loaded = true;
  char hp[path::kMax];
  path::resolve("/System/Library/Caches/idroid/registry.bin", true, hp);
  int fd = open(hp, O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    logf("ikernel: no IOKit registry at %s", hp);
    g_nodes.emplace_back();
    g_nodes[0].name = "Root";
    g_nodes[0].cls = "IORegistryEntry";
    g_nodes[0].planes = 3;
    return;
  }
  std::vector<uint8_t> buf;
  uint8_t tmp[65536];
  ssize_t r;
  while ((r = read(fd, tmp, sizeof tmp)) > 0) buf.insert(buf.end(), tmp, tmp + r);
  close(fd);
  Value root;
  if (!BinParser(buf.data(), buf.size()).parse(&root)) fatal("IOKit registry: bad file");
  add_node(root, -1);
  add_accelerator();
  add_host_devices();
  ILOG(kLoad, "IOKit registry: %zu nodes", g_nodes.size());
}

bool conforms(const Node& n, const std::string& cls) {
  for (const auto& c : n.chain)
    if (c == cls) return true;
  return n.cls == cls;
}

int plane_bit(const std::string& plane) { return plane == "IODeviceTree" ? 2 : 1; }

std::vector<int> children_in(int i, int bit) {
  std::vector<int> r;
  for (int c : g_nodes[i].children)
    if (g_nodes[c].planes & bit) r.push_back(c);
  return r;
}

bool name_matches(const Node& n, const std::string& want) {
  if (n.name == want) return true;
  // name@unit
  size_t at = want.find('@');
  if (at != std::string::npos && n.name == want.substr(0, at)) return true;
  if (const Value* c = n.props.get("compatible")) {
    const std::string& s = c->s;
    for (size_t p = 0; p < s.size();) {
      size_t e = s.find('\0', p);
      if (e == std::string::npos) e = s.size();
      if (s.compare(p, e - p, want) == 0) return true;
      p = e + 1;
    }
  }
  if (const Value* nm = n.props.get("name")) {
    std::string s = nm->s;
    while (!s.empty() && s.back() == 0) s.pop_back();
    if (s == want) return true;
  }
  return false;
}

// "IODeviceTree:/chosen", "IOService:/D27AP/AppleMobileFileIntegrity", "IODeviceTree:chosen"
int from_path(const std::string& path) {
  std::string plane = "IOService", rest = path;
  size_t colon = path.find(':');
  if (colon != std::string::npos) {
    plane = path.substr(0, colon);
    rest = path.substr(colon + 1);
  }
  if (plane == "IOPower") {
    // The power plane hangs services under IOPowerConnection objects, which are not
    // published here: resolve the last component among the services.
    std::string last = rest.substr(rest.rfind('/') + 1);
    for (size_t k = 0; k < g_nodes.size(); ++k)
      if ((g_nodes[k].planes & 1) && (g_nodes[k].name == last || g_nodes[k].cls == last))
        return static_cast<int>(k);
    return -1;
  }
  int bit = plane_bit(plane);
  int cur = bit == 2 ? g_dt_root : 0;
  if (cur < 0) return -1;
  if (bit == 2 && !rest.empty() && rest[0] != '/') {
    // an alias: /aliases/<name> holds the path
    rest = "/" + rest;
  }
  size_t p = 0;
  while (p < rest.size()) {
    while (p < rest.size() && rest[p] == '/') ++p;
    if (p >= rest.size()) break;
    size_t e = rest.find('/', p);
    std::string comp = rest.substr(p, e == std::string::npos ? std::string::npos : e - p);
    p = e == std::string::npos ? rest.size() : e;
    int found = -1;
    for (int c : children_in(cur, bit))
      if (name_matches(g_nodes[c], comp) || g_nodes[c].cls == comp) { found = c; break; }
    if (found < 0) return -1;
    cur = found;
  }
  return cur;
}

std::string path_of(int i, const std::string& plane) {
  int bit = plane_bit(plane);
  std::vector<std::string> comps;
  int stop = bit == 2 ? g_dt_root : 0;
  for (int c = i; c >= 0 && c != stop; c = g_nodes[c].parent) comps.push_back(g_nodes[c].name);
  std::string r = plane + ":";
  if (comps.empty()) return r + "/";
  for (auto it = comps.rbegin(); it != comps.rend(); ++it) r += "/" + *it;
  return r;
}

bool matches(int i, const Value& m, bool ignore_carplay_active = false);

bool prop_match_dict(const Value& props, const Value& want) {
  for (const auto& kv : want.dict) {
    const Value* have = props.get(kv.first.c_str());
    if (!have || !equal(*have, kv.second)) return false;
  }
  return true;
}

bool prop_match(int node_idx, const Value& want, bool use_live) {
  if (use_live && is_carplay_hid_node(node_idx)) {
    Value live = carplay_hid_props(node_idx);
    return prop_match_dict(live, want);
  }
  return prop_match_dict(g_nodes[node_idx].props, want);
}

bool matches(int i, const Value& m, bool ignore_carplay_active) {
  if (i < 0 || static_cast<size_t>(i) >= g_nodes.size()) return false;
  const Node& n = g_nodes[i];
  if (!ignore_carplay_active && is_carplay_hid_node(i)) {
    int slot = carplay_hid_slot(i);
    auto* hs = shm::host_state();
    if (!hs || hs->carplay_hid[slot].active.load(std::memory_order_acquire) == 0) return false;
  }
  // A program kept from the GPU finds no accelerator, and Metal gives it no device.
  if (n.cls == "RgfxAccelerator" && gpu::kept_from_here()) return false;
  if (const Value* v = m.get("IOProviderClass"))
    if (!conforms(n, v->s)) return false;
  if (const Value* v = m.get("IOClass"))
    if (!conforms(n, v->s)) return false;
  if (const Value* v = m.get("IONameMatch")) {
    bool any = false;
    if (v->t == Value::kString) any = name_matches(n, v->s);
    for (const auto& x : v->arr) any = any || name_matches(n, x.s);
    if (!any) return false;
  }
  if (const Value* v = m.get("IOPropertyMatch")) {
    const bool use_live = !ignore_carplay_active;
    if (v->t == Value::kDict && !prop_match(i, *v, use_live)) return false;
    if (v->t == Value::kArray) {
      bool any = false;
      for (const auto& x : v->arr) any = any || prop_match(i, x, use_live);
      if (!any) return false;
    }
  }
  if (const Value* v = m.get("IOPropertyExistsMatch")) {
    if (v->t == Value::kString && !n.props.get(v->s.c_str())) return false;
  }
  if (const Value* v = m.get("IOPathMatch"))
    if (from_path(v->s) != i) return false;
  if (const Value* v = m.get("IORegistryEntryID"))
    if (v->num != n.id) return false;
  if (const Value* v = m.get("IOParentMatch"))
    if (n.parent < 0 || !matches(n.parent, *v)) return false;
  if (const Value* v = m.get("IOResourceMatch")) {
    int res = -1;
    for (size_t k = 0; k < g_nodes.size(); ++k)
      if (g_nodes[k].cls == "IOResources") res = static_cast<int>(k);
    if (res < 0 || !g_nodes[res].props.get(v->s.c_str())) return false;
    // the resource itself is published on IOResources
  }
  // Any other key is a property the entry must have with the same value (IOBSDNameMatching
  // gives {"BSD Name": ...}, IOServiceMatching plus property keys, ...).
  static const char* const kSpecial[] = {
      "IOProviderClass", "IOClass", "IONameMatch", "IOPropertyMatch", "IOPropertyExistsMatch",
      "IOPathMatch", "IORegistryEntryID", "IOParentMatch", "IOResourceMatch", "IOMatchCategory",
      "IOProbeScore", "IOKitDebug", "IOUserClientClass", "IOMatchedPersonality", "IONameMatched",
      "IOMatchedAtBoot", "IOServiceMatchDeferred"};
  for (const auto& kv : m.dict) {
    bool special = false;
    for (const char* k : kSpecial) special = special || kv.first == k;
    if (special) continue;
    if (kv.first == "IOLocationMatch") return false;
    const char* key = kv.first == "IOBSDName" ? "BSD Name" : kv.first.c_str();
    const Value* have = n.props.get(key);
    if (!have || !equal(*have, kv.second)) return false;
  }
  return true;
}

std::vector<int> match_all(const Value& m) {
  std::vector<int> r;
  for (size_t i = 0; i < g_nodes.size(); ++i)
    if (matches(static_cast<int>(i), m)) r.push_back(static_cast<int>(i));
  return r;
}

// ---- per-process objects ----------------------------------------------------------------------

struct Iterator {
  std::vector<int> items;
  size_t pos = 0;
  int hid_sub_idx = -1;
};
std::vector<Iterator> g_iters;
struct Connection {
  int node;
  uint32_t type;
  int user_hid_slot = -1;
};
std::vector<Connection> g_conns;

uint32_t object_port(int node) {
  if (node < 0) return 0;
  return ipc::kobject_port(Kobj::kIoObject, static_cast<uint64_t>(node));
}

uint32_t iterator_port(std::vector<int> items) {
  g_iters.push_back({std::move(items), 0});
  return ipc::kobject_port(Kobj::kIoIterator, g_iters.size() - 1);
}

// ---- request reading ----------------------------------------------------------------------

class Reader {
 public:
  explicit Reader(const Request& rq) : p_(rq.data) {}
  uint32_t u32() { uint32_t v; memcpy(&v, p_, 4); p_ += 4; return v; }
  uint64_t u64() { uint64_t v; memcpy(&v, p_, 8); p_ += 8; return v; }
  std::string cstr() {  // c_string[*:N]: offset, count, bytes (count includes the NUL)
    u32();
    uint32_t n = u32();
    std::string s(reinterpret_cast<const char*>(p_), n);
    p_ += (n + 3) & ~3u;
    while (!s.empty() && s.back() == 0) s.pop_back();
    return s;
  }
  std::string inband() {
    uint32_t n = u32();
    std::string s(reinterpret_cast<const char*>(p_), n);
    p_ += (n + 3) & ~3u;
    return s;
  }
  std::vector<uint64_t> scalars() {
    uint32_t n = u32();
    std::vector<uint64_t> v(n);
    if (n) memcpy(v.data(), p_, n * 8ull);
    p_ += n * 8ull;
    return v;
  }

 private:
  const uint8_t* p_;
};

bool parse_matching(const std::string& s, Value* m) {
  if (!s.empty() && (static_cast<uint8_t>(s[0]) == 0xd3 || static_cast<uint8_t>(s[0]) == 0xd4))
    return BinParser(reinterpret_cast<const uint8_t*>(s.data()), s.size()).parse(m);
  return XmlParser(s).parse(m);
}

std::string describe(const Value& m) {
  std::string x;
  xml(x, m);
  return x.size() > 300 ? x.substr(0, 300) + "..." : x;
}

// Property bytes as io_registry_entry_get_property_bytes returns them.
bool prop_bytes(const Value& v, std::string* out) {
  switch (v.t) {
    case Value::kData: *out = v.s; return true;
    case Value::kString: *out = v.s; out->push_back(0); return true;
    case Value::kNumber: out->assign(reinterpret_cast<const char*>(&v.num), v.bits <= 32 ? 4 : 8); return true;
    case Value::kBool: out->assign(v.b ? "Yes\0" : "No\0", v.b ? 4 : 3); return true;
    default: return false;
  }
}

// OOL replies keep their bytes alive until the reply is copied (synchronously).
std::vector<uint8_t> g_ool;

void ool_reply(ReplySpec& out, const std::vector<uint8_t>& bytes) {
  g_ool = bytes;
  out.has_ool = true;
  out.ool = g_ool.data();
  out.ool_len = static_cast<uint32_t>(g_ool.size());
}

// The display. A swap makes a surface the front buffer: the framebuffer holds it (it
// stays mapped) until another takes its place, and the panel link reads it when it has
// something to send, as a panel scans out the buffer it is given: not once per swap
// (backboardd swaps sixty times a second, mostly the same picture).
struct FrontBuffer {
  std::mutex lock;  // its fields
  uint32_t id = 0;
  hostlink::Picture picture{};
};
FrontBuffer g_front;
// The surface a thread of the link reads: held for the read, so its pages stay.
thread_local uint32_t t_front_read = 0;

// The link's read of the front buffer. It holds the surface, not the front buffer's lock:
// making the pixels current may wait for the GPU, whose work on the surface may wait for a
// swap to be shown, and showing one takes the lock. (So a swap may come meanwhile, and what
// is read is then a later picture of that surface: one that was or will be on the screen.)
bool front_lock(hostlink::Picture* out) {
  uint32_t id;
  {
    std::lock_guard<std::mutex> hold(g_front.lock);
    id = g_front.id;
    iosurface::Props lay;
    void* base = nullptr;
    if (!id || !iosurface::hold(id, &lay, &base)) return false;
    *out = g_front.picture;
  }
  t_front_read = id;
  // (Where the GPU works on the surface in place, its pixels are made current first.)
  iosurface::cpu_reads(id);
  return true;
}
void front_unlock() {
  if (t_front_read) iosurface::unhold(t_front_read);
  t_front_read = 0;
}

// Whether the last swap went to the screen as the GPU's own picture (the host's display link),
// so the panel link has nothing to read of it.
std::atomic<bool> g_front_on_host{false};

// `*copied` (with by_host): the host's display holds the picture in a buffer of its own, and
// reads the surface no more.
void present(uint32_t swap_id, uint32_t surface_id, bool by_host = false, bool* copied = nullptr,
             uint64_t since_ns = 0) {
  if (copied) *copied = false;
  if (surface_id != g_front.id) {
    iosurface::Props lay;
    void* base = nullptr;
    if (!iosurface::hold(surface_id, &lay, &base)) {
      ILOG(kMissing, "framebuffer: swap %u names surface %u, which does not exist", swap_id, surface_id);
      return;
    }
    uint32_t w = static_cast<uint32_t>(lay.width), h = static_cast<uint32_t>(lay.height);
    if (!w || !h || w > 8192 || h > 8192 || lay.bytes_per_element != 4) {
      ILOG(kMissing, "framebuffer: swap %u surface %u is %ux%u with %u bytes per element", swap_id, surface_id, w, h,
           lay.bytes_per_element);
      iosurface::unhold(surface_id);
      return;
    }
    uint32_t old;
    {
      std::lock_guard<std::mutex> hold(g_front.lock);
      old = g_front.id;
      g_front.id = surface_id;
      g_front.picture = {static_cast<const uint8_t*>(base), w, h, lay.bytes_per_row};
    }
    if (old) iosurface::unhold(old);
  }
  hostlink::set_scanout(front_lock, front_unlock);
  // The GPU's picture, where the host shows those: the surface's pages are not read at all.
  const uint64_t period_ns = hostlink::g_refresh_hz > 0 ? 1000000000ull / hostlink::g_refresh_hz : 0;
  const bool on_host = by_host && gpu::present_surface(surface_id, copied, since_ns, period_ns);
  g_front_on_host.store(on_host);
  if (!on_host) hostlink::changed();
}

// A swap names, for each layer, a shared event to wait on and one to signal: the GPU's work
// on the layer's surface gives the first its value once the picture is in it, and the
// display gives the second its value once the surface is off the glass, which is what the
// compositor's next frame into that surface waits for (QuartzCore's CA::shared_event_submit
// and IOMobileFramebuffer.framework's kern_SwapSetEventWait and kern_SwapSetEventSignal;
// measured: its third frame waits for the first surface's event to reach the value its
// first swap named). A phone's framebuffer driver does both in the kernel. Here a thread of
// the process that swaps does, in the swaps' order, so SwapEnd returns at once as the
// driver's does; the events are the GPU's (kernel/gpu.h), a port of theirs a kernel object.
struct SwapEvent {
  uint64_t name;  // the event's port's
  uint64_t value;
};
struct Swap {
  uint32_t id = 0;
  uint32_t surface = 0;
  std::vector<SwapEvent> waits, signals;
  uint64_t queued_ns = 0;  // when SwapEnd gave it, CLOCK_MONOTONIC: the host times the frame from it
  bool blank = false;      // no swap: the panel is turned off, and shows no surface
};
// How long a swap waits for its picture before it is shown as it is.
constexpr uint32_t kSwapWaitMs = 1000;

std::mutex g_swaps_lock;
std::condition_variable g_swaps_changed;
std::deque<Swap> g_swaps;
int g_swaps_pid = 0;  // the process whose thread shows them

uint64_t frames_now_ns() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}
uint64_t frames_now_ms() { return frames_now_ns() / 1000000; }

// --log frames: once a second while swaps come, how many were shown, and how long they stood
// behind the swaps before them and then waited for their pictures (mean and longest).
void frames_note(uint64_t taken_ms, uint64_t queued_ms) {
  static uint64_t since = 0, shown = 0, queued = 0, waited = 0, longest = 0, last_queued = 0, last_shown = 0;
  // Each swap of the second as "a+b": the milliseconds from the swap before's SwapEnd to its
  // own, and from its own SwapEnd until it was shown; '<' before one given before the swap
  // before it was shown (the compositor a frame ahead of the display).
  static char each[900];
  static int each_len = 0;
  const uint64_t now = frames_now_ms();
  if (!since) since = now;
  ++shown;
  queued += taken_ms - queued_ms;
  waited += now - taken_ms;
  if (now - taken_ms > longest) longest = now - taken_ms;
  if (each_len < 880)
    each_len += snprintf(each + each_len, sizeof each - each_len, " %s%llu+%llu", queued_ms < last_shown ? "<" : "",
                         (unsigned long long)(last_queued ? queued_ms - last_queued : 0),
                         (unsigned long long)(now - queued_ms));
  last_queued = queued_ms, last_shown = now;
  if (now - since < 1000) return;
  logf("frames: %llu swaps in %llu ms; behind others %llu ms, for the picture %llu ms each (longest %llu);%s",
       (unsigned long long)shown, (unsigned long long)(now - since), (unsigned long long)(queued / shown),
       (unsigned long long)(waited / shown), (unsigned long long)longest, each);
  each_len = 0, each[0] = 0;
  since = now, shown = queued = waited = longest = 0;
}

void* show_swaps(void*) {
  std::vector<SwapEvent> shown;  // the signals of the swap on the glass
  bool settle = false;
  for (;;) {
    Swap swap;
    {
      std::unique_lock<std::mutex> hold(g_swaps_lock);
      while (g_swaps.empty()) {
        if (!settle) {
          g_swaps_changed.wait(hold);
        } else if (g_swaps_changed.wait_for(hold, std::chrono::milliseconds(100)) == std::cv_status::timeout) {
          // The last swap's picture is whole by now, where its event came before its copy.
          // (And one the GPU's host shows itself is read once it stands still, by a client
          // of the panel link that takes those: a tool's screenshot.)
          settle = false;
          hold.unlock();
          hostlink::changed(g_front_on_host.load());
          hold.lock();
        }
      }
      swap = std::move(g_swaps.front());
      g_swaps.pop_front();
    }
    if (swap.blank) {
      // The GPU's host shows the surface no longer, so the compositor may let go of it.
      if (g_front_on_host.exchange(false)) gpu::present_surface(0);
      continue;
    }
    const uint64_t taken_ms = frames_now_ms();
    for (const SwapEvent& e : swap.waits)
      if (!gpu::event_wait(e.name, e.value, kSwapWaitMs))
        ILOG(kMissing, "framebuffer: swap %u is shown before its event %llu reached %llu", swap.id,
             (unsigned long long)e.name, (unsigned long long)e.value);
    bool copied = false;
    if (swap.surface) present(swap.id, swap.surface, true, &copied, swap.queued_ns);
    if (log_on(Log::kFrames)) frames_note(taken_ms, swap.queued_ns / 1000000);
    // The surfaces of the swap before are off the glass.
    for (const SwapEvent& e : shown) gpu::event_signal(e.name, e.value);
    shown = std::move(swap.signals);
    // And this swap's own, where the screen shows a copy of it the host's display made: a
    // phone's panel scans the surface out until the next swap, this one does not. The
    // compositor has two surfaces, and draws its next frame into the one the swap before
    // showed; freed only as this swap is shown, that frame could not start on the GPU until
    // this one's picture was whole, and the GPU stood idle between frames. Freed here, the
    // next frame is on the GPU's queue behind this one's.
    if (copied) {
      for (const SwapEvent& e : shown) gpu::event_signal(e.name, e.value);
      shown.clear();
    }
    settle = true;
  }
  return nullptr;
}

// The panel is turned off: after the swaps given so far, it shows no surface.
void swaps_blank() {
  std::lock_guard<std::mutex> hold(g_swaps_lock);
  if (g_swaps_pid != getpid()) return;  // no swap of this process went to the GPU's host
  Swap blank;
  blank.blank = true;
  g_swaps.push_back(std::move(blank));
  g_swaps_changed.notify_one();
}

// The event a port of the caller's names in a swap's state: 0 where it is none of the GPU's.
uint64_t swap_event_name(uint32_t port) {
  uint64_t data = 0;
  if (!port || ipc::kobject_of(port, &data) != Kobj::kIoConnect || !(data & gpu::kEventPortTag)) return 0;
  return data & ~gpu::kEventPortTag;
}

void swap_end(Swap swap) {
  std::unique_lock<std::mutex> hold(g_swaps_lock);
  if (g_swaps_pid != getpid()) {
    // No thread of this process shows swaps (yet, or it was a fork's parent's).
    if (swap.waits.empty() && swap.signals.empty()) {
      hold.unlock();
      if (swap.surface) present(swap.id, swap.surface);
      return;
    }
    g_swaps.clear();
    pthread_t thread;
    if (create_host_thread(&thread, nullptr, show_swaps, nullptr) != 0) {
      logf("ikernel: no thread for the display's swaps (errno %d)", errno);
      hold.unlock();
      if (swap.surface) present(swap.id, swap.surface);
      return;
    }
    pthread_detach(thread);
    g_swaps_pid = getpid();
  }
  swap.queued_ns = frames_now_ns();
  g_swaps.push_back(std::move(swap));
  g_swaps_changed.notify_all();
}

}  // namespace

void reset_after_fork() {
  // Held, perhaps, by a thread that is not here; the swaps in it are the parent's to show.
  new (&g_swaps_lock) std::mutex();
  new (&g_swaps_changed) std::condition_variable();
  g_swaps.clear();
  g_swaps_pid = 0;
}

namespace {

// ---- input: the touch sensor and the buttons -------------------------------------------------
//
// IOHIDEventServices, as IOHIDFamily's event drivers are to user space: the client
// (IOHIDEventServicePlugin in the HID event system, backboardd) opens a user client of
// type 'esuc', maps the service's event queue (an IODataQueue) and gives a port that is
// sent a message when the queue goes from empty to not. Each queue entry is one
// IOHIDEvent with its children as IOHIDEventCreateWithBytes reads it from a queue: per
// event a header (u64 timestamp, u64 sender, u32 options, u32 attribute length, u32
// event count) and its data, a child after its parent (tests/guest/hidparse.c checks the
// layout against the firmware). What happens to the sensor and the buttons comes from
// the host over the panel link.

constexpr uint32_t kHidEventServiceClientType = 0x65737563;  // 'esuc'
constexpr uint32_t kHidQueueBytes = 0x10000;                // the whole mapping
// IODataQueueMemory: u32 queueSize, u32 head, u32 tail, entries (u32 size, data). After
// the queue an IODataQueueAppendix (u32 version, mach_msg_header_t) the client ignores.
constexpr uint32_t kHidQueueSize = kHidQueueBytes - 12 - 28;
constexpr uint32_t kUsagePageConsumer = 0x0C, kUsagePageDigitizer = 0x0D, kUsagePageVendor = 0xFF00;
constexpr uint32_t kUsageAccel = 0x0003, kUsageProximity = 0x0008, kUsageGyro = 0x0009, kUsageCompass = 0x000A;

struct HidService {
  int node = -1;
  uint32_t usage_page = 0;       // PrimaryUsagePage: which of the host's events it reports
  uint32_t usage = 0;            // PrimaryUsage: disambiguates AppleVendor (0xFF00) sensors
  uint32_t* queue = nullptr;     // mapped in the guest (this process is its only client)
  uint32_t notify_port = 0;      // the client's receive right, by name
};
std::mutex g_hid_lock;
std::vector<HidService> g_hid;   // the services with a client
struct { bool down, from_edge; int source; float x, y; } g_fingers[5];
uint32_t g_motion_seq = 0;
std::atomic<bool> g_has_motion_clients{false};

// The service of a node (made on first use), or of a usage page. Lock held.
HidService* hid_service(int node) {
  for (auto& h : g_hid)
    if (h.node == node) return &h;
  HidService h;
  h.node = node;
  if (const Value* v = g_nodes[node].props.get("PrimaryUsagePage")) h.usage_page = static_cast<uint32_t>(v->num);
  if (const Value* v = g_nodes[node].props.get("PrimaryUsage")) h.usage = static_cast<uint32_t>(v->num);
  if (h.usage_page == 0xFF00) g_has_motion_clients.store(true, std::memory_order_release);
  g_hid.push_back(h);
  return &g_hid.back();
}

HidService* hid_service_for_page(uint32_t page) {
  for (auto& h : g_hid)
    if (!is_carplay_hid_node(h.node) && h.usage_page == page) return &h;
  return nullptr;
}

HidService* hid_service_for(uint32_t page, uint32_t usage) {
  for (auto& h : g_hid)
    if (!is_carplay_hid_node(h.node) && h.usage_page == page && h.usage == usage) return &h;
  return nullptr;
}

uint64_t mach_time_now() { return commpage::absolute_time(); }

// The mach time of a moment of the host's monotonic clock, for an input event that says
// when it happened (0, or a time that cannot be one: now). Never before the one given
// last: an event queue's times do not go back. Lock held.
uint64_t g_input_time = 0;
uint64_t mach_time_of(uint64_t host_ns) {
  uint64_t at = mach_time_now();
  if (host_ns) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now_ns = static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
    constexpr uint64_t rate = commpage::kFrequency;
    // An app that was held up hands on what it has late: a quarter of a second is believed.
    if (host_ns <= now_ns && now_ns - host_ns < 250000000ull) at -= (now_ns - host_ns) * rate / 1000000000ull;
  }
  if (at < g_input_time) at = g_input_time;
  g_input_time = at;
  return at;
}

// --log frames: once a second while a finger moves, how its samples were spaced as they
// arrived and as the times they carry say (the link's 'IDTM'): how many came within a
// millisecond of the one before, and the longest gap. Lock held.
void touches_note(uint64_t arrived, uint64_t stamped) {
  static uint64_t since = 0, moves = 0, last[2], close[2], longest[2];
  constexpr uint64_t rate = commpage::kFrequency;
  const uint64_t at[2] = {arrived, stamped};
  if (moves && arrived - last[0] > rate / 4) moves = 0;  // another touch: its first sample has no gap
  if (!moves) since = arrived, close[0] = close[1] = longest[0] = longest[1] = 0;
  for (int k = 0; k < 2; ++k) {
    const uint64_t gap = moves ? (at[k] - last[k]) * 1000000 / rate : 0;  // microseconds
    if (moves && gap < 1000) ++close[k];
    if (gap > longest[k]) longest[k] = gap;
    last[k] = at[k];
  }
  ++moves;
  if (arrived - since < rate) return;
  logf("touches: %llu moves in %llu ms; as they arrived %llu within 1 ms of the one before, longest gap %.1f ms; "
       "by their times %llu, %.1f ms",
       (unsigned long long)moves, (unsigned long long)((arrived - since) * 1000 / rate), (unsigned long long)close[0],
       longest[0] / 1000.0, (unsigned long long)close[1], longest[1] / 1000.0);
  moves = 0;
}

// IOSharedDataQueue::enqueue. Lock held.
void hid_enqueue(HidService& d, const void* data, uint32_t size) {
  if (!d.queue) return;
  uint32_t head = __atomic_load_n(&d.queue[1], __ATOMIC_ACQUIRE);
  uint32_t tail = __atomic_load_n(&d.queue[2], __ATOMIC_ACQUIRE);
  uint8_t* entries = reinterpret_cast<uint8_t*>(d.queue + 3);
  uint32_t entry = size + 4, new_tail;
  if (tail >= head) {
    if (tail + entry <= kHidQueueSize) {
      memcpy(entries + tail, &size, 4);
      memcpy(entries + tail + 4, data, size);
      new_tail = tail + entry;
    } else if (head > entry) {  // wraps: the size at the old tail tells the reader so
      memcpy(entries, &size, 4);
      if (kHidQueueSize - tail >= 4) memcpy(entries + tail, &size, 4);
      memcpy(entries + 4, data, size);
      new_tail = entry;
    } else {
      return;  // full: the event is lost
    }
  } else if (head - tail > entry) {
    memcpy(entries + tail, &size, 4);
    memcpy(entries + tail + 4, data, size);
    new_tail = tail + entry;
  } else {
    return;
  }
  __atomic_store_n(&d.queue[2], new_tail, __ATOMIC_RELEASE);
  if (d.notify_port) {
    // Always notify when data is enqueued so backboardd never misses a wakeup under race.
    uint32_t msg[6] = {20 /*MAKE_SEND*/, 24, d.notify_port, 0, 0, 0};
    ipc::kernel_send(d.notify_port, 20, reinterpret_cast<const uint8_t*>(msg), sizeof msg);
  }
}

struct HidEventHeader {
  uint64_t timestamp, sender;
  uint32_t options, attribute_length, event_count;
} __attribute__((packed));

struct HidDigitizerEventData {  // IOHIDDigitizerEventData, 160 bytes
  uint32_t size, type, options;
  uint8_t depth, reserved[3];
  double x, y, z;  // 0..1 across the surface
  uint32_t transducer_index, transducer_type, identity, event_mask, child_event_mask, button_mask;
  double tip_pressure, barrel_pressure, twist;
  uint32_t orientation_type, pad;
  double quality, density, irregularity, major_radius, minor_radius, accuracy;
  uint32_t generation, will_update_mask, did_update_mask, pad2;
};
static_assert(sizeof(HidDigitizerEventData) == 160);

struct HidButtonEventData {  // IOHIDButtonEventData, 32 bytes (verified @ IOKit 0x18f0cb154)
  uint32_t size, type, options;
  uint8_t depth, reserved[3];
  uint32_t mask;
  int32_t pressure;  // IOFixed 16.16
  uint8_t number, click_count;
  uint16_t pad;
  uint32_t state;
};
static_assert(sizeof(HidButtonEventData) == 32);

struct HidKeyboardEventData {  // IOHIDKeyboardEventData, 32 bytes
  uint32_t size, type, options;
  uint8_t depth, reserved[3];
  uint16_t usage_page, usage;
  uint32_t down, flags, press_count;
};
static_assert(sizeof(HidKeyboardEventData) == 32);

struct HidScrollEventData {  // IOHIDScrollEventData, 28 bytes (verified @ IOKit 0x18f1087c8)
  uint32_t size, type, options;
  uint8_t depth, reserved[3];
  int32_t x, y, z;  // IOFixed 16.16
};
static_assert(sizeof(HidScrollEventData) == 28);

struct HidMotionEventData {  // IOHIDMotionEventData (Accel/Gyro/Compass), 56 bytes on 64-bit
  uint32_t size, type, options;
  uint8_t depth, reserved[3];
  double x, y, z;
  uint32_t motion_type, motion_sub_type, motion_sequence, pad;
};
static_assert(sizeof(HidMotionEventData) == 56);

struct HidProximityEventData {  // IOHIDProximityEventData, 24 bytes
  uint32_t size, type, options;
  uint8_t depth, reserved[3];
  uint32_t detection_mask;
  uint32_t level;
};
static_assert(sizeof(HidProximityEventData) == 24);

constexpr uint32_t kHidOptAbsolute = 1;

// A touch becomes what a digitizer driver reports: a hand event (the collection) with one
// finger event per contact.
void touch_from_host(HidService& d, uint32_t finger, uint32_t phase, float x, float y, uint64_t time_ns) {
  if (finger >= 5 || phase > 3) return;
  auto& f = g_fingers[finger];
  if ((phase == 0) == f.down) return;  // a second down, or a move or up with no contact
  f.x = x < 0 ? 0 : x > 1 ? 1 : x;
  f.y = y < 0 ? 0 : y > 1 ? 1 : y;
  f.down = phase < 2;
  enum : uint32_t { kRange = 1, kTouch = 2, kPosition = 4, kCancel = 1u << 7, kFromEdgeTip = 1u << 11 };  // kIOHIDDigitizerEvent*
  constexpr uint32_t kOptRange = 1u << 16, kOptTouch = 1u << 17, kOptDisplayIntegrated = 1u << 19;
  constexpr uint32_t kDigitizer = 11, kHand = 3, kFinger = 2;
  uint32_t change = phase == 1 ? kPosition : (kRange | kTouch);
  // A contact that begins at the rim of the sensor is a finger coming in over the edge
  // of the glass; the sensor says so, and edge swipes (Home, Control Center, back) are
  // only recognized for touches that began that way. 2 mm of the panel count as the rim.
  constexpr float kRimX = 2.0f / 25.4f * kPanelPpi / kPanelWidth;
  constexpr float kRimTopY = 2.0f / 25.4f * kPanelPpi / kPanelHeight;
  // Bottom edge rim widened to 4.2 mm (inside the 34 pt Home Indicator safe area) so
  // swiping up just above Android's system gesture bar still triggers iOS's Home swipe.
  constexpr float kRimBottomY = 4.2f / 25.4f * kPanelPpi / kPanelHeight;
  // The sensor keeps saying so for every report of that contact, to its lift: UIKit's edge pan
  // recognizers read the flag from each sample, and one that needs some travel before it
  // begins (the Home gesture from the bottom edge) fails on moves without it.
  if (phase == 0) f.from_edge = f.x < kRimX || f.x > 1 - kRimX || f.y < kRimTopY || f.y > 1 - kRimBottomY;
  if (phase == 3) change |= kCancel;
  if (f.from_edge) change |= kFromEdgeTip;
  bool any = false;
  for (auto& g : g_fingers) any |= g.down;

  struct Element {
    HidEventHeader h;
    HidDigitizerEventData e;
  } __attribute__((packed));
  Element q[6] = {};
  HidEventHeader head{};
  const uint64_t arrived = mach_time_now();
  head.timestamp = mach_time_of(time_ns);
  if (phase == 1 && log_on(Log::kFrames)) touches_note(arrived, head.timestamp);
  head.sender = g_nodes[d.node].id;
  head.options = kHidOptAbsolute | (any ? kOptRange | kOptTouch : 0);
  HidDigitizerEventData hand{};
  hand.size = sizeof hand;
  hand.type = kDigitizer;
  hand.options = head.options | kOptDisplayIntegrated;
  hand.x = f.x;
  hand.y = f.y;
  hand.transducer_type = kHand;
  hand.event_mask = change & ~kFromEdgeTip;
  uint32_t n = 1;
  for (uint32_t k = 0; k < 5; ++k) {
    auto& g = g_fingers[k];
    bool changed = k == finger;
    if (!g.down && !changed) continue;
    HidDigitizerEventData e{};
    e.size = sizeof e;
    e.type = kDigitizer;
    e.options = kHidOptAbsolute | (g.down ? kOptRange | kOptTouch : 0);
    e.depth = 1;
    e.x = g.x;
    e.y = g.y;
    e.transducer_index = k + 1;
    e.transducer_type = kFinger;
    e.identity = k + 2;
    e.event_mask = changed ? change : 0;
    e.orientation_type = 2;  // quality: the values the firmware gives a finger event
    e.quality = e.density = e.irregularity = 1.0;
    e.major_radius = e.minor_radius = 5.0;
    hand.child_event_mask |= e.event_mask;
    q[n].h = head;
    q[n].h.options = e.options;
    q[n++].e = e;
  }
  q[0].h = head;
  q[0].e = hand;
  for (uint32_t k = 0; k < n; ++k) q[k].h.event_count = n;
  hid_enqueue(d, q, n * static_cast<uint32_t>(sizeof(Element)));
}

// A button is a key of the consumer page (0x30 power: the side button, 0xE9 and 0xEA
// volume), down or up.
void key_from_host(HidService& d, uint32_t usage_page, uint32_t usage, bool down) {
  struct {
    HidEventHeader h;
    HidKeyboardEventData e;
  } __attribute__((packed)) q{};
  q.h.timestamp = mach_time_of(0);
  q.h.sender = g_nodes[d.node].id;
  q.h.options = kHidOptAbsolute;
  q.h.event_count = 1;
  q.e.size = sizeof q.e;
  q.e.type = 3;  // keyboard
  q.e.options = kHidOptAbsolute;
  q.e.usage_page = static_cast<uint16_t>(usage_page);
  q.e.usage = static_cast<uint16_t>(usage);
  q.e.down = down;
  q.e.press_count = 1;
  hid_enqueue(d, &q, sizeof q);
}

void motion_from_host(HidService& d, uint32_t event_type, float x, float y, float z) {
  struct {
    HidEventHeader h;
    HidMotionEventData e;
  } __attribute__((packed)) q{};
  q.h.timestamp = mach_time_of(0);
  q.h.sender = g_nodes[d.node].id;
  q.h.options = kHidOptAbsolute;
  q.h.event_count = 1;
  q.e.size = sizeof q.e;
  q.e.type = event_type;
  q.e.options = kHidOptAbsolute;
  q.e.x = x;
  q.e.y = y;
  q.e.z = z;
  q.e.motion_sequence = ++g_motion_seq;
  hid_enqueue(d, &q, sizeof q);
}

void proximity_from_host(HidService& d, bool near) {
  struct {
    HidEventHeader h;
    HidProximityEventData e;
  } __attribute__((packed)) q{};
  q.h.timestamp = mach_time_of(0);
  q.h.sender = g_nodes[d.node].id;
  q.h.options = kHidOptAbsolute;
  q.h.event_count = 1;
  q.e.size = sizeof q.e;
  q.e.type = 14;  // kIOHIDEventTypeProximity
  q.e.options = kHidOptAbsolute;
  q.e.detection_mask = near ? 0x0040u : 0u;  // kIOHIDProximityDetectionMaskObjectWithinRange
  q.e.level = near ? 1u : 0u;
  hid_enqueue(d, &q, sizeof q);
}

// ---- Cross-process CarPlay IOHIDResource / IOHIDUserDevice bridge ----------------------------

int open_carplay_hid_shm_fd(int slot) {
  mkdir(path::shm_dir(), 0777);
  char f[path::kMax + 64];
  snprintf(f, sizeof f, "%s/hid-cp-%d", path::shm_dir(), slot);
  int fd = open(f, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  if (fd < 0) return -1;
  struct stat st{};
  if (fstat(fd, &st) != 0 || static_cast<uint64_t>(st.st_size) < kHidQueueBytes) {
    if (ftruncate(fd, kHidQueueBytes) != 0) {
      close(fd);
      return -1;
    }
  }
  return fd;
}

uint32_t* carplay_hid_writer_queue(int slot) {
  if (slot < 0 || slot >= static_cast<int>(shm::HostState::kMaxCarPlayHidSlots)) return nullptr;
  static std::mutex map_lock;
  static uint32_t* mapped[shm::HostState::kMaxCarPlayHidSlots] = {};
  static int32_t mapped_pid = 0;
  std::lock_guard<std::mutex> hold(map_lock);
  int32_t pid = getpid();
  if (mapped_pid != pid) {
    memset(mapped, 0, sizeof mapped);
    mapped_pid = pid;
  }
  if (mapped[slot]) return mapped[slot];
  int fd = open_carplay_hid_shm_fd(slot);
  if (fd < 0) return nullptr;
  void* p = mmap(nullptr, kHidQueueBytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  close(fd);
  if (p == MAP_FAILED) return nullptr;
  mapped[slot] = static_cast<uint32_t*>(p);
  if (__atomic_load_n(&mapped[slot][0], __ATOMIC_ACQUIRE) == 0)
    __atomic_store_n(&mapped[slot][0], kHidQueueSize, __ATOMIC_RELEASE);
  return mapped[slot];
}

// Enqueues into the shared IODataQueue mapped by backboardd. Caller holds hs->carplay_hid_lock.
void carplay_hid_enqueue_locked(int slot, uint32_t notify_port_id, const void* data, uint32_t size) {
  uint32_t* q = carplay_hid_writer_queue(slot);
  if (!q) return;
  if (__atomic_load_n(&q[0], __ATOMIC_ACQUIRE) != kHidQueueSize)
    __atomic_store_n(&q[0], kHidQueueSize, __ATOMIC_RELEASE);
  uint32_t head = __atomic_load_n(&q[1], __ATOMIC_ACQUIRE);
  uint32_t tail = __atomic_load_n(&q[2], __ATOMIC_ACQUIRE);
  if (head >= kHidQueueSize) head = 0;
  if (tail >= kHidQueueSize) tail = 0;
  uint8_t* entries = reinterpret_cast<uint8_t*>(q + 3);
  uint32_t entry = size + 4, new_tail;
  if (tail >= head) {
    if (tail + entry <= kHidQueueSize) {
      memcpy(entries + tail, &size, 4);
      memcpy(entries + tail + 4, data, size);
      new_tail = tail + entry;
    } else if (head > entry) {
      memcpy(entries, &size, 4);
      if (kHidQueueSize - tail >= 4) memcpy(entries + tail, &size, 4);
      memcpy(entries + 4, data, size);
      new_tail = entry;
    } else {
      return;
    }
  } else if (head - tail > entry) {
    memcpy(entries + tail, &size, 4);
    memcpy(entries + tail + 4, data, size);
    new_tail = tail + entry;
  } else {
    return;
  }
  __atomic_store_n(&q[2], new_tail, __ATOMIC_RELEASE);
  if (notify_port_id) {
    uint32_t msg[6] = {20 /*MAKE_SEND*/, 24, 0, 0, 0, 0};
    ipc::kernel_send_port_id(notify_port_id, reinterpret_cast<const uint8_t*>(msg), sizeof msg);
  }
}

uint32_t extract_bits_u32(const uint8_t* buf, size_t len, uint32_t bit_off, uint32_t bit_size) {
  if (!bit_size || bit_size > 32) return 0;
  uint32_t val = 0;
  for (uint32_t b = 0; b < bit_size; ++b) {
    uint32_t pos = bit_off + b;
    size_t byte_idx = pos >> 3;
    if (byte_idx >= len) break;
    if ((buf[byte_idx] >> (pos & 7)) & 1u) val |= (1u << b);
  }
  return val;
}

int32_t extract_bits_s32(const uint8_t* buf, size_t len, uint32_t bit_off, uint32_t bit_size, bool is_signed) {
  uint32_t u = extract_bits_u32(buf, len, bit_off, bit_size);
  if (!is_signed || bit_size == 0 || bit_size >= 32) return static_cast<int32_t>(u);
  uint32_t sign_bit = 1u << (bit_size - 1);
  if (u & sign_bit) u |= (~0u << bit_size);
  return static_cast<int32_t>(u);
}

inline bool read_hid_bit_field_u32(const uint8_t* report, size_t len,
                                   const shm::HostState::HidBitField& f, uint32_t* out) {
  if (!f.valid || !f.bit_size || (static_cast<size_t>(f.bit_off + f.bit_size + 7) >> 3) > len)
    return false;
  *out = extract_bits_u32(report, len, f.bit_off, f.bit_size);
  return true;
}

inline bool read_hid_bit_field_norm(const uint8_t* report, size_t len,
                                    const shm::HostState::HidBitField& f, float* out) {
  if (!f.valid || !f.bit_size || (static_cast<size_t>(f.bit_off + f.bit_size + 7) >> 3) > len)
    return false;
  int32_t raw = extract_bits_s32(report, len, f.bit_off, f.bit_size, f.is_signed);
  int64_t span = static_cast<int64_t>(f.logical_max) - static_cast<int64_t>(f.logical_min);
  if (span <= 0) span = (f.bit_size < 31) ? ((1LL << f.bit_size) - 1) : 1;
  float v = static_cast<float>(static_cast<int64_t>(raw) - static_cast<int64_t>(f.logical_min)) /
            static_cast<float>(span);
  if (v < 0.0f) v = 0.0f;
  if (v > 1.0f) v = 1.0f;
  *out = v;
  return true;
}

// 1:1 XNU IOHIDFamily (IOHIDDescriptorParser + IOHIDEventDriver) USB HID 1.11 Report Descriptor
// element & transducer collection builder across all Report IDs and top-level collections.
bool parse_iohid_report_descriptor(const uint8_t* desc, size_t len,
                                   shm::HostState::CarPlayHidSlot* cfg) {
  struct GlobalState {
    uint16_t usage_page = 0;
    int32_t logical_min = 0;
    int32_t logical_max = 0;
    uint32_t report_size = 0;
    uint32_t report_count = 0;
    uint8_t report_id = 0;
  };
  struct CollEntry {
    uint8_t type = 0;  // 0x00=Physical, 0x01=Application, 0x02=Logical
    uint16_t page = 0;
    uint16_t usage = 0;
    bool is_transducer = false;
  };

  // Reset parsed schema fields while preserving runtime notify_port_id / registry_id / props.
  cfg->primary_page = 0;
  cfg->primary_usage = 0;
  cfg->uses_report_ids = false;
  cfg->has_digitizer = false;
  cfg->display_integrated = false;
  cfg->usage_pair_count = 0;
  memset(cfg->usage_pairs, 0, sizeof cfg->usage_pairs);
  cfg->transducer_count = 0;
  cfg->contact_count = {};
  for (auto& tr : cfg->transducers) tr = {};
  for (auto& ts : cfg->transducer_state) ts = {};
  cfg->element_count = 0;
  for (auto& el : cfg->elements) el = {};
  cfg->button_mask = 0;

  GlobalState gs{};
  std::vector<GlobalState> gstack;
  std::vector<uint32_t> usages;
  bool has_usage_min = false, has_usage_max = false;
  uint32_t usage_min = 0, usage_max = 0;
  auto clear_local = [&]() {
    usages.clear();
    has_usage_min = has_usage_max = false;
    usage_min = usage_max = 0;
  };

  std::vector<CollEntry> coll_stack;
  uint32_t bit_off_by_id[256]{};
  for (uint32_t rid = 1; rid < 256; ++rid) bit_off_by_id[rid] = 8;

  uint32_t cur_tr = 0;
  int transducer_depth = 0;

  auto in_digitizer_app = [&]() -> bool {
    for (const auto& c : coll_stack) {
      if (c.page == 0x0D &&
          (c.usage == 0x01 || c.usage == 0x02 || c.usage == 0x03 ||
           c.usage == 0x04 || c.usage == 0x05 || c.usage == 0x20 || c.usage == 0x22)) {
        return true;
      }
    }
    return false;
  };

  auto cur_transducer_type = [&]() -> uint8_t {
    for (auto it = coll_stack.rbegin(); it != coll_stack.rend(); ++it) {
      if (it->page == 0x0D) {
        if (it->usage == 0x20 || it->usage == 0x02) return 1;  // Stylus
        if (it->usage == 0x22) return 2;                       // Finger
      }
    }
    return 2;  // Finger default
  };

  auto transducer_has_fields = [&](uint32_t idx) -> bool {
    if (idx >= shm::HostState::kMaxHidTransducers) return false;
    const auto& tr = cfg->transducers[idx];
    return tr.touch.valid || tr.in_range.valid || tr.x.valid || tr.y.valid;
  };

  for (size_t p = 0; p < len;) {
    uint8_t b = desc[p++];
    if (b == 0xFE) {  // Long item
      if (p + 2 > len) break;
      uint8_t dsz = desc[p];
      p += 2 + dsz;
      continue;
    }
    uint32_t sz = (b & 3u) == 3u ? 4u : (b & 3u);
    if (p + sz > len) break;
    uint32_t uval = 0;
    for (uint32_t k = 0; k < sz; ++k) uval |= static_cast<uint32_t>(desc[p + k]) << (8 * k);
    int32_t sval = static_cast<int32_t>(uval);
    if (sz == 1 && (uval & 0x80u)) sval = static_cast<int32_t>(uval | 0xFFFFFF00u);
    else if (sz == 2 && (uval & 0x8000u)) sval = static_cast<int32_t>(uval | 0xFFFF0000u);
    p += sz;

    uint8_t btype = (b >> 2) & 3u, btag = (b >> 4) & 0xFu;
    if (btype == 1) {  // Global items
      switch (btag) {
        case 0: gs.usage_page = static_cast<uint16_t>(uval); break;
        case 1: gs.logical_min = sval; break;
        case 2:
          // USB HID 1.11 Section 6.2.2.7: if Logical Minimum < 0, Logical Maximum is signed;
          // when Logical Minimum >= 0 (e.g. 15 00 26 ff 7f or 26 ff ff), treat positive unsigned bounds cleanly.
          gs.logical_max = (gs.logical_min < 0) ? sval : (sval >= gs.logical_min ? sval : static_cast<int32_t>(uval));
          break;
        case 7: gs.report_size = uval; break;
        case 8:
          gs.report_id = static_cast<uint8_t>(uval);
          if (gs.report_id != 0) cfg->uses_report_ids = true;
          break;
        case 9: gs.report_count = uval; break;
        case 10: gstack.push_back(gs); break;
        case 11:
          if (!gstack.empty()) {
            gs = gstack.back();
            gstack.pop_back();
          }
          break;
        default: break;
      }
    } else if (btype == 2) {  // Local items
      uint32_t full_u = (sz == 4) ? uval : ((static_cast<uint32_t>(gs.usage_page) << 16) | uval);
      if (btag == 0) usages.push_back(full_u);
      else if (btag == 1) { has_usage_min = true; usage_min = full_u; }
      else if (btag == 2) { has_usage_max = true; usage_max = full_u; }
    } else if (btype == 0) {  // Main items
      if (btag == 10) {  // Collection
        uint32_t cu = !usages.empty() ? usages[0]
                                      : (has_usage_min ? usage_min : (static_cast<uint32_t>(gs.usage_page) << 16));
        uint16_t cpage = static_cast<uint16_t>(cu >> 16);
        uint16_t cusage = static_cast<uint16_t>(cu & 0xFFFF);
        uint8_t ctype = static_cast<uint8_t>(uval & 0xFF);
        const bool is_top_app = (coll_stack.empty() || ctype == 0x01);
        if (is_top_app && cpage != 0) {
          if (!cfg->primary_page) {
            cfg->primary_page = cpage;
            cfg->primary_usage = cusage;
          }
          bool dup = false;
          for (uint8_t i = 0; i < cfg->usage_pair_count; ++i) {
            if (cfg->usage_pairs[i].page == cpage && cfg->usage_pairs[i].usage == cusage) {
              dup = true;
              break;
            }
          }
          if (!dup && cfg->usage_pair_count < shm::HostState::kMaxHidUsagePairs) {
            cfg->usage_pairs[cfg->usage_pair_count++] = {cpage, cusage};
          }
          if (cpage == 0x0D && cusage == 0x04) {  // kHIDUsage_Dig_TouchScreen
            cfg->display_integrated = true;
          }
        }
        const bool is_tr = (cpage == 0x0D && (cusage == 0x22 || cusage == 0x20 || cusage == 0x21 ||
                                              (!coll_stack.empty() && cusage == 0x33)));
        if (is_tr) ++transducer_depth;
        coll_stack.push_back({ctype, cpage, cusage, is_tr});
      } else if (btag == 12) {  // End Collection
        if (!coll_stack.empty()) {
          CollEntry ce = coll_stack.back();
          coll_stack.pop_back();
          if (ce.is_transducer && transducer_depth > 0) {
            --transducer_depth;
            if (transducer_depth == 0 && cur_tr < shm::HostState::kMaxHidTransducers &&
                transducer_has_fields(cur_tr)) {
              ++cur_tr;
              if (cur_tr > cfg->transducer_count) {
                cfg->transducer_count = static_cast<uint8_t>(cur_tr);
              }
            }
          }
        }
      } else if (btag == 8) {  // Input
        const bool is_const = (uval & 0x01u) != 0;
        const bool is_var = (uval & 0x02u) != 0;
        const bool is_rel = (uval & 0x04u) != 0;
        const bool has_null = (uval & 0x40u) != 0;
        uint32_t& bit_off = bit_off_by_id[gs.report_id];

        if (!is_const && gs.report_size > 0 && gs.report_count > 0) {
          const bool dig_ctx = in_digitizer_app();
          if (!is_var) {
            // Array Input element (keyboard/consumer/button selector array)
            uint32_t base_u = has_usage_min ? usage_min
                                            : (!usages.empty() ? usages[0]
                                                               : (static_cast<uint32_t>(gs.usage_page) << 16));
            uint16_t umax = has_usage_max ? static_cast<uint16_t>(usage_max & 0xFFFF)
                                          : static_cast<uint16_t>((base_u & 0xFFFF) +
                                                                  (gs.logical_max > gs.logical_min
                                                                       ? (gs.logical_max - gs.logical_min)
                                                                       : 255));
            for (uint32_t i = 0; i < gs.report_count && cfg->element_count < shm::HostState::kMaxHidElements; ++i) {
              auto& el = cfg->elements[cfg->element_count++];
              el.report_id = gs.report_id;
              el.flags = shm::HostState::kHidElemArray |
                         (is_rel ? shm::HostState::kHidElemRelative : 0) |
                         (gs.logical_min < 0 ? shm::HostState::kHidElemSigned : 0) |
                         (has_null ? shm::HostState::kHidElemNullState : 0);
              el.bit_off = static_cast<uint16_t>(bit_off + i * gs.report_size);
              el.bit_size = static_cast<uint16_t>(gs.report_size);
              el.usage_page = static_cast<uint16_t>(base_u >> 16);
              el.usage = static_cast<uint16_t>(base_u & 0xFFFF);
              el.usage_max = umax;
              el.logical_min = gs.logical_min;
              el.logical_max = gs.logical_max;
            }
          } else {
            // Variable Input items
            for (uint32_t i = 0; i < gs.report_count; ++i) {
              uint32_t u = 0;
              if (!usages.empty()) {
                u = (i < usages.size()) ? usages[i] : usages.back();
              } else if (has_usage_min) {
                u = usage_min + i;
                if (has_usage_max && u > usage_max) u = usage_max;
              }
              uint16_t up = static_cast<uint16_t>(u >> 16);
              uint16_t uid = static_cast<uint16_t>(u & 0xFFFF);
              if (!up && !uid) continue;

              uint16_t fbit = static_cast<uint16_t>(bit_off + i * gs.report_size);
              uint16_t fsz = static_cast<uint16_t>(gs.report_size);

              auto make_bf = [&]() -> shm::HostState::HidBitField {
                shm::HostState::HidBitField bf{};
                bf.report_id = gs.report_id;
                bf.valid = true;
                bf.is_signed = (gs.logical_min < 0);
                bf.is_relative = is_rel;
                bf.bit_off = fbit;
                bf.bit_size = fsz;
                bf.logical_min = gs.logical_min;
                bf.logical_max = gs.logical_max;
                return bf;
              };

              // Digitizer device-level & transducer-level usages (HID Usage Tables Section 16)
              const bool is_dig_contact_cnt = (up == 0x0D && uid == 0x54);
              const bool is_dig_tr_usage =
                  dig_ctx &&
                  ((up == 0x0D && (uid == 0x42 || uid == 0x33 || uid == 0x32 || uid == 0x47 ||
                                   uid == 0x37 || uid == 0x51 || uid == 0x38 || uid == 0x30 ||
                                   uid == 0x48 || uid == 0x49)) ||
                   (up == 0x09 && uid == 0x01 && transducer_depth > 0) ||
                   (up == 0x01 && (uid == 0x30 || uid == 0x31 || uid == 0x32) && !is_rel));

              if (is_dig_contact_cnt) {
                cfg->contact_count = make_bf();
                cfg->has_digitizer = true;
                continue;
              }
              if (is_dig_tr_usage) {
                cfg->has_digitizer = true;
                // In flat multi-touch descriptors without Finger sub-collections, advance cur_tr
                // if the current transducer slot already owns this exact field.
                if (transducer_depth == 0 && cur_tr < shm::HostState::kMaxHidTransducers) {
                  const auto& tr0 = cfg->transducers[cur_tr];
                  const bool collision =
                      ((up == 0x0D && (uid == 0x42 || uid == 0x33)) && tr0.touch.valid) ||
                      ((up == 0x0D && uid == 0x32) && tr0.in_range.valid) ||
                      ((up == 0x0D && (uid == 0x51 || uid == 0x38)) && tr0.id.valid) ||
                      ((up == 0x01 && uid == 0x30) && tr0.x.valid) ||
                      ((up == 0x01 && uid == 0x31) && tr0.y.valid);
                  if (collision) ++cur_tr;
                }
                if (cur_tr < shm::HostState::kMaxHidTransducers) {
                  auto& tr = cfg->transducers[cur_tr];
                  tr.report_id = gs.report_id;
                  tr.transducer_type = cur_transducer_type();
                  if ((up == 0x0D && (uid == 0x42 || uid == 0x33)) || (up == 0x09 && uid == 0x01)) {
                    if (!tr.touch.valid || (up == 0x0D && (uid == 0x42 || uid == 0x33)))
                      tr.touch = make_bf();
                  } else if (up == 0x0D && uid == 0x32) {
                    tr.in_range = make_bf();
                  } else if (up == 0x0D && (uid == 0x47 || uid == 0x37)) {
                    tr.valid = make_bf();
                  } else if (up == 0x0D && (uid == 0x51 || uid == 0x38)) {
                    if (!tr.id.valid || uid == 0x51) tr.id = make_bf();
                  } else if (up == 0x01 && uid == 0x30) {
                    tr.x = make_bf();
                  } else if (up == 0x01 && uid == 0x31) {
                    tr.y = make_bf();
                  } else if (up == 0x01 && uid == 0x32) {
                    tr.z = make_bf();
                  } else if (up == 0x0D && uid == 0x30) {
                    tr.pressure = make_bf();
                  } else if (up == 0x0D && uid == 0x48) {
                    tr.width = make_bf();
                  } else if (up == 0x0D && uid == 0x49) {
                    tr.height = make_bf();
                  }
                  if (cur_tr + 1 > cfg->transducer_count) {
                    cfg->transducer_count = static_cast<uint8_t>(cur_tr + 1);
                  }
                }
                continue;
              }

              // Skip vendor-defined or digitizer capability metadata fields (e.g. 0x0D:0x55 MaxCount)
              if (up >= 0xFF00 || (up == 0x0D && uid == 0x55)) continue;

              // Standard non-digitizer input element (Buttons, Keyboard, Consumer, Telephony,
              // Multi-Axis Rotary Wheel/Dial/Pan, D-Pad, HatSwitch).
              if (cfg->element_count < shm::HostState::kMaxHidElements) {
                auto& el = cfg->elements[cfg->element_count++];
                el.report_id = gs.report_id;
                el.flags = (is_rel ? shm::HostState::kHidElemRelative : 0) |
                           (gs.logical_min < 0 ? shm::HostState::kHidElemSigned : 0) |
                           (has_null ? shm::HostState::kHidElemNullState : 0);
                el.bit_off = fbit;
                el.bit_size = fsz;
                el.usage_page = up;
                el.usage = uid;
                el.usage_max = uid;
                el.logical_min = gs.logical_min;
                el.logical_max = gs.logical_max;
              }
            }
          }
        }
        bit_off += gs.report_size * gs.report_count;
      }
      clear_local();
    }
  }

  if (!cfg->primary_page) {
    if (cfg->has_digitizer) {
      cfg->primary_page = 0x0D;
      cfg->primary_usage = 0x04;
      cfg->display_integrated = true;
    } else if (cfg->element_count > 0) {
      cfg->primary_page = cfg->elements[0].usage_page;
      cfg->primary_usage = 0x01;
    }
  }
  return (cfg->transducer_count > 0) || (cfg->element_count > 0);
}

// Caller holds hs->carplay_hid_lock.
void carplay_emit_key_locked(int slot_idx, shm::HostState::CarPlayHidSlot& slot,
                             uint16_t usage_page, uint16_t usage, bool down, uint64_t ts) {
  if (slot_idx < 0 || slot_idx >= static_cast<int>(shm::HostState::kMaxCarPlayHidSlots) || !usage) return;
  int node_idx = g_carplay_hid_nodes[slot_idx];
  if (node_idx < 0) return;
  struct {
    HidEventHeader h;
    HidKeyboardEventData e;
  } __attribute__((packed)) q{};
  q.h.timestamp = ts ? ts : mach_time_now();
  uint64_t reg_id = slot.registry_id.load(std::memory_order_relaxed);
  q.h.sender = reg_id ? reg_id : g_nodes[node_idx].id;
  q.h.options = kHidOptAbsolute;
  q.h.event_count = 1;
  q.e.size = sizeof q.e;
  q.e.type = 3;  // kIOHIDEventTypeKeyboard
  q.e.options = kHidOptAbsolute;
  q.e.usage_page = usage_page;
  q.e.usage = usage;
  q.e.down = down ? 1u : 0u;
  q.e.press_count = 1;
  carplay_hid_enqueue_locked(slot_idx, slot.notify_port_id, &q, sizeof q);
}

// Caller holds hs->carplay_hid_lock.
void carplay_emit_button_locked(int slot_idx, shm::HostState::CarPlayHidSlot& slot,
                                uint16_t btn_num, bool down, uint64_t ts) {
  if (slot_idx < 0 || slot_idx >= static_cast<int>(shm::HostState::kMaxCarPlayHidSlots) || !btn_num) return;
  int node_idx = g_carplay_hid_nodes[slot_idx];
  if (node_idx < 0) return;
  uint32_t bit = (btn_num <= 32) ? (1u << (btn_num - 1)) : 1u;
  if (down) slot.button_mask |= bit;
  else slot.button_mask &= ~bit;
  struct {
    HidEventHeader h;
    HidButtonEventData e;
  } __attribute__((packed)) q{};
  q.h.timestamp = ts ? ts : mach_time_now();
  uint64_t reg_id = slot.registry_id.load(std::memory_order_relaxed);
  q.h.sender = reg_id ? reg_id : g_nodes[node_idx].id;
  q.h.options = kHidOptAbsolute;
  q.h.event_count = 1;
  q.e.size = sizeof q.e;
  q.e.type = 2;  // kIOHIDEventTypeButton
  q.e.options = kHidOptAbsolute;
  q.e.mask = slot.button_mask;
  q.e.pressure = down ? 0x10000 : 0;
  q.e.number = static_cast<uint8_t>(btn_num & 0xFF);
  q.e.click_count = 1;
  q.e.state = down ? 1u : 0u;
  carplay_hid_enqueue_locked(slot_idx, slot.notify_port_id, &q, sizeof q);
}

// Caller holds hs->carplay_hid_lock.
void carplay_emit_scroll_locked(int slot_idx, shm::HostState::CarPlayHidSlot& slot,
                                int32_t dx, int32_t dy, int32_t dz, uint64_t ts) {
  if (slot_idx < 0 || slot_idx >= static_cast<int>(shm::HostState::kMaxCarPlayHidSlots)) return;
  if (dx == 0 && dy == 0 && dz == 0) return;
  int node_idx = g_carplay_hid_nodes[slot_idx];
  if (node_idx < 0) return;
  struct {
    HidEventHeader h;
    HidScrollEventData e;
  } __attribute__((packed)) q{};
  q.h.timestamp = ts ? ts : mach_time_now();
  uint64_t reg_id = slot.registry_id.load(std::memory_order_relaxed);
  q.h.sender = reg_id ? reg_id : g_nodes[node_idx].id;
  q.h.options = 0;
  q.h.event_count = 1;
  q.e.size = sizeof q.e;
  q.e.type = 6;  // kIOHIDEventTypeScroll
  q.e.options = 0;
  q.e.x = dx * 65536;  // IOFixed 16.16
  q.e.y = dy * 65536;
  q.e.z = dz * 65536;
  carplay_hid_enqueue_locked(slot_idx, slot.notify_port_id, &q, sizeof q);
}

// Maps 4-way or 8-way HID HatSwitch (0x01:0x39) angle index [0..7] to D-Pad bitmask
// (bit0=Up 0x90, bit1=Down 0x91, bit2=Right 0x92, bit3=Left 0x93), matching XNU IOHIDEventDriver.
uint32_t hatswitch_to_dpad_mask(int32_t val, int32_t lmin, int32_t lmax) {
  if (val < lmin || val > lmax) return 0;  // Null state (centered)
  int32_t span = lmax - lmin + 1;
  int32_t dir = val - lmin;
  if (span == 4) dir *= 2;  // Normalize 4-way [0..3] -> 8-way [0,2,4,6]
  else if (span != 8) return 0;
  switch (dir) {
    case 0: return 0x1u;         // Up
    case 1: return 0x1u | 0x4u;  // Up + Right
    case 2: return 0x4u;         // Right
    case 3: return 0x2u | 0x4u;  // Down + Right
    case 4: return 0x2u;         // Down
    case 5: return 0x2u | 0x8u;  // Down + Left
    case 6: return 0x8u;         // Left
    case 7: return 0x1u | 0x8u;  // Up + Left
    default: return 0;
  }
}

// 1:1 XNU IOHIDEventDriver::handleReport implementation. Caller holds hs->carplay_hid_lock.
void carplay_handle_report_locked(int slot_idx, shm::HostState::CarPlayHidSlot& slot,
                                  const uint8_t* report, size_t len, uint64_t ts) {
  if (slot_idx < 0 || slot_idx >= static_cast<int>(shm::HostState::kMaxCarPlayHidSlots) || !len) return;
  if (carplay_trace_enabled()) {
    char peer[32];
    snprintf(peer, sizeof(peer), "hid_slot_%d", slot_idx);
    carplay_fsm_advance(kCpStreaming, g_exe_path, "CARPLAY_HID:handleReport");
    carplay_trace_payload("CARPLAY_HID", "IOHIDUserDevice.handleReport", g_exe_path, peer, report, len);
  }
  int node_idx = g_carplay_hid_nodes[slot_idx];
  if (node_idx < 0) return;

  const uint8_t pkt_rid = slot.uses_report_ids ? report[0] : 0;
  const uint64_t now = mach_time_now();
  constexpr uint64_t rate = commpage::kFrequency;
  const uint64_t ts_diff = (ts > now) ? (ts - now) : (now - ts);
  const uint64_t stamp = (ts != 0 && ts_diff <= rate * 2) ? ts : now;

  // 1. Digitizer transducers (IOHIDEventDriver::dispatchDigitizerEventWithTransducerStates)
  if (slot.has_digitizer && slot.transducer_count > 0) {
    enum : uint32_t { kRange = 1u, kTouch = 2u, kPosition = 4u };
    constexpr uint32_t kOptRange = 1u << 16, kOptTouch = 1u << 17, kOptDisplayIntegrated = 1u << 19;
    constexpr uint32_t kDigitizer = 11u, kHand = 3u;

    uint32_t max_tr = slot.transducer_count;
    if (max_tr > shm::HostState::kMaxHidTransducers) max_tr = shm::HostState::kMaxHidTransducers;

    uint32_t active_limit = max_tr;
    if (slot.contact_count.valid && (!slot.uses_report_ids || slot.contact_count.report_id == pkt_rid)) {
      uint32_t cc = 0;
      if (read_hid_bit_field_u32(report, len, slot.contact_count, &cc) && cc > 0 && cc < max_tr) {
        active_limit = cc;
      }
    }

    uint32_t tr_change[shm::HostState::kMaxHidTransducers]{};
    bool tr_emit[shm::HostState::kMaxHidTransducers]{};
    uint32_t hand_change = 0;
    float lead_x = 0.0f, lead_y = 0.0f;
    bool have_lead = false;
    bool any_down = false;
    bool any_in_range = false;
    bool any_event = false;

    for (uint32_t k = 0; k < max_tr; ++k) {
      const auto& lay = slot.transducers[k];
      auto& st = slot.transducer_state[k];

      if (slot.uses_report_ids && lay.report_id != pkt_rid) {
        if (st.down || st.in_range) {
          tr_emit[k] = true;
          any_down |= st.down;
          any_in_range |= st.in_range;
          if (!have_lead) { lead_x = st.x; lead_y = st.y; have_lead = true; }
        }
        continue;
      }

      bool valid_sample = true;
      if (lay.valid.valid) {
        uint32_t vbit = 1;
        if (read_hid_bit_field_u32(report, len, lay.valid, &vbit)) valid_sample = (vbit != 0);
      }

      bool down = false;
      bool in_rng = false;
      if (k < active_limit && valid_sample) {
        uint32_t tbit = 0;
        if (lay.touch.valid && read_hid_bit_field_u32(report, len, lay.touch, &tbit)) {
          down = (tbit != 0);
        }
        uint32_t rbit = 0;
        if (lay.in_range.valid && read_hid_bit_field_u32(report, len, lay.in_range, &rbit)) {
          in_rng = (rbit != 0);
          if (!lay.touch.valid) down = in_rng;
        } else {
          in_rng = down;
        }
      }

      uint32_t cid = st.identity ? st.identity : (k + 2);
      if (lay.id.valid) {
        uint32_t raw_id = 0;
        if (read_hid_bit_field_u32(report, len, lay.id, &raw_id)) {
          // Preserve distinct non-zero IOHID identity across contacts (hand collection owns 0/1).
          cid = (raw_id < 64) ? (raw_id + 2) : raw_id;
        }
      }

      float nx = st.x, ny = st.y, nz = st.z, np = down ? 1.0f : 0.0f;
      if (down || in_rng) {
        (void)read_hid_bit_field_norm(report, len, lay.x, &nx);
        (void)read_hid_bit_field_norm(report, len, lay.y, &ny);
        (void)read_hid_bit_field_norm(report, len, lay.z, &nz);
        if (lay.pressure.valid) (void)read_hid_bit_field_norm(report, len, lay.pressure, &np);
      }

      if (!down && !in_rng && !st.down && !st.in_range) continue;

      uint32_t chg = 0;
      if (in_rng != st.in_range) chg |= kRange;
      if (down != st.down) chg |= kTouch;
      if ((down || in_rng) && !chg && (nx != st.x || ny != st.y || nz != st.z)) chg |= kPosition;

      st.down = down;
      st.in_range = in_rng;
      st.identity = cid;
      st.pressure = np;
      if (down || in_rng) {
        st.x = nx;
        st.y = ny;
        st.z = nz;
      }
      any_down |= down;
      any_in_range |= in_rng;
      tr_emit[k] = true;
      tr_change[k] = chg;
      hand_change |= chg;
      if (chg) any_event = true;
      if (!have_lead) {
        lead_x = st.x;
        lead_y = st.y;
        have_lead = true;
      }
    }

    if (any_event) {
      struct Element {
        HidEventHeader h;
        HidDigitizerEventData e;
      } __attribute__((packed));
      Element q[1 + shm::HostState::kMaxHidTransducers]{};
      HidEventHeader head{};
      head.timestamp = stamp;
      uint64_t reg_id = slot.registry_id.load(std::memory_order_relaxed);
      head.sender = reg_id ? reg_id : g_nodes[node_idx].id;
      head.options = kHidOptAbsolute |
                     (any_in_range ? kOptRange : 0) |
                     (any_down ? kOptTouch : 0);

      HidDigitizerEventData hand{};
      hand.size = sizeof hand;
      hand.type = kDigitizer;
      hand.options = head.options | (slot.display_integrated ? kOptDisplayIntegrated : 0);
      hand.x = lead_x;
      hand.y = lead_y;
      hand.transducer_type = kHand;
      hand.event_mask = hand_change;

      uint32_t n = 1;
      for (uint32_t k = 0; k < max_tr; ++k) {
        if (!tr_emit[k]) continue;
        const auto& lay = slot.transducers[k];
        const auto& st = slot.transducer_state[k];
        HidDigitizerEventData e{};
        e.size = sizeof e;
        e.type = kDigitizer;
        e.options = kHidOptAbsolute |
                    (st.in_range ? kOptRange : 0) |
                    (st.down ? kOptTouch : 0);
        e.depth = 1;
        e.x = st.x;
        e.y = st.y;
        e.z = st.z;
        e.tip_pressure = st.pressure;
        e.transducer_index = (st.identity >= 2) ? (st.identity - 1) : (k + 1);
        e.transducer_type = lay.transducer_type ? lay.transducer_type : 2u;
        e.identity = st.identity ? st.identity : (k + 2);
        e.event_mask = tr_change[k];
        e.orientation_type = 2;
        e.quality = e.density = e.irregularity = 1.0;
        e.major_radius = e.minor_radius = 5.0;
        hand.child_event_mask |= e.event_mask;
        q[n].h = head;
        q[n].h.options = e.options;
        q[n++].e = e;
      }
      q[0].h = head;
      q[0].e = hand;
      for (uint32_t k = 0; k < n; ++k) q[k].h.event_count = n;
      static uint32_t touch_log_cnt = 0;
      if (touch_log_cnt < 6) {
        ++touch_log_cnt;
        logf("IOHIDEventDriver digitizer #%u: slot=%d sender=0x%llx port=%u down=%d x=%.3f y=%.3f n=%u",
             touch_log_cnt, slot_idx, static_cast<unsigned long long>(head.sender),
             slot.notify_port_id, any_down ? 1 : 0, lead_x, lead_y, n);
      }
      carplay_hid_enqueue_locked(slot_idx, slot.notify_port_id, q,
                                 n * static_cast<uint32_t>(sizeof(Element)));
    }
  }

  // 2. Non-digitizer elements (Scroll / Rotary Dial / Wheel / Button / Keyboard / Consumer / Telephony / HatSwitch)
  int32_t scroll_dx = 0, scroll_dy = 0, scroll_dz = 0;
  for (uint32_t i = 0; i < slot.element_count; ++i) {
    auto& el = slot.elements[i];
    if (slot.uses_report_ids && el.report_id != pkt_rid) continue;
    if (!el.bit_size || (static_cast<size_t>(el.bit_off + el.bit_size + 7) >> 3) > len) continue;

    const bool is_array = (el.flags & shm::HostState::kHidElemArray) != 0;
    const bool is_rel = (el.flags & shm::HostState::kHidElemRelative) != 0;
    const bool is_signed = (el.flags & shm::HostState::kHidElemSigned) != 0;

    if (is_rel) {
      int32_t delta = extract_bits_s32(report, len, el.bit_off, el.bit_size, is_signed);
      if (delta == 0) continue;
      if (el.usage_page == 0x01 && (el.usage == 0x38 || el.usage == 0x37)) {
        // Wheel (0x38) / Dial (0x37) -> vertical scroll (IOHIDEventDriver::processScroll)
        scroll_dy += delta;
      } else if (el.usage_page == 0x0C && el.usage == 0x0238) {
        // AC Pan (0x0238) -> horizontal scroll
        scroll_dx += delta;
      } else if (el.usage_page == 0x01 && (el.usage == 0x30 || el.usage == 0x31) &&
                 slot.primary_page == 0x01 && slot.primary_usage == 0x08) {
        // Multi-Axis Controller (0x01:0x08) relative X/Y nudge -> D-Pad step tap
        uint16_t dpad_u = (el.usage == 0x30) ? (delta > 0 ? 0x0092 : 0x0093)
                                             : (delta > 0 ? 0x0091 : 0x0090);
        carplay_emit_key_locked(slot_idx, slot, 0x01, dpad_u, true, stamp);
        carplay_emit_key_locked(slot_idx, slot, 0x01, dpad_u, false, stamp);
      }
      continue;
    }

    // HatSwitch (0x01:0x39)
    if (!is_array && el.usage_page == 0x01 && el.usage == 0x0039) {
      int32_t raw = extract_bits_s32(report, len, el.bit_off, el.bit_size, is_signed);
      uint32_t mask = hatswitch_to_dpad_mask(raw, el.logical_min, el.logical_max);
      uint32_t prev = el.has_prev ? el.last_val : 0u;
      if (mask != prev) {
        static constexpr uint16_t kDpadUsages[4] = {0x0090, 0x0091, 0x0092, 0x0093};
        for (int b = 0; b < 4; ++b) {
          bool was_on = ((prev >> b) & 1u) != 0;
          bool now_on = ((mask >> b) & 1u) != 0;
          if (was_on != now_on) {
            carplay_emit_key_locked(slot_idx, slot, 0x01, kDpadUsages[b], now_on, stamp);
          }
        }
        el.last_val = mask;
        el.has_prev = true;
      }
      continue;
    }

    uint32_t val = extract_bits_u32(report, len, el.bit_off, el.bit_size);
    if (el.has_prev && val == el.last_val) continue;

    if (!is_array) {
      bool was_down = el.has_prev && (el.last_val != 0);
      bool now_down = (val != 0);
      el.last_val = val;
      el.has_prev = true;
      if (was_down == now_down) continue;
      if (el.usage_page == 0x09) {
        carplay_emit_button_locked(slot_idx, slot, el.usage, now_down, stamp);
        // On Multi-Axis Controller (0x01:0x08 CarPlay rotary knob), Button 1 is also Consumer Menu Pick (0x0C:0x41)
        if (slot.primary_page == 0x01 && slot.primary_usage == 0x08 && el.usage == 1) {
          carplay_emit_key_locked(slot_idx, slot, 0x0C, 0x0041, now_down, stamp);
        }
      } else {
        carplay_emit_key_locked(slot_idx, slot, el.usage_page, el.usage, now_down, stamp);
      }
    } else {
      auto resolve_array_usage = [&](uint32_t raw_v) -> uint16_t {
        int32_t sv = (is_signed && el.bit_size > 0 && el.bit_size < 32 &&
                      (raw_v & (1u << (el.bit_size - 1))))
                         ? static_cast<int32_t>(raw_v | (~0u << el.bit_size))
                         : static_cast<int32_t>(raw_v);
        if (el.logical_max >= el.logical_min && (sv < el.logical_min || sv > el.logical_max))
          return 0;
        uint32_t idx = static_cast<uint32_t>(sv - el.logical_min);
        uint32_t u = static_cast<uint32_t>(el.usage) + idx;
        if (u == 0 || (el.usage_max >= el.usage && u > el.usage_max)) return 0;
        return static_cast<uint16_t>(u);
      };
      uint16_t old_u = el.has_prev ? resolve_array_usage(el.last_val) : 0;
      uint16_t new_u = resolve_array_usage(val);
      el.last_val = val;
      el.has_prev = true;
      if (old_u != new_u) {
        if (old_u) {
          if (el.usage_page == 0x09) carplay_emit_button_locked(slot_idx, slot, old_u, false, stamp);
          else carplay_emit_key_locked(slot_idx, slot, el.usage_page, old_u, false, stamp);
        }
        if (new_u) {
          if (el.usage_page == 0x09) carplay_emit_button_locked(slot_idx, slot, new_u, true, stamp);
          else carplay_emit_key_locked(slot_idx, slot, el.usage_page, new_u, true, stamp);
        }
      }
    }
  }

  if (scroll_dx != 0 || scroll_dy != 0 || scroll_dz != 0) {
    carplay_emit_scroll_locked(slot_idx, slot, scroll_dx, scroll_dy, scroll_dz, stamp);
  }
}

void carplay_release_slot_inputs_locked(int slot_idx, shm::HostState::CarPlayHidSlot& slot) {
  int node_idx = (slot_idx >= 0 && slot_idx < static_cast<int>(shm::HostState::kMaxCarPlayHidSlots))
                     ? g_carplay_hid_nodes[slot_idx]
                     : -1;
  uint64_t stamp = mach_time_now();

  // Release any active digitizer contacts cleanly.
  if (node_idx >= 0 && slot.has_digitizer) {
    enum : uint32_t { kRange = 1u, kTouch = 2u };
    constexpr uint32_t kOptDisplayIntegrated = 1u << 19;
    constexpr uint32_t kDigitizer = 11u, kHand = 3u;
    struct Element {
      HidEventHeader h;
      HidDigitizerEventData e;
    } __attribute__((packed));
    Element q[1 + shm::HostState::kMaxHidTransducers]{};
    uint32_t n = 1;
    uint32_t hand_mask = 0;
    float lx = 0.0f, ly = 0.0f;
    bool have_lead = false;
    HidEventHeader head{};
    head.timestamp = stamp;
    uint64_t reg_id = slot.registry_id.load(std::memory_order_relaxed);
    head.sender = reg_id ? reg_id : g_nodes[node_idx].id;
    head.options = kHidOptAbsolute;

    for (uint32_t k = 0; k < slot.transducer_count && k < shm::HostState::kMaxHidTransducers; ++k) {
      auto& st = slot.transducer_state[k];
      if (!st.down && !st.in_range) continue;
      uint32_t chg = (st.in_range ? kRange : 0u) | (st.down ? kTouch : 0u);
      hand_mask |= chg;
      if (!have_lead) { lx = st.x; ly = st.y; have_lead = true; }
      HidDigitizerEventData e{};
      e.size = sizeof e;
      e.type = kDigitizer;
      e.options = kHidOptAbsolute;
      e.depth = 1;
      e.x = st.x;
      e.y = st.y;
      e.z = st.z;
      e.transducer_index = (st.identity >= 2) ? (st.identity - 1) : (k + 1);
      e.transducer_type = slot.transducers[k].transducer_type ? slot.transducers[k].transducer_type : 2u;
      e.identity = st.identity ? st.identity : (k + 2);
      e.event_mask = chg;
      e.orientation_type = 2;
      e.quality = e.density = e.irregularity = 1.0;
      e.major_radius = e.minor_radius = 5.0;
      q[n].h = head;
      q[n++].e = e;
      st = {};
    }
    if (n > 1) {
      HidDigitizerEventData hand{};
      hand.size = sizeof hand;
      hand.type = kDigitizer;
      hand.options = kHidOptAbsolute | (slot.display_integrated ? kOptDisplayIntegrated : 0);
      hand.x = lx;
      hand.y = ly;
      hand.transducer_type = kHand;
      hand.event_mask = hand_mask;
      hand.child_event_mask = hand_mask;
      q[0].h = head;
      q[0].e = hand;
      for (uint32_t k = 0; k < n; ++k) q[k].h.event_count = n;
      carplay_hid_enqueue_locked(slot_idx, slot.notify_port_id, q,
                                 n * static_cast<uint32_t>(sizeof(Element)));
    }
  }

  // Release any held buttons / keys / hat-switch directions cleanly.
  for (uint32_t i = 0; i < slot.element_count && i < shm::HostState::kMaxHidElements; ++i) {
    auto& el = slot.elements[i];
    if (!el.has_prev) continue;
    const bool is_array = (el.flags & shm::HostState::kHidElemArray) != 0;
    const bool is_rel = (el.flags & shm::HostState::kHidElemRelative) != 0;
    if (!is_rel) {
      if (!is_array && el.usage_page == 0x01 && el.usage == 0x0039) {
        static constexpr uint16_t kDpadUsages[4] = {0x0090, 0x0091, 0x0092, 0x0093};
        for (int b = 0; b < 4; ++b) {
          if ((el.last_val >> b) & 1u) {
            carplay_emit_key_locked(slot_idx, slot, 0x01, kDpadUsages[b], false, stamp);
          }
        }
      } else if (!is_array && el.last_val != 0) {
        if (el.usage_page == 0x09) {
          carplay_emit_button_locked(slot_idx, slot, el.usage, false, stamp);
          if (slot.primary_page == 0x01 && slot.primary_usage == 0x08 && el.usage == 1) {
            carplay_emit_key_locked(slot_idx, slot, 0x0C, 0x0041, false, stamp);
          }
        } else {
          carplay_emit_key_locked(slot_idx, slot, el.usage_page, el.usage, false, stamp);
        }
      } else if (is_array) {
        const bool is_signed = (el.flags & shm::HostState::kHidElemSigned) != 0;
        int32_t sv = (is_signed && el.bit_size > 0 && el.bit_size < 32 &&
                      (el.last_val & (1u << (el.bit_size - 1))))
                         ? static_cast<int32_t>(el.last_val | (~0u << el.bit_size))
                         : static_cast<int32_t>(el.last_val);
        if (sv >= el.logical_min && (el.logical_max < el.logical_min || sv <= el.logical_max)) {
          uint32_t u = static_cast<uint32_t>(el.usage) + static_cast<uint32_t>(sv - el.logical_min);
          if (u != 0 && (el.usage_max < el.usage || u <= el.usage_max)) {
            if (el.usage_page == 0x09) carplay_emit_button_locked(slot_idx, slot, static_cast<uint16_t>(u), false, stamp);
            else carplay_emit_key_locked(slot_idx, slot, el.usage_page, static_cast<uint16_t>(u), false, stamp);
          }
        }
      }
    }
    el.last_val = 0;
    el.has_prev = false;
  }
  slot.button_mask = 0;
}

void carplay_notify_hid_match_subs(shm::HostState* hs, int slot_idx) {
  struct PendingWake {
    uint32_t wake_port_id;
    uint32_t iter_port_id;
    uint64_t ref[8];
  };
  PendingWake wakes[shm::HostState::kMaxHidMatchSubs]{};
  uint32_t nw = 0;
  {
    shm::Hold h(hs->carplay_hid_lock);
    for (uint32_t i = 0; i < hs->hid_match_sub_count && i < shm::HostState::kMaxHidMatchSubs; ++i) {
      auto& sub = hs->hid_match_subs[i];
      if (!sub.wake_port_id || !sub.iter_port_id) continue;
      sub.pending_mask.fetch_or(1u << slot_idx, std::memory_order_release);
      wakes[nw].wake_port_id = sub.wake_port_id;
      wakes[nw].iter_port_id = sub.iter_port_id;
      memcpy(wakes[nw].ref, sub.ref, sizeof sub.ref);
      ++nw;
    }
  }
  static uint32_t match_log_cnt = 0;
  if (match_log_cnt < 8) {
    ++match_log_cnt;
    logf("CarPlay HID match notify: slot=%d subs=%u", slot_idx, nw);
  }
  for (uint32_t i = 0; i < nw; ++i) {
    // OSNotificationHeader64 (96 bytes total): mach_msg_header_t (24B, msgh_id=53) +
    // size (4B = 0) + type (4B = 0x64 kIOServicePublishNotificationType) + reference[8] (64B).
    // reply_port_id carries a SEND right to the notification io_iterator_t in msgh_remote_port.
    uint8_t msg[96]{};
    uint32_t bits = 19, msize = 96, msgid = 53, csize = 0, ntype = 0x64;
    memcpy(msg + 0, &bits, 4);
    memcpy(msg + 4, &msize, 4);
    memcpy(msg + 20, &msgid, 4);
    memcpy(msg + 24, &csize, 4);
    memcpy(msg + 28, &ntype, 4);
    memcpy(msg + 32, wakes[i].ref, 64);
    ipc::kernel_send_port_id(wakes[i].wake_port_id, msg, sizeof msg, wakes[i].iter_port_id);
  }
}

void carplay_notify_interest(shm::HostState* hs, int slot_idx, uint32_t mtype) {
  if (!hs || slot_idx < 0) return;
  shm::HostState::CarPlayInterestSub list[shm::HostState::kMaxCarPlayInterestSubs]{};
  uint32_t n = 0;
  {
    shm::Hold h(hs->carplay_hid_lock);
    uint32_t cnt = hs->carplay_interest_count;
    if (cnt > shm::HostState::kMaxCarPlayInterestSubs) cnt = shm::HostState::kMaxCarPlayInterestSubs;
    for (uint32_t i = 0; i < cnt; ++i) {
      if (hs->carplay_interest[i].port_id && hs->carplay_interest[i].slot_idx == slot_idx) {
        list[n++] = hs->carplay_interest[i];
      }
    }
  }
  for (uint32_t i = 0; i < n; ++i) {
    uint8_t msg[108]{};
    uint32_t bits = 19, msize = 108, msgid = 53, csize = 12, ntype = 160;
    memcpy(msg + 0, &bits, 4);
    memcpy(msg + 4, &msize, 4);
    memcpy(msg + 20, &msgid, 4);
    memcpy(msg + 24, &csize, 4);
    memcpy(msg + 28, &ntype, 4);
    memcpy(msg + 32, list[i].ref, 64);
    memcpy(msg + 96, &mtype, 4);
    ipc::kernel_send_port_id(list[i].port_id, msg, sizeof msg);
  }
}

void store_carplay_raw_props_locked(shm::HostState::CarPlayHidSlot& dst, const Value& merged) {
  std::vector<uint8_t> bin = serialize(merged);
  if (bin.size() > shm::HostState::kMaxHidRawProps) {
    Value trimmed;
    trimmed.t = Value::kDict;
    for (const auto& kv : merged.dict) {
      if (kv.first == "ReportDescriptor") continue;
      trimmed.dict.push_back(kv);
    }
    bin = serialize(trimmed);
  }
  if (!bin.empty() && bin.size() <= shm::HostState::kMaxHidRawProps) {
    dst.raw_props_len = static_cast<uint32_t>(bin.size());
    memcpy(dst.raw_props, bin.data(), bin.size());
  }
}

void carplay_apply_props_dict(shm::HostState* hs, int slot_idx, const Value& props) {
  if (!hs || slot_idx < 0 || slot_idx >= static_cast<int>(shm::HostState::kMaxCarPlayHidSlots) ||
      props.t != Value::kDict) return;
  {
    shm::Hold sh(hs->carplay_hid_lock);
    auto& dst = hs->carplay_hid[slot_idx];
    Value merged;
    merged.t = Value::kDict;
    if (dst.raw_props_len > 0 && dst.raw_props_len <= shm::HostState::kMaxHidRawProps) {
      Value prev;
      if (parse_matching(std::string(reinterpret_cast<const char*>(dst.raw_props), dst.raw_props_len), &prev) &&
          prev.t == Value::kDict) {
        merged = std::move(prev);
      }
    }
    for (const auto& kv : props.dict) {
      set_or_replace_prop(&merged, kv.first.c_str(), kv.second);
    }
    store_carplay_raw_props_locked(dst, merged);

    const Value* du = props.get("DisplayUUID");
    if (!du) du = props.get("displayUUID");
    if (du && du->t == Value::kString && !du->s.empty())
      snprintf(dst.display_uuid, sizeof dst.display_uuid, "%s", du->s.c_str());
    if (const Value* pr = props.get("Product"); pr && pr->t == Value::kString && !pr->s.empty())
      snprintf(dst.product, sizeof dst.product, "%s", pr->s.c_str());
    if (const Value* di = props.get("DisplayIntegrated"); di && di->t == Value::kBool)
      dst.display_integrated = di->b;
  }
  carplay_notify_interest(hs, slot_idx, 0xe0000130u /* kIOMessageServicePropertyChange */);
}

void input_from_host(const hostlink::Input& in) {
  if (in.kind == hostlink::Input::kNetwork) {
    idroid::trap::set_host_network(in.a != 0, in.b, in.c);
    return;
  }
  if (in.kind == hostlink::Input::kBattery) {
    uint32_t lvl = in.a > 100 ? 100 : in.a;
    bool notify_change = false;
    if (auto* hs = shm::host_state()) {
      uint32_t prev_lvl = hs->battery_level.exchange(lvl, std::memory_order_relaxed);
      uint32_t prev_fl = hs->battery_flags.exchange(in.b, std::memory_order_relaxed);
      if (in.c > 0) hs->battery_voltage_mv.store(in.c, std::memory_order_relaxed);
      hs->battery_temp_c100.store(static_cast<int32_t>(in.d), std::memory_order_relaxed);
      uint32_t prev_seen = hs->battery_seen.exchange(1u, std::memory_order_relaxed);
      notify_change = (prev_seen == 0 || prev_lvl != lvl || prev_fl != in.b);
      if (notify_change) {
        shm::HostState::BatteryInterest list[shm::HostState::kMaxBatteryInterest];
        uint32_t n = 0;
        {
          shm::Hold h(hs->battery_interest_lock);
          n = hs->battery_interest_count;
          if (n > shm::HostState::kMaxBatteryInterest) n = shm::HostState::kMaxBatteryInterest;
          for (uint32_t i = 0; i < n; ++i) list[i] = hs->battery_interest[i];
        }
        // OSNotificationHeader64 + IOServiceInterestContent64 (pack(4)): 24 + 72 + 12 = 108 bytes.
        for (uint32_t i = 0; i < n; ++i) {
          if (!list[i].port_id) continue;
          uint8_t msg[108]{};
          uint32_t bits = 19;      // MACH_MSG_TYPE_COPY_SEND
          uint32_t msize = 108;
          uint32_t msgid = 53;     // kOSNotificationMessageID
          uint32_t csize = 12;     // sizeof(IOServiceInterestContent64)
          uint32_t ntype = 160;    // kIOServiceMessageNotificationType
          uint32_t mtype = 0xe0000130u;  // kIOMessageServicePropertyChange
          memcpy(msg + 0, &bits, 4);
          memcpy(msg + 4, &msize, 4);
          memcpy(msg + 20, &msgid, 4);
          memcpy(msg + 24, &csize, 4);
          memcpy(msg + 28, &ntype, 4);
          memcpy(msg + 32, list[i].ref, 64);
          memcpy(msg + 96, &mtype, 4);
          ipc::kernel_send_port_id(list[i].port_id, msg, sizeof msg);
        }
      }
    }
    g_battery.level.store(lvl, std::memory_order_relaxed);
    g_battery.flags.store(in.b, std::memory_order_relaxed);
    if (in.c > 0) g_battery.voltage_mv.store(in.c, std::memory_order_relaxed);
    g_battery.temp_c100.store(static_cast<int32_t>(in.d), std::memory_order_relaxed);
    return;
  }
  if ((in.kind == hostlink::Input::kSensor || in.kind == hostlink::Input::kProximity) &&
      !g_has_motion_clients.load(std::memory_order_acquire)) {
    return;
  }
  std::lock_guard<std::mutex> hold(g_hid_lock);
  if (in.kind == hostlink::Input::kTouch || in.kind == hostlink::Input::kDisconnected) {
    HidService* d = hid_service_for_page(kUsagePageDigitizer);
    if (!d) return;
    if (in.kind == hostlink::Input::kDisconnected) {
      for (uint32_t i = 0; i < 5; ++i) {
        auto& f = g_fingers[i];
        if (f.down && f.source == in.source) touch_from_host(*d, i, 3, f.x, f.y, 0);
      }
      return;
    }
    if (in.a >= 5) return;
    auto& f = g_fingers[in.a];
    if (in.b == 0) {
      if (f.down) touch_from_host(*d, in.a, 3, f.x, f.y, in.time_ns);
      f.source = in.source;
    } else if (f.source != in.source) return;
    touch_from_host(*d, in.a, in.b, in.x, in.y, in.time_ns);
  } else if (in.kind == hostlink::Input::kKey) {
    if (HidService* d = hid_service_for_page(kUsagePageConsumer)) key_from_host(*d, in.a >> 16, in.a & 0xffff, in.b != 0);
  } else if (in.kind == hostlink::Input::kSensor) {
    uint32_t usage = 0, event_type = 0;
    if (in.a == 1) { usage = kUsageAccel; event_type = 13; }        // kIOHIDEventTypeAccelerometer
    else if (in.a == 2) { usage = kUsageGyro; event_type = 20; }    // kIOHIDEventTypeGyro
    else if (in.a == 3) { usage = kUsageCompass; event_type = 21; } // kIOHIDEventTypeCompass
    if (usage) {
      if (HidService* d = hid_service_for(kUsagePageVendor, usage)) motion_from_host(*d, event_type, in.x, in.y, in.z);
    }
  } else if (in.kind == hostlink::Input::kProximity) {
    if (HidService* d = hid_service_for(kUsagePageVendor, kUsageProximity)) proximity_from_host(*d, in.a != 0);
  }
}

// User clients: services that accept io_connect_method without doing anything need a
// class name here; the rest answer kIOReturnUnsupported.
// Accepting clients answer success with zeroed outputs of the sizes asked for.
bool accepting(const std::string& cls) {
  return cls == "AppleMobileFileIntegrity" || cls == "IOKitDiagnostics" || cls == "AppleSEPManager" ||
         cls == "AppleKeyStore" || cls == "IOPMrootDomain" || cls == "AppleSmartBattery" ||
         cls == "IOMobileFramebufferShim" || cls == "IONetworkStack" || cls == "IONetworkStackUserClient";
}

// The layout properties of an IOSurface creation dictionary.
uint64_t num_of(const Value& d, const char* key) {
  const Value* v = d.get(key);
  return v && v->t == Value::kNumber ? v->integer() : 0;
}

bool surface_props(const std::string& ser, iosurface::Props* p) {
  Value d;
  if (!parse_matching(ser, &d) || d.t != Value::kDict) return false;
  *p = {};
  p->width = num_of(d, "IOSurfaceWidth");
  p->height = num_of(d, "IOSurfaceHeight");
  p->bytes_per_row = num_of(d, "IOSurfaceBytesPerRow");
  p->alloc_size = num_of(d, "IOSurfaceAllocSize");
  p->pixel_format = static_cast<uint32_t>(num_of(d, "IOSurfacePixelFormat"));
  p->cache_mode = static_cast<uint32_t>(num_of(d, "IOSurfaceCacheMode"));
  p->bytes_per_element = static_cast<uint16_t>(num_of(d, "IOSurfaceBytesPerElement"));
  p->element_width = static_cast<uint8_t>(num_of(d, "IOSurfaceElementWidth"));
  p->element_height = static_cast<uint8_t>(num_of(d, "IOSurfaceElementHeight"));
  if (const Value* planes = d.get("IOSurfacePlaneInfo"); planes && planes->t == Value::kArray) {
    for (const Value& pl : planes->arr) {
      if (p->plane_count >= 4 || pl.t != Value::kDict) break;
      iosurface::Plane& o = p->planes[p->plane_count++];
      o.width = num_of(pl, "IOSurfacePlaneWidth");
      o.height = num_of(pl, "IOSurfacePlaneHeight");
      o.offset = num_of(pl, "IOSurfacePlaneOffset");
      o.bytes_per_row = num_of(pl, "IOSurfacePlaneBytesPerRow");
      o.size = num_of(pl, "IOSurfacePlaneSize");
      o.bytes_per_element = static_cast<uint16_t>(num_of(pl, "IOSurfacePlaneBytesPerElement"));
      o.element_width = static_cast<uint8_t>(num_of(pl, "IOSurfacePlaneElementWidth"));
      o.element_height = static_cast<uint8_t>(num_of(pl, "IOSurfacePlaneElementHeight"));
    }
  }
  return true;
}

}  // namespace

bool disk_node(const char* name, bool* raw, uint32_t* rdev) {
  *raw = name[0] == 'r';
  if (*raw) ++name;
  if (strncmp(name, "disk", 4) != 0) return false;
  load();
  for (const Node& n : g_nodes) {
    // The media object: the node with the device number (drivers above it repeat the name).
    const Value* bsd = n.props.get("BSD Name");
    const Value* major = n.props.get("BSD Major");
    const Value* minor = n.props.get("BSD Minor");
    if (!bsd || bsd->s != name || !major || !minor) continue;
    *rdev = static_cast<uint32_t>(major->num << 24 | minor->num);
    return true;
  }
  return false;
}

uint64_t user_client_trap(const uint64_t* a) {
  load();
  uint64_t data = 0;
  if (ipc::kobject_of(static_cast<uint32_t>(a[0]), &data) != Kobj::kIoConnect || data >= g_conns.size())
    return static_cast<uint32_t>(kIOReturnBadArgument);
  const std::string& cls = g_nodes[g_conns[data].node].cls;
  if (cls == "IOSurfaceRoot") return iosurface::trap(static_cast<uint32_t>(a[1]), a + 2);
  ILOG(kMissing, "IOConnectTrap %s index %llu", cls.c_str(), (unsigned long long)a[1]);
  return static_cast<uint32_t>(kIOReturnUnsupported);
}

bool serve(Kobj kind, const Request& rq, ReplySpec& out) {
  load();
  Reader rd(rq);
  int node = kind == Kobj::kIoObject ? static_cast<int>(rq.kobj_data) : -1;
  if (node >= static_cast<int>(g_nodes.size())) node = -1;
  auto need_node = [&]() {
    if (node < 0) { out.ret = kIOReturnBadArgument; return false; }
    return true;
  };
  switch (rq.id) {
    case 2877: {  // io_server_version
      out.u64(0x0000000013480000ull);
      return true;
    }
    case 2800: {  // io_object_get_class
      if (kind == Kobj::kIoIterator) { out.cstr("IOUserIterator", 15); return true; }
      if (kind == Kobj::kIoConnect) { out.cstr("IOUserClient", 13); return true; }
      if (!need_node()) return true;
      const std::string& c = g_nodes[node].cls;
      out.cstr(c.c_str(), c.size() + 1);
      return true;
    }
    case 2801: {  // io_object_conforms_to
      std::string cls = rd.cstr();
      out.u32(node >= 0 && conforms(g_nodes[node], cls) ? 1 : 0);
      return true;
    }
    case 2860: {  // io_object_get_superclass(main, obj_name)
      std::string cls = rd.cstr();
      std::string sup;
      for (const auto& nd : g_nodes)
        for (size_t k = 0; k + 1 < nd.chain.size(); ++k)
          if (nd.chain[k] == cls) { sup = nd.chain[k + 1]; break; }
      if (sup.empty()) { out.ret = kIOReturnNotFound; return true; }
      out.cstr(sup.c_str(), sup.size() + 1);
      return true;
    }
    case 2802: {  // io_iterator_next
      int item = -1;
      if (kind == Kobj::kIoIterator && rq.kobj_data < g_iters.size()) {
        Iterator& it = g_iters[rq.kobj_data];
        if (it.pos < it.items.size()) {
          item = it.items[it.pos++];
        } else if (it.hid_sub_idx >= 0) {
          if (auto* hs = shm::host_state()) {
            auto& sub = hs->hid_match_subs[it.hid_sub_idx];
            if (sub.owner_pid == getpid()) {
              uint32_t mask = sub.pending_mask.load(std::memory_order_acquire);
              while (mask) {
                int slot_idx = __builtin_ctz(mask);
                uint32_t bit = 1u << slot_idx;
                if (sub.pending_mask.compare_exchange_weak(mask, mask & ~bit, std::memory_order_acq_rel)) {
                  if (slot_idx >= 0 && slot_idx < static_cast<int>(shm::HostState::kMaxCarPlayHidSlots))
                    item = g_carplay_hid_nodes[slot_idx];
                  break;
                }
              }
            }
          }
        }
      }
      out.ports.push_back(object_port(item));
      return true;
    }
    case 2803:  // io_iterator_reset
      if (kind == Kobj::kIoIterator && rq.kobj_data < g_iters.size()) g_iters[rq.kobj_data].pos = 0;
      return true;
    case 2834:  // io_iterator_is_valid
      out.u32(1);
      return true;
    case 2844: case 2882: {  // io_service_match_property_table(_bin): does this entry match?
      if (!need_node()) return true;
      std::string ms = rq.id == 2844 ? rd.cstr() : rd.inband();
      Value m;
      if (!parse_matching(ms, &m)) { out.ret = kIOReturnBadArgument; return true; }
      out.u32(matches(node, m) ? 1 : 0);
      return true;
    }
    case 2873: case 2804: case 2880: case 2881: {
      // get_matching_service(s): XML c_string (2873/2804) or binary inband (2880/2881)
      std::string ms = (rq.id == 2873 || rq.id == 2804) ? rd.cstr() : rd.inband();
      Value m;
      if (!parse_matching(ms, &m)) { out.ret = kIOReturnBadArgument; return true; }
      std::vector<int> found = match_all(m);
      ILOG(kMissing, "IOKit match %s -> %zu", describe(m).c_str(), found.size());
      if (rq.id == 2873 || rq.id == 2880) out.ports.push_back(object_port(found.empty() ? -1 : found[0]));
      else out.ports.push_back(iterator_port(found));
      return true;
    }
    case 2883: case 2884: case 2849: case 2868: {  // io_service_add_notification(_bin, _64): current matches
      std::string type = rd.cstr();
      std::string ms = (rq.id == 2849 || rq.id == 2868) ? rd.cstr() : rd.inband();
      Value m;
      std::vector<int> found;
      const bool publish_match = (type == "IOServiceFirstPublish" || type == "IOServicePublish" ||
                                  type == "IOServiceFirstMatch" || type == "IOServiceMatched");
      const bool parsed_ok = parse_matching(ms, &m);
      if (parsed_ok && publish_match) found = match_all(m);
      ILOG(kMissing, "IOKit notification %s %s -> %zu", type.c_str(), describe(m).c_str(), found.size());
      uint32_t ip = iterator_port(found);
      bool any_carplay_hid_match = false;
      if (parsed_ok && publish_match && rq.nports > 0) {
        for (uint32_t k = 0; k < shm::HostState::kMaxCarPlayHidSlots; ++k) {
          if (matches(g_carplay_hid_nodes[k], m, true)) {
            any_carplay_hid_match = true;
            break;
          }
        }
      }
      if (any_carplay_hid_match) {
        uint32_t ref_cnt = rd.u32();
        if (ref_cnt > 8) ref_cnt = 8;
        uint64_t ref[8]{};
        for (uint32_t i = 0; i < ref_cnt; ++i)
          ref[i] = (rq.id == 2884 || rq.id == 2868) ? rd.u64() : rd.u32();
        uint32_t wake_pid = ipc::resolve_port_id(rq.ports[0]);
        uint32_t iter_pid = ipc::resolve_port_id(ip);
        if (wake_pid && iter_pid) {
          if (auto* hs = shm::host_state()) {
            shm::Hold h(hs->carplay_hid_lock);
            if (hs->hid_match_sub_count < shm::HostState::kMaxHidMatchSubs) {
              uint32_t idx = hs->hid_match_sub_count++;
              auto& sub = hs->hid_match_subs[idx];
              sub.wake_port_id = wake_pid;
              sub.iter_port_id = iter_pid;
              sub.iter_idx = static_cast<uint32_t>(g_iters.size() - 1);
              sub.owner_pid = getpid();
              sub.pending_mask.store(0, std::memory_order_relaxed);
              memcpy(sub.ref, ref, sizeof ref);
              g_iters.back().hid_sub_idx = static_cast<int>(idx);
            }
          }
        }
      }
      out.ports.push_back(ip);
      return true;
    }
    case 2850: case 2869: {  // io_service_add_interest_notification(_64)
      if ((node == g_battery_node || is_carplay_hid_node(node)) && rq.nports > 0) {
        (void)rd.cstr();  // type_of_interest (e.g. IOGeneralInterest)
        uint32_t ref_cnt = rd.u32();
        if (ref_cnt > 8) ref_cnt = 8;
        uint64_t ref[8]{};
        for (uint32_t i = 0; i < ref_cnt; ++i) ref[i] = (rq.id == 2869) ? rd.u64() : rd.u32();
        uint32_t pid = ipc::resolve_port_id(rq.ports[0]);
        if (pid) {
          if (auto* hs = shm::host_state()) {
            if (node == g_battery_node) {
              bool already_seen = false;
              {
                shm::Hold h(hs->battery_interest_lock);
                if (hs->battery_interest_count < shm::HostState::kMaxBatteryInterest) {
                  auto& slot = hs->battery_interest[hs->battery_interest_count++];
                  slot.port_id = pid;
                  memcpy(slot.ref, ref, sizeof ref);
                }
                already_seen = hs->battery_seen.load(std::memory_order_relaxed) != 0;
              }
              if (already_seen) {
                uint8_t msg[108]{};
                uint32_t bits = 19, msize = 108, msgid = 53, csize = 12, ntype = 160, mtype = 0xe0000130u;
                memcpy(msg + 0, &bits, 4);
                memcpy(msg + 4, &msize, 4);
                memcpy(msg + 20, &msgid, 4);
                memcpy(msg + 24, &csize, 4);
                memcpy(msg + 28, &ntype, 4);
                memcpy(msg + 32, ref, 64);
                memcpy(msg + 96, &mtype, 4);
                ipc::kernel_send_port_id(pid, msg, sizeof msg);
              }
            } else {
              int slot_idx = carplay_hid_slot(node);
              shm::Hold h(hs->carplay_hid_lock);
              uint32_t idx = hs->carplay_interest_count;
              if (idx < shm::HostState::kMaxCarPlayInterestSubs) {
                hs->carplay_interest_count = idx + 1;
              } else {
                static uint32_t rr = 0;
                idx = (rr++) % shm::HostState::kMaxCarPlayInterestSubs;
              }
              auto& sub = hs->carplay_interest[idx];
              sub.port_id = pid;
              sub.slot_idx = slot_idx;
              memcpy(sub.ref, ref, sizeof ref);
            }
          }
        }
      }
      out.ports.push_back(iterator_port({}));
      return true;
    }
    case 2809: {  // io_registry_entry_from_path
      std::string p = rd.cstr();
      int i = from_path(p);
      ILOG(kMissing, "IOKit path %s -> %d", p.c_str(), i);
      out.ports.push_back(object_port(i));
      return true;
    }
    case 2827:  // io_registry_get_root_entry
      out.ports.push_back(object_port(0));
      return true;
    case 2887: {  // io_device_tree_entry_exists_with_name
      std::string nm = rd.cstr();
      bool any = false;
      for (const auto& nd : g_nodes)
        if ((nd.planes & 2) && nd.name == nm) any = true;
      out.u32(any);
      return true;
    }
    case 2810: case 2843: {  // get_name(_in_plane)
      if (!need_node()) return true;
      const std::string& nm = g_nodes[node].name;
      out.cstr(nm.c_str(), nm.size() + 1);
      return true;
    }
    case 2854: {  // io_registry_entry_get_location_in_plane(plane): position among siblings
      if (!need_node()) return true;
      std::string plane = rd.cstr();
      int parent = g_nodes[node].parent;
      if (parent < 0) { out.ret = kIOReturnNotFound; return true; }
      std::vector<int> sib = children_in(parent, plane_bit(plane));
      size_t k = 0;
      while (k < sib.size() && sib[k] != node) ++k;
      char loc[16];
      snprintf(loc, sizeof loc, "%zu", k + 1);
      out.cstr(loc, strlen(loc) + 1);
      return true;
    }
    case 2826: {  // io_registry_entry_get_path(plane)
      if (!need_node()) return true;
      std::string p = path_of(node, rd.cstr());
      out.cstr(p.c_str(), p.size() + 1);
      return true;
    }
    case 2829: {  // io_registry_entry_in_plane
      std::string plane = rd.cstr();
      out.u32(node >= 0 && (g_nodes[node].planes & plane_bit(plane)) ? 1 : 0);
      return true;
    }
    case 2871: {  // io_registry_entry_get_registry_entry_id
      uint64_t rid = node >= 0 ? g_nodes[node].id : 0;
      if (is_carplay_hid_node(node)) {
        if (auto* hs = shm::host_state()) {
          uint64_t dyn = hs->carplay_hid[carplay_hid_slot(node)].registry_id.load(std::memory_order_acquire);
          if (dyn) rid = dyn;
        }
      }
      out.u64(rid);
      return true;
    }
    case 2813: case 2814: case 2833: case 2806: {
      // child / parent iterator (plane), create_iterator(plane, options), registry_create_iterator
      std::string plane = rd.cstr();
      int bit = plane_bit(plane);
      std::vector<int> items;
      if (rq.id == 2813 && node >= 0) items = children_in(node, bit);
      if (rq.id == 2814 && node >= 0 && g_nodes[node].parent >= 0) items.push_back(g_nodes[node].parent);
      if (rq.id == 2833 || rq.id == 2806) {
        uint32_t options = rd.u32();
        int start = rq.id == 2806 ? (bit == 2 ? g_dt_root : 0) : node;
        if (start >= 0) {
          std::vector<int> stack = children_in(start, bit);
          while (!stack.empty()) {
            int c = stack.front();
            stack.erase(stack.begin());
            items.push_back(c);
            if (options & 1)
              for (int k : children_in(c, bit)) stack.push_back(k);
          }
        }
      }
      out.ports.push_back(iterator_port(items));
      return true;
    }
    case 2812: {  // io_registry_entry_get_property_bytes(name, dataCnt)
      if (!need_node()) return true;
      std::string nm = rd.cstr();
      uint32_t cap = rd.u32();
      Value live_p;
      Value live_mac;
      const Value* v = live_node_props(node, &live_p) ? live_p.get(nm.c_str()) : g_nodes[node].props.get(nm.c_str());
      if (v && v->t == Value::kData && v->s.size() == 6 && is_hw_mac_prop(nm)) {
        live_mac = make_live_hw_mac_val();
        v = &live_mac;
      }
      if (!v) { out.ret = kIOReturnNoResources; return true; }
      std::string bytes;
      if (!prop_bytes(*v, &bytes)) { out.ret = kIOReturnBadArgument; return true; }
      if (bytes.size() > cap) { out.ret = kIOReturnIPCError; return true; }
      out.inband(bytes.data(), static_cast<uint32_t>(bytes.size()));
      return true;
    }
    case 2805: case 2879: case 2889: case 2855: {
      // get_property (XML, by name), get_property_bin(plane, name, options),
      // get_property_bin_buf(plane, name, options, buf, bufsize), get_property_recursively
      if (!need_node()) return true;
      std::string plane, nm;
      uint32_t options = 0;
      if (rq.id == 2805) {
        nm = rd.cstr();
      } else {
        plane = rd.cstr();
        nm = rd.cstr();
        options = rd.u32();
      }
      Value live_p;
      Value live_mac;
      const Value* v = nullptr;
      for (int c = node; c >= 0 && !v; c = (options & 2) ? g_nodes[c].parent : -1) {
        if (live_node_props(c, &live_p)) {
          v = live_p.get(nm.c_str());
        } else {
          v = g_nodes[c].props.get(nm.c_str());
        }
      }
      if (v && v->t == Value::kData && v->s.size() == 6 && is_hw_mac_prop(nm)) {
        live_mac = make_live_hw_mac_val();
        v = &live_mac;
      }
      // Once a process for each: the compositor asks its display for two of them (underrun,
      // IdleState) every few frames.
      if (log_on(Log::kMissing) &&
          (log_on(Log::kTrap) || !said_before(std::hash<std::string>()(nm) * 31 + static_cast<uint64_t>(node))))
        logf("IOKit property %s of %s: %s", nm.c_str(), g_nodes[node].name.c_str(), v ? "found" : "not found");
      if (!v) { out.ret = kIOReturnNotFound; return true; }
      std::vector<uint8_t> bytes;
      if (rq.id == 2805 || rq.id == 2855) {
        std::string x;
        xml(x, *v);
        bytes.assign(x.begin(), x.end());
        bytes.push_back(0);
      } else {
        bytes = serialize(*v);
      }
      if (rq.id == 2889) {
        uint64_t buf = rd.u64(), bufsize = rd.u64();
        if (buf && bufsize >= bytes.size()) {
          memcpy(reinterpret_cast<void*>(buf), bytes.data(), bytes.size());
          ool_reply(out, {});
          out.u64(bytes.size());
          out.u32(0);
          return true;
        }
        ool_reply(out, bytes);
        out.u64(0);
        out.u32(static_cast<uint32_t>(bytes.size()));
        return true;
      }
      ool_reply(out, bytes);
      out.u32(static_cast<uint32_t>(bytes.size()));
      return true;
    }
    case 2811: case 2878: case 2888: {  // get_properties (XML), _bin, _bin_buf(buf, bufsize)
      if (!need_node()) return true;
      Value all;
      if (!live_node_props(node, &all)) all = g_nodes[node].props;
      if (all.t != Value::kDict) all.t = Value::kDict;
      for (auto& kv : all.dict) {
        if (kv.second.t == Value::kData && kv.second.s.size() == 6 && is_hw_mac_prop(kv.first)) {
          kv.second = make_live_hw_mac_val();
        }
      }
      std::vector<uint8_t> bytes;
      if (rq.id == 2811) {
        std::string x;
        xml(x, all);
        bytes.assign(x.begin(), x.end());
        bytes.push_back(0);
      } else {
        bytes = serialize(all);
      }
      if (rq.id == 2888) {
        uint64_t buf = rd.u64(), bufsize = rd.u64();
        if (buf && bufsize >= bytes.size()) {
          memcpy(reinterpret_cast<void*>(buf), bytes.data(), bytes.size());
          ool_reply(out, {});
          out.u64(bytes.size());
          out.u32(0);
          return true;
        }
        ool_reply(out, bytes);
        out.u64(0);
        out.u32(static_cast<uint32_t>(bytes.size()));
        return true;
      }
      ool_reply(out, bytes);
      out.u32(static_cast<uint32_t>(bytes.size()));
      return true;
    }
    case 2863: {  // io_connect_map_memory_into_task(memory_type, task, address, size, flags)
      if (kind != Kobj::kIoConnect || rq.kobj_data >= g_conns.size() ||
          !conforms(g_nodes[g_conns[rq.kobj_data].node], "IOHIDEventService") || rd.u32() != 0) {
        out.ret = kIOReturnUnsupported;
        return true;
      }
      // The event queue.
      int cnode = g_conns[rq.kobj_data].node;
      std::lock_guard<std::mutex> hold(g_hid_lock);
      HidService* h = hid_service(cnode);
      if (!h->queue) {
        if (is_carplay_hid_node(cnode)) {
          int slot = carplay_hid_slot(cnode);
          int fd = open_carplay_hid_shm_fd(slot);
          uint64_t addr = fd >= 0 ? vm::allocate(kHidQueueBytes) : 0;
          void* r = (fd >= 0 && addr)
                        ? mmap(reinterpret_cast<void*>(addr), kHidQueueBytes, PROT_READ | PROT_WRITE,
                               MAP_SHARED | MAP_FIXED, fd, 0)
                        : MAP_FAILED;
          if (fd >= 0) close(fd);
          if (r == MAP_FAILED) {
            if (addr) vm::release(addr, kHidQueueBytes);
            out.ret = kIOReturnNoMemory;
            return true;
          }
          h->queue = reinterpret_cast<uint32_t*>(addr);
          if (auto* hs = shm::host_state()) {
            shm::Hold sh(hs->carplay_hid_lock);
            if (__atomic_load_n(&h->queue[0], __ATOMIC_ACQUIRE) != kHidQueueSize)
              __atomic_store_n(&h->queue[0], kHidQueueSize, __ATOMIC_RELEASE);
          } else {
            h->queue[0] = kHidQueueSize;
          }
        } else {
          uint64_t addr = 0;
          if (vm::map_anon(&addr, kHidQueueBytes, 0, 1 /*ANYWHERE*/, PROT_READ | PROT_WRITE) != 0) {
            out.ret = kIOReturnNoMemory;
            return true;
          }
          h->queue = reinterpret_cast<uint32_t*>(addr);
          h->queue[0] = kHidQueueSize;
        }
      }
      out.u64(reinterpret_cast<uint64_t>(h->queue));
      out.u64(kHidQueueBytes);
      return true;
    }
    case 2864:  // io_connect_unmap_memory_from_task: the queue stays (one client, one mapping)
      return true;
    case 2818: case 2867:  // io_connect_set_notification_port(_64)(type, port, reference)
      if (kind == Kobj::kIoConnect && rq.kobj_data < g_conns.size() &&
          conforms(g_nodes[g_conns[rq.kobj_data].node], "IOHIDEventService")) {
        int cnode = g_conns[rq.kobj_data].node;
        uint32_t port = rq.nports ? rq.ports[0] : 0;
        {
          std::lock_guard<std::mutex> hold(g_hid_lock);
          hid_service(cnode)->notify_port = port;
        }
        if (is_carplay_hid_node(cnode)) {
          uint32_t pid = port ? ipc::resolve_port_id(port) : 0;
          if (auto* hs = shm::host_state()) {
            shm::Hold sh(hs->carplay_hid_lock);
            hs->carplay_hid[carplay_hid_slot(cnode)].notify_port_id = pid;
          }
          logf("CarPlay HID notify port registered: slot=%d port_id=%u", carplay_hid_slot(cnode), pid);
        }
      }
      return true;
    case 2828: case 2821: case 2816: case 2832: case 2890: case 2851: {
      // set_properties, connect_set_properties,
      // service_close, wait_quiet(_with_options), acknowledge_notification
      if (rq.id == 2816 && kind == Kobj::kIoConnect && rq.kobj_data < g_conns.size()) {
        Connection& cn = g_conns[rq.kobj_data];
        if (conforms(g_nodes[cn.node], gpu::kServiceClass)) gpu::close(cn.type);
        if (g_nodes[cn.node].cls == "IOHIDResource" && cn.user_hid_slot >= 0) {
          int term_slot = cn.user_hid_slot;
          if (auto* hs = shm::host_state()) {
            if (term_slot < static_cast<int>(shm::HostState::kMaxCarPlayHidSlots)) {
              {
                shm::Hold sh(hs->carplay_hid_lock);
                carplay_release_slot_inputs_locked(term_slot, hs->carplay_hid[term_slot]);
                hs->carplay_hid[term_slot].active.store(0, std::memory_order_release);
              }
              carplay_notify_interest(hs, term_slot, 0xe0000010u /* kIOMessageServiceIsTerminated */);
            }
          }
          cn.user_hid_slot = -1;
        }
      }
      if (rq.id == 2828 || rq.id == 2821) {
        int slot_idx = -1;
        if (rq.id == 2828 && is_carplay_hid_node(node)) {
          slot_idx = carplay_hid_slot(node);
        } else if (rq.id == 2821 && kind == Kobj::kIoConnect && rq.kobj_data < g_conns.size()) {
          const Connection& cn = g_conns[rq.kobj_data];
          if (g_nodes[cn.node].cls == "IOHIDResource" && cn.user_hid_slot >= 0) {
            slot_idx = cn.user_hid_slot;
          } else if (is_carplay_hid_node(cn.node)) {
            slot_idx = carplay_hid_slot(cn.node);
          }
        }
        if (slot_idx >= 0) {
          std::string prop_bytes;
          if ((rq.bits & 0x80000000u) && rq.size >= 44) {
            uint32_t dcnt = 0;
            memcpy(&dcnt, rq.body, 4);
            const uint8_t* dp = rq.body + 4;
            const uint8_t* end = rq.body + (rq.size - 24);
            for (uint32_t i = 0; i < dcnt && dp + 12 <= end; ++i) {
              uint8_t dtype = dp[11];
              if (dtype == 1 && dp + 16 <= end) {
                uint64_t addr = 0;
                uint32_t sz = 0;
                memcpy(&addr, dp, 8);
                memcpy(&sz, dp + 8, 4);
                if (addr && sz && sz <= (1u << 20) && vm::range_in_guest(addr, sz)) {
                  prop_bytes.assign(reinterpret_cast<const char*>(static_cast<uintptr_t>(addr)), sz);
                  break;
                }
                dp += 16;
              } else {
                dp += 12;
              }
            }
          } else if (rq.data && rq.data + 4 <= rq.body + (rq.size - 24)) {
            prop_bytes = rd.inband();
          }
          if (!prop_bytes.empty()) {
            Value props;
            if (parse_matching(prop_bytes, &props) && props.t == Value::kDict) {
              if (auto* hs = shm::host_state()) {
                carplay_apply_props_dict(hs, slot_idx, props);
              }
            }
          }
        }
        out.u32(0);  // result
      }
      return true;
    }
    case 2831:  // io_service_get_busy_state
      out.u32(0);
      return true;
    case 2856:  // io_service_get_state: state, busy_state, accumulated_busy_time
      out.u64(0);
      out.u32(0);
      out.u64(0);
      return true;
    case 2862: {  // io_service_open_extended(owningTask, connect_type, ndr, properties)
      if (!need_node()) return true;
      uint32_t type = rd.u32();
      ILOG(kMissing, "IOServiceOpen %s type %u", g_nodes[node].cls.c_str(), type);
      if (carplay_trace_enabled() && is_carplay_proc(g_exe_path)) {
        carplay_tracef("IOKIT", "IOServiceOpen", g_exe_path, "class=%s type=%u",
                       g_nodes[node].cls.c_str(), type);
      }
      if (conforms(g_nodes[node], "IO80211Controller") || conforms(g_nodes[node], "IO80211Interface")) {
        // Refuse IO80211APIUserClient so IO80211.framework takes Apple80211BindToInterfaceWithIOCTL.
        out.ret = kIOReturnUnsupported;
        return true;
      }
      if (conforms(g_nodes[node], gpu::kServiceClass) && type == gpu::kEventClient) {
        // A shared event's port: no connection of this process's, an object every process
        // that is handed it reads the same.
        const uint64_t name = gpu::event_port_open();
        if (!name) { out.ret = kIOReturnUnsupported; return true; }
        out.ports.push_back(ipc::kobject_port(Kobj::kIoConnect, gpu::kEventPortTag | name));
        out.u32(0);  // result
        return true;
      }
      if (conforms(g_nodes[node], gpu::kServiceClass)) {
        if (int32_t r = gpu::open(type)) { out.ret = r; return true; }
      }
      g_conns.push_back({node, type});
      if (conforms(g_nodes[node], "IOHIDEventService")) {
        if (type != kHidEventServiceClientType) { out.ret = kIOReturnUnsupported; return true; }
        std::lock_guard<std::mutex> hold(g_hid_lock);
        hid_service(node);
        hostlink::set_input_sink(input_from_host);
        hostlink::start();
      }
      out.ports.push_back(ipc::kobject_port(Kobj::kIoConnect, g_conns.size() - 1));
      out.u32(0);  // result
      return true;
    }
    case 2820: {  // io_connect_add_client(connect_to)
      // The GPU bundle asks its own connection whether a port it was handed is a shared
      // event's port of the accelerator's, before it calls on it.
      uint64_t data = 0;
      const bool ours = kind == Kobj::kIoConnect && rq.kobj_data < g_conns.size() &&
                        g_conns[rq.kobj_data].type == gpu::kBundleClient &&
                        conforms(g_nodes[g_conns[rq.kobj_data].node], gpu::kServiceClass);
      if (!ours || !rq.nports || ipc::kobject_of(rq.ports[0], &data) != Kobj::kIoConnect ||
          !(data & gpu::kEventPortTag))
        out.ret = kIOReturnBadArgument;
      return true;
    }
    case 2817: {  // io_connect_get_service
      if (kind == Kobj::kIoConnect && rq.kobj_data < g_conns.size()) {
        const Connection& cn = g_conns[rq.kobj_data];
        int snode = cn.node;
        if (cn.user_hid_slot >= 0 &&
            cn.user_hid_slot < static_cast<int>(shm::HostState::kMaxCarPlayHidSlots) &&
            g_carplay_hid_nodes[cn.user_hid_slot] >= 0) {
          snode = g_carplay_hid_nodes[cn.user_hid_slot];
        }
        out.ports.push_back(object_port(snode));
      } else out.ret = kIOReturnBadArgument;
      return true;
    }
    case 2865: case 2866: {  // io_connect_method, io_connect_async_method
      // The GPU bundle's calls are every frame's: in the log only with the traps.
      const bool event_port = kind == Kobj::kIoConnect && (rq.kobj_data & gpu::kEventPortTag);
      const bool gpu_call = (event_port || (kind == Kobj::kIoConnect && rq.kobj_data < g_conns.size() &&
                                            g_conns[rq.kobj_data].type == gpu::kBundleClient &&
                                            conforms(g_nodes[g_conns[rq.kobj_data].node], gpu::kServiceClass))) &&
                            !log_on(Log::kTrap);
      if (kind != Kobj::kIoConnect || (!event_port && rq.kobj_data >= g_conns.size())) {
        out.ret = kIOReturnBadArgument;
        return true;
      }
      bool async = rq.id == 2866;
      if (async) {
        // (wake_port, reference[*:8], ...): the completion would go to wake_port with
        // the reference; nothing here completes later, so both are dropped.
        uint32_t nref = rd.u32();
        for (uint32_t k = 0; k < nref && k < 8; ++k) rd.u64();
      }
      uint32_t selector = rd.u32();
      std::vector<uint64_t> scalars = rd.scalars();
      std::string inband = rd.inband();
      uint64_t ool_in = rd.u64(), ool_in_size = rd.u64();
      if (ool_in && ool_in_size && ool_in_size <= (64u << 20))
        inband.assign(reinterpret_cast<const char*>(ool_in), ool_in_size);
      uint32_t inband_out = rd.u32(), scalar_out = rd.u32();
      // A struct output of more than 4096 bytes is written at ool_output, in the caller.
      uint64_t ool_addr = rd.u64();
      uint64_t ool_out = rd.u64();
      uint64_t ool_written = 0;
      if (event_port) {
        if (scalar_out > 16) scalar_out = 16;
        std::vector<uint64_t> oscal(scalar_out);
        int32_t r = gpu::event_method(rq.kobj_data & ~gpu::kEventPortTag, selector, scalars, oscal);
        if (r) {
          ILOG(kMissing, "GPU event port %llu method %u -> %#x",
               (unsigned long long)(rq.kobj_data & ~gpu::kEventPortTag), selector, r);
          out.ret = r;
          return true;
        }
        out.inband(nullptr, 0);
        out.u32(scalar_out);
        for (uint32_t k = 0; k < scalar_out; ++k) out.u64(oscal[k]);
        out.u64(0);  // ool_output_size
        return true;
      }
      const Connection cn = g_conns[rq.kobj_data];
      const std::string& cls = g_nodes[cn.node].cls;
      // So are the display's calls of a swap and a method of IOSurface's that is not here,
      // which the compositor calls four times a frame: seven calls a frame, a hundred and
      // fifty megabytes of log an hour at 120 frames a second.
      const bool frame_call = !log_on(Log::kTrap) &&
                              ((cls == "IOMobileFramebufferShim" && selector >= 4 && selector <= 6) ||
                               (cls == "IOSurfaceRoot" && selector == 58) ||
                               (cls == "IOHIDResource" && selector == 2));
      if (carplay_trace_enabled() && !gpu_call && !frame_call && cls != "IOSurfaceRoot" &&
          is_carplay_proc(g_exe_path)) {
        carplay_tracef("IOKIT", async ? "IOConnectCallAsyncMethod" : "IOConnectCallMethod", g_exe_path,
                       "class=%s type=%u selector=%u in_scalars=%zu in_struct=%zu",
                       cls.c_str(), cn.type, selector, scalars.size(), inband.size());
      }
      if (log_on(Log::kMissing) && !gpu_call && !frame_call) {
        char hex[400] = {};
        uint32_t n = rq.size > 24 + 120 ? 120 : rq.size - 24;
        for (uint32_t k = 0; k < n; ++k) snprintf(hex + 3 * k, 4, "%02x ", rq.body[k]);
        logf("  io_connect_method body(%u): %s", rq.size, hex);
        logf("IOConnectCall %s type %u selector %u (in %zu/%zu, out %u/%u/%llu)", cls.c_str(), cn.type,
             selector, scalars.size(), inband.size(), scalar_out, inband_out, (unsigned long long)ool_out);
      }
      if (inband_out > 4096) inband_out = 4096;
      if (scalar_out > 16) scalar_out = 16;
      std::vector<uint8_t> obytes(inband_out);
      std::vector<uint64_t> oscal(scalar_out);
      if (cls == "AppleAPFSContainer" && selector == 9 && inband.size() >= 4 && inband_out >= 2) {
        // volume role (APFS_VOL_ROLE_*, u16) by 0-based volume index, in the volumes' order
        uint32_t idx;
        memcpy(&idx, inband.data(), 4);
        static const uint16_t kRoles[] = {0x1, 0x40, 0x10, 0x8, 0xC0, 0x100, 0x140};
        if (idx >= 7) { out.ret = kIOReturnNotFound; return true; }
        memcpy(obytes.data(), &kRoles[idx], 2);
      } else if (conforms(g_nodes[cn.node], gpu::kServiceClass)) {
        std::vector<uint8_t> so;
        int32_t r = gpu::method(cn.type, selector, scalars, inband, ool_addr && ool_out ? ool_out : inband_out,
                                oscal, so);
        if (r) {
          ILOG(kMissing, "GPU client %#x method %u -> %#x", cn.type, selector, r);
          out.ret = r;
          return true;
        }
        if (ool_addr && ool_out) {
          if (so.size() > ool_out || !vm::range_in_guest(ool_addr, so.size())) {
            out.ret = kIOReturnBadArgument;
            return true;
          }
          memcpy(reinterpret_cast<void*>(ool_addr), so.data(), so.size());
          ool_written = so.size();
          inband_out = 0;
        } else {
          obytes = so;
          inband_out = static_cast<uint32_t>(so.size());
        }
      } else if (cls == "IOSurfaceRoot" && async) {
        // Notification registrations (surface events for this client): accepted, never
        // fired.
        ILOG(kMissing, "IOSurface async method %u: accepted", selector);
      } else if (cls == "IOSurfaceRoot") {
        iosurface::Props props;
        bool have = selector == 0 && surface_props(inband, &props);
        if (selector == 0 && !have) { out.ret = kIOReturnBadArgument; return true; }
        std::vector<uint8_t> so;
        int32_t r = iosurface::method(selector, scalars, inband, have ? &props : nullptr, oscal, so);
        if (r) {
          if (!frame_call) ILOG(kMissing, "IOSurface method %u -> %#x", selector, r);
          out.ret = r;
          return true;
        }
        if (so.size() > inband_out) so.resize(inband_out);
        if (!so.empty() || selector == 0 || selector == 4 || selector == 13 || selector == 34) {
          obytes = so;
          inband_out = static_cast<uint32_t>(so.size());
        }
      } else if (cls == "IOMobileFramebufferShim") {
        // The panel of iPhone14,7: 1170 x 2532 at 460 ppi. Everything else answers
        // success with zeros.
        if (selector == 8 && scalar_out >= 2) {  // GetDisplaySize
          oscal[0] = kPanelWidth;
          oscal[1] = kPanelHeight;
        } else if (selector == 28 && scalar_out >= 1) {  // GetDotPitch
          oscal[0] = kPanelPpi;
        } else if (selector == 29 && inband_out >= 8) {  // GetDisplayArea: mm, two floats
          float mm[2] = {kPanelWidth * 25.4f / kPanelPpi, kPanelHeight * 25.4f / kPanelPpi};
          memcpy(obytes.data(), mm, 8);
        } else if (selector == 12 && !scalars.empty()) {  // RequestPowerChange(on)
          g_panel_on = scalars[0] != 0;
          hostlink::power(g_panel_on);
          if (!g_panel_on) swaps_blank();
        } else if (selector == 25 && scalar_out >= 1) {  // GetPowerState
          oscal[0] = g_panel_on;
        } else if (selector == 4 && scalar_out >= 1) {  // SwapBegin -> swap id
          static uint32_t swap_id = 0;
          oscal[0] = ++swap_id;
        } else if (selector == 5 && inband.size() >= 0xac) {  // SwapEnd(swap state)
          if (log_on(Log::kMissing)) {
            // The whole state, as non-zero 32-bit words (to learn its layout).
            char line[1024];
            int n = 0;
            for (size_t o = 0; o + 4 <= inband.size() && n < 980; o += 4) {
              uint32_t v;
              memcpy(&v, inband.data() + o, 4);
              if (v) n += snprintf(line + n, sizeof line - n, "%zx:%x ", o, v);
            }
            logf("  SwapEnd state: %s", line);
          }
          // The state IOMobileFramebuffer.framework builds between SwapBegin and SwapEnd:
          // the swap id at 0x98, then the IOSurface id of each of the 4 layers.
          // Where it names events (its 5 slots of them: the value to wait for at 0x50 and
          // the value to signal at 0x78, 8 bytes each; the two events' ports at 0x2a8 and
          // 0x2bc, 4 bytes each), the swap is shown once those it waits on are there.
          uint32_t ids[5];
          memcpy(ids, inband.data() + 0x98, sizeof ids);
          Swap swap;
          swap.id = ids[0];
          for (int l = 1; l <= 4 && !swap.surface; ++l) swap.surface = ids[l];
          if (inband.size() >= 0x2d0) {
            for (int slot = 0; slot < 5; ++slot) {
              uint32_t ports[2];
              uint64_t values[2];
              memcpy(&ports[0], inband.data() + 0x2a8 + 4 * slot, 4);
              memcpy(&ports[1], inband.data() + 0x2bc + 4 * slot, 4);
              memcpy(&values[0], inband.data() + 0x50 + 8 * slot, 8);
              memcpy(&values[1], inband.data() + 0x78 + 8 * slot, 8);
              if (uint64_t name = swap_event_name(ports[0])) swap.waits.push_back({name, values[0]});
              if (uint64_t name = swap_event_name(ports[1])) swap.signals.push_back({name, values[1]});
            }
          }
          swap_end(std::move(swap));
        }
      } else if (conforms(g_nodes[cn.node], "AppleSMC")) {
        // AppleSMCClient: 0 open, 1 close, 2 parameter block (0xa8 bytes: command at 0x2a,
        // result at 0x28). Return kSMCKeyIndexRangeError (0xb8) for GetKeyFromIndex (8) and
        // kSMCKeyNotFound (0x84) for all other commands so PerfPowerServices stops immediately.
        constexpr size_t kBlock = 0xa8, kResult = 0x28, kCommand = 0x2a;
        constexpr uint8_t kGetKeyFromIndex = 8, kKeyNotFound = 0x84, kKeyIndexRangeError = 0xb8;
        if (selector > 2) { out.ret = kIOReturnUnsupported; return true; }
        if (selector == 2) {
          if (inband.size() < kBlock || inband_out < kBlock) { out.ret = kIOReturnBadArgument; return true; }
          inband_out = kBlock;
          memcpy(obytes.data(), inband.data(), kBlock);
          const uint8_t command = static_cast<uint8_t>(inband[kCommand]);
          obytes[kResult] = command == kGetKeyFromIndex ? kKeyIndexRangeError : kKeyNotFound;
        }
      } else if (cls == "AppleKeyStore" && selector == 7 && scalar_out >= 1) {
        // aks_get_lock_state(handle) -> keybag state bits: locked 1, no passcode set 2,
        // has been unlocked since boot 4. A phone without a passcode: its keybag is open
        // from boot on (what waits for "first unlock" goes ahead).
        oscal[0] = 2 | 4;
      } else if (cls == "AppleKeyStore" && selector == 10 && !inband.empty() && inband.size() <= 64) {
        // aks_wrap_key(key, class, handle) -> wrapped key, class. On the phone the keybag's
        // class keys live in the SEP and wrap with AES; there is no SEP here, and nothing
        // that keeps a secret from whoever holds the files: a wrapped key is the key in an
        // envelope (magic, class, then the key: 8 bytes longer, as AES key wrap makes it)
        // that only unwraps as the class it was wrapped for.
        uint32_t env[2] = {kWrappedKeyMagic, scalars.size() > 1 ? static_cast<uint32_t>(scalars[1]) : 0};
        if (inband_out < 8 + inband.size()) { out.ret = kIOReturnNoSpace; return true; }
        inband_out = static_cast<uint32_t>(8 + inband.size());
        obytes.resize(inband_out);
        memcpy(obytes.data(), env, 8);
        memcpy(obytes.data() + 8, inband.data(), inband.size());
        if (scalar_out >= 1) oscal[0] = env[1];
      } else if (cls == "AppleKeyStore" && selector == 11) {
        // aks_unwrap_key(wrapped, class, handle) -> key
        uint32_t env[2] = {};
        if (inband.size() >= 8) memcpy(env, inband.data(), 8);
        uint32_t cls_wanted = scalars.size() > 1 ? static_cast<uint32_t>(scalars[1]) : 0;
        if (inband.size() <= 8 || env[0] != kWrappedKeyMagic || env[1] != cls_wanted ||
            inband_out < inband.size() - 8) {
          out.ret = kIOReturnBadArgument;  // not a key wrapped here, or for another class
          return true;
        }
        inband_out = static_cast<uint32_t>(inband.size() - 8);
        obytes.assign(inband.begin() + 8, inband.end());
      } else if (cls == "AppleKeyStore" && selector == 17) {
        // aks_get_device_state(handle): DER SET of key/value SEQUENCEs with "sls" = 3 (no passcode).
        constexpr uint8_t state[] = {0x31, 10, 0x30, 8, 0x0c, 3, 's', 'l', 's', 0x02, 1, 3};
        if (scalars.size() != 1 || !inband.empty() || scalar_out != 0) {
          out.ret = kIOReturnBadArgument;
          return true;
        }
        if (inband_out < sizeof state) { out.ret = kIOReturnNoSpace; return true; }
        inband_out = sizeof state;
        memcpy(obytes.data(), state, sizeof state);
      } else if (cls == "IOPMrootDomain" && selector == 17 && scalar_out >= 1) {
        // kPMRequestIdleSleepRevert -> bool (1 = awake / revert succeeded).
        // powerd calls this in IOPMAssertionDeclareSystemActivityWithProperties;
        // returning 0 makes powerd report systemState=1 (sleeping), causing
        // SWSystemActivityAssertion (BKBootUIPresenter, BacklightServices) to
        // hang waiting for the next wake instead of activating immediately.
        oscal[0] = 1;
      } else if (conforms(g_nodes[cn.node], "IOHIDEventService")) {
        // IOHIDEventServiceUserClient: 0 open(options), 1 close. Nothing here answers
        // copyEvent or takes element values.
        if (selector > 1) { out.ret = kIOReturnUnsupported; return true; }
      } else if (cls == "IOHIDResource") {
        // IOHIDResourceDeviceUserClient:
        //   0 = createDevice(options, serializedProperties)
        //   1 = terminateDevice()
        //   2 = handleReport(timestamp, reportBytes)
        //   3 = postReportResult(...)
        auto* hs = shm::host_state();
        if (!hs) { out.ret = kIOReturnNoDevice; return true; }
        if (selector == 0) {
          Value props;
          if (!parse_matching(inband, &props) || props.t != Value::kDict) {
            out.ret = kIOReturnBadArgument;
            return true;
          }
          const Value* rd_val = props.get("ReportDescriptor");
          if (!rd_val || rd_val->t != Value::kData || rd_val->s.empty()) {
            out.ret = kIOReturnBadArgument;
            return true;
          }
          shm::HostState::CarPlayHidSlot parsed{};
          parse_iohid_report_descriptor(reinterpret_cast<const uint8_t*>(rd_val->s.data()),
                                        rd_val->s.size(), &parsed);
          const bool is_touch = parsed.has_digitizer;
          const Value* du = props.get("DisplayUUID");
          if (!du) du = props.get("displayUUID");
          const Value* pr = props.get("Product");
          const Value* di = props.get("DisplayIntegrated");
          if (di && di->t == Value::kBool) {
            parsed.display_integrated = di->b;
          }
          int slot_idx = -1;
          bool need_publish_notify = false;
          {
            shm::Hold sh(hs->carplay_hid_lock);
            // Prefer slot 0 for primary digitizer, or the first inactive slot.
            if (is_touch && hs->carplay_hid[0].active.load(std::memory_order_relaxed) == 0) {
              slot_idx = 0;
            } else {
              for (uint32_t k = is_touch ? 0u : 1u; k < shm::HostState::kMaxCarPlayHidSlots; ++k) {
                if (hs->carplay_hid[k].active.load(std::memory_order_relaxed) == 0) {
                  slot_idx = static_cast<int>(k);
                  break;
                }
              }
            }
            if (slot_idx < 0) {
              static uint32_t rr = 0;
              slot_idx = static_cast<int>((rr++) % shm::HostState::kMaxCarPlayHidSlots);
            }
            auto& dst = hs->carplay_hid[slot_idx];
            uint32_t kept_notify = dst.notify_port_id;
            uint64_t next_rid = hs->carplay_next_reg_id.fetch_add(1, std::memory_order_acq_rel);
            uint64_t new_rid = 0x100001000ULL + next_rid;
            dst.registry_id.store(new_rid, std::memory_order_release);

            dst.primary_page = parsed.primary_page;
            dst.primary_usage = parsed.primary_usage;
            dst.uses_report_ids = parsed.uses_report_ids;
            dst.has_digitizer = parsed.has_digitizer;
            dst.display_integrated = parsed.display_integrated;
            dst.usage_pair_count = parsed.usage_pair_count;
            memcpy(dst.usage_pairs, parsed.usage_pairs, sizeof dst.usage_pairs);
            dst.transducer_count = parsed.transducer_count;
            dst.contact_count = parsed.contact_count;
            memcpy(dst.transducers, parsed.transducers, sizeof dst.transducers);
            memset(dst.transducer_state, 0, sizeof dst.transducer_state);
            dst.element_count = parsed.element_count;
            memcpy(dst.elements, parsed.elements, sizeof dst.elements);
            dst.button_mask = 0;

            memset(dst.product, 0, sizeof dst.product);
            if (pr && pr->t == Value::kString && !pr->s.empty())
              snprintf(dst.product, sizeof dst.product, "%s", pr->s.c_str());
            else
              snprintf(dst.product, sizeof dst.product, "%s", is_touch ? "CarPlay Touchscreen" : "CarPlay Controls");
            memset(dst.display_uuid, 0, sizeof dst.display_uuid);
            if (du && du->t == Value::kString && !du->s.empty())
              snprintf(dst.display_uuid, sizeof dst.display_uuid, "%s", du->s.c_str());

            dst.raw_props_len = 0;
            store_carplay_raw_props_locked(dst, props);

            dst.notify_port_id = kept_notify;
            dst.active.store(1, std::memory_order_release);
            need_publish_notify = true;
          }
          g_conns[rq.kobj_data].user_hid_slot = slot_idx;
          (void)carplay_hid_writer_queue(slot_idx);
          if (need_publish_notify) carplay_notify_hid_match_subs(hs, slot_idx);
          logf("IOHIDUserDevice created: slot=%d reg=0x%llx (%s page=0x%02x usage=0x%02x) product='%s' displayUUID='%s' transducers=%u elements=%u touch_bit=%u",
               slot_idx, static_cast<unsigned long long>(hs->carplay_hid[slot_idx].registry_id.load(std::memory_order_relaxed)),
               is_touch ? "digitizer" : "controls",
               parsed.primary_page, parsed.primary_usage,
               hs->carplay_hid[slot_idx].product,
               hs->carplay_hid[slot_idx].display_uuid,
               parsed.transducer_count, parsed.element_count,
               parsed.transducers[0].touch.valid ? parsed.transducers[0].touch.bit_off : 0xFFFFu);
        } else if (selector == 1) {
          int slot_idx = g_conns[rq.kobj_data].user_hid_slot;
          if (slot_idx >= 0 && slot_idx < static_cast<int>(shm::HostState::kMaxCarPlayHidSlots)) {
            {
              shm::Hold sh(hs->carplay_hid_lock);
              carplay_release_slot_inputs_locked(slot_idx, hs->carplay_hid[slot_idx]);
              hs->carplay_hid[slot_idx].active.store(0, std::memory_order_release);
            }
            carplay_notify_interest(hs, slot_idx, 0xe0000010u /* kIOMessageServiceIsTerminated */);
          }
          g_conns[rq.kobj_data].user_hid_slot = -1;
        } else if (selector == 2) {
          int slot_idx = g_conns[rq.kobj_data].user_hid_slot;
          if (slot_idx >= 0 && slot_idx < static_cast<int>(shm::HostState::kMaxCarPlayHidSlots) && !inband.empty()) {
            uint64_t ts = !scalars.empty() ? scalars[0] : 0;
            shm::Hold sh(hs->carplay_hid_lock);
            carplay_handle_report_locked(slot_idx, hs->carplay_hid[slot_idx],
                                         reinterpret_cast<const uint8_t*>(inband.data()),
                                         inband.size(), ts);
          }
        } else if (selector == 3) {
          // postReportResult: accepted
        } else {
          out.ret = kIOReturnUnsupported;
          return true;
        }
      } else if (!accepting(cls)) {
        out.ret = kIOReturnUnsupported;
        return true;
      }
      out.inband(obytes.data(), inband_out);
      out.u32(scalar_out);
      for (uint32_t k = 0; k < scalar_out; ++k) out.u64(oscal[k]);
      out.u64(ool_written);  // ool_output_size
      return true;
    }
    default:
      ILOG(kMissing, "IOKit routine %u on kobject %d", rq.id, static_cast<int>(kind));
      return false;
  }
  (void)kIOReturnUnsupported;
  (void)kIOReturnNoDevice;
}

}  // namespace idroid::iokit
