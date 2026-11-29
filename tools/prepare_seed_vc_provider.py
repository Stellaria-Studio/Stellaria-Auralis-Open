#!/usr/bin/env python3
"""Apply the small, audited Apple compatibility layer to Seed-VC CLI."""

from pathlib import Path
import sys


def replace_once_or_verify(text: str, old: str, new: str, label: str) -> str:
    if new in text:
        return text
    if old not in text:
        raise SystemExit(f"Seed-VC compatibility anchor changed: {label}")
    return text.replace(old, new, 1)


def main() -> int:
    if len(sys.argv) != 2:
        raise SystemExit("usage: prepare_seed_vc_provider.py <seed-vc-root>")
    root = Path(sys.argv[1]).resolve()
    path = root / "inference.py"
    text = path.read_text(encoding="utf-8")
    text = replace_once_or_verify(
        text,
        "torch.from_numpy(F0_ori).to(device)",
        "torch.from_numpy(F0_ori).float().to(device)",
        "RMVPE reference float32",
    )
    text = replace_once_or_verify(
        text,
        "torch.from_numpy(F0_alt).to(device)",
        "torch.from_numpy(F0_alt).float().to(device)",
        "RMVPE source float32",
    )
    old_save = (
        "    torchaudio.save(os.path.join(args.output, "
        "f\"vc_{source_name}_{target_name}_{length_adjust}_{diffusion_steps}_"
        "{inference_cfg_rate}.wav\"), vc_wave.cpu(), sr)"
    )
    new_save = (
        "    output_path = os.path.join(args.output, "
        "f\"vc_{source_name}_{target_name}_{length_adjust}_{diffusion_steps}_"
        "{inference_cfg_rate}.wav\")\n"
        "    peak = vc_wave.abs().max().item()\n"
        "    if peak > 0.98:\n"
        "        vc_wave.mul_(0.98 / peak)\n"
        "    __import__(\"soundfile\").write(output_path, "
        "vc_wave.squeeze(0).cpu().numpy(), sr, subtype=\"FLOAT\")"
    )
    text = replace_once_or_verify(
        text, old_save, new_save, "float WAV output and peak safety"
    )
    path.write_text(text, encoding="utf-8")

    # The training path calls RMVPE's batched API instead of inference.py.
    # NumPy decoding produces float64 by default, which Metal cannot represent.
    rmvpe_path = root / "modules/rmvpe.py"
    rmvpe = rmvpe_path.read_text(encoding="utf-8")
    rmvpe = replace_once_or_verify(
        rmvpe,
        "f0s = torch.from_numpy(f0s).to(self.device)",
        "f0s = torch.from_numpy(f0s).float().to(self.device)",
        "RMVPE training batch float32",
    )
    rmvpe_path.write_text(rmvpe, encoding="utf-8")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
