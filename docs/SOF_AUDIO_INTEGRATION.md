# Auralis and SOF Audio

Basic owns the generic PCM transport, adaptive clock, DSP and existing game
audio backends. BasicX consumes the Basic source slice. Auralis workstations
link the same SOF Audio target through their synchronized BasicX SDK or build
the portable adapters from a pinned SOF source directory.

CoreAudio and WASAPI now use the shared SPSC buffer for the transfer between
the device and the product inference worker. CoreAudio and WASAPI still own
device lifetimes, xrun policy and negotiation. The virtual microphone keeps
its existing shared-memory layout and authorization rules, and calls the shared
SPSC view for data transfer. The product owns RVC pitch quantization, model
mel parameters, model packages and voice/workstation policy.

## Optional BasicX service

The offline product runners can use the BasicX v1 HTTP jobs and artifact
protocol without importing or linking a BasicX SDK. Obtain and run BasicX
separately, and register the qualified model for the requested audio task.
Use the default loopback endpoint or set `BASICX_HTTP_URL` to an HTTPS service.
The client uses the existing token file or `BASICX_SERVICE_TOKEN` and refuses
HTTP redirects. Model inference and scheduling run in the external service.
Cancellation and atomic artifact downloads remain on the client path.

The native desktop production build continues to require Qt Multimedia and
the licensed BasicX SDK for embedded inference. The portable build validates
the audio adapters, clock, and standalone job protocol using a fixture.
```sh
cmake -S . -B build-audio -DAURALIS_PORTABLE_AUDIO_ONLY=ON \
  -DSTELLARIA_SOF_AUDIO_SOURCE_DIR=/path/to/Basic/src/SOF/Audio
cmake --build build-audio
ctest --test-dir build-audio --output-on-failure
```

## macOS verification on 2026-11-29

The Release Qt desktop target built on an Apple M4 Pro with a workspace-local
Qt Multimedia 6.11.1 build. The cover workflow, style interactions, page
headers, SongGraph, clock and realtime conversion pipeline regressions passed.
Both generated Metal packs loaded and selected the declared execution ABIs.
The CUDA target-pack test skipped because its CUDA pack was absent.

The desktop-independent build passed four CTests. The optional service client
also uploaded a synthetic 48 kHz WAV to an isolated native BasicX service,
completed a fixture job and downloaded a byte-identical artifact. This
qualifies the protocol and job lifecycle. Neural voice quality, continuous
hardware drift and Windows device behavior remain open.
