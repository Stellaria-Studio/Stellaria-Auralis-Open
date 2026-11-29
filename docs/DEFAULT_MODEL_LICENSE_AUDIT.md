# Auralis default model and voice-asset audit

2026-11-05 engineering boundary update: this document describes asset intent,
not a completed runtime authorization system. ModelIntake qualification and
local Provider execution do not yet enforce a trusted ordinary/internal review
catalog. The DMG script now rejects known team packages/internal-build markers
in default inputs; that limited guard is not public-release approval. See
[the boundary audit](model-admission-boundary-2026-11-05.md) for evidence,
remaining gaps and required review authority. No model was newly approved.

The application is AGPL-3.0, but that license does not grant permission to
redistribute unrelated model weights, performances, characters, or training
corpora. Auralis therefore treats provider code, foundation weights, and voice
identity assets as separate intake records.

## Included by default

- `LibriSpeech-2277-Open.voicepack`: one unchanged CC BY 4.0 utterance with
  attribution. It is the zero-shot reference for Seed-VC and GPT-SoVITS.
- Mel-RoFormer Kim Vocal 2 MLX: MIT model record, integrity-checked at install.
- Basic Pitch ONNX: Apache-2.0 code and model, installed into the isolated
  provider environment on first use.
- Demucs `htdemucs_6s`: MIT six-track separator, installed on demand and kept
  in an isolated Provider. It outputs vocals, drums, bass, guitar, piano and
  other; the upstream project explicitly labels the piano result experimental.

## Installed on demand

- ACE-Step 1.5: MIT provider and official model; stored outside the app bundle.
- GPT-SoVITS: MIT provider. A speaker checkpoint is admitted only with explicit
  source and license metadata.
- Seed-VC 44 kHz: GPL-3.0 provider. Reference recordings and fine-tunes remain
  separately audited assets.
- DiffSinger: Apache-2.0 provider. No third-party voicebank is bundled unless
  its own release explicitly permits redistribution and the intended use.

## Local-only assets

`furina_latest_GPT-SoVITS_model_20260728_114533` is detected as a user-owned
local model and is never copied into the app bundle or release package. The
same rule applies to character voice models with missing or ambiguous terms.

## Internal team-models build

`AURALIS_INCLUDE_TEAM_MODELS=1` produces a separately named, non-public DMG for
Stellaria developers. It embeds the four locally compiled RVC compatibility
fixtures `guanguanV1`, `keruanV1`, `kikiV1`, and `youzhanv2-xi`, together with
HuBERT, FCPE, and RMVPE runtime assets so the real-time path can be exercised on
a clean team machine. Their manifests do not confirm redistribution rights, so
this artifact is restricted to internal functional testing and must not be
published or used as the public release image. GPT-SoVITS character voices,
training data, checkpoints, and retrieval indexes remain excluded.
