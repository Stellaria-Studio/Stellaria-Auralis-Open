param(
    [Parameter(Mandatory = $true)] [string] $Executable,
    [Parameter(Mandatory = $true)] [string] $OutputDirectory
)

$ErrorActionPreference = 'Stop'
$executablePath = (Resolve-Path -LiteralPath $Executable).Path
$releaseRoot = Split-Path -Parent $executablePath
New-Item -ItemType Directory -Force -Path $OutputDirectory | Out-Null

$forbidden = Get-ChildItem -LiteralPath $releaseRoot -Recurse -File | Where-Object {
    $_.Name -match '(?i)(python|torch|onnxruntime|mlx|basicx-runtime|AuralisBasicXVoiceWorker)' -or
    $_.Extension -match '(?i)^\.(py|pyc|pth|pt|onnx)$'
}
if ($forbidden) {
    $names = ($forbidden.FullName -join [Environment]::NewLine)
    throw "Forbidden training/provider artifacts found in release:`n$names"
}

$packs = Get-ChildItem -LiteralPath (Join-Path $releaseRoot 'CapabilityPacks') `
    -Filter '*.json' -File
if ($packs.Count -lt 2) {
    throw 'The release is missing declarative capability packs.'
}
foreach ($pack in $packs) {
    $raw = Get-Content -LiteralPath $pack.FullName -Raw
    $manifest = $raw | ConvertFrom-Json
    if ($manifest.schema -eq 'com.stellaria.auralis.model-component.v1' -or
        $raw -match 'com\.stellaria\.auralis\.basicx-process\.v1' -or
        $raw -match '"packageKind"\s*:\s*"migration-validation"' -or
        $raw -match '"entrypoint"\s*:') {
        throw "Migration component/process contract found in release capability pack: $($pack.FullName)"
    }
    if ($manifest.schema -eq 'com.stellaria.auralis.capability-pack.v2') {
        if ($manifest.runtime -or
            $manifest.abi.auralis -ne 'auralis-capability-pack-v1' -or
            $manifest.abi.basicx -ne 'basicx-model-ir-v1' -or
            $manifest.abi.spx -ne 'spx-graph-ir-v1' -or
            $manifest.abi.stsl -ne 'stsl-artifact-runtime-v2' -or
            $manifest.execution.kind -ne 'native-basicx') {
            throw "Invalid native Auralis capability-pack ABI: $($pack.FullName)"
        }
    }
}

$pages = 'home', 'works', 'cover', 'singer', 'transcribe', 'compose', `
    'production', 'tts', 'timeline', 'graph', 'realtime', 'models', 'tune', `
    'training', 'settings', 'components'
foreach ($page in $pages) {
    $image = Join-Path $OutputDirectory "auralis-$page.png"
    $process = Start-Process -FilePath $executablePath `
        -ArgumentList @('--page', $page, '--screenshot', $image) `
        -Wait -PassThru -WindowStyle Hidden
    if ($process.ExitCode -ne 0) {
        throw "Auralis page '$page' exited with $($process.ExitCode)."
    }
    if (-not (Test-Path -LiteralPath $image) -or
        (Get-Item -LiteralPath $image).Length -eq 0) {
        throw "Auralis page '$page' did not render a screenshot."
    }
}

Write-Host "Auralis Windows release accepted: $releaseRoot"
