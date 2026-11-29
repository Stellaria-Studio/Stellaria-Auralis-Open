"""Isolated audio worker. Launched and cancelled exclusively by BasicX."""
from __future__ import annotations
import json, math, os, signal, subprocess, sys, tempfile, uuid
from contextlib import nullcontext
from pathlib import Path

def emit(stage, progress, message, **extra):
    print(json.dumps(dict(stage=stage, progress=progress, message=message, **extra), ensure_ascii=False), flush=True)

def validated_tts_speed(options):
    try:
        speed=float(options.get('speed',1.))
    except (TypeError,ValueError,OverflowError):
        raise ValueError('语速须为 0.5–2 倍的有限数值') from None
    if not math.isfinite(speed) or not .5<=speed<=2.:
        raise ValueError('语速须为 0.5–2 倍的有限数值')
    return speed

def validated_rvc_pitch(options):
    try:
        pitch = float(options.get('pitch', 0))
    except (AttributeError, TypeError, ValueError, OverflowError):
        raise ValueError('RVC 移调须为 -24 至 +24 的整数半音') from None
    if not math.isfinite(pitch) or not -24 <= pitch <= 24 or pitch != math.trunc(pitch):
        raise ValueError('RVC 移调须为 -24 至 +24 的整数半音')
    return int(pitch)

def tts_runtime_config(provider):
    """Select an installed model explicitly; never silently relabel v2 as Pro."""
    root=Path(provider['root']).resolve(strict=True)
    version=provider.get('modelVersion','v2')  # Backward compatible installed manifests.
    weights={
        'v2':('gsv-v2final-pretrained/s1bert25hz-5kh-longer-epoch=12-step=369668.ckpt',
              'gsv-v2final-pretrained/s2G2333k.pth'),
        'v2Pro':('s1v3.ckpt','v2Pro/s2Gv2Pro.pth'),
    }
    if version not in weights: raise ValueError('未支持的 GPT-SoVITS 模型版本')
    pretrained=root/'GPT_SoVITS/pretrained_models'
    semantic,generator=(pretrained/name for name in weights[version])
    required=[semantic,generator,pretrained/'chinese-roberta-wwm-ext-large/pytorch_model.bin',
              pretrained/'chinese-hubert-base/pytorch_model.bin']
    if version=='v2Pro': required.append(pretrained/'sv/pretrained_eres2netv2w24s4ep4.ckpt')
    if any(not p.is_file() or p.stat().st_size==0 for p in required):
        raise ValueError(f'GPT-SoVITS {version} 模型资产不完整，请重新检查组件')
    return dict(device='cpu',is_half=False,version=version,
                t2s_weights_path=str(semantic),vits_weights_path=str(generator),
                bert_base_path=str(pretrained/'chinese-roberta-wwm-ext-large'),
                cnhuhbert_base_path=str(pretrained/'chinese-hubert-base'))

def separate_roformer(provider, decoded, staging):
    """Reuse the existing audited MLX provider inside this BasicX process."""
    import importlib.util
    model=Path(provider['root']).resolve(strict=True)
    runner=Path(provider['runner'])
    if (not runner.is_absolute() or runner.is_symlink() or not runner.is_file()
            or any(not (model/name).is_file() for name in ('model.safetensors','config.json','LICENSE'))):
        raise ValueError('RoFormer 模型或执行组件不完整，请检查服务')
    spec=importlib.util.spec_from_file_location('auralis_roformer_provider',runner)
    module=importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    def forward(stage, progress, message, **extra):
        if stage!='complete':
            emit('running' if stage=='inference' else stage,.1+.8*progress,message)
    module.emit=forward
    arguments=sys.argv
    try:
        # No skip-integrity option: the provider accepts only the pinned
        # community checkpoint, and keeps its original MLX numerics.
        sys.argv=['auralis-roformer','--model',str(model),'--source',str(decoded),'--output',str(staging)]
        if module.main()!=0: raise ValueError('RoFormer 分离未完成')
    finally:
        sys.argv=arguments
    for source,target in ((decoded.stem+'_vocals.wav','vocals.wav'),
                          (decoded.stem+'_accompaniment.wav','instrumental.wav')):
        (staging/source).rename(staging/target)
    (staging/(decoded.stem+'_reconstruction.wav')).unlink(missing_ok=True)
    return ['vocals.wav','instrumental.wav']

def main():
    # Set this before any Provider imports ONNX Runtime. Its background 1DS
    # uploader has crashed an otherwise valid local TTS job on this Mac.
    os.environ['ORT_DISABLE_TELEMETRY']='1'
    def cancel(*_): raise KeyboardInterrupt()
    signal.signal(signal.SIGTERM,cancel)
    request=json.loads(Path(sys.argv[1]).read_text(encoding='utf-8'))
    service=request['service']
    pitch = validated_rvc_pitch(request.get('parameters', {})) if service == 'offline-rvc' else 0
    source=Path(request['input']).resolve(strict=True)
    destination=Path(request['outputDirectory']).resolve(strict=True)
    if not destination.is_dir() or not source.is_file(): raise ValueError('输入或输出目录无效')
    import numpy as np
    import soundfile as sf
    outputs=[]
    # Every task publishes a distinct result directory atomically. Cancellation
    # can leave only an unadvertised .partial directory, never final outputs.
    identifier=uuid.uuid4().hex[:8]
    final=destination/(source.stem+'-'+service+'-'+identifier)
    supplied = request.get('stagingDirectory')
    if supplied:
        supplied = Path(supplied)
        if (not supplied.is_absolute() or supplied.is_symlink() or not supplied.is_dir()
                or supplied.parent != destination or not supplied.name.startswith('.auralis-partial-')
                or any(supplied.iterdir())):
            raise ValueError('任务临时目录无效')
    workspace = nullcontext(str(supplied)) if supplied else tempfile.TemporaryDirectory(prefix='.auralis-partial-',dir=destination)
    with workspace as temporary:
        staging=Path(temporary)
        # Decode every advertised input format consistently, independently of
        # Finder's PATH and the inference library's optional codec backends.
        decoded=staging/'input.wav'
        decoder=request.get('ffmpeg','')
        if not decoder or not Path(decoder).is_file(): raise ValueError('音频解码组件未安装，请检查服务')
        emit('decoding',.08,'正在读取音频素材')
        decoded_process=subprocess.run([decoder,'-nostdin','-v','error','-i',str(source),
            '-map','0:a:0','-vn','-ar','44100','-acodec','pcm_f32le',str(decoded)],
            capture_output=True,timeout=600)
        if decoded_process.returncode: raise ValueError('无法读取音频，请选择有效且未损坏的音频文件')
        info=sf.info(decoded)
        if info.channels not in (1,2) or not 0.1<=info.duration<=600:
            raise ValueError('支持 0.1 秒至 10 分钟的单声道或双声道音频')
        if service=='audio-to-midi':
            emit('loading',.1,'正在加载音符识别模型')
            from basic_pitch import FilenameSuffix, build_icassp_2022_model_path
            from basic_pitch.inference import predict
            emit('running',.25,'正在识别音符、力度和起止时间')
            _,midi,notes=predict(str(decoded),build_icassp_2022_model_path(FilenameSuffix.onnx))
            if not notes: raise ValueError('没有识别到有效音符，请尝试更清晰的独奏素材')
            target=staging/(source.stem+'.mid');midi.write(str(target));outputs.append(target.name)
        elif service=='tts':
            if not 3<=info.duration<=10: raise ValueError('语音合成需要 3–10 秒、清晰无背景音乐的参考语音')
            options=request['parameters'];provider=request['provider'];root=Path(provider['root']).resolve(strict=True)
            speed=validated_tts_speed(options)
            text=options.get('text','').strip();prompt=options.get('prompt','').strip()
            languages=('all_zh','en','all_ja','all_yue','all_ko')
            if not 1<=len(text)<=1000 or not 1<=len(prompt)<=2000 or options.get('language') not in languages or options.get('promptLanguage') not in languages:
                raise ValueError('合成文本、参考转写或语言参数无效')
            model_config=tts_runtime_config(provider)
            os.chdir(root);sys.path.insert(0,str(root));sys.path.insert(0,str(root/'GPT_SoVITS'));sys.argv=['auralis-tts']
            os.environ['NLTK_DATA']=str(root/'GPT_SoVITS/pretrained_models/nltk_data')
            emit('loading',.1,'正在加载语音合成与参考音色模型')
            from TTS_infer_pack.TTS import TTS,TTS_Config
            config=TTS_Config({'custom':model_config})
            # Upstream persists selected weights during loading. Keep that
            # task-local so parallel jobs cannot rewrite the provider defaults.
            config.configs_path=str(staging/'tts-infer.yaml')
            synthesizer=TTS(config)
            if (synthesizer.configs.version!=model_config['version'] or
                    bool(synthesizer.is_v2pro)!=(model_config['version']=='v2Pro')):
                raise ValueError('实际载入的 GPT-SoVITS 版本与所选模型不一致')
            emit('running',.2,'正在提取参考音色并合成语音',modelVersion=model_config['version'])
            chunks=[];rate=None
            for sample_rate,audio in synthesizer.run(dict(text=text,text_lang=options['language'],
                    ref_audio_path=str(decoded),prompt_text=prompt,prompt_lang=options['promptLanguage'],
                    text_split_method='cut0',batch_size=1,parallel_infer=False,seed=42,speed_factor=speed)):
                audio=np.asarray(audio)
                if not len(audio) or not np.isfinite(audio).all() or rate not in (None,sample_rate):
                    raise ValueError('语音合成返回无效音频')
                chunks.append(audio);rate=sample_rate
            if not chunks: raise ValueError('语音合成没有返回音频')
            sf.write(staging/'speech.wav',np.concatenate(chunks),rate,subtype='PCM_16');outputs.append('speech.wav')
            (staging/'tts-infer.yaml').unlink(missing_ok=True)
        elif service=='offline-rvc':
            import torch
            options=request.get('parameters',{})
            provider=request['provider'];root=Path(provider['root']).resolve(strict=True)
            model=Path(options.get('model') or provider['model']).resolve(strict=True)
            if model.suffix.lower()!='.pth':
                raise ValueError('RVC 音色模型或移调参数无效')
            # Upstream uses an argparse singleton and relative feature assets.
            # Keep this configuration confined to its isolated BasicX process.
            os.chdir(root);sys.path.insert(0,str(root));sys.argv=['auralis-rvc']
            os.environ.update(weight_root=str(model.parent),rmvpe_root=str(root/'assets/rmvpe'),RVC_CUDA_GRAPH='0')
            emit('loading',.1,'正在加载音色与音高模型')
            from configs.config import Config
            from infer.vc.modules import VC
            settings=Config();settings.device='cpu';settings.is_half=False
            settings.x_pad=1;settings.x_query=6;settings.x_center=20;settings.x_max=24
            converter=VC(settings);converter.get_vc(model.name)
            emit('running',.2,'正在转换音色，保留原音频的语言与节奏')
            information,result=converter.vc_single(0,str(decoded),pitch,'rmvpe','',0,0,.35,.25)
            if result is None or result[0] is None or result[1] is None:
                raise ValueError('音色转换失败，请检查模型兼容性与输入素材')
            rate,audio=result;audio=np.asarray(audio)
            if not len(audio) or not np.isfinite(audio).all(): raise ValueError('音色转换没有返回有效音频')
            sf.write(staging/'converted.wav',audio,rate,subtype='PCM_16');outputs.append('converted.wav')
            if model==Path(provider['model']).resolve():
                (staging/'voice-attribution.txt').write_text('Voice model created by Saisho Utane – https://huggingface.co/Saisho-Utane\nUsed under the CC BY 4.0 license.\nModel: https://huggingface.co/Saisho-Utane/Saisho-Model-RVC\n',encoding='utf-8')
                outputs.append('voice-attribution.txt')
        elif service=='separate-roformer':
            outputs=separate_roformer(request['provider'],decoded,staging)
        elif service=='separate':
            import torch
            from demucs.pretrained import get_model
            from demucs.apply import apply_model
            waveform,rate=sf.read(decoded,dtype='float32',always_2d=True)
            if waveform.shape[1] not in (1,2) or not 0.1<=len(waveform)/rate<=600:
                raise ValueError('支持最长 10 分钟的单声道或双声道音频')
            if not np.isfinite(waveform).all(): raise ValueError('音频包含无效采样')
            device='mps' if torch.backends.mps.is_available() else 'cpu'
            emit('loading',.1,'正在加载六轨分离模型')
            model=get_model('htdemucs_6s').eval().to(device)
            tensor=torch.from_numpy(np.ascontiguousarray(waveform.T))
            if rate!=model.samplerate: raise ValueError('模型与解码采样率不一致，请检查服务版本')
            if tensor.shape[0]==1: tensor=tensor.repeat(2,1)
            tensor=tensor.to(device)
            mean=tensor.mean();std=tensor.std().clamp_min(1e-6)
            emit('running',.2,'正在分离人声与乐器，较长素材需要更多时间')
            with torch.inference_mode():
                stems=apply_model(model,((tensor-mean)/std)[None],device=device,shifts=0,split=True,overlap=.25,progress=False)[0]
                stems=(stems*std+mean/len(model.sources)).cpu().numpy()
            for name,audio in zip(model.sources,stems):
                if not np.isfinite(audio).all(): raise ValueError('分离结果包含无效采样')
                target=staging/(name+'.wav');sf.write(target,audio.T,model.samplerate,subtype='FLOAT');outputs.append(target.name)
            vocals=model.sources.index('vocals')
            instrumental=stems.sum(axis=0)-stems[vocals]
            sf.write(staging/'instrumental.wav',instrumental.T,model.samplerate,subtype='FLOAT');outputs.append('instrumental.wav')
        else: raise ValueError('未知音频服务')
        # Decode each published artifact, not just its container header. This
        # runs inside the same BasicX region and before atomic publication.
        artifacts=[]
        for name in outputs:
            path=staging/name
            if path.suffix.lower()=='.wav':
                metadata=sf.info(path)
                if metadata.frames<=0 or metadata.channels not in (1,2) or metadata.samplerate<=0:
                    raise ValueError('处理结果的音频格式无效')
                frames=0;peak=0.0
                for block in sf.blocks(path,blocksize=65536,dtype='float32',always_2d=True):
                    if not np.isfinite(block).all(): raise ValueError('处理结果包含无效采样')
                    frames+=len(block);peak=max(peak,float(np.max(np.abs(block))))
                if frames!=metadata.frames: raise ValueError('处理结果不完整')
                artifacts.append(dict(name=name,sampleRate=metadata.samplerate,channels=metadata.channels,frames=frames,peak=peak))
            elif path.suffix.lower()=='.mid':
                import mido
                midi=mido.MidiFile(path)
                if not any(message.type=='note_on' and message.velocity>0 for track in midi.tracks for message in track):
                    raise ValueError('结果 MIDI 没有有效音符')
            elif not path.is_file() or path.stat().st_size==0:
                raise ValueError('处理结果文件缺失')
        decoded.unlink()
        emit('exporting',.95,'正在提交导出结果')
        # Transfer ownership out of TemporaryDirectory only after all outputs
        # are complete; original input and preexisting exports are untouched.
        staging.rename(final)
    result={'stage':'complete','progress':1,'message':'处理完成，结果已导出',
            'outputs':[str(final/name) for name in outputs], 'artifacts':artifacts}
    if service=='tts': result['modelVersion']=model_config['version']
    print(json.dumps(result,ensure_ascii=False),flush=True)
    Path(request['result']).write_text(json.dumps(result,ensure_ascii=False),encoding='utf-8')

if __name__=='__main__':
    sys.stdout.reconfigure(encoding='utf-8')
    sys.stderr.reconfigure(encoding='utf-8')
    try: main()
    except Exception as error:
        emit('failed',0,str(error));raise
