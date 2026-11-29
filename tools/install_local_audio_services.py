"""Deploy and verify installed macOS audio providers through BasicX.

Providers must already be installed by setup_audio_providers.sh. This installer
does not declare an available service until an actual BasicX job has completed.
"""
from __future__ import annotations

import argparse
import json
import math
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import wave


def query(python: Path, expression: str) -> str:
    return subprocess.check_output([str(python), '-c', expression], text=True).strip()


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--basicx-root', type=Path, required=True)
    parser.add_argument('--basicxd', type=Path, required=True)
    parser.add_argument('--support', type=Path, default=Path.home() / 'Library/Application Support/Stellaria Auralis')
    parser.add_argument('--tts-version', choices=('v2','v2Pro'), default='v2',
        help='Explicit TTS weights to validate; never silently substitutes another version')
    args = parser.parse_args()
    source = Path(__file__).resolve().parent
    support = args.support.resolve()
    runtime = support / 'AudioServices'
    providers = support / 'Providers'
    python = providers / 'basic-pitch-env/bin/python'
    if not python.is_file(): python = providers / 'audio-tools-env/bin/python'
    demucs_python = providers / 'demucs-env/bin/python'
    for required in (args.basicxd, args.basicx_root / 'python/basicx_workload/process_client.py', python, demucs_python):
        if not required.is_file():
            raise SystemExit(f'缺少组件：{required}')
    ffmpeg = query(python, 'import imageio_ffmpeg;print(imageio_ffmpeg.get_ffmpeg_exe())')
    midi_model = query(python, 'import importlib.util,pathlib;print(pathlib.Path(importlib.util.find_spec("basic_pitch").origin).parent/"saved_models/icassp_2022/nmp.onnx")')
    models = list((Path.home() / '.cache/huggingface/hub/models--adefossez--HTDemucs-6s/snapshots').glob('*/5c90dfd2.safetensors'))
    if not models:
        raise SystemExit('请先安装并下载 htdemucs_6s 分离模型')
    demucs_model = models[0].resolve(strict=True)
    for required in (Path(ffmpeg), Path(midi_model), demucs_model):
        if not required.is_file():
            raise SystemExit(f'缺少模型或解码组件：{required}')

    tts_root=providers/'GPT-SoVITS'
    tts_python=providers/'gpt-sovits-env/bin/python'
    pretrained=tts_root/'GPT_SoVITS/pretrained_models'
    version=args.tts_version
    names=(['s1v3.ckpt','v2Pro/s2Gv2Pro.pth','sv/pretrained_eres2netv2w24s4ep4.ckpt']
        if version=='v2Pro' else ['gsv-v2final-pretrained/s1bert25hz-5kh-longer-epoch=12-step=369668.ckpt',
                               'gsv-v2final-pretrained/s2G2333k.pth'])
    tts_files=[pretrained/name for name in names+[
        'chinese-roberta-wwm-ext-large/pytorch_model.bin','chinese-hubert-base/pytorch_model.bin']]
    if version=='v2Pro' and not (tts_python.is_file() and all(p.is_file() and p.stat().st_size for p in tts_files)):
        raise SystemExit('所选 GPT-SoVITS v2Pro 模型资产不完整；不会退回 v2 或标记验证通过')

    runtime.mkdir(parents=True, exist_ok=True)
    for name in ('auralis_local_audio_client.py', 'auralis_local_audio_worker.py', 'auralis_mel_roformer_infer.py'):
        shutil.copy2(source / name, runtime / name)
    shutil.copytree(args.basicx_root / 'python', runtime / 'BasicX/python', dirs_exist_ok=True,
                    ignore=shutil.ignore_patterns('__pycache__', '*.pyc'))
    # Replacing a mapped, signed Mach-O inode in place can kill the service's
    # forked children on macOS. Keep the running image intact during updates.
    shutil.copy2(args.basicxd, runtime / 'basicxd.new')
    (runtime / 'basicxd.new').replace(runtime / 'basicxd')
    config = dict(schema='auralis.local-audio-services.v1', python=str(python),
        client=str(runtime / 'auralis_local_audio_client.py'),
        worker=str(runtime / 'auralis_local_audio_worker.py'),
        basicxPython=str(runtime / 'BasicX/python'), basicxData=str(support / 'BasicX'),
        basicxServer=str(runtime / 'basicxd'), ffmpeg=ffmpeg,
        services={
            'separate': dict(python=str(demucs_python), gpu=True, budgetBytes=3 * 1024**3,
                validated=False, backend='Demucs · Apple MPS · BasicX 受管进程',
                requiredFiles=[str(demucs_model)]),
            'audio-to-midi': dict(python=str(python), gpu=False, validated=False,
                backend='Basic Pitch · ONNX CPU · BasicX 受管进程', requiredFiles=[midi_model])})
    rvc = providers / 'rvc-webui'
    rvc_python = providers / 'rvc-env/bin/python'
    voice = providers / 'Models/saisho-rvc/model.pth'
    rvc_files = [voice, rvc / 'assets/hubert_base/pytorch_model.bin', rvc / 'assets/rmvpe/rmvpe.pt']
    if rvc_python.is_file() and all(path.is_file() for path in rvc_files):
        decoder = rvc_python.parent / 'ffmpeg'
        if not decoder.exists(): decoder.symlink_to(ffmpeg)
        config['services']['offline-rvc'] = dict(python=str(rvc_python), gpu=False, validated=False,
            root=str(rvc), model=str(voice), backend='RVC · RMVPE · CPU · BasicX 受管进程',
            requiredFiles=list(map(str,rvc_files)))

    if tts_python.is_file() and all(p.is_file() for p in tts_files):
        config['services']['tts']=dict(python=str(tts_python),gpu=False,validated=False,modelVersion=version,
            root=str(tts_root),binDirectory=str(providers/'ffmpeg-runtime/bin'),libraryPath=str(providers/'ffmpeg-runtime/lib'),
            backend=f'GPT-SoVITS {version} · CPU · BasicX 受管进程'+('（非 v2Pro）' if version=='v2' else ''),
            requiredFiles=list(map(str,tts_files)))

    roformer_root=providers/'Models/mel-roformer-kim-vocal-2-mlx'
    roformer_python=providers/'roformer-mlx-env/bin/python'
    roformer_runner=runtime/'auralis_mel_roformer_infer.py'
    roformer_files=[roformer_root/name for name in ('model.safetensors','config.json','LICENSE')]+[roformer_runner]
    if roformer_python.is_file() and all(p.is_file() and p.stat().st_size for p in roformer_files):
        config['services']['separate-roformer']=dict(python=str(roformer_python),gpu=True,
            budgetBytes=3*1024**3,validated=False,root=str(roformer_root),runner=str(roformer_runner),
            backend='Mel-RoFormer Kim Vocal 2 · MLX · BasicX 受管进程',
            source='https://huggingface.co/mlx-community/mel-roformer-kim-vocal-2-mlx',license='MIT',
            requiredFiles=list(map(str,roformer_files)))

    validation = support / 'Validation/local-services'
    validation.mkdir(parents=True, exist_ok=True)
    fixture = validation / 'scale.wav'
    rate = 44100
    with wave.open(str(fixture), 'wb') as audio:
        audio.setnchannels(1); audio.setsampwidth(2); audio.setframerate(rate)
        for frequency in (261.6256, 329.6276, 391.9954, 523.2511):
            samples = []
            for frame in range(rate):
                t = frame / rate
                envelope = min(t / .02, 1, (1-t) / .05)
                sample = .25 * envelope * math.sin(2 * math.pi * frequency * t)
                samples.append(struct.pack('<h', round(sample * 32767)))
            audio.writeframes(b''.join(samples))

    reference = validation / 'reference.wav'
    if 'offline-rvc' in config['services'] or 'tts' in config['services']:
        speech = validation / 'reference.aiff'
        subprocess.run(['/usr/bin/say','-v','Samantha','-o',str(speech),
            'This is a local audio test. The voice service should preserve clear words and natural timing.'],check=True)
        subprocess.run([ffmpeg,'-nostdin','-y','-v','error','-i',str(speech),str(reference)],check=True)

    evidence = {}
    for service in config['services']:
        with tempfile.TemporaryDirectory(prefix='auralis-install-') as temporary:
            request = Path(temporary) / 'request.json'
            parameters=dict(text='The audio service is ready.',prompt='This is a local audio test. The voice service should preserve clear words and natural timing.',
                language='en',promptLanguage='en',speed=1) if service=='tts' else {}
            request.write_text(json.dumps(dict(service=service, input=str(reference if service in ('offline-rvc','tts') else fixture),
                outputDirectory=str(validation),parameters=parameters, config=config)), encoding='utf-8')
            execution = subprocess.run([str(python), config['client'], str(request)],
                encoding='utf-8', stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=900)
            (validation / (service + '.log')).write_text(execution.stdout, encoding='utf-8')
            if execution.returncode:
                raise SystemExit(f'{service} 实际任务验证失败，见 {validation / (service + ".log")}')
            result = json.loads((Path(temporary) / 'result.json').read_text(encoding='utf-8'))
            outputs = result.get('outputs', [])
            if not outputs or not all(Path(output).is_file() and Path(output).stat().st_size for output in outputs):
                raise SystemExit(f'{service} 没有产生有效结果')
            if service == 'separate':
                verification = 'import sys,soundfile as sf,numpy as np; assert len(sys.argv)==8;\nfor p in sys.argv[1:]:\n a,r=sf.read(p); assert r==44100 and len(a)==176400 and np.isfinite(a).all()'
            elif service == 'separate-roformer':
                verification = 'import sys,soundfile as sf,numpy as np; assert len(sys.argv)==3;\nfor p in sys.argv[1:]:\n a,r=sf.read(p); assert r==44100 and len(a)==176400 and a.shape[1]==2 and np.isfinite(a).all()'
            elif service == 'audio-to-midi':
                verification = 'import sys,mido; m=mido.MidiFile(sys.argv[1]); assert sum(x.type=="note_on" and x.velocity>0 for t in m.tracks for x in t)>=4'
            elif service=='tts':
                verification='import sys,soundfile as sf,numpy as np; a,r=sf.read(sys.argv[1]); assert r==32000 and len(a)>0 and np.isfinite(a).all() and np.max(np.abs(a))>0'
            else:
                verification = 'import sys,soundfile as sf,numpy as np; a,r=sf.read(sys.argv[1]); assert r==48000 and len(a)>r and np.isfinite(a).all() and np.max(np.abs(a))>0; assert "Saisho Utane" in open(sys.argv[2],encoding="utf-8").read()'
            subprocess.run([str(python), '-c', verification, *outputs], check=True)
            config['services'][service]['validated'] = True
            evidence[service] = result
            print(f'{service}: BasicX 任务、输出内容和文件检查通过', flush=True)

    # Publish the manifest only after both real jobs and output checks pass.
    temporary_config = runtime / 'config.json.tmp'
    temporary_config.write_text(json.dumps(config, ensure_ascii=False, indent=2), encoding='utf-8')
    temporary_config.replace(runtime / 'config.json')
    (validation / 'validation.json').write_text(json.dumps(evidence, ensure_ascii=False, indent=2), encoding='utf-8')
    print(f'已安装并验证：{runtime}', flush=True)


if __name__ == '__main__':
    main()
