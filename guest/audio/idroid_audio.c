// SPDX-License-Identifier: GPL-3.0-or-later
#if __has_include(<CoreAudio/AudioServerPlugIn.h>)

// The phone's speaker, as the iOS audio server sees it: a CoreAudio server plug-in (the
// public AudioServerPlugIn interface) that audiomxd's HAL loads from
// /Library/Audio/Plug-Ins/HAL beside the firmware's own drivers. On a phone the built-in
// devices come from BuiltinAudioPlugin, over the kernel's IOAudio2 family; here there is no
// such hardware, and this driver stands for it: an output device, 48 kHz stereo, 16-bit.
//
// What the HAL mixes for the device is written, as it comes, to /dev/idroid-audio, which
// ikernel has in devfs and passes on to the host (kernel/hostlink.h): first what the
// samples are, then one write per IO cycle. The clock is the host's time; nothing paces
// the device but that.
//
// A second device stands for the phone's linear actuator. iOS synthesizes its haptics as
// audio and plays them on the device with the UID "Actuator": one channel, the waveform the
// motor is to follow. That goes to /dev/idroid-haptic, which ikernel connects to the app.
#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CFPlugInCOM.h>
#include <CoreFoundation/CoreFoundation.h>
#include <TargetConditionals.h>
#if defined(TARGET_OS_OSX) && TARGET_OS_OSX
#define IDROID_AUDIO_MAC 1
#include <CoreAudio/AudioHardware.h>
#else
#define IDROID_AUDIO_MAC 0
#include <CoreFoundation/CFPreferences.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <sys/mman.h>
#include "../../kernel/audio_shm.h"
#endif
#include <errno.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <os/log.h>
#include <poll.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <signal.h>
#include <stdatomic.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <string.h>
#include <unistd.h>

#if IDROID_AUDIO_MAC
enum { kObjPlugIn = kAudioObjectPlugInObject, kObjDevice = 2, kObjStream = 3, kObjVolume = 4, kObjMute = 5 };
enum { kSpeaker, kDeviceCount };
#else
enum { kObjPlugIn = kAudioObjectPlugInObject, kObjDevice = 2, kObjStream = 3, kObjActuator = 4, kObjActuatorStream = 5, kObjMic = 6, kObjMicStream = 7 };
enum { kSpeaker, kActuator, kMic, kDeviceCount };  // the devices, as the arrays below have them
#endif

#define kDeviceUID CFSTR("Speaker")
#if !IDROID_AUDIO_MAC
#define kActuatorUID CFSTR("Actuator")
#define kMicUID CFSTR("HPMic")
#define kMicName CFSTR("iPhone Microphone")
#endif
#define kSampleRate 48000.0
#define kChannels 2
#define kMaxSpeakerChannels 4
#define kBytesPerFrame (kChannels * 2)
// The device's clock: a time stamp every kPeriodFrames, counted from when IO started.
#define kPeriodFrames 4800
#if IDROID_AUDIO_MAC
#define kMinBufferFrames 64
#define kMaxBufferFrames 4096
#define kDefaultBufferFrames 512
#define kMinVolumeDB (-96.0f)
#define kMaxVolumeDB (0.0f)
#endif

static os_log_t gLog;
static AudioServerPlugInHostRef gHost;
static pthread_mutex_t gLock = PTHREAD_MUTEX_INITIALIZER;
static UInt32 gRefCount;
static UInt32 gIOClients[kDeviceCount];       // guarded by gLock
static UInt64 gAnchorHostTime[kDeviceCount];  // guarded by gLock: host time of sample 0
static UInt64 gPeriods[kDeviceCount];         // guarded by gLock: time stamps given so far
static Float64 gHostTicksPerFrame;
static int gSpeaker = -1;          // /dev/idroid-audio
#if !IDROID_AUDIO_MAC
static int gHaptic = -1;           // /dev/idroid-haptic, replaced under gLock
static atomic_bool gHapticGone = true;  // nobody is at its other end: the IO thread leaves it alone
static Float64 gNsPerTick;
static struct IdroidAudioShm* gMicShm = NULL;
#endif
static int gVolumeDev = -1;        // /dev/idroid-volume: guest volume, one record a change
#if IDROID_AUDIO_MAC
static float gVolume = 0.75f;      // guarded by gLock: macOS HAL volume scalar (0..1)
static atomic_bool gMuted = false;
static UInt32 gBufferFrames = kDefaultBufferFrames;  // guarded by gLock
#else
static float gVolume = -1;         // what iOS has; -1 until the first reading
#endif

#if IDROID_AUDIO_MAC
// macOS coreaudiod mixes natively in interleaved 32-bit float; DoIOOperation converts to
// 16-bit signed PCM before writing to /dev/idroid-audio.
static const AudioStreamBasicDescription kFormat = {
    .mSampleRate = kSampleRate,
    .mFormatID = kAudioFormatLinearPCM,
    .mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked,
    .mBytesPerPacket = kChannels * 4,
    .mFramesPerPacket = 1,
    .mBytesPerFrame = kChannels * 4,
    .mChannelsPerFrame = kChannels,
    .mBitsPerChannel = 32,
};
#else
// iPad speaker DSP graphs (speaker_general) output 4 channels (two stereo pairs); iPhone uses 2.
// The host audio link always carries 2-channel stereo PCM, so 4-channel output is downmixed
// to stereo in DoIOOperation.
static UInt32 gSpeakerChannels = kChannels;
static AudioStreamBasicDescription gSpeakerFormat = {
    .mSampleRate = kSampleRate,
    .mFormatID = kAudioFormatLinearPCM,
    .mFormatFlags = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked,
    .mBytesPerPacket = kBytesPerFrame,
    .mFramesPerPacket = 1,
    .mBytesPerFrame = kBytesPerFrame,
    .mChannelsPerFrame = kChannels,
    .mBitsPerChannel = 16,
};

static pthread_once_t gSpeakerFormatOnce = PTHREAD_ONCE_INIT;

static void init_speaker_format(void) {
  char machine[64] = {0};
  size_t len = sizeof machine - 1;
  if (sysctlbyname("hw.machine", machine, &len, NULL, 0) == 0 && strncmp(machine, "iPad", 4) == 0) {
    gSpeakerChannels = 4;
    gSpeakerFormat.mChannelsPerFrame = 4;
    gSpeakerFormat.mBytesPerFrame = 4 * 2;
    gSpeakerFormat.mBytesPerPacket = 4 * 2;
  }
}

static const AudioStreamBasicDescription* speaker_format(void) {
  pthread_once(&gSpeakerFormatOnce, init_speaker_format);
  return &gSpeakerFormat;
}

static const AudioStreamBasicDescription kMicFormat = {
    .mSampleRate = kSampleRate,
    .mFormatID = kAudioFormatLinearPCM,
    .mFormatFlags = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked,
    .mBytesPerPacket = kBytesPerFrame,
    .mFramesPerPacket = 1,
    .mBytesPerFrame = kBytesPerFrame,
    .mChannelsPerFrame = kChannels,
    .mBitsPerChannel = 16,
};

static void remap_mic_locked(bool force_reopen) {
  if (gMicShm && !force_reopen) return;
  int fd = open("/dev/idroid-mic", O_RDWR | O_CLOEXEC);
  if (fd < 0) return;
  void* m = mmap(NULL, sizeof(struct IdroidAudioShm), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  close(fd);
  if (m != MAP_FAILED && m != NULL) {
    struct IdroidAudioShm* shm = (struct IdroidAudioShm*)m;
    if (shm->magic == IDROID_AUDIO_SHM_MAGIC) {
      struct IdroidAudioShm* old = gMicShm;
      gMicShm = shm;
      if (old) munmap(old, sizeof(struct IdroidAudioShm));
    } else {
      munmap(m, sizeof(struct IdroidAudioShm));
    }
  }
}

// The actuator's: the same but for its one channel.
static const AudioStreamBasicDescription kActuatorFormat = {
    .mSampleRate = kSampleRate,
    .mFormatID = kAudioFormatLinearPCM,
    .mFormatFlags = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked,
    .mBytesPerPacket = 2,
    .mFramesPerPacket = 1,
    .mBytesPerFrame = 2,
    .mChannelsPerFrame = 1,
    .mBitsPerChannel = 16,
};
#endif

static const char* fourcc(UInt32 v, char out[5]) {
  for (int i = 0; i < 4; ++i) {
    char c = (char)(v >> (24 - 8 * i));
    out[i] = (c >= 32 && c < 127) ? c : '.';
  }
  out[4] = 0;
  return out;
}

// ---- the system volume ----

// The volume the HUD shows is MediaExperience's, not the HAL's: measured with a probe, the
// audio server reads a control's class and never its level, and the scalar lives in
// com.apple.mediaexperience's 'volumes' -> 'Speaker~Speaker' -> 'Audio/Video'. A record goes
// to /dev/idroid-volume when it changes, and the app sets the phone's media volume to it.
#define kVolumeMagic 0x4C564449  // 'IDVL'

static void volume_report(float v) {
  if (gVolumeDev < 0) return;
  uint8_t r[8];
  uint32_t magic = kVolumeMagic;
  memcpy(r, &magic, sizeof magic);
  memcpy(r + 4, &v, sizeof v);
  write(gVolumeDev, r, sizeof r);  // SIGPIPE is ignored below: a host that went is EPIPE
}

#if IDROID_AUDIO_MAC
static float clamp_scalar(float s) {
  if (s < 0.0f) return 0.0f;
  if (s > 1.0f) return 1.0f;
  return s;
}

static float scalar_to_db(float s) {
  return kMinVolumeDB + clamp_scalar(s) * (kMaxVolumeDB - kMinVolumeDB);
}

static float db_to_scalar(float db) {
  if (db <= kMinVolumeDB) return 0.0f;
  if (db >= kMaxVolumeDB) return 1.0f;
  return (db - kMinVolumeDB) / (kMaxVolumeDB - kMinVolumeDB);
}

static void notify_volume_changed(void) {
  if (!gHost) return;
  static const AudioObjectPropertyAddress addrs[2] = {
      {kAudioLevelControlPropertyScalarValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
      {kAudioLevelControlPropertyDecibelValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
  };
  gHost->PropertiesChanged(gHost, kObjVolume, 2, addrs);
}

static void notify_mute_changed(void) {
  if (!gHost) return;
  static const AudioObjectPropertyAddress addr = {
      kAudioBooleanControlPropertyValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
  gHost->PropertiesChanged(gHost, kObjMute, 1, &addr);
}

// Event-driven: waits on /dev/idroid-volume for host (Android) volume changes and reflects
// them to coreaudiod via PropertiesChanged without polling.
static void* volume_reader(void* arg) {
  (void)arg;
  while (gVolumeDev >= 0) {
    struct pollfd p = {gVolumeDev, POLLIN, 0};
    int ready = poll(&p, 1, -1);
    if (ready < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (p.revents & (POLLHUP | POLLERR | POLLNVAL)) break;
    if (ready > 0 && (p.revents & POLLIN)) {
      uint8_t r[8];
      ssize_t n = read(gVolumeDev, r, sizeof r);
      if (n == (ssize_t)sizeof r) {
        uint32_t magic;
        float v;
        memcpy(&magic, r, 4);
        memcpy(&v, r + 4, 4);
        if (magic == kVolumeMagic && v >= 0.0f && v <= 1.0f) {
          bool changed = false;
          pthread_mutex_lock(&gLock);
          float d = v > gVolume ? v - gVolume : gVolume - v;
          if (d > 0.002f) {
            gVolume = v;
            changed = true;
          }
          pthread_mutex_unlock(&gLock);
          if (changed) notify_volume_changed();
        }
      }
    }
  }
  return NULL;
}
#else
#define kVolumeDomain CFSTR("com.apple.mediaexperience")
#define kVolumeDeviceKey CFSTR("Speaker~Speaker")
#define kVolumeValueKey CFSTR("Audio/Video")

static float system_volume(void) {
  CFPropertyListRef volumes = CFPreferencesCopyAppValue(CFSTR("volumes"), kVolumeDomain);
  float out = -1;
  if (volumes && CFGetTypeID(volumes) == CFDictionaryGetTypeID()) {
    CFTypeRef device = CFDictionaryGetValue(volumes, kVolumeDeviceKey);
    if (device && CFGetTypeID(device) == CFDictionaryGetTypeID()) {
      CFTypeRef value = CFDictionaryGetValue(device, kVolumeValueKey);
      if (value && CFGetTypeID(value) == CFNumberGetTypeID()) {
        double d = -1;
        if (CFNumberGetValue(value, kCFNumberFloat64Type, &d)) out = (float)d;  // the plist's precision
      }
    }
  }
  if (volumes) CFRelease(volumes);
  return out;
}

// Setting it is MediaExperience's too: the preference file alone is mediaserverd's to write.
static id gAVController;
static bool gAVTried;

static bool av_ready(void) {
  if (gAVTried) return gAVController != NULL;
  gAVTried = true;
  if (!dlopen("/System/Library/PrivateFrameworks/MediaExperience.framework/MediaExperience", RTLD_LAZY)) return false;
  Class cls = objc_getClass("AVSystemController");
  if (!cls) return false;
  gAVController = ((id(*)(id, SEL))objc_msgSend)((id)cls, sel_registerName("sharedAVSystemController"));
  return gAVController != NULL;
}

static void system_volume_set(float v) {
  if (!av_ready()) return;
  ((void(*)(id, SEL, float, id))objc_msgSend)(gAVController, sel_registerName("setVolumeTo:forCategory:"), v,
                                              (id)CFSTR("Audio/Video"));
}

// The app that plays the haptics comes and goes with the screen: the device is opened as iOS
// starts the actuator, and tried again while it runs, which can be for as long as a game does.
static void haptic_open(void) {  // holds gLock
  if (gHaptic >= 0) close(gHaptic);
  gHaptic = open("/dev/idroid-haptic", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
  atomic_store(&gHapticGone, gHaptic < 0);
}

static void haptic_retry(void) {
  pthread_mutex_lock(&gLock);
  if (gIOClients[kActuator] && atomic_load(&gHapticGone)) haptic_open();
  pthread_mutex_unlock(&gLock);
}

// Half a second's pace: the HUD and the players change it, no notification comes to a HAL
// plug-in.
static void* volume_reader(void* arg) {
  (void)arg;
  while (true) {
    haptic_retry();
    if (gVolumeDev >= 0) {
      struct pollfd p = {gVolumeDev, POLLIN, 0};
      int ready = poll(&p, 1, 500);  // half a second's pace for the preference too
      if (ready < 0) {
        if (errno == EINTR) continue;
        break;
      }
      if (ready > 0 && (p.revents & POLLIN)) {
        uint8_t r[8];
        ssize_t n = read(gVolumeDev, r, sizeof r);
        if (n == (ssize_t)sizeof r) {
          uint32_t magic;
          float v;
          memcpy(&magic, r, 4);
          memcpy(&v, r + 4, 4);
          if (magic == kVolumeMagic && v >= 0 && v <= 1) {
            float d = v > gVolume ? v - gVolume : gVolume - v;
            if (gVolume < 0 || d > 0.002f) {
              gVolume = v;
              system_volume_set(v);  // iOS's own volume, the HUD's included
            }
          }
        }
      }
    } else {
      struct timespec ts = {0, 500 * 1000 * 1000};
      nanosleep(&ts, NULL);
    }
    float v = system_volume();
    if (v < 0) continue;
    float d = v > gVolume ? v - gVolume : gVolume - v;
    if (gVolume < 0 || d > 0.002f) {
      gVolume = v;
      volume_report(v);  // the phone follows
    }
  }
  return NULL;
}
#endif

// ---- properties ----

// One value of a fixed size.
#define PUT(type, value)                                                \
  do {                                                                  \
    *outSize = sizeof(type);                                            \
    if (out) {                                                          \
      if (inSize < sizeof(type)) return kAudioHardwareBadPropertySizeError; \
      *(type*)out = (value);                                            \
    }                                                                   \
    return kAudioHardwareNoError;                                       \
  } while (0)

// An array: all of it is the size; as many items as fit are given.
static OSStatus put_array(const void* items, UInt32 count, UInt32 item_size, UInt32 inSize, UInt32* outSize, void* out) {
  if (!out) {
    *outSize = count * item_size;
    return kAudioHardwareNoError;
  }
  UInt32 n = inSize / item_size;
  if (n > count) n = count;
  memcpy(out, items, (size_t)n * item_size);
  *outSize = n * item_size;
  return kAudioHardwareNoError;
}

// The value of a property, or with out == NULL its size; kAudioHardwareUnknownPropertyError
// for what the object does not have.
static OSStatus property(AudioObjectID object, const AudioObjectPropertyAddress* a, UInt32 qualifierSize,
                         const void* qualifier, UInt32 inSize, UInt32* outSize, void* out) {
  const bool output_side = a->mScope == kAudioObjectPropertyScopeGlobal || a->mScope == kAudioObjectPropertyScopeOutput;
  const bool input_side = a->mScope == kAudioObjectPropertyScopeGlobal || a->mScope == kAudioObjectPropertyScopeInput;
#if IDROID_AUDIO_MAC
  static const AudioObjectID kDevices[kDeviceCount] = {kObjDevice};
  static const AudioObjectID kOwned[3] = {kObjStream, kObjVolume, kObjMute};
  static const AudioObjectID kControls[2] = {kObjVolume, kObjMute};
  const int index = kSpeaker;
  const CFStringRef uid = kDeviceUID;
  const AudioStreamBasicDescription* format = &kFormat;
  const UInt32 channels = format->mChannelsPerFrame;
  const AudioObjectID device[1] = {kObjDevice};
  const AudioObjectID stream[1] = {kObjStream};
#else
  static const AudioObjectID kDevices[kDeviceCount] = {kObjDevice, kObjActuator, kObjMic};
  const int index = (object == kObjMic || object == kObjMicStream) ? kMic :
                    (object == kObjActuator || object == kObjActuatorStream) ? kActuator : kSpeaker;
  const CFStringRef uid = index == kMic ? kMicUID : (index == kActuator ? kActuatorUID : kDeviceUID);
  const AudioStreamBasicDescription* format = index == kMic ? &kMicFormat :
                                              (index == kActuator ? &kActuatorFormat : speaker_format());
  const UInt32 channels = format->mChannelsPerFrame;
  const AudioObjectID device[1] = {index == kMic ? kObjMic : (index == kActuator ? kObjActuator : kObjDevice)};
  const AudioObjectID stream[1] = {index == kMic ? kObjMicStream : (index == kActuator ? kObjActuatorStream : kObjStream)};
#endif
  switch (object) {
    case kObjPlugIn:
      switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: PUT(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass: PUT(AudioClassID, kAudioPlugInClassID);
        case kAudioObjectPropertyOwner: PUT(AudioObjectID, kAudioObjectUnknown);
        case kAudioObjectPropertyManufacturer: PUT(CFStringRef, CFSTR("iDroid"));
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyDeviceList:
          return put_array(kDevices, kDeviceCount, sizeof(AudioObjectID), inSize, outSize, out);
        case kAudioPlugInPropertyBoxList: return put_array(kDevices, 0, sizeof(AudioObjectID), inSize, outSize, out);
        case kAudioPlugInPropertyTranslateUIDToBox: PUT(AudioObjectID, kAudioObjectUnknown);
        case kAudioPlugInPropertyTranslateUIDToDevice: {
          CFStringRef wanted = qualifierSize == sizeof(CFStringRef) && qualifier ? *(CFStringRef*)qualifier : NULL;
          AudioObjectID found = kAudioObjectUnknown;
          if (wanted && CFEqual(wanted, kDeviceUID)) found = kObjDevice;
#if !IDROID_AUDIO_MAC
          if (wanted && CFEqual(wanted, kActuatorUID)) found = kObjActuator;
          if (wanted && CFEqual(wanted, kMicUID)) found = kObjMic;
#endif
          PUT(AudioObjectID, found);
        }
        case kAudioPlugInPropertyResourceBundle: PUT(CFStringRef, CFSTR(""));
      }
      break;
    case kObjDevice:
#if !IDROID_AUDIO_MAC
    case kObjActuator:
    case kObjMic:
#endif
      switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: PUT(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass: PUT(AudioClassID, kAudioDeviceClassID);
        case kAudioObjectPropertyOwner: PUT(AudioObjectID, kObjPlugIn);
#if IDROID_AUDIO_MAC
        case kAudioObjectPropertyName: PUT(CFStringRef, CFSTR("iDroid Speakers"));
#else
        case kAudioObjectPropertyName: PUT(CFStringRef, index == kMic ? kMicName : uid);
#endif
        case kAudioObjectPropertyManufacturer: PUT(CFStringRef, CFSTR("iDroid"));
        case kAudioDevicePropertyDeviceUID: PUT(CFStringRef, uid);
        case kAudioDevicePropertyModelUID: PUT(CFStringRef, CFSTR("iDroidAudio"));
        case kAudioDevicePropertyTransportType: PUT(UInt32, kAudioDeviceTransportTypeBuiltIn);
        case kAudioDevicePropertyRelatedDevices: return put_array(device, 1, sizeof(AudioObjectID), inSize, outSize, out);
        case kAudioDevicePropertyClockDomain: PUT(UInt32, 0);
        case kAudioDevicePropertyDeviceIsAlive: PUT(UInt32, 1);
        case kAudioDevicePropertyDeviceIsRunning: {
          pthread_mutex_lock(&gLock);
          UInt32 running = gIOClients[index] > 0;
          pthread_mutex_unlock(&gLock);
          PUT(UInt32, running);
        }
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
#if IDROID_AUDIO_MAC
          PUT(UInt32, output_side && index == kSpeaker);
#else
          PUT(UInt32, (index == kSpeaker && output_side) || (index == kMic && input_side));
#endif
        case kAudioDevicePropertyLatency:
        case kAudioDevicePropertySafetyOffset: PUT(UInt32, 0);
#if IDROID_AUDIO_MAC
        case kAudioObjectPropertyOwnedObjects:
          return put_array(kOwned, output_side ? 3 : 0, sizeof(AudioObjectID), inSize, outSize, out);
        case kAudioDevicePropertyStreams:
          return put_array(stream, output_side ? 1 : 0, sizeof(AudioObjectID), inSize, outSize, out);
        case kAudioObjectPropertyControlList:
          return put_array(kControls, output_side ? 2 : 0, sizeof(AudioObjectID), inSize, outSize, out);
        case kAudioDevicePropertyBufferFrameSize: {
          pthread_mutex_lock(&gLock);
          UInt32 frames = gBufferFrames;
          pthread_mutex_unlock(&gLock);
          PUT(UInt32, frames);
        }
        case kAudioDevicePropertyBufferFrameSizeRange: {
          static const AudioValueRange kRange = {(Float64)kMinBufferFrames, (Float64)kMaxBufferFrames};
          PUT(AudioValueRange, kRange);
        }
        case kAudioDevicePropertyClockIsStable: PUT(UInt32, 1);
#else
        case kAudioObjectPropertyOwnedObjects:
        case kAudioDevicePropertyStreams:
          return put_array(stream, (index == kMic ? input_side : output_side) ? 1 : 0, sizeof(AudioObjectID), inSize, outSize, out);
        case kAudioObjectPropertyControlList: return put_array(stream, 0, sizeof(AudioObjectID), inSize, outSize, out);
#endif
        case kAudioDevicePropertyNominalSampleRate: PUT(Float64, kSampleRate);
        case kAudioDevicePropertyAvailableNominalSampleRates: {
          static const AudioValueRange kRates[1] = {{kSampleRate, kSampleRate}};
          return put_array(kRates, 1, sizeof(AudioValueRange), inSize, outSize, out);
        }
        case kAudioDevicePropertyIsHidden: PUT(UInt32, 0);
        case kAudioDevicePropertyZeroTimeStampPeriod: PUT(UInt32, kPeriodFrames);
        case kAudioDevicePropertyPreferredChannelsForStereo: {
          const UInt32 kLeftRight[2] = {1, channels >= 2 ? 2 : 1};
          *outSize = sizeof kLeftRight;
          if (out) {
            if (inSize < sizeof kLeftRight) return kAudioHardwareBadPropertySizeError;
            memcpy(out, kLeftRight, sizeof kLeftRight);
          }
          return kAudioHardwareNoError;
        }
        case kAudioDevicePropertyPreferredChannelLayout: {
          const UInt32 size = offsetof(AudioChannelLayout, mChannelDescriptions) + channels * sizeof(AudioChannelDescription);
          *outSize = size;
          if (out) {
            if (inSize < size) return kAudioHardwareBadPropertySizeError;
            AudioChannelLayout* layout = out;
            memset(layout, 0, size);
            layout->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
            layout->mNumberChannelDescriptions = channels;
            if (channels == 1) {
              layout->mChannelDescriptions[0].mChannelLabel = kAudioChannelLabel_Mono;
            } else {
              static const AudioChannelLabel kLabels[kMaxSpeakerChannels] = {
                  kAudioChannelLabel_Left,
                  kAudioChannelLabel_Right,
                  kAudioChannelLabel_LeftSurround,
                  kAudioChannelLabel_RightSurround,
              };
              for (UInt32 i = 0; i < channels && i < kMaxSpeakerChannels; ++i)
                layout->mChannelDescriptions[i].mChannelLabel = kLabels[i];
            }
          }
          return kAudioHardwareNoError;
        }
      }
      break;
    case kObjStream:
#if !IDROID_AUDIO_MAC
    case kObjActuatorStream:
    case kObjMicStream:
#endif
      switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: PUT(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass: PUT(AudioClassID, kAudioStreamClassID);
        case kAudioObjectPropertyOwner: PUT(AudioObjectID, device[0]);
        case kAudioObjectPropertyOwnedObjects: return put_array(stream, 0, sizeof(AudioObjectID), inSize, outSize, out);
        case kAudioStreamPropertyIsActive: PUT(UInt32, 1);
#if IDROID_AUDIO_MAC
        case kAudioStreamPropertyDirection: PUT(UInt32, 0);
#else
        case kAudioStreamPropertyDirection: PUT(UInt32, index == kMic ? 1 : 0);
#endif
        case kAudioStreamPropertyTerminalType:
#if IDROID_AUDIO_MAC
          PUT(UInt32, kAudioStreamTerminalTypeSpeaker);
#else
          PUT(UInt32, index == kMic ? kAudioStreamTerminalTypeMicrophone :
                      (index == kActuator ? kAudioStreamTerminalTypeUnknown : kAudioStreamTerminalTypeSpeaker));
#endif
        case kAudioStreamPropertyStartingChannel: PUT(UInt32, 1);
        case kAudioStreamPropertyLatency: PUT(UInt32, 0);
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat: PUT(AudioStreamBasicDescription, *format);
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats: {
          const AudioStreamRangedDescription kFormats[1] = {{*format, {kSampleRate, kSampleRate}}};
          return put_array(kFormats, 1, sizeof(AudioStreamRangedDescription), inSize, outSize, out);
        }
      }
      break;
#if IDROID_AUDIO_MAC
    case kObjVolume:
      switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: PUT(AudioClassID, kAudioLevelControlClassID);
        case kAudioObjectPropertyClass: PUT(AudioClassID, kAudioVolumeControlClassID);
        case kAudioObjectPropertyOwner: PUT(AudioObjectID, kObjDevice);
        case kAudioObjectPropertyOwnedObjects: return put_array(stream, 0, sizeof(AudioObjectID), inSize, outSize, out);
        case kAudioControlPropertyScope: PUT(AudioObjectPropertyScope, kAudioObjectPropertyScopeOutput);
        case kAudioControlPropertyElement: PUT(AudioObjectPropertyElement, kAudioObjectPropertyElementMain);
        case kAudioLevelControlPropertyScalarValue: {
          pthread_mutex_lock(&gLock);
          Float32 v = gVolume;
          pthread_mutex_unlock(&gLock);
          PUT(Float32, v);
        }
        case kAudioLevelControlPropertyDecibelValue: {
          pthread_mutex_lock(&gLock);
          Float32 db = scalar_to_db(gVolume);
          pthread_mutex_unlock(&gLock);
          PUT(Float32, db);
        }
        case kAudioLevelControlPropertyDecibelRange: {
          static const AudioValueRange kRange = {(Float64)kMinVolumeDB, (Float64)kMaxVolumeDB};
          PUT(AudioValueRange, kRange);
        }
        case kAudioLevelControlPropertyConvertScalarToDecibels: {
          *outSize = sizeof(Float32);
          if (out) {
            if (inSize < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
            *(Float32*)out = scalar_to_db(*(const Float32*)out);
          }
          return kAudioHardwareNoError;
        }
        case kAudioLevelControlPropertyConvertDecibelsToScalar: {
          *outSize = sizeof(Float32);
          if (out) {
            if (inSize < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
            *(Float32*)out = db_to_scalar(*(const Float32*)out);
          }
          return kAudioHardwareNoError;
        }
      }
      break;
    case kObjMute:
      switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: PUT(AudioClassID, kAudioBooleanControlClassID);
        case kAudioObjectPropertyClass: PUT(AudioClassID, kAudioMuteControlClassID);
        case kAudioObjectPropertyOwner: PUT(AudioObjectID, kObjDevice);
        case kAudioObjectPropertyOwnedObjects: return put_array(stream, 0, sizeof(AudioObjectID), inSize, outSize, out);
        case kAudioControlPropertyScope: PUT(AudioObjectPropertyScope, kAudioObjectPropertyScopeOutput);
        case kAudioControlPropertyElement: PUT(AudioObjectPropertyElement, kAudioObjectPropertyElementMain);
        case kAudioBooleanControlPropertyValue: PUT(UInt32, atomic_load(&gMuted) ? 1 : 0);
      }
      break;
#endif
    default:
      return kAudioHardwareBadObjectError;
  }
  return kAudioHardwareUnknownPropertyError;
}

static bool settable(AudioObjectID object, AudioObjectPropertySelector selector) {
#if IDROID_AUDIO_MAC
  if (object == kObjDevice)
    return selector == kAudioDevicePropertyNominalSampleRate || selector == kAudioDevicePropertyBufferFrameSize;
  if (object == kObjStream)
    return selector == kAudioStreamPropertyIsActive || selector == kAudioStreamPropertyVirtualFormat ||
           selector == kAudioStreamPropertyPhysicalFormat;
  if (object == kObjVolume)
    return selector == kAudioLevelControlPropertyScalarValue || selector == kAudioLevelControlPropertyDecibelValue;
  if (object == kObjMute) return selector == kAudioBooleanControlPropertyValue;
#else
  if (object == kObjDevice || object == kObjActuator || object == kObjMic) return selector == kAudioDevicePropertyNominalSampleRate;
  if (object == kObjStream || object == kObjActuatorStream || object == kObjMicStream)
    return selector == kAudioStreamPropertyIsActive || selector == kAudioStreamPropertyVirtualFormat ||
           selector == kAudioStreamPropertyPhysicalFormat;
#endif
  return false;
}

// What the server asks for and the device does not have, once each: how to learn what the
// layers above (Virtual Audio) expect of a built-in device.
static void note_unknown(AudioObjectID object, const AudioObjectPropertyAddress* a) {
  static UInt32 seen[64][2];
  static int count;
  pthread_mutex_lock(&gLock);
  bool is_new = count < 64;
  for (int i = 0; i < count && is_new; ++i) is_new = !(seen[i][0] == object && seen[i][1] == a->mSelector);
  if (is_new) {
    seen[count][0] = object;
    seen[count++][1] = a->mSelector;
  }
  pthread_mutex_unlock(&gLock);
  char sel[5], scope[5];
  if (is_new)
    os_log_debug(gLog, "object %u has no property '%{public}s' (scope '%{public}s', element %u)", object,
           fourcc(a->mSelector, sel), fourcc(a->mScope, scope), a->mElement);
}

static Boolean HasProperty(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client,
                           const AudioObjectPropertyAddress* address) {
  UInt32 size = 0;
  bool has = property(object, address, 0, NULL, 0, &size, NULL) == kAudioHardwareNoError;
  if (!has) note_unknown(object, address);
  return has;
}

static OSStatus IsPropertySettable(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client,
                                   const AudioObjectPropertyAddress* address, Boolean* outIsSettable) {
  UInt32 size = 0;
  OSStatus err = property(object, address, 0, NULL, 0, &size, NULL);
  if (err == kAudioHardwareNoError) *outIsSettable = settable(object, address->mSelector);
  return err;
}

static OSStatus GetPropertyDataSize(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client,
                                    const AudioObjectPropertyAddress* address, UInt32 qualifierSize,
                                    const void* qualifier, UInt32* outDataSize) {
  return property(object, address, qualifierSize, qualifier, 0, outDataSize, NULL);
}

static OSStatus GetPropertyData(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client,
                                const AudioObjectPropertyAddress* address, UInt32 qualifierSize, const void* qualifier,
                                UInt32 inDataSize, UInt32* outDataSize, void* outData) {
  if (!outData) return kAudioHardwareIllegalOperationError;
  return property(object, address, qualifierSize, qualifier, inDataSize, outDataSize, outData);
}

static OSStatus SetPropertyData(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client,
                                const AudioObjectPropertyAddress* address, UInt32 qualifierSize, const void* qualifier,
                                UInt32 inDataSize, const void* inData) {
  char sel[5];
  os_log_debug(gLog, "set '%{public}s' of object %u (%u bytes)", fourcc(address->mSelector, sel), object, inDataSize);
  if (!settable(object, address->mSelector)) return kAudioHardwareUnsupportedOperationError;
  switch (address->mSelector) {
    case kAudioDevicePropertyNominalSampleRate:
      if (inDataSize != sizeof(Float64)) return kAudioHardwareBadPropertySizeError;
      return *(const Float64*)inData == kSampleRate ? kAudioHardwareNoError : kAudioHardwareIllegalOperationError;
    case kAudioStreamPropertyIsActive:
      return kAudioHardwareNoError;
#if IDROID_AUDIO_MAC
    case kAudioDevicePropertyBufferFrameSize: {
      if (inDataSize != sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
      UInt32 frames = *(const UInt32*)inData;
      if (frames < kMinBufferFrames) frames = kMinBufferFrames;
      if (frames > kMaxBufferFrames) frames = kMaxBufferFrames;
      bool changed = false;
      pthread_mutex_lock(&gLock);
      if (gBufferFrames != frames) {
        gBufferFrames = frames;
        changed = true;
      }
      pthread_mutex_unlock(&gLock);
      if (changed && gHost) {
        static const AudioObjectPropertyAddress addr = {
            kAudioDevicePropertyBufferFrameSize, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
        gHost->PropertiesChanged(gHost, kObjDevice, 1, &addr);
      }
      return kAudioHardwareNoError;
    }
    case kAudioLevelControlPropertyScalarValue:
    case kAudioLevelControlPropertyDecibelValue: {
      if (inDataSize != sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
      Float32 raw = *(const Float32*)inData;
      float v = address->mSelector == kAudioLevelControlPropertyScalarValue ? clamp_scalar(raw) : db_to_scalar(raw);
      pthread_mutex_lock(&gLock);
      gVolume = v;
      pthread_mutex_unlock(&gLock);
      volume_report(v);
      notify_volume_changed();
      return kAudioHardwareNoError;
    }
    case kAudioBooleanControlPropertyValue: {
      if (inDataSize != sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
      bool muted = *(const UInt32*)inData != 0;
      bool prev = atomic_exchange(&gMuted, muted);
      if (prev != muted) notify_mute_changed();
      return kAudioHardwareNoError;
    }
#endif
    default: {  // the stream's format: there is one
      if (inDataSize != sizeof(AudioStreamBasicDescription)) return kAudioHardwareBadPropertySizeError;
      const AudioStreamBasicDescription* f = inData;
#if IDROID_AUDIO_MAC
      const AudioStreamBasicDescription* own = &kFormat;
#else
      const AudioStreamBasicDescription* own = object == kObjMicStream ? &kMicFormat :
                                               (object == kObjActuatorStream ? &kActuatorFormat : speaker_format());
#endif
      bool same = f->mSampleRate == own->mSampleRate && f->mFormatID == own->mFormatID &&
                  f->mFormatFlags == own->mFormatFlags && f->mChannelsPerFrame == own->mChannelsPerFrame &&
                  f->mBitsPerChannel == own->mBitsPerChannel;
      if (!same)
        os_log(gLog, "format refused: %.0f Hz, flags %#x, %u channels, %u bits", f->mSampleRate, f->mFormatFlags,
               f->mChannelsPerFrame, f->mBitsPerChannel);
      return same ? kAudioHardwareNoError : kAudioDeviceUnsupportedFormatError;
    }
  }
}

// ---- the driver ----

static HRESULT QueryInterface(void* driver, REFIID iid, LPVOID* outInterface);
static ULONG AddRef(void* driver) {
  pthread_mutex_lock(&gLock);
  ULONG n = ++gRefCount;
  pthread_mutex_unlock(&gLock);
  return n;
}
static ULONG Release(void* driver) {
  pthread_mutex_lock(&gLock);
  ULONG n = gRefCount ? --gRefCount : 0;
  pthread_mutex_unlock(&gLock);
  return n;
}

static OSStatus Initialize(AudioServerPlugInDriverRef driver, AudioServerPlugInHostRef host) {
  gHost = host;
#if !IDROID_AUDIO_MAC
  (void)speaker_format();
#endif
  mach_timebase_info_data_t tb;
  mach_timebase_info(&tb);
#if !IDROID_AUDIO_MAC
  gNsPerTick = (Float64)tb.numer / (Float64)tb.denom;
#endif
  gHostTicksPerFrame = (1e9 / kSampleRate) * tb.denom / tb.numer;
  signal(SIGPIPE, SIG_IGN);
  gSpeaker = open("/dev/idroid-audio", O_WRONLY | O_CLOEXEC);
  const UInt32 format[4] = {0x55414449 /* 'IDAU' */, (UInt32)kSampleRate, kChannels, 16};
  if (gSpeaker >= 0) write(gSpeaker, format, sizeof format);
  gVolumeDev = open("/dev/idroid-volume", O_RDWR | O_CLOEXEC);
  if (gVolumeDev >= 0) {
    int one = 1;
    setsockopt(gVolumeDev, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);  // a host that went: EPIPE
  }
  if (gVolumeDev >= 0) {
#if !IDROID_AUDIO_MAC
    gVolume = system_volume();
    if (gVolume >= 0) volume_report(gVolume);  // what iOS has now, before the first change
#endif
    pthread_t t;
    if (pthread_create(&t, NULL, volume_reader, NULL) == 0) pthread_detach(t);
  }
#if IDROID_AUDIO_MAC
  os_log(gLog, "device '%{public}@', %.0f Hz, %d channels, 16-bit: %{public}s", kDeviceUID, kSampleRate, kChannels,
         gSpeaker >= 0 ? "ready" : "no /dev/idroid-audio, the sound goes nowhere");
#else
  os_log(gLog, "device '%{public}@', %.0f Hz, %u channels (-> %d ch out), 16-bit: %{public}s", kDeviceUID, kSampleRate,
         gSpeakerChannels, kChannels, gSpeaker >= 0 ? "ready" : "no /dev/idroid-audio, the sound goes nowhere");
#endif
  return kAudioHardwareNoError;
}

static OSStatus CreateDevice(AudioServerPlugInDriverRef driver, CFDictionaryRef description,
                             const AudioServerPlugInClientInfo* client, AudioObjectID* outDevice) {
  return kAudioHardwareUnsupportedOperationError;
}
static OSStatus DestroyDevice(AudioServerPlugInDriverRef driver, AudioObjectID device) {
  return kAudioHardwareUnsupportedOperationError;
}
static OSStatus AddDeviceClient(AudioServerPlugInDriverRef driver, AudioObjectID device,
                                const AudioServerPlugInClientInfo* client) {
  return kAudioHardwareNoError;
}
static OSStatus RemoveDeviceClient(AudioServerPlugInDriverRef driver, AudioObjectID device,
                                   const AudioServerPlugInClientInfo* client) {
  return kAudioHardwareNoError;
}
static OSStatus PerformDeviceConfigurationChange(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt64 action,
                                                 void* info) {
  return kAudioHardwareNoError;
}
static OSStatus AbortDeviceConfigurationChange(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt64 action,
                                               void* info) {
  return kAudioHardwareNoError;
}

static int device_index(AudioObjectID device) {
#if IDROID_AUDIO_MAC
  return device == kObjDevice ? kSpeaker : -1;
#else
  return device == kObjDevice ? kSpeaker : device == kObjActuator ? kActuator : device == kObjMic ? kMic : -1;
#endif
}

static OSStatus StartIO(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client) {
  const int i = device_index(device);
  if (i < 0) return kAudioHardwareBadObjectError;
  pthread_mutex_lock(&gLock);
  if (gIOClients[i]++ == 0) {
    gPeriods[i] = 0;
    gAnchorHostTime[i] = mach_absolute_time();
#if !IDROID_AUDIO_MAC
    if (i == kActuator) haptic_open();  // anew: the app that was there may be gone, or back
    if (i == kMic) {
      remap_mic_locked(true);
      if (gMicShm) {
        uint64_t w = __atomic_load_n(&gMicShm->mic_write_pos, __ATOMIC_ACQUIRE);
        __atomic_store_n(&gMicShm->mic_read_pos, w, __ATOMIC_RELEASE);
        uint64_t now_ns = (uint64_t)((Float64)mach_absolute_time() * gNsPerTick);
        __atomic_store_n(&gMicShm->mic_active_until_ns, (now_ns + 2500000000ULL) | 1ULL, __ATOMIC_RELEASE);
      }
    }
#endif
  }
  UInt32 n = gIOClients[i];
  pthread_mutex_unlock(&gLock);
  os_log(gLog, "device %u: IO started (client %u, %u running)", device, client, n);
  return kAudioHardwareNoError;
}

static OSStatus StopIO(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client) {
  const int i = device_index(device);
  if (i < 0) return kAudioHardwareBadObjectError;
  pthread_mutex_lock(&gLock);
  if (gIOClients[i] && --gIOClients[i] == 0) {
#if !IDROID_AUDIO_MAC
    if (i == kMic && gMicShm) __atomic_store_n(&gMicShm->mic_active_until_ns, 0ULL, __ATOMIC_RELEASE);
#endif
  }
  UInt32 n = gIOClients[i];
  pthread_mutex_unlock(&gLock);
  os_log(gLog, "device %u: IO stopped (client %u, %u running)", device, client, n);
  return kAudioHardwareNoError;
}

// The clock: sample kPeriodFrames * n was at the anchor plus n periods of host time.
static OSStatus GetZeroTimeStamp(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client,
                                 Float64* outSampleTime, UInt64* outHostTime, UInt64* outSeed) {
  const int i = device_index(device);
  if (i < 0) return kAudioHardwareBadObjectError;
  const Float64 ticks_per_period = gHostTicksPerFrame * kPeriodFrames;
  pthread_mutex_lock(&gLock);
  UInt64 now = mach_absolute_time();
  // The most recent period is the one now falls in: after a stall (a descheduled
  // IO thread, a busy machine) whole periods are gone, and the HAL's clock needs
  // the mapping at once, not one period per call.
  if (gAnchorHostTime[i] && ticks_per_period > 0 && now > gAnchorHostTime[i]) {
    UInt64 periods = (UInt64)((now - gAnchorHostTime[i]) / ticks_per_period);
    if (periods > gPeriods[i]) gPeriods[i] = periods;
  }
  *outSampleTime = (Float64)(gPeriods[i] * kPeriodFrames);
  *outHostTime = gAnchorHostTime[i] + (UInt64)(gPeriods[i] * ticks_per_period);
  *outSeed = 1;
  pthread_mutex_unlock(&gLock);
  return kAudioHardwareNoError;
}

static OSStatus WillDoIOOperation(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client,
                                  UInt32 operation, Boolean* outWillDo, Boolean* outWillDoInPlace) {
#if !IDROID_AUDIO_MAC
  if (device == kObjMic) *outWillDo = operation == kAudioServerPlugInIOOperationReadInput;
  else
#endif
  *outWillDo = operation == kAudioServerPlugInIOOperationWriteMix;
  *outWillDoInPlace = true;
  return kAudioHardwareNoError;
}

static OSStatus BeginIOOperation(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client,
                                 UInt32 operation, UInt32 frames, const AudioServerPlugInIOCycleInfo* cycle) {
  return kAudioHardwareNoError;
}

#if !IDROID_AUDIO_MAC
static int16_t clamp_s16(int32_t v) {
  if (v > 32767) return 32767;
  if (v < -32768) return -32768;
  return (int16_t)v;
}
#endif

static OSStatus DoIOOperation(AudioServerPlugInDriverRef driver, AudioObjectID device, AudioObjectID stream,
                              UInt32 client, UInt32 operation, UInt32 frames, const AudioServerPlugInIOCycleInfo* cycle,
                              void* mainBuffer, void* secondaryBuffer) {
#if !IDROID_AUDIO_MAC
  if (operation == kAudioServerPlugInIOOperationReadInput && stream == kObjMicStream) {
    if (!mainBuffer || frames == 0) return kAudioHardwareNoError;
    size_t want = (size_t)frames * kBytesPerFrame;
    struct IdroidAudioShm* shm = gMicShm;
    if (!shm) { memset(mainBuffer, 0, want); return kAudioHardwareNoError; }
    uint64_t now_ns = (uint64_t)((Float64)mach_absolute_time() * gNsPerTick);
    __atomic_store_n(&shm->mic_active_until_ns, (now_ns + 2000000000ULL) | 1ULL, __ATOMIC_RELEASE);
    uint64_t w = __atomic_load_n(&shm->mic_write_pos, __ATOMIC_ACQUIRE);
    uint64_t r = __atomic_load_n(&shm->mic_read_pos, __ATOMIC_RELAXED);
    if (w < r) r = w;
    uint64_t avail = w - r;
    if (avail > 19200ULL) { r = (w - 9600ULL) & ~3ULL; avail = w - r; }
    size_t take = (avail >= want) ? want : (size_t)(avail & ~3ULL);
    uint8_t* dst = (uint8_t*)mainBuffer;
    if (take > 0) {
      size_t idx = (size_t)(r & IDROID_AUDIO_RING_MASK);
      size_t first = IDROID_AUDIO_RING_BYTES - idx;
      if (first >= take) memcpy(dst, shm->mic_ring + idx, take);
      else { memcpy(dst, shm->mic_ring + idx, first); memcpy(dst + first, shm->mic_ring, take - first); }
      __atomic_store_n(&shm->mic_read_pos, r + take, __ATOMIC_RELEASE);
    }
    if (take < want) memset(dst + take, 0, want - take);
    return kAudioHardwareNoError;
  }
#endif
  if (operation != kAudioServerPlugInIOOperationWriteMix) return kAudioHardwareNoError;
#if !IDROID_AUDIO_MAC
  if (stream == kObjActuatorStream) {
    // A cycle the app has no room for is lost; where there is no app, volume_reader looks for it.
    if (!atomic_load(&gHapticGone) &&
        write(gHaptic, mainBuffer, (size_t)frames * kActuatorFormat.mBytesPerFrame) < 0 && errno != EAGAIN)
      atomic_store(&gHapticGone, true);
    return kAudioHardwareNoError;
  }
#endif
  if (stream != kObjStream) return kAudioHardwareNoError;
  if (gSpeaker < 0) return kAudioHardwareNoError;
#if IDROID_AUDIO_MAC
  if (atomic_load(&gMuted) || !mainBuffer || frames == 0) return kAudioHardwareNoError;
  const Float32* src = (const Float32*)mainBuffer;
  int16_t pcm[kMaxBufferFrames * kChannels];
  UInt32 done = 0;
  while (done < frames) {
    UInt32 chunk = frames - done;
    if (chunk > kMaxBufferFrames) chunk = kMaxBufferFrames;
    size_t samples = (size_t)chunk * kChannels;
    const Float32* in = src + (size_t)done * kChannels;
    for (size_t i = 0; i < samples; ++i) {
      float s = in[i];
      if (s > 1.0f) s = 1.0f;
      else if (s < -1.0f) s = -1.0f;
      pcm[i] = (int16_t)(s * 32767.0f);
    }
    write(gSpeaker, pcm, (size_t)chunk * kBytesPerFrame);
    done += chunk;
  }
#else
  if (!mainBuffer || frames == 0) return kAudioHardwareNoError;
  if (gSpeakerChannels == kChannels) {
    // The mix, in the stream's format. A write that is not taken (nobody reads fast enough)
    // is a cycle lost: this thread does not wait.
    write(gSpeaker, mainBuffer, (size_t)frames * kBytesPerFrame);
  } else {
    // Downmix 4-channel speaker DSP output to 2-channel stereo for /dev/idroid-audio.
    // On 2-speaker iPads (e.g. iPad mini 6) the DSP graph writes stereo to channels 0/1
    // and zeros to 2/3; summing pairs with saturation preserves full amplitude there and
    // combines woofer/tweeter pairs on 4-speaker iPads without attenuation.
    const int16_t* src = (const int16_t*)mainBuffer;
    int16_t stereo[512 * kChannels];
    UInt32 done = 0;
    while (done < frames) {
      UInt32 chunk = frames - done;
      if (chunk > 512) chunk = 512;
      const int16_t* in = src + (size_t)done * gSpeakerChannels;
      for (UInt32 i = 0; i < chunk; ++i) {
        stereo[i * 2 + 0] = clamp_s16((int32_t)in[i * 4 + 0] + (int32_t)in[i * 4 + 2]);
        stereo[i * 2 + 1] = clamp_s16((int32_t)in[i * 4 + 1] + (int32_t)in[i * 4 + 3]);
      }
      if (write(gSpeaker, stereo, (size_t)chunk * kBytesPerFrame) < 0) break;
      done += chunk;
    }
  }
#endif
  return kAudioHardwareNoError;
}

static OSStatus EndIOOperation(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client, UInt32 operation,
                               UInt32 frames, const AudioServerPlugInIOCycleInfo* cycle) {
  return kAudioHardwareNoError;
}

static AudioServerPlugInDriverInterface gInterface = {
    NULL,
    QueryInterface,
    AddRef,
    Release,
    Initialize,
    CreateDevice,
    DestroyDevice,
    AddDeviceClient,
    RemoveDeviceClient,
    PerformDeviceConfigurationChange,
    AbortDeviceConfigurationChange,
    HasProperty,
    IsPropertySettable,
    GetPropertyDataSize,
    GetPropertyData,
    SetPropertyData,
    StartIO,
    StopIO,
    GetZeroTimeStamp,
    WillDoIOOperation,
    BeginIOOperation,
    DoIOOperation,
    EndIOOperation,
};
static AudioServerPlugInDriverInterface* gInterfacePtr = &gInterface;
static AudioServerPlugInDriverRef gDriver = &gInterfacePtr;

static HRESULT QueryInterface(void* driver, REFIID iid, LPVOID* outInterface) {
  CFUUIDRef wanted = CFUUIDCreateFromUUIDBytes(NULL, iid);
  bool ours = CFEqual(wanted, IUnknownUUID) || CFEqual(wanted, kAudioServerPlugInDriverInterfaceUUID);
  CFRelease(wanted);
  if (!ours) {
    *outInterface = NULL;
    return E_NOINTERFACE;
  }
  AddRef(driver);
  *outInterface = gDriver;
  return S_OK;
}

// The factory named in Info.plist (CFPlugInFactories).
void* IDroidAudio_Create(CFAllocatorRef allocator, CFUUIDRef requestedType) {
  if (!CFEqual(requestedType, kAudioServerPlugInTypeUUID)) return NULL;
  if (!gLog) gLog = os_log_create("dev.idroid.audio", "driver");
  return gDriver;
}
#else

// iOS CoreAudio HAL AudioServerPlugIn (arm64e MH_BUNDLE: /Library/Audio/Plug-Ins/HAL/iDroidAudio.driver)
// Exposes three built-in devices matching D27 firmware VirtualAudio & BuiltinAudioPlugin UIDs:
//   1. "Speaker"  (kObjDevice=2,   kObjStream=3):   48 kHz 2ch 16-bit PCM output -> /dev/idroid-audio
//   2. "Actuator" (kObjActuator=4, kObjActStream=5): 48 kHz 1ch 16-bit haptic output -> /dev/idroid-haptic
//   3. "HPMic"    (kObjMic=6,      kObjMicStream=7): 48 kHz 2ch 16-bit PCM Built-in Microphone input
//                                                    via lock-free memfd SPSC ring (/dev/idroid-mic mmap)
// Self-contained Darwin arm64e ABI types so cross-compilation works without external macOS SDK headers.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "../../kernel/audio_shm.h"

typedef int32_t OSStatus;
typedef int32_t HRESULT;
typedef uint32_t UInt32;
typedef uint64_t UInt64;
typedef double Float64;
typedef uint8_t Boolean;
typedef uint32_t ULONG;
typedef int32_t pid_t;
typedef long ssize_t;
typedef void* LPVOID;
typedef const void* CFTypeRef;
typedef const void* CFStringRef;
typedef const void* CFDictionaryRef;
typedef const void* CFAllocatorRef;
typedef const void* CFUUIDRef;

typedef struct {
  uint8_t byte0, byte1, byte2, byte3, byte4, byte5, byte6, byte7;
  uint8_t byte8, byte9, byte10, byte11, byte12, byte13, byte14, byte15;
} CFUUIDBytes;
typedef CFUUIDBytes REFIID;

typedef UInt32 AudioObjectID;
typedef UInt32 AudioClassID;
typedef UInt32 AudioObjectPropertySelector;
typedef UInt32 AudioObjectPropertyScope;
typedef UInt32 AudioObjectPropertyElement;

typedef struct {
  AudioObjectPropertySelector mSelector;
  AudioObjectPropertyScope mScope;
  AudioObjectPropertyElement mElement;
} AudioObjectPropertyAddress;

typedef struct {
  Float64 mMinimum;
  Float64 mMaximum;
} AudioValueRange;

typedef struct {
  Float64 mSampleRate;
  UInt32 mFormatID;
  UInt32 mFormatFlags;
  UInt32 mBytesPerPacket;
  UInt32 mFramesPerPacket;
  UInt32 mBytesPerFrame;
  UInt32 mChannelsPerFrame;
  UInt32 mBitsPerChannel;
  UInt32 mReserved;
} AudioStreamBasicDescription;

typedef struct {
  AudioStreamBasicDescription mFormat;
  AudioValueRange mSampleRateRange;
} AudioStreamRangedDescription;

typedef struct {
  UInt32 mChannelLabel;
  UInt32 mChannelFlags;
  float mCoordinates[3];
} AudioChannelDescription;

typedef struct {
  UInt32 mChannelLayoutTag;
  UInt32 mChannelBitmap;
  UInt32 mNumberChannelDescriptions;
  AudioChannelDescription mChannelDescriptions[4];
} AudioChannelLayout2;

typedef struct {
  UInt64 mIOCycleCounter;
  UInt32 mNominalIOBufferFrameSize;
  uint32_t _pad0;
  uint8_t _opaque[128];
} AudioServerPlugInIOCycleInfo;

typedef struct {
  UInt32 mClientID;
  pid_t mProcessID;
  Boolean mIsNativeEndian;
  uint8_t _pad[7];
  CFStringRef mBundleID;
} AudioServerPlugInClientInfo;

typedef struct AudioServerPlugInHostInterface {
  OSStatus (*PropertiesChanged)(const struct AudioServerPlugInHostInterface* host,
                                AudioObjectID inObjectID, UInt32 inNumberAddresses,
                                const AudioObjectPropertyAddress inAddresses[]);
  void* _rest[4];
} AudioServerPlugInHostInterface;
typedef const AudioServerPlugInHostInterface* AudioServerPlugInHostRef;

struct AudioServerPlugInDriverInterface;
typedef struct AudioServerPlugInDriverInterface* const* AudioServerPlugInDriverRef;

typedef struct AudioServerPlugInDriverInterface {
  void* _reserved;
  HRESULT (*QueryInterface)(void* driver, REFIID iid, LPVOID* outInterface);
  ULONG (*AddRef)(void* driver);
  ULONG (*Release)(void* driver);
  OSStatus (*Initialize)(AudioServerPlugInDriverRef driver, AudioServerPlugInHostRef host);
  OSStatus (*CreateDevice)(AudioServerPlugInDriverRef driver, CFDictionaryRef desc,
                           const AudioServerPlugInClientInfo* client, AudioObjectID* outDevice);
  OSStatus (*DestroyDevice)(AudioServerPlugInDriverRef driver, AudioObjectID device);
  OSStatus (*AddDeviceClient)(AudioServerPlugInDriverRef driver, AudioObjectID device,
                              const AudioServerPlugInClientInfo* client);
  OSStatus (*RemoveDeviceClient)(AudioServerPlugInDriverRef driver, AudioObjectID device,
                                 const AudioServerPlugInClientInfo* client);
  OSStatus (*PerformDeviceConfigurationChange)(AudioServerPlugInDriverRef driver, AudioObjectID device,
                                               UInt64 action, void* info);
  OSStatus (*AbortDeviceConfigurationChange)(AudioServerPlugInDriverRef driver, AudioObjectID device,
                                             UInt64 action, void* info);
  Boolean (*HasProperty)(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client,
                         const AudioObjectPropertyAddress* address);
  OSStatus (*IsPropertySettable)(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client,
                                 const AudioObjectPropertyAddress* address, Boolean* outIsSettable);
  OSStatus (*GetPropertyDataSize)(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client,
                                  const AudioObjectPropertyAddress* address, UInt32 qualifierSize,
                                  const void* qualifier, UInt32* outDataSize);
  OSStatus (*GetPropertyData)(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client,
                              const AudioObjectPropertyAddress* address, UInt32 qualifierSize,
                              const void* qualifier, UInt32 inDataSize, UInt32* outDataSize, void* outData);
  OSStatus (*SetPropertyData)(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client,
                              const AudioObjectPropertyAddress* address, UInt32 qualifierSize,
                              const void* qualifier, UInt32 inDataSize, const void* inData);
  OSStatus (*StartIO)(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client);
  OSStatus (*StopIO)(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client);
  OSStatus (*GetZeroTimeStamp)(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client,
                               Float64* outSampleTime, UInt64* outHostTime, UInt64* outSeed);
  OSStatus (*WillDoIOOperation)(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client,
                                UInt32 operation, Boolean* outWillDo, Boolean* outWillDoInPlace);
  OSStatus (*BeginIOOperation)(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client,
                               UInt32 operation, UInt32 frames, const AudioServerPlugInIOCycleInfo* cycle);
  OSStatus (*DoIOOperation)(AudioServerPlugInDriverRef driver, AudioObjectID device, AudioObjectID stream,
                            UInt32 client, UInt32 operation, UInt32 frames,
                            const AudioServerPlugInIOCycleInfo* cycle, void* mainBuffer, void* secondaryBuffer);
  OSStatus (*EndIOOperation)(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client,
                             UInt32 operation, UInt32 frames, const AudioServerPlugInIOCycleInfo* cycle);
} AudioServerPlugInDriverInterface;

// CoreAudio FourCC & error constants
#define FOURCC(a,b,c,d) (((uint32_t)(a)<<24)|((uint32_t)(b)<<16)|((uint32_t)(c)<<8)|(uint32_t)(d))

#define kAudioHardwareNoError                     0
#define kAudioHardwareIllegalOperationError       FOURCC('n','o','p',' ')
#define kAudioHardwareBadObjectError              FOURCC('!','o','b','j')
#define kAudioHardwareBadPropertySizeError        FOURCC('!','s','i','z')
#define kAudioHardwareUnknownPropertyError        FOURCC('w','h','o','?')
#define kAudioHardwareUnsupportedOperationError   FOURCC('u','n','s','p')
#define kAudioDeviceUnsupportedFormatError        FOURCC('!','d','a','t')
#define S_OK                                      0
#define E_NOINTERFACE                             ((HRESULT)0x80000004)

#define kAudioObjectUnknown                       0u
#define kAudioObjectPlugInObject                  1u

#define kAudioObjectClassID                       FOURCC('a','o','b','j')
#define kAudioPlugInClassID                       FOURCC('a','p','l','g')
#define kAudioDeviceClassID                       FOURCC('a','d','e','v')
#define kAudioStreamClassID                       FOURCC('a','s','t','r')

#define kAudioObjectPropertyScopeGlobal           FOURCC('g','l','o','b')
#define kAudioObjectPropertyScopeInput            FOURCC('i','n','p','t')
#define kAudioObjectPropertyScopeOutput           FOURCC('o','u','t','p')

#define kAudioObjectPropertyBaseClass             FOURCC('b','c','l','s')
#define kAudioObjectPropertyClass                 FOURCC('c','l','a','s')
#define kAudioObjectPropertyOwner                 FOURCC('s','t','d','v')
#define kAudioObjectPropertyName                  FOURCC('l','n','a','m')
#define kAudioObjectPropertyManufacturer          FOURCC('l','m','a','k')
#define kAudioObjectPropertyOwnedObjects          FOURCC('o','w','n','d')
#define kAudioObjectPropertyControlList           FOURCC('c','t','r','l')

#define kAudioPlugInPropertyDeviceList            FOURCC('d','e','v','#')
#define kAudioPlugInPropertyTranslateUIDToDevice  FOURCC('u','i','d','d')
#define kAudioPlugInPropertyBoxList               FOURCC('b','o','x','#')
#define kAudioPlugInPropertyTranslateUIDToBox     FOURCC('u','i','d','b')
#define kAudioPlugInPropertyResourceBundle        FOURCC('r','s','r','c')

#define kAudioDevicePropertyDeviceUID             FOURCC('u','i','d',' ')
#define kAudioDevicePropertyModelUID              FOURCC('m','u','i','d')
#define kAudioDevicePropertyTransportType         FOURCC('t','r','a','n')
#define kAudioDevicePropertyRelatedDevices        FOURCC('a','k','i','n')
#define kAudioDevicePropertyClockDomain           FOURCC('c','l','k','d')
#define kAudioDevicePropertyDeviceIsAlive         FOURCC('l','i','v','n')
#define kAudioDevicePropertyDeviceIsRunning       FOURCC('g','o','i','n')
#define kAudioDevicePropertyDeviceCanBeDefaultDevice       FOURCC('d','f','l','t')
#define kAudioDevicePropertyDeviceCanBeDefaultSystemDevice FOURCC('s','f','l','t')
#define kAudioDevicePropertyLatency               FOURCC('l','t','n','c')
#define kAudioDevicePropertyStreams               FOURCC('s','t','m','#')
#define kAudioDevicePropertySafetyOffset          FOURCC('s','a','f','t')
#define kAudioDevicePropertyNominalSampleRate     FOURCC('n','s','r','t')
#define kAudioDevicePropertyAvailableNominalSampleRates FOURCC('n','s','r','#')
#define kAudioDevicePropertyIsHidden              FOURCC('h','i','d','n')
#define kAudioDevicePropertyZeroTimeStampPeriod   FOURCC('r','i','n','g')
#define kAudioDevicePropertyPreferredChannelsForStereo FOURCC('d','c','h','2')
#define kAudioDevicePropertyPreferredChannelLayout FOURCC('s','r','n','d')

#define kAudioStreamPropertyIsActive              FOURCC('s','a','c','t')
#define kAudioStreamPropertyDirection             FOURCC('s','d','i','r')
#define kAudioStreamPropertyTerminalType          FOURCC('t','e','r','m')
#define kAudioStreamPropertyStartingChannel       FOURCC('s','c','h','n')
#define kAudioStreamPropertyLatency               FOURCC('l','t','n','c')
#define kAudioStreamPropertyVirtualFormat         FOURCC('s','f','m','t')
#define kAudioStreamPropertyAvailableVirtualFormats FOURCC('s','f','m','a')
#define kAudioStreamPropertyPhysicalFormat        FOURCC('p','f','t',' ')
#define kAudioStreamPropertyAvailablePhysicalFormats FOURCC('p','f','t','a')

#define kAudioDeviceTransportTypeBuiltIn          FOURCC('b','l','t','n')
#define kAudioStreamTerminalTypeUnknown           0u
#define kAudioStreamTerminalTypeSpeaker           FOURCC('s','p','k','r')
#define kAudioStreamTerminalTypeMicrophone        FOURCC('m','i','c','r')
#define kAudioFormatLinearPCM                     FOURCC('l','p','c','m')
#define kAudioFormatFlagIsSignedInteger           (1u << 2)
#define kAudioFormatFlagIsPacked                  (1u << 3)
#define kAudioChannelLayoutTag_UseChannelDescriptions 0u
#define kAudioChannelLabel_Left                   1u
#define kAudioChannelLabel_Right                  2u
#define kAudioChannelLabel_LeftSurround           5u
#define kAudioChannelLabel_RightSurround          6u
#define kAudioChannelLabel_Mono                   42u

#define kAudioServerPlugInIOOperationReadInput    FOURCC('r', 'e', 'a', 'd')
#define kAudioServerPlugInIOOperationWriteMix     FOURCC('r', 'i', 't', 'e')

// Darwin syscall / libc / CF prototypes
#define O_WRONLY_DARWIN  0x0001
#define O_RDWR_DARWIN    0x0002
#define O_CLOEXEC_DARWIN 0x01000000
#define PROT_READ_D      0x1
#define PROT_WRITE_D     0x2
#define MAP_SHARED_D     0x0001
#define MAP_FAILED_D     ((void*)-1)
#define SIGPIPE_DARWIN   13
#define SIG_IGN_DARWIN   ((void (*)(int))1)
#define EAGAIN_DARWIN    35

int open(const char*, int, ...);
int close(int);
ssize_t read(int, void*, size_t);
ssize_t write(int, const void*, size_t);
int setsockopt(int, int, int, const void*, uint32_t);
int sysctlbyname(const char*, void*, size_t*, const void*, size_t);
int strncmp(const char*, const char*, size_t);
struct pollfd_d { int fd; short events; short revents; };
int poll(struct pollfd_d*, uint32_t, int);
int usleep(uint32_t);
void* dlopen(const char*, int);
void* dlsym(void*, const char*);
typedef void* id_t_objc;
typedef void* SEL_d;
id_t_objc objc_getClass(const char*);
SEL_d sel_registerName(const char*);
void objc_msgSend(void);
int* __error(void);
void* mmap(void*, size_t, int, int, int, int64_t);
int munmap(void*, size_t);
void (*signal(int, void (*)(int)))(int);
void* memcpy(void*, const void*, size_t);
void* memset(void*, int, size_t);

typedef struct { uint32_t numer; uint32_t denom; } mach_timebase_info_data_t;
uint64_t mach_absolute_time(void);
int mach_timebase_info(mach_timebase_info_data_t*);

typedef struct { long __sig; char __opaque[56]; } pthread_mutex_t;
typedef void* pthread_t_d;
int pthread_create(pthread_t_d*, const void*, void* (*)(void*), void*);
int pthread_detach(pthread_t_d);
int pthread_mutex_lock(pthread_mutex_t*);
int pthread_mutex_unlock(pthread_mutex_t*);

Boolean CFEqual(CFTypeRef, CFTypeRef);
CFTypeRef CFRetain(CFTypeRef);
void CFRelease(CFTypeRef);
CFStringRef CFStringCreateWithCString(CFAllocatorRef, const char*, uint32_t);
CFUUIDRef CFUUIDCreateFromUUIDBytes(CFAllocatorRef, CFUUIDBytes);
CFUUIDRef CFUUIDGetConstantUUIDWithBytes(CFAllocatorRef, uint8_t, uint8_t, uint8_t, uint8_t,
                                         uint8_t, uint8_t, uint8_t, uint8_t, uint8_t, uint8_t,
                                         uint8_t, uint8_t, uint8_t, uint8_t, uint8_t, uint8_t);

enum {
  kObjPlugIn = kAudioObjectPlugInObject,
  kObjDevice = 2,
  kObjStream = 3,
  kObjActuator = 4,
  kObjActuatorStream = 5,
  kObjMic = 6,
  kObjMicStream = 7
};

enum { kSpeaker = 0, kActuator = 1, kMic = 2, kDeviceCount = 3 };

#define kSampleRate 48000.0
#define kChannels 2
#define kBytesPerFrame (kChannels * 2)
#define kPeriodFrames 4800

static AudioServerPlugInHostRef gHost;
static pthread_mutex_t gLock = {0x32AAABA7L, {0}};
static UInt32 gRefCount;
static UInt32 gIOClients[kDeviceCount];
static UInt64 gAnchorHostTime[kDeviceCount];
static UInt64 gPeriods[kDeviceCount];
static Float64 gHostTicksPerFrame;
static Float64 gNsPerTick;

static int gSpeaker = -1;
static int gHaptic = -1;
static int gVolumeDev = -1;
static float gVolume = -1.0f;
static UInt32 gSpeakerChannels = kChannels;
static bool gSpeakerFmtChecked = false;
static struct IdroidAudioShm* gMicShm = NULL;

// Runtime-created CFStrings (avoids arm64e __CFConstantStringClassReference DA auth binds)
static CFStringRef gStrIDroid;
static CFStringRef gStrModel;
static CFStringRef gStrEmpty;
static CFStringRef gStrSpeaker;
static CFStringRef gStrActuator;
static CFStringRef gStrMicUID;
static CFStringRef gStrMicName;
static CFStringRef gStrVolDomain;
static CFStringRef gStrVolKey;
static CFStringRef gStrVolDev;
static CFStringRef gStrVolCat;

static void ensure_strings(void) {
  if (gStrSpeaker) return;
  const uint32_t kUTF8 = 0x08000100u;
  gStrIDroid   = CFStringCreateWithCString(NULL, "iDroid", kUTF8);
  gStrModel    = CFStringCreateWithCString(NULL, "iDroidAudio", kUTF8);
  gStrEmpty    = CFStringCreateWithCString(NULL, "", kUTF8);
  gStrSpeaker  = CFStringCreateWithCString(NULL, "Speaker", kUTF8);
  gStrActuator = CFStringCreateWithCString(NULL, "Actuator", kUTF8);
  gStrMicUID   = CFStringCreateWithCString(NULL, "HPMic", kUTF8);
  gStrMicName  = CFStringCreateWithCString(NULL, "iPhone Microphone", kUTF8);
  gStrVolDomain = CFStringCreateWithCString(NULL, "com.apple.mediaexperience", kUTF8);
  gStrVolKey    = CFStringCreateWithCString(NULL, "volumes", kUTF8);
  gStrVolDev    = CFStringCreateWithCString(NULL, "Speaker~Speaker", kUTF8);
  gStrVolCat    = CFStringCreateWithCString(NULL, "Audio/Video", kUTF8);
}

static AudioStreamBasicDescription gSpeakerFormat = {
    .mSampleRate = kSampleRate,
    .mFormatID = kAudioFormatLinearPCM,
    .mFormatFlags = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked,
    .mBytesPerPacket = kBytesPerFrame,
    .mFramesPerPacket = 1,
    .mBytesPerFrame = kBytesPerFrame,
    .mChannelsPerFrame = kChannels,
    .mBitsPerChannel = 16,
    .mReserved = 0,
};

static const AudioStreamBasicDescription* speaker_format_ios(void) {
  if (!gSpeakerFmtChecked) {
    char machine[64] = {0};
    size_t len = sizeof(machine) - 1;
    if (sysctlbyname("hw.machine", machine, &len, NULL, 0) == 0 && strncmp(machine, "iPad", 4) == 0) {
      gSpeakerChannels = 4;
      gSpeakerFormat.mChannelsPerFrame = 4;
      gSpeakerFormat.mBytesPerFrame = 8;
      gSpeakerFormat.mBytesPerPacket = 8;
    }
    gSpeakerFmtChecked = true;
  }
  return &gSpeakerFormat;
}

static const AudioStreamBasicDescription kStereoFormat = {
    .mSampleRate = kSampleRate,
    .mFormatID = kAudioFormatLinearPCM,
    .mFormatFlags = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked,
    .mBytesPerPacket = kBytesPerFrame,
    .mFramesPerPacket = 1,
    .mBytesPerFrame = kBytesPerFrame,
    .mChannelsPerFrame = kChannels,
    .mBitsPerChannel = 16,
    .mReserved = 0,
};

static const AudioStreamBasicDescription kActuatorFormat = {
    .mSampleRate = kSampleRate,
    .mFormatID = kAudioFormatLinearPCM,
    .mFormatFlags = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked,
    .mBytesPerPacket = 2,
    .mFramesPerPacket = 1,
    .mBytesPerFrame = 2,
    .mChannelsPerFrame = 1,
    .mBitsPerChannel = 16,
    .mReserved = 0,
};

#define PUT(type, value)                                                    \
  do {                                                                      \
    *outSize = sizeof(type);                                                \
    if (out) {                                                              \
      if (inSize < sizeof(type)) return kAudioHardwareBadPropertySizeError; \
      *(type*)out = (value);                                                \
    }                                                                       \
    return kAudioHardwareNoError;                                           \
  } while (0)

// Note: CoreAudio HAL releases CFStringRefs returned by GetPropertyData unless retained!
// Note how CFSTR constants in Apple's original code had immortal refcounts; for heap CFStrings
// we CFRetain before returning when out != NULL!
#define PUT_CFSTR(sref)                                                          \
  do {                                                                           \
    *outSize = sizeof(CFStringRef);                                              \
    if (out) {                                                                   \
      if (inSize < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError; \
      if (sref) CFRetain(sref);                                                  \
      *(CFStringRef*)out = (sref);                                               \
    }                                                                            \
    return kAudioHardwareNoError;                                                \
  } while (0)

static OSStatus put_array(const void* items, UInt32 count, UInt32 item_size,
                          UInt32 inSize, UInt32* outSize, void* out) {
  if (!out) {
    *outSize = count * item_size;
    return kAudioHardwareNoError;
  }
  UInt32 n = inSize / item_size;
  if (n > count) n = count;
  if (n > 0) memcpy(out, items, (size_t)n * item_size);
  *outSize = n * item_size;
  return kAudioHardwareNoError;
}

static int device_index(AudioObjectID device) {
  if (device == kObjDevice) return kSpeaker;
  if (device == kObjActuator) return kActuator;
  if (device == kObjMic) return kMic;
  return -1;
}

static OSStatus property(AudioObjectID object, const AudioObjectPropertyAddress* a,
                         UInt32 qualifierSize, const void* qualifier,
                         UInt32 inSize, UInt32* outSize, void* out) {
  ensure_strings();
  const bool global_or_out = (a->mScope == kAudioObjectPropertyScopeGlobal ||
                              a->mScope == kAudioObjectPropertyScopeOutput);
  const bool global_or_in  = (a->mScope == kAudioObjectPropertyScopeGlobal ||
                              a->mScope == kAudioObjectPropertyScopeInput);
  static const AudioObjectID kAllDevices[3] = {kObjDevice, kObjActuator, kObjMic};
  static const AudioObjectID kSpkDev[1] = {kObjDevice};
  static const AudioObjectID kActDev[1] = {kObjActuator};
  static const AudioObjectID kMicDev[1] = {kObjMic};
  static const AudioObjectID kSpkStream[1] = {kObjStream};
  static const AudioObjectID kActStream[1] = {kObjActuatorStream};
  static const AudioObjectID kMicStream[1] = {kObjMicStream};

  switch (object) {
    case kObjPlugIn:
      switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: PUT(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass: PUT(AudioClassID, kAudioPlugInClassID);
        case kAudioObjectPropertyOwner: PUT(AudioObjectID, kAudioObjectUnknown);
        case kAudioObjectPropertyManufacturer: PUT_CFSTR(gStrIDroid);
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyDeviceList:
          return put_array(kAllDevices, 3, sizeof(AudioObjectID), inSize, outSize, out);
        case kAudioPlugInPropertyBoxList:
          return put_array(kAllDevices, 0, sizeof(AudioObjectID), inSize, outSize, out);
        case kAudioPlugInPropertyTranslateUIDToBox:
          PUT(AudioObjectID, kAudioObjectUnknown);
        case kAudioPlugInPropertyTranslateUIDToDevice: {
          AudioObjectID found = kAudioObjectUnknown;
          if (qualifierSize == sizeof(CFStringRef) && qualifier && *(const CFStringRef*)qualifier) {
            CFStringRef q = *(const CFStringRef*)qualifier;
            if (CFEqual(q, gStrSpeaker)) found = kObjDevice;
            else if (CFEqual(q, gStrActuator)) found = kObjActuator;
            else if (CFEqual(q, gStrMicUID)) found = kObjMic;
          }
          PUT(AudioObjectID, found);
        }
        case kAudioPlugInPropertyResourceBundle: PUT_CFSTR(gStrEmpty);
      }
      break;

    case kObjDevice:
    case kObjActuator:
    case kObjMic: {
      const int idx = device_index(object);
      const bool is_mic = (object == kObjMic);
      const bool is_act = (object == kObjActuator);
      const bool active_scope = is_mic ? global_or_in : global_or_out;
      const AudioObjectID* self_arr = is_mic ? kMicDev : (is_act ? kActDev : kSpkDev);
      const AudioObjectID* strm_arr = is_mic ? kMicStream : (is_act ? kActStream : kSpkStream);
      switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: PUT(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass: PUT(AudioClassID, kAudioDeviceClassID);
        case kAudioObjectPropertyOwner: PUT(AudioObjectID, kObjPlugIn);
        case kAudioObjectPropertyName:
          PUT_CFSTR(is_mic ? gStrMicName : (is_act ? gStrActuator : gStrSpeaker));
        case kAudioObjectPropertyManufacturer: PUT_CFSTR(gStrIDroid);
        case kAudioDevicePropertyDeviceUID:
          PUT_CFSTR(is_mic ? gStrMicUID : (is_act ? gStrActuator : gStrSpeaker));
        case kAudioDevicePropertyModelUID: PUT_CFSTR(gStrModel);
        case kAudioDevicePropertyTransportType: PUT(UInt32, kAudioDeviceTransportTypeBuiltIn);
        case kAudioDevicePropertyRelatedDevices:
          return put_array(self_arr, 1, sizeof(AudioObjectID), inSize, outSize, out);
        case kAudioDevicePropertyClockDomain: PUT(UInt32, 0);
        case kAudioDevicePropertyDeviceIsAlive: PUT(UInt32, 1);
        case kAudioDevicePropertyDeviceIsRunning: {
          pthread_mutex_lock(&gLock);
          UInt32 running = gIOClients[idx] > 0;
          pthread_mutex_unlock(&gLock);
          PUT(UInt32, running);
        }
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
          PUT(UInt32, is_act ? 0u : (active_scope ? 1u : 0u));
        case kAudioDevicePropertyLatency:
        case kAudioDevicePropertySafetyOffset: PUT(UInt32, 0);
        case kAudioObjectPropertyOwnedObjects:
        case kAudioDevicePropertyStreams:
          return put_array(strm_arr, active_scope ? 1 : 0, sizeof(AudioObjectID), inSize, outSize, out);
        case kAudioObjectPropertyControlList:
          return put_array(strm_arr, 0, sizeof(AudioObjectID), inSize, outSize, out);
        case kAudioDevicePropertyNominalSampleRate: PUT(Float64, kSampleRate);
        case kAudioDevicePropertyAvailableNominalSampleRates: {
          static const AudioValueRange kRates[1] = {{kSampleRate, kSampleRate}};
          return put_array(kRates, 1, sizeof(AudioValueRange), inSize, outSize, out);
        }
        case kAudioDevicePropertyIsHidden: PUT(UInt32, 0);
        case kAudioDevicePropertyZeroTimeStampPeriod: PUT(UInt32, kPeriodFrames);
        case kAudioDevicePropertyPreferredChannelsForStereo: {
          static const UInt32 kLR[2] = {1, 2};
          static const UInt32 kMono[2] = {1, 1};
          const UInt32* ch = is_act ? kMono : kLR;
          *outSize = sizeof(kLR);
          if (out) {
            if (inSize < sizeof(kLR)) return kAudioHardwareBadPropertySizeError;
            memcpy(out, ch, sizeof(kLR));
          }
          return kAudioHardwareNoError;
        }
        case kAudioDevicePropertyPreferredChannelLayout: {
          (void)speaker_format_ios();
          UInt32 nch = is_act ? 1u : (is_mic ? 2u : gSpeakerChannels);
          UInt32 size = (UInt32)(offsetof(AudioChannelLayout2, mChannelDescriptions) +
                                 nch * sizeof(AudioChannelDescription));
          *outSize = size;
          if (out) {
            if (inSize < size) return kAudioHardwareBadPropertySizeError;
            AudioChannelLayout2* layout = (AudioChannelLayout2*)out;
            memset(layout, 0, size);
            layout->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
            layout->mNumberChannelDescriptions = nch;
            if (nch == 1u) {
              layout->mChannelDescriptions[0].mChannelLabel = kAudioChannelLabel_Mono;
            } else {
              static const UInt32 kLabels[4] = {
                  kAudioChannelLabel_Left, kAudioChannelLabel_Right,
                  kAudioChannelLabel_LeftSurround, kAudioChannelLabel_RightSurround};
              for (UInt32 ci = 0; ci < nch && ci < 4; ++ci)
                layout->mChannelDescriptions[ci].mChannelLabel = kLabels[ci];
            }
          }
          return kAudioHardwareNoError;
        }
      }
      break;
    }

    case kObjStream:
    case kObjActuatorStream:
    case kObjMicStream: {
      const bool is_mic = (object == kObjMicStream);
      const bool is_act = (object == kObjActuatorStream);
      const AudioObjectID owner = is_mic ? kObjMic : (is_act ? kObjActuator : kObjDevice);
      const AudioStreamBasicDescription* fmt = is_act ? &kActuatorFormat : (is_mic ? &kStereoFormat : speaker_format_ios());
      switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: PUT(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass: PUT(AudioClassID, kAudioStreamClassID);
        case kAudioObjectPropertyOwner: PUT(AudioObjectID, owner);
        case kAudioObjectPropertyOwnedObjects:
          return put_array(kSpkStream, 0, sizeof(AudioObjectID), inSize, outSize, out);
        case kAudioStreamPropertyIsActive: PUT(UInt32, 1);
        case kAudioStreamPropertyDirection: PUT(UInt32, is_mic ? 1u : 0u);  // 1 = input, 0 = output
        case kAudioStreamPropertyTerminalType:
          PUT(UInt32, is_mic ? kAudioStreamTerminalTypeMicrophone
                             : (is_act ? kAudioStreamTerminalTypeUnknown : kAudioStreamTerminalTypeSpeaker));
        case kAudioStreamPropertyStartingChannel: PUT(UInt32, 1);
        case kAudioStreamPropertyLatency: PUT(UInt32, 0);
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat:
          PUT(AudioStreamBasicDescription, *fmt);
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats: {
          const AudioStreamRangedDescription rf[1] = {{*fmt, {kSampleRate, kSampleRate}}};
          return put_array(rf, 1, sizeof(AudioStreamRangedDescription), inSize, outSize, out);
        }
      }
      break;
    }
    default:
      return kAudioHardwareBadObjectError;
  }
  return kAudioHardwareUnknownPropertyError;
}

static bool settable(AudioObjectID object, AudioObjectPropertySelector selector) {
  if (object == kObjDevice || object == kObjActuator || object == kObjMic)
    return selector == kAudioDevicePropertyNominalSampleRate;
  if (object == kObjStream || object == kObjActuatorStream || object == kObjMicStream)
    return selector == kAudioStreamPropertyIsActive ||
           selector == kAudioStreamPropertyVirtualFormat ||
           selector == kAudioStreamPropertyPhysicalFormat;
  return false;
}

static Boolean HasProperty(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client,
                           const AudioObjectPropertyAddress* address) {
  (void)driver;
  (void)client;
  UInt32 size = 0;
  return property(object, address, 0, NULL, 0, &size, NULL) == kAudioHardwareNoError;
}

static OSStatus IsPropertySettable(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client,
                                   const AudioObjectPropertyAddress* address, Boolean* outIsSettable) {
  (void)driver;
  (void)client;
  UInt32 size = 0;
  OSStatus err = property(object, address, 0, NULL, 0, &size, NULL);
  if (err == kAudioHardwareNoError) *outIsSettable = settable(object, address->mSelector);
  return err;
}

static OSStatus GetPropertyDataSize(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client,
                                    const AudioObjectPropertyAddress* address, UInt32 qualifierSize,
                                    const void* qualifier, UInt32* outDataSize) {
  (void)driver;
  (void)client;
  return property(object, address, qualifierSize, qualifier, 0, outDataSize, NULL);
}

static OSStatus GetPropertyData(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client,
                                const AudioObjectPropertyAddress* address, UInt32 qualifierSize,
                                const void* qualifier, UInt32 inDataSize, UInt32* outDataSize, void* outData) {
  (void)driver;
  (void)client;
  if (!outData) return kAudioHardwareIllegalOperationError;
  return property(object, address, qualifierSize, qualifier, inDataSize, outDataSize, outData);
}

static OSStatus SetPropertyData(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client,
                                const AudioObjectPropertyAddress* address, UInt32 qualifierSize,
                                const void* qualifier, UInt32 inDataSize, const void* inData) {
  (void)driver;
  (void)client;
  (void)qualifierSize;
  (void)qualifier;
  if (!settable(object, address->mSelector)) return kAudioHardwareUnsupportedOperationError;
  switch (address->mSelector) {
    case kAudioDevicePropertyNominalSampleRate:
      if (inDataSize != sizeof(Float64)) return kAudioHardwareBadPropertySizeError;
      return *(const Float64*)inData == kSampleRate ? kAudioHardwareNoError : kAudioHardwareIllegalOperationError;
    case kAudioStreamPropertyIsActive:
      return kAudioHardwareNoError;
    default: {
      if (inDataSize != sizeof(AudioStreamBasicDescription)) return kAudioHardwareBadPropertySizeError;
      const AudioStreamBasicDescription* f = (const AudioStreamBasicDescription*)inData;
      const AudioStreamBasicDescription* own = (object == kObjActuatorStream) ? &kActuatorFormat :
                                               (object == kObjMicStream ? &kStereoFormat : speaker_format_ios());
      bool same = f->mSampleRate == own->mSampleRate && f->mFormatID == own->mFormatID &&
                  f->mChannelsPerFrame == own->mChannelsPerFrame && f->mBitsPerChannel == own->mBitsPerChannel;
      return same ? kAudioHardwareNoError : kAudioDeviceUnsupportedFormatError;
    }
  }
}

static void open_speaker_locked(void) {
  if (gSpeaker >= 0) return;
  int fd = open("/dev/idroid-audio", O_WRONLY_DARWIN | O_CLOEXEC_DARWIN);
  if (fd >= 0) {
    const UInt32 format[4] = {0x55414449u /* 'IDAU' */, (UInt32)kSampleRate, kChannels, 16};
    (void)write(fd, format, sizeof format);
    gSpeaker = fd;
  }
}

static void remap_mic_locked(bool force_reopen) {
  if (gMicShm && !force_reopen) return;
  int fd = open("/dev/idroid-mic", O_RDWR_DARWIN | O_CLOEXEC_DARWIN);
  if (fd < 0) return;
  void* m = mmap(NULL, sizeof(struct IdroidAudioShm), PROT_READ_D | PROT_WRITE_D, MAP_SHARED_D, fd, 0);
  close(fd);
  if (m != MAP_FAILED_D && m != NULL) {
    struct IdroidAudioShm* shm = (struct IdroidAudioShm*)m;
    if (shm->magic == IDROID_AUDIO_SHM_MAGIC) {
      struct IdroidAudioShm* old = gMicShm;
      gMicShm = shm;
      if (old) munmap(old, sizeof(struct IdroidAudioShm));
    } else {
      munmap(m, sizeof(struct IdroidAudioShm));
    }
  }
}

static HRESULT QueryInterface(void* driver, REFIID iid, LPVOID* outInterface);
static ULONG AddRef(void* driver) {
  (void)driver;
  pthread_mutex_lock(&gLock);
  ULONG n = ++gRefCount;
  pthread_mutex_unlock(&gLock);
  return n;
}
static ULONG Release(void* driver) {
  (void)driver;
  pthread_mutex_lock(&gLock);
  ULONG n = gRefCount ? --gRefCount : 0;
  pthread_mutex_unlock(&gLock);
  return n;
}


#define kVolumeMagicD 0x4C564449u

static void volume_report_d(float v) {
  if (gVolumeDev < 0) return;
  uint8_t r[8];
  uint32_t magic = kVolumeMagicD;
  memcpy(r, &magic, 4);
  memcpy(r + 4, &v, 4);
  (void)write(gVolumeDev, r, sizeof r);
}

typedef CFTypeRef (*fn_CFPreferencesCopyAppValue)(CFStringRef, CFStringRef);
typedef unsigned long (*fn_CFGetTypeID)(CFTypeRef);
typedef unsigned long (*fn_CFTypeIDGetter)(void);
typedef CFTypeRef (*fn_CFDictionaryGetValue)(CFTypeRef, const void*);
typedef Boolean (*fn_CFNumberGetValue)(CFTypeRef, long, void*);

static float system_volume_d(void) {
  static bool resolved = false;
  static fn_CFPreferencesCopyAppValue pCopy;
  static fn_CFGetTypeID pGetType;
  static fn_CFTypeIDGetter pDictType, pNumType;
  static fn_CFDictionaryGetValue pDictGet;
  static fn_CFNumberGetValue pNumGet;
  if (!resolved) {
    void* rt = (void*)(intptr_t)-2;  // RTLD_DEFAULT on Darwin
    pCopy = (fn_CFPreferencesCopyAppValue)dlsym(rt, "CFPreferencesCopyAppValue");
    pGetType = (fn_CFGetTypeID)dlsym(rt, "CFGetTypeID");
    pDictType = (fn_CFTypeIDGetter)dlsym(rt, "CFDictionaryGetTypeID");
    pNumType = (fn_CFTypeIDGetter)dlsym(rt, "CFNumberGetTypeID");
    pDictGet = (fn_CFDictionaryGetValue)dlsym(rt, "CFDictionaryGetValue");
    pNumGet = (fn_CFNumberGetValue)dlsym(rt, "CFNumberGetValue");
    resolved = true;
  }
  if (!pCopy || !pGetType || !pDictType || !pNumType || !pDictGet || !pNumGet) return -1.0f;
  CFTypeRef vols = pCopy(gStrVolKey, gStrVolDomain);
  float out = -1.0f;
  if (vols && pGetType(vols) == pDictType()) {
    CFTypeRef dev = pDictGet(vols, gStrVolDev);
    if (dev && pGetType(dev) == pDictType()) {
      CFTypeRef val = pDictGet(dev, gStrVolCat);
      if (val && pGetType(val) == pNumType()) {
        double d = -1.0;
        if (pNumGet(val, 13 /* kCFNumberFloat64Type */, &d)) out = (float)d;
      }
    }
  }
  if (vols) CFRelease(vols);
  return out;
}

static void system_volume_set_d(float v) {
  static id_t_objc avCtrl = NULL;
  static bool tried = false;
  if (!tried) {
    tried = true;
    if (dlopen("/System/Library/PrivateFrameworks/MediaExperience.framework/MediaExperience", 0x1)) {
      id_t_objc cls = objc_getClass("AVSystemController");
      if (cls) {
        avCtrl = ((id_t_objc (*)(id_t_objc, SEL_d))objc_msgSend)(cls, sel_registerName("sharedAVSystemController"));
      }
    }
  }
  if (!avCtrl) return;
  ((void (*)(id_t_objc, SEL_d, float, CFStringRef))objc_msgSend)(
      avCtrl, sel_registerName("setVolumeTo:forCategory:"), v, gStrVolCat);
}

static void* volume_reader_d(void* arg) {
  (void)arg;
  for (;;) {
    if (gVolumeDev >= 0) {
      struct pollfd_d p = {gVolumeDev, 0x0001 /* POLLIN */, 0};
      int ready = poll(&p, 1, 500);
      if (ready < 0) {
        if (*__error() == 4 /* EINTR */) continue;
        break;
      }
      if (ready > 0 && (p.revents & 0x0001)) {
        uint8_t r[8];
        ssize_t n = read(gVolumeDev, r, sizeof r);
        if (n == (ssize_t)sizeof r) {
          uint32_t magic = 0;
          float v = -1.0f;
          memcpy(&magic, r, 4);
          memcpy(&v, r + 4, 4);
          if (magic == kVolumeMagicD && v >= 0.0f && v <= 1.0f) {
            float d = v > gVolume ? v - gVolume : gVolume - v;
            if (gVolume < 0.0f || d > 0.002f) {
              gVolume = v;
              system_volume_set_d(v);
            }
          }
        }
      }
    } else {
      usleep(500 * 1000);
    }
    float v = system_volume_d();
    if (v < 0.0f) continue;
    float d = v > gVolume ? v - gVolume : gVolume - v;
    if (gVolume < 0.0f || d > 0.002f) {
      gVolume = v;
      volume_report_d(v);
    }
  }
  return NULL;
}

static OSStatus Initialize(AudioServerPlugInDriverRef driver, AudioServerPlugInHostRef host) {
  (void)driver;
  gHost = host;
  ensure_strings();
  mach_timebase_info_data_t tb = {1, 1};
  mach_timebase_info(&tb);
  gNsPerTick = (Float64)tb.numer / (Float64)tb.denom;
  gHostTicksPerFrame = (1e9 / kSampleRate) * (Float64)tb.denom / (Float64)tb.numer;
  signal(SIGPIPE_DARWIN, SIG_IGN_DARWIN);

  (void)speaker_format_ios();
  pthread_mutex_lock(&gLock);
  open_speaker_locked();
  /* mic opened lazily in StartIO(kMic) */
  pthread_mutex_unlock(&gLock);
  gVolumeDev = open("/dev/idroid-volume", O_RDWR_DARWIN | O_CLOEXEC_DARWIN);
  if (gVolumeDev >= 0) {
    int one = 1;
    (void)setsockopt(gVolumeDev, 0xffff /* SOL_SOCKET */, 0x1022 /* SO_NOSIGPIPE */, &one, sizeof(one));
    gVolume = system_volume_d();
    if (gVolume >= 0.0f) volume_report_d(gVolume);
    pthread_t_d vt = NULL;
    if (pthread_create(&vt, NULL, volume_reader_d, NULL) == 0) pthread_detach(vt);
  }
  return kAudioHardwareNoError;
}

static OSStatus CreateDevice(AudioServerPlugInDriverRef d, CFDictionaryRef desc,
                             const AudioServerPlugInClientInfo* c, AudioObjectID* out) {
  (void)d; (void)desc; (void)c; (void)out;
  return kAudioHardwareUnsupportedOperationError;
}
static OSStatus DestroyDevice(AudioServerPlugInDriverRef d, AudioObjectID dev) {
  (void)d; (void)dev;
  return kAudioHardwareUnsupportedOperationError;
}
static OSStatus AddDeviceClient(AudioServerPlugInDriverRef d, AudioObjectID dev,
                                const AudioServerPlugInClientInfo* c) {
  (void)d; (void)dev; (void)c;
  return kAudioHardwareNoError;
}
static OSStatus RemoveDeviceClient(AudioServerPlugInDriverRef d, AudioObjectID dev,
                                   const AudioServerPlugInClientInfo* c) {
  (void)d; (void)dev; (void)c;
  return kAudioHardwareNoError;
}
static OSStatus PerformDeviceConfigurationChange(AudioServerPlugInDriverRef d, AudioObjectID dev,
                                                 UInt64 act, void* info) {
  (void)d; (void)dev; (void)act; (void)info;
  return kAudioHardwareNoError;
}
static OSStatus AbortDeviceConfigurationChange(AudioServerPlugInDriverRef d, AudioObjectID dev,
                                               UInt64 act, void* info) {
  (void)d; (void)dev; (void)act; (void)info;
  return kAudioHardwareNoError;
}

static OSStatus StartIO(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client) {
  (void)driver;
  (void)client;
  const int i = device_index(device);
  if (i < 0) return kAudioHardwareBadObjectError;
  pthread_mutex_lock(&gLock);
  if (gIOClients[i]++ == 0) {
    gPeriods[i] = 0;
    gAnchorHostTime[i] = mach_absolute_time();
    if (i == kSpeaker && gSpeaker < 0) {
      open_speaker_locked();
    } else if (i == kActuator && gHaptic < 0) {
      gHaptic = open("/dev/idroid-haptic", O_WRONLY_DARWIN | O_CLOEXEC_DARWIN);
    } else if (i == kMic) {
      remap_mic_locked(true);
      if (gMicShm) {
        // Flush stale buffered mic samples from an earlier recording session
        uint64_t w = __atomic_load_n(&gMicShm->mic_write_pos, __ATOMIC_ACQUIRE);
        __atomic_store_n(&gMicShm->mic_read_pos, w, __ATOMIC_RELEASE);
        uint64_t now_ns = (uint64_t)((Float64)mach_absolute_time() * gNsPerTick);
        __atomic_store_n(&gMicShm->mic_active_until_ns, (now_ns + 2500000000ULL) | 1ULL, __ATOMIC_RELEASE);
      }
    }
  }
  pthread_mutex_unlock(&gLock);
  return kAudioHardwareNoError;
}

static OSStatus StopIO(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client) {
  (void)driver;
  (void)client;
  const int i = device_index(device);
  if (i < 0) return kAudioHardwareBadObjectError;
  pthread_mutex_lock(&gLock);
  if (gIOClients[i] > 0 && --gIOClients[i] == 0) {
    if (i == kMic && gMicShm) {
      __atomic_store_n(&gMicShm->mic_active_until_ns, 0ULL, __ATOMIC_RELEASE);
    }
  }
  pthread_mutex_unlock(&gLock);
  return kAudioHardwareNoError;
}

static OSStatus GetZeroTimeStamp(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client,
                                 Float64* outSampleTime, UInt64* outHostTime, UInt64* outSeed) {
  (void)driver;
  (void)client;
  const int i = device_index(device);
  if (i < 0) return kAudioHardwareBadObjectError;
  const Float64 ticks_per_period = gHostTicksPerFrame * kPeriodFrames;
  pthread_mutex_lock(&gLock);
  UInt64 now = mach_absolute_time();
  if (gAnchorHostTime[i] && ticks_per_period > 0 && now > gAnchorHostTime[i]) {
    UInt64 periods = (UInt64)((now - gAnchorHostTime[i]) / ticks_per_period);
    if (periods > gPeriods[i]) gPeriods[i] = periods;
  }
  *outSampleTime = (Float64)(gPeriods[i] * kPeriodFrames);
  *outHostTime = gAnchorHostTime[i] + (UInt64)(gPeriods[i] * ticks_per_period);
  *outSeed = 1;
  pthread_mutex_unlock(&gLock);
  return kAudioHardwareNoError;
}

static OSStatus WillDoIOOperation(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client,
                                  UInt32 operation, Boolean* outWillDo, Boolean* outWillDoInPlace) {
  (void)driver;
  (void)client;
  if (device == kObjMic) {
    *outWillDo = (operation == kAudioServerPlugInIOOperationReadInput);
  } else {
    *outWillDo = (operation == kAudioServerPlugInIOOperationWriteMix);
  }
  *outWillDoInPlace = 1;
  return kAudioHardwareNoError;
}

static OSStatus BeginIOOperation(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 c,
                                 UInt32 op, UInt32 frames, const AudioServerPlugInIOCycleInfo* cyc) {
  (void)d; (void)dev; (void)c; (void)op; (void)frames; (void)cyc;
  return kAudioHardwareNoError;
}

static OSStatus DoIOOperation(AudioServerPlugInDriverRef driver, AudioObjectID device, AudioObjectID stream,
                              UInt32 client, UInt32 operation, UInt32 frames,
                              const AudioServerPlugInIOCycleInfo* cycle,
                              void* mainBuffer, void* secondaryBuffer) {
  (void)driver; (void)device; (void)client; (void)cycle; (void)secondaryBuffer;
  if (!mainBuffer || frames == 0) return kAudioHardwareNoError;

  if (operation == kAudioServerPlugInIOOperationReadInput && stream == kObjMicStream) {
    size_t want = (size_t)frames * kBytesPerFrame;
    struct IdroidAudioShm* shm = gMicShm;
    if (!shm) {
      memset(mainBuffer, 0, want);
      return kAudioHardwareNoError;
    }
    uint64_t now_ns = (uint64_t)((Float64)mach_absolute_time() * gNsPerTick);
    __atomic_store_n(&shm->mic_active_until_ns, (now_ns + 2000000000ULL) | 1ULL, __ATOMIC_RELEASE);

    uint64_t w = __atomic_load_n(&shm->mic_write_pos, __ATOMIC_ACQUIRE);
    uint64_t r = __atomic_load_n(&shm->mic_read_pos, __ATOMIC_RELAXED);
    if (w < r) r = w;
    uint64_t avail = w - r;
    if (avail > 19200ULL) {  // cap input latency to 100 ms
      r = (w - 9600ULL) & ~3ULL;
      avail = w - r;
    }
    size_t take = (avail >= want) ? want : (size_t)(avail & ~3ULL);
    uint8_t* dst = (uint8_t*)mainBuffer;
    if (take > 0) {
      size_t idx = (size_t)(r & IDROID_AUDIO_RING_MASK);
      size_t first = IDROID_AUDIO_RING_BYTES - idx;
      if (first >= take) {
        memcpy(dst, shm->mic_ring + idx, take);
      } else {
        memcpy(dst, shm->mic_ring + idx, first);
        memcpy(dst + first, shm->mic_ring, take - first);
      }
      __atomic_store_n(&shm->mic_read_pos, r + take, __ATOMIC_RELEASE);
    }
    if (take < want) {
      memset(dst + take, 0, want - take);
    }
    return kAudioHardwareNoError;
  }

  if (operation != kAudioServerPlugInIOOperationWriteMix) return kAudioHardwareNoError;
  if (stream == kObjActuatorStream) {
    if (gHaptic >= 0) (void)write(gHaptic, mainBuffer, (size_t)frames * 2);
    return kAudioHardwareNoError;
  }
  if (stream == kObjStream) {
    int fd = gSpeaker;
    if (fd < 0) {
      pthread_mutex_lock(&gLock);
      open_speaker_locked();
      fd = gSpeaker;
      pthread_mutex_unlock(&gLock);
    }
    if (fd >= 0) {
      if (gSpeakerChannels == kChannels) {
        ssize_t w = write(fd, mainBuffer, (size_t)frames * kBytesPerFrame);
        if (w < 0 && *__error() != EAGAIN_DARWIN) {
          pthread_mutex_lock(&gLock);
          if (gSpeaker == fd) {
            close(gSpeaker);
            gSpeaker = -1;
            open_speaker_locked();
            fd = gSpeaker;
          }
          pthread_mutex_unlock(&gLock);
          if (fd >= 0) (void)write(fd, mainBuffer, (size_t)frames * kBytesPerFrame);
        }
      } else {
        const int16_t* src = (const int16_t*)mainBuffer;
        int16_t stereo[512 * kChannels];
        UInt32 done = 0;
        while (done < frames) {
          UInt32 chunk = frames - done;
          if (chunk > 512) chunk = 512;
          const int16_t* in = src + (size_t)done * gSpeakerChannels;
          for (UInt32 ci = 0; ci < chunk; ++ci) {
            int32_t l = (int32_t)in[ci * 4 + 0] + (int32_t)in[ci * 4 + 2];
            int32_t r = (int32_t)in[ci * 4 + 1] + (int32_t)in[ci * 4 + 3];
            stereo[ci * 2 + 0] = (int16_t)(l > 32767 ? 32767 : (l < -32768 ? -32768 : l));
            stereo[ci * 2 + 1] = (int16_t)(r > 32767 ? 32767 : (r < -32768 ? -32768 : r));
          }
          if (write(fd, stereo, (size_t)chunk * kBytesPerFrame) < 0) break;
          done += chunk;
        }
      }
    }
  }
  return kAudioHardwareNoError;
}

static OSStatus EndIOOperation(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 c,
                               UInt32 op, UInt32 frames, const AudioServerPlugInIOCycleInfo* cyc) {
  (void)d; (void)dev; (void)c; (void)op; (void)frames; (void)cyc;
  return kAudioHardwareNoError;
}

static AudioServerPlugInDriverInterface gInterface = {
    NULL,
    QueryInterface,
    AddRef,
    Release,
    Initialize,
    CreateDevice,
    DestroyDevice,
    AddDeviceClient,
    RemoveDeviceClient,
    PerformDeviceConfigurationChange,
    AbortDeviceConfigurationChange,
    HasProperty,
    IsPropertySettable,
    GetPropertyDataSize,
    GetPropertyData,
    SetPropertyData,
    StartIO,
    StopIO,
    GetZeroTimeStamp,
    WillDoIOOperation,
    BeginIOOperation,
    DoIOOperation,
    EndIOOperation,
};
static AudioServerPlugInDriverInterface* gInterfacePtr = &gInterface;
static AudioServerPlugInDriverRef gDriver = &gInterfacePtr;

static HRESULT QueryInterface(void* driver, REFIID iid, LPVOID* outInterface) {
  CFUUIDRef wanted = CFUUIDCreateFromUUIDBytes(NULL, iid);
  // IUnknownUUID: 00000000-0000-0000-C000-000000000046
  CFUUIDRef iunk = CFUUIDGetConstantUUIDWithBytes(NULL, 0x00,0x00,0x00,0x00, 0x00,0x00, 0x00,0x00,
                                                  0xC0,0x00, 0x00,0x00,0x00,0x00,0x00,0x46);
  // kAudioServerPlugInDriverInterfaceUUID: EEA5773D-CC43-49F1-8E00-8F96E7D23B17
  CFUUIDRef drv_uuid = CFUUIDGetConstantUUIDWithBytes(NULL, 0xEE,0xA5,0x77,0x3D, 0xCC,0x43, 0x49,0xF1,
                                                      0x8E,0x00, 0x8F,0x96,0xE7,0xD2,0x3B,0x17);
  bool ours = wanted && (CFEqual(wanted, iunk) || CFEqual(wanted, drv_uuid));
  if (wanted) CFRelease(wanted);
  if (!ours) {
    *outInterface = NULL;
    return E_NOINTERFACE;
  }
  AddRef(driver);
  *outInterface = (LPVOID)gDriver;
  return S_OK;
}

__attribute__((visibility("default")))
void* IDroidAudio_Create(CFAllocatorRef allocator, CFUUIDRef requestedType) {
  (void)allocator;
  // kAudioServerPlugInTypeUUID: 443ABAB8-E7B3-491A-B985-BEB9187030DB
  CFUUIDRef type_uuid = CFUUIDGetConstantUUIDWithBytes(NULL, 0x44,0x3A,0xBA,0xB8, 0xE7,0xB3, 0x49,0x1A,
                                                       0xB9,0x85, 0xBE,0xB9,0x18,0x70,0x30,0xDB);
  if (!requestedType || !CFEqual(requestedType, type_uuid)) return NULL;
  ensure_strings();
  return (void*)gDriver;
}
#endif
