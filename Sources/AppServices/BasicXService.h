#pragma once

#include <QString>

namespace auralis {

struct BasicXStatus {
  bool ready = false;
  QString deviceName;
  QString deviceKey;
  QString summary;
  quint64 memoryBytes = 0;
  int computeMajor = 0;
  int computeMinor = 0;
};

class BasicXService final {
public:
  BasicXStatus InspectDevice() const;
};

} // namespace auralis
