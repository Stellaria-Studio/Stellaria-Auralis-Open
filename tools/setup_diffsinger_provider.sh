#!/bin/bash
set -euo pipefail

PROVIDER_ROOT="${AURALIS_PROVIDER_ROOT:-$HOME/Library/Application Support/Stellaria Auralis/Providers}"
SOURCE_DIR="${AURALIS_DIFFSINGER_SOURCE:-$PROVIDER_ROOT/DiffSinger}"
ENV_DIR="${AURALIS_DIFFSINGER_ENV:-$PROVIDER_ROOT/diffsinger-env}"
UPSTREAM="https://github.com/openvpi/DiffSinger.git"

usage() {
  echo "usage: $0 install|sync|doctor|import-model MODEL_DIRECTORY"
}

require_uv() {
  if ! command -v uv >/dev/null 2>&1; then
    echo "uv is required. Install it from https://docs.astral.sh/uv/." >&2
    exit 2
  fi
}

verify_checkout() {
  if [ ! -d "$SOURCE_DIR/.git" ]; then
    echo "DiffSinger source is not installed at $SOURCE_DIR" >&2
    exit 3
  fi
  local remote
  remote="$(git -C "$SOURCE_DIR" remote get-url origin)"
  case "$remote" in
    "$UPSTREAM"|"https://github.com/OpenVPI/DiffSinger.git")
      ;;
    *)
      echo "Refusing unexpected DiffSinger origin: $remote" >&2
      exit 4
      ;;
  esac
}

install_provider() {
  require_uv
  mkdir -p "$PROVIDER_ROOT"
  if [ ! -e "$SOURCE_DIR" ]; then
    git clone --filter=blob:none --depth=1 "$UPSTREAM" "$SOURCE_DIR"
  fi
  verify_checkout
  if [ ! -x "$ENV_DIR/bin/python" ]; then
    uv venv --python 3.11 "$ENV_DIR"
  fi
  uv pip install --python "$ENV_DIR/bin/python" torch
  uv pip install --python "$ENV_DIR/bin/python" \
    -r "$SOURCE_DIR/requirements.txt"
  doctor
}

sync_provider() {
  require_uv
  verify_checkout
  git -C "$SOURCE_DIR" pull --ff-only
  uv pip install --python "$ENV_DIR/bin/python" \
    -r "$SOURCE_DIR/requirements.txt"
  doctor
}

doctor() {
  verify_checkout
  if [ ! -x "$ENV_DIR/bin/python" ]; then
    echo "DiffSinger environment is missing at $ENV_DIR" >&2
    exit 5
  fi
  (
    cd "$SOURCE_DIR"
    "$ENV_DIR/bin/python" scripts/infer.py acoustic --help >/dev/null
  )
  touch "$PROVIDER_ROOT/diffsinger.ready"
  echo "DiffSinger Provider code and CLI are ready."
  echo "No voice model is implied. Import an explicitly licensed compatible model separately."
}

import_model() {
  verify_checkout
  local source="${1:-}"
  if [ -z "$source" ] || [ ! -d "$source" ]; then
    echo "MODEL_DIRECTORY must exist." >&2
    exit 6
  fi
  if [ ! -f "$source/LICENSE" ] && [ ! -f "$source/LICENSE.txt" ] \
      && [ ! -f "$source/LICENSE.md" ]; then
    echo "Refusing a model directory without an adjacent LICENSE file." >&2
    exit 7
  fi
  local name destination
  name="$(basename "$source")"
  destination="$SOURCE_DIR/checkpoints/$name"
  if [ -e "$destination" ]; then
    echo "Refusing to overwrite existing model: $destination" >&2
    exit 8
  fi
  mkdir -p "$SOURCE_DIR/checkpoints"
  cp -R "$source" "$destination"
  echo "Imported licensed model at $destination"
}

case "${1:-}" in
  install)
    install_provider
    ;;
  sync)
    sync_provider
    ;;
  doctor)
    doctor
    ;;
  import-model)
    import_model "${2:-}"
    ;;
  *)
    usage >&2
    exit 1
    ;;
esac
