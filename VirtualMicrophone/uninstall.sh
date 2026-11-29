#!/usr/bin/env bash
set -euo pipefail

PLUGIN_DEST="/Library/Audio/Plug-Ins/HAL/AuralisVirtualMicrophone.driver"
HELPER_DEST="/Library/PrivilegedHelperTools/com.stellaria.auralis.ring-create"

if [[ ! -e "${PLUGIN_DEST}" && ! -e "${HELPER_DEST}" ]]; then
  echo "Stellaria Auralis virtual microphone is not installed."
  exit 0
fi

sudo /bin/rm -rf "${PLUGIN_DEST}"
sudo /bin/rm -f "${HELPER_DEST}"
echo "Removed ${PLUGIN_DEST}"
echo "Removed ${HELPER_DEST}"
echo "Reboot macOS to complete removal from Core Audio."
