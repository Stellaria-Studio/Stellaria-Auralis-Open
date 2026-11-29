#pragma once

#include <SOF/Audio/AdaptiveAudioClock.h>
#include "LockFreeRingBuffer.h"

namespace auralis {
using Stellaria::SOF::Audio::AudioClockDriftConfiguration;
using Stellaria::SOF::Audio::AudioClockDriftSnapshot;
using Stellaria::SOF::Audio::AudioClockOccupancyController;
using Stellaria::SOF::Audio::AdaptiveAudioClockRenderResult;
using Stellaria::SOF::Audio::AdaptiveAudioClockOutput;
using Stellaria::SOF::Audio::ResolveBlockProducerAudioClockConfiguration;
}
