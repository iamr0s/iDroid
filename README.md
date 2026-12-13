# iDroid (Wireless CarPlay & Shizuku Fork)

本仓库基于上游 [tiann/iDroid](https://github.com/tiann/iDroid) `v0.6`（包含硬件 GPU 渲染与 XNU / Timebase / IOSurface 优化），在不依赖 Root 的前提下，通过 **Shizuku** 深度对接 Android 系统 Wi-Fi 与蓝牙栈，补全并修复了 **无线 CarPlay（Wireless CarPlay）** 所需的关键系统组件，同时内置了面向协议研究的 **CarPlay 协议与原生调用日志追踪器**。

> 下载预构建安装包请前往本仓库 [Releases](https://github.com/iamr0s/iDroid/releases)（包名 `dev.idroid.panel`，支持直接覆盖安装，不会清除已有 iOS 镜像数据）。

## 本分支核心特性与修复

### 1. Shizuku 免 Root 对接 Android 系统 Wi-Fi 与蓝牙
- **系统 Wi-Fi 桥接（`HostShizuku` + `HostWifi`）**：通过 Shizuku 调用系统 `IWifiManager` 接口，实现免弹窗连接车机 5GHz CarPlay SoftAP 热点、同步 Wi-Fi 扫描与连接状态，并在 `ikernel` 内核层对接 `IO80211` / `Apple80211` ioctl（`SIOCSA80211`、`APPLE80211_IOC_ASSOCIATE` 等）。
- **系统蓝牙桥接（`HostBluetooth` + `idroid-bt`）**：支持经典蓝牙 iAP2 / Wireless CarPlay RFCOMM SDP 服务监听与主动连接、BLE GATT 读写与通知转发，并同步宿主蓝牙硬件 MAC 地址至 iOS 客户机。
- **纯净 DEX 兼容**：隐藏 API 仅在编译期引用（`HIDDEN_API_DEX_CLASS_LEAKS=0`），运行时通过 `HiddenApiBypass` 与 Shizuku Binder 动态调用。

### 2. CarPlay 相关原生组件与网络修复
- **VideoToolbox H.264 硬件编码卸载（`guest/vt/idroid-vt.dylib` + `HostVideoEncoder`）**：将 iOS `VideoToolbox` H.264 编码请求桥接至 Android `MediaCodec` 硬件编码器，大幅降低 CPU 占用并提升车机 CarPlay 投屏流畅度。
- **车机输入桥接（`IOHIDUserDevice`）**：修复 `ikernel` 中的 `IOHIDUserDevice` 与 `handleReport` 实现，支持车机触摸屏、旋钮及按键事件回传至 iOS。
- **网络、DNS 与系统服务修复**：为 `idroid-bt` 补充 DER 编码 Entitlements 签名并向 `configd` 写入 Primary Service，修复 FlClash / VPN 代理环境下 WAN DNS 与局域网 mDNS 共存路由；恢复原生 `locationd` 与 `routined` 定位及行程服务。

### 3. CarPlay 协议与原生调用日志追踪（CarPlay Protocol Trace）
为便于排查无线 CarPlay 握手问题及开展协议逆向/开源实现（如 CarVeX）研究，内置了零轮询、低开销的双层结构化 JSONL 追踪器：
- **开关方式**（**默认开启**）：
  - 安装启动后默认自动记录，可在 App **设置（Settings）→ CarPlay Protocol Trace** 中随时关闭或重新开启，并实时查看日志大小；
  - 或通过 ADB 广播控制（支持开启前清空旧日志）：
    ```sh
    adb shell am broadcast -a dev.idroid.panel.ACTION_SET_CARPLAY_TRACE --ez enabled true --ez clear true
    ```
- **记录内容**（每条日志均带有统一的 CarPlay 状态机阶段 `"stage"`：`S0_IDLE` → `S1_BT_RFCOMM` → `S2_IAP2_SYNC` → `S3_IAP2_IDENT` → `S4_IAP2_WIFI_CRED` → `S5_WIFI_ASSOC` → `S6_MDNS_DISCOVER` → `S7_AIRPLAY_PAIR` → `S8_RTSP_SETUP` → `S9_STREAMING` → `S10_TEARDOWN`，每次阶段跃迁自动输出带耗时与触发条件的 `FSM / TRANSITION` 记录）：
  - **宿主层（`carplay-trace-host.jsonl`）**：
    - `BT_SDP` / `BT_CTRL` / `BT_GATT`：RFCOMM 入站监听、蓝牙控制指令与 BLE GATT 读写/通知；
    - `BT_IAP2`：RFCOMM 原始收发帧，内置 **iAP2 Link (`FF 5A`) + Control Session (`40 40`) 解析器**，自动标注 CarPlay/iAP2 消息 ID（如 `StartIdentification`、`BluetoothComponentInfo`、`RequestAppLaunch`、`StartWiFiInformationSharing` 等）并附带原始 Hex；
    - `WIFI_STATE` / `WIFI_CTRL`：Wi-Fi 状态流转与控制 RPC（自动对 PSK 密码字段脱敏）；
    - `VENC_H264`：硬件编码器首帧 SPS/PPS、IDR 关键帧及周期帧率统计。
  - **内核与用户态控制面（`carplay-trace-kernel.jsonl`）**：
    - `PROC` / `XPC_IPC`：CarPlay 守护进程拉起记录，以及 `ikernel` 内核态 `mach_msg` 跨进程 XPC/Mach 消息键提取；
    - `XPC` / `NOTIFY` / `OS_LOG`（由轻量级 `guest/cptrace/idroid-cptrace.dylib` 注入 `airplayd`、`AirPlayXPCHelper`、`carkitd`、`iap2d`、`IAPTransportd`、`CarPlay` 捕获）：明文 XPC 字典（`xpc_connection_send_message` / `xpc_connection_send_message_with_reply_sync`，敏感凭据自动脱敏）、`notify_post` Darwin 通知以及苹果原生 `_os_log_impl` / `_os_log_error_impl` 状态机诊断日志；
    - `WIFI_80211`：`SIOCSA80211` / `APPLE80211_IOC_ASSOCIATE` 等 802.11 原生 ioctl 调用；
    - `WIFI_NET`：CarPlay 守护进程的 `connectx`/`bind`/`connect`/`sendto`/`recvfrom` 控制面报文（自动解析 RTSP/HTTP/AirPlay 文本头、**Binary Plist (`bplist00`) 控制体键名** 与 mDNS `_airplay._tcp` / `_carplay` 发现包，跳过高频 RTP 视频媒体流）；
    - `IOKIT` / `CARPLAY_HID`：CarPlay 进程触发的 `IOServiceOpen`、`IOConnectCallMethod`、`IOConnectCallAsyncMethod` 与 `IOHIDUserDevice.handleReport` 原生调用。
- **导出方式**：在设置页点击 **Export CarPlay Trace** 一键打包导出 ZIP 分享（常规日志分享也会自动附带这两份 JSONL 文件）。

---

# iDroid (Upstream README)

iDroid runs the user space of an unmodified iOS firmware on Android: launchd, about two
hundred daemons, backboardd and SpringBoard, up to the Home Screen. The firmware's code
runs natively on the Android device's arm64 CPU, inside an ordinary app, without root.
There is no CPU emulation and no hypervisor: a small program, `ikernel`, stands in for
the XNU kernel.

**Work in progress.** iDroid contains no Apple software: the app downloads the firmware
from Apple's servers onto the device. Website: [idroid.run](https://idroid.run/).

## How it works

- **`ikernel` plays XNU.** It maps the firmware's dyld shared cache, dyld and the
  program, and enters them. Every `svc #0x80` the guest makes is trapped by a seccomp
  filter keyed on the instruction's address and answered by `ikernel`: BSD system calls,
  Mach traps, Mach IPC (ports, rights, messages, MIG requests to kernel objects),
  kqueue/kevent, the pthread workqueue, IOKit.
- **Each iOS process is a Linux process**, made by `fork`. The kernel state they share
  (ports, messages, the process table) lives in one shared memory arena.
- **The shared cache is prepared once, ahead of the boots** (`fwprep cache`): rebased at slide
  0, with the thread-pointer reads rewritten. arm64e code runs with the
  pointer-authentication keys switched off, so signed pointers are plain pointers.
- **The hardware is described, not emulated.** The IOKit registry is built from the
  phone's own device tree (`fwprep registry`). The display is a framebuffer service
  that Core Animation's software renderer draws into; touch and the buttons are HID event
  services. The speaker is iDroid's own code inside iOS: an audio driver
  (`guest/audio`), loaded by the phone's audio server as a third party's would be, that
  hands the mixed sound to `ikernel`.
- **The Android app is the phone.** It carries `ikernel` as a native library, keeps the
  firmware in its data directory, boots launchd when opened, shows the screen and plays
  the sound. Every
  iOS process is a child of the app's process, with its uid, inside its sandbox.

## Requirements

- An arm64 Android device with LSE atomics, Linux 5.13 or later (5.10 where the processor
  has no pointer authentication: 5.13 is for turning its keys off), 8 GB of memory and
  50 GB of free storage. RCpc, JSCVT and pointer authentication (Armv8.3) are not required:
  the shared cache's authenticated branches and loads are rewritten to plain ones when it
  is prepared (and LDAPR to LDAR where the processor has no RCpc), and where the processor
  lacks them, ikernel does what is left of them in software when they trap
  (experimental). The emulator works too, drawing on the CPU.
- To build: a Mac with Xcode (the iOS SDK builds the parts that run inside iOS), the
  Android SDK (platform 36, build-tools) and NDK 29, CMake and Ninja, a JDK, Go and Python 3
  ([`uv`](https://github.com/astral-sh/uv) for `fw/isa_census.py`); for the scripts that
  work with a device, `adb`. The scripts find the SDK in `ANDROID_HOME` and the NDK in
  `ANDROID_NDK`, and talk to the device named by `ANDROID_SERIAL` (default
  `emulator-5554`). Hardware rendering needs more ([gpu/README.md](gpu/README.md)).
- The firmware: the IPSW of iOS 27.2.1 (24B156) for iPhone14,7. The app downloads the
  parts of it that it uses from Apple's servers. It is Apple's software, under Apple's
  license; complying with that license is up to you.

## Getting started

Download the latest `iDroid-*.apk` from [Releases](https://github.com/tiann/iDroid/releases)
(built with hardware rendering), install it and open it. Until the device is set up, the
app opens a first-run guide (`SetupActivity`) that:

1. checks the processor, kernel, memory and free storage, and probes the GPU;
2. has the user lift Android's limit on an app's child processes ("phantom processes": 32
   by default, a boot has hundreds; Developer options from Android 13, ADB on 12) and
   allow background running;
3. downloads the firmware's three members it needs (the device tree, the System volume and
   the OS cryptex, about 11 GB) from Apple's CDN with HTTP ranges, resumable and checked
   against the archive's CRCs, into `files/firmware/`;
4. makes the root with `tools/fwprep` (Go, packed as `libfwprep.so`): it reads the APFS
   images straight out of the AEA archives (the key from the URL Apple puts in them),
   unpacks the System volume and the OS cryptex, prepares the shared cache, writes the
   IOKit registry and makes the Data volume, about two minutes on a phone.

Then it boots iOS. The first boot of a new Data volume is the phone's first boot after a
restore, and takes minutes at the Apple logo with a progress bar. Later boots take under
a minute and end at the Home Screen: there is no lock screen (the Android device has its
own), the screen stays on, and the side button does not lock. iOS keeps running while the
app is in the background; force-stopping the app ends it.

### Building

To build the app yourself:

```sh
scripts/build.sh            # ikernel                -> build/android/ikernel
scripts/build-audio.sh      # the speaker's driver   -> build/guest-audio
scripts/build-dns.sh        # DNS for Network.framework -> build/guest-dns
scripts/build-installer.sh  # the IPA installer      -> build/guest-installer
scripts/build-apk.sh        # the Android app        -> build/apk/idroid.apk
```

`build-apk.sh` also builds `tools/fwprep` for Android (with Go) and packs what is built of
the rest; without a part it says what the app will lack. With `scripts/gpu-sources.sh` and
`scripts/build-gpu.sh` run before, the app draws with the GPU
([Hardware rendering](#hardware-rendering)).

### From a computer

`scripts/demo.sh` installs the app over adb and opens it; `scripts/demo.sh stop` stops
iOS and the app. Where the app has no root yet, it puts a firmware staged by hand into
the app: the System volume is copied from `/data/local/tmp/idroid/root` (the app is
debuggable, so `run-as` can write its data directory) and a new Data volume is made from
`work/rootfs/private/var`. Every run writes the IOKit registry from
`work/fw/dt/d27ap.dtree` and brings the Data volume's preparation (`fwprep data`) up to
date. It also lifts the child-process limit with `device_config`; that setting is the
device's and stays.
`demo.sh` leaves `files/setup-by-script` beside the root, and the app then boots without
the guide; `files/setup-ignore-space` lets the guide go on without the free storage it
asks for.

Some scripts also read the firmware on the computer, under `work/` (git-ignored):

| Path | What | Used by |
| --- | --- | --- |
| `work/fw/24B156-iPhone14,7/…/dyld_shared_cache_arm64e*` | the shared cache as it is in the IPSW | `scripts/sym.sh`, `scripts/build-gpu.sh` |
| `work/cache/24B156/` | the prepared cache: `build/host/fwprep cache -from CACHE_DIR work/cache/24B156` (`scripts/build-fwprep.sh host` builds it) | `fwprep cache -patch-only` |
| `work/fw/dt/d27ap.dtree` | the phone's device tree | `scripts/boot.sh`, `scripts/demo.sh` |
| `work/rootfs/` | the root file system, unpacked | `scripts/demo.sh` with a staged root |

`fwprep ls`, `fwprep extract` and `fwprep decrypt` read the IPSW's AEA archives and
APFS images on the computer as well; [`ipsw`](https://github.com/blacktop/ipsw) does too.

## Hardware rendering

On a phone whose GPU can do it iOS draws with that GPU: its Metal goes through
[reims-vgpu](https://github.com/steelbrain/reims-vgpu) to Vulkan, and the frames reach
the screen without a copy, at the screen's refresh rate. An app built after
`scripts/gpu-sources.sh` (fetches and patches the sources) and `scripts/build-gpu.sh`
carries the GPU's host and starts it itself; without them, or on a device without such
a GPU, iOS draws on the CPU. What the parts are, how to build, boot, test and measure
is in [gpu/README.md](gpu/README.md).

## The app

`app/` (package `dev.idroid.panel`, plain Java, built without Gradle) shows the panel on
the whole screen, under Android's hidden system bars and around a camera cutout; where
the screen's shape is not the panel's, the panel is as large as fits. There are no
buttons on it: the Android volume keys are the phone's, and with no lock screen the side
button has nothing to do (should iOS turn the panel off, a touch presses it). Swipes from
the screen's edges reach iOS as its own edge swipes (Home, Control Center); Android shows
its bars over the picture for a moment when one starts there.

What iOS plays on its speaker, the app plays (`AudioLink.java`, an `AudioTrack`), while
it is on screen. iOS sets its own volume with the volume keys; Android's media volume
applies on top of it.

While iOS has no picture to show, the panel shows the project's own: an Android robot
with an apple on its belly, iOS inside Android. `BootAnimation.java` animates it (the
robot tips its head open like a lid, the apple hops in), but the animation is switched
off for now (`PanelView.ANIMATE`), because redrawing the screen sixty times a second
takes the processors iOS is booting on. The launcher icon is the same picture;
`tools/gen_logo.py` writes its vectors and `assets/idroid-logo.svg`.

An `.ipa` shared to the app or opened with it from Android ("Install in iOS") is
installed in iOS and shows on the last Home Screen page. `Installer.java` unpacks the
`.app` into an inbox in the root; a daemon inside iOS (`guest/installer`, the launchd job
`dev.idroid.installd`) makes its containers, moves it in and has the app database rebuilt.
Only apps whose code is not encrypted run: an App Store download is encrypted, a build of
one's own is not.

iOS's log: `adb shell run-as dev.idroid.panel cat files/ikernel.log`.

## Development

```sh
scripts/build-guest.sh      # tests/guest -> build/guest (needs the iOS SDK)
scripts/run.sh --log missing /usr/local/bin/foundation   # one guest program under ikernel
scripts/test-guest.sh       # every self-checking test, guest and host side
scripts/test-audio.sh       # boots iOS, plays a tone in it, and listens for it on the audio link
scripts/boot.sh [options]   # boots iOS as adb's shell user, outside the app
scripts/sym.sh 0x18053efd8  # guest address -> symbol in the firmware's cache
```

Two places on a device can hold the firmware, and the scripts take either
(`IDROID_TARGET`, `scripts/device.sh`): `shell`, the default, is `/data/local/tmp/idroid`,
run as adb's shell user; `app` is the app's own data, reached as the app's user with
`run-as`. One is enough, and the firmware is 28 GB: on a device that has the app's, the
tests run on it, beside the app's system and without ending it:

```sh
IDROID_TARGET=app scripts/run.sh /usr/local/bin/foundation
IDROID_TARGET=app scripts/test-guest.sh
```

There this build's `ikernel` is put into the app's `files/dev` and run from it, with a
scratch directory of its own (`run-as` may execute the app's files, which the app itself
may not): a change needs no new package to be tried. The app's system takes ikernel
options from `files/ikernel.args`, one argument a line, at its next boot.

`scripts/boot.sh` runs the same system from `/data/local/tmp/idroid` as the shell user,
where logs are within reach and any `ikernel` option can be given:

| Option | |
| --- | --- |
| `--log trap,missing,load,vm,path,enter,caller,frames` | what to trace: every trap, unimplemented calls, images, memory, paths, trap entries, callers' stacks; `frames`: once a second, the swaps the display showed and how long each waited |
| `--only PROG,…` | limit detailed tracing, probes and `--guest-env` to these programs |
| `--guest-env K=V` | adds to the environment of the traced programs (`OS_ACTIVITY_DT_MODE=1` sends os_log to stderr) |
| `--probe ADDR[:HITS[:REG:OFF]]`, `--poke ADDR=INSN` | log registers at a guest address; patch an instruction |
| `--panel-port N` | the panel link's port (0: none) |
| `--scratch DIR` | where this run keeps its own state (the shared arena), for a guest run beside a booted system on the same root |
| `--gpu SOCKET`, `--gpu-not PROG`, `--gpu-record FILE` | hardware rendering: the GPU's host to carry Metal out ([gpu/README.md](gpu/README.md)); programs that get no GPU; answers from a device's record with no host |
| `--refresh HZ` | the panel's refresh rate (60): how often Core Animation draws at most, and what the app asks this phone's screen for |

Inside the app the same options go, one per line, into `files/ikernel.args`; a guest
program named in `files/ikernel.run` runs instead of launchd.

**Guest networking** uses Android sockets and the app’s network access. Guest apps and
background services can make outbound connections. The optional `idroid-dns` daemon
answers Network.framework address lookups through Android’s resolver (IPv4 only).
Network.framework sees a single interface. Network changes are not signalled yet.
WebKit Networking falls back to TCP for HTTPS. Its IPv4 UDP port 443 attempts via
`connectx` return `ENETUNREACH` because QUIC path migration requires NECP flow
registrations that the kernel does not yet provide.

**The panel link** (`kernel/hostlink.h`) is how the screen leaves `ikernel`: a TCP socket
on 127.0.0.1:27042 served by the process that owns the framebuffer (backboardd). Frames
(when the picture changes, at most 30 a second) and the panel's power state go out;
touches and button changes come in. The app is one client; `tools/panel.py` is another,
for the development machine:

```sh
adb forward tcp:27042 tcp:27042
tools/panel.py swipe 0.5 0.995 0.5 0.3 shot home.png
```

It serves several clients at once, the app among them. A client started before
backboardd is up (some twenty seconds into a boot) reaches nothing and hangs.

**The audio link** is the speaker's way out, a second socket on the next port (27043).
The driver in the phone's audio server (`guest/audio/idroid_audio.c`: an
AudioServerPlugIn with one output device, `Speaker`, the name the firmware's audio
routing knows the built-in speaker by) writes each cycle of mixed sound to
`/dev/idroid-audio`, a device only `ikernel` has; `ikernel` sends it to the link's client:
16-bit stereo at 48 kHz, only while something plays. `tools/panel.py listen out.wav 10`
records it on the development machine. Everything above the driver is the firmware's
own: audio sessions, routes, volume, mixing.

Things that cost time:

- The device's `grep` is toybox's: `a\|b` matches nothing, without a word. `grep -E 'a|b'`
  there (and `-a` on the logs), or pull the file and search it on the Mac.
- `adb shell kill -30 PID` (the host pid of a guest process) writes every guest thread's
  pc and frames to the log; `scripts/sym.sh` names the addresses. It stops the process for
  seconds.
- A guest's stderr and os_log reach the log only with `--log trap`, for the programs
  `--only` names.
- `scripts/run.sh` under the shell target ends the system booted there (they share the
  directory's arena); a guest run beside a booted system needs `--scratch`, as
  `scripts/test-gpu.sh` and `run.sh` under the app target do it.
- As the app's user, a walk over all of `/proc` takes eight seconds on a phone (every
  other user's process is refused, one by one): `ps -o pid= -u $(id -u)` first.
- A boot that is slow is usually waiting for a daemon that hangs or keeps dying, not
  working: look for what restarts, and for watchdogs at 10, 60, 240 and 300 seconds.
- The first boot of a new Data volume takes minutes (the migration, 49 system apps); with
  the app's window in front it takes three times as long on the emulator, where every
  frame of the progress bar crosses the panel link.
- This firmware's launchd takes its jobs from one cache, `/System/Library/xpc/launchd.plist`
  alone: a plist dropped into a LaunchDaemons directory is ignored. A test that must be a
  job is added to the cache for one boot (`scripts/test-audio.sh`).
- dyld refuses unsigned code in the root; an ad hoc signature (`codesign -s -`) is enough.

`scripts/prepare-data.sh` (run by `run.sh`, `boot.sh` and `demo.sh`) runs `fwprep data` on
the device, which makes what a restore leaves on a device: directories of the Data volume,
the persona manifest, a finished Setup Assistant, the daemons of missing hardware switched
off, and the disk, a sparse image that the firmware's own `newfs_apfs` formats as the APFS
container. The image is what `/dev/disk0s1` reads as (the boot-time `fsck` checks it); the
files themselves live in the root directory. It also switches the lock screen off
(SpringBoard's `SBDontLockEver`, as a managed preference of the user); with
`IDROID_LOCKSCREEN=1` in the environment the phone keeps it.

`tools/fwprep` is the one place each step of the firmware's preparation is written: the
app's install and the scripts run the same code. A new patch of the shared cache's code
goes into `codePatches` in `tools/fwprep/cache.go`; `fwprep cache -patch-only DIR` adds it
to a cache prepared before (`work/cache/24B156`, or a device's
`private/preboot/Cryptexes/OS/System/Library/Caches/com.apple.dyld`).

## Layout

| Path | What |
| --- | --- |
| `kernel/` | `ikernel` (C++20, static, Android arm64) |
| `kernel/entry.S`, `signals.cpp` | entering guest code; the signal path (x18 and TPIDR_EL0 switching) |
| `kernel/loader.cpp`, `commpage.cpp` | shared cache, dyld, executable, initial stack, commpages |
| `kernel/trap.cpp`, `bsd*.cpp`, `mach.cpp` | trap dispatch; BSD calls, sysctl, proc_info; Mach traps |
| `kernel/ipc.cpp`, `mig.cpp` | ports, rights, messages, port sets, timers; MIG routines of kernel objects |
| `kernel/threads.cpp`, `kevent.cpp` | pthreads, the workqueue, semaphores; kqueue, kevent, workloops |
| `kernel/proc.cpp`, `shm.cpp`, `vm.cpp`, `memobj.cpp` | processes; the shared arena and its locks; the guest address space; memory entries |
| `kernel/iokit.cpp`, `iosurface.cpp`, `hostlink.cpp` | IOKit registry and user clients (framebuffer, HID, keybag); IOSurface; the panel link and the audio link |
| `kernel/gen/` | trap and MIG routine names, generated from XNU's tables (`tools/gen_*_names.py`) |
| `fw/` | `isa_census.py` (which instructions the firmware's cache uses) |
| `tools/fwprep/` | the firmware's preparation (Go), on the device and on a computer alike: the images out of the AEA archives, the shared cache (`cache.go`), the IOKit registry from the device tree (`registry.go`), the Data volume (`data.go`); `scripts/build-fwprep.sh` builds it for Android and for this machine |
| `tools/` | also `panel.py` (panel and audio link client), `gen_logo.py` |
| `guest/audio/` | the speaker's driver, loaded by iOS's audio server (built with the iOS SDK, arm64e) |
| `guest/installer/` | the IPA installer's daemon inside iOS (`scripts/build-installer.sh`) |
| `gpu/` | hardware rendering: the GPU's host process, patches to reims-vgpu and metal2vulkan, the Metal bundle's build, tests ([gpu/README.md](gpu/README.md)) |
| `app/` | the Android app |
| `scripts/` | build, run, boot, demo, tests; `device.sh` says where iOS lives on the device (`IDROID_TARGET=shell` or `app`) |
| `tests/guest/` | test programs that run as iOS processes (built with the iOS SDK, arm64e) |
| `tests/host/` | tests of `ikernel`'s own parts, run on the device |
| `site/` | the website, [idroid.run](https://idroid.run/), published to GitHub Pages by `.github/workflows/site.yml` on a push to `main` |
| `spikes/p0probe.c` | checks what a host allows (seccomp traps, PAuth keys, …) |
| `work/` (ignored) | firmware, root file system, prepared cache; under `work/src`, Apple's open sources (for reference; `kernel/gen/` was made from the tables of [xnu](https://github.com/apple-oss-distributions/xnu) at `xnu-12377.1.9`) and the reims-vgpu and metal2vulkan working copies |
| `build/` (ignored) | everything built |

## Legal

iDroid is an independent project, not affiliated with or endorsed by Apple or Google.
iOS and iPhone are trademarks of Apple Inc.; Android is a trademark of Google LLC.

This repository contains no firmware and no code of Apple's. `kernel/gen/` holds names
of system calls and MIG routines taken from the tables in Apple's open-source XNU;
`gpu/bundle/compat/` declares a few calls and records as those sources give them, and
names one class of the firmware's IOGPU framework, for the link.

The Android robot in the app's icon and boot picture is reproduced or modified from work
created and shared by Google and used according to terms described in the
[Creative Commons 3.0 Attribution License](https://creativecommons.org/licenses/by/3.0/).
The apple is the project's own drawing.

## License

Copyright (C) 2026 the iDroid authors (each commit's author, in the git history).

iDroid is free software: you can redistribute it and/or modify it under the terms of the
GNU General Public License as published by the Free Software Foundation, either version 3
of the License, or (at your option) any later version ([LICENSE](LICENSE)). It is
distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even
the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. Each source
file names its license on its first line (`SPDX-License-Identifier`).

As section 7(e) of the GPL allows, the license grants no rights under trademark law to
the name "iDroid" or to the project's picture: a changed version takes a name and an icon
of its own ([TRADEMARKS.md](TRADEMARKS.md)).

Other people's work in the repository and in the app stays under its own license:

- `gpu/patches/` holds changes to reims-vgpu and metal2vulkan, which are their authors'
  under the GNU GPL (version 2 or later) or LGPL (version 3 or later); the patches, and
  `gpu/bundle/compat/` that the bundle's build uses, carry those licenses
  (`GPL-2.0-or-later OR LGPL-3.0-or-later`). The app carries the two built from their
  sources at the commits `scripts/gpu-sources.sh` pins, with these patches.
- `tools/fwprep/aea/` is blacktop's, under the MIT license
  ([its LICENSE](tools/fwprep/aea/LICENSE)).

Contributions are under the license of the files they change, signed off under the
Developer Certificate of Origin: [CONTRIBUTING.md](CONTRIBUTING.md).
