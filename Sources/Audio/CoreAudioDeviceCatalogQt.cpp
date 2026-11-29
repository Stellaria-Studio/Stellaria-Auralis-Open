#include "PlatformAudioDeviceCatalog.h"

#include <CoreAudio/CoreAudio.h>
#include <CoreFoundation/CoreFoundation.h>

namespace auralis::audio {
namespace {
std::string Utf8(CFStringRef value) {
  if (!value) return {};
  char buffer[1024]{};
  return CFStringGetCString(value, buffer, sizeof(buffer), kCFStringEncodingUTF8)
             ? std::string(buffer)
             : std::string{};
}

void Append(AudioObjectPropertyScope scope, DeviceFlow flow,
            std::vector<DeviceInfo> *result) {
  AudioObjectPropertyAddress devicesAddress{
      kAudioHardwarePropertyDevices, kAudioObjectPropertyScopeGlobal,
      kAudioObjectPropertyElementMain};
  UInt32 bytes = 0;
  if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &devicesAddress,
                                     0, nullptr, &bytes) != noErr)
    return;
  std::vector<AudioDeviceID> devices(bytes / sizeof(AudioDeviceID));
  if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &devicesAddress, 0,
                                 nullptr, &bytes, devices.data()) != noErr)
    return;
  for (auto device : devices) {
    AudioObjectPropertyAddress streams{kAudioDevicePropertyStreams, scope,
                                       kAudioObjectPropertyElementMain};
    UInt32 streamBytes = 0;
    if (AudioObjectGetPropertyDataSize(device, &streams, 0, nullptr,
                                       &streamBytes) != noErr || streamBytes == 0)
      continue;
    CFStringRef uid = nullptr;
    CFStringRef name = nullptr;
    UInt32 valueBytes = sizeof(CFStringRef);
    AudioObjectPropertyAddress uidAddress{kAudioDevicePropertyDeviceUID,
                                          kAudioObjectPropertyScopeGlobal,
                                          kAudioObjectPropertyElementMain};
    AudioObjectPropertyAddress nameAddress{kAudioObjectPropertyName,
                                           kAudioObjectPropertyScopeGlobal,
                                           kAudioObjectPropertyElementMain};
    AudioObjectGetPropertyData(device, &uidAddress, 0, nullptr, &valueBytes, &uid);
    valueBytes = sizeof(CFStringRef);
    AudioObjectGetPropertyData(device, &nameAddress, 0, nullptr, &valueBytes, &name);
    result->push_back({Utf8(uid), Utf8(name), flow, false});
    if (uid) CFRelease(uid);
    if (name) CFRelease(name);
  }
}
} // namespace

std::vector<DeviceInfo>
PlatformAudioDeviceCatalog::Enumerate(std::string *error) {
  std::vector<DeviceInfo> result;
  Append(kAudioDevicePropertyScopeInput, DeviceFlow::Input, &result);
  Append(kAudioDevicePropertyScopeOutput, DeviceFlow::Output, &result);
  if (result.empty() && error) *error = "CoreAudio reported no active endpoints";
  return result;
}

const char *PlatformAudioDeviceCatalog::BackendName() noexcept {
  return "CoreAudio";
}
} // namespace auralis::audio
