#include "PlatformAudioDeviceCatalog.h"

namespace auralis::audio {

std::vector<DeviceInfo>
PlatformAudioDeviceCatalog::Enumerate(std::string *error) {
  if (error) *error = "No native audio adapter is installed on this platform";
  return {};
}

const char *PlatformAudioDeviceCatalog::BackendName() noexcept {
  return "portable-null";
}

} // namespace auralis::audio
