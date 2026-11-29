#pragma once

#include "RHI/Extensions/ComputeGraph/ComputeGraphExtension.h"

#include <cstdint>
#include <string>
#include <vector>

namespace auralis::workstation {

enum class ProviderIntegrationLevel : uint8_t {
  Rejected = 0,
  Managed = 1,
  Hybrid = 2,
  Native = 3,
};

struct SPXRegionCandidate {
  std::string id;
  std::string semantic;
  std::vector<std::string> operatorFamilies;
  std::string preferredProfile = "SP12";
  std::string qualityGate;
  uint64_t estimatedWorkingSetBytes = 0;
  bool dynamicShape = false;
  bool stateful = false;
  bool trainingCandidate = false;
};

struct ModelIntakeManifest {
  uint32_t schemaVersion = 1;
  std::string providerId;
  std::string displayName;
  std::string upstream;
  std::string codeLicense;
  std::string weightLicense;
  ProviderIntegrationLevel level = ProviderIntegrationLevel::Managed;
  bool trustedSource = false;
  bool allowNetworkDuringDiscovery = false;
  bool isolatedProviderFallback = true;
  std::vector<SPXRegionCandidate> candidates;
};

struct ModelIntakeValidation {
  bool valid = false;
  std::vector<std::string> errors;
};

struct ModelIntakeSchedule {
  Stellaria::RHI::Extensions::ComputeGraphSchedulePlan plan;
  ModelIntakeValidation validation;
  std::string summary;
};

ModelIntakeValidation ValidateModelIntakeManifest(
    const ModelIntakeManifest &manifest);

ModelIntakeSchedule BuildModelQualificationSchedule(
    const ModelIntakeManifest &manifest);

std::vector<ModelIntakeManifest> KnownAudioModelIntakes();

} // namespace auralis::workstation
