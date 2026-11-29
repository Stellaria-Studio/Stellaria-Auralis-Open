"""CPU-only UI frontend for the native BasicX service process contract."""
from __future__ import annotations
import hashlib, json, os, signal, sys, socket, subprocess, time
from pathlib import Path
import shutil, tempfile


def publish_new_file(source, destination):
    """Atomically publish a staged file, refusing an existing destination."""
    if os.name == 'nt':
        os.rename(source, destination)  # Windows rename never replaces a file.
    elif sys.platform == 'darwin':
        import ctypes
        libc = ctypes.CDLL(None, use_errno=True)
        rename = libc.renamex_np
        rename.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_uint]
        rename.restype = ctypes.c_int
        # Darwin SDK sys/stdio.h: RENAME_EXCL = 0x00000004.
        if rename(os.fsencode(source), os.fsencode(destination), 0x00000004):
            code = ctypes.get_errno()
            raise OSError(code, os.strerror(code), str(destination))
    else:
        os.link(source, destination)


def checked_result(path):
    """Header check only; the BasicX worker performs full audio decoding."""
    if not path.is_absolute() or path.is_symlink() or not path.is_file() or path.stat().st_size == 0:
        raise ValueError('结果文件缺失或不是普通文件')
    with path.open('rb') as source:
        header = source.read(12)
    suffix = path.suffix.lower()
    valid = (suffix == '.wav' and header[:4] == b'RIFF' and header[8:12] == b'WAVE' and path.stat().st_size > 44
             or suffix == '.flac' and header[:4] == b'fLaC'
             or suffix in ('.mid', '.midi') and header[:4] == b'MThd'
             or suffix == '.txt')
    if not valid:
        raise ValueError('结果文件格式无法验证')
    return path


def result_identity(path):
    """Read in the bounded file-helper process, never the Qt GUI thread."""
    digest = hashlib.sha256()
    size = 0
    with path.open('rb') as source:
        for block in iter(lambda: source.read(1024 * 1024), b''):
            digest.update(block)
            size += len(block)
    return dict(name=path.name, path=str(path), size=size, sha256=digest.hexdigest())


def file_operation(request):
    """Bounded by the Qt parent process, without starting an audio runtime."""
    if request.get('schema') != 'auralis.file-operation.v1':
        raise ValueError('文件操作协议不兼容')
    if request.get('operation') == 'verify':
        directory = Path(request['directory'])
        if not directory.is_absolute() or directory.is_symlink() or not directory.is_dir():
            raise ValueError('结果文件夹不可访问')
        root = directory.resolve(strict=True)
        paths = request.get('paths', [])
        if not paths or len(paths) > 128:
            raise ValueError('结果文件集合无效')
        outputs = []
        expected = request.get('expected')
        if expected is not None and (not isinstance(expected, list) or len(expected) != len(paths)):
            raise ValueError('作品记录的文件集合无效')
        for index, value in enumerate(paths):
            path = Path(value)
            if not path.is_absolute() or not path.resolve(strict=True).is_relative_to(root):
                raise ValueError('结果文件位于保存文件夹之外')
            checked_result(path)
            identity = result_identity(path)
            if expected is not None and identity != expected[index]:
                raise ValueError('作品文件已变更，请使用原文件；不会将它认作原任务结果')
            outputs.append(identity)
        return dict(ok=True, outputs=outputs)
    if request.get('operation') != 'export':
        raise ValueError('未知文件操作')
    source = checked_result(Path(request['source']))
    identities = {}

    def bind_identity(path, expected):
        if (not isinstance(expected, dict) or expected.get('path') != str(path)
                or expected.get('name') != path.name
                or type(expected.get('size')) is not int or expected['size'] <= 0
                or not isinstance(expected.get('sha256'), str) or len(expected['sha256']) != 64
                or any(c not in '0123456789abcdef' for c in expected['sha256'])):
            raise ValueError('结果身份记录无效，请重新检查作品后另存')
        identities[str(path)] = expected

    if 'expected' in request:
        bind_identity(source, request['expected'])
    destination = Path(request['destination'])
    if (not destination.is_absolute() or destination.suffix.lower() != source.suffix.lower()
            or not destination.parent.is_dir() or os.path.lexists(destination)):
        raise ValueError('请选择同格式的新文件名；已有文件不会覆盖')
    sources = [source]
    targets = [destination]
    attribution = source.with_name('voice-attribution.txt')
    if source.suffix.lower() == '.wav' and 'expectedAttribution' in request:
        expected_credit = request['expectedAttribution']
        if expected_credit is None:
            if os.path.lexists(attribution):
                raise ValueError('结果文件夹新增了未记录的署名，请检查作品后另存')
        else:
            checked_result(attribution)
            bind_identity(attribution, expected_credit)
    if source.suffix.lower() == '.wav' and os.path.lexists(attribution):
        checked_result(attribution)
        target = destination.with_name(destination.stem + '.voice-attribution.txt')
        if os.path.lexists(target):
            raise ValueError('署名文件已存在，请更换另存文件名')
        # Publish the attribution before the audio, after both copies finish.
        sources.insert(0, attribution)
        targets.insert(0, target)
    published = []
    with tempfile.TemporaryDirectory(prefix='.auralis-export-', dir=destination.parent) as staging:
        staged = []
        for index, path in enumerate(sources):
            temporary = Path(staging) / str(index)
            shutil.copyfile(path, temporary)
            # Check the staged bytes, not a separate pre-copy read of the source.
            # A changed or interrupted copy must never be published as this task.
            expected = identities.get(str(path))
            if expected is not None:
                identity = result_identity(temporary)
                if identity['size'] != expected['size'] or identity['sha256'] != expected['sha256']:
                    raise ValueError('结果文件已变更，请检查或重新生成；没有另存音频')
            staged.append(temporary)
        try:
            for temporary, target in zip(staged, targets):
                publish_new_file(temporary, target)
                published.append(target)
        except BaseException:
            for path in published:
                path.unlink(missing_ok=True)
            raise
    return dict(ok=True)


def run_file_operation(path):
    try:
        with Path(path).open(encoding='utf-8') as source:
            request = json.loads(source.read(65537))
        result = file_operation(request)
    except Exception as error:
        result = dict(ok=False, error=str(error))
    print(json.dumps(result, ensure_ascii=False), flush=True)
    return 0 if result['ok'] else 1

def emit(stage, progress, message, **extra):
    print(json.dumps(dict(stage=stage,progress=progress,message=message,**extra),ensure_ascii=False),flush=True)

def wait_for_retirement(run_id, query, timeout=5):
    """Only this region's terminal run record proves its process has retired."""
    deadline = time.monotonic() + timeout
    while run_id and time.monotonic() < deadline:
        try:
            status = query()
            for run in (status or {}).get('runs', []):
                if run.get('id') == run_id and run.get('state') in ('Completed', 'Failed', 'Cancelled'):
                    return True
        except (OSError, ValueError):
            pass
        time.sleep(.1)
    return False


def cleanup_owned_staging(staging, parent):
    # Never scan by prefix or delete another task's folder, even after a crash.
    if staging.parent != parent or not staging.name.startswith('.auralis-partial-') or staging.is_symlink():
        return False
    if staging.exists():
        shutil.rmtree(staging)
    return True


def main():
    request_path=Path(sys.argv[1]).resolve();request=json.loads(request_path.read_text(encoding='utf-8'));config=request.pop('config')
    service=config['services'][request['service']]
    result=request_path.with_name('result.json');request['result']=str(result)
    request['ffmpeg']=config.get('ffmpeg','')
    request['provider']=service
    request_path.write_text(json.dumps(request),encoding='utf-8')
    sys.path.insert(0,config['basicxPython']);os.environ['BASICX_DATA_DIR']=config['basicxData']
    port=config.get('basicxPort',37977)
    if type(port) is not int or not 1<=port<=65535:
        raise ValueError('BasicX 本机服务端口无效')
    os.environ['BASICX_SERVICE_PORT']=str(port)
    # Finder users do not need to start a daemon in Terminal. Never replace a
    # listener already using the port; its own authentication remains in force.
    try:
        with socket.create_connection(('127.0.0.1',port),timeout=1): pass
    except OSError:
        data=Path(config['basicxData']);data.mkdir(parents=True,exist_ok=True)
        environment={**os.environ,'BASICX_PYTHON_ROOT':config['basicxPython']}
        with (data/'server.log').open('ab') as log:
            child=subprocess.Popen([config['basicxServer'],'--port',str(port),'--data-dir',str(data)],
                stdout=log,stderr=log,env=environment,start_new_session=True)
        for _ in range(50):
            if child.poll() is not None:raise RuntimeError('BasicX 服务启动失败，请检查本机服务日志')
            try:
                with socket.create_connection(('127.0.0.1',port),timeout=.2):break
            except OSError:time.sleep(.1)
        else:raise RuntimeError('连接 BasicX 服务超时')
    from basicx_workload.process_client import stream_process
    from basicx_workload.local_control import OwnerControl
    output_parent = Path(request['outputDirectory']).resolve(strict=True)
    staging = Path(tempfile.mkdtemp(prefix='.auralis-partial-', dir=output_parent))
    request['stagingDirectory'] = str(staging)
    try:
        request_path.write_text(json.dumps(request), encoding='utf-8')
    except BaseException:
        cleanup_owned_staging(staging, output_parent)
        raise
    def cancel(*_): raise KeyboardInterrupt()
    signal.signal(signal.SIGTERM,cancel)
    emit('queued',.02,'已提交 BasicX，等待计算资源')
    lines='';terminal=None;diagnostic='';worker_failure=''
    run_id = None; region_started = False; cancelled = False; retired = False
    try:
        environment={'PYTHONUTF8':'1','PYTHONIOENCODING':'utf-8','ORT_DISABLE_TELEMETRY':'1'}
        if request['service']=='offline-rvc':
            environment['PATH']=str(Path(service['python']).parent)+os.pathsep+os.environ.get('PATH','')
        elif request['service']=='tts':
            environment['PATH']=service['binDirectory']+os.pathsep+os.environ.get('PATH','')
            environment['DYLD_FALLBACK_LIBRARY_PATH']=service['libraryPath']+':/usr/local/lib:/usr/lib'
        events=stream_process([service['python'],'-u',config['worker'],str(request_path)],environment=environment,
                cwd=str(Path(config['worker']).parent),device='gpu' if service.get('gpu') else 'cpu',
                service='interactive',owner='auralis',project='audio-services',
                timeout=7200,capture_python=False,allocation_bytes=service.get('budgetBytes',0))
        region_started = True
        for event in events:
            state=event.get('state')
            if state in ('queued', 'admitted') and event.get('id'): run_id = event['id']
            if state=='admitted': emit('loading',.05,'BasicX 已准入，正在准备任务')
            if state=='output':
                lines+=event.get('text','')
                for line in lines.splitlines(keepends=True)[:-1] if not lines.endswith('\n') else lines.splitlines(keepends=True):
                    try:
                        message=json.loads(line)
                        if message.get('stage')=='failed': worker_failure=message.get('message','')
                        if message.get('stage')!='complete':print(json.dumps(message,ensure_ascii=False),flush=True)
                    except (ValueError,AttributeError): diagnostic=line.strip()[-500:]
                lines='' if lines.endswith('\n') else lines.rsplit('\n',1)[-1]
            if state in ('completed','failed','error'): terminal=event
        if not terminal or terminal.get('state')!='completed' or terminal.get('exit_code')!=0 or not result.is_file():
            raise RuntimeError(worker_failure or diagnostic or (terminal or {}).get('message','BasicX 任务没有成功完成'))
        print(result.read_text(encoding='utf-8'),flush=True)
    except KeyboardInterrupt:
        cancelled = True
        emit('cancelling',0,'正在等待 BasicX 退出任务并清理临时文件…')
    finally:
        if 'events' in locals(): events.close()
        retired = not region_started or terminal is not None
        if not retired:
            retired = wait_for_retirement(run_id, OwnerControl(Path(config['basicxData']), port).status)
        cleaned = False
        if retired:
            try:
                cleaned = cleanup_owned_staging(staging, output_parent)
            except OSError:
                pass  # Preserve the owned folder rather than claim a successful cleanup.
    if cancelled:
        if retired and cleaned:
            emit('cancelled',0,'任务已取消，临时文件已清理')
        else:
            emit('cancel-pending',0,'任务已退出，但临时目录未能清理，请检查保存位置' if retired else '取消请求已发出，但后台退出尚未确认；临时文件保留，请稍后检查服务')
        return 130
    return 0

if __name__=='__main__':
    sys.stdout.reconfigure(encoding='utf-8')
    sys.stderr.reconfigure(encoding='utf-8')
    if len(sys.argv) == 3 and sys.argv[1] == '--file-operation':
        raise SystemExit(run_file_operation(sys.argv[2]))
    try:raise SystemExit(main())
    except Exception as error:emit('failed',0,str(error));raise SystemExit(1)
