[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string]$Foundation,
    [Parameter(Mandatory = $true)]
    [string]$Adapter,
    [string]$ComponentRoot = (Join-Path $env:LOCALAPPDATA 'Stellaria Studio\Stellaria Auralis\ModelComponents'),
    [string]$ProviderPython = (Join-Path $env:LOCALAPPDATA 'Stellaria Auralis\Providers\voice-env\python.exe'),
    [string]$RvcProviderRoot = (Join-Path $env:LOCALAPPDATA 'Stellaria Auralis\Providers\rvc-webui'),
    [string]$GptProviderRoot = (Join-Path $env:LOCALAPPDATA 'Stellaria Auralis\Providers\GPT-SoVITS'),
    [string]$PackageCache = (Join-Path $env:LOCALAPPDATA 'Auralis Voice Foundation\PackageCache'),
    [string]$Configuration = 'Release'
)

$ErrorActionPreference = 'Stop'
$projectRoot = Split-Path -Parent $PSScriptRoot
$foundationRoot = Join-Path $projectRoot '..\Stellaria-Auralis-Voice-Foundation'
$launcher = Join-Path $projectRoot "build-windows\$Configuration\basicx-runtime.exe"
$worker = Join-Path $foundationRoot 'python\avf\basicx_component_worker.py'
$avfSource = Join-Path $foundationRoot 'python\avf'

$Foundation = (Resolve-Path -LiteralPath $Foundation).Path
$Adapter = (Resolve-Path -LiteralPath $Adapter).Path
$ProviderPython = (Resolve-Path -LiteralPath $ProviderPython).Path
$RvcProviderRoot = (Resolve-Path -LiteralPath $RvcProviderRoot).Path
$GptProviderRoot = (Resolve-Path -LiteralPath $GptProviderRoot).Path
$launcher = (Resolve-Path -LiteralPath $launcher).Path
$worker = (Resolve-Path -LiteralPath $worker).Path
$avfSource = (Resolve-Path -LiteralPath $avfSource).Path

if ([IO.Path]::GetExtension($Foundation) -ne '.avf' -or
    [IO.Path]::GetExtension($Adapter) -ne '.ava') {
    throw 'Foundation and Adapter must be .avf and .ava package files.'
}

$definitions = @(
    @{ Id = 'rvc'; Name = 'RVC'; Modes = @('realtime-rvc', 'offline-rvc') },
    @{ Id = 'tts'; Name = 'TTS'; Modes = @('tts') },
    @{ Id = 'svc'; Name = 'SVC'; Modes = @('svc') },
    @{ Id = 'midi-singing'; Name = 'MIDI Singing'; Modes = @('midi-singing') }
)

New-Item -ItemType Directory -Force -Path $ComponentRoot, $PackageCache | Out-Null
foreach ($definition in $definitions) {
    $component = Join-Path $ComponentRoot $definition.Id
    $runtime = Join-Path $component 'runtime'
    $weights = Join-Path $component 'weights'
    New-Item -ItemType Directory -Force -Path $runtime, $weights | Out-Null

    Copy-Item -LiteralPath $launcher -Destination (Join-Path $runtime 'basicx-runtime.exe') -Force
    Copy-Item -LiteralPath $worker -Destination (Join-Path $runtime 'basicx_voice_worker.py') -Force
    Copy-Item -LiteralPath $avfSource -Destination $runtime -Recurse -Force
    Get-ChildItem -LiteralPath $runtime -Directory -Recurse -Filter '__pycache__' |
        Remove-Item -Recurse -Force

    $launcherConfiguration = "python=$ProviderPython`nscript=runtime/basicx_voice_worker.py`n"
    [IO.File]::WriteAllText(
        (Join-Path $runtime 'launcher.conf'), $launcherConfiguration,
        [Text.UTF8Encoding]::new($false))

    $foundationLink = Join-Path $weights 'foundation.avf'
    $adapterLink = Join-Path $weights 'voice.ava'
    foreach ($pair in @(
        @{ Link = $foundationLink; Target = $Foundation },
        @{ Link = $adapterLink; Target = $Adapter }
    )) {
        $installLink = $true
        if (Test-Path -LiteralPath $pair.Link) {
            $existingHash = (Get-FileHash -LiteralPath $pair.Link -Algorithm SHA256).Hash
            $targetHash = (Get-FileHash -LiteralPath $pair.Target -Algorithm SHA256).Hash
            if ($existingHash -eq $targetHash) {
                $installLink = $false
            } else {
                $backup = "$($pair.Link).previous-$(Get-Date -Format 'yyyyMMdd-HHmmss')"
                Move-Item -LiteralPath $pair.Link -Destination $backup
            }
        }
        if ($installLink) {
            New-Item -ItemType HardLink -Path $pair.Link -Target $pair.Target | Out-Null
        }
    }

    $weightSet = [ordered]@{
        schema = 'com.stellaria.auralis.weight-set.v1'
        componentId = $definition.Id
        foundation = 'foundation.avf'
        adapter = 'voice.ava'
        files = @('foundation.avf', 'voice.ava')
        providerPython = $ProviderPython
        rvcProviderRoot = $RvcProviderRoot
        gptProviderRoot = $GptProviderRoot
        packageCache = $PackageCache
    }
    [IO.File]::WriteAllText(
        (Join-Path $weights 'weight-set.json'),
        ($weightSet | ConvertTo-Json -Depth 8) + "`n",
        [Text.UTF8Encoding]::new($false))

    $payload = Get-ChildItem -LiteralPath $runtime -File -Recurse |
        ForEach-Object {
            $_.FullName.Substring($component.Length + 1).Replace('\', '/')
        }
    $manifest = [ordered]@{
        schema = 'com.stellaria.auralis.model-component.v1'
        id = $definition.Id
        name = "$($definition.Name) For BasicXRuntime"
        version = '1.0.0-local'
        runtime = [ordered]@{
            abi = 'basicx-runtime-v1'
            distribution = 'For BasicXRuntime'
            entrypoint = 'runtime/basicx-runtime.exe'
            protocol = 'com.stellaria.auralis.basicx-process.v1'
            modes = $definition.Modes
            providerBoundary = 'BasicX owns lifecycle, admission, resources, state, recovery, and protocol; admitted PyTorch providers execute model kernels.'
        }
        payloadFiles = @($payload)
    }
    [IO.File]::WriteAllText(
        (Join-Path $component 'component.json'),
        ($manifest | ConvertTo-Json -Depth 8) + "`n",
        [Text.UTF8Encoding]::new($false))
}

Write-Output "Installed four For BasicXRuntime voice components at: $ComponentRoot"
