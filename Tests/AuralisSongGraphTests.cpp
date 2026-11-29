#include "AuralisSongGraph.h"

#include <algorithm>
#include <cassert>
#include <iostream>
#include <string>

using namespace auralis::workstation;

namespace {
bool Contains(const SongGraphSpec &graph, const std::string &family) {
  return std::any_of(graph.nodes.begin(), graph.nodes.end(),
                     [&](const auto &node) { return node.opFamily == family; });
}

void Check(const SongGraphSpec &graph) {
  const auto schedule = SongGraphLowerer{}.Lower(graph);
  assert(schedule.validation.valid);
  assert(schedule.plan.valid == 1);
  assert(schedule.plan.nodes.size() == graph.nodes.size());
  assert(schedule.plan.waveCount > 0);
  assert(!schedule.summary.empty());
}
} // namespace

int main() {
  CoverSpec cover;
  cover.mode = CoverMode::LyricsAligned;
  const auto coverGraph = SongGraphBuilder::BuildCover(cover);
  assert(Contains(coverGraph, "audio.voice-conversion"));
  assert(Contains(coverGraph, "audio.vocal-finish"));
  Check(coverGraph);

  SingingVoiceSpec singing;
  singing.renderHarmony = true;
  singing.convertWithVoicePack = true;
  Check(SongGraphBuilder::BuildSingingVoice(singing));

  MusicGenerationSpec generation;
  generation.hasReferenceAudio = true;
  generation.candidateCount = 4;
  const auto generationGraph = SongGraphBuilder::BuildMusicGeneration(generation);
  assert(Contains(generationGraph, "audio.music.generate"));
  assert(Contains(generationGraph, "audio.separation"));
  Check(generationGraph);

  MusicEditingSpec editing;
  editing.replaceLyrics = true;
  editing.runMode = SongRunMode::FinalRender;
  const auto editGraph = SongGraphBuilder::BuildMusicEditing(editing);
  assert(editGraph.deterministic && editGraph.atomicOutput && editGraph.seed != 0);
  Check(editGraph);

  auto invalid = editGraph;
  invalid.nodes.back().dependencies = {"missing"};
  assert(!SongGraphValidator{}.Validate(invalid).valid);

  auto cyclic = coverGraph;
  cyclic.nodes.front().dependencies = {cyclic.nodes.back().id};
  assert(!SongGraphValidator{}.Validate(cyclic).valid);

  std::cout << "Auralis portable Song Graph tests passed\n";
  return 0;
}
