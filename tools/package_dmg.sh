#!/usr/bin/env bash
set -euo pipefail

if [[ "${DEVELOPER_DIR:-}" != "/Applications/Xcode-beta.app/Contents/Developer" ]]; then
  echo "Set DEVELOPER_DIR=/Applications/Xcode-beta.app/Contents/Developer" >&2
  exit 2
fi

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${1:-${ROOT}/build-xcode}"
APP="${BUILD_DIR}/Release/Stellaria Auralis.app"
OUTPUT_DIR="${ROOT}/dist"
STAGE="${BUILD_DIR}/auralis-dmg-stage"
INCLUDE_TEAM_MODELS="${AURALIS_INCLUDE_TEAM_MODELS:-0}"
if [[ "${INCLUDE_TEAM_MODELS}" != "0" && "${INCLUDE_TEAM_MODELS}" != "1" ]]; then
  echo "AURALIS_INCLUDE_TEAM_MODELS must be 0 or 1" >&2
  exit 6
fi
TEAM_MODELS=(guanguanV1 keruanV1 kikiV1 youzhanv2-xi)
INTERNAL_MARKER="auralis-internal-models.json"
if [[ "${INCLUDE_TEAM_MODELS}" == "1" ]]; then
  DMG="${OUTPUT_DIR}/Stellaria-Auralis-0.1.0-team-models.dmg"
else
  DMG="${OUTPUT_DIR}/Stellaria-Auralis-0.1.0-dev.dmg"
fi
CHECKSUM="${DMG}.sha256"

cmake --build "${BUILD_DIR}" --config Release --target StellariaAuralis
[[ -d "${APP}" ]] || { echo "App bundle missing: ${APP}" >&2; exit 3; }

# A reused build may already contain team-only packages. The default flag
# controls copying from support, but never granted approval to redistribute
# assets inherited from the input bundle. Fail before staging any of them.
if [[ "${INCLUDE_TEAM_MODELS}" == "0" ]]; then
  resources="${APP}/Contents/Resources"
  if [[ -e "${resources}/${INTERNAL_MARKER}" || -L "${resources}/${INTERNAL_MARKER}" ]]; then
    echo "Refusing non-team package: internal-model build marker is present" >&2
    exit 6
  fi
  for model in "${TEAM_MODELS[@]}"; do
    restricted="${resources}/Models/${model}.auralis"
    if [[ -e "${restricted}" || -L "${restricted}" ]]; then
      echo "Refusing non-team package: internal model ${model} is already in the input app" >&2
      exit 6
    fi
  done
fi

mkdir -p "${STAGE}" "${OUTPUT_DIR}"
find "${STAGE}" -mindepth 1 -maxdepth 1 -exec rm -rf {} +
ditto "${APP}" "${STAGE}/Stellaria Auralis.app"
ln -s /Applications "${STAGE}/Applications"
cp "${ROOT}/Resources/团队内测说明.txt" "${STAGE}/团队内测说明.txt"

if [[ "${INCLUDE_TEAM_MODELS}" == "1" ]]; then
  SUPPORT_ROOT="${AURALIS_TEAM_SUPPORT_ROOT:-${HOME}/Library/Application Support/Stellaria Auralis}"
  BUNDLE_RESOURCES="${STAGE}/Stellaria Auralis.app/Contents/Resources"
  MODEL_SOURCE="${SUPPORT_ROOT}/Models"
  NEURAL_SOURCE="${SUPPORT_ROOT}/NeuralModels"
  MODEL_DESTINATION="${BUNDLE_RESOURCES}/Models"
  NEURAL_DESTINATION="${BUNDLE_RESOURCES}/NeuralModels"
  mkdir -p "${MODEL_DESTINATION}" "${NEURAL_DESTINATION}"
  for model in "${TEAM_MODELS[@]}"; do
    source_package="${MODEL_SOURCE}/${model}.auralis"
    [[ -d "${source_package}" ]] || {
      echo "Team model missing: ${source_package}" >&2
      exit 4
    }
    ditto "${source_package}" "${MODEL_DESTINATION}/${model}.auralis"
  done
  for asset in hubert_base.pt fcpe_c_v001.pt rmvpe.onnx; do
    [[ -f "${NEURAL_SOURCE}/${asset}" ]] || {
      echo "Neural runtime asset missing: ${NEURAL_SOURCE}/${asset}" >&2
      exit 5
    }
    ditto "${NEURAL_SOURCE}/${asset}" "${NEURAL_DESTINATION}/${asset}"
  done
  cat > "${BUNDLE_RESOURCES}/${INTERNAL_MARKER}" <<'INTERNAL_JSON'
{"schema":"auralis.internal-models.v1","scope":"internal-testing-only","notice":"No redistribution approval is implied."}
INTERNAL_JSON
fi

while IFS= read -r binary; do
  codesign --force --sign - "${binary}"
done < <(find "${STAGE}/Stellaria Auralis.app/Contents" -type f -perm -111)
codesign --force --deep --sign - "${STAGE}/Stellaria Auralis.app"
codesign --verify --deep --strict "${STAGE}/Stellaria Auralis.app"

/usr/bin/find "${DMG}" -delete 2>/dev/null || true
/usr/sbin/diskutil image create from \
  --format UDZO \
  --volumeName "Stellaria Auralis" \
  "${STAGE}" \
  "${DMG}"
(cd "${OUTPUT_DIR}" && /usr/bin/shasum -a 256 "$(basename "${DMG}")") \
  > "${CHECKSUM}"
echo "${DMG}"
