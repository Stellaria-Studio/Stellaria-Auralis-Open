# Stellaria Auralis

Auralis is a desktop audio workstation for voice conversion and vocal
production. The Qt/QML application includes live voice conversion, offline
rendering, voice and model libraries, a cover workflow, vocal separation,
text to speech, MIDI extraction, and provider settings.

## Build the desktop application

Install CMake 3.26 or newer, a C++20 compiler, and Qt 6.8 or newer with Quick,
Quick Controls and Multimedia. Obtain a compatible Stellaria BasicX checkout
separately. This snapshot was built with Auralis source `96d4a6fc` and BasicX
`21497341`. BasicX is available under its own terms.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
  -DSTELLARIA_BASICX_ROOT=/path/to/Stellaria-BasicX \
  -DCMAKE_PREFIX_PATH=/path/to/Qt
cmake --build build --config Release --target StellariaAuralis
```

Open the **Stellaria Auralis** app bundle on macOS or the Release executable
on Windows. On Windows, `tools/build_windows.ps1` also supports deployment
with `-Deploy`. Live audio uses CoreAudio on macOS and WASAPI on Windows.
Install your voice and provider assets through the application or the scripts
in `tools/`. Each provider has its own download and license terms.

## Offline BasicX service and standalone audio

Auralis's offline runners can submit jobs to a separately running BasicX
service. Register the required model on that service before running a job.
Use the default local endpoint or set `BASICX_HTTP_URL` to an HTTPS endpoint.
The client reads the service token file or the `BASICX_SERVICE_TOKEN`
environment variable. See [SOF Audio integration](docs/SOF_AUDIO_INTEGRATION.md).

The portable Audio adapters and job client also build without the desktop's
Qt or BasicX dependency.

```sh
cmake -S . -B build-audio -DAURALIS_PORTABLE_AUDIO_ONLY=ON
cmake --build build-audio
```

This archive contains the current Qt desktop and workstation source. Existing
research data, trained weights and third-party providers are supplied
separately.

## License

The Auralis source is offered under AGPLv3 and, for eligible Stellaria-owned
material, under a separate SCL commercial agreement. See [LICENSES.md](LICENSES.md)
and the [model license inventory](docs/DEFAULT_MODEL_LICENSE_AUDIT.md).
