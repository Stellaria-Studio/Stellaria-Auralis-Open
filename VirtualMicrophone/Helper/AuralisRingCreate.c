/*
 * Creates one Stellaria Auralis shared-audio ring with the narrowest
 * privilege needed by the cross-account app/coreaudiod handoff.
 *
 * This executable must be installed root:_coreaudiod, mode 02755. It is
 * deliberately setgid-only: the caller's real/effective UID remains the owner
 * of the ring, while the effective GID grants coreaudiod access.
 */

#include "AuralisVirtualMicrophoneProtocol.h"

#include <Security/Security.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <libproc.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <pwd.h>
#include <signal.h>
#include <stdalign.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/proc.h>
#include <sys/proc_info.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#define AURALIS_RING_MAGIC 0x4155524cu
#define AURALIS_RING_VERSION 1u
#define AURALIS_RING_SAMPLE_RATE 48000u
#define AURALIS_RING_CHANNELS 1u
#define AURALIS_RING_CAPACITY_MIN 1024u
#define AURALIS_RING_CAPACITY_MAX 480000u
#define AURALIS_CAPABILITY_BYTES 12u
#define AURALIS_CREATE_ATTEMPTS 16u
#define AURALIS_CONTROLLER_IDENTIFIER "com.stellaria.auralis"
#define AURALIS_HELPER_IDENTIFIER "com.stellaria.auralis.ring-create"

/*
 * An empty Team ID permits ad-hoc development builds and is only a local
 * development floor. It does not prevent another user process from forging
 * the same identifier. Distribution builds must pin the Developer ID Team.
 */
#ifndef AURALIS_CONTROLLER_TEAM_ID
#define AURALIS_CONTROLLER_TEAM_ID ""
#endif

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t sampleRate;
    uint32_t channels;
    uint32_t capacityFrames;
    uint32_t reserved[11];
    alignas(64) _Atomic(uint64_t) writeFrame;
    alignas(64) _Atomic(uint64_t) readFrame;
    alignas(64) _Atomic(uint64_t) xruns;
} AuralisRingHeader;

typedef struct {
    pid_t pid;
    uid_t uid;
    uint64_t startSeconds;
    uint64_t startMicroseconds;
} AuralisProcessIdentity;

_Static_assert(sizeof(AuralisRingHeader) == 256,
               "SharedAudioRing ABI v1 header size changed");
_Static_assert(offsetof(AuralisRingHeader, writeFrame) == 64,
               "SharedAudioRing ABI v1 write offset changed");
_Static_assert(offsetof(AuralisRingHeader, readFrame) == 128,
               "SharedAudioRing ABI v1 read offset changed");
_Static_assert(offsetof(AuralisRingHeader, xruns) == 192,
               "SharedAudioRing ABI v1 xrun offset changed");

static int Auralis_Fail(const char* message)
{
    (void)fprintf(stderr, "auralis-ring-create: %s\n", message);
    return EXIT_FAILURE;
}

static int Auralis_FailErrno(const char* operation)
{
    const int saved = errno;
    (void)fprintf(stderr, "auralis-ring-create: %s: %s\n", operation,
                  strerror(saved));
    return EXIT_FAILURE;
}

static bool Auralis_ParseCapacity(const char* text, uint32_t* output)
{
    if (text == NULL || output == NULL || text[0] == '\0') {
        return false;
    }
    for (const unsigned char* cursor = (const unsigned char*)text;
         *cursor != '\0'; ++cursor) {
        if (*cursor < (unsigned char)'0' ||
            *cursor > (unsigned char)'9') {
            return false;
        }
    }
    errno = 0;
    char* end = NULL;
    const unsigned long value = strtoul(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0' ||
        value < AURALIS_RING_CAPACITY_MIN ||
        value > AURALIS_RING_CAPACITY_MAX) {
        return false;
    }
    *output = (uint32_t)value;
    return true;
}

static bool Auralis_ResolveCoreAudioGroup(gid_t* output)
{
    if (output == NULL) {
        return false;
    }
    errno = 0;
    struct group* group = getgrnam("_coreaudiod");
    if (group == NULL || group->gr_name == NULL ||
        strcmp(group->gr_name, "_coreaudiod") != 0) {
        return false;
    }
    *output = group->gr_gid;
    return true;
}

static bool Auralis_ReadProcessIdentity(pid_t pid,
                                        AuralisProcessIdentity* output)
{
    if (pid <= 1 || output == NULL) {
        return false;
    }
    if (kill(pid, 0) != 0 && errno != EPERM) {
        return false;
    }
    struct proc_bsdinfo information;
    memset(&information, 0, sizeof(information));
    const int bytes = proc_pidinfo(
        pid, PROC_PIDTBSDINFO, 0, &information, (int)sizeof(information));
    if (bytes != (int)sizeof(information) ||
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

static bool Auralis_ProcessIdentityEqual(
    const AuralisProcessIdentity* left,
    const AuralisProcessIdentity* right)
{
    return left != NULL && right != NULL &&
           left->pid == right->pid &&
           left->uid == right->uid &&
           left->startSeconds == right->startSeconds &&
           left->startMicroseconds == right->startMicroseconds;
}

static bool Auralis_CFStringEqualsCString(CFStringRef value,
                                          const char* expected)
{
    if (value == NULL || expected == NULL ||
        CFGetTypeID(value) != CFStringGetTypeID()) {
        return false;
    }
    CFStringRef expectedValue = CFStringCreateWithCString(
        kCFAllocatorDefault, expected, kCFStringEncodingUTF8);
    if (expectedValue == NULL) {
        return false;
    }
    const bool equal =
        CFStringCompare(value, expectedValue, 0) == kCFCompareEqualTo;
    CFRelease(expectedValue);
    return equal;
}

static bool Auralis_CodeHasAuthorizedSignature(SecCodeRef code,
                                               const char* identifier)
{
    if (code == NULL ||
        SecCodeCheckValidity(code, kSecCSStrictValidate, NULL) !=
            errSecSuccess) {
        return false;
    }
    CFDictionaryRef signingInformation = NULL;
    const OSStatus status = SecCodeCopySigningInformation(
        code, kSecCSSigningInformation, &signingInformation);
    if (status != errSecSuccess || signingInformation == NULL) {
        if (signingInformation != NULL) {
            CFRelease(signingInformation);
        }
        return false;
    }
    const CFStringRef actualIdentifier =
        (CFStringRef)CFDictionaryGetValue(
            signingInformation, kSecCodeInfoIdentifier);
    bool authorized =
        Auralis_CFStringEqualsCString(actualIdentifier, identifier);
    if (authorized && AURALIS_CONTROLLER_TEAM_ID[0] != '\0') {
        const CFStringRef team = (CFStringRef)CFDictionaryGetValue(
            signingInformation, kSecCodeInfoTeamIdentifier);
        authorized =
            Auralis_CFStringEqualsCString(team, AURALIS_CONTROLLER_TEAM_ID);
    }
    CFRelease(signingInformation);
    return authorized;
}

static bool Auralis_ProcessHasAuthorizedSignature(pid_t pid,
                                                  const char* identifier)
{
    const SInt32 processID = (SInt32)pid;
    CFNumberRef pidNumber = CFNumberCreate(
        kCFAllocatorDefault, kCFNumberSInt32Type, &processID);
    if (pidNumber == NULL) {
        return false;
    }
    const void* keys[] = {kSecGuestAttributePid};
    const void* values[] = {pidNumber};
    CFDictionaryRef attributes = CFDictionaryCreate(
        kCFAllocatorDefault, keys, values, 1,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFRelease(pidNumber);
    if (attributes == NULL) {
        return false;
    }
    SecCodeRef code = NULL;
    const OSStatus status = SecCodeCopyGuestWithAttributes(
        NULL, attributes, kSecCSDefaultFlags, &code);
    CFRelease(attributes);
    if (status != errSecSuccess || code == NULL) {
        return false;
    }
    const bool authorized =
        Auralis_CodeHasAuthorizedSignature(code, identifier);
    CFRelease(code);
    return authorized;
}

static bool Auralis_ValidateSelfSignature(void)
{
    SecCodeRef self = NULL;
    if (SecCodeCopySelf(kSecCSDefaultFlags, &self) != errSecSuccess ||
        self == NULL) {
        return false;
    }
    const bool authorized =
        Auralis_CodeHasAuthorizedSignature(self, AURALIS_HELPER_IDENTIFIER);
    CFRelease(self);
    return authorized;
}

static bool Auralis_ValidateParent(uid_t callerUID)
{
    const pid_t parentPID = getppid();
    AuralisProcessIdentity before;
    AuralisProcessIdentity after;
    return Auralis_ReadProcessIdentity(parentPID, &before) &&
           before.uid == callerUID &&
           Auralis_ProcessHasAuthorizedSignature(
               parentPID, AURALIS_CONTROLLER_IDENTIFIER) &&
           Auralis_ReadProcessIdentity(parentPID, &after) &&
           Auralis_ProcessIdentityEqual(&before, &after);
}

static bool Auralis_ValidateCaller(uid_t callerUID)
{
    if (callerUID == 0 || geteuid() != callerUID) {
        return false;
    }
    errno = 0;
    const struct passwd* caller = getpwuid(callerUID);
    if (caller == NULL || caller->pw_name == NULL ||
        caller->pw_name[0] == '\0') {
        return false;
    }
    const struct passwd* service = getpwnam("_coreaudiod");
    return (service == NULL || service->pw_uid != callerUID) &&
           Auralis_ValidateParent(callerUID);
}

static bool Auralis_ValidateInstalledExecutable(gid_t coreAudioGID)
{
    char executable[PATH_MAX];
    uint32_t length = (uint32_t)sizeof(executable);
    if (_NSGetExecutablePath(executable, &length) != 0) {
        return false;
    }
    char resolved[PATH_MAX];
    if (realpath(executable, resolved) == NULL ||
        strcmp(resolved, AURALIS_VIRTUAL_MICROPHONE_HELPER_PATH) != 0) {
        return false;
    }

    struct stat parentStatus;
    if (lstat("/Library/PrivilegedHelperTools", &parentStatus) != 0 ||
        !S_ISDIR(parentStatus.st_mode) || parentStatus.st_uid != 0 ||
        parentStatus.st_gid != 0 ||
        (parentStatus.st_mode & 0022) != 0) {
        return false;
    }

    struct stat status;
    if (lstat(AURALIS_VIRTUAL_MICROPHONE_HELPER_PATH, &status) != 0 ||
        !S_ISREG(status.st_mode)) {
        return false;
    }
    return status.st_uid == 0 && status.st_gid == coreAudioGID &&
           (status.st_mode & 07777) == 02755 &&
           issetugid() != 0 &&
           getgid() != coreAudioGID &&
           getegid() == coreAudioGID &&
           Auralis_ValidateSelfSignature();
}

static void Auralis_GenerateCapabilityName(
    char output[AURALIS_VIRTUAL_MICROPHONE_SHM_NAME_BYTES])
{
    static const char hex[] = "0123456789abcdef";
    uint8_t random[AURALIS_CAPABILITY_BYTES];
    arc4random_buf(random, sizeof(random));

    const size_t prefixLength =
        strlen(AURALIS_VIRTUAL_MICROPHONE_SHM_PREFIX);
    memcpy(output, AURALIS_VIRTUAL_MICROPHONE_SHM_PREFIX, prefixLength);
    for (size_t index = 0; index < sizeof(random); ++index) {
        output[prefixLength + index * 2] = hex[random[index] >> 4];
        output[prefixLength + index * 2 + 1] =
            hex[random[index] & 0x0fu];
    }
    output[prefixLength + sizeof(random) * 2] = '\0';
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

static bool Auralis_InitializeRing(int descriptor,
                                  uid_t callerUID,
                                  gid_t coreAudioGID,
                                  uint32_t capacity)
{
    const size_t byteCount =
        sizeof(AuralisRingHeader) + (size_t)capacity * sizeof(float);
    size_t allocationByteCount = 0;
    if (!Auralis_AllocationSizeForLogicalBytes(
            byteCount, &allocationByteCount) ||
        ftruncate(descriptor, (off_t)byteCount) != 0) {
        return false;
    }

    struct stat status;
    if (fstat(descriptor, &status) != 0 ||
        status.st_uid != callerUID || status.st_gid != coreAudioGID ||
        (status.st_mode & 07777) != 0660 ||
        status.st_size < 0 ||
        (size_t)status.st_size != allocationByteCount) {
        errno = EPERM;
        return false;
    }

    void* mapping = mmap(NULL, byteCount, PROT_READ | PROT_WRITE, MAP_SHARED,
                         descriptor, 0);
    if (mapping == MAP_FAILED) {
        return false;
    }
    memset(mapping, 0, byteCount);
    AuralisRingHeader* header = (AuralisRingHeader*)mapping;
    header->magic = AURALIS_RING_MAGIC;
    header->version = AURALIS_RING_VERSION;
    header->sampleRate = AURALIS_RING_SAMPLE_RATE;
    header->channels = AURALIS_RING_CHANNELS;
    header->capacityFrames = capacity;
    atomic_init(&header->writeFrame, 0);
    atomic_init(&header->readFrame, 0);
    atomic_init(&header->xruns, 0);
    const bool synchronized = msync(mapping, byteCount, MS_SYNC) == 0;
    const bool unmapped = munmap(mapping, byteCount) == 0;
    return synchronized && unmapped;
}

static bool Auralis_WriteCapability(const char* name)
{
    char line[AURALIS_VIRTUAL_MICROPHONE_SHM_NAME_BYTES + 1];
    const size_t nameLength = strlen(name);
    memcpy(line, name, nameLength);
    line[nameLength] = '\n';
    const size_t lineLength = nameLength + 1;

    size_t written = 0;
    while (written < lineLength) {
        const ssize_t result =
            write(STDOUT_FILENO, line + written, lineLength - written);
        if (result > 0) {
            written += (size_t)result;
            continue;
        }
        if (result < 0 && errno == EINTR) {
            continue;
        }
        return false;
    }
    return true;
}

int main(int argc, char* argv[])
{
    if (argc != 2) {
        return Auralis_Fail("usage: com.stellaria.auralis.ring-create "
                            "<capacity-frames>");
    }
    uint32_t capacity = 0;
    if (!Auralis_ParseCapacity(argv[1], &capacity)) {
        return Auralis_Fail("capacity must be a decimal integer from "
                            "1024 through 480000");
    }

    gid_t coreAudioGID = 0;
    if (!Auralis_ResolveCoreAudioGroup(&coreAudioGID)) {
        return Auralis_Fail("required _coreaudiod group is unavailable");
    }
    const uid_t callerUID = getuid();
    if (!Auralis_ValidateCaller(callerUID) ||
        getegid() != coreAudioGID ||
        !Auralis_ValidateInstalledExecutable(coreAudioGID)) {
        return Auralis_Fail("helper identity or installed permissions are "
                            "invalid");
    }

    (void)signal(SIGPIPE, SIG_IGN);
    (void)umask(007);

    char name[AURALIS_VIRTUAL_MICROPHONE_SHM_NAME_BYTES];
    int descriptor = -1;
    for (uint32_t attempt = 0; attempt < AURALIS_CREATE_ATTEMPTS; ++attempt) {
        Auralis_GenerateCapabilityName(name);
        /*
         * shm_open on macOS 27 Beta rejects O_CLOEXEC with EINVAL even
         * though open(2) accepts it. Establish close-on-exec through fcntl
         * after creation so the capability descriptor still cannot leak.
         */
        descriptor = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0660);
        if (descriptor >= 0) {
            if (fcntl(descriptor, F_SETFD, FD_CLOEXEC) != 0) {
                const int saved = errno;
                (void)close(descriptor);
                (void)shm_unlink(name);
                errno = saved;
                return Auralis_FailErrno(
                    "cannot mark shared-memory descriptor close-on-exec");
            }
            break;
        }
        if (errno != EEXIST) {
            return Auralis_FailErrno("shm_open failed");
        }
    }
    if (descriptor < 0) {
        return Auralis_Fail("could not allocate a unique capability");
    }

    if (!Auralis_InitializeRing(descriptor, callerUID, coreAudioGID,
                                capacity)) {
        const int saved = errno;
        (void)close(descriptor);
        (void)shm_unlink(name);
        errno = saved;
        return Auralis_FailErrno("ring initialization failed");
    }
    if (close(descriptor) != 0) {
        const int saved = errno;
        (void)shm_unlink(name);
        errno = saved;
        return Auralis_FailErrno("close failed");
    }
    /*
     * The setgid privilege is needed only to establish the _coreaudiod-owned
     * group contract. Drop it before returning the capability to the parent.
     */
    const gid_t callerGID = getgid();
    if (setegid(callerGID) != 0 || getegid() != callerGID) {
        const int saved = errno;
        (void)shm_unlink(name);
        errno = saved != 0 ? saved : EPERM;
        return Auralis_FailErrno("setgid privilege drop failed");
    }
    if (!Auralis_WriteCapability(name)) {
        const int saved = errno;
        (void)shm_unlink(name);
        errno = saved != 0 ? saved : EIO;
        return Auralis_FailErrno("stdout write failed");
    }
    return EXIT_SUCCESS;
}
