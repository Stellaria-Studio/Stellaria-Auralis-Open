#include "RealtimeAudioEngine.h"

#include <SOF/Audio/LockFreeRingBuffer.h>

#define NOMINMAX
#include <Windows.h>
#include <Audioclient.h>
#include <Mmdeviceapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace auralis::audio {
namespace {

template <typename T> struct ReleasePtr {
  void operator()(T *pointer) const noexcept {
    if (pointer) pointer->Release();
  }
};
template <typename T> using ComPtr = std::unique_ptr<T, ReleasePtr<T>>;

std::wstring Wide(std::string_view value) {
  if (value.empty()) return {};
  const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                       value.data(), static_cast<int>(value.size()),
                                       nullptr, 0);
  if (size <= 0) return {};
  std::wstring result(static_cast<size_t>(size), L'\0');
  MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
                      static_cast<int>(value.size()), result.data(), size);
  return result;
}

std::string HResultText(std::string_view operation, HRESULT value) {
  char code[16]{};
  std::snprintf(code, sizeof(code), "%08lX", static_cast<unsigned long>(value));
  return std::string(operation) + " failed (HRESULT 0x" + code + ")";
}

bool GetDevice(IMMDeviceEnumerator *enumerator, EDataFlow flow,
               const std::wstring &id, ComPtr<IMMDevice> *result,
               std::string *error) {
  IMMDevice *raw = nullptr;
  const HRESULT status = id.empty()
      ? enumerator->GetDefaultAudioEndpoint(flow, eMultimedia, &raw)
      : enumerator->GetDevice(id.c_str(), &raw);
  if (FAILED(status)) {
    if (error) *error = HResultText("WASAPI endpoint selection", status);
    return false;
  }
  result->reset(raw);
  return true;
}

bool Activate(IMMDevice *device, ComPtr<IAudioClient> *client,
              std::string *error) {
  IAudioClient *raw = nullptr;
  const HRESULT status = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL,
                                          nullptr,
                                          reinterpret_cast<void **>(&raw));
  if (FAILED(status)) {
    if (error) *error = HResultText("IAudioClient activation", status);
    return false;
  }
  client->reset(raw);
  return true;
}

constexpr size_t kRingFrames = 48000u * 2u;

uint64_t MonotonicNanoseconds() noexcept {
  return static_cast<uint64_t>(std::chrono::duration_cast<
      std::chrono::nanoseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count());
}

} // namespace

struct RealtimeAudioEngine::Impl {
  std::thread worker;
  std::thread inferenceWorker;
  std::atomic<bool> stop{false};
  std::atomic<bool> running{false};
  std::atomic<float> inputPeak{0.0f};
  std::atomic<float> outputPeak{0.0f};
  std::atomic<uint64_t> xruns{0};
  std::atomic<uint64_t> processedBlocks{0};
  std::atomic<uint64_t> processingFailures{0};
  std::atomic<float> processingLatencyMilliseconds{0.0f};
  std::mutex startupMutex;
  std::condition_variable startupChanged;
  bool startupComplete = false;
  bool startupSucceeded = false;
  std::string startupError;
  RealtimeAudioBlockProcessor processor;
  size_t inferenceBlockFrames = kRealtimeAudioInferenceBlockFrames;
  Stellaria::SOF::Audio::LockFreeRingBuffer<float> captureRing{kRingFrames};
  Stellaria::SOF::Audio::LockFreeRingBuffer<float> outputRing{kRingFrames};

  bool PopCaptureBlock(float *destination) noexcept {
    return captureRing.PopExact(destination, inferenceBlockFrames);
  }

  bool PushOutputBlock(const float *source) noexcept {
    return outputRing.PushExact(source, inferenceBlockFrames);
  }

  void RunInference() noexcept {
    std::vector<float> input(inferenceBlockFrames, 0.0f);
    std::vector<float> output(inferenceBlockFrames, 0.0f);
    uint64_t sequence = 0u;
    uint64_t observedXruns = xruns.load(std::memory_order_relaxed);
    while (!stop.load(std::memory_order_acquire)) {
      if (!PopCaptureBlock(input.data())) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        continue;
      }
      std::fill(output.begin(), output.end(), 0.0f);
      const uint64_t currentXruns = xruns.load(std::memory_order_relaxed);
      RealtimeAudioBlockContext context;
      context.sequence = ++sequence;
      context.enqueueMonotonicNs = MonotonicNanoseconds();
      context.observedXrunDelta = static_cast<uint32_t>(std::min<uint64_t>(
          currentXruns - observedXruns, UINT32_MAX));
      observedXruns = currentXruns;
      RealtimeAudioBlockResult result;
      std::string error;
      const auto begin = std::chrono::steady_clock::now();
      const bool processed = processor && processor(
          input.data(), input.size(), output.data(), output.size(), context,
          &result, &error);
      const float measuredMilliseconds = std::chrono::duration<float,
          std::milli>(std::chrono::steady_clock::now() - begin).count();
      processingLatencyMilliseconds.store(
          result.processingMilliseconds > 0.0f
              ? result.processingMilliseconds
              : measuredMilliseconds,
          std::memory_order_relaxed);
      bool finite = processed;
      for (const float sample : output)
        finite = finite && std::isfinite(sample);
      if (!finite || !PushOutputBlock(output.data())) {
        processingFailures.fetch_add(1u, std::memory_order_relaxed);
        xruns.fetch_add(1u, std::memory_order_relaxed);
        continue;
      }
      processedBlocks.fetch_add(1u, std::memory_order_release);
    }
  }

  bool InitializeClient(IAudioClient *client, HANDLE event,
                        std::string *error) {
    WAVEFORMATEX format{};
    format.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
    format.nChannels = 1;
    format.nSamplesPerSec = 48000;
    format.wBitsPerSample = 32;
    format.nBlockAlign = format.nChannels * format.wBitsPerSample / 8;
    format.nAvgBytesPerSec = format.nSamplesPerSec * format.nBlockAlign;
    const DWORD flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
                        AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                        AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
    HRESULT status = client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags,
                                        400000, 0, &format, nullptr);
    if (FAILED(status)) {
      if (error) *error = HResultText("IAudioClient initialization", status);
      return false;
    }
    status = client->SetEventHandle(event);
    if (FAILED(status)) {
      if (error) *error = HResultText("WASAPI event registration", status);
      return false;
    }
    return true;
  }

  void PublishStartup(bool success, std::string error = {}) {
    {
      std::lock_guard lock(startupMutex);
      startupSucceeded = success;
      startupError = std::move(error);
      startupComplete = true;
    }
    startupChanged.notify_all();
  }

  void Run(std::wstring inputId, std::wstring outputId) {
    const HRESULT comStatus = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(comStatus)) {
      PublishStartup(false, HResultText("WASAPI COM initialization", comStatus));
      return;
    }
    auto uninitialize = std::unique_ptr<void, void (*)(void *)>(
        reinterpret_cast<void *>(1), [](void *) { CoUninitialize(); });

    IMMDeviceEnumerator *rawEnumerator = nullptr;
    HRESULT status = CoCreateInstance(
        __uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
        __uuidof(IMMDeviceEnumerator), reinterpret_cast<void **>(&rawEnumerator));
    if (FAILED(status)) {
      PublishStartup(false, HResultText("MMDeviceEnumerator", status));
      return;
    }
    ComPtr<IMMDeviceEnumerator> enumerator(rawEnumerator);
    ComPtr<IMMDevice> inputDevice;
    ComPtr<IMMDevice> outputDevice;
    std::string error;
    if (!GetDevice(enumerator.get(), eCapture, inputId, &inputDevice, &error) ||
        !GetDevice(enumerator.get(), eRender, outputId, &outputDevice, &error)) {
      PublishStartup(false, std::move(error));
      return;
    }
    ComPtr<IAudioClient> captureClient;
    ComPtr<IAudioClient> renderClient;
    if (!Activate(inputDevice.get(), &captureClient, &error) ||
        !Activate(outputDevice.get(), &renderClient, &error)) {
      PublishStartup(false, std::move(error));
      return;
    }
    HANDLE captureEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE renderEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!captureEvent || !renderEvent) {
      if (captureEvent) CloseHandle(captureEvent);
      if (renderEvent) CloseHandle(renderEvent);
      PublishStartup(false, "unable to create WASAPI event handles");
      return;
    }
    auto closeCapture = std::unique_ptr<void, void (*)(void *)>(
        captureEvent, [](void *handle) { CloseHandle(handle); });
    auto closeRender = std::unique_ptr<void, void (*)(void *)>(
        renderEvent, [](void *handle) { CloseHandle(handle); });
    if (!InitializeClient(captureClient.get(), captureEvent, &error) ||
        !InitializeClient(renderClient.get(), renderEvent, &error)) {
      PublishStartup(false, std::move(error));
      return;
    }

    IAudioCaptureClient *rawCapture = nullptr;
    IAudioRenderClient *rawRender = nullptr;
    status = captureClient->GetService(__uuidof(IAudioCaptureClient),
                                       reinterpret_cast<void **>(&rawCapture));
    if (SUCCEEDED(status))
      status = renderClient->GetService(__uuidof(IAudioRenderClient),
                                        reinterpret_cast<void **>(&rawRender));
    if (FAILED(status)) {
      PublishStartup(false, HResultText("WASAPI stream service", status));
      return;
    }
    ComPtr<IAudioCaptureClient> capture(rawCapture);
    ComPtr<IAudioRenderClient> render(rawRender);
    UINT32 renderFrames = 0;
    renderClient->GetBufferSize(&renderFrames);
    BYTE *initial = nullptr;
    if (SUCCEEDED(render->GetBuffer(renderFrames, &initial)))
      render->ReleaseBuffer(renderFrames, AUDCLNT_BUFFERFLAGS_SILENT);
    status = renderClient->Start();
    if (SUCCEEDED(status)) status = captureClient->Start();
    if (FAILED(status)) {
      renderClient->Stop();
      PublishStartup(false, HResultText("WASAPI stream start", status));
      return;
    }
    running.store(true, std::memory_order_release);
    inferenceWorker = std::thread(&Impl::RunInference, this);
    PublishStartup(true);

    HANDLE events[] = {captureEvent, renderEvent};
    while (!stop.load(std::memory_order_acquire)) {
      const DWORD waited = WaitForMultipleObjects(2, events, FALSE, 100);
      if (waited == WAIT_FAILED) {
        xruns.fetch_add(1, std::memory_order_relaxed);
        break;
      }
      if (waited == WAIT_OBJECT_0) {
        UINT32 packet = 0;
        while (SUCCEEDED(capture->GetNextPacketSize(&packet)) && packet > 0) {
          BYTE *bytes = nullptr;
          UINT32 frames = 0;
          DWORD flags = 0;
          if (FAILED(capture->GetBuffer(&bytes, &frames, &flags, nullptr, nullptr)))
            break;
          if (flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY)
            xruns.fetch_add(1, std::memory_order_relaxed);
          const float *samples = reinterpret_cast<const float *>(bytes);
          float peak = 0.0f;
          for (UINT32 frame = 0; frame < frames; ++frame) {
            const float sample = (flags & AUDCLNT_BUFFERFLAGS_SILENT)
                                     ? 0.0f : samples[frame];
            peak = std::max(peak, std::fabs(sample));
            if (!captureRing.PushExact(&sample, 1)) {
              xruns.fetch_add(1, std::memory_order_relaxed);
            }
          }
          inputPeak.store(peak, std::memory_order_relaxed);
          capture->ReleaseBuffer(frames);
        }
      }
      if (waited == WAIT_OBJECT_0 + 1 || waited == WAIT_TIMEOUT) {
        UINT32 padding = 0;
        if (FAILED(renderClient->GetCurrentPadding(&padding))) continue;
        const UINT32 writable = renderFrames > padding ? renderFrames - padding : 0;
        if (writable == 0) continue;
        BYTE *bytes = nullptr;
        if (FAILED(render->GetBuffer(writable, &bytes))) continue;
        auto *samples = reinterpret_cast<float *>(bytes);
        const auto received = outputRing.Pop(samples, writable);
        std::fill(samples + received, samples + writable, 0.0f);
        float peak = 0.0f;
        for (size_t frame = 0; frame < received; ++frame)
          peak = std::max(peak, std::fabs(samples[frame]));
        if (received != writable && processedBlocks.load(std::memory_order_acquire) != 0u)
          xruns.fetch_add(1, std::memory_order_relaxed);
        outputPeak.store(peak, std::memory_order_relaxed);
        render->ReleaseBuffer(writable, 0);
      }
    }
    stop.store(true, std::memory_order_release);
    if (inferenceWorker.joinable()) inferenceWorker.join();
    captureClient->Stop();
    renderClient->Stop();
    running.store(false, std::memory_order_release);
    inputPeak.store(0.0f, std::memory_order_relaxed);
    outputPeak.store(0.0f, std::memory_order_relaxed);
  }
};

RealtimeAudioEngine::RealtimeAudioEngine() : impl_(std::make_unique<Impl>()) {}
RealtimeAudioEngine::~RealtimeAudioEngine() { Stop(); }

bool RealtimeAudioEngine::SetBlockProcessor(
    RealtimeAudioBlockProcessor processor, size_t inferenceBlockFrames,
    std::string *error) {
  if (impl_->running.load(std::memory_order_acquire)) {
    if (error) *error = "cannot replace the audio processor while running";
    return false;
  }
  if (!processor) {
    if (error) *error = "realtime audio processor is empty";
    return false;
  }
  if (inferenceBlockFrames == 0u ||
      inferenceBlockFrames > kRingFrames / 2u) {
    if (error) *error = "realtime inference block size is out of bounds";
    return false;
  }
  impl_->processor = std::move(processor);
  impl_->inferenceBlockFrames = inferenceBlockFrames;
  if (error) error->clear();
  return true;
}

bool RealtimeAudioEngine::Start(const std::string &inputDeviceId,
                                const std::string &outputDeviceId,
                                std::string *error) {
  if (impl_->running.load(std::memory_order_acquire)) return true;
  if (!impl_->processor) {
    if (error) *error = "a prepared realtime inference processor is required";
    return false;
  }
  Stop();
  impl_->stop.store(false, std::memory_order_release);
  impl_->captureRing.Clear();
  impl_->outputRing.Clear();
  impl_->processedBlocks.store(0u, std::memory_order_relaxed);
  impl_->processingFailures.store(0u, std::memory_order_relaxed);
  impl_->processingLatencyMilliseconds.store(0.0f,
                                              std::memory_order_relaxed);
  impl_->startupComplete = false;
  impl_->startupSucceeded = false;
  impl_->worker = std::thread(&Impl::Run, impl_.get(), Wide(inputDeviceId),
                              Wide(outputDeviceId));
  std::unique_lock lock(impl_->startupMutex);
  if (!impl_->startupChanged.wait_for(
          lock, std::chrono::seconds(4), [&] { return impl_->startupComplete; })) {
    if (error) *error = "WASAPI startup timed out";
    lock.unlock();
    Stop();
    return false;
  }
  if (!impl_->startupSucceeded) {
    if (error) *error = impl_->startupError;
    lock.unlock();
    Stop();
    return false;
  }
  return true;
}

void RealtimeAudioEngine::Stop() noexcept {
  impl_->stop.store(true, std::memory_order_release);
  if (impl_->worker.joinable()) impl_->worker.join();
  impl_->running.store(false, std::memory_order_release);
}
bool RealtimeAudioEngine::IsRunning() const noexcept {
  return impl_->running.load(std::memory_order_acquire);
}
float RealtimeAudioEngine::InputPeak() const noexcept {
  return impl_->inputPeak.load(std::memory_order_relaxed);
}
float RealtimeAudioEngine::OutputPeak() const noexcept {
  return impl_->outputPeak.load(std::memory_order_relaxed);
}
float RealtimeAudioEngine::ProcessingLatencyMilliseconds() const noexcept {
  return impl_->processingLatencyMilliseconds.load(std::memory_order_relaxed);
}
uint64_t RealtimeAudioEngine::Xruns() const noexcept {
  return impl_->xruns.load(std::memory_order_relaxed);
}
uint64_t RealtimeAudioEngine::ProcessedBlocks() const noexcept {
  return impl_->processedBlocks.load(std::memory_order_relaxed);
}
uint64_t RealtimeAudioEngine::ProcessingFailures() const noexcept {
  return impl_->processingFailures.load(std::memory_order_relaxed);
}

} // namespace auralis::audio
