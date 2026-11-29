# SOF Audio subsystem

Basic owns the shared Audio source under `src/SOF/Audio`. BasicX consumes a
content-verified extraction. Auralis consumes the same CMake target and retains
its model adapters and product workflows.

`Stellaria_SOF_Audio` owns CPU DSP, the SPSC sample transport and clock
correction. Its callback entry points use storage prepared before start.
Callers own mapping and device lifetime. The shared-memory view keeps the
existing writer/reader counters and publishes samples with release/acquire
ordering. Auralis owns virtual-microphone capability names, mapping permissions
and the existing driver ABI.

Basic's existing `Stellaria_Audio` device, equal loudness, amplitude capture,
MiniAudio and Null paths live in the same source root. The existing target,
host scheduling and include paths remain available. Source/device changes must
qualify the actual callback and end-to-end path before being used as evidence
of latency, drift, or real-time safety.

High-level frame semantics, deterministic clock ownership and audio
publication belong to SOF. BasicX owns admitted compute, BufferFabric,
SPX execution, Certified Causality and UES scheduling. Production compute
variants describe the logical operation, concrete execution geometry and
resource dependencies. Identifiers such as product names and model checkpoint
names have no part in native dispatch decisions. A native symbol is used for
reflection lookup, code loading and artifact identity.

Keep synchronous allocation, network or file I/O, shader compilation, GPU
submission and waits off the device callback. A product noise model or a
device-specific authorization rule stays in the product adapter. Protect
legacy schedules and retained assets with source and integration tests.
Only evidence from the actual device qualifies a physical-device gate.

## Source attribution

The five portable DSP, clock and in-process SPSC sources derive from
Stellaria-Auralis commit `acff15decd4e2117d85e24bd31ad2960dc1e2a69`
under AGPL-3.0-only. The clock-drift fixture comes from the same revision.
The model mel presets, pitch bin constants, RVC F0 quantization and legacy
realtime pitch cache stay in Auralis. SOF accepts the model-independent pitch
grid and produces a voiced frequency or zero. This tree contains source and
synthetic test inputs, with no model artifacts.

## Acceptance

- Software gates cover eight hours of simulated clock disagreement,
  bounded ring occupancy, callback allocations, shared ring wraps, and pitch
  and mel analysis.
- Physical CoreAudio and WASAPI drift, HAL consolidation, a production SOF
  graph linked to shared SPX operators, and matched cross-product throughput
  require separate runs.
