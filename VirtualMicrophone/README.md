# Stellaria Auralis Virtual Microphone

This is a Core Audio **Audio Server Plug-in**, intentionally not an
AudioDriverKit driver for a physical device. It presents exactly one input-only
device:

- `Stellaria Auralis Virtual Microphone`
- 48,000 Hz, mono, interleaved `float32`
- no output stream and no mutable sample format
- continuous zero timestamps; a 64-frame fade to silence on a ring underrun

The implementation is derived from Apple's MIT-licensed NullAudio sample. It
does not install itself and must not be copied into `/Library` as part of a
normal build.

## Build (Xcode Beta / macOS 27 SDK)

```sh
export DEVELOPER_DIR=/Applications/Xcode-beta.app/Contents/Developer
cmake -S . -B build-xcode27 -G Xcode \
  -DCMAKE_OSX_DEPLOYMENT_TARGET=26.0 \
  -DCMAKE_OSX_SYSROOT="$DEVELOPER_DIR/Platforms/MacOSX.platform/Developer/SDKs/MacOSX27.0.sdk"
cmake --build build-xcode27 --config Release \
  --target AuralisVirtualMicrophone AuralisRingCreate
```

The results are:

- `build-xcode27/Release/AuralisVirtualMicrophone.driver`
- `build-xcode27/Release/com.stellaria.auralis.ring-create`

## Ring handoff

macOS POSIX shared-memory objects do not support the extended ACL operation
needed by the earlier design (`acl_set_fd_np` returns `EOPNOTSUPP`). The
implementation therefore uses a narrow setgid helper instead of a fixed name,
a world-writable object, or a non-functional ACL.

The app launches only:

```text
/Library/PrivilegedHelperTools/com.stellaria.auralis.ring-create 192000
```

The helper accepts exactly one non-sensitive decimal capacity argument
(1,024–480,000 frames). It generates 96 random bits internally, creates the
ring with `O_CREAT|O_EXCL`, initializes the exact SharedAudioRing ABI, and
writes only the resulting name plus a newline to stdout. Diagnostics go only
to stderr. On macOS 27 Beta, `shm_open` rejects `O_CLOEXEC`; the helper sets
`FD_CLOEXEC` immediately afterward with `fcntl` instead. The capability has
this form:

```text
/avm.<24-lowercase-hex-characters>
```

The helper is installed `root:_coreaudiod` with mode `2755`. At runtime it
keeps the invoking user's real/effective UID but receives effective group
`_coreaudiod`. It refuses to operate unless all of these are true:

- its resolved path is the fixed path above;
- its installed owner, group and mode are exactly
  `root:_coreaudiod:2755`;
- the `_coreaudiod` account resolves to the effective GID;
- the caller is a named, non-root, non-`_coreaudiod` user;
- the parent process has the `com.stellaria.auralis` signing identifier (and
  the configured Team ID in distribution builds);
- the requested capacity is in range.

The resulting POSIX object is mode `0660`, owned by the calling user and group
`_coreaudiod`. Other local accounts cannot open it. After the app opens the
ring as writer, it writes the capability to the plug-in custom `CFString`
property `'Ashm'`; the driver validates the same ABI and name shape before
opening it. The property is exposed on the AudioDevice object because the
macOS 27 HAL does not marshal this plug-in-level custom property to clients.

The isolated Core Audio Driver Service cannot reliably inspect an unrelated
GUI process with `proc_pidinfo` or Security.framework on macOS 27. Controller
authorization is therefore split deliberately: the setgid helper validates
the app signature, while the driver validates possession of the helper-created
capability (`user:_coreaudiod`, mode `0660`, exact allocation size and ABI) and
binds that owner UID to the calling PID. A normal user process cannot create
the required `_coreaudiod` group ownership.

There is intentionally no default shared-memory name. This prevents another
process from pre-creating a well-known ring and injecting microphone samples.
Changing the name while a client is running is rejected. The driver validates
the ring header (`AURL`, ABI 1, 48 kHz, mono and 1,024–480,000 frames) before
reading it.

Each Core Audio client has an independent read cursor and fade state, so
simultaneous hosts do not steal frames from one another. A lagging client
detects and recovers from its own overrun without stalling current clients.
Client snapshots and ring mappings are retired through a two-epoch read-side
protocol: `DoIOOperation` remains lock-free and allocation-free, while Stop and
Remove wait for the old real-time readers before reclaiming memory.

### Threat boundary and remaining work

- The capability must stay inside the app-to-helper pipe and Core Audio
  property call; it must never enter logs, preferences or command arguments.
- The writer must `shm_unlink` its capability on orderly shutdown and clean up
  abandoned objects after crashes. The helper unlinks every failed creation.
- Only a correctly signed Auralis controller can make the helper create a
  ring. The 480,000-frame cap bounds one allocation; per-user rate limiting
  remains future hardening if local denial-of-service is in scope.
- This development build is ad-hoc signed. Public distribution still requires
  Developer ID signing and a release-time designated-requirement review.

## Local ad-hoc installation (no paid developer membership)

The Settings page can stage the bundled artifacts into `/private/tmp`, request
administrator authorization, and run the same validated installer. This works
on the current Mac without an Apple Developer Program membership. It is still
a machine-local development installation, not a notarized public release.

For command-line installation after inspecting the bundle:

```sh
./install.sh \
  build-xcode27/Release/AuralisVirtualMicrophone.driver \
  build-xcode27/Release/com.stellaria.auralis.ring-create
```

The script validates both source artifacts before asking `sudo`, stages and
revalidates them, installs the driver as `root:wheel`, and installs the helper
at the fixed path as `root:_coreaudiod` mode `2755`. Reboot macOS after
installation so Core Audio discovers the new plug-in. `./uninstall.sh` removes
exactly those two paths. CMake never installs system files.
