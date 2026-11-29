#include "BasicXService.h"

#include "BasicX/BasicXCudaDriver.h"

namespace auralis {

BasicXStatus BasicXService::InspectDevice() const {
  BasicXStatus result;
#if defined(_WIN32)
  Stellaria::BasicX::CudaDriverDevice device;
  std::string error;
  result.ready = device.Initialize(0, &error);
  if (!result.ready) {
    result.summary = QStringLiteral("BasicX CPU fallback · %1")
                         .arg(QString::fromStdString(error));
    result.deviceName = QStringLiteral("CPU reference");
    result.deviceKey = QStringLiteral("cpu-reference-v1");
    return result;
  }
  const auto &caps = device.Capabilities();
  result.deviceName = QString::fromStdString(caps.name);
  result.deviceKey = QString::fromStdString(caps.deviceCacheKey);
  result.memoryBytes = caps.totalMemoryBytes;
  result.computeMajor = static_cast<int>(caps.computeMajor);
  result.computeMinor = static_cast<int>(caps.computeMinor);
  result.summary = QStringLiteral("BasicX · CUDA Driver · SM %1.%2 · %3 GiB")
                       .arg(result.computeMajor)
                       .arg(result.computeMinor)
                       .arg(static_cast<double>(result.memoryBytes) /
                                (1024.0 * 1024.0 * 1024.0),
                            0, 'f', 1);
#elif defined(__APPLE__)
  result.ready = true;
  result.deviceName = QStringLiteral("Apple GPU");
  result.deviceKey = QStringLiteral("apple-metal-runtime");
  result.summary = QStringLiteral("BasicX · Metal runtime");
#else
  result.deviceName = QStringLiteral("CPU reference");
  result.deviceKey = QStringLiteral("cpu-reference-v1");
  result.summary = QStringLiteral("BasicX · portable CPU reference");
#endif
  return result;
}

} // namespace auralis
