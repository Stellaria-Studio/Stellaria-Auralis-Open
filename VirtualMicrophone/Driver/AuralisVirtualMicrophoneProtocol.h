#pragma once

/*
 * Public protocol for the app-to-driver handoff.  This is intentionally a
 * small C header: the driver receives the ring name through a Core Audio
 * custom property, while the ring payload ABI lives in SharedAudioRing.
 */

#include <CoreAudio/AudioHardware.h>

enum {
    kAuralisVirtualMicrophoneSharedMemoryNameProperty = 'Ashm'
};

#define AURALIS_VIRTUAL_MICROPHONE_PLUGIN_UID \
    "com.stellaria.auralis.virtual-microphone"
#define AURALIS_VIRTUAL_MICROPHONE_DEVICE_UID \
    "com.stellaria.auralis.virtual-microphone.device"
#define AURALIS_VIRTUAL_MICROPHONE_SHM_PREFIX "/avm."
/*
 * Darwin POSIX shared-memory names are limited to 31 bytes. A 24-character
 * lowercase hexadecimal token keeps the complete name at 29 characters and
 * provides a 96-bit unguessable local capability.
 */
#define AURALIS_VIRTUAL_MICROPHONE_SHM_TOKEN_HEX 24u
#define AURALIS_VIRTUAL_MICROPHONE_HELPER_PATH \
    "/Library/PrivilegedHelperTools/com.stellaria.auralis.ring-create"
#define AURALIS_VIRTUAL_MICROPHONE_SHM_NAME_BYTES \
    (sizeof(AURALIS_VIRTUAL_MICROPHONE_SHM_PREFIX) - 1u + \
     AURALIS_VIRTUAL_MICROPHONE_SHM_TOKEN_HEX + 1u)
