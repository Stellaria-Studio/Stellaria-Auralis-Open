#include "CoreAudioEngine.h"

#import <AudioToolbox/AudioToolbox.h>
#import <AudioUnit/AudioUnit.h>
#import <CoreAudio/CoreAudio.h>
#import <dispatch/dispatch.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <memory>
#include <sstream>
#include <thread>
#include <vector>

namespace auralis {

struct ControlToken {
    std::atomic<CoreAudioEngine::Impl*> owner{nullptr};
};

struct CoreAudioEngine::Impl {
    struct OutputContext {
        Impl* owner = nullptr;
        bool monitor = false;
        // Q16 avoids a non-atomic float shared by the two output render
        // threads.  The callback walks it towards targetGain without locking.
        std::atomic<int32_t> gainQ16{65536};
        std::atomic<int32_t> targetGainQ16{65536};
        std::atomic<uint64_t> resetEpoch{0u};
        std::atomic<double> correctionPpm{0.0};
        std::atomic<uint64_t> bufferFillFrames{0u};
        std::atomic<uint64_t> targetFillFrames{0u};
        std::atomic<uint64_t> correctionFrames{0u};
        std::atomic<uint64_t> underflowEvents{0u};
        std::atomic<uint64_t> underflowFrames{0u};
        std::atomic<uint64_t> overflowEvents{0u};
        std::atomic<uint64_t> overflowFrames{0u};
        std::atomic<uint64_t> clockResetEvents{0u};
        std::atomic<bool> prefilling{true};
        // The engine publishes mono audio, while physical/loopback devices
        // commonly expose stereo client streams. Keep one callback-local
        // mono staging area per output unit so the render callback can
        // duplicate the signal into every client channel without allocating
        // or sharing mutable storage between the two output threads.
        std::array<float, 8192> monoScratch{};
    };

    struct Listener {
        AudioObjectID object = kAudioObjectUnknown;
        AudioObjectPropertyAddress address{};
    };

    AudioUnit inputUnit = nullptr;
    AudioUnit outputUnit = nullptr;
    AudioUnit monitorUnit = nullptr;
    InputCallback input = nullptr;
    OutputCallback output = nullptr;
    OutputCallback monitorOutput = nullptr;
    void* userData = nullptr;
    dispatch_queue_t controlQueue = nullptr;
    std::shared_ptr<ControlToken> controlToken;
    std::atomic<bool> wantsRunning{false};
    std::atomic<bool> running{false};
    std::atomic<bool> callbacksEnabled{false};
    std::atomic<uint32_t> callbacksInFlight{0};
    std::atomic<bool> propertyCallbacksEnabled{true};
    std::atomic<uint32_t> propertyCallbacksInFlight{0};
    std::atomic<bool> recoveryPending{false};
    std::atomic<bool> retryPending{false};
    std::atomic<bool> deviceLost{false};
    std::atomic<uint64_t> recoveryRequests{0};
    std::atomic<uint64_t> recoveryAttempts{0};
    std::atomic<uint64_t> deviceLosses{0};
    std::atomic<uint64_t> inputNominalRateChanges{0};
    std::atomic<uint64_t> outputNominalRateChanges{0};
    std::atomic<double> inputNominalRate{0.0};
    std::atomic<double> outputNominalRate{0.0};
    std::atomic<double> monitorNominalRate{0.0};
    std::array<float, 8192> inputScratch{};
    std::string inputUID;
    std::string outputUID;
    std::string monitorOutputUID;
    AudioDeviceID inputDevice = kAudioObjectUnknown;
    AudioDeviceID outputDevice = kAudioObjectUnknown;
    AudioDeviceID monitorDevice = kAudioObjectUnknown;
    std::vector<Listener> listeners;
    OutputContext outputContext{this, false};
    OutputContext monitorContext{this, true};
};

namespace {

constexpr int32_t kUnityQ16 = 65536;
constexpr uint32_t kFadeFrames = 240; // Five milliseconds at our 48 kHz client rate.
constexpr int32_t kGainStepQ16 = (kUnityQ16 + static_cast<int32_t>(kFadeFrames) - 1) /
                                 static_cast<int32_t>(kFadeFrames);

std::string StatusMessage(const char* operation, OSStatus status) {
    std::ostringstream out;
    out << operation << " failed (Core Audio " << status << ')';
    return out.str();
}

AudioStreamBasicDescription FloatMono48k() {
    AudioStreamBasicDescription format{};
    format.mSampleRate = 48000.0;
    format.mFormatID = kAudioFormatLinearPCM;
    format.mFormatFlags = kAudioFormatFlagIsFloat |
                          kAudioFormatFlagIsPacked |
                          kAudioFormatFlagsNativeEndian;
    format.mBytesPerPacket = sizeof(float);
    format.mFramesPerPacket = 1;
    format.mBytesPerFrame = sizeof(float);
    format.mChannelsPerFrame = 1;
    format.mBitsPerChannel = 32;
    return format;
}

AudioStreamBasicDescription FloatStereo48k() {
    AudioStreamBasicDescription format = FloatMono48k();
    // Audio Units use planar Float32 as their canonical multichannel client
    // format. AirPods Max on macOS 27 beta can stall IOProc creation for an
    // interleaved custom AUHAL client format, while the canonical planar form
    // is accepted and lets us feed both ears explicitly.
    format.mFormatFlags |= kAudioFormatFlagIsNonInterleaved;
    format.mBytesPerPacket = sizeof(float);
    format.mBytesPerFrame = sizeof(float);
    format.mChannelsPerFrame = 2u;
    return format;
}

bool ResolveDefaultDevice(AudioObjectPropertySelector selector,
                          AudioDeviceID* device,
                          std::string* error) {
    AudioObjectPropertyAddress address{
        selector, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    UInt32 size = sizeof(*device);
    const OSStatus status = AudioObjectGetPropertyData(
        kAudioObjectSystemObject, &address, 0, nullptr, &size, device);
    if (status != noErr || *device == kAudioObjectUnknown) {
        if (error) *error = StatusMessage("resolve default audio device", status);
        return false;
    }
    return true;
}

bool ResolveDevice(const std::string& uid,
                   AudioObjectPropertySelector defaultSelector,
                   AudioDeviceID* device,
                   std::string* error) {
    if (uid.empty()) return ResolveDefaultDevice(defaultSelector, device, error);
    CFStringRef uidString = CFStringCreateWithCString(
        kCFAllocatorDefault, uid.c_str(), kCFStringEncodingUTF8);
    if (!uidString) {
        if (error) *error = "audio device UID is not valid UTF-8";
        return false;
    }
    AudioObjectPropertyAddress address{
        // The deprecated DeviceForUID property expects an
        // AudioValueTranslation. Its newer replacement accepts the UID as
        // qualifier data and returns the AudioDeviceID directly.
        kAudioHardwarePropertyTranslateUIDToDevice,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain};
    UInt32 size = sizeof(*device);
    const OSStatus status = AudioObjectGetPropertyData(
        kAudioObjectSystemObject, &address, sizeof(uidString), &uidString, &size, device);
    CFRelease(uidString);
    if (status != noErr || *device == kAudioObjectUnknown) {
        if (error) *error = StatusMessage("resolve audio device UID", status);
        return false;
    }
    return true;
}

uint32_t ChannelCount(AudioDeviceID device, AudioObjectPropertyScope scope) {
    AudioObjectPropertyAddress address{
        kAudioDevicePropertyStreamConfiguration, scope, kAudioObjectPropertyElementMain};
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(device, &address, 0, nullptr, &size) != noErr ||
        size < offsetof(AudioBufferList, mBuffers)) {
        return 0;
    }
    std::vector<uint8_t> storage(size);
    auto* list = reinterpret_cast<AudioBufferList*>(storage.data());
    if (AudioObjectGetPropertyData(device, &address, 0, nullptr, &size, list) != noErr) {
        return 0;
    }
    uint32_t channels = 0;
    for (UInt32 index = 0; index < list->mNumberBuffers; ++index) {
        channels += list->mBuffers[index].mNumberChannels;
    }
    return channels;
}

double NominalSampleRate(AudioDeviceID device) {
    AudioObjectPropertyAddress address{
        kAudioDevicePropertyNominalSampleRate,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain};
    Float64 rate = 0.0;
    UInt32 size = sizeof(rate);
    return AudioObjectGetPropertyData(device, &address, 0, nullptr, &size, &rate) == noErr
               ? rate
               : 0.0;
}

AudioComponent HALComponent() {
    AudioComponentDescription description{};
    description.componentType = kAudioUnitType_Output;
    description.componentSubType = kAudioUnitSubType_HALOutput;
    description.componentManufacturer = kAudioUnitManufacturer_Apple;
    return AudioComponentFindNext(nullptr, &description);
}

bool SetUnitProperty(AudioUnit unit,
                     AudioUnitPropertyID property,
                     AudioUnitScope scope,
                     AudioUnitElement element,
                     const void* value,
                     UInt32 size,
                     const char* operation,
                     std::string* error) {
    const OSStatus status = AudioUnitSetProperty(unit, property, scope, element, value, size);
    if (status != noErr) {
        if (error) *error = StatusMessage(operation, status);
        return false;
    }
    return true;
}

class CallbackGuard {
public:
    explicit CallbackGuard(CoreAudioEngine::Impl* impl) : m_impl(impl) {
        if (!m_impl || !m_impl->callbacksEnabled.load(std::memory_order_acquire)) return;
        m_impl->callbacksInFlight.fetch_add(1, std::memory_order_acq_rel);
        if (m_impl->callbacksEnabled.load(std::memory_order_acquire)) {
            m_active = true;
        } else {
            m_impl->callbacksInFlight.fetch_sub(1, std::memory_order_acq_rel);
        }
    }

    ~CallbackGuard() {
        if (m_active) m_impl->callbacksInFlight.fetch_sub(1, std::memory_order_acq_rel);
    }

    explicit operator bool() const { return m_active; }

private:
    CoreAudioEngine::Impl* m_impl = nullptr;
    bool m_active = false;
};

void ApplyFade(CoreAudioEngine::Impl::OutputContext* context,
               float* samples,
               uint32_t frameCount) {
    if (!context || !samples) return;
    int32_t gain = context->gainQ16.load(std::memory_order_relaxed);
    const int32_t target = context->targetGainQ16.load(std::memory_order_acquire);
    for (uint32_t frame = 0; frame < frameCount; ++frame) {
        if (gain < target) gain = std::min(target, gain + kGainStepQ16);
        if (gain > target) gain = std::max(target, gain - kGainStepQ16);
        samples[frame] *= static_cast<float>(gain) / static_cast<float>(kUnityQ16);
    }
    context->gainQ16.store(gain, std::memory_order_release);
}

void ClearOutputBuffers(AudioBufferList* data, uint32_t frameCount) noexcept {
    if (!data) return;
    for (UInt32 index = 0; index < data->mNumberBuffers; ++index) {
        AudioBuffer& buffer = data->mBuffers[index];
        float* samples = static_cast<float*>(buffer.mData);
        if (!samples) continue;
        const size_t channels =
            std::max<size_t>(1u, buffer.mNumberChannels);
        const size_t fallbackSamples =
            static_cast<size_t>(frameCount) * channels;
        const size_t sampleCapacity =
            buffer.mDataByteSize == 0u
                ? fallbackSamples
                : static_cast<size_t>(buffer.mDataByteSize) /
                      sizeof(float);
        std::fill_n(samples, sampleCapacity, 0.0f);
    }
}

void CopyMonoToOutputBuffers(const float* mono,
                             uint32_t frameCount,
                             AudioBufferList* data) noexcept {
    if (!mono || !data) return;
    for (UInt32 index = 0; index < data->mNumberBuffers; ++index) {
        AudioBuffer& buffer = data->mBuffers[index];
        float* samples = static_cast<float*>(buffer.mData);
        if (!samples) continue;
        const size_t channels =
            std::max<size_t>(1u, buffer.mNumberChannels);
        const size_t fallbackSamples =
            static_cast<size_t>(frameCount) * channels;
        const size_t sampleCapacity =
            buffer.mDataByteSize == 0u
                ? fallbackSamples
                : static_cast<size_t>(buffer.mDataByteSize) /
                      sizeof(float);
        const size_t writableFrames =
            std::min<size_t>(frameCount, sampleCapacity / channels);
        for (size_t frame = 0; frame < writableFrames; ++frame) {
            const float sample = mono[frame];
            for (size_t channel = 0; channel < channels; ++channel) {
                samples[frame * channels + channel] = sample;
            }
        }
        const size_t writtenSamples = writableFrames * channels;
        if (writtenSamples < sampleCapacity) {
            std::fill(
                samples + writtenSamples,
                samples + sampleCapacity,
                0.0f);
        }
    }
}

OSStatus InputProc(void* userData,
                   AudioUnitRenderActionFlags* flags,
                   const AudioTimeStamp* timeStamp,
                   UInt32,
                   UInt32 frameCount,
                   AudioBufferList*) {
    auto* impl = static_cast<CoreAudioEngine::Impl*>(userData);
    CallbackGuard guard(impl);
    if (!guard || frameCount > impl->inputScratch.size()) return noErr;

    AudioBufferList buffers{};
    buffers.mNumberBuffers = 1;
    buffers.mBuffers[0].mNumberChannels = 1;
    buffers.mBuffers[0].mDataByteSize = frameCount * sizeof(float);
    buffers.mBuffers[0].mData = impl->inputScratch.data();
    const OSStatus status = AudioUnitRender(
        impl->inputUnit, flags, timeStamp, 1, frameCount, &buffers);
    if (status == noErr && impl->input) {
        impl->input(impl->userData, impl->inputScratch.data(), frameCount);
    }
    return status;
}

OSStatus OutputProc(void* userData,
                    AudioUnitRenderActionFlags* flags,
                    const AudioTimeStamp*,
                    UInt32,
                    UInt32 frameCount,
                    AudioBufferList* data) {
    auto* context = static_cast<CoreAudioEngine::Impl::OutputContext*>(userData);
    auto* impl = context ? context->owner : nullptr;
    CallbackGuard guard(impl);
    if (!data || data->mNumberBuffers == 0) return noErr;
    if (!guard || !context ||
        frameCount > context->monoScratch.size()) {
        ClearOutputBuffers(data, frameCount);
        if (flags)
            *flags |= kAudioUnitRenderAction_OutputIsSilence;
        return noErr;
    }

    const CoreAudioEngine::OutputCallback callback =
        context->monitor ? impl->monitorOutput : impl->output;
    if (!callback) {
        ClearOutputBuffers(data, frameCount);
        if (flags)
            *flags |= kAudioUnitRenderAction_OutputIsSilence;
        return noErr;
    }
    callback(
        impl->userData, context->monoScratch.data(), frameCount);
    ApplyFade(
        context, context->monoScratch.data(), frameCount);
    CopyMonoToOutputBuffers(
        context->monoScratch.data(), frameCount, data);
    // AUHAL may carry OutputIsSilence across the initial prefill callbacks.
    // Once we have supplied a real client buffer, leaving that bit set permits
    // the downstream converter/mixer to skip the non-zero samples entirely.
    if (flags)
        *flags &= ~kAudioUnitRenderAction_OutputIsSilence;
    return noErr;
}

bool CreateInputUnit(CoreAudioEngine::Impl* impl, AudioDeviceID device, std::string* error) {
    AudioComponent component = HALComponent();
    if (!component || AudioComponentInstanceNew(component, &impl->inputUnit) != noErr) {
        if (error) *error = "cannot create AUHAL input unit";
        return false;
    }
    UInt32 enabled = 1;
    UInt32 disabled = 0;
    AudioStreamBasicDescription format = FloatMono48k();
    AURenderCallbackStruct callback{InputProc, impl};
    return SetUnitProperty(impl->inputUnit, kAudioOutputUnitProperty_EnableIO,
                           kAudioUnitScope_Input, 1, &enabled, sizeof(enabled),
                           "enable AUHAL input", error) &&
           SetUnitProperty(impl->inputUnit, kAudioOutputUnitProperty_EnableIO,
                           kAudioUnitScope_Output, 0, &disabled, sizeof(disabled),
                           "disable AUHAL input-unit output", error) &&
           SetUnitProperty(impl->inputUnit, kAudioOutputUnitProperty_CurrentDevice,
                           kAudioUnitScope_Global, 0, &device, sizeof(device),
                           "select AUHAL input device", error) &&
           SetUnitProperty(impl->inputUnit, kAudioUnitProperty_StreamFormat,
                           kAudioUnitScope_Output, 1, &format, sizeof(format),
                           "set AUHAL input client format", error) &&
           SetUnitProperty(impl->inputUnit, kAudioOutputUnitProperty_SetInputCallback,
                           kAudioUnitScope_Global, 0, &callback, sizeof(callback),
                           "set AUHAL input callback", error);
}

bool CreateOutputUnit(AudioUnit* unit,
                      AudioDeviceID device,
                      AURenderCallbackStruct callback,
                      const char* label,
                      std::string* error) {
    AudioComponent component = HALComponent();
    if (!component || AudioComponentInstanceNew(component, unit) != noErr) {
        if (error) *error = std::string("cannot create AUHAL ") + label;
        return false;
    }
    UInt32 enabled = 1;
    UInt32 disabled = 0;
    AudioStreamBasicDescription format = FloatStereo48k();
    return SetUnitProperty(*unit, kAudioOutputUnitProperty_EnableIO,
                           kAudioUnitScope_Input, 1, &disabled, sizeof(disabled),
                           "disable AUHAL output-unit input", error) &&
           SetUnitProperty(*unit, kAudioOutputUnitProperty_EnableIO,
                           kAudioUnitScope_Output, 0, &enabled, sizeof(enabled),
                           "enable AUHAL output", error) &&
           SetUnitProperty(*unit, kAudioOutputUnitProperty_CurrentDevice,
                           kAudioUnitScope_Global, 0, &device, sizeof(device),
                           "select AUHAL output device", error) &&
           SetUnitProperty(*unit, kAudioUnitProperty_StreamFormat,
                           kAudioUnitScope_Input, 0, &format, sizeof(format),
                           "set AUHAL output client format", error) &&
           SetUnitProperty(*unit, kAudioUnitProperty_SetRenderCallback,
                           kAudioUnitScope_Input, 0, &callback, sizeof(callback),
                           "set AUHAL output callback", error);
}

bool InitializeAndStart(AudioUnit unit, const char* label, std::string* error) {
    const OSStatus initialize = AudioUnitInitialize(unit);
    if (initialize != noErr) {
        if (error) *error = StatusMessage(label, initialize);
        return false;
    }
    const OSStatus start = AudioOutputUnitStart(unit);
    if (start != noErr) {
        if (error) *error = StatusMessage(label, start);
        return false;
    }
    return true;
}

void StopAndDispose(AudioUnit* unit) {
    if (!unit || !*unit) return;
    AudioOutputUnitStop(*unit);
    AudioUnitUninitialize(*unit);
    AudioComponentInstanceDispose(*unit);
    *unit = nullptr;
}

void WaitForAudioCallbacks(CoreAudioEngine::Impl* impl) {
    while (impl->callbacksInFlight.load(std::memory_order_acquire) != 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

void StopUnitsLocked(CoreAudioEngine::Impl* impl) {
    impl->callbacksEnabled.store(false, std::memory_order_release);
    // Stop is issued before waiting, so a held render thread cannot be joined
    // by a new callback while the control path is disposing its AudioUnit.
    if (impl->inputUnit) AudioOutputUnitStop(impl->inputUnit);
    if (impl->outputUnit) AudioOutputUnitStop(impl->outputUnit);
    if (impl->monitorUnit) AudioOutputUnitStop(impl->monitorUnit);
    WaitForAudioCallbacks(impl);
    StopAndDispose(&impl->inputUnit);
    StopAndDispose(&impl->outputUnit);
    StopAndDispose(&impl->monitorUnit);
}

void SetOutputTargets(CoreAudioEngine::Impl* impl, int32_t targetQ16) {
    impl->outputContext.targetGainQ16.store(targetQ16, std::memory_order_release);
    impl->monitorContext.targetGainQ16.store(targetQ16, std::memory_order_release);
}

// Kept separate because Core Audio requires the exact C function pointer used
// at registration, not an equivalent lambda expression.
OSStatus DevicePropertyChanged(AudioObjectID,
                               UInt32,
                               const AudioObjectPropertyAddress[],
                               void* clientData);

void RemoveOneListenerLocked(CoreAudioEngine::Impl* impl,
                             const CoreAudioEngine::Impl::Listener& listener) {
    AudioObjectRemovePropertyListener(
        listener.object, &listener.address, DevicePropertyChanged, impl);
}

void ClearListenersLocked(CoreAudioEngine::Impl* impl) {
    for (const CoreAudioEngine::Impl::Listener& listener : impl->listeners) {
        RemoveOneListenerLocked(impl, listener);
    }
    impl->listeners.clear();
}

void AddListenerLocked(CoreAudioEngine::Impl* impl,
                       AudioObjectID object,
                       AudioObjectPropertySelector selector,
                       AudioObjectPropertyScope scope) {
    if (object == kAudioObjectUnknown) return;
    CoreAudioEngine::Impl::Listener listener{
        object, AudioObjectPropertyAddress{selector, scope, kAudioObjectPropertyElementMain}};
    for (const auto& existing : impl->listeners) {
        if (existing.object == listener.object &&
            existing.address.mSelector == listener.address.mSelector &&
            existing.address.mScope == listener.address.mScope &&
            existing.address.mElement == listener.address.mElement) {
            return;
        }
    }
    if (AudioObjectAddPropertyListener(object, &listener.address,
                                       DevicePropertyChanged, impl) == noErr) {
        impl->listeners.push_back(listener);
    }
}

void InstallListenersLocked(CoreAudioEngine::Impl* impl) {
    ClearListenersLocked(impl);
    AddListenerLocked(impl, kAudioObjectSystemObject,
                      kAudioHardwarePropertyDevices, kAudioObjectPropertyScopeGlobal);
    AddListenerLocked(impl, kAudioObjectSystemObject,
                      kAudioHardwarePropertyDefaultInputDevice, kAudioObjectPropertyScopeGlobal);
    AddListenerLocked(impl, kAudioObjectSystemObject,
                      kAudioHardwarePropertyDefaultOutputDevice, kAudioObjectPropertyScopeGlobal);
    for (AudioDeviceID device : {impl->inputDevice, impl->outputDevice, impl->monitorDevice}) {
        if (device == kAudioObjectUnknown) continue;
        AddListenerLocked(impl, device, kAudioDevicePropertyDeviceIsAlive,
                          kAudioObjectPropertyScopeGlobal);
        AddListenerLocked(impl, device, kAudioDevicePropertyNominalSampleRate,
                          kAudioObjectPropertyScopeGlobal);
    }
}

bool ResolveConfiguredDevicesLocked(CoreAudioEngine::Impl* impl, std::string* error) {
    AudioDeviceID input = kAudioObjectUnknown;
    AudioDeviceID output = kAudioObjectUnknown;
    AudioDeviceID monitor = kAudioObjectUnknown;

    const auto resolveRequiredWithDefault =
        [&](std::string* uid,
            AudioObjectPropertySelector defaultSelector,
            AudioObjectPropertyScope scope,
            AudioDeviceID* resolved) {
            std::string ignored;
            if (ResolveDevice(*uid, defaultSelector, resolved, &ignored) &&
                ChannelCount(*resolved, scope) > 0) {
                return true;
            }
            *resolved = kAudioObjectUnknown;
            if (!ResolveDefaultDevice(defaultSelector, resolved, error) ||
                ChannelCount(*resolved, scope) == 0) {
                if (error && error->empty())
                    *error = "system default audio device is unavailable";
                return false;
            }
            uid->clear();
            return true;
        };

    if (!resolveRequiredWithDefault(
            &impl->inputUID, kAudioHardwarePropertyDefaultInputDevice,
            kAudioObjectPropertyScopeInput, &input) ||
        !resolveRequiredWithDefault(
            &impl->monitorOutputUID, kAudioHardwarePropertyDefaultOutputDevice,
            kAudioObjectPropertyScopeOutput, &monitor)) {
        return false;
    }

    if (!impl->outputUID.empty()) {
        std::string ignored;
        if (!ResolveDevice(
                impl->outputUID, kAudioHardwarePropertyDefaultOutputDevice,
                &output, &ignored) ||
            ChannelCount(output, kAudioObjectPropertyScopeOutput) == 0) {
            // Never turn a missing explicit loopback into unexpected speaker
            // playback. Keep the shared virtual-microphone route and disable
            // only this optional AUHAL output.
            impl->outputUID.clear();
            output = kAudioObjectUnknown;
        }
    }
    impl->inputDevice = input;
    impl->outputDevice = output;
    impl->monitorDevice = monitor;
    return true;
}

void ObserveNominalRatesLocked(CoreAudioEngine::Impl* impl) {
    const double input = NominalSampleRate(impl->inputDevice);
    const double output = impl->outputDevice == kAudioObjectUnknown
                              ? 0.0
                              : NominalSampleRate(impl->outputDevice);
    const double monitor = NominalSampleRate(impl->monitorDevice);
    const double previousInput = impl->inputNominalRate.exchange(input, std::memory_order_acq_rel);
    const double previousOutput = impl->outputNominalRate.exchange(output, std::memory_order_acq_rel);
    impl->monitorNominalRate.store(monitor, std::memory_order_release);
    if (previousInput != 0.0 && previousInput != input) {
        impl->inputNominalRateChanges.fetch_add(1, std::memory_order_relaxed);
    }
    if (previousOutput != 0.0 && previousOutput != output) {
        impl->outputNominalRateChanges.fetch_add(1, std::memory_order_relaxed);
    }
}

bool StartUnitsLocked(CoreAudioEngine::Impl* impl, std::string* error) {
    StopUnitsLocked(impl);
    if (!ResolveConfiguredDevicesLocked(impl, error)) return false;
    if (!CreateInputUnit(impl, impl->inputDevice, error) ||
        (!impl->outputUID.empty() &&
         !CreateOutputUnit(&impl->outputUnit, impl->outputDevice,
                           AURenderCallbackStruct{OutputProc, &impl->outputContext},
                           "primary output unit", error)) ||
        !CreateOutputUnit(&impl->monitorUnit, impl->monitorDevice,
                          AURenderCallbackStruct{OutputProc, &impl->monitorContext},
                          "monitor output unit", error)) {
        StopUnitsLocked(impl);
        return false;
    }

    impl->outputContext.resetEpoch.fetch_add(
        1u, std::memory_order_release);
    impl->monitorContext.resetEpoch.fetch_add(
        1u, std::memory_order_release);
    impl->callbacksEnabled.store(true, std::memory_order_release);
    if ((impl->outputUnit && !InitializeAndStart(impl->outputUnit, "start primary output", error)) ||
        !InitializeAndStart(impl->monitorUnit, "start monitor output", error) ||
        !InitializeAndStart(impl->inputUnit, "start input", error)) {
        StopUnitsLocked(impl);
        return false;
    }
    ObserveNominalRatesLocked(impl);
    InstallListenersLocked(impl);
    SetOutputTargets(impl, kUnityQ16);
    impl->deviceLost.store(false, std::memory_order_release);
    impl->running.store(true, std::memory_order_release);
    return true;
}

void ScheduleRecovery(CoreAudioEngine::Impl* impl);

void ScheduleRetryLocked(CoreAudioEngine::Impl* impl) {
    if (impl->retryPending.exchange(true, std::memory_order_acq_rel)) return;
    const std::shared_ptr<ControlToken> token = impl->controlToken;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 250 * NSEC_PER_MSEC), impl->controlQueue, ^{
        CoreAudioEngine::Impl* owner = token->owner.load(std::memory_order_acquire);
        if (!owner) return;
        owner->retryPending.store(false, std::memory_order_release);
        ScheduleRecovery(owner);
    });
}

void RecoverLocked(CoreAudioEngine::Impl* impl) {
    impl->recoveryPending.store(false, std::memory_order_release);
    if (!impl->wantsRunning.load(std::memory_order_acquire)) return;

    impl->recoveryAttempts.fetch_add(1, std::memory_order_relaxed);
    SetOutputTargets(impl, 0);
    std::string ignoredError;
    if (StartUnitsLocked(impl, &ignoredError)) return;

    impl->running.store(false, std::memory_order_release);
    if (!impl->deviceLost.exchange(true, std::memory_order_acq_rel)) {
        impl->deviceLosses.fetch_add(1, std::memory_order_relaxed);
    }
    ScheduleRetryLocked(impl);
}

void ScheduleRecovery(CoreAudioEngine::Impl* impl) {
    if (!impl || !impl->wantsRunning.load(std::memory_order_acquire)) return;
    impl->recoveryRequests.fetch_add(1, std::memory_order_relaxed);
    if (impl->recoveryPending.exchange(true, std::memory_order_acq_rel)) return;
    const std::shared_ptr<ControlToken> token = impl->controlToken;
    dispatch_async(impl->controlQueue, ^{
        CoreAudioEngine::Impl* owner = token->owner.load(std::memory_order_acquire);
        if (owner) RecoverLocked(owner);
    });
}

OSStatus DevicePropertyChanged(AudioObjectID,
                               UInt32,
                               const AudioObjectPropertyAddress[],
                               void* clientData) {
    auto* impl = static_cast<CoreAudioEngine::Impl*>(clientData);
    if (!impl) return noErr;
    impl->propertyCallbacksInFlight.fetch_add(1, std::memory_order_acq_rel);
    if (impl->propertyCallbacksEnabled.load(std::memory_order_acquire)) {
        // No property lookup, stop, allocation, or graph rebuild occurs on
        // Core Audio's notification thread.  It only coalesces a queue hop.
        ScheduleRecovery(impl);
    }
    impl->propertyCallbacksInFlight.fetch_sub(1, std::memory_order_acq_rel);
    return noErr;
}

} // namespace

CoreAudioEngine::CoreAudioEngine() : m_impl(std::make_unique<Impl>()) {
    m_impl->controlQueue = dispatch_queue_create("com.stellaria.auralis.coreaudio.control",
                                                 DISPATCH_QUEUE_SERIAL);
    m_impl->controlToken = std::make_shared<ControlToken>();
    m_impl->controlToken->owner.store(m_impl.get(), std::memory_order_release);
}

CoreAudioEngine::~CoreAudioEngine() {
    if (!m_impl) return;
    Stop();
    m_impl->propertyCallbacksEnabled.store(false, std::memory_order_release);
    dispatch_sync(m_impl->controlQueue, ^{ ClearListenersLocked(m_impl.get()); });
    while (m_impl->propertyCallbacksInFlight.load(std::memory_order_acquire) != 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    m_impl->controlToken->owner.store(nullptr, std::memory_order_release);
    // Flush already-enqueued immediate recovery work before Impl goes away.
    dispatch_sync(m_impl->controlQueue, ^{});
}

bool CoreAudioEngine::ConfigureDevices(const std::string& inputUID,
                                       const std::string& outputUID,
                                       const std::string& monitorOutputUID,
                                       std::string* error) {
    if (!m_impl) {
        if (error) *error = "audio engine is unavailable";
        return false;
    }
    __block bool configured = false;
    __block std::string localError;
    dispatch_sync(m_impl->controlQueue, ^{
        if (m_impl->wantsRunning.load(std::memory_order_acquire)) {
            localError = "stop audio before changing devices";
            return;
        }
        const std::string oldInput = m_impl->inputUID;
        const std::string oldOutput = m_impl->outputUID;
        const std::string oldMonitor = m_impl->monitorOutputUID;
        m_impl->inputUID = inputUID;
        m_impl->outputUID = outputUID;
        m_impl->monitorOutputUID = monitorOutputUID;
        if (!ResolveConfiguredDevicesLocked(m_impl.get(), &localError)) {
            m_impl->inputUID = oldInput;
            m_impl->outputUID = oldOutput;
            m_impl->monitorOutputUID = oldMonitor;
            return;
        }
        configured = true;
    });
    if (!configured && error) *error = localError;
    return configured;
}

bool CoreAudioEngine::Start(InputCallback input,
                            OutputCallback output,
                            OutputCallback monitorOutput,
                            void* userData,
                            std::string* error) {
    if (!m_impl) {
        if (error) *error = "audio engine is unavailable";
        return false;
    }
    __block bool started = false;
    __block std::string localError;
    dispatch_sync(m_impl->controlQueue, ^{
        if (m_impl->wantsRunning.load(std::memory_order_acquire) &&
            m_impl->running.load(std::memory_order_acquire)) {
            started = true;
            return;
        }
        m_impl->input = input;
        m_impl->output = output;
        m_impl->monitorOutput = monitorOutput;
        m_impl->userData = userData;
        m_impl->wantsRunning.store(true, std::memory_order_release);
        if (!StartUnitsLocked(m_impl.get(), &localError)) {
            m_impl->running.store(false, std::memory_order_release);
            m_impl->deviceLost.store(true, std::memory_order_release);
            m_impl->deviceLosses.fetch_add(1, std::memory_order_relaxed);
            m_impl->wantsRunning.store(false, std::memory_order_release);
            return;
        }
        started = true;
    });
    if (!started && error) *error = localError;
    return started;
}

void CoreAudioEngine::Stop() {
    if (!m_impl) return;
    dispatch_sync(m_impl->controlQueue, ^{
        m_impl->wantsRunning.store(false, std::memory_order_release);
        m_impl->recoveryPending.store(false, std::memory_order_release);
        m_impl->retryPending.store(false, std::memory_order_release);
        SetOutputTargets(m_impl.get(), 0);
        StopUnitsLocked(m_impl.get());
        m_impl->running.store(false, std::memory_order_release);
        m_impl->deviceLost.store(false, std::memory_order_release);
    });
}

bool CoreAudioEngine::IsRunning() const {
    return m_impl && m_impl->running.load(std::memory_order_acquire);
}

CoreAudioEngine::RecoveryStatus CoreAudioEngine::GetRecoveryStatus() const {
    RecoveryStatus status;
    if (!m_impl) return status;
    status.recoveryPending = m_impl->recoveryPending.load(std::memory_order_acquire);
    status.retryPending = m_impl->retryPending.load(std::memory_order_acquire);
    status.deviceLost = m_impl->deviceLost.load(std::memory_order_acquire);
    status.recoveryRequests = m_impl->recoveryRequests.load(std::memory_order_relaxed);
    status.recoveryAttempts = m_impl->recoveryAttempts.load(std::memory_order_relaxed);
    status.deviceLosses = m_impl->deviceLosses.load(std::memory_order_relaxed);
    status.inputNominalRateChanges =
        m_impl->inputNominalRateChanges.load(std::memory_order_relaxed);
    status.outputNominalRateChanges =
        m_impl->outputNominalRateChanges.load(std::memory_order_relaxed);
    status.inputNominalRate = m_impl->inputNominalRate.load(std::memory_order_relaxed);
    status.outputNominalRate = m_impl->outputNominalRate.load(std::memory_order_relaxed);
    status.monitorNominalRate = m_impl->monitorNominalRate.load(std::memory_order_relaxed);
    const auto snapshotClock =
        [](const Impl::OutputContext& source) {
            OutputClockStatus result;
            result.correctionPpm =
                source.correctionPpm.load(std::memory_order_relaxed);
            result.bufferFillFrames =
                source.bufferFillFrames.load(std::memory_order_relaxed);
            result.targetFillFrames =
                source.targetFillFrames.load(std::memory_order_relaxed);
            result.correctionFrames =
                source.correctionFrames.load(std::memory_order_relaxed);
            result.underflowEvents =
                source.underflowEvents.load(std::memory_order_relaxed);
            result.underflowFrames =
                source.underflowFrames.load(std::memory_order_relaxed);
            result.overflowEvents =
                source.overflowEvents.load(std::memory_order_relaxed);
            result.overflowFrames =
                source.overflowFrames.load(std::memory_order_relaxed);
            result.resetEvents =
                source.clockResetEvents.load(std::memory_order_relaxed);
            result.prefilling =
                source.prefilling.load(std::memory_order_relaxed);
            return result;
        };
    status.primaryOutputClock = snapshotClock(m_impl->outputContext);
    status.monitorOutputClock = snapshotClock(m_impl->monitorContext);
    return status;
}

void CoreAudioEngine::PublishOutputClockStatus(
    bool monitor, const OutputClockStatus& status) noexcept {
    if (!m_impl) return;
    Impl::OutputContext& destination =
        monitor ? m_impl->monitorContext : m_impl->outputContext;
    destination.correctionPpm.store(
        status.correctionPpm, std::memory_order_relaxed);
    destination.bufferFillFrames.store(
        status.bufferFillFrames, std::memory_order_relaxed);
    destination.targetFillFrames.store(
        status.targetFillFrames, std::memory_order_relaxed);
    destination.correctionFrames.store(
        status.correctionFrames, std::memory_order_relaxed);
    destination.underflowEvents.store(
        status.underflowEvents, std::memory_order_relaxed);
    destination.underflowFrames.store(
        status.underflowFrames, std::memory_order_relaxed);
    destination.overflowEvents.store(
        status.overflowEvents, std::memory_order_relaxed);
    destination.overflowFrames.store(
        status.overflowFrames, std::memory_order_relaxed);
    destination.clockResetEvents.store(
        status.resetEvents, std::memory_order_relaxed);
    destination.prefilling.store(
        status.prefilling, std::memory_order_relaxed);
}

uint64_t CoreAudioEngine::OutputClockResetEpoch(
    bool monitor) const noexcept {
    if (!m_impl) return 0u;
    return (monitor ? m_impl->monitorContext : m_impl->outputContext)
        .resetEpoch.load(std::memory_order_acquire);
}

void CoreAudioEngine::RequestOutputClockReset(
    bool primary, bool monitor) noexcept {
    if (!m_impl) return;
    if (primary) {
        m_impl->outputContext.resetEpoch.fetch_add(
            1u, std::memory_order_release);
    }
    if (monitor) {
        m_impl->monitorContext.resetEpoch.fetch_add(
            1u, std::memory_order_release);
    }
}

} // namespace auralis
