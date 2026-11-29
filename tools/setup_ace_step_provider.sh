#!/bin/bash
set -euo pipefail

PROVIDER_ROOT="${AURALIS_PROVIDER_ROOT:-$HOME/Library/Application Support/Stellaria Auralis/Providers}"
SOURCE_DIR="${AURALIS_ACE_STEP_SOURCE:-$PROVIDER_ROOT/ace-step-1.5}"
CHECKPOINT_DIR="${AURALIS_ACE_STEP_MODELS:-$PROVIDER_ROOT/Models/ace-step-1.5}"
UPSTREAM="https://github.com/ace-step/ACE-Step-1.5.git"
CLIENT="$(cd "$(dirname "$0")" && pwd)/auralis_ace_step_client.py"
PID_FILE="$PROVIDER_ROOT/ace-step-server.pid"
UV_BIN="${AURALIS_UV_BIN:-}"

usage() {
  echo "usage: $0 install-code|sync|fetch-models|start|stop|health|models"
}

require_uv() {
  if [ -z "$UV_BIN" ]; then
    if command -v uv >/dev/null 2>&1; then
      UV_BIN="$(command -v uv)"
    else
      for candidate in \
        "$HOME/.local/bin/uv" \
        "$HOME/.cargo/bin/uv" \
        "/opt/homebrew/bin/uv" \
        "/usr/local/bin/uv"; do
        if [ -x "$candidate" ]; then
          UV_BIN="$candidate"
          break
        fi
      done
    fi
  fi
  if [ -z "$UV_BIN" ] || [ ! -x "$UV_BIN" ]; then
    echo "uv is required. Install it from https://docs.astral.sh/uv/." >&2
    exit 2
  fi
  # Finder-launched apps inherit a deliberately small PATH. The upstream
  # launcher invokes `uv` by name, so make the resolved binary visible to it.
  export PATH="$(dirname "$UV_BIN"):/opt/homebrew/bin:/usr/local/bin:$PATH"
}

verify_checkout() {
  if [ ! -d "$SOURCE_DIR/.git" ]; then
    echo "ACE-Step source is not installed at $SOURCE_DIR" >&2
    exit 3
  fi
  local remote
  remote="$(git -C "$SOURCE_DIR" remote get-url origin)"
  case "$remote" in
    "$UPSTREAM"|"https://github.com/ACE-Step/ACE-Step-1.5.git")
      ;;
    *)
      echo "Refusing unexpected ACE-Step origin: $remote" >&2
      exit 4
      ;;
  esac
}

bind_models() {
  mkdir -p "$CHECKPOINT_DIR"
  local source_checkpoints="$SOURCE_DIR/checkpoints"
  if [ -L "$source_checkpoints" ]; then
    local target
    target="$(readlink "$source_checkpoints")"
    if [ "$target" != "$CHECKPOINT_DIR" ]; then
      echo "Refusing unexpected ACE-Step checkpoints link: $target" >&2
      exit 5
    fi
    return
  fi
  if [ -d "$source_checkpoints" ]; then
    if find "$source_checkpoints" -mindepth 1 -print -quit | grep -q .; then
      echo "Refusing to replace non-empty upstream checkpoints directory." >&2
      echo "Move it aside, then rerun this command: $source_checkpoints" >&2
      exit 6
    fi
    rmdir "$source_checkpoints"
  elif [ -e "$source_checkpoints" ]; then
    echo "Refusing unexpected checkpoints path: $source_checkpoints" >&2
    exit 7
  fi
  ln -s "$CHECKPOINT_DIR" "$source_checkpoints"
}

install_code() {
  require_uv
  mkdir -p "$PROVIDER_ROOT" "$CHECKPOINT_DIR"
  if [ ! -e "$SOURCE_DIR" ]; then
    git clone --filter=blob:none --depth=1 "$UPSTREAM" "$SOURCE_DIR"
  fi
  verify_checkout
  if [ -f "$SOURCE_DIR/uv.lock" ]; then
    "$UV_BIN" sync --directory "$SOURCE_DIR" --locked
  else
    "$UV_BIN" sync --directory "$SOURCE_DIR"
  fi
  bind_models
  echo "ACE-Step code and environment are ready at $SOURCE_DIR"
  echo "Models remain opt-in. Run '$0 fetch-models' when ready for the ~10 GB download."
}

sync_code() {
  require_uv
  verify_checkout
  git -C "$SOURCE_DIR" pull --ff-only
  if [ -f "$SOURCE_DIR/uv.lock" ]; then
    "$UV_BIN" sync --directory "$SOURCE_DIR" --locked
  else
    "$UV_BIN" sync --directory "$SOURCE_DIR"
  fi
}

fetch_models() {
  require_uv
  verify_checkout
  bind_models
  mkdir -p "$CHECKPOINT_DIR"
  export ACESTEP_CHECKPOINTS_DIR="$CHECKPOINT_DIR"
  "$UV_BIN" run --directory "$SOURCE_DIR" acestep-download
}

start_server() {
  require_uv
  verify_checkout
  bind_models
  mkdir -p "$CHECKPOINT_DIR"
  export ACESTEP_CHECKPOINTS_DIR="$CHECKPOINT_DIR"
  export ACESTEP_API_HOST="${ACESTEP_API_HOST:-127.0.0.1}"
  export ACESTEP_API_PORT="${ACESTEP_API_PORT:-8001}"
  export ACESTEP_LM_BACKEND=mlx
  # The official unified download currently includes the 1.7B LM. Without an
  # explicit choice the upstream macOS server selects 4B on high-memory Macs
  # and starts an unexpected extra ~8.4 GB download.
  export ACESTEP_LM_MODEL_PATH="${ACESTEP_LM_MODEL_PATH:-acestep-5Hz-lm-1.7B}"
  echo "$$" > "$PID_FILE"
  exec "$SOURCE_DIR/start_api_server_macos.sh"
}

stop_server() {
  if [ ! -f "$PID_FILE" ]; then
    echo "ACE-Step service is not managed by Auralis."
    return
  fi
  local pid command
  pid="$(tr -cd '0-9' < "$PID_FILE")"
  if [ -z "$pid" ]; then
    echo "Invalid ACE-Step PID file." >&2
    exit 8
  fi
  command="$(ps -p "$pid" -o command= 2>/dev/null || true)"
  if [ -n "$command" ]; then
    case "$command" in
      *"ace-step-1.5"*|*"setup_ace_step_provider.sh"*)
        kill -TERM -- "-$pid" 2>/dev/null || kill -TERM "$pid"
        ;;
      *)
        echo "Refusing to stop unrelated PID $pid: $command" >&2
        exit 9
        ;;
    esac
  fi
  rm -f "$PID_FILE"
  echo "ACE-Step service stopped."
}

case "${1:-}" in
  install-code)
    install_code
    ;;
  sync)
    sync_code
    ;;
  fetch-models)
    fetch_models
    ;;
  start)
    start_server
    ;;
  stop)
    stop_server
    ;;
  health)
    exec /usr/bin/python3 "$CLIENT" health
    ;;
  models)
    exec /usr/bin/python3 "$CLIENT" models
    ;;
  *)
    usage >&2
    exit 1
    ;;
esac
