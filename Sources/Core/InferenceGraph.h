#pragma once

#include "AuralisC.h"
#include "SafeRVCImporter.h"
#include "RHI/Extensions/ComputeGraph/ComputeGraphExtension.h"

namespace auralis {

class InferenceGraph {
public:
    // Builds the realtime RVC semantic-stage DAG consumed by BasicX/SPX.
    // A node is a scheduling and backend-lowering boundary (for example,
    // ContentVec or synthesis), not a claim that the model is a single op.
    Stellaria::RHI::Extensions::ComputeGraphSchedulePlan
    Build(const RVCModelInfo& model, uint32_t backendPreference = AuralisBackendAuto) const;
};

} // namespace auralis
