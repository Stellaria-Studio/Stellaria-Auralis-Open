#include "AuralisC.h"
#include "AuralisSongGraphJobRuntime.h"

#include <mutex>
#include <new>
#include <sstream>
#include <string>

struct AuralisSongGraphJobRuntimeOpaque {
  auralis::workstation::SongGraphJobRuntime runtime;
  std::mutex mutex;
  std::string summary = "Song Graph JobRuntime 尚未启动";
};

namespace {

using auralis::workstation::SongGraphJobRequest;
using auralis::workstation::SongGraphJobState;

bool Required(const char *value) { return value != nullptr && *value != '\0'; }

void SetSummary(AuralisSongGraphJobRuntimeRef runtime, std::string value) {
  std::lock_guard lock(runtime->mutex);
  runtime->summary = std::move(value);
}

} // namespace

extern "C" AuralisSongGraphJobRuntimeRef
auralis_song_graph_job_runtime_create(void) {
  return new (std::nothrow) AuralisSongGraphJobRuntimeOpaque();
}

extern "C" void auralis_song_graph_job_runtime_destroy(
    AuralisSongGraphJobRuntimeRef runtime) {
  delete runtime;
}

extern "C" AuralisStatus auralis_song_graph_job_start(
    AuralisSongGraphJobRuntimeRef runtime,
    const AuralisSongGraphJobRequest *request) {
  if (!runtime || !request || !Required(request->jobID) ||
      !Required(request->specificationPath) || !Required(request->jobRoot) ||
      !Required(request->runnerPath)) return AuralisStatusInvalidArgument;
  SongGraphJobRequest native;
  native.jobId = request->jobID;
  native.specificationPath = request->specificationPath;
  native.jobRoot = request->jobRoot;
  native.runnerPath = request->runnerPath;
  if (Required(request->pythonPath)) native.pythonPath = request->pythonPath;
  std::string error;
  if (!runtime->runtime.Start(native, &error)) {
    SetSummary(runtime, "BasicX 无法启动 Song Graph：" + error);
    return AuralisStatusBackendFailure;
  }
  SetSummary(runtime,
             "BasicX 已启动 Song Graph 阶段 DAG；未原生化节点由隔离 Provider 执行");
  return AuralisStatusOK;
}

extern "C" AuralisStatus auralis_song_graph_job_poll(
    AuralisSongGraphJobRuntimeRef runtime, const char *jobID,
    AuralisSongGraphJobSnapshot *snapshot) {
  if (!runtime || !Required(jobID) || !snapshot)
    return AuralisStatusInvalidArgument;
  const auto native = runtime->runtime.Poll(jobID);
  if (native.state == SongGraphJobState::Missing)
    return AuralisStatusInvalidArgument;
  snapshot->state = static_cast<uint32_t>(native.state);
  snapshot->progress = native.progress;
  snapshot->attempt = native.attempt;
  snapshot->completedTasks = native.completedTasks;
  snapshot->totalTasks = native.totalTasks;
  snapshot->compatibilityProvider = native.compatibilityProvider ? 1u : 0u;
  snapshot->transactionalOutputReady =
      native.transactionalOutputReady ? 1u : 0u;
  std::ostringstream summary;
  summary << "BasicX 作业 " << jobID << " · "
          << auralis::workstation::ToString(native.state) << " · "
          << static_cast<int>(native.progress * 100.0f) << "% · attempt "
          << native.attempt << " · " << native.completedTasks << "/"
          << native.totalTasks << " 阶段 · BasicX 调度 · 隔离 Provider 回退";
  if (!native.stage.empty()) summary << " · " << native.stage;
  if (!native.diagnostic.empty()) summary << " · " << native.diagnostic;
  SetSummary(runtime, summary.str());
  return AuralisStatusOK;
}

extern "C" AuralisStatus auralis_song_graph_job_cancel(
    AuralisSongGraphJobRuntimeRef runtime, const char *jobID) {
  if (!runtime || !Required(jobID)) return AuralisStatusInvalidArgument;
  std::string error;
  if (!runtime->runtime.Cancel(jobID, &error)) {
    SetSummary(runtime, "BasicX 无法取消 Song Graph：" + error);
    return AuralisStatusInvalidState;
  }
  SetSummary(runtime, "BasicX 已请求隔离 Provider 协作取消");
  return AuralisStatusOK;
}

extern "C" AuralisStatus auralis_song_graph_job_checkpoint(
    AuralisSongGraphJobRuntimeRef runtime, const char *jobID) {
  if (!runtime || !Required(jobID)) return AuralisStatusInvalidArgument;
  std::string token;
  std::string error;
  if (!runtime->runtime.Checkpoint(jobID, &token, &error)) {
    SetSummary(runtime, "BasicX 无法保存检查点：" + error);
    return AuralisStatusInvalidState;
  }
  SetSummary(runtime, "BasicX 已记录可恢复检查点：" + token);
  return AuralisStatusOK;
}

extern "C" AuralisStatus auralis_song_graph_job_resume(
    AuralisSongGraphJobRuntimeRef runtime, const char *jobID) {
  if (!runtime || !Required(jobID)) return AuralisStatusInvalidArgument;
  std::string error;
  if (!runtime->runtime.Resume(jobID, &error)) {
    SetSummary(runtime, "BasicX 无法恢复 Song Graph：" + error);
    return AuralisStatusInvalidState;
  }
  SetSummary(runtime, "BasicX 已从隔离 Provider 的事务状态创建恢复尝试");
  return AuralisStatusOK;
}

extern "C" AuralisStatus auralis_song_graph_job_release(
    AuralisSongGraphJobRuntimeRef runtime, const char *jobID) {
  if (!runtime || !Required(jobID)) return AuralisStatusInvalidArgument;
  if (!runtime->runtime.Release(jobID)) {
    SetSummary(runtime, "BasicX 无法释放仍在运行或不存在的 Song Graph 作业");
    return AuralisStatusInvalidState;
  }
  SetSummary(runtime, "BasicX 已释放 Song Graph 作业句柄；磁盘成品保持不变");
  return AuralisStatusOK;
}

extern "C" const char *auralis_song_graph_job_last_summary(
    AuralisSongGraphJobRuntimeRef runtime) {
  if (!runtime) return "Song Graph JobRuntime 无效";
  static thread_local std::string snapshot;
  std::lock_guard lock(runtime->mutex);
  snapshot = runtime->summary;
  return snapshot.c_str();
}
