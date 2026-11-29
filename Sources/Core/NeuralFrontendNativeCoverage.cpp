#include "NeuralFrontendNativeCoverage.h"

#include <algorithm>
#include <cctype>
#include <map>
#include <utility>

namespace auralis {
namespace {

bool Fail(std::string *error, std::string message) {
  if (error)
    *error = std::move(message);
  return false;
}

std::string Canonical(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(),
                 [](unsigned char character) {
                   return static_cast<char>(std::tolower(character));
                 });
  return value;
}

} // namespace

bool AnalyzeNeuralFrontendNativeCoverage(
    const spx::CompileRequest &request,
    const std::vector<Stellaria::BasicX::TensorKernelArtifact> &artifacts,
    NeuralFrontendNativeCoverage *coverage, std::string *error) {
  if (!coverage)
    return Fail(error, "neural frontend coverage destination is null");
  *coverage = {};
  if (request.tasks.empty())
    return Fail(error, "neural frontend compile request is empty");

  std::map<std::string, std::vector<const spx::CompileTask *>> tasks;
  std::map<std::string, std::string> displayNames;
  coverage->fixedDispatchGraph = true;
  for (const spx::CompileTask &task : request.tasks) {
    if (task.opFamily.empty())
      return Fail(error, "neural frontend task has no operator family");
    if (task.allowSPXDispatch == 0u)
      coverage->fixedDispatchGraph = false;
    const std::string canonical = Canonical(task.opFamily);
    tasks[canonical].push_back(&task);
    displayNames.try_emplace(canonical, task.opFamily);
  }

  std::map<std::string,
           const Stellaria::BasicX::TensorKernelArtifact *> realized;
  for (const auto &artifact : artifacts) {
    if (artifact.opFamily.empty())
      return Fail(error, "neural frontend artifact has no operator family");
    if (!realized.try_emplace(Canonical(artifact.opFamily), &artifact).second)
      return Fail(error, "duplicate neural frontend artifact family: " +
                             artifact.opFamily);
  }

  coverage->totalTaskCount = static_cast<uint32_t>(request.tasks.size());
  coverage->uniqueOperatorFamilyCount = static_cast<uint32_t>(tasks.size());
  coverage->families.reserve(tasks.size());
  for (const auto &[canonical, familyTasks] : tasks) {
    NeuralFrontendOperatorFamilyCoverage family;
    family.opFamily = displayNames[canonical];
    family.taskCount = static_cast<uint32_t>(familyTasks.size());
    const auto artifact = realized.find(canonical);
    family.artifactPresent = artifact != realized.end();
    if (!family.artifactPresent) {
      family.blocker = "no realized StSL target-pack artifact";
      coverage->missingOperatorFamilies.push_back(family.opFamily);
    } else {
      for (const spx::CompileTask *task : familyTasks) {
        std::string diagnostic;
        if (Stellaria::BasicX::TensorKernelArtifactSupportsTask(
                *artifact->second, *task, &diagnostic)) {
          ++family.compatibleTaskCount;
        } else if (family.blocker.empty()) {
          family.blocker = task->name + ": " + diagnostic;
        }
      }
      family.fullyRealized =
          family.compatibleTaskCount == family.taskCount;
      if (family.fullyRealized) {
        ++coverage->realizedOperatorFamilyCount;
        coverage->realizedTaskCount += family.taskCount;
      } else {
        coverage->incompatibleOperatorFamilies.push_back(family.opFamily);
      }
    }
    coverage->families.push_back(std::move(family));
  }
  coverage->fullyRealized =
      coverage->fixedDispatchGraph &&
      coverage->realizedOperatorFamilyCount ==
          coverage->uniqueOperatorFamilyCount &&
      coverage->realizedTaskCount == coverage->totalTaskCount;
  if (error)
    error->clear();
  return true;
}

} // namespace auralis
