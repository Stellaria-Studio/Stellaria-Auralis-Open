/*
 * Portions of this file are derived from Apple's NullAudio Audio Server
 * Plug-in sample.
 *
 * Copyright © 2024 Apple Inc.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreAudio/AudioHardware.h>
#include <CoreFoundation/CFPlugInCOM.h>
#include <errno.h>
#include <grp.h>
#include <libproc.h>
#include <mach/mach_time.h>
#include <os/log.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/proc.h>
#include <sys/proc_info.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#define AURALIS_BUNDLE_ID "com.stellaria.auralis.virtual-microphone"
#define AURALIS_DEVICE_UID "com.stellaria.auralis.virtual-microphone.device"
#define AURALIS_MODEL_UID "com.stellaria.auralis.virtual-microphone.model"
#define AURALIS_SHM_MAX 240u
#define AURALIS_SHM_PREFIX "/avm."
#define AURALIS_SHM_TOKEN_HEX 24u
#define AURALIS_SHM_CAPACITY_MIN 1024u
#define AURALIS_SHM_CAPACITY_MAX 480000u
#define AURALIS_SAMPLE_RATE 48000.0
#define AURALIS_ZERO_PERIOD 16384u
#define AURALIS_FADE_FRAMES 64u
#define AURALIS_SHM_MAGIC 0x4155524cu
#define AURALIS_SHM_VERSION 1u

enum {
    kAuralisObjectDevice = 2,
    kAuralisObjectInputStream = 3
};

enum {
    kAuralisPropertySharedMemoryName = 'Ashm'
};

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t sampleRate;
    uint32_t channels;
    uint32_t capacityFrames;
    uint32_t reserved[11];
    _Alignas(64) _Atomic(uint64_t) writeFrame;
    _Alignas(64) _Atomic(uint64_t) readFrame;
    _Alignas(64) _Atomic(uint64_t) xruns;
} AuralisRingHeader;

_Static_assert(sizeof(AuralisRingHeader) == 256,
               "SharedAudioRing ABI v1 header size changed");
_Static_assert(offsetof(AuralisRingHeader, writeFrame) == 64,
               "SharedAudioRing ABI v1 write offset changed");
_Static_assert(offsetof(AuralisRingHeader, readFrame) == 128,
               "SharedAudioRing ABI v1 read offset changed");
_Static_assert(offsetof(AuralisRingHeader, xruns) == 192,
               "SharedAudioRing ABI v1 xrun offset changed");

typedef struct {
    int fd;
    void* bytes;
    size_t byteCount;
    AuralisRingHeader* header;
    float* samples;
    uint32_t capacity;
    uid_t ownerUID;
} AuralisRingMapping;

typedef struct {
    pid_t pid;
    uid_t uid;
    uint64_t startSeconds;
    uint64_t startMicroseconds;
} AuralisControllerIdentity;

typedef struct AuralisClientState {
    UInt32 clientID;
    _Atomic(bool) started;
    _Atomic(uint64_t) readFrame;
    _Atomic(uint32_t) lastSampleBits;
    struct AuralisClientState* next;
} AuralisClientState;

typedef struct {
    size_t count;
    AuralisClientState* states[];
} AuralisClientSnapshot;

static HRESULT Auralis_QueryInterface(void*, REFIID, LPVOID*);
static ULONG Auralis_AddRef(void*);
static ULONG Auralis_Release(void*);
static OSStatus Auralis_Initialize(AudioServerPlugInDriverRef,
                                   AudioServerPlugInHostRef);
static OSStatus Auralis_CreateDevice(AudioServerPlugInDriverRef,
                                     CFDictionaryRef,
                                     const AudioServerPlugInClientInfo*,
                                     AudioObjectID*);
static OSStatus Auralis_DestroyDevice(AudioServerPlugInDriverRef,
                                      AudioObjectID);
static OSStatus Auralis_AddDeviceClient(AudioServerPlugInDriverRef,
                                        AudioObjectID,
                                        const AudioServerPlugInClientInfo*);
static OSStatus Auralis_RemoveDeviceClient(AudioServerPlugInDriverRef,
                                           AudioObjectID,
                                           const AudioServerPlugInClientInfo*);
static OSStatus Auralis_PerformDeviceConfigurationChange(
    AudioServerPlugInDriverRef, AudioObjectID, UInt64, void*);
static OSStatus Auralis_AbortDeviceConfigurationChange(
    AudioServerPlugInDriverRef, AudioObjectID, UInt64, void*);
static Boolean Auralis_HasProperty(AudioServerPlugInDriverRef,
                                   AudioObjectID,
                                   pid_t,
                                   const AudioObjectPropertyAddress*);
static OSStatus Auralis_IsPropertySettable(
    AudioServerPlugInDriverRef, AudioObjectID, pid_t,
    const AudioObjectPropertyAddress*, Boolean*);
static OSStatus Auralis_GetPropertyDataSize(
    AudioServerPlugInDriverRef, AudioObjectID, pid_t,
    const AudioObjectPropertyAddress*, UInt32, const void*, UInt32*);
static OSStatus Auralis_GetPropertyData(
    AudioServerPlugInDriverRef, AudioObjectID, pid_t,
    const AudioObjectPropertyAddress*, UInt32, const void*, UInt32, UInt32*,
    void*);
static OSStatus Auralis_SetPropertyData(
    AudioServerPlugInDriverRef, AudioObjectID, pid_t,
    const AudioObjectPropertyAddress*, UInt32, const void*, UInt32,
    const void*);
static OSStatus Auralis_StartIO(AudioServerPlugInDriverRef,
                                AudioObjectID,
                                UInt32);
static OSStatus Auralis_StopIO(AudioServerPlugInDriverRef,
                               AudioObjectID,
                               UInt32);
static OSStatus Auralis_GetZeroTimeStamp(AudioServerPlugInDriverRef,
                                         AudioObjectID,
                                         UInt32,
                                         Float64*,
                                         UInt64*,
                                         UInt64*);
static OSStatus Auralis_WillDoIOOperation(AudioServerPlugInDriverRef,
                                          AudioObjectID,
                                          UInt32,
                                          UInt32,
                                          Boolean*,
                                          Boolean*);
static OSStatus Auralis_BeginIOOperation(
    AudioServerPlugInDriverRef, AudioObjectID, UInt32, UInt32, UInt32,
    const AudioServerPlugInIOCycleInfo*);
static OSStatus Auralis_DoIOOperation(
    AudioServerPlugInDriverRef, AudioObjectID, AudioObjectID, UInt32, UInt32,
    UInt32, const AudioServerPlugInIOCycleInfo*, void*, void*);
static OSStatus Auralis_EndIOOperation(
    AudioServerPlugInDriverRef, AudioObjectID, UInt32, UInt32, UInt32,
    const AudioServerPlugInIOCycleInfo*);

static AudioServerPlugInDriverInterface gInterface = {
    NULL,
    Auralis_QueryInterface,
    Auralis_AddRef,
    Auralis_Release,
    Auralis_Initialize,
    Auralis_CreateDevice,
    Auralis_DestroyDevice,
    Auralis_AddDeviceClient,
    Auralis_RemoveDeviceClient,
    Auralis_PerformDeviceConfigurationChange,
    Auralis_AbortDeviceConfigurationChange,
    Auralis_HasProperty,
    Auralis_IsPropertySettable,
    Auralis_GetPropertyDataSize,
    Auralis_GetPropertyData,
    Auralis_SetPropertyData,
    Auralis_StartIO,
    Auralis_StopIO,
    Auralis_GetZeroTimeStamp,
    Auralis_WillDoIOOperation,
    Auralis_BeginIOOperation,
    Auralis_DoIOOperation,
    Auralis_EndIOOperation
};
static AudioServerPlugInDriverInterface* gInterfacePointer = &gInterface;
static AudioServerPlugInDriverRef gDriver = &gInterfacePointer;

static pthread_mutex_t gStateMutex = PTHREAD_MUTEX_INITIALIZER;
static _Atomic(uint32_t) gRefCount = 0;
static AudioServerPlugInHostRef gHost = NULL;
/*
 * There deliberately is no default ring name.  A fixed POSIX shared-memory
 * name turns a virtual microphone into a cross-process injection endpoint.
 * The app must set the writable 'Ashm' property to a fresh capability name
 * before starting the device.
 */
static char gSharedMemoryName[AURALIS_SHM_MAX] = "";
static AuralisControllerIdentity gController = {0, (uid_t)-1, 0, 0};
static gid_t gCoreAudioGID = (gid_t)-1;
static _Atomic(uint64_t) gRunningClients = 0;
static _Atomic(bool) gStreamActive = true;
static _Atomic(AuralisRingMapping*) gRing = NULL;
/* Opened and fully validated by the authorized controller's Ashm setter. */
static AuralisRingMapping* gPreparedRing = NULL;
static AuralisClientState* gClients = NULL;
static _Atomic(AuralisClientSnapshot*) gClientSnapshot = NULL;
/*
 * DoIOOperation enters one of two read-side epochs before dereferencing either
 * a client snapshot or gRing. Control-plane callbacks publish new state, flip
 * the epoch, and wait only for readers of the old epoch. Thus the real-time
 * path remains lock-free and allocation-free while removed clients and ring
 * mappings can still be reclaimed deterministically.
 */
static _Atomic(uint32_t) gIOEpoch = 0;
static _Atomic(uint64_t) gIOReaders[2] = {0, 0};
static _Atomic(uint64_t) gAnchorHostTime = 0;
static _Atomic(uint64_t) gLastZeroPeriod = 0;
static double gHostTicksPerFrame = 0.0;

static bool Auralis_IsDriver(AudioServerPlugInDriverRef driver)
{
    return driver == gDriver;
}

static bool Auralis_ResolveCoreAudioGroup(gid_t* output)
{
    if (output == NULL) {
        return false;
    }
    struct group group;
    struct group* result = NULL;
    char buffer[4096];
    const int status =
        getgrnam_r("_coreaudiod", &group, buffer, sizeof(buffer), &result);
    if (status != 0 || result == NULL || result->gr_name == NULL ||
        strcmp(result->gr_name, "_coreaudiod") != 0) {
        return false;
    }
    *output = result->gr_gid;
    return true;
}

static bool Auralis_ReadProcessIdentity(
    pid_t pid,
    AuralisControllerIdentity* output)
{
    if (pid <= 0 || output == NULL) {
        return false;
    }
    if (kill(pid, 0) != 0 && errno != EPERM) {
        return false;
    }

    struct proc_bsdinfo information;
    memset(&information, 0, sizeof(information));
    const int bytes = proc_pidinfo(
        pid, PROC_PIDTBSDINFO, 0, &information, (int)sizeof(information));
    if (bytes != (int)sizeof(information)) {
        /*
         * The macOS 27 isolated Audio Driver Service can be denied
         * proc_pidinfo for an unrelated GUI process. The setter subsequently
         * binds this PID to the owner UID of the helper-created capability.
         */
        output->pid = pid;
        output->uid = (uid_t)-1;
        output->startSeconds = 0;
        output->startMicroseconds = 0;
        return true;
    }
    if (
        information.pbi_pid != (uint32_t)pid ||
        information.pbi_status == SZOMB ||
        information.pbi_uid == 0 ||
        information.pbi_uid != information.pbi_ruid) {
        return false;
    }
    output->pid = pid;
    output->uid = information.pbi_uid;
    output->startSeconds = information.pbi_start_tvsec;
    output->startMicroseconds = information.pbi_start_tvusec;
    return true;
}

static bool Auralis_ControllerIdentityEqual(
    const AuralisControllerIdentity* left,
    const AuralisControllerIdentity* right)
{
    return left != NULL && right != NULL &&
           left->pid == right->pid &&
           left->uid == right->uid &&
           left->startSeconds == right->startSeconds &&
           left->startMicroseconds == right->startMicroseconds;
}

static bool Auralis_ValidateControllerProcess(
    pid_t pid,
    AuralisControllerIdentity* output)
{
    AuralisControllerIdentity before;
    AuralisControllerIdentity after;
    /*
     * The setgid creator already validates the controller's signature (and
     * Team ID in distribution builds). The isolated Core Audio Driver Service
     * cannot reliably ask Security.framework to inspect an unrelated GUI
     * process on macOS 27. Bind authorization here to the helper-created
     * capability instead: matching user ownership, the private _coreaudiod
     * group, mode 0660, exact ABI/size, and a 96-bit random name. An ordinary
     * user process cannot manufacture that ownership contract.
     */
    if (!Auralis_ReadProcessIdentity(pid, &before) ||
        !Auralis_ReadProcessIdentity(pid, &after) ||
        !Auralis_ControllerIdentityEqual(&before, &after)) {
        return false;
    }
    *output = after;
    return true;
}

static bool Auralis_ControllerIsAliveLocked(void)
{
    AuralisControllerIdentity current;
    if (gController.pid <= 0 ||
        !Auralis_ReadProcessIdentity(gController.pid, &current)) {
        return false;
    }
    if (current.uid == (uid_t)-1) {
        current.uid = gController.uid;
    }
    return Auralis_ControllerIdentityEqual(&gController, &current);
}

static AudioStreamBasicDescription Auralis_StreamFormat(void)
{
    AudioStreamBasicDescription format;
    memset(&format, 0, sizeof(format));
    format.mSampleRate = AURALIS_SAMPLE_RATE;
    format.mFormatID = kAudioFormatLinearPCM;
    format.mFormatFlags =
        kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian |
        kAudioFormatFlagIsPacked;
    format.mBytesPerPacket = sizeof(float);
    format.mFramesPerPacket = 1;
    format.mBytesPerFrame = sizeof(float);
    format.mChannelsPerFrame = 1;
    format.mBitsPerChannel = 32;
    return format;
}

static bool Auralis_FormatIsExact(
    const AudioStreamBasicDescription* format)
{
    if (format == NULL) {
        return false;
    }
    const AudioStreamBasicDescription expected = Auralis_StreamFormat();
    return format->mSampleRate == expected.mSampleRate &&
           format->mFormatID == expected.mFormatID &&
           format->mFormatFlags == expected.mFormatFlags &&
           format->mBytesPerPacket == expected.mBytesPerPacket &&
           format->mFramesPerPacket == expected.mFramesPerPacket &&
           format->mBytesPerFrame == expected.mBytesPerFrame &&
           format->mChannelsPerFrame == expected.mChannelsPerFrame &&
           format->mBitsPerChannel == expected.mBitsPerChannel;
}

static OSStatus Auralis_WriteScalar(void* output,
                                    UInt32 outputCapacity,
                                    UInt32* outputSize,
                                    const void* value,
                                    UInt32 valueSize)
{
    if (output == NULL || outputSize == NULL) {
        return kAudioHardwareIllegalOperationError;
    }
    if (outputCapacity < valueSize) {
        return kAudioHardwareBadPropertySizeError;
    }
    memcpy(output, value, valueSize);
    *outputSize = valueSize;
    return noErr;
}

static UInt32 Auralis_ListCount(UInt32 outputCapacity, UInt32 maximum)
{
    const UInt32 requested = outputCapacity / (UInt32)sizeof(AudioObjectID);
    return requested < maximum ? requested : maximum;
}

static bool Auralis_ValidSharedMemoryName(CFStringRef name,
                                          char output[AURALIS_SHM_MAX])
{
    if (name == NULL || CFGetTypeID(name) != CFStringGetTypeID() ||
        !CFStringGetCString(name, output, AURALIS_SHM_MAX,
                            kCFStringEncodingUTF8)) {
        return false;
    }
    const size_t length = strlen(output);
    const size_t prefixLength = strlen(AURALIS_SHM_PREFIX);
    if (length != prefixLength + AURALIS_SHM_TOKEN_HEX ||
        length >= AURALIS_SHM_MAX ||
        strncmp(output, AURALIS_SHM_PREFIX, prefixLength) != 0) {
        return false;
    }
    for (size_t index = prefixLength; index < length; ++index) {
        const unsigned char character = (unsigned char)output[index];
        const bool allowed = (character >= '0' && character <= '9') ||
                             (character >= 'a' && character <= 'f');
        if (!allowed) {
            return false;
        }
    }
    return true;
}

static bool Auralis_AllocationSizeForLogicalBytes(size_t logicalBytes,
                                                  size_t* output)
{
    if (output == NULL) {
        return false;
    }
    const long pageSizeValue = sysconf(_SC_PAGESIZE);
    if (pageSizeValue <= 0) {
        return false;
    }
    const size_t pageSize = (size_t)pageSizeValue;
    if (logicalBytes > SIZE_MAX - (pageSize - 1u)) {
        return false;
    }
    *output = ((logicalBytes + pageSize - 1u) / pageSize) * pageSize;
    return true;
}

static AuralisRingMapping* Auralis_OpenRing(const char* name,
                                            uid_t expectedUID,
                                            gid_t expectedGID)
{
    const int fd = shm_open(name, O_RDWR, 0);
    if (fd < 0) {
        return NULL;
    }
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);

    struct stat status;
    size_t minimumAllocation = 0;
    size_t maximumAllocation = 0;
    const size_t minimumLogical =
        sizeof(AuralisRingHeader) +
        (size_t)AURALIS_SHM_CAPACITY_MIN * sizeof(float);
    const size_t maximumLogical =
        sizeof(AuralisRingHeader) +
        (size_t)AURALIS_SHM_CAPACITY_MAX * sizeof(float);
    if (fstat(fd, &status) != 0 ||
        !Auralis_AllocationSizeForLogicalBytes(
            minimumLogical, &minimumAllocation) ||
        !Auralis_AllocationSizeForLogicalBytes(
            maximumLogical, &maximumAllocation) ||
        status.st_uid == 0 ||
        (expectedUID != (uid_t)-1 && status.st_uid != expectedUID) ||
        status.st_gid != expectedGID ||
        (status.st_mode & 07777) != 0660 ||
        status.st_size < 0 ||
        (size_t)status.st_size < minimumAllocation ||
        (size_t)status.st_size > maximumAllocation) {
        close(fd);
        return NULL;
    }
    const size_t allocationByteCount = (size_t)status.st_size;
    void* bytes =
        mmap(NULL, allocationByteCount, PROT_READ | PROT_WRITE, MAP_SHARED,
             fd, 0);
    if (bytes == MAP_FAILED) {
        close(fd);
        return NULL;
    }

    AuralisRingHeader* header = (AuralisRingHeader*)bytes;
    size_t expectedAllocation = 0;
    const bool capacityIsValid =
        header->capacityFrames >= AURALIS_SHM_CAPACITY_MIN &&
        header->capacityFrames <= AURALIS_SHM_CAPACITY_MAX;
    const size_t logicalByteCount =
        capacityIsValid
        ? sizeof(AuralisRingHeader) +
              (size_t)header->capacityFrames * sizeof(float)
        : 0;
    const bool valid =
        capacityIsValid &&
        Auralis_AllocationSizeForLogicalBytes(
            logicalByteCount, &expectedAllocation) &&
        expectedAllocation == allocationByteCount &&
        header->magic == AURALIS_SHM_MAGIC &&
        header->version == AURALIS_SHM_VERSION &&
        header->sampleRate == (uint32_t)AURALIS_SAMPLE_RATE &&
        header->channels == 1;
    bool reservedIsZero = true;
    for (size_t index = 0;
         index < sizeof(header->reserved) / sizeof(header->reserved[0]);
         ++index) {
        if (header->reserved[index] != 0) {
            reservedIsZero = false;
            break;
        }
    }
    if (!valid || !reservedIsZero) {
        munmap(bytes, allocationByteCount);
        close(fd);
        return NULL;
    }

    AuralisRingMapping* mapping =
        (AuralisRingMapping*)calloc(1, sizeof(AuralisRingMapping));
    if (mapping == NULL) {
        munmap(bytes, allocationByteCount);
        close(fd);
        return NULL;
    }
    mapping->fd = fd;
    mapping->bytes = bytes;
    mapping->byteCount = allocationByteCount;
    mapping->header = header;
    mapping->samples =
        (float*)((unsigned char*)bytes + sizeof(AuralisRingHeader));
    mapping->capacity = header->capacityFrames;
    mapping->ownerUID = status.st_uid;
    return mapping;
}

static void Auralis_CloseRing(AuralisRingMapping* mapping)
{
    if (mapping == NULL) {
        return;
    }
    if (mapping->bytes != MAP_FAILED) {
        munmap(mapping->bytes, mapping->byteCount);
    }
    if (mapping->fd >= 0) {
        close(mapping->fd);
    }
    free(mapping);
}

static uint32_t Auralis_EnterIOReadSection(void)
{
    for (;;) {
        const uint32_t epoch =
            atomic_load_explicit(&gIOEpoch, memory_order_acquire) & 1u;
        atomic_fetch_add_explicit(&gIOReaders[epoch], 1,
                                  memory_order_acq_rel);
        if ((atomic_load_explicit(&gIOEpoch, memory_order_acquire) & 1u) ==
            epoch) {
            return epoch;
        }
        atomic_fetch_sub_explicit(&gIOReaders[epoch], 1,
                                  memory_order_release);
    }
}

static void Auralis_ExitIOReadSection(uint32_t epoch)
{
    atomic_fetch_sub_explicit(&gIOReaders[epoch & 1u], 1,
                              memory_order_release);
}

/* gStateMutex serializes every writer that advances the read-side epoch. */
static void Auralis_SynchronizeIOReadersLocked(void)
{
    const uint32_t oldEpoch =
        atomic_fetch_xor_explicit(&gIOEpoch, 1u, memory_order_acq_rel) & 1u;
    while (atomic_load_explicit(&gIOReaders[oldEpoch],
                                memory_order_acquire) != 0) {
        (void)sched_yield();
    }
}

static AuralisClientState* Auralis_FindClientLocked(UInt32 clientID)
{
    for (AuralisClientState* client = gClients;
         client != NULL;
         client = client->next) {
        if (client->clientID == clientID) {
            return client;
        }
    }
    return NULL;
}

static int Auralis_CompareClientPointers(const void* left, const void* right)
{
    const AuralisClientState* const leftClient =
        *(AuralisClientState* const*)left;
    const AuralisClientState* const rightClient =
        *(AuralisClientState* const*)right;
    if (leftClient->clientID < rightClient->clientID) {
        return -1;
    }
    if (leftClient->clientID > rightClient->clientID) {
        return 1;
    }
    return 0;
}

static AuralisClientSnapshot* Auralis_CreateClientSnapshotLocked(
    const AuralisClientState* excluded)
{
    size_t count = 0;
    for (AuralisClientState* client = gClients;
         client != NULL;
         client = client->next) {
        if (client != excluded) {
            ++count;
        }
    }
    if (count > (SIZE_MAX - sizeof(AuralisClientSnapshot)) /
                    sizeof(AuralisClientState*)) {
        return NULL;
    }

    const size_t byteCount =
        sizeof(AuralisClientSnapshot) +
        count * sizeof(AuralisClientState*);
    AuralisClientSnapshot* snapshot =
        (AuralisClientSnapshot*)calloc(1, byteCount);
    if (snapshot == NULL) {
        return NULL;
    }
    snapshot->count = count;
    size_t index = 0;
    for (AuralisClientState* client = gClients;
         client != NULL;
         client = client->next) {
        if (client != excluded) {
            snapshot->states[index++] = client;
        }
    }
    if (count > 1) {
        qsort(snapshot->states, count, sizeof(AuralisClientState*),
              Auralis_CompareClientPointers);
    }
    return snapshot;
}

static AuralisClientState* Auralis_FindClientInSnapshot(
    const AuralisClientSnapshot* snapshot,
    UInt32 clientID)
{
    if (snapshot == NULL) {
        return NULL;
    }
    size_t lower = 0;
    size_t upper = snapshot->count;
    while (lower < upper) {
        const size_t middle = lower + (upper - lower) / 2;
        AuralisClientState* client = snapshot->states[middle];
        if (client->clientID < clientID) {
            lower = middle + 1;
        } else if (client->clientID > clientID) {
            upper = middle;
        } else {
            return client;
        }
    }
    return NULL;
}

static void Auralis_PublishClientSnapshotLocked(
    AuralisClientSnapshot* replacement)
{
    AuralisClientSnapshot* previous =
        atomic_exchange_explicit(&gClientSnapshot, replacement,
                                 memory_order_acq_rel);
    Auralis_SynchronizeIOReadersLocked();
    free(previous);
}

static float Auralis_LoadLastSample(
    const AuralisClientState* client)
{
    if (client == NULL) {
        return 0.0f;
    }
    const uint32_t bits =
        atomic_load_explicit(&client->lastSampleBits, memory_order_relaxed);
    float value;
    memcpy(&value, &bits, sizeof(value));
    return value;
}

static void Auralis_StoreLastSample(AuralisClientState* client, float value)
{
    if (client == NULL) {
        return;
    }
    uint32_t bits;
    memcpy(&bits, &value, sizeof(bits));
    atomic_store_explicit(&client->lastSampleBits, bits, memory_order_relaxed);
}

static void Auralis_FadeToSilence(float* output,
                                  UInt32 begin,
                                  UInt32 frameCount,
                                  float startingSample)
{
    const UInt32 missing = frameCount - begin;
    const UInt32 fade = missing < AURALIS_FADE_FRAMES
        ? missing
        : AURALIS_FADE_FRAMES;
    for (UInt32 index = 0; index < fade; ++index) {
        const float gain = 1.0f - ((float)(index + 1) / (float)fade);
        output[begin + index] = startingSample * gain;
    }
    if (missing > fade) {
        memset(output + begin + fade, 0,
               (size_t)(missing - fade) * sizeof(float));
    }
}

static void Auralis_AdvanceProducerReadFrame(AuralisRingHeader* header,
                                             uint64_t readFrame)
{
    uint64_t observed =
        atomic_load_explicit(&header->readFrame, memory_order_relaxed);
    while (observed < readFrame &&
           !atomic_compare_exchange_weak_explicit(
               &header->readFrame, &observed, readFrame,
               memory_order_release, memory_order_relaxed)) {
    }
}

static UInt32 Auralis_ReadRing(AuralisRingMapping* mapping,
                               AuralisClientState* client,
                               float* output,
                               UInt32 frames)
{
    if (mapping == NULL || client == NULL || output == NULL || frames == 0) {
        return 0;
    }
    AuralisRingHeader* header = mapping->header;
    uint64_t read =
        atomic_load_explicit(&client->readFrame, memory_order_relaxed);
    const uint64_t write =
        atomic_load_explicit(&header->writeFrame, memory_order_acquire);
    bool overrun = false;
    if (read > write) {
        read = write;
        overrun = true;
    }
    uint64_t available = write - read;
    if (available > mapping->capacity) {
        read = write - mapping->capacity;
        available = mapping->capacity;
        overrun = true;
    }
    const UInt32 accepted = available < frames ? (UInt32)available : frames;
    for (UInt32 index = 0; index < accepted; ++index) {
        output[index] =
            mapping->samples[(read + index) % mapping->capacity];
    }
    atomic_store_explicit(&client->readFrame, read + accepted,
                          memory_order_release);
    if (accepted > 0) {
        Auralis_AdvanceProducerReadFrame(header, read + accepted);
    }
    if (overrun || accepted != frames) {
        atomic_fetch_add_explicit(&header->xruns, 1, memory_order_relaxed);
    }
    return accepted;
}

static void Auralis_Notify(AudioObjectID objectID,
                           const AudioObjectPropertyAddress* address)
{
    AudioServerPlugInHostRef host = gHost;
    if (host != NULL && host->PropertiesChanged != NULL && address != NULL) {
        (void)host->PropertiesChanged(host, objectID, 1, address);
    }
}

static void Auralis_NotifyRunningChanged(void)
{
    const AudioObjectPropertyAddress runningAddress = {
        kAudioDevicePropertyDeviceIsRunning,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    Auralis_Notify(kAuralisObjectDevice, &runningAddress);
}

static void Auralis_ClearControllerLocked(void)
{
    gController = (AuralisControllerIdentity){0, (uid_t)-1, 0, 0};
    memset(gSharedMemoryName, 0, sizeof(gSharedMemoryName));
}

/*
 * The caller has already removed mapping from gRing and completed an RCU
 * grace period, so no real-time callback can still dereference it.
 */
static void Auralis_FinalizeIdleRingLocked(AuralisRingMapping* mapping)
{
    if (Auralis_ControllerIsAliveLocked()) {
        if (mapping != NULL) {
            if (gPreparedRing != mapping) {
                Auralis_CloseRing(gPreparedRing);
            }
            gPreparedRing = mapping;
        }
        return;
    }

    if (gPreparedRing != mapping) {
        Auralis_CloseRing(gPreparedRing);
    }
    Auralis_CloseRing(mapping);
    gPreparedRing = NULL;
    Auralis_ClearControllerLocked();
}

static bool Auralis_DeactivateClientLocked(
    AuralisClientState* client,
    uint64_t* remainingClients,
    AuralisRingMapping** detachedRing)
{
    if (client == NULL || remainingClients == NULL || detachedRing == NULL ||
        !atomic_load_explicit(&client->started, memory_order_acquire)) {
        return false;
    }
    const uint64_t clients =
        atomic_load_explicit(&gRunningClients, memory_order_relaxed);
    if (clients == 0) {
        return false;
    }

    atomic_store_explicit(&client->started, false, memory_order_release);
    *remainingClients = clients - 1;
    atomic_store_explicit(&gRunningClients, *remainingClients,
                          memory_order_release);
    *detachedRing = NULL;
    if (*remainingClients == 0) {
        *detachedRing =
            atomic_exchange_explicit(&gRing, NULL, memory_order_acq_rel);
    }
    return true;
}

__attribute__((visibility("default")))
void* AuralisVirtualMicrophone_Create(CFAllocatorRef allocator,
                                      CFUUIDRef requestedTypeUUID)
{
    (void)allocator;
    if (requestedTypeUUID != NULL &&
        CFEqual(requestedTypeUUID, kAudioServerPlugInTypeUUID)) {
        return gDriver;
    }
    return NULL;
}

static HRESULT Auralis_QueryInterface(void* driver,
                                      REFIID uuid,
                                      LPVOID* output)
{
    if (driver != gDriver) {
        return kAudioHardwareBadObjectError;
    }
    if (output == NULL) {
        return kAudioHardwareIllegalOperationError;
    }
    *output = NULL;
    CFUUIDRef requested = CFUUIDCreateFromUUIDBytes(NULL, uuid);
    if (requested == NULL) {
        return kAudioHardwareIllegalOperationError;
    }
    const bool supported =
        CFEqual(requested, IUnknownUUID) ||
        CFEqual(requested, kAudioServerPlugInDriverInterfaceUUID);
    CFRelease(requested);
    if (!supported) {
        return E_NOINTERFACE;
    }
    (void)Auralis_AddRef(driver);
    *output = gDriver;
    return S_OK;
}

static ULONG Auralis_AddRef(void* driver)
{
    if (driver != gDriver) {
        return 0;
    }
    uint32_t previous =
        atomic_load_explicit(&gRefCount, memory_order_relaxed);
    while (previous != UINT32_MAX &&
           !atomic_compare_exchange_weak_explicit(
               &gRefCount, &previous, previous + 1, memory_order_relaxed,
               memory_order_relaxed)) {
    }
    return previous == UINT32_MAX ? UINT32_MAX : previous + 1;
}

static ULONG Auralis_Release(void* driver)
{
    if (driver != gDriver) {
        return 0;
    }
    uint32_t previous =
        atomic_load_explicit(&gRefCount, memory_order_relaxed);
    while (previous != 0 &&
           !atomic_compare_exchange_weak_explicit(
               &gRefCount, &previous, previous - 1, memory_order_relaxed,
               memory_order_relaxed)) {
    }
    return previous == 0 ? 0 : previous - 1;
}

static OSStatus Auralis_Initialize(AudioServerPlugInDriverRef driver,
                                   AudioServerPlugInHostRef host)
{
    if (!Auralis_IsDriver(driver)) {
        return kAudioHardwareBadObjectError;
    }
    gid_t coreAudioGID = (gid_t)-1;
    if (!Auralis_ResolveCoreAudioGroup(&coreAudioGID)) {
        return kAudioHardwareUnspecifiedError;
    }
    pthread_mutex_lock(&gStateMutex);
    gHost = host;
    gCoreAudioGID = coreAudioGID;
    mach_timebase_info_data_t timebase;
    if (mach_timebase_info(&timebase) == KERN_SUCCESS &&
        timebase.numer != 0 && timebase.denom != 0) {
        const double ticksPerSecond =
            1000000000.0 * (double)timebase.denom / (double)timebase.numer;
        gHostTicksPerFrame = ticksPerSecond / AURALIS_SAMPLE_RATE;
    } else {
        gHostTicksPerFrame = 1.0;
    }
    pthread_mutex_unlock(&gStateMutex);
    return noErr;
}

static OSStatus Auralis_CreateDevice(
    AudioServerPlugInDriverRef driver,
    CFDictionaryRef description,
    const AudioServerPlugInClientInfo* client,
    AudioObjectID* output)
{
    (void)description;
    (void)client;
    (void)output;
    return Auralis_IsDriver(driver)
        ? kAudioHardwareUnsupportedOperationError
        : kAudioHardwareBadObjectError;
}

static OSStatus Auralis_DestroyDevice(AudioServerPlugInDriverRef driver,
                                      AudioObjectID objectID)
{
    (void)objectID;
    return Auralis_IsDriver(driver)
        ? kAudioHardwareUnsupportedOperationError
        : kAudioHardwareBadObjectError;
}

static OSStatus Auralis_AddDeviceClient(
    AudioServerPlugInDriverRef driver,
    AudioObjectID objectID,
    const AudioServerPlugInClientInfo* client)
{
    if (!Auralis_IsDriver(driver) || objectID != kAuralisObjectDevice) {
        return kAudioHardwareBadObjectError;
    }
    if (client == NULL) {
        return kAudioHardwareIllegalOperationError;
    }

    AuralisClientState* state =
        (AuralisClientState*)calloc(1, sizeof(AuralisClientState));
    if (state == NULL) {
        return kAudioHardwareUnspecifiedError;
    }
    state->clientID = client->mClientID;
    atomic_init(&state->started, false);
    atomic_init(&state->readFrame, 0);
    atomic_init(&state->lastSampleBits, 0);

    pthread_mutex_lock(&gStateMutex);
    if (Auralis_FindClientLocked(client->mClientID) != NULL) {
        pthread_mutex_unlock(&gStateMutex);
        free(state);
        return kAudioHardwareIllegalOperationError;
    }
    state->next = gClients;
    gClients = state;
    AuralisClientSnapshot* snapshot =
        Auralis_CreateClientSnapshotLocked(NULL);
    if (snapshot == NULL) {
        gClients = state->next;
        pthread_mutex_unlock(&gStateMutex);
        free(state);
        return kAudioHardwareUnspecifiedError;
    }
    Auralis_PublishClientSnapshotLocked(snapshot);
    pthread_mutex_unlock(&gStateMutex);
    return noErr;
}

static OSStatus Auralis_RemoveDeviceClient(
    AudioServerPlugInDriverRef driver,
    AudioObjectID objectID,
    const AudioServerPlugInClientInfo* client)
{
    if (!Auralis_IsDriver(driver) || objectID != kAuralisObjectDevice) {
        return kAudioHardwareBadObjectError;
    }
    if (client == NULL) {
        return kAudioHardwareIllegalOperationError;
    }

    pthread_mutex_lock(&gStateMutex);
    AuralisClientState* state =
        Auralis_FindClientLocked(client->mClientID);
    if (state == NULL) {
        pthread_mutex_unlock(&gStateMutex);
        return kAudioHardwareIllegalOperationError;
    }
    const bool wasStarted =
        atomic_load_explicit(&state->started, memory_order_acquire);
    if (wasStarted &&
        atomic_load_explicit(&gRunningClients, memory_order_relaxed) == 0) {
        pthread_mutex_unlock(&gStateMutex);
        return kAudioHardwareUnspecifiedError;
    }

    AuralisClientSnapshot* snapshot =
        Auralis_CreateClientSnapshotLocked(state);
    if (snapshot == NULL) {
        pthread_mutex_unlock(&gStateMutex);
        return kAudioHardwareUnspecifiedError;
    }

    uint64_t remaining = 0;
    AuralisRingMapping* detached = NULL;
    if (wasStarted &&
        !Auralis_DeactivateClientLocked(state, &remaining, &detached)) {
        pthread_mutex_unlock(&gStateMutex);
        free(snapshot);
        return kAudioHardwareUnspecifiedError;
    }

    AuralisClientState** link = &gClients;
    while (*link != NULL && *link != state) {
        link = &(*link)->next;
    }
    if (*link != state) {
        pthread_mutex_unlock(&gStateMutex);
        free(snapshot);
        return kAudioHardwareUnspecifiedError;
    }
    *link = state->next;

    Auralis_PublishClientSnapshotLocked(snapshot);
    if (wasStarted && remaining == 0) {
        Auralis_FinalizeIdleRingLocked(detached);
    }
    pthread_mutex_unlock(&gStateMutex);
    free(state);

    if (wasStarted && remaining == 0) {
        Auralis_NotifyRunningChanged();
    }
    return noErr;
}

static OSStatus Auralis_PerformDeviceConfigurationChange(
    AudioServerPlugInDriverRef driver,
    AudioObjectID objectID,
    UInt64 action,
    void* info)
{
    (void)action;
    (void)info;
    if (!Auralis_IsDriver(driver) || objectID != kAuralisObjectDevice) {
        return kAudioHardwareBadObjectError;
    }
    return noErr;
}

static OSStatus Auralis_AbortDeviceConfigurationChange(
    AudioServerPlugInDriverRef driver,
    AudioObjectID objectID,
    UInt64 action,
    void* info)
{
    return Auralis_PerformDeviceConfigurationChange(driver, objectID, action,
                                                     info);
}

static Boolean Auralis_PlugInHas(
    const AudioObjectPropertyAddress* address)
{
    switch (address->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyManufacturer:
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyBoxList:
        case kAudioPlugInPropertyTranslateUIDToBox:
        case kAudioPlugInPropertyDeviceList:
        case kAudioPlugInPropertyTranslateUIDToDevice:
        case kAudioPlugInPropertyResourceBundle:
        case kAudioObjectPropertyCustomPropertyInfoList:
        case kAuralisPropertySharedMemoryName:
            return true;
        default:
            return false;
    }
}

static Boolean Auralis_DeviceHas(
    const AudioObjectPropertyAddress* address)
{
    switch (address->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyName:
        case kAudioObjectPropertyManufacturer:
        case kAudioObjectPropertyOwnedObjects:
        case kAudioDevicePropertyDeviceUID:
        case kAudioDevicePropertyModelUID:
        case kAudioDevicePropertyTransportType:
        case kAudioDevicePropertyRelatedDevices:
        case kAudioDevicePropertyClockDomain:
        case kAudioDevicePropertyDeviceIsAlive:
        case kAudioDevicePropertyDeviceIsRunning:
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
        case kAudioDevicePropertyLatency:
        case kAudioDevicePropertyStreams:
        case kAudioObjectPropertyControlList:
        case kAudioDevicePropertySafetyOffset:
        case kAudioDevicePropertyNominalSampleRate:
        case kAudioDevicePropertyAvailableNominalSampleRates:
        case kAudioDevicePropertyIsHidden:
        case kAudioDevicePropertyPreferredChannelLayout:
        case kAudioDevicePropertyZeroTimeStampPeriod:
        case kAudioDevicePropertyBufferFrameSize:
        case kAudioDevicePropertyBufferFrameSizeRange:
        case kAudioDevicePropertyClockAlgorithm:
        case kAudioDevicePropertyClockIsStable:
        case kAudioObjectPropertyCustomPropertyInfoList:
        case kAuralisPropertySharedMemoryName:
            return true;
        default:
            return false;
    }
}

static Boolean Auralis_StreamHas(
    const AudioObjectPropertyAddress* address)
{
    switch (address->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyName:
        case kAudioObjectPropertyOwnedObjects:
        case kAudioStreamPropertyIsActive:
        case kAudioStreamPropertyDirection:
        case kAudioStreamPropertyTerminalType:
        case kAudioStreamPropertyStartingChannel:
        case kAudioStreamPropertyLatency:
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyPhysicalFormat:
        case kAudioStreamPropertyAvailablePhysicalFormats:
            return true;
        default:
            return false;
    }
}

static Boolean Auralis_HasProperty(
    AudioServerPlugInDriverRef driver,
    AudioObjectID objectID,
    pid_t clientPID,
    const AudioObjectPropertyAddress* address)
{
    (void)clientPID;
    if (!Auralis_IsDriver(driver) || address == NULL) {
        return false;
    }
    switch (objectID) {
        case kAudioObjectPlugInObject:
            return Auralis_PlugInHas(address);
        case kAuralisObjectDevice:
            return Auralis_DeviceHas(address);
        case kAuralisObjectInputStream:
            return Auralis_StreamHas(address);
        default:
            return false;
    }
}

static OSStatus Auralis_IsPropertySettable(
    AudioServerPlugInDriverRef driver,
    AudioObjectID objectID,
    pid_t clientPID,
    const AudioObjectPropertyAddress* address,
    Boolean* output)
{
    (void)clientPID;
    if (!Auralis_IsDriver(driver)) {
        return kAudioHardwareBadObjectError;
    }
    if (address == NULL || output == NULL) {
        return kAudioHardwareIllegalOperationError;
    }
    if (!Auralis_HasProperty(driver, objectID, clientPID, address)) {
        return kAudioHardwareUnknownPropertyError;
    }
    *output =
        ((objectID == kAudioObjectPlugInObject ||
          objectID == kAuralisObjectDevice) &&
         address->mSelector == kAuralisPropertySharedMemoryName) ||
        (objectID == kAuralisObjectInputStream &&
         (address->mSelector == kAudioStreamPropertyIsActive ||
          address->mSelector == kAudioStreamPropertyVirtualFormat ||
          address->mSelector == kAudioStreamPropertyPhysicalFormat));
    return noErr;
}

static UInt32 Auralis_ChannelLayoutSize(void)
{
    return (UInt32)(offsetof(AudioChannelLayout, mChannelDescriptions) +
                    sizeof(AudioChannelDescription));
}

static OSStatus Auralis_PlugInPropertySize(
    const AudioObjectPropertyAddress* address,
    UInt32* outputSize)
{
    switch (address->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
            *outputSize = sizeof(AudioClassID);
            return noErr;
        case kAudioObjectPropertyOwner:
        case kAudioPlugInPropertyTranslateUIDToBox:
        case kAudioPlugInPropertyTranslateUIDToDevice:
            *outputSize = sizeof(AudioObjectID);
            return noErr;
        case kAudioObjectPropertyManufacturer:
        case kAudioPlugInPropertyResourceBundle:
        case kAuralisPropertySharedMemoryName:
            *outputSize = sizeof(CFStringRef);
            return noErr;
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyDeviceList:
            *outputSize = sizeof(AudioObjectID);
            return noErr;
        case kAudioPlugInPropertyBoxList:
            *outputSize = 0;
            return noErr;
        case kAudioObjectPropertyCustomPropertyInfoList:
            *outputSize = sizeof(AudioServerPlugInCustomPropertyInfo);
            return noErr;
        default:
            return kAudioHardwareUnknownPropertyError;
    }
}

static OSStatus Auralis_DevicePropertySize(
    const AudioObjectPropertyAddress* address,
    UInt32* outputSize)
{
    switch (address->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
            *outputSize = sizeof(AudioClassID);
            return noErr;
        case kAudioObjectPropertyOwner:
        case kAudioDevicePropertyTransportType:
        case kAudioDevicePropertyClockDomain:
        case kAudioDevicePropertyDeviceIsAlive:
        case kAudioDevicePropertyDeviceIsRunning:
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
        case kAudioDevicePropertyLatency:
        case kAudioDevicePropertySafetyOffset:
        case kAudioDevicePropertyIsHidden:
        case kAudioDevicePropertyZeroTimeStampPeriod:
        case kAudioDevicePropertyBufferFrameSize:
        case kAudioDevicePropertyClockAlgorithm:
        case kAudioDevicePropertyClockIsStable:
            *outputSize = sizeof(UInt32);
            return noErr;
        case kAudioObjectPropertyName:
        case kAudioObjectPropertyManufacturer:
        case kAudioDevicePropertyDeviceUID:
        case kAudioDevicePropertyModelUID:
        case kAuralisPropertySharedMemoryName:
            *outputSize = sizeof(CFStringRef);
            return noErr;
        case kAudioObjectPropertyOwnedObjects:
        case kAudioDevicePropertyRelatedDevices:
            *outputSize = sizeof(AudioObjectID);
            return noErr;
        case kAudioDevicePropertyStreams:
            *outputSize =
                address->mScope == kAudioObjectPropertyScopeOutput
                ? 0
                : sizeof(AudioObjectID);
            return noErr;
        case kAudioObjectPropertyControlList:
            *outputSize = 0;
            return noErr;
        case kAudioDevicePropertyNominalSampleRate:
            *outputSize = sizeof(Float64);
            return noErr;
        case kAudioDevicePropertyAvailableNominalSampleRates:
        case kAudioDevicePropertyBufferFrameSizeRange:
            *outputSize = sizeof(AudioValueRange);
            return noErr;
        case kAudioDevicePropertyPreferredChannelLayout:
            *outputSize = Auralis_ChannelLayoutSize();
            return noErr;
        case kAudioObjectPropertyCustomPropertyInfoList:
            *outputSize = sizeof(AudioServerPlugInCustomPropertyInfo);
            return noErr;
        default:
            return kAudioHardwareUnknownPropertyError;
    }
}

static OSStatus Auralis_StreamPropertySize(
    const AudioObjectPropertyAddress* address,
    UInt32* outputSize)
{
    switch (address->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
            *outputSize = sizeof(AudioClassID);
            return noErr;
        case kAudioObjectPropertyOwner:
        case kAudioStreamPropertyIsActive:
        case kAudioStreamPropertyDirection:
        case kAudioStreamPropertyTerminalType:
        case kAudioStreamPropertyStartingChannel:
        case kAudioStreamPropertyLatency:
            *outputSize = sizeof(UInt32);
            return noErr;
        case kAudioObjectPropertyName:
            *outputSize = sizeof(CFStringRef);
            return noErr;
        case kAudioObjectPropertyOwnedObjects:
            *outputSize = 0;
            return noErr;
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat:
            *outputSize = sizeof(AudioStreamBasicDescription);
            return noErr;
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats:
            *outputSize = sizeof(AudioStreamRangedDescription);
            return noErr;
        default:
            return kAudioHardwareUnknownPropertyError;
    }
}

static OSStatus Auralis_GetPropertyDataSize(
    AudioServerPlugInDriverRef driver,
    AudioObjectID objectID,
    pid_t clientPID,
    const AudioObjectPropertyAddress* address,
    UInt32 qualifierSize,
    const void* qualifier,
    UInt32* outputSize)
{
    (void)clientPID;
    (void)qualifierSize;
    (void)qualifier;
    if (!Auralis_IsDriver(driver)) {
        return kAudioHardwareBadObjectError;
    }
    if (address == NULL || outputSize == NULL) {
        return kAudioHardwareIllegalOperationError;
    }
    switch (objectID) {
        case kAudioObjectPlugInObject:
            return Auralis_PlugInPropertySize(address, outputSize);
        case kAuralisObjectDevice:
            return Auralis_DevicePropertySize(address, outputSize);
        case kAuralisObjectInputStream:
            return Auralis_StreamPropertySize(address, outputSize);
        default:
            return kAudioHardwareBadObjectError;
    }
}

static OSStatus Auralis_GetPlugInProperty(
    const AudioObjectPropertyAddress* address,
    UInt32 qualifierSize,
    const void* qualifier,
    UInt32 capacity,
    UInt32* outputSize,
    void* output)
{
    switch (address->mSelector) {
        case kAudioObjectPropertyBaseClass: {
            const AudioClassID value = kAudioObjectClassID;
            return Auralis_WriteScalar(output, capacity, outputSize, &value,
                                       sizeof(value));
        }
        case kAudioObjectPropertyClass: {
            const AudioClassID value = kAudioPlugInClassID;
            return Auralis_WriteScalar(output, capacity, outputSize, &value,
                                       sizeof(value));
        }
        case kAudioObjectPropertyOwner: {
            const AudioObjectID value = kAudioObjectUnknown;
            return Auralis_WriteScalar(output, capacity, outputSize, &value,
                                       sizeof(value));
        }
        case kAudioObjectPropertyManufacturer: {
            CFStringRef value = CFSTR("Stellaria Studio");
            return Auralis_WriteScalar(output, capacity, outputSize, &value,
                                       sizeof(value));
        }
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyDeviceList: {
            const UInt32 count = Auralis_ListCount(capacity, 1);
            if (count > 0) {
                ((AudioObjectID*)output)[0] = kAuralisObjectDevice;
            }
            *outputSize = count * (UInt32)sizeof(AudioObjectID);
            return noErr;
        }
        case kAudioPlugInPropertyBoxList:
            *outputSize = 0;
            return noErr;
        case kAudioPlugInPropertyTranslateUIDToBox: {
            const AudioObjectID value = kAudioObjectUnknown;
            return Auralis_WriteScalar(output, capacity, outputSize, &value,
                                       sizeof(value));
        }
        case kAudioPlugInPropertyTranslateUIDToDevice: {
            if (qualifierSize != sizeof(CFStringRef) || qualifier == NULL) {
                return kAudioHardwareBadPropertySizeError;
            }
            CFStringRef uid = *(const CFStringRef*)qualifier;
            const AudioObjectID value =
                uid != NULL &&
                CFStringCompare(uid, CFSTR(AURALIS_DEVICE_UID), 0) ==
                    kCFCompareEqualTo
                ? kAuralisObjectDevice
                : kAudioObjectUnknown;
            return Auralis_WriteScalar(output, capacity, outputSize, &value,
                                       sizeof(value));
        }
        case kAudioPlugInPropertyResourceBundle: {
            CFStringRef value = CFSTR("");
            return Auralis_WriteScalar(output, capacity, outputSize, &value,
                                       sizeof(value));
        }
        case kAudioObjectPropertyCustomPropertyInfoList: {
            const AudioServerPlugInCustomPropertyInfo value = {
                kAuralisPropertySharedMemoryName,
                kAudioServerPlugInCustomPropertyDataTypeCFString,
                kAudioServerPlugInCustomPropertyDataTypeNone
            };
            return Auralis_WriteScalar(output, capacity, outputSize, &value,
                                       sizeof(value));
        }
        case kAuralisPropertySharedMemoryName: {
            /*
             * Ashm is a write-only capability handoff. Returning even the
             * current controller's value through HAL would make the random
             * name available to every process that can inspect this plug-in.
             */
            return kAudioHardwareUnsupportedOperationError;
        }
        default:
            return kAudioHardwareUnknownPropertyError;
    }
}

static OSStatus Auralis_GetDeviceProperty(
    const AudioObjectPropertyAddress* address,
    UInt32 capacity,
    UInt32* outputSize,
    void* output)
{
    switch (address->mSelector) {
        case kAudioObjectPropertyBaseClass: {
            const AudioClassID value = kAudioObjectClassID;
            return Auralis_WriteScalar(output, capacity, outputSize, &value,
                                       sizeof(value));
        }
        case kAudioObjectPropertyClass: {
            const AudioClassID value = kAudioDeviceClassID;
            return Auralis_WriteScalar(output, capacity, outputSize, &value,
                                       sizeof(value));
        }
        case kAudioObjectPropertyOwner: {
            const AudioObjectID value = kAudioObjectPlugInObject;
            return Auralis_WriteScalar(output, capacity, outputSize, &value,
                                       sizeof(value));
        }
        case kAudioObjectPropertyName: {
            CFStringRef value =
                CFSTR("Stellaria Auralis Virtual Microphone");
            return Auralis_WriteScalar(output, capacity, outputSize, &value,
                                       sizeof(value));
        }
        case kAudioObjectPropertyManufacturer: {
            CFStringRef value = CFSTR("Stellaria Studio");
            return Auralis_WriteScalar(output, capacity, outputSize, &value,
                                       sizeof(value));
        }
        case kAudioObjectPropertyCustomPropertyInfoList: {
            const AudioServerPlugInCustomPropertyInfo value = {
                kAuralisPropertySharedMemoryName,
                kAudioServerPlugInCustomPropertyDataTypeCFString,
                kAudioServerPlugInCustomPropertyDataTypeNone
            };
            return Auralis_WriteScalar(output, capacity, outputSize, &value,
                                       sizeof(value));
        }
        case kAuralisPropertySharedMemoryName:
            /* The random capability name is deliberately write-only. */
            return kAudioHardwareUnsupportedOperationError;
        case kAudioObjectPropertyOwnedObjects:
        case kAudioDevicePropertyStreams: {
            const UInt32 maximum =
                address->mScope == kAudioObjectPropertyScopeOutput ? 0 : 1;
            const UInt32 count = Auralis_ListCount(capacity, maximum);
            if (count > 0) {
                ((AudioObjectID*)output)[0] = kAuralisObjectInputStream;
            }
            *outputSize = count * (UInt32)sizeof(AudioObjectID);
            return noErr;
        }
        case kAudioDevicePropertyDeviceUID: {
            CFStringRef value = CFSTR(AURALIS_DEVICE_UID);
            return Auralis_WriteScalar(output, capacity, outputSize, &value,
                                       sizeof(value));
        }
        case kAudioDevicePropertyModelUID: {
            CFStringRef value = CFSTR(AURALIS_MODEL_UID);
            return Auralis_WriteScalar(output, capacity, outputSize, &value,
                                       sizeof(value));
        }
        case kAudioDevicePropertyTransportType: {
            const UInt32 value = kAudioDeviceTransportTypeVirtual;
            return Auralis_WriteScalar(output, capacity, outputSize, &value,
                                       sizeof(value));
        }
        case kAudioDevicePropertyRelatedDevices: {
            const UInt32 count = Auralis_ListCount(capacity, 1);
            if (count > 0) {
                ((AudioObjectID*)output)[0] = kAuralisObjectDevice;
            }
            *outputSize = count * (UInt32)sizeof(AudioObjectID);
            return noErr;
        }
        case kAudioDevicePropertyClockDomain: {
            const UInt32 value = 0;
            return Auralis_WriteScalar(output, capacity, outputSize, &value,
                                       sizeof(value));
        }
        case kAudioDevicePropertyDeviceIsAlive:
        case kAudioDevicePropertyDeviceCanBeDefaultDevice: {
            const UInt32 value = 1;
            return Auralis_WriteScalar(output, capacity, outputSize, &value,
                                       sizeof(value));
        }
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice: {
            const UInt32 value =
                address->mScope == kAudioObjectPropertyScopeInput ? 1 : 0;
            return Auralis_WriteScalar(output, capacity, outputSize, &value,
                                       sizeof(value));
        }
        case kAudioDevicePropertyDeviceIsRunning: {
            const UInt32 value =
                atomic_load_explicit(&gRunningClients, memory_order_acquire) > 0;
            return Auralis_WriteScalar(output, capacity, outputSize, &value,
                                       sizeof(value));
        }
        case kAudioDevicePropertyLatency:
        case kAudioDevicePropertySafetyOffset:
        case kAudioDevicePropertyIsHidden: {
            const UInt32 value = 0;
            return Auralis_WriteScalar(output, capacity, outputSize, &value,
                                       sizeof(value));
        }
        case kAudioObjectPropertyControlList:
            *outputSize = 0;
            return noErr;
        case kAudioDevicePropertyNominalSampleRate: {
            const Float64 value = AURALIS_SAMPLE_RATE;
            return Auralis_WriteScalar(output, capacity, outputSize, &value,
                                       sizeof(value));
        }
        case kAudioDevicePropertyAvailableNominalSampleRates: {
            const AudioValueRange value = {
                AURALIS_SAMPLE_RATE, AURALIS_SAMPLE_RATE
            };
            return Auralis_WriteScalar(output, capacity, outputSize, &value,
                                       sizeof(value));
        }
        case kAudioDevicePropertyPreferredChannelLayout: {
            const UInt32 size = Auralis_ChannelLayoutSize();
            if (output == NULL || outputSize == NULL) {
                return kAudioHardwareIllegalOperationError;
            }
            if (capacity < size) {
                return kAudioHardwareBadPropertySizeError;
            }
            AudioChannelLayout* layout = (AudioChannelLayout*)output;
            memset(layout, 0, size);
            layout->mChannelLayoutTag =
                kAudioChannelLayoutTag_UseChannelDescriptions;
            layout->mNumberChannelDescriptions = 1;
            layout->mChannelDescriptions[0].mChannelLabel =
                kAudioChannelLabel_Mono;
            *outputSize = size;
            return noErr;
        }
        case kAudioDevicePropertyZeroTimeStampPeriod: {
            const UInt32 value = AURALIS_ZERO_PERIOD;
            return Auralis_WriteScalar(output, capacity, outputSize, &value,
                                       sizeof(value));
        }
        case kAudioDevicePropertyBufferFrameSize: {
            const UInt32 value = 512;
            return Auralis_WriteScalar(output, capacity, outputSize, &value,
                                       sizeof(value));
        }
        case kAudioDevicePropertyBufferFrameSizeRange: {
            const AudioValueRange value = { 32.0, 4096.0 };
            return Auralis_WriteScalar(output, capacity, outputSize, &value,
                                       sizeof(value));
        }
        case kAudioDevicePropertyClockAlgorithm: {
            const UInt32 value = kAudioDeviceClockAlgorithmRaw;
            return Auralis_WriteScalar(output, capacity, outputSize, &value,
                                       sizeof(value));
        }
        case kAudioDevicePropertyClockIsStable: {
            const UInt32 value = 1;
            return Auralis_WriteScalar(output, capacity, outputSize, &value,
                                       sizeof(value));
        }
        default:
            return kAudioHardwareUnknownPropertyError;
    }
}

static OSStatus Auralis_GetStreamProperty(
    const AudioObjectPropertyAddress* address,
    UInt32 capacity,
    UInt32* outputSize,
    void* output)
{
    switch (address->mSelector) {
        case kAudioObjectPropertyBaseClass: {
            const AudioClassID value = kAudioObjectClassID;
            return Auralis_WriteScalar(output, capacity, outputSize, &value,
                                       sizeof(value));
        }
        case kAudioObjectPropertyClass: {
            const AudioClassID value = kAudioStreamClassID;
            return Auralis_WriteScalar(output, capacity, outputSize, &value,
                                       sizeof(value));
        }
        case kAudioObjectPropertyOwner: {
            const AudioObjectID value = kAuralisObjectDevice;
            return Auralis_WriteScalar(output, capacity, outputSize, &value,
                                       sizeof(value));
        }
        case kAudioObjectPropertyName: {
            CFStringRef value = CFSTR("Auralis Virtual Microphone Input");
            return Auralis_WriteScalar(output, capacity, outputSize, &value,
                                       sizeof(value));
        }
        case kAudioObjectPropertyOwnedObjects:
            *outputSize = 0;
            return noErr;
        case kAudioStreamPropertyIsActive: {
            const UInt32 value =
                atomic_load_explicit(&gStreamActive, memory_order_acquire);
            return Auralis_WriteScalar(output, capacity, outputSize, &value,
                                       sizeof(value));
        }
        case kAudioStreamPropertyDirection: {
            const UInt32 value = 1;
            return Auralis_WriteScalar(output, capacity, outputSize, &value,
                                       sizeof(value));
        }
        case kAudioStreamPropertyTerminalType: {
            const UInt32 value = kAudioStreamTerminalTypeMicrophone;
            return Auralis_WriteScalar(output, capacity, outputSize, &value,
                                       sizeof(value));
        }
        case kAudioStreamPropertyStartingChannel: {
            const UInt32 value = 1;
            return Auralis_WriteScalar(output, capacity, outputSize, &value,
                                       sizeof(value));
        }
        case kAudioStreamPropertyLatency: {
            const UInt32 value = 0;
            return Auralis_WriteScalar(output, capacity, outputSize, &value,
                                       sizeof(value));
        }
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat: {
            const AudioStreamBasicDescription value = Auralis_StreamFormat();
            return Auralis_WriteScalar(output, capacity, outputSize, &value,
                                       sizeof(value));
        }
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats: {
            AudioStreamRangedDescription value;
            value.mFormat = Auralis_StreamFormat();
            value.mSampleRateRange.mMinimum = AURALIS_SAMPLE_RATE;
            value.mSampleRateRange.mMaximum = AURALIS_SAMPLE_RATE;
            return Auralis_WriteScalar(output, capacity, outputSize, &value,
                                       sizeof(value));
        }
        default:
            return kAudioHardwareUnknownPropertyError;
    }
}

static OSStatus Auralis_GetPropertyData(
    AudioServerPlugInDriverRef driver,
    AudioObjectID objectID,
    pid_t clientPID,
    const AudioObjectPropertyAddress* address,
    UInt32 qualifierSize,
    const void* qualifier,
    UInt32 capacity,
    UInt32* outputSize,
    void* output)
{
    (void)clientPID;
    if (!Auralis_IsDriver(driver)) {
        return kAudioHardwareBadObjectError;
    }
    if (address == NULL || outputSize == NULL || output == NULL) {
        return kAudioHardwareIllegalOperationError;
    }
    switch (objectID) {
        case kAudioObjectPlugInObject:
            return Auralis_GetPlugInProperty(address, qualifierSize, qualifier,
                                             capacity, outputSize, output);
        case kAuralisObjectDevice:
            return Auralis_GetDeviceProperty(address, capacity, outputSize,
                                              output);
        case kAuralisObjectInputStream:
            return Auralis_GetStreamProperty(address, capacity, outputSize,
                                              output);
        default:
            return kAudioHardwareBadObjectError;
    }
}

static OSStatus Auralis_SetPropertyData(
    AudioServerPlugInDriverRef driver,
    AudioObjectID objectID,
    pid_t clientPID,
    const AudioObjectPropertyAddress* address,
    UInt32 qualifierSize,
    const void* qualifier,
    UInt32 inputSize,
    const void* input)
{
    if (!Auralis_IsDriver(driver)) {
        return kAudioHardwareBadObjectError;
    }
    if (address == NULL || input == NULL) {
        return kAudioHardwareIllegalOperationError;
    }

    if ((objectID == kAudioObjectPlugInObject ||
         objectID == kAuralisObjectDevice) &&
        address->mSelector == kAuralisPropertySharedMemoryName) {
        if (clientPID <= 0) {
            return kAudioDevicePermissionsError;
        }
        if (inputSize != sizeof(CFStringRef)) {
            return kAudioHardwareBadPropertySizeError;
        }
        if (qualifierSize != 0 || qualifier != NULL) {
            return kAudioHardwareIllegalOperationError;
        }

        AuralisControllerIdentity controller;
        if (!Auralis_ValidateControllerProcess(clientPID, &controller)) {
            os_log_error(
                OS_LOG_DEFAULT,
                "Auralis Ashm rejected caller identity pid=%{public}d",
                clientPID);
            return kAudioDevicePermissionsError;
        }

        char name[AURALIS_SHM_MAX] = {0};
        if (!Auralis_ValidSharedMemoryName(*(CFStringRef const*)input, name)) {
            return kAudioHardwareIllegalOperationError;
        }

        pthread_mutex_lock(&gStateMutex);
        const gid_t coreAudioGID = gCoreAudioGID;
        pthread_mutex_unlock(&gStateMutex);
        if (coreAudioGID == (gid_t)-1) {
            return kAudioHardwareUnspecifiedError;
        }

        AuralisRingMapping* candidate =
            Auralis_OpenRing(name, controller.uid, coreAudioGID);
        if (candidate == NULL) {
            os_log_error(
                OS_LOG_DEFAULT,
                "Auralis Ashm rejected ring metadata uid=%{public}u "
                "coreAudioGID=%{public}u",
                controller.uid, coreAudioGID);
            return kAudioDevicePermissionsError;
        }
        if (controller.uid == (uid_t)-1) {
            controller.uid = candidate->ownerUID;
        }

        pthread_mutex_lock(&gStateMutex);
        AuralisControllerIdentity current;
        bool callerStillMatches =
            Auralis_ReadProcessIdentity(clientPID, &current);
        if (callerStillMatches && current.uid == (uid_t)-1) {
            current.uid = controller.uid;
        }
        callerStillMatches =
            callerStillMatches &&
            Auralis_ControllerIdentityEqual(&controller, &current);
        const bool controllerIsAlive = Auralis_ControllerIsAliveLocked();
        const bool occupiedByOtherController =
            controllerIsAlive &&
            !Auralis_ControllerIdentityEqual(&gController, &controller);
        if (!callerStillMatches || occupiedByOtherController ||
            atomic_load_explicit(&gRunningClients, memory_order_acquire) != 0) {
            os_log_error(
                OS_LOG_DEFAULT,
                "Auralis Ashm rejected after validation pid=%{public}d "
                "callerStillMatches=%{public}d occupied=%{public}d "
                "runningClients=%{public}llu",
                clientPID, callerStillMatches, occupiedByOtherController,
                (unsigned long long)atomic_load_explicit(
                    &gRunningClients, memory_order_relaxed));
            pthread_mutex_unlock(&gStateMutex);
            Auralis_CloseRing(candidate);
            return occupiedByOtherController || !callerStillMatches
                ? kAudioDevicePermissionsError
                : kAudioHardwareIllegalOperationError;
        }

        /*
         * Keep the validated object mapped from setter to StartIO. This binds
         * the exact shm object, rather than reopening a replaceable name.
         * A stopped stream is moved back to gPreparedRing only after an RCU
         * grace period, so replacing it here cannot race a real-time reader.
         */
        Auralis_CloseRing(gPreparedRing);
        gPreparedRing = candidate;
        gController = controller;
        memset(gSharedMemoryName, 0, sizeof(gSharedMemoryName));
        memcpy(gSharedMemoryName, name, sizeof(gSharedMemoryName));
        pthread_mutex_unlock(&gStateMutex);
        Auralis_Notify(objectID, address);
        return noErr;
    }

    (void)qualifierSize;
    (void)qualifier;

    if (objectID == kAuralisObjectInputStream &&
        address->mSelector == kAudioStreamPropertyIsActive) {
        if (inputSize != sizeof(UInt32)) {
            return kAudioHardwareBadPropertySizeError;
        }
        const bool active = *(const UInt32*)input != 0;
        const bool previous =
            atomic_exchange_explicit(&gStreamActive, active,
                                     memory_order_acq_rel);
        if (previous != active) {
            Auralis_Notify(kAuralisObjectInputStream, address);
        }
        return noErr;
    }

    if (objectID == kAuralisObjectInputStream &&
        (address->mSelector == kAudioStreamPropertyVirtualFormat ||
         address->mSelector == kAudioStreamPropertyPhysicalFormat)) {
        if (inputSize != sizeof(AudioStreamBasicDescription)) {
            return kAudioHardwareBadPropertySizeError;
        }
        return Auralis_FormatIsExact(
                   (const AudioStreamBasicDescription*)input)
            ? noErr
            : kAudioDeviceUnsupportedFormatError;
    }

    if (objectID != kAudioObjectPlugInObject &&
        objectID != kAuralisObjectDevice &&
        objectID != kAuralisObjectInputStream) {
        return kAudioHardwareBadObjectError;
    }
    return kAudioHardwareUnknownPropertyError;
}

static OSStatus Auralis_StartIO(AudioServerPlugInDriverRef driver,
                                AudioObjectID objectID,
                                UInt32 clientID)
{
    if (!Auralis_IsDriver(driver) || objectID != kAuralisObjectDevice) {
        return kAudioHardwareBadObjectError;
    }

    pthread_mutex_lock(&gStateMutex);
    AuralisClientState* client = Auralis_FindClientLocked(clientID);
    if (client == NULL ||
        atomic_load_explicit(&client->started, memory_order_acquire)) {
        pthread_mutex_unlock(&gStateMutex);
        return kAudioHardwareIllegalOperationError;
    }
    const uint64_t clients =
        atomic_load_explicit(&gRunningClients, memory_order_relaxed);
    if (clients == UINT64_MAX) {
        pthread_mutex_unlock(&gStateMutex);
        return kAudioHardwareUnspecifiedError;
    }

    AuralisRingMapping* mapping =
        atomic_load_explicit(&gRing, memory_order_acquire);
    if (clients == 0) {
        if (mapping != NULL) {
            pthread_mutex_unlock(&gStateMutex);
            return kAudioHardwareUnspecifiedError;
        }
        if (Auralis_ControllerIsAliveLocked()) {
            mapping = gPreparedRing;
            gPreparedRing = NULL;
        } else {
            Auralis_CloseRing(gPreparedRing);
            gPreparedRing = NULL;
            Auralis_ClearControllerLocked();
        }
        if (mapping != NULL) {
            /*
             * Auralis continuously publishes while no app is recording. Start
             * each first client at the current live edge instead of replaying
             * buffered audio from before the virtual microphone was opened.
             */
            const uint64_t write = atomic_load_explicit(
                &mapping->header->writeFrame, memory_order_acquire);
            atomic_store_explicit(
                &mapping->header->readFrame, write, memory_order_release);
        }
        atomic_store_explicit(&gRing, mapping, memory_order_release);
        atomic_store_explicit(&gAnchorHostTime, mach_absolute_time(),
                              memory_order_release);
        atomic_store_explicit(&gLastZeroPeriod, 0, memory_order_release);
    }

    const uint64_t liveEdge = mapping != NULL
        ? atomic_load_explicit(&mapping->header->writeFrame,
                               memory_order_acquire)
        : 0;
    atomic_store_explicit(&client->readFrame, liveEdge, memory_order_release);
    Auralis_StoreLastSample(client, 0.0f);
    atomic_store_explicit(&client->started, true, memory_order_release);
    atomic_store_explicit(&gRunningClients, clients + 1, memory_order_release);
    pthread_mutex_unlock(&gStateMutex);
    if (clients == 0) {
        Auralis_NotifyRunningChanged();
    }
    return noErr;
}

static OSStatus Auralis_StopIO(AudioServerPlugInDriverRef driver,
                               AudioObjectID objectID,
                               UInt32 clientID)
{
    if (!Auralis_IsDriver(driver) || objectID != kAuralisObjectDevice) {
        return kAudioHardwareBadObjectError;
    }

    pthread_mutex_lock(&gStateMutex);
    AuralisClientState* client = Auralis_FindClientLocked(clientID);
    uint64_t remaining = 0;
    AuralisRingMapping* detached = NULL;
    if (!Auralis_DeactivateClientLocked(client, &remaining, &detached)) {
        pthread_mutex_unlock(&gStateMutex);
        return kAudioHardwareIllegalOperationError;
    }

    /*
     * Stop can overlap the final real-time callback. Wait for only the epoch
     * that could have observed the old client state/ring; callbacks entering
     * the new epoch see started=false and, for the last client, gRing=NULL.
     */
    Auralis_SynchronizeIOReadersLocked();
    if (remaining == 0) {
        Auralis_FinalizeIdleRingLocked(detached);
    }
    pthread_mutex_unlock(&gStateMutex);
    if (remaining == 0) {
        Auralis_NotifyRunningChanged();
    }
    return noErr;
}

static OSStatus Auralis_GetZeroTimeStamp(AudioServerPlugInDriverRef driver,
                                         AudioObjectID objectID,
                                         UInt32 clientID,
                                         Float64* sampleTime,
                                         UInt64* hostTime,
                                         UInt64* seed)
{
    (void)clientID;
    if (!Auralis_IsDriver(driver) || objectID != kAuralisObjectDevice) {
        return kAudioHardwareBadObjectError;
    }
    if (sampleTime == NULL || hostTime == NULL || seed == NULL) {
        return kAudioHardwareIllegalOperationError;
    }

    uint64_t anchor =
        atomic_load_explicit(&gAnchorHostTime, memory_order_acquire);
    if (anchor == 0) {
        const uint64_t now = mach_absolute_time();
        (void)atomic_compare_exchange_strong_explicit(
            &gAnchorHostTime, &anchor, now, memory_order_acq_rel,
            memory_order_acquire);
        anchor =
            atomic_load_explicit(&gAnchorHostTime, memory_order_acquire);
    }
    const uint64_t now = mach_absolute_time();
    double ticksPerFrame = gHostTicksPerFrame;
    if (ticksPerFrame <= 0.0) {
        ticksPerFrame = 1.0;
    }
    const double ticksPerPeriod =
        ticksPerFrame * (double)AURALIS_ZERO_PERIOD;
    uint64_t period = now > anchor
        ? (uint64_t)((double)(now - anchor) / ticksPerPeriod)
        : 0;
    uint64_t previous =
        atomic_load_explicit(&gLastZeroPeriod, memory_order_acquire);
    while (period > previous &&
           !atomic_compare_exchange_weak_explicit(
               &gLastZeroPeriod, &previous, period, memory_order_acq_rel,
               memory_order_acquire)) {
    }
    if (period < previous) {
        period = previous;
    }
    *sampleTime = (Float64)(period * AURALIS_ZERO_PERIOD);
    *hostTime =
        anchor + (UInt64)((double)(period * AURALIS_ZERO_PERIOD) *
                          ticksPerFrame);
    *seed = 1;
    return noErr;
}

static OSStatus Auralis_WillDoIOOperation(
    AudioServerPlugInDriverRef driver,
    AudioObjectID objectID,
    UInt32 clientID,
    UInt32 operationID,
    Boolean* willDo,
    Boolean* inPlace)
{
    (void)clientID;
    if (!Auralis_IsDriver(driver) || objectID != kAuralisObjectDevice) {
        return kAudioHardwareBadObjectError;
    }
    if (willDo == NULL || inPlace == NULL) {
        return kAudioHardwareIllegalOperationError;
    }
    *willDo = operationID == kAudioServerPlugInIOOperationReadInput;
    *inPlace = *willDo;
    return noErr;
}

static OSStatus Auralis_BeginIOOperation(
    AudioServerPlugInDriverRef driver,
    AudioObjectID objectID,
    UInt32 clientID,
    UInt32 operationID,
    UInt32 frameCount,
    const AudioServerPlugInIOCycleInfo* cycle)
{
    (void)clientID;
    (void)operationID;
    (void)frameCount;
    (void)cycle;
    if (!Auralis_IsDriver(driver) || objectID != kAuralisObjectDevice) {
        return kAudioHardwareBadObjectError;
    }
    return noErr;
}

static OSStatus Auralis_DoIOOperation(
    AudioServerPlugInDriverRef driver,
    AudioObjectID objectID,
    AudioObjectID streamID,
    UInt32 clientID,
    UInt32 operationID,
    UInt32 frameCount,
    const AudioServerPlugInIOCycleInfo* cycle,
    void* mainBuffer,
    void* secondaryBuffer)
{
    (void)cycle;
    (void)secondaryBuffer;
    if (!Auralis_IsDriver(driver) || objectID != kAuralisObjectDevice ||
        streamID != kAuralisObjectInputStream) {
        return kAudioHardwareBadObjectError;
    }
    if (operationID != kAudioServerPlugInIOOperationReadInput) {
        return kAudioHardwareUnsupportedOperationError;
    }
    if (mainBuffer == NULL) {
        return kAudioHardwareIllegalOperationError;
    }

    float* output = (float*)mainBuffer;
    const uint32_t epoch = Auralis_EnterIOReadSection();
    const AuralisClientSnapshot* snapshot =
        atomic_load_explicit(&gClientSnapshot, memory_order_acquire);
    AuralisClientState* client =
        Auralis_FindClientInSnapshot(snapshot, clientID);
    UInt32 accepted = 0;
    if (client != NULL &&
        atomic_load_explicit(&client->started, memory_order_acquire) &&
        atomic_load_explicit(&gStreamActive, memory_order_acquire)) {
        AuralisRingMapping* mapping =
            atomic_load_explicit(&gRing, memory_order_acquire);
        accepted = Auralis_ReadRing(mapping, client, output, frameCount);
    }
    float lastSample = Auralis_LoadLastSample(client);
    if (accepted > 0) {
        lastSample = output[accepted - 1];
        Auralis_StoreLastSample(client, lastSample);
    }
    if (accepted < frameCount) {
        Auralis_FadeToSilence(output, accepted, frameCount,
                              lastSample);
        Auralis_StoreLastSample(client, 0.0f);
    }
    Auralis_ExitIOReadSection(epoch);
    return noErr;
}

static OSStatus Auralis_EndIOOperation(
    AudioServerPlugInDriverRef driver,
    AudioObjectID objectID,
    UInt32 clientID,
    UInt32 operationID,
    UInt32 frameCount,
    const AudioServerPlugInIOCycleInfo* cycle)
{
    return Auralis_BeginIOOperation(driver, objectID, clientID, operationID,
                                    frameCount, cycle);
}
