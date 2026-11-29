#include "AuralisSongGraphJobRuntime.h"

#include <algorithm>
#include <cerrno>
#include <cctype>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <optional>
#include <spawn.h>
#include <sys/wait.h>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <unistd.h>
#include <vector>

extern char **environ;

namespace auralis::workstation {
namespace {

using namespace Stellaria::BasicX;
namespace fs = std::filesystem;

constexpr std::string_view kProviderId =
    "auralis.song-graph.isolated-provider";

bool IsSafeJobId(std::string_view value) {
  return !value.empty() && value.size() <= 96 &&
      std::all_of(value.begin(), value.end(), [](unsigned char character) {
        return std::isalnum(character) || character == '-' ||
               character == '_' || character == '.';
      });
}

bool IsPathInside(const fs::path &root, const fs::path &candidate) {
  const fs::path relative = candidate.lexically_relative(root);
  if (relative.empty()) return candidate == root;
  const auto native = relative.native();
  return native != ".." && native.rfind("../", 0) != 0 &&
      native.rfind("..\\", 0) != 0;
}

std::optional<fs::path> CanonicalRegularFileInside(
    const fs::path &root, const fs::path &candidate) {
  std::error_code error;
  if (fs::is_symlink(candidate, error) || error ||
      !fs::is_regular_file(candidate, error) || error)
    return std::nullopt;
  const fs::path canonicalRoot = fs::weakly_canonical(root, error);
  if (error || canonicalRoot.empty()) return std::nullopt;
  const fs::path canonicalCandidate = fs::weakly_canonical(candidate, error);
  if (error || canonicalCandidate.empty() ||
      !IsPathInside(canonicalRoot, canonicalCandidate))
    return std::nullopt;
  return canonicalCandidate;
}

std::optional<std::string> ReadText(const fs::path &path) {
  std::ifstream stream(path, std::ios::binary);
  if (!stream) return std::nullopt;
  stream.seekg(0, std::ios::end);
  const auto length = stream.tellg();
  if (length < 0 || length > 8 * 1024 * 1024) return std::nullopt;
  stream.seekg(0, std::ios::beg);
  std::string text(static_cast<size_t>(length), '\0');
  if (!text.empty()) stream.read(text.data(), length);
  return stream ? std::optional<std::string>(std::move(text)) : std::nullopt;
}

std::optional<std::string> JsonString(const std::string &json,
                                      std::string_view key) {
  const std::string needle = "\"" + std::string(key) + "\"";
  size_t cursor = json.find(needle);
  if (cursor == std::string::npos) return std::nullopt;
  cursor = json.find(':', cursor + needle.size());
  if (cursor == std::string::npos) return std::nullopt;
  ++cursor;
  while (cursor < json.size() && std::isspace(
             static_cast<unsigned char>(json[cursor]))) ++cursor;
  if (cursor >= json.size() || json[cursor] != '"') return std::nullopt;
  std::string value;
  for (++cursor; cursor < json.size(); ++cursor) {
    const char character = json[cursor];
    if (character == '"') return value;
    if (character == '\\' && cursor + 1 < json.size()) {
      const char escaped = json[++cursor];
      if (escaped == 'n') value.push_back('\n');
      else if (escaped == 'r') value.push_back('\r');
      else if (escaped == 't') value.push_back('\t');
      else value.push_back(escaped);
    } else {
      value.push_back(character);
    }
  }
  return std::nullopt;
}

std::optional<size_t> TopLevelJsonValueOffset(const std::string &json,
                                              std::string_view key) {
  size_t cursor = 0;
  while (cursor < json.size() && std::isspace(
             static_cast<unsigned char>(json[cursor]))) ++cursor;
  if (cursor >= json.size() || json[cursor] != '{') return std::nullopt;
  uint32_t objectDepth = 1;
  uint32_t arrayDepth = 0;
  for (++cursor; cursor < json.size() && objectDepth != 0;) {
    const char character = json[cursor];
    if (character == '{') {
      ++objectDepth;
      ++cursor;
      continue;
    }
    if (character == '}') {
      --objectDepth;
      ++cursor;
      continue;
    }
    if (character == '[') {
      ++arrayDepth;
      ++cursor;
      continue;
    }
    if (character == ']') {
      if (arrayDepth == 0) return std::nullopt;
      --arrayDepth;
      ++cursor;
      continue;
    }
    if (character != '"') {
      ++cursor;
      continue;
    }
    const bool potentialKey = objectDepth == 1 && arrayDepth == 0;
    std::string token;
    bool escaped = false;
    size_t end = cursor + 1;
    for (; end < json.size(); ++end) {
      const char tokenCharacter = json[end];
      if (escaped) {
        token.push_back(tokenCharacter);
        escaped = false;
      } else if (tokenCharacter == '\\') {
        escaped = true;
      } else if (tokenCharacter == '"') {
        break;
      } else {
        token.push_back(tokenCharacter);
      }
    }
    if (end >= json.size()) return std::nullopt;
    cursor = end + 1;
    if (!potentialKey) continue;
    size_t separator = cursor;
    while (separator < json.size() && std::isspace(
               static_cast<unsigned char>(json[separator]))) ++separator;
    if (separator >= json.size() || json[separator] != ':') continue;
    if (token != key) continue;
    ++separator;
    while (separator < json.size() && std::isspace(
               static_cast<unsigned char>(json[separator]))) ++separator;
    return separator < json.size() ? std::optional<size_t>(separator)
                                   : std::nullopt;
  }
  return std::nullopt;
}

std::optional<std::string> TopLevelJsonString(const std::string &json,
                                              std::string_view key) {
  const auto offset = TopLevelJsonValueOffset(json, key);
  if (!offset || json[*offset] != '"') return std::nullopt;
  std::string value;
  bool escaped = false;
  for (size_t cursor = *offset + 1; cursor < json.size(); ++cursor) {
    const char character = json[cursor];
    if (escaped) {
      if (character == 'n') value.push_back('\n');
      else if (character == 'r') value.push_back('\r');
      else if (character == 't') value.push_back('\t');
      else value.push_back(character);
      escaped = false;
    } else if (character == '\\') {
      escaped = true;
    } else if (character == '"') {
      return value;
    } else {
      value.push_back(character);
    }
  }
  return std::nullopt;
}

std::vector<std::string> TopLevelJsonStringArray(
    const std::string &json, std::string_view key) {
  const auto offset = TopLevelJsonValueOffset(json, key);
  if (!offset || json[*offset] != '[') return {};
  std::vector<std::string> values;
  size_t cursor = *offset + 1;
  while (cursor < json.size()) {
    while (cursor < json.size() && (std::isspace(
               static_cast<unsigned char>(json[cursor])) ||
           json[cursor] == ',')) ++cursor;
    if (cursor >= json.size() || json[cursor] == ']') return values;
    if (json[cursor] != '"') return {};
    std::string value;
    bool escaped = false;
    bool closed = false;
    for (++cursor; cursor < json.size(); ++cursor) {
      const char character = json[cursor];
      if (escaped) {
        value.push_back(character);
        escaped = false;
      } else if (character == '\\') {
        escaped = true;
      } else if (character == '"') {
        ++cursor;
        closed = true;
        break;
      } else {
        value.push_back(character);
      }
    }
    if (!closed) return {};
    values.push_back(std::move(value));
  }
  return {};
}

double JsonNumber(const std::string &json, std::string_view key,
                  double fallback) {
  const std::string needle = "\"" + std::string(key) + "\"";
  size_t cursor = json.find(needle);
  if (cursor == std::string::npos) return fallback;
  cursor = json.find(':', cursor + needle.size());
  if (cursor == std::string::npos) return fallback;
  ++cursor;
  while (cursor < json.size() && std::isspace(
             static_cast<unsigned char>(json[cursor]))) ++cursor;
  char *end = nullptr;
  const double value = std::strtod(json.c_str() + cursor, &end);
  return end == json.c_str() + cursor ? fallback : value;
}

std::vector<std::string> JsonStringArray(const std::string &json,
                                         std::string_view key) {
  std::vector<std::string> values;
  const std::string needle = "\"" + std::string(key) + "\"";
  size_t cursor = json.find(needle);
  if (cursor == std::string::npos) return values;
  cursor = json.find(':', cursor + needle.size());
  if (cursor == std::string::npos) return values;
  ++cursor;
  while (cursor < json.size() && std::isspace(
             static_cast<unsigned char>(json[cursor]))) ++cursor;
  if (cursor >= json.size() || json[cursor] != '[') return values;
  const size_t end = json.find(']', cursor + 1);
  if (end == std::string::npos) return values;
  while ((cursor = json.find('"', cursor + 1)) != std::string::npos &&
         cursor < end) {
    std::string value;
    for (++cursor; cursor < end; ++cursor) {
      const char character = json[cursor];
      if (character == '"') break;
      if (character == '\\' && cursor + 1 < end)
        value.push_back(json[++cursor]);
      else
        value.push_back(character);
    }
    if (cursor >= end) break;
    values.push_back(std::move(value));
  }
  return values;
}

struct ProviderStagePlan {
  std::string identifier;
  std::string operation;
  std::vector<std::string> dependencies;
};

std::vector<std::string> JsonObjectArray(const std::string &json,
                                         std::string_view key) {
  std::vector<std::string> objects;
  const std::string needle = "\"" + std::string(key) + "\"";
  size_t cursor = json.find(needle);
  if (cursor == std::string::npos) return objects;
  cursor = json.find(':', cursor + needle.size());
  if (cursor == std::string::npos) return objects;
  cursor = json.find('[', cursor + 1);
  if (cursor == std::string::npos) return objects;
  bool inString = false;
  bool escaped = false;
  uint32_t objectDepth = 0;
  uint32_t arrayDepth = 1;
  size_t objectStart = std::string::npos;
  for (++cursor; cursor < json.size() && arrayDepth != 0; ++cursor) {
    const char character = json[cursor];
    if (inString) {
      if (escaped) escaped = false;
      else if (character == '\\') escaped = true;
      else if (character == '"') inString = false;
      continue;
    }
    if (character == '"') {
      inString = true;
    } else if (character == '[') {
      ++arrayDepth;
    } else if (character == ']') {
      if (--arrayDepth == 0 && objectDepth != 0) return {};
    } else if (character == '{') {
      if (objectDepth++ == 0) objectStart = cursor;
    } else if (character == '}') {
      if (objectDepth == 0) return {};
      if (--objectDepth == 0) {
        objects.push_back(json.substr(objectStart, cursor - objectStart + 1));
        if (objects.size() > 128) return {};
      }
    }
  }
  if (arrayDepth != 0 || objectDepth != 0) return {};
  return objects;
}

std::optional<std::vector<ProviderStagePlan>> ParseProviderStages(
    const std::string &specification) {
  if (TopLevelJsonString(specification, "operation").value_or("") !=
      "song-graph")
    return std::vector<ProviderStagePlan>{};
  const auto objects = JsonObjectArray(specification, "stages");
  if (objects.empty()) return std::nullopt;
  std::vector<ProviderStagePlan> stages;
  std::unordered_set<std::string> known;
  stages.reserve(objects.size());
  for (const std::string &object : objects) {
    ProviderStagePlan stage;
    stage.identifier = TopLevelJsonString(object, "id").value_or("");
    stage.operation = TopLevelJsonString(object, "operation").value_or("");
    stage.dependencies = TopLevelJsonStringArray(object, "dependencies");
    if (!IsSafeJobId(stage.identifier) || stage.operation.empty() ||
        !known.insert(stage.identifier).second ||
        std::any_of(stage.dependencies.begin(), stage.dependencies.end(),
                    [&](const std::string &dependency) {
                      return !known.contains(dependency);
                    })) {
      return std::nullopt;
    }
    stages.push_back(std::move(stage));
  }
  return stages;
}

std::string StageSemantic(std::string_view operation) {
  if (operation == "multi-stem")
    return "audio.separation.compat.stage";
  if (operation == "audio-to-midi")
    return "audio.pitch.compat.stage";
  if (operation == "studio")
    return "audio.vc-svc-mix.compat.stage";
  if (operation == "diffsinger")
    return "audio.svs.compat.stage";
  if (operation == "lyrics-align")
    return "audio.lyrics.compat.stage";
  if (operation == "ace-step")
    return "audio.music-generation.compat.stage";
  return "audio.song-graph.compat.stage";
}

SongGraphJobState StateFromBasicX(JobState state) {
  switch (state) {
  case JobState::Queued: return SongGraphJobState::Queued;
  case JobState::Preparing: return SongGraphJobState::Preparing;
  case JobState::Running: return SongGraphJobState::Running;
  case JobState::Paused: return SongGraphJobState::Paused;
  case JobState::Completed: return SongGraphJobState::Succeeded;
  case JobState::Failed: return SongGraphJobState::Failed;
  case JobState::Cancelled: return SongGraphJobState::Cancelled;
  }
  return SongGraphJobState::Missing;
}

SongGraphJobState StateFromProvider(std::string_view state,
                                    SongGraphJobState fallback) {
  if (state == "queued") return SongGraphJobState::Queued;
  if (state == "preparing") return SongGraphJobState::Preparing;
  if (state == "running" || state == "cancelling")
    return SongGraphJobState::Running;
  if (state == "succeeded") return SongGraphJobState::Succeeded;
  if (state == "failed") return SongGraphJobState::Failed;
  if (state == "cancelled") return SongGraphJobState::Cancelled;
  return fallback;
}

} // namespace

struct SongGraphJobRuntime::JobRecord {
  mutable std::mutex mutex;
  SongGraphJobRequest request;
  std::string activeAttemptId;
  std::string checkpointToken;
  std::vector<ProviderStagePlan> stages;
  uint32_t attempt = 0;
};

class SongGraphJobRuntime::IsolatedProvider final : public ProviderRuntime {
public:
  struct Attempt {
    SongGraphJobRequest request;
    bool resume = false;
  };

  IsolatedProvider() {
    descriptor_.identifier = std::string(kProviderId);
    descriptor_.kind = ComputeProviderKind::ExternalProcess;
    descriptor_.family = ComputeProviderFamily::ThirdParty;
    descriptor_.semanticPrefixes = {
        "audio.song-graph.compat", "audio.separation.compat",
        "audio.pitch.compat", "audio.vc-svc-mix.compat",
        "audio.svs.compat", "audio.lyrics.compat",
        "audio.music-generation.compat"};
    descriptor_.available = true;
    descriptor_.correctnessVerified = true;
    descriptor_.latencyScore = 1.0f;
    descriptor_.throughputScore = 1.0f;
    descriptor_.isolationPenalty = 10.0f;
  }

  const ComputeProviderDescriptor &Descriptor() const override {
    return descriptor_;
  }

  bool Configure(std::string attemptId, Attempt attempt, std::string *error) {
    std::lock_guard lock(mutex_);
    if (attempts_.contains(attemptId)) {
      if (error) *error = "attempt is already configured";
      return false;
    }
    attempts_.emplace(std::move(attemptId), std::move(attempt));
    return true;
  }

  bool Prepare(const std::string &jobId, BufferFabric &,
               std::string *error) override {
    std::lock_guard lock(mutex_);
    if (attempts_.contains(jobId)) return true;
    if (error) *error = "Song Graph Provider attempt is not configured";
    return false;
  }

  ProviderExecutionResult Execute(const ProviderInvocation &invocation,
                                  BufferFabric &buffers) override {
    Attempt attempt;
    {
      std::lock_guard lock(mutex_);
      const auto found = attempts_.find(invocation.jobId);
      if (found == attempts_.end())
        return {false, false, {}, "Provider attempt is missing"};
      attempt = found->second;
    }

    const fs::path jobPath =
        fs::path(attempt.request.jobRoot) / attempt.request.jobId;
    const fs::path logPath = fs::path(attempt.request.jobRoot) /
        ("basicx-" + invocation.jobId + "-" + invocation.taskId + ".log");
    std::vector<std::string> arguments{
        attempt.request.pythonPath, attempt.request.runnerPath};
    const std::string &command = invocation.parameters;
    const bool staged = command.rfind("dag:", 0) == 0;
    const bool publishesOutputs = !staged || command == "dag:finalize";
    if (command == "dag:begin") {
      arguments.insert(arguments.end(), {
          "--job-root", attempt.request.jobRoot, "begin",
          attempt.request.specificationPath});
    } else if (command.rfind("dag:stage:", 0) == 0) {
      const std::string stageId = command.substr(10);
      if (!IsSafeJobId(stageId))
        return {false, false, {}, "invalid Song Graph stage identifier"};
      arguments.insert(arguments.end(), {
          "run-stage", jobPath.string(), stageId});
    } else if (command == "dag:finalize") {
      arguments.insert(arguments.end(), {"finalize", jobPath.string()});
    } else if (attempt.resume) {
      arguments.insert(arguments.end(), {"resume", jobPath.string()});
    } else {
      arguments.insert(arguments.end(), {
          "--job-root", attempt.request.jobRoot, "create",
          attempt.request.specificationPath, "--run"});
    }
    std::vector<char *> argv;
    argv.reserve(arguments.size() + 1);
    for (auto &argument : arguments) argv.push_back(argument.data());
    argv.push_back(nullptr);

    const int log = ::open(logPath.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0600);
    if (log < 0)
      return {false, false, {}, "cannot open isolated Provider log"};
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, log, STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, log, STDERR_FILENO);
    posix_spawn_file_actions_addclose(&actions, log);
    pid_t pid = 0;
    const int spawnStatus = posix_spawn(
        &pid, attempt.request.pythonPath.c_str(), &actions, nullptr,
        argv.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    ::close(log);
    if (spawnStatus != 0)
      return {false, false, {}, "cannot spawn isolated Provider"};
    {
      std::lock_guard lock(mutex_);
      processes_[invocation.jobId].insert(pid);
    }

    int status = 0;
    while (::waitpid(pid, &status, 0) < 0) {
      if (errno == EINTR) continue;
      std::lock_guard lock(mutex_);
      if (auto found = processes_.find(invocation.jobId);
          found != processes_.end()) {
        found->second.erase(pid);
        if (found->second.empty()) processes_.erase(found);
      }
      return {false, false, {}, "cannot wait for isolated Provider"};
    }
    bool cancelled = false;
    {
      std::lock_guard lock(mutex_);
      if (auto found = processes_.find(invocation.jobId);
          found != processes_.end()) {
        found->second.erase(pid);
        if (found->second.empty()) processes_.erase(found);
      }
      cancelled = cancelled_.contains(invocation.jobId);
    }
    const auto stateText = ReadText(jobPath / "state.json");
    const auto providerState = stateText
        ? JsonString(*stateText, "status").value_or("") : std::string{};
    if (cancelled || providerState == "cancelled")
      return {false, true, {}, "isolated Provider cancelled cooperatively"};
    const bool providerStateAccepted = publishesOutputs
        ? providerState == "succeeded"
        : providerState != "failed" && providerState != "cancelled";
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0 ||
        !providerStateAccepted) {
      std::string diagnostic = "isolated Provider failed";
      if (stateText) {
        if (const auto error = JsonString(*stateText, "error"); error &&
            !error->empty()) diagnostic += ": " + *error;
      }
      return {false, false, {}, std::move(diagnostic)};
    }
    if (!publishesOutputs)
      return {true, false, {}, "isolated Provider stage completed"};

    const auto specification = ReadText(attempt.request.specificationPath);
    if (!specification)
      return {false, false, {}, "Song Graph specification became unavailable"};
    const auto specificationJobId = JsonString(*specification, "job_id");
    const auto outputRoot = JsonString(*specification, "output_directory");
    if (!specificationJobId || *specificationJobId != attempt.request.jobId ||
        !outputRoot)
      return {false, false, {}, "Song Graph specification identity is invalid"};
    const fs::path transactionRoot =
        fs::path(*outputRoot) / attempt.request.jobId;
    const auto outputPaths = JsonStringArray(*stateText, "outputs");
    if (outputPaths.empty())
      return {false, false, {}, "Provider committed no transactional outputs"};
    bool hasManifest = false;
    std::vector<fs::path> verifiedPaths;
    verifiedPaths.reserve(outputPaths.size());
    for (const auto &path : outputPaths) {
      const auto verified = CanonicalRegularFileInside(transactionRoot, path);
      if (!verified)
        return {false, false, {},
                "committed output escaped the transaction root: " + path};
      hasManifest = hasManifest || verified->filename() == "manifest.json";
      verifiedPaths.push_back(*verified);
    }
    if (!hasManifest)
      return {false, false, {}, "transactional output manifest is missing"};

    const fs::path manifestPath = transactionRoot / "manifest.json";
    const auto verifiedManifest =
        CanonicalRegularFileInside(transactionRoot, manifestPath);
    const auto manifestText = verifiedManifest ? ReadText(*verifiedManifest)
                                               : std::nullopt;
    if (!manifestText ||
        JsonString(*manifestText, "job_id").value_or("") !=
            attempt.request.jobId)
      return {false, false, {}, "transactional manifest identity is invalid"};
    const auto manifestOutputs = JsonStringArray(*manifestText, "outputs");
    if (manifestOutputs.empty())
      return {false, false, {}, "transactional manifest contains no outputs"};
    for (const auto &path : manifestOutputs) {
      if (!CanonicalRegularFileInside(transactionRoot, path))
        return {false, false, {},
                "manifest output escaped the transaction root: " + path};
    }

    std::vector<BufferHandle> outputs;
    for (const auto &path : verifiedPaths) {
      auto allocation = std::make_shared<std::string>(path.string());
      BufferDescriptor descriptor;
      descriptor.kind = BufferKind::Artifact;
      descriptor.domain = BufferDomain::Host;
      descriptor.sizeBytes = allocation->size() + 1;
      descriptor.readOnly = true;
      descriptor.persistent = true;
      descriptor.semantic = "audio.song-graph.transactional-output";
      const auto handle = buffers.Publish(
          std::move(descriptor), std::static_pointer_cast<void>(allocation),
          allocation->data());
      if (!handle) {
        for (const BufferHandle published : outputs)
          buffers.Invalidate(published);
        return {false, false, {}, "cannot publish output to BufferFabric"};
      }
      outputs.push_back(handle);
    }
    return {true, false, std::move(outputs),
            "isolated Provider transaction committed"};
  }

  void Cancel(const std::string &jobId) override {
    std::vector<pid_t> pids;
    {
      std::lock_guard lock(mutex_);
      const auto found = processes_.find(jobId);
      if (found == processes_.end()) return;
      pids.assign(found->second.begin(), found->second.end());
      cancelled_.insert(jobId);
    }
    for (const pid_t pid : pids) ::kill(pid, SIGTERM);
  }

  bool Checkpoint(const std::string &jobId, std::string *token,
                  std::string *error) override {
    Attempt attempt;
    {
      std::lock_guard lock(mutex_);
      const auto found = attempts_.find(jobId);
      if (found == attempts_.end()) {
        if (error) *error = "Provider attempt is missing";
        return false;
      }
      attempt = found->second;
    }
    const fs::path jobPath =
        fs::path(attempt.request.jobRoot) / attempt.request.jobId;
    if (!fs::is_regular_file(jobPath / "state.json")) {
      if (error) *error = "Provider has not published a recoverable state";
      return false;
    }
    *token = jobPath.string();
    return true;
  }

  bool Resume(const std::string &, std::string_view,
              std::string *) override { return true; }

  void Release(const std::string &jobId) override {
    std::lock_guard lock(mutex_);
    processes_.erase(jobId);
    cancelled_.erase(jobId);
    attempts_.erase(jobId);
  }

private:
  ComputeProviderDescriptor descriptor_;
  std::mutex mutex_;
  std::unordered_map<std::string, Attempt> attempts_;
  std::unordered_map<std::string, std::unordered_set<pid_t>> processes_;
  std::unordered_set<std::string> cancelled_;
};

SongGraphJobRuntime::SongGraphJobRuntime()
    : provider_(std::make_shared<IsolatedProvider>()) {
  std::string error;
  providers_.Register(provider_, &error);
  jobs_ = std::make_unique<JobRuntime>(providers_, buffers_);
}

SongGraphJobRuntime::~SongGraphJobRuntime() = default;

bool SongGraphJobRuntime::Start(const SongGraphJobRequest &request,
                                std::string *error) {
  if (!IsSafeJobId(request.jobId) || request.jobRoot.empty() ||
      request.runnerPath.empty() || request.specificationPath.empty() ||
      request.pythonPath.empty()) {
    if (error) *error = "Song Graph request contains an invalid path or job id";
    return false;
  }
  const auto specification = ReadText(request.specificationPath);
  if (!specification ||
      JsonString(*specification, "job_id").value_or("") != request.jobId ||
      !JsonString(*specification, "output_directory")) {
    if (error) *error = "Song Graph specification identity is invalid";
    return false;
  }
  const auto stages = ParseProviderStages(*specification);
  if (!stages) {
    if (error) *error = "Song Graph stage DAG is malformed";
    return false;
  }
  std::error_code fileError;
  if (!fs::is_regular_file(request.specificationPath, fileError) ||
      !fs::is_regular_file(request.runnerPath, fileError) ||
      !fs::is_regular_file(request.pythonPath, fileError)) {
    if (error) *error = "Song Graph specification, runner or Python is missing";
    return false;
  }
  fs::create_directories(request.jobRoot, fileError);
  if (fileError) {
    if (error) *error = "cannot create Song Graph job root";
    return false;
  }
  auto record = std::make_shared<JobRecord>();
  record->request = request;
  record->stages = *stages;
  {
    std::lock_guard lock(mutex_);
    if (records_.contains(request.jobId)) {
      if (error) *error = "Song Graph job id is already registered";
      return false;
    }
    records_.emplace(request.jobId, record);
  }
  if (!StartAttempt(*record, false, error)) {
    std::lock_guard lock(mutex_);
    records_.erase(request.jobId);
    return false;
  }
  return true;
}

bool SongGraphJobRuntime::StartAttempt(JobRecord &record, bool resume,
                                       std::string *error) {
  std::lock_guard recordLock(record.mutex);
  ++record.attempt;
  record.activeAttemptId = record.request.jobId + ".attempt-" +
      std::to_string(record.attempt);
  if (!provider_->Configure(record.activeAttemptId,
                            {record.request, resume}, error)) return false;
  JobDefinition definition;
  definition.identifier = record.activeAttemptId;
  auto configureProviderTask = [](JobTaskDefinition *task,
                                  std::string semantic) {
    task->providerRequest.semantic = std::move(semantic);
    task->providerRequest.workload = ComputeWorkloadClass::Throughput;
    task->providerRequest.preferNative = false;
    task->providerRequest.allowThirdParty = true;
    task->providerRequest.preferredFamily = ComputeProviderFamily::ThirdParty;
    task->consumeDependencyOutputs = false;
  };
  if (record.stages.empty()) {
    JobTaskDefinition task;
    task.identifier = "isolated-song-graph-provider";
    configureProviderTask(&task, "audio.song-graph.compat.execute");
    task.invocation.parameters = resume ? "resume" : "create";
    definition.tasks.push_back(std::move(task));
  } else {
    JobTaskDefinition begin;
    begin.identifier = "song-graph-begin";
    configureProviderTask(&begin, "audio.song-graph.compat.begin");
    begin.invocation.parameters = "dag:begin";
    definition.tasks.push_back(std::move(begin));

    std::unordered_map<std::string, uint32_t> taskIndices;
    for (const ProviderStagePlan &stage : record.stages) {
      JobTaskDefinition task;
      task.identifier = "stage-" + stage.identifier;
      configureProviderTask(&task, StageSemantic(stage.operation));
      task.invocation.parameters = "dag:stage:" + stage.identifier;
      if (stage.dependencies.empty()) {
        task.dependencies.push_back(0u);
      } else {
        for (const std::string &dependency : stage.dependencies)
          task.dependencies.push_back(taskIndices.at(dependency));
      }
      const uint32_t index = static_cast<uint32_t>(definition.tasks.size());
      definition.tasks.push_back(std::move(task));
      taskIndices.emplace(stage.identifier, index);
    }

    JobTaskDefinition finalize;
    finalize.identifier = "song-graph-transaction-commit";
    configureProviderTask(&finalize, "audio.song-graph.compat.finalize");
    finalize.invocation.parameters = "dag:finalize";
    for (uint32_t index = 1u; index < definition.tasks.size(); ++index)
      finalize.dependencies.push_back(index);
    definition.tasks.push_back(std::move(finalize));
  }
  return jobs_->Start(std::move(definition), error);
}

std::shared_ptr<SongGraphJobRuntime::JobRecord>
SongGraphJobRuntime::Find(std::string_view jobId) const {
  std::lock_guard lock(mutex_);
  const auto found = records_.find(std::string(jobId));
  return found == records_.end() ? nullptr : found->second;
}

SongGraphJobSnapshot SongGraphJobRuntime::Poll(std::string_view jobId) const {
  const auto record = Find(jobId);
  if (!record) return {};
  std::lock_guard recordLock(record->mutex);
  const auto basic = jobs_->Snapshot(record->activeAttemptId);
  SongGraphJobSnapshot result;
  result.state = StateFromBasicX(basic.state);
  result.attempt = record->attempt;
  result.completedTasks = basic.completedTasks;
  result.totalTasks = basic.totalTasks;
  result.checkpointToken = record->checkpointToken;
  result.diagnostic = basic.diagnostic;
  const fs::path jobPath =
      fs::path(record->request.jobRoot) / record->request.jobId;
  if (const auto state = ReadText(jobPath / "state.json")) {
    const auto providerState = StateFromProvider(
        JsonString(*state, "status").value_or(""), result.state);
    const bool basicTerminal = basic.state == JobState::Completed ||
        basic.state == JobState::Failed || basic.state == JobState::Cancelled;
    const bool providerTerminal = providerState == SongGraphJobState::Succeeded ||
        providerState == SongGraphJobState::Failed ||
        providerState == SongGraphJobState::Cancelled;
    // A resume attempt may observe the previous attempt's terminal state file
    // until the isolated Provider publishes its first atomic update.
    if (basic.state == JobState::Completed) {
      // Completion is authoritative only after JobRuntime accepted the
      // Provider result and published its BufferFabric outputs.
      result.state = SongGraphJobState::Succeeded;
    } else if (!basicTerminal && !providerTerminal) {
      result.state = providerState;
    }
    result.progress = static_cast<float>(std::clamp(
        JsonNumber(*state, "progress", 0.0), 0.0, 1.0));
    result.stage = JsonString(*state, "stage").value_or("");
    if (const auto error = JsonString(*state, "error"); error &&
        !error->empty()) result.diagnostic = *error;
    const auto outputs = JsonStringArray(*state, "outputs");
    result.transactionalOutputReady = basic.state == JobState::Completed &&
        !basic.outputs.empty() &&
        result.state == SongGraphJobState::Succeeded &&
        std::any_of(outputs.begin(), outputs.end(), [](const std::string &path) {
          return fs::path(path).filename() == "manifest.json" &&
                 fs::is_regular_file(path);
        });
  }
  return result;
}

bool SongGraphJobRuntime::Cancel(std::string_view jobId, std::string *error) {
  const auto record = Find(jobId);
  if (!record) {
    if (error) *error = "Song Graph job is not cancellable";
    return false;
  }
  std::string attemptId;
  {
    std::lock_guard recordLock(record->mutex);
    attemptId = record->activeAttemptId;
  }
  if (!jobs_->Cancel(attemptId)) {
    if (error) *error = "Song Graph job is not cancellable";
    return false;
  }
  return true;
}

bool SongGraphJobRuntime::Checkpoint(std::string_view jobId,
                                     std::string *token,
                                     std::string *error) {
  const auto record = Find(jobId);
  if (!record) return false;
  std::lock_guard recordLock(record->mutex);
  if (!provider_->Checkpoint(record->activeAttemptId, token, error))
    return false;
  record->checkpointToken = *token;
  return true;
}

bool SongGraphJobRuntime::Resume(std::string_view jobId, std::string *error) {
  const auto record = Find(jobId);
  if (!record) {
    if (error) *error = "Song Graph job is not registered";
    return false;
  }
  const auto snapshot = Poll(jobId);
  if (snapshot.state != SongGraphJobState::Cancelled &&
      snapshot.state != SongGraphJobState::Failed &&
      snapshot.state != SongGraphJobState::Paused) {
    if (error) *error = "Song Graph job is not resumable";
    return false;
  }
  std::string attemptId;
  {
    std::lock_guard recordLock(record->mutex);
    attemptId = record->activeAttemptId;
  }
  jobs_->Wait(attemptId);
  return StartAttempt(*record, true, error);
}

void SongGraphJobRuntime::Wait(std::string_view jobId) {
  if (const auto record = Find(jobId)) {
    std::string attemptId;
    {
      std::lock_guard recordLock(record->mutex);
      attemptId = record->activeAttemptId;
    }
    jobs_->Wait(attemptId);
  }
}

bool SongGraphJobRuntime::Release(std::string_view jobId) {
  const auto record = Find(jobId);
  if (!record) return false;
  std::string attemptId;
  {
    std::lock_guard recordLock(record->mutex);
    attemptId = record->activeAttemptId;
  }
  if (!jobs_->ReleaseJob(attemptId)) return false;
  std::lock_guard lock(mutex_);
  const auto found = records_.find(std::string(jobId));
  if (found == records_.end() || found->second != record) return false;
  records_.erase(found);
  return true;
}

const char *ToString(SongGraphJobState state) {
  switch (state) {
  case SongGraphJobState::Missing: return "missing";
  case SongGraphJobState::Queued: return "queued";
  case SongGraphJobState::Preparing: return "preparing";
  case SongGraphJobState::Running: return "running";
  case SongGraphJobState::Paused: return "paused";
  case SongGraphJobState::Succeeded: return "succeeded";
  case SongGraphJobState::Failed: return "failed";
  case SongGraphJobState::Cancelled: return "cancelled";
  }
  return "missing";
}

} // namespace auralis::workstation
