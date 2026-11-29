#!/usr/bin/env python3
"""Build a versioned qualification pack from real StSL code/contracts, not models.

The source allowlist is authoritative. A missing compiler, malformed table,
failed entry or mismatched contract aborts publication. Existing paths are never
replaced, and failed staging directories remain available for diagnosis.
"""
import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess
import tempfile


def digest(data):
    return hashlib.sha256(data).hexdigest()


def canonical(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":"), ensure_ascii=True).encode()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--family", choices=("rvc", "hubert", "fcpe", "rmvpe"), required=True)
    parser.add_argument("--compiler", type=Path, required=True)
    parser.add_argument("--stsl-root", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    variants = parser.add_mutually_exclusive_group()
    variants.add_argument("--metal-tiled-convolution", action="store_true",
                        help="Opt in to the explicit Metal Conv1D tiled16 candidate; does not qualify a model or install it")
    variants.add_argument("--metal-wide-tiled-convolution", action="store_true",
                          help="Opt in to the explicit Metal Conv1D logical32 candidate; does not qualify or install a model")
    parser.add_argument("--metal-cached-layer-norm", action="store_true",
                        help="Opt in to ordered workgroup-local last-axis moments; not a persistent cache or release qualification")
    parser.add_argument("--metal-wide-projection", action="store_true",
                        help="Opt in to ordered inference Linear/StackedLinear3 logical32 tiles; not model or latency qualification")
    parser.add_argument("--metal-parallel-attention-core", action="store_true",
                        help="Opt in to independent head/key score parallelism with ordered reductions; not realtime qualification")
    args = parser.parse_args()
    compiler = args.compiler.resolve(strict=True)
    stsl = args.stsl_root.resolve(strict=True)
    output = args.output.absolute()
    if output.exists() or output.is_symlink():
        parser.error("output must be a fresh path; no installed pack is replaced")
    source = Path(__file__).resolve().parents[1] / "Sources/Core/RVCNativeTargetPack.cpp"
    source_bytes = source.read_bytes()
    compiler_hash = digest(compiler.read_bytes())
    table = dict(rvc="kContracts", hubert="kHuBERTContracts", fcpe="kFCPEContracts", rmvpe="kRMVPEContracts")[args.family]
    match = re.search(r"constexpr std::array<ArtifactContract, (\d+)> " + table + r" = \{\{(.*?)\}\};", source_bytes.decode("utf-8"), re.S)
    if not match:
        raise ValueError("authoritative allowlist table not found")
    rows = re.findall(r'\{"([^\"]+)",\s*"([^\"]+)",\s*"([^\"]+)",\s*ArtifactABI::(\w+)\}', match.group(2), re.S)
    if len(rows) != int(match.group(1)) or len({r[0] for r in rows}) != len(rows):
        raise ValueError("authoritative allowlist could not be extracted exactly")
    # The manifest ABI string describes the semantic tensor signature. Native
    # launch variants declare their physical ABI in the C++ target-pack table.
    if args.metal_tiled_convolution or args.metal_wide_tiled_convolution:
        variant_name = "kMetalWideConv1DContract" if args.metal_wide_tiled_convolution else "kMetalTiledConv1DContract"
        variant = re.search(r'constexpr ArtifactContract ' + re.escape(variant_name) + r'\s*=\s*\{\s*"([^\"]+)",\s*"([^\"]+)",\s*"([^\"]+)",\s*ArtifactABI::(\w+)\s*\}', source_bytes.decode("utf-8"), re.S)
        if not variant or len([r for r in rows if r[0] == variant.group(1)]) != 1:
            raise ValueError("explicit Metal convolution variant is absent or ambiguous")
        replacement = tuple(variant.groups())
        rows = [replacement if row[0] == replacement[0] else row for row in rows]
    if args.metal_wide_projection:
        replaced = 0
        for name in ("kMetalWideLinearContract", "kMetalWideStackedLinearContract"):
            variant = re.search(r'constexpr ArtifactContract ' + re.escape(name) + r'\s*=\s*\{\s*"([^\"]+)",\s*"([^\"]+)",\s*"([^\"]+)",\s*ArtifactABI::(\w+)\s*\}', source_bytes.decode("utf-8"), re.S)
            if not variant:
                raise ValueError("authoritative ordered projection variant absent")
            replacement = tuple(variant.groups())
            matches = [row for row in rows if row[0] == replacement[0]]
            if not matches:
                continue
            if len(matches) != 1 or matches[0][2] != replacement[2]:
                raise ValueError("ordered projection variant does not match the original ABI")
            rows = [replacement if row[0] == replacement[0] else row for row in rows]
            replaced += 1
        if not replaced:
            raise ValueError("this family has no admitted ordered projection variant")
    if args.metal_cached_layer_norm:
        variant = re.search(r'constexpr ArtifactContract kMetalCachedLayerNormLastContract\s*=\s*\{\s*"([^\"]+)",\s*"([^\"]+)",\s*"([^\"]+)",\s*ArtifactABI::(\w+)\s*\}', source_bytes.decode("utf-8"), re.S)
        if not variant or len([r for r in rows if r[0] == variant.group(1) and r[2] == variant.group(3)]) != 1:
            raise ValueError("this family does not admit the last-axis normalization variant")
        replacement = tuple(variant.groups())
        rows = [replacement if row[0] == replacement[0] else row for row in rows]
    if args.metal_parallel_attention_core:
        variant = re.search(r'constexpr ArtifactContract kMetalParallelAttentionCoreContract\s*=\s*\{\s*"([^\"]+)",\s*"([^\"]+)",\s*"([^\"]+)",\s*ArtifactABI::(\w+)\s*\}', source_bytes.decode("utf-8"), re.S)
        if not variant or len([row for row in rows if row[0] == variant.group(1) and row[2] == variant.group(3)]) != 1:
            raise ValueError("this family has no admitted parallel attention core")
        replacement = tuple(variant.groups())
        rows = [replacement if row[0] == replacement[0] else row for row in rows]
    output.parent.mkdir(parents=True, exist_ok=True)
    stage = Path(tempfile.mkdtemp(prefix=output.name + ".staging-", dir=output.parent))
    print("staging:", stage, flush=True)
    (stage / "artifacts").mkdir()
    (stage / "compiler-logs").mkdir()
    compiler_pack = None
    built = {}
    seed_hashes = {}
    for family, entry, abi, _ in rows:
        if entry in built:
            continue
        # All currently admitted RVC/HuBERT/FCPE/RMVPE entries are actual seeds;
        # discover the one defining the entry rather than fabricating a shader.
        candidates = [p for p in (stsl / "tests/smoke").glob("*.stsl")
                      if re.search(r"\bvoid\s+" + re.escape(entry) + r"\s*\(", p.read_text())]
        if len(candidates) != 1:
            raise ValueError("entry source is absent or ambiguous: " + entry)
        seed_hashes[candidates[0]] = digest(candidates[0].read_bytes())
        code = stage / "artifacts" / (entry + ".metal")
        contract = stage / "artifacts" / (entry + ".contract.json")
        command = [str(compiler), str(candidates[0]), "--target", "metal", "--entry", entry,
                   "--profile", "cs_6_5", "--numeric", "precise", "--reflection", str(contract), "-o", str(code)]
        with (stage / "compiler-logs" / (entry + ".log")).open("wb") as log:
            subprocess.run(command, stdout=log, stderr=subprocess.STDOUT, check=True)
        meta = json.loads(contract.read_bytes())["_stsl"]["executionContract"]
        if (meta["schema"] != "stsl.execution-contract.v1" or meta["compilerAbi"] != 4 or meta["runtimeAbi"] != 3
                or meta["hardware"]["target"] != "metal" or meta["hardware"]["targetProfile"] != "cs_6_5"
                or meta["targetCodeDigest"] != digest(code.read_bytes())
                or any(meta[k] for k in ("artifactKey", "realizationKey", "deviceKey", "runtimeDigest"))
                or len([e for e in meta["entries"] if e["nativeEntry"] == entry]) != 1):
            raise ValueError("actual compiler execution contract is incompatible: " + entry)
        if compiler_pack is not None and compiler_pack != meta["targetPackDigest"]:
            raise ValueError("compiler hardware-pack identities disagree")
        compiler_pack = meta["targetPackDigest"]
        built[entry] = (digest(code.read_bytes()), digest(contract.read_bytes()))
    records = [dict(abi=abi, codeSHA256=built[entry][0], entryPoint=entry,
                    executionContractSHA256=built[entry][1], opFamily=family)
               for family, entry, abi, _ in rows]
    pack_digest = digest(canonical(dict(compilerTargetPackDigest=compiler_pack, profile="cs_6_5", records=records,
                                        schema="com.stellaria.stsl." + args.family + "-target-pack.identity.v2", target="metal")))
    artifacts = []
    for record in records:
        artifact_key = digest(canonical(dict(record, schema="com.stellaria.stsl.tensor-artifact.identity.v2",
                                             targetPackDigest=pack_digest)))
        entry = record["entryPoint"]
        artifacts.append(dict(record, artifactKey=artifact_key, code="artifacts/" + entry + ".metal",
                              executionContract="artifacts/" + entry + ".contract.json",
                              genericStSLFallback=True, inlinePtxSpecialization=False))
    manifest = dict(artifactCount=len(artifacts), artifacts=artifacts, compilerTargetPackDigest=compiler_pack,
                    profile="cs_6_5", schema="com.stellaria.stsl." + args.family + "-target-pack.v2",
                    target="metal", targetPackDigest=pack_digest)
    (stage / "target-pack.json").write_bytes(canonical(manifest) + b"\n")
    if (source.read_bytes() != source_bytes or digest(compiler.read_bytes()) != compiler_hash
            or any(digest(path.read_bytes()) != value for path, value in seed_hashes.items())):
        raise ValueError("compiler, allowlist or entry source changed during compilation; staging retained")
    binding = dict(scope="real compiled code/contract pack; no models or runtime readiness", family=args.family,
                   compiler=str(compiler), compilerSHA256=compiler_hash, allowlistSourceSHA256=digest(source_bytes),
                   entrySourceSHA256={str(path.relative_to(stsl)): value for path, value in seed_hashes.items()},
                   productPackDigest=pack_digest, compilerTargetPackDigest=compiler_pack, modelQualified=False, installed=False,
                   explicitMetalTiledConvolution=args.metal_tiled_convolution,
                   explicitMetalWideTiledConvolution=args.metal_wide_tiled_convolution,
                   explicitMetalCachedLayerNorm=args.metal_cached_layer_norm,
                   explicitMetalWideProjection=args.metal_wide_projection,
                   explicitMetalParallelAttentionCore=args.metal_parallel_attention_core)
    (stage / "source-binding.json").write_bytes(canonical(binding) + b"\n")
    # Exclusive creation also protects an output created by somebody else
    # while the compiler runs. Publish the loadable manifest only after all
    # code/contracts and provenance have moved successfully.
    output.mkdir()
    for name in ("artifacts", "compiler-logs", "source-binding.json", "target-pack.json"):
        (stage / name).rename(output / name)
    stage.rmdir()
    print(output / "target-pack.json", flush=True)


if __name__ == "__main__":
    main()
