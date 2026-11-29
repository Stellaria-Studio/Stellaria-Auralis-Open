#include "RVCOfflineJob.h"

#include "AudioDSP.h"

#include <QByteArray>
#include <QFile>
#include <QSaveFile>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <utility>
#include <vector>

namespace auralis {
namespace {

using namespace Stellaria::BasicX;

constexpr qint64 kMaximumOfflineInputBytes = 2ll * 1024ll * 1024ll * 1024ll;

uint16_t U16(const char *bytes) {
  return static_cast<uint16_t>(static_cast<uint8_t>(bytes[0])) |
         static_cast<uint16_t>(static_cast<uint8_t>(bytes[1]) << 8u);
}

uint32_t U32(const char *bytes) {
  return static_cast<uint32_t>(static_cast<uint8_t>(bytes[0])) |
         (static_cast<uint32_t>(static_cast<uint8_t>(bytes[1])) << 8u) |
         (static_cast<uint32_t>(static_cast<uint8_t>(bytes[2])) << 16u) |
         (static_cast<uint32_t>(static_cast<uint8_t>(bytes[3])) << 24u);
}

void PutU16(QByteArray *bytes, uint16_t value) {
  bytes->append(static_cast<char>(value & 0xffu));
  bytes->append(static_cast<char>((value >> 8u) & 0xffu));
}

void PutU32(QByteArray *bytes, uint32_t value) {
  for (uint32_t shift = 0u; shift < 32u; shift += 8u)
    bytes->append(static_cast<char>((value >> shift) & 0xffu));
}

struct DecodedAudio {
  std::vector<float> samples;
  uint32_t sourceRate = 0u;
  uint32_t sourceChannels = 0u;
};

bool DecodeWav(const std::filesystem::path &path, DecodedAudio *decoded,
               std::string *error) {
  if (!decoded) return false;
  QFile file(QString::fromStdWString(path.wstring()));
  if (!file.open(QIODevice::ReadOnly) || file.size() < 44 ||
      file.size() > kMaximumOfflineInputBytes) {
    if (error) *error = "offline WAV is missing, empty, or oversized";
    return false;
  }
  const QByteArray bytes = file.readAll();
  if (bytes.size() != file.size() ||
      std::memcmp(bytes.constData(), "RIFF", 4) != 0 ||
      std::memcmp(bytes.constData() + 8, "WAVE", 4) != 0) {
    if (error) *error = "offline input is not a bounded RIFF/WAVE file";
    return false;
  }
  uint16_t format = 0u;
  uint16_t channels = 0u;
  uint16_t bits = 0u;
  uint16_t blockAlign = 0u;
  uint32_t sampleRate = 0u;
  const char *data = nullptr;
  uint32_t dataBytes = 0u;
  uint64_t offset = 12u;
  while (offset + 8u <= static_cast<uint64_t>(bytes.size())) {
    const char *chunk = bytes.constData() + offset;
    const uint32_t size = U32(chunk + 4);
    const uint64_t payload = offset + 8u;
    const uint64_t next = payload + size + (size & 1u);
    if (payload + size > static_cast<uint64_t>(bytes.size()) ||
        next > static_cast<uint64_t>(bytes.size())) {
      if (error) *error = "offline WAV chunk exceeds the file boundary";
      return false;
    }
    if (std::memcmp(chunk, "fmt ", 4) == 0 && size >= 16u) {
      const char *fmt = bytes.constData() + payload;
      format = U16(fmt);
      channels = U16(fmt + 2);
      sampleRate = U32(fmt + 4);
      blockAlign = U16(fmt + 12);
      bits = U16(fmt + 14);
    } else if (std::memcmp(chunk, "data", 4) == 0 && !data) {
      data = bytes.constData() + payload;
      dataBytes = size;
    }
    offset = next;
  }
  const bool supported =
      (format == 1u && (bits == 16u || bits == 24u || bits == 32u)) ||
      (format == 3u && bits == 32u);
  const uint32_t bytesPerSample = bits / 8u;
  if (!supported || channels == 0u || channels > 8u || sampleRate < 8000u ||
      sampleRate > 192000u || blockAlign != channels * bytesPerSample ||
      !data || dataBytes == 0u || dataBytes % blockAlign != 0u) {
    if (error)
      *error = "offline WAV format is unsupported or internally inconsistent";
    return false;
  }
  const size_t frames = dataBytes / blockAlign;
  std::vector<float> mono(frames, 0.0f);
  for (size_t frame = 0u; frame < frames; ++frame) {
    double sum = 0.0;
    for (uint16_t channel = 0u; channel < channels; ++channel) {
      const char *sample = data + frame * blockAlign + channel * bytesPerSample;
      float value = 0.0f;
      if (format == 3u) {
        std::memcpy(&value, sample, sizeof(value));
      } else if (bits == 16u) {
        value = static_cast<float>(static_cast<int16_t>(U16(sample))) /
                32768.0f;
      } else if (bits == 24u) {
        int32_t integer = static_cast<int32_t>(
            static_cast<uint8_t>(sample[0]) |
            (static_cast<uint32_t>(static_cast<uint8_t>(sample[1])) << 8u) |
            (static_cast<uint32_t>(static_cast<uint8_t>(sample[2])) << 16u));
        if (integer & 0x00800000) integer |= ~0x00ffffff;
        value = static_cast<float>(integer) / 8388608.0f;
      } else {
        value = static_cast<float>(static_cast<int32_t>(U32(sample))) /
                2147483648.0f;
      }
      if (!std::isfinite(value)) {
        if (error) *error = "offline WAV contains non-finite samples";
        return false;
      }
      sum += value;
    }
    mono[frame] = static_cast<float>(sum / channels);
  }

  if (sampleRate != 48000u) {
    const size_t outputFrames = static_cast<size_t>(std::llround(
        static_cast<double>(mono.size()) * 48000.0 / sampleRate));
    BandlimitedResampler resampler;
    std::vector<float> resampled(outputFrames, 0.0f);
    if (!resampler.Configure(sampleRate, 48000.0) ||
        resampler.ProcessComplete(mono.data(), mono.size(), resampled.data(),
                                  resampled.size()) != resampled.size()) {
      if (error) *error = "offline WAV resampling failed";
      return false;
    }
    mono = std::move(resampled);
  }
  decoded->samples = std::move(mono);
  decoded->sourceRate = sampleRate;
  decoded->sourceChannels = channels;
  return true;
}

bool WriteFloatWav(const std::filesystem::path &path, const float *samples,
                   size_t frames, std::string *error) {
  if (!samples || frames == 0u ||
      frames > (std::numeric_limits<uint32_t>::max() - 36u) / sizeof(float)) {
    if (error) *error = "offline WAV output extent is invalid";
    return false;
  }
  for (size_t frame = 0u; frame < frames; ++frame) {
    if (!std::isfinite(samples[frame])) {
      if (error) *error = "offline RVC output contains non-finite samples";
      return false;
    }
  }
  QSaveFile output(QString::fromStdWString(path.wstring()));
  if (!output.open(QIODevice::WriteOnly)) {
    if (error) *error = "offline output cannot be opened transactionally";
    return false;
  }
  const uint32_t dataBytes = static_cast<uint32_t>(frames * sizeof(float));
  QByteArray header;
  header.reserve(44);
  header.append("RIFF", 4);
  PutU32(&header, 36u + dataBytes);
  header.append("WAVEfmt ", 8);
  PutU32(&header, 16u);
  PutU16(&header, 3u);
  PutU16(&header, 1u);
  PutU32(&header, 48000u);
  PutU32(&header, 48000u * sizeof(float));
  PutU16(&header, sizeof(float));
  PutU16(&header, 32u);
  header.append("data", 4);
  PutU32(&header, dataBytes);
  if (output.write(header) != header.size() ||
      output.write(reinterpret_cast<const char *>(samples), dataBytes) !=
          dataBytes ||
      !output.commit()) {
    if (error) *error = "offline WAV transaction could not be committed";
    return false;
  }
  return true;
}

ComputeProviderDescriptor MakeDescriptor(std::string identifier,
                                         std::string semantic,
                                         ComputeExecutionDevice device) {
  ComputeProviderDescriptor descriptor;
  descriptor.identifier = std::move(identifier);
  descriptor.kind = ComputeProviderKind::NativeSPX;
  descriptor.family = ComputeProviderFamily::SP12;
  descriptor.semanticPrefixes = {std::move(semantic)};
  descriptor.available = true;
  descriptor.correctnessVerified = true;
  descriptor.executionDevice = device;
  descriptor.maximumWorkingSetBytes = 8ull * 1024ull * 1024ull * 1024ull;
  return descriptor;
}

class DecodeProvider final : public ProviderRuntime {
public:
  explicit DecodeProvider(std::filesystem::path input)
      : input_(std::move(input)), descriptor_(MakeDescriptor(
            "auralis.audio.decode.wav", "audio.decode.wav",
            ComputeExecutionDevice::CPU)) {}
  const ComputeProviderDescriptor &Descriptor() const override {
    return descriptor_;
  }
  bool Prepare(const std::string &, BufferFabric &, std::string *) override {
    cancelled_ = false;
    return true;
  }
  ProviderExecutionResult Execute(const ProviderInvocation &,
                                  BufferFabric &buffers) override {
    DecodedAudio decoded;
    std::string error;
    if (!DecodeWav(input_, &decoded, &error)) return {false, false, {}, error};
    if (cancelled_) return {false, true, {}, "decode cancelled"};
    auto allocation = std::make_shared<std::vector<float>>(
        std::move(decoded.samples));
    BufferDescriptor descriptor;
    descriptor.kind = BufferKind::Audio;
    descriptor.domain = BufferDomain::Host;
    descriptor.dataType = BasicXExternalTensorFloat32;
    descriptor.shape = {static_cast<int64_t>(allocation->size())};
    descriptor.sizeBytes = allocation->size() * sizeof(float);
    descriptor.sampleRate = 48000u;
    descriptor.channels = 1u;
    descriptor.readOnly = true;
    descriptor.semantic = "audio.wav.f32.mono.48k";
    std::shared_ptr<void> owner(allocation, allocation->data());
    const BufferHandle handle = buffers.Publish(
        std::move(descriptor), std::move(owner), allocation->data());
    return handle ? ProviderExecutionResult{true, false, {handle},
                                             "WAV decoded"}
                  : ProviderExecutionResult{false, false, {},
                                             "decoded audio publication failed"};
  }
  void Cancel(const std::string &) override { cancelled_ = true; }
  bool Checkpoint(const std::string &, std::string *, std::string *) override {
    return false;
  }
  bool Resume(const std::string &, std::string_view, std::string *) override {
    return false;
  }
  void Release(const std::string &) override {}

private:
  std::filesystem::path input_;
  ComputeProviderDescriptor descriptor_;
  std::atomic<bool> cancelled_{false};
};

class RVCProvider final : public ProviderRuntime {
public:
  RVCProvider(RVCNativeRuntimeConfiguration configuration,
              RealtimeConversionProcessParameters parameters)
      : configuration_(std::move(configuration)),
        parameters_(parameters), descriptor_(MakeDescriptor(
            "auralis.rvc.offline.native", "audio.rvc.offline",
            ComputeExecutionDevice::GPU)) {}
  const ComputeProviderDescriptor &Descriptor() const override {
    return descriptor_;
  }
  bool Prepare(const std::string &, BufferFabric &, std::string *error) override {
    cancelled_ = false;
    progress_ = 0.0f;
    runtime_ = std::make_unique<RVCNativeRuntime>();
    return runtime_->Prepare(configuration_, error);
  }
  ProviderExecutionResult Execute(const ProviderInvocation &invocation,
                                  BufferFabric &buffers) override {
    if (invocation.inputs.size() != 1u)
      return {false, false, {}, "offline RVC requires one decoded audio input"};
    const auto input = buffers.Resolve(invocation.inputs.front());
    if (!input || input->descriptor.kind != BufferKind::Audio ||
        input->descriptor.sampleRate != 48000u ||
        input->descriptor.channels != 1u ||
        input->descriptor.dataType != BasicXExternalTensorFloat32 ||
        input->descriptor.sizeBytes == 0u ||
        input->descriptor.sizeBytes % sizeof(float) != 0u || !input->data)
      return {false, false, {}, "decoded audio buffer contract is invalid"};
    const size_t frames = input->descriptor.sizeBytes / sizeof(float);
    auto output = std::make_shared<std::vector<float>>(frames, 0.0f);
    const float *source = static_cast<const float *>(input->data);
    const size_t blockFrames = runtime_->InputFrames();
    std::vector<float> padded(blockFrames, 0.0f);
    std::vector<float> converted(runtime_->OutputFrames(), 0.0f);
    const size_t blocks = (frames + blockFrames - 1u) / blockFrames;
    for (size_t block = 0u; block < blocks; ++block) {
      if (cancelled_)
        return {false, true, {}, "offline RVC cancelled cooperatively"};
      const size_t begin = block * blockFrames;
      const size_t count = std::min(blockFrames, frames - begin);
      std::fill(padded.begin(), padded.end(), 0.0f);
      std::copy_n(source + begin, count, padded.data());
      RealtimeConversionProcessResult result;
      std::string error;
      if (!runtime_->Process(padded.data(), padded.size(), converted.data(),
                             converted.size(), parameters_, &result, &error))
        return {false, false, {}, error};
      std::copy_n(converted.data(), count, output->data() + begin);
      progress_.store(static_cast<float>(block + 1u) /
                          static_cast<float>(blocks),
                      std::memory_order_relaxed);
    }
    BufferDescriptor descriptor;
    descriptor.kind = BufferKind::Audio;
    descriptor.domain = BufferDomain::Host;
    descriptor.dataType = BasicXExternalTensorFloat32;
    descriptor.shape = {static_cast<int64_t>(frames)};
    descriptor.sizeBytes = frames * sizeof(float);
    descriptor.sampleRate = 48000u;
    descriptor.channels = 1u;
    descriptor.readOnly = true;
    descriptor.semantic = "audio.rvc.f32.mono.48k";
    std::shared_ptr<void> owner(output, output->data());
    const BufferHandle handle = buffers.Publish(
        std::move(descriptor), std::move(owner), output->data());
    return handle ? ProviderExecutionResult{true, false, {handle},
                                             "native RVC completed"}
                  : ProviderExecutionResult{false, false, {},
                                             "RVC audio publication failed"};
  }
  void Cancel(const std::string &) override { cancelled_ = true; }
  bool Checkpoint(const std::string &, std::string *, std::string *error) override {
    if (error) *error = "offline RVC block stream is not checkpointable";
    return false;
  }
  bool Resume(const std::string &, std::string_view, std::string *) override {
    return false;
  }
  void Release(const std::string &) override { runtime_.reset(); }
  float Progress() const noexcept { return progress_.load(std::memory_order_relaxed); }

private:
  RVCNativeRuntimeConfiguration configuration_;
  RealtimeConversionProcessParameters parameters_;
  ComputeProviderDescriptor descriptor_;
  std::unique_ptr<RVCNativeRuntime> runtime_;
  std::atomic<bool> cancelled_{false};
  std::atomic<float> progress_{0.0f};
};

class EncodeProvider final : public ProviderRuntime {
public:
  explicit EncodeProvider(std::filesystem::path output)
      : output_(std::move(output)), descriptor_(MakeDescriptor(
            "auralis.audio.encode.wav", "audio.encode.wav",
            ComputeExecutionDevice::CPU)) {}
  const ComputeProviderDescriptor &Descriptor() const override {
    return descriptor_;
  }
  bool Prepare(const std::string &, BufferFabric &, std::string *) override {
    cancelled_ = false;
    return true;
  }
  ProviderExecutionResult Execute(const ProviderInvocation &invocation,
                                  BufferFabric &buffers) override {
    if (cancelled_) return {false, true, {}, "WAV commit cancelled"};
    if (invocation.inputs.size() != 1u)
      return {false, false, {}, "WAV commit requires one RVC audio input"};
    const auto input = buffers.Resolve(invocation.inputs.front());
    if (!input || input->descriptor.kind != BufferKind::Audio ||
        input->descriptor.sampleRate != 48000u ||
        input->descriptor.channels != 1u || !input->data)
      return {false, false, {}, "RVC output buffer contract is invalid"};
    std::string error;
    const size_t frames = input->descriptor.sizeBytes / sizeof(float);
    if (!WriteFloatWav(output_, static_cast<const float *>(input->data), frames,
                       &error))
      return {false, false, {}, error};
    return {true, false, {}, "WAV committed transactionally"};
  }
  void Cancel(const std::string &) override { cancelled_ = true; }
  bool Checkpoint(const std::string &, std::string *, std::string *) override {
    return false;
  }
  bool Resume(const std::string &, std::string_view, std::string *) override {
    return false;
  }
  void Release(const std::string &) override {}

private:
  std::filesystem::path output_;
  ComputeProviderDescriptor descriptor_;
  std::atomic<bool> cancelled_{false};
};

JobTaskDefinition Task(std::string id, std::string semantic,
                       std::vector<uint32_t> dependencies = {}) {
  JobTaskDefinition task;
  task.identifier = std::move(id);
  task.providerRequest.semantic = std::move(semantic);
  task.providerRequest.workload = ComputeWorkloadClass::Throughput;
  task.providerRequest.preferredFamily = ComputeProviderFamily::SP12;
  task.providerRequest.preferNative = true;
  task.dependencies = std::move(dependencies);
  return task;
}

} // namespace

struct RVCOfflineJob::Impl {
  BufferFabric buffers;
  ProviderRuntimeRegistry providers;
  std::shared_ptr<DecodeProvider> decode;
  std::shared_ptr<RVCProvider> rvc;
  std::shared_ptr<EncodeProvider> encode;
  std::unique_ptr<JobRuntime> jobs;
  std::string identifier;
};

RVCOfflineJob::RVCOfflineJob() : impl_(std::make_unique<Impl>()) {}
RVCOfflineJob::~RVCOfflineJob() = default;

bool RVCOfflineJob::Start(RVCOfflineJobRequest request, std::string *error) {
  if (!impl_ || request.identifier.empty() || IsActive()) {
    if (error) *error = "offline RVC job is invalid or already active";
    return false;
  }
  impl_->decode = std::make_shared<DecodeProvider>(request.inputAudio);
  impl_->rvc = std::make_shared<RVCProvider>(std::move(request.runtime),
                                             request.parameters);
  impl_->encode = std::make_shared<EncodeProvider>(request.outputAudio);
  if (!impl_->providers.Register(impl_->decode, error) ||
      !impl_->providers.Register(impl_->rvc, error) ||
      !impl_->providers.Register(impl_->encode, error))
    return false;
  impl_->jobs = std::make_unique<JobRuntime>(impl_->providers, impl_->buffers);
  JobDefinition definition;
  definition.identifier = request.identifier;
  definition.tasks = {
      Task("decode", "audio.decode.wav"),
      Task("rvc", "audio.rvc.offline", {0u}),
      Task("commit", "audio.encode.wav", {1u})};
  if (!impl_->jobs->Start(std::move(definition), error)) {
    impl_->jobs.reset();
    return false;
  }
  impl_->identifier = std::move(request.identifier);
  return true;
}

RVCOfflineJobSnapshot RVCOfflineJob::Snapshot() const {
  RVCOfflineJobSnapshot result;
  if (!impl_ || !impl_->jobs || impl_->identifier.empty()) {
    result.state = JobState::Failed;
    result.diagnostic = "offline RVC job is not active";
    return result;
  }
  const JobSnapshot snapshot = impl_->jobs->Snapshot(impl_->identifier);
  result.state = snapshot.state;
  result.completedTasks = snapshot.completedTasks;
  result.totalTasks = snapshot.totalTasks;
  result.inferenceProgress = impl_->rvc ? impl_->rvc->Progress() : 0.0f;
  result.diagnostic = snapshot.diagnostic;
  return result;
}

bool RVCOfflineJob::Cancel() {
  return impl_ && impl_->jobs &&
         impl_->jobs->Cancel(impl_->identifier);
}

void RVCOfflineJob::Wait() {
  if (impl_ && impl_->jobs) impl_->jobs->Wait(impl_->identifier);
}

bool RVCOfflineJob::Release() {
  if (!impl_ || !impl_->jobs) return false;
  const bool released = impl_->jobs->ReleaseJob(impl_->identifier);
  if (released) {
    impl_ = std::make_unique<Impl>();
  }
  return released;
}

bool RVCOfflineJob::IsActive() const {
  if (!impl_ || !impl_->jobs || impl_->identifier.empty()) return false;
  const auto state = impl_->jobs->Snapshot(impl_->identifier).state;
  return state == JobState::Queued || state == JobState::Preparing ||
         state == JobState::Running || state == JobState::Paused;
}

} // namespace auralis
