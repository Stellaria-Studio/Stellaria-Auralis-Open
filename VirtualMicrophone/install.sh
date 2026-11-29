#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PLUGIN="${1:-${ROOT}/AuralisVirtualMicrophone.driver}"
HELPER="${2:-${ROOT}/com.stellaria.auralis.ring-create}"
PLUGIN_DEST="/Library/Audio/Plug-Ins/HAL/AuralisVirtualMicrophone.driver"
HELPER_DEST="/Library/PrivilegedHelperTools/com.stellaria.auralis.ring-create"
PLUGIN_STAGE="${PLUGIN_DEST}.install.$$"
HELPER_STAGE="${HELPER_DEST}.install.$$"

fail() {
  echo "Auralis virtual microphone install refused: $*" >&2
  exit 2
}

validate_regular_source() {
  local path="$1"
  [[ -f "${path}" && ! -L "${path}" ]] ||
    fail "expected a regular build artifact: ${path}"
  [[ -x "${path}" ]] || fail "helper is not executable: ${path}"
  local mode
  mode="$(/usr/bin/stat -f '%Lp' "${path}")"
  (( (8#${mode} & 0022) == 0 )) ||
    fail "build artifact is group/world writable: ${path}"
}

[[ -d "${PLUGIN}" && ! -L "${PLUGIN}" ]] ||
  fail "HAL bundle is missing or is a symlink: ${PLUGIN}"
[[ -z "$(/usr/bin/find "${PLUGIN}" -type l -print -quit)" ]] ||
  fail "HAL bundle contains a symlink"
[[ -z "$(/usr/bin/find "${PLUGIN}" -perm -022 -print -quit)" ]] ||
  fail "HAL bundle contains a group/world-writable item"

identifier="$(/usr/libexec/PlistBuddy -c 'Print :CFBundleIdentifier' \
  "${PLUGIN}/Contents/Info.plist")"
[[ "${identifier}" == "com.stellaria.auralis.virtual-microphone" ]] ||
  fail "unexpected HAL plug-in identifier: ${identifier}"
factory="$(/usr/libexec/PlistBuddy \
  -c 'Print :CFPlugInFactories:B9D46F48-DA66-48E9-9DA7-E63A0D710101' \
  "${PLUGIN}/Contents/Info.plist")"
[[ "${factory}" == "AuralisVirtualMicrophone_Create" ]] ||
  fail "HAL plug-in factory metadata is invalid"
/usr/bin/codesign --verify --deep --strict "${PLUGIN}" ||
  fail "HAL plug-in signature verification failed"

validate_regular_source "${HELPER}"
/usr/bin/codesign --verify --strict "${HELPER}" ||
  fail "ring-create helper signature verification failed"
/usr/bin/file "${HELPER}" | /usr/bin/grep -q 'Mach-O' ||
  fail "ring-create helper is not a Mach-O executable"

coreaudio_gid="$(/usr/bin/dscl . -read /Groups/_coreaudiod PrimaryGroupID \
  2>/dev/null | /usr/bin/awk '{print $2}')"
[[ "${coreaudio_gid}" =~ ^[0-9]+$ ]] ||
  fail "the _coreaudiod group is unavailable"

cleanup_staging() {
  sudo /bin/rm -rf "${PLUGIN_STAGE}" 2>/dev/null || true
  sudo /bin/rm -f "${HELPER_STAGE}" 2>/dev/null || true
}
trap cleanup_staging EXIT

sudo /usr/bin/install -d -o root -g wheel -m 0755 \
  /Library/Audio/Plug-Ins/HAL /Library/PrivilegedHelperTools
sudo /usr/bin/ditto --noqtn "${PLUGIN}" "${PLUGIN_STAGE}"
sudo /usr/sbin/chown -R root:wheel "${PLUGIN_STAGE}"
sudo /bin/chmod -R go-w "${PLUGIN_STAGE}"
sudo /usr/bin/install -o root -g _coreaudiod -m 0755 \
  "${HELPER}" "${HELPER_STAGE}"
sudo /bin/chmod 2755 "${HELPER_STAGE}"

/usr/bin/codesign --verify --deep --strict "${PLUGIN_STAGE}" ||
  fail "staged HAL plug-in signature verification failed"
/usr/bin/codesign --verify --strict "${HELPER_STAGE}" ||
  fail "staged ring-create helper signature verification failed"

helper_owner="$(/usr/bin/stat -f '%Su' "${HELPER_STAGE}")"
helper_group="$(/usr/bin/stat -f '%Sg' "${HELPER_STAGE}")"
helper_mode="$(/usr/bin/stat -f '%Mp%Lp' "${HELPER_STAGE}")"
[[ "${helper_owner}:${helper_group}:${helper_mode}" == \
   "root:_coreaudiod:2755" ]] ||
  fail "staged helper must be root:_coreaudiod mode 2755"

sudo /bin/rm -rf "${PLUGIN_DEST}"
sudo /bin/rm -f "${HELPER_DEST}"
sudo /bin/mv "${PLUGIN_STAGE}" "${PLUGIN_DEST}"
sudo /bin/mv "${HELPER_STAGE}" "${HELPER_DEST}"

installed_owner="$(/usr/bin/stat -f '%Su' "${HELPER_DEST}")"
installed_group="$(/usr/bin/stat -f '%Sg' "${HELPER_DEST}")"
installed_mode="$(/usr/bin/stat -f '%Mp%Lp' "${HELPER_DEST}")"
[[ "${installed_owner}:${installed_group}:${installed_mode}" == \
   "root:_coreaudiod:2755" ]] ||
  fail "installed helper permissions changed unexpectedly"

trap - EXIT
echo "Installed ${PLUGIN_DEST}"
echo "Installed ${HELPER_DEST} (root:_coreaudiod, mode 2755)"
echo "Reboot macOS to let Core Audio discover the new HAL plug-in."
