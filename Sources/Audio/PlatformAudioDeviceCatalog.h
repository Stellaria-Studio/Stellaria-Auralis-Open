#pragma once

#include <string>
#include <vector>

namespace auralis::audio {

enum class DeviceFlow { Input, Output };

struct DeviceInfo {
  std::string id;
  std::string name;
  DeviceFlow flow = DeviceFlow::Input;
  bool isDefault = false;
};

// The only OS-facing audio discovery contract used by the product ViewModel.
// Realtime engines consume the stable device id, never a platform object.
class PlatformAudioDeviceCatalog {
public:
  static std::vector<DeviceInfo> Enumerate(std::string *error = nullptr);
  static const char *BackendName() noexcept;
};

} // namespace auralis::audio
