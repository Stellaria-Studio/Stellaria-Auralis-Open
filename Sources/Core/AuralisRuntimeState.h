#pragma once

namespace auralis {

// Pure control-plane projection shared by Engine::Statistics() and unit tests.
// "sessionRunning" deliberately describes the user's live engine/worker
// session, while "audioStreamActive" describes the current AUHAL units.  A
// device recovery may therefore report sessionRunning=true and
// audioStreamActive=false without pretending the user stopped the session.
struct AuralisRuntimeState {
    bool sessionRunning = false;
    bool audioStreamActive = false;
    bool audioWaitingForDevice = false;
    bool audioRecovering = false;
};

constexpr AuralisRuntimeState ResolveAuralisRuntimeState(
    bool workerRequested,
    bool audioStreamActive,
    bool recoveryPending,
    bool retryPending,
    bool deviceLost) noexcept {
    return {
        .sessionRunning = workerRequested,
        .audioStreamActive = audioStreamActive,
        .audioWaitingForDevice =
            workerRequested && !audioStreamActive,
        .audioRecovering =
            workerRequested &&
            (recoveryPending || retryPending || deviceLost),
    };
}

} // namespace auralis
