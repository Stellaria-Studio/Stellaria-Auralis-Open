#!/bin/zsh
set -euo pipefail

root="${HOME}/Library/Application Support/Stellaria Auralis/Providers"
script_root="${0:A:h}"
uv_bin="${UV_BIN:-$(command -v uv || true)}"
mode="${1:---all}"

if [[ -z "${uv_bin}" ]]; then
  for candidate in /opt/homebrew/bin/uv /usr/local/bin/uv; do
    if [[ -x "${candidate}" ]]; then
      uv_bin="${candidate}"
      break
    fi
  done
fi
if [[ -z "${uv_bin}" ]]; then
  print -u2 "Auralis Provider setup requires uv (https://docs.astral.sh/uv/)."
  exit 2
fi
mkdir -p "${root}"

install_demucs() {
  local env="${root}/demucs-env"
  local model="${root}/Models/demucs-htdemucs-6s"
  if [[ ! -x "${env}/bin/python" ]]; then
    "${uv_bin}" venv --python 3.11 "${env}"
  fi
  # Demucs 4.1.0 imports NumPy at module load but its published dependency
  # metadata currently does not pull NumPy into a clean environment.
  "${uv_bin}" pip install --python "${env}/bin/python" demucs numpy soundfile
  "${env}/bin/python" -m demucs --help >/dev/null
  mkdir -p "${model}"
  if [[ ! -f "${model}/LICENSE" ]]; then
    /usr/bin/curl -L --fail --retry 5 --retry-delay 2 \
      -o "${model}/LICENSE" \
      https://raw.githubusercontent.com/facebookresearch/demucs/main/LICENSE
  fi
  print -r -- \
    "cf9b17822d1fcd4ff32ccbe14183386fb3adf6f2ff92dc184130823f7fc28173  ${model}/LICENSE" | \
    /usr/bin/shasum -a 256 -c -
  "${env}/bin/python" - <<'PY'
from demucs.pretrained import get_model

model = get_model("htdemucs_6s")
expected = {"vocals", "drums", "bass", "guitar", "piano", "other"}
if set(model.sources) != expected:
    raise RuntimeError(f"unexpected htdemucs_6s sources: {model.sources}")
print("Demucs HT 6-track ready")
PY
  : > "${root}/demucs.ready"
}

install_mel_roformer() {
  local env="${root}/roformer-mlx-env"
  local model="${root}/Models/mel-roformer-kim-vocal-2-mlx"
  if [[ ! -x "${env}/bin/python" ]]; then
    "${uv_bin}" venv --python 3.11 "${env}"
  fi
  "${uv_bin}" pip install --python "${env}/bin/python" \
    "mlx-audio>=0.4.6" soundfile "huggingface_hub[hf_xet]"
  MEL_ROFORMER_MODEL="${model}" HF_HUB_DOWNLOAD_TIMEOUT=300 \
    "${env}/bin/python" - <<'PY'
import hashlib
import os
from pathlib import Path
from huggingface_hub import snapshot_download

model = Path(os.environ["MEL_ROFORMER_MODEL"])
snapshot_download(
    "mlx-community/mel-roformer-kim-vocal-2-mlx",
    revision="64cbfcb004e39430e5f584552c05949440ec39ce",
    local_dir=model,
    allow_patterns=["config.json", "model.safetensors", "LICENSE", "README.md"],
)
required = [model / name for name in ("config.json", "model.safetensors", "LICENSE")]
if not all(path.is_file() for path in required):
    raise RuntimeError("Mel-RoFormer model assets are incomplete")
digest = hashlib.sha256()
with (model / "model.safetensors").open("rb") as stream:
    for block in iter(lambda: stream.read(4 << 20), b""):
        digest.update(block)
expected = "312c38e5b698f8dfaa4d6064e8f79010744825828917871a9d22673a43eb7fe5"
if digest.hexdigest() != expected:
    raise RuntimeError(f"Mel-RoFormer weight checksum mismatch: {digest.hexdigest()}")
PY
  "${env}/bin/python" -c \
    'from mlx_audio.sts.models.mel_roformer import MelRoFormer; print("MLX Mel-RoFormer ready")'
  : > "${root}/mel-roformer.ready"
}

install_singer_identity() {
  local env="${root}/speaker-id-env"
  local model="${root}/Models/singer-identity"
  if [[ ! -x "${env}/bin/python" ]]; then
    "${uv_bin}" venv --python 3.11 "${env}"
  fi
  "${uv_bin}" pip install --python "${env}/bin/python" \
    torch numpy soundfile huggingface_hub
  SINGER_IDENTITY_MODEL="${model}" HF_HUB_DOWNLOAD_TIMEOUT=300 \
    "${env}/bin/python" - <<'PY'
import hashlib
import os
from pathlib import Path
from urllib.request import urlopen
from huggingface_hub import snapshot_download

model = Path(os.environ["SINGER_IDENTITY_MODEL"])
snapshot_download(
    "BernardoTorres/singer-identity",
    revision="55e09cdfcd733b1c01f2b94f316a0280995a909e",
    local_dir=model,
    allow_patterns=["byol/model.ts", "byol/hyperparams.yaml"],
)
license_url = (
    "https://raw.githubusercontent.com/SonyCSLParis/ssl-singer-identity/"
    "24751d11c6c169adc53be906fd36560df447f974/LICENSE"
)
license_path = model / "LICENSE"
license_path.write_bytes(urlopen(license_url, timeout=60).read())
required = [model / "byol/model.ts", model / "byol/hyperparams.yaml", license_path]
if not all(path.is_file() for path in required):
    raise RuntimeError("Singer Identity model assets are incomplete")

def sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(4 << 20), b""):
            digest.update(block)
    return digest.hexdigest()

expected_model = "e658943ca6ec063cbdafda0b7a8be5ff7b78b66cf9e4aaaddead41edc4d937a0"
expected_license = "6b309d9cabd7bcbe2c46671642703da6542c55d02ac4210b0bc5e20f2ceeedc3"
if sha256(model / "byol/model.ts") != expected_model:
    raise RuntimeError("Singer Identity weight checksum mismatch")
if sha256(license_path) != expected_license:
    raise RuntimeError("Singer Identity license checksum mismatch")
PY
  "${env}/bin/python" - <<'PY'
import os
from pathlib import Path
import torch

model = (
    Path.home() /
    "Library/Application Support/Stellaria Auralis/Providers/Models/"
    "singer-identity/byol/model.ts"
)
torch.jit.load(str(model), map_location="cpu").eval()
print("Singer Identity BYOL ready")
PY
  : > "${root}/singer-identity.ready"
}

install_seed_vc() {
  local repo="${root}/seed-vc"
  local env="${root}/seed-vc-env"
  local filtered_requirements
  if [[ ! -d "${repo}/.git" ]]; then
    git clone --depth 1 https://github.com/Plachtaa/seed-vc.git "${repo}"
  else
    git -C "${repo}" pull --ff-only
  fi
  if [[ ! -x "${env}/bin/python" ]]; then
    "${uv_bin}" venv --python 3.11 "${env}"
  fi
  # The upstream macOS requirements put per-requirement `--pre` switches on
  # torch lines. pip accepts that syntax inconsistently and uv deliberately
  # rejects it. Install the native arm64 PyTorch family first, then consume the
  # remaining upstream pins unchanged.
  "${uv_bin}" pip install --python "${env}/bin/python" \
    torch torchvision torchaudio torchcodec
  filtered_requirements="$(mktemp -t auralis-seed-vc-requirements)"
  /usr/bin/sed \
    -e '/^--extra-index-url /d' \
    -e '/^torch --pre /d' \
    -e '/^torchvision --pre /d' \
    -e '/^torchaudio --pre /d' \
    "${repo}/requirements-mac.txt" > "${filtered_requirements}"
  "${uv_bin}" pip install --python "${env}/bin/python" \
    -r "${filtered_requirements}"
  rm -f "${filtered_requirements}"
  "${env}/bin/python" -c 'import torch; print(torch.backends.mps.is_available())'
  # The CLI path missed the MPS float32 conversion already present in
  # upstream app_svc.py and seed_vc_wrapper.py. RMVPE returns NumPy float64,
  # which Apple MPS cannot represent. Keep the compatibility patch confined
  # to the separately licensed Provider checkout.
  /usr/bin/python3 "${script_root}/prepare_seed_vc_provider.py" "${repo}"
  /usr/bin/grep -q \
    'torch.from_numpy(F0_ori).float().to(device)' \
    "${repo}/inference.py"
  /usr/bin/grep -q \
    'torch.from_numpy(f0s).float().to(self.device)' \
    "${repo}/modules/rmvpe.py"
  : > "${repo}/.auralis-provider-ready"
}

install_gpt_sovits() {
  local repo="${root}/GPT-SoVITS"
  local env="${root}/gpt-sovits-env"
  local nltk_root
  local nltk_staging
  if [[ ! -d "${repo}/.git" ]]; then
    git clone --depth 1 https://github.com/RVC-Boss/GPT-SoVITS.git "${repo}"
  else
    git -C "${repo}" pull --ff-only
  fi
  if [[ ! -x "${env}/bin/python" ]]; then
    "${uv_bin}" venv --python 3.11 "${env}"
  fi
  "${uv_bin}" pip install --python "${env}/bin/python" -r "${repo}/requirements.txt"
  # New torchaudio releases delegate file decoding to TorchCodec, while the
  # upstream requirements currently omit it on macOS.
  "${uv_bin}" pip install --python "${env}/bin/python" torchcodec resampy "setuptools<81"
  "${env}/bin/python" -c 'import torch; print(torch.backends.mps.is_available())'
  # g2p_en asks NLTK to download these resources implicitly on first use.
  # Finder-launched apps and offline installations cannot rely on that network
  # side effect, so cache the small, checksum-pinned front-end assets here.
  nltk_root="${repo}/GPT_SoVITS/pretrained_models/nltk_data"
  if [[ ! -f "${nltk_root}/corpora/cmudict/cmudict" || \
        ! -f "${nltk_root}/taggers/averaged_perceptron_tagger_eng/averaged_perceptron_tagger_eng.weights.json" || \
        ! -f "${nltk_root}/taggers/averaged_perceptron_tagger/averaged_perceptron_tagger.pickle" ]]; then
    nltk_staging="$(mktemp -d -t auralis-nltk)"
    /usr/bin/curl -L --fail --retry 5 --retry-delay 2 \
      -o "${nltk_staging}/cmudict.zip" \
      https://raw.githubusercontent.com/nltk/nltk_data/gh-pages/packages/corpora/cmudict.zip
    /usr/bin/curl -L --fail --retry 5 --retry-delay 2 \
      -o "${nltk_staging}/averaged_perceptron_tagger_eng.zip" \
      https://raw.githubusercontent.com/nltk/nltk_data/gh-pages/packages/taggers/averaged_perceptron_tagger_eng.zip
    /usr/bin/curl -L --fail --retry 5 --retry-delay 2 \
      -o "${nltk_staging}/averaged_perceptron_tagger.zip" \
      https://raw.githubusercontent.com/nltk/nltk_data/gh-pages/packages/taggers/averaged_perceptron_tagger.zip
    (
      cd "${nltk_staging}"
      print -r -- "d07cca47fd72ad32ea9d8ad1219f85301eeaf4568f8b6b73747506a71fb5afd6  cmudict.zip" | \
        /usr/bin/shasum -a 256 -c -
      print -r -- "6025f530624335c67d6547d44757b357b4e79bae030a0383e9887a92c1718f0b  averaged_perceptron_tagger_eng.zip" | \
        /usr/bin/shasum -a 256 -c -
      print -r -- "e1f13cf2532daadfd6f3bc481a49859f0b8ea6432ccdcd83e6a49a5f19008de9  averaged_perceptron_tagger.zip" | \
        /usr/bin/shasum -a 256 -c -
    )
    mkdir -p "${nltk_root}/corpora" "${nltk_root}/taggers"
    /usr/bin/unzip -oq "${nltk_staging}/cmudict.zip" -d "${nltk_root}/corpora"
    /usr/bin/unzip -oq "${nltk_staging}/averaged_perceptron_tagger_eng.zip" \
      -d "${nltk_root}/taggers"
    /usr/bin/unzip -oq "${nltk_staging}/averaged_perceptron_tagger.zip" \
      -d "${nltk_root}/taggers"
    /bin/rm -r "${nltk_staging}"
  fi
  GPT_SOVITS_REPO="${repo}" HF_HUB_DISABLE_XET=1 HF_HUB_DOWNLOAD_TIMEOUT=300 \
    "${env}/bin/python" - <<'PY'
import os
import time
from huggingface_hub import snapshot_download
error = None
for attempt in range(30):
    try:
        snapshot_download(
            "lj1995/GPT-SoVITS",
            local_dir=os.path.join(os.environ["GPT_SOVITS_REPO"], "GPT_SoVITS/pretrained_models"),
            allow_patterns=[
                "chinese-hubert-base/*",
                "chinese-roberta-wwm-ext-large/*",
                "gsv-v2final-pretrained/s1bert25hz-5kh-longer-epoch=12-step=369668.ckpt",
                "gsv-v2final-pretrained/s2G2333k.pth",
                "gsv-v2final-pretrained/s2D2333k.pth",
                "sv/pretrained_eres2netv2w24s4ep4.ckpt",
            ],
            max_workers=1,
        )
        error = None
        break
    except Exception as caught:
        error = caught
        print(f"GPT-SoVITS asset download interrupted; resuming ({attempt + 1}/30): {caught}")
        time.sleep(2)
if error is not None:
    raise error
PY
  GPT_SOVITS_REPO="${repo}" "${env}/bin/python" - <<'PY'
import os
from pathlib import Path
import sys
repo = Path(os.environ["GPT_SOVITS_REPO"])
cache = repo / "GPT_SoVITS/pretrained_models/fast_langdetect"
cache.mkdir(parents=True, exist_ok=True)
os.chdir(repo)
sys.path.insert(0, str(repo / "GPT_SoVITS"))
from text.LangSegmenter import langsegmenter
langsegmenter.fast_langdetect.detect("星垂野语音", model="full")
from text import chinese2
chinese2.g2p("星垂野语音")
os.environ["NLTK_DATA"] = str(repo / "GPT_SoVITS/pretrained_models/nltk_data")
import nltk
nltk.data.path.insert(0, os.environ["NLTK_DATA"])
nltk.data.find("corpora/cmudict")
nltk.data.find("taggers/averaged_perceptron_tagger_eng")
g2pw_model = repo / "GPT_SoVITS/text/G2PWModel/g2pW.onnx"
g2pw_archive = repo / "GPT_SoVITS/text/G2PWModel_1.1.zip"
if not g2pw_model.is_file():
    raise RuntimeError("GPT-SoVITS G2PW model preparation failed")
g2pw_archive.unlink(missing_ok=True)
sv_model = (
    repo / "GPT_SoVITS/pretrained_models/sv/"
    "pretrained_eres2netv2w24s4ep4.ckpt"
)
if not sv_model.is_file():
    raise RuntimeError("GPT-SoVITS speaker verification model is missing")
PY
  : > "${repo}/.auralis-models-ready"
  : > "${repo}/.auralis-provider-ready"
  if [[ -f "${repo}/GPT_SoVITS/s1_train.py" && \
        -f "${repo}/GPT_SoVITS/s2_train.py" && \
        -f "${repo}/GPT_SoVITS/pretrained_models/gsv-v2final-pretrained/s2D2333k.pth" ]]; then
    : > "${repo}/.auralis-training-ready"
  fi
}

install_training_tools() {
  local env="${root}/training-tools-env"
  if [[ ! -x "${env}/bin/python" ]]; then
    "${uv_bin}" venv --python 3.11 "${env}"
  fi
  # MLX Whisper keeps transcript generation local and uses Apple Silicon
  # directly. Model weights remain in the user's Hugging Face cache.
  "${uv_bin}" pip install --python "${env}/bin/python" mlx-whisper
  "${env}/bin/python" -c 'import mlx_whisper; print("MLX Whisper ready")'
  : > "${root}/training-tools.ready"
}

install_basic_pitch() {
  local env="${root}/basic-pitch-env"
  if [[ ! -x "${env}/bin/python" ]]; then
    "${uv_bin}" venv --python 3.11 "${env}"
  fi
  "${uv_bin}" pip install --python "${env}/bin/python" \
    "basic-pitch[onnx]==0.4.0" "scipy>=1.16" "setuptools<81" imageio-ffmpeg mido
  # basic-pitch declares Core ML unconditionally on Darwin and prefers it over
  # ONNX. The current coremltools/SciPy wheel combination is not loadable on
  # macOS 27 beta, so remove that optional backend and select the shipped ONNX
  # graph deterministically.
  "${uv_bin}" pip uninstall --python "${env}/bin/python" coremltools
  "${env}/bin/python" - <<'PY'
from basic_pitch import ICASSP_2022_MODEL_PATH
from basic_pitch.inference import Model
assert str(ICASSP_2022_MODEL_PATH).endswith(".onnx"), ICASSP_2022_MODEL_PATH
model = Model(ICASSP_2022_MODEL_PATH)
print(f"Basic Pitch ready: {ICASSP_2022_MODEL_PATH}")
PY
  : > "${root}/basic-pitch.ready"
}

install_rvc() {
  local repo="${root}/rvc-webui"
  local env="${root}/rvc-env"
  local filtered_requirements
  local faiss_extension
  local faiss_library
  local developer_dir="/Applications/Xcode-beta.app/Contents/Developer"
  if [[ ! -d "${repo}/.git" ]]; then
    git clone --depth 1 \
      https://github.com/RVC-Project/Retrieval-based-Voice-Conversion-WebUI.git \
      "${repo}"
  else
    git -C "${repo}" pull --ff-only
  fi
  if [[ ! -x "${env}/bin/python" ]]; then
    "${uv_bin}" venv --python 3.12 "${env}"
  fi
  "${uv_bin}" pip install --python "${env}/bin/python" \
    torch torchvision torchaudio huggingface_hub
  filtered_requirements="$(mktemp -t auralis-rvc-requirements)"
  /usr/bin/sed \
    -e '/^--index-url /d' \
    -e '/^--extra-index-url /d' \
    -e '/^torch==/d' \
    -e '/^torchaudio==/d' \
    -e '/^torchvision==/d' \
    -e '/^torch-directml/d' \
    "${repo}/requirments_cpu_py312.txt" > "${filtered_requirements}"
  "${uv_bin}" pip install --python "${env}/bin/python" \
    -r "${filtered_requirements}"
  rm -f "${filtered_requirements}"
  # macOS arm64 wheels for torch and faiss-cpu currently ship separate copies
  # of libomp. Loading both aborts (or segfaults during index search). Make the
  # two FAISS binaries resolve the already-loaded PyTorch runtime instead of
  # enabling KMP_DUPLICATE_LIB_OK, whose own diagnostic calls unsafe.
  faiss_extension="$("${env}/bin/python" -c \
    'import importlib.util; print(importlib.util.find_spec("faiss._swigfaiss").origin)')"
  faiss_library="${faiss_extension:h}/libfaiss.dylib"
  if [[ ! -d "${developer_dir}" ]]; then
    developer_dir="$(/usr/bin/xcode-select -p)"
  fi
  for binary in "${faiss_extension}" "${faiss_library}"; do
    if DEVELOPER_DIR="${developer_dir}" /usr/bin/xcrun otool -L "${binary}" | \
         /usr/bin/grep -q '@loader_path/.dylibs/libomp.dylib'; then
      DEVELOPER_DIR="${developer_dir}" /usr/bin/xcrun install_name_tool \
        -change @loader_path/.dylibs/libomp.dylib \
        @loader_path/../torch/lib/libomp.dylib "${binary}"
      /usr/bin/codesign --force --sign - "${binary}"
    fi
  done
  "${env}/bin/python" -c \
    'import faiss,numpy as np,torch; i=faiss.IndexFlatL2(8); i.add(np.zeros((2,8),dtype=np.float32)); assert i.search(np.zeros((1,8),dtype=np.float32),1)[0].shape == (1,1)'
  RVC_REPO="${repo}" AURALIS_PROVIDER_ROOT="${root}" \
    HF_HUB_DISABLE_XET=1 HF_HUB_DOWNLOAD_TIMEOUT=60 \
    "${env}/bin/python" - <<'PY'
import hashlib
import os
from pathlib import Path
import shutil
from huggingface_hub import snapshot_download, hf_hub_download
repo = Path(os.environ["RVC_REPO"])
snapshot_download(
    "lj1995/VoiceConversionWebUI", local_dir=repo / "assets",
    # Offline conversion uses a user checkpoint; generator/discriminator
    # presets are training assets and would add more than a gigabyte here.
    allow_patterns=["hubert_base/*"],
)
rmvpe_sha = "6d62215f4306e3ca278246188607209f09af3dc77ed4232efdd069798c4ec193"
shared = (Path(os.environ["AURALIS_PROVIDER_ROOT"]) / "seed-vc/checkpoints/"
          "models--lj1995--VoiceConversionWebUI/blobs" / rmvpe_sha)
digest = hashlib.sha256()
if shared.is_file():
    with shared.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
if not shared.is_file() or digest.hexdigest() != rmvpe_sha:
    shared = Path(hf_hub_download("lj1995/VoiceConversionWebUI", "rmvpe.pt"))
target = repo / "assets/rmvpe/rmvpe.pt"
target.parent.mkdir(parents=True, exist_ok=True)
shutil.copy2(shared, target)
PY
  "${env}/bin/python" -c 'import torch; print(torch.__version__)'
  /usr/bin/python3 "${script_root}/prepare_rvc_provider.py" "${repo}"
  /usr/bin/grep -q 'weights_only=True' "${repo}/infer/vc/modules.py"
  : > "${repo}/.auralis-provider-ready"
}

install_rvc_training() {
  local repo="${root}/rvc-webui"
  local env="${root}/rvc-env"
  local local_assets="${AURALIS_RVC_TRAINING_ASSET_DIR:-${script_root:h:h}/RVCMAX_Nvidia_xiaoyuan/RVC_Core/assets/pretrained_v2}"
  install_rvc
  mkdir -p "${repo}/assets/pretrained_v2"
  # The audited Windows development fixture contains byte-identical upstream
  # MIT RVC presets. Reuse them locally when available; release bundles do not
  # include that fixture and therefore resume from Hugging Face as usual.
  if [[ -f "${local_assets}/f0G48k.pth" && -f "${local_assets}/f0D48k.pth" && \
        "$(/usr/bin/shasum -a 256 "${local_assets}/f0G48k.pth" | /usr/bin/awk '{print $1}')" == "b5d51f589cc3632d4eae36a315b4179397695042edc01d15312e1bddc2b764a4" && \
        "$(/usr/bin/shasum -a 256 "${local_assets}/f0D48k.pth" | /usr/bin/awk '{print $1}')" == "2269b73c7a4cf34da09aea99274dabf99b2ddb8a42cbfb065fb3c0aa9a2fc748" ]]; then
    /bin/cp -p "${local_assets}/f0G48k.pth" "${repo}/assets/pretrained_v2/f0G48k.pth"
    /bin/cp -p "${local_assets}/f0D48k.pth" "${repo}/assets/pretrained_v2/f0D48k.pth"
  fi
  RVC_REPO="${repo}" HF_HUB_DISABLE_XET=1 HF_HUB_DOWNLOAD_TIMEOUT=60 \
    "${env}/bin/python" - <<'PY'
import os
from pathlib import Path
from huggingface_hub import snapshot_download
repo = Path(os.environ["RVC_REPO"])
snapshot_download(
    "lj1995/VoiceConversionWebUI", local_dir=repo / "assets",
    allow_patterns=["pretrained_v2/f0G48k.pth", "pretrained_v2/f0D48k.pth"],
)
required = [
    repo / "assets/pretrained_v2/f0G48k.pth",
    repo / "assets/pretrained_v2/f0D48k.pth",
    repo / "train/train.py",
    repo / "train/train_index.py",
]
if not all(path.is_file() for path in required):
    raise RuntimeError("RVC v2 training assets are incomplete")
PY
  : > "${repo}/.auralis-training-ready"
}

case "${mode}" in
  --demucs) install_demucs ;;
  --mel-roformer) install_mel_roformer ;;
  --singer-identity) install_singer_identity ;;
  --seed-vc) install_seed_vc ;;
  --gpt-sovits) install_gpt_sovits ;;
  --rvc) install_rvc ;;
  --training-tools) install_training_tools ;;
  --basic-pitch) install_basic_pitch ;;
  --rvc-training) install_rvc_training ;;
  --all)
    install_demucs
    install_mel_roformer
    install_singer_identity
    install_seed_vc
    install_gpt_sovits
    install_rvc
    install_training_tools
    install_basic_pitch
    ;;
  *)
    print -u2 "usage: $0 [--all|--demucs|--mel-roformer|--singer-identity|--seed-vc|--gpt-sovits|--rvc|--training-tools|--basic-pitch|--rvc-training]"
    exit 2
    ;;
esac

print "Auralis providers installed under: ${root}"
