param(
    [string] $QtRoot = 'C:\Qt\6.8.3\msvc2022_64',
    [string] $BuildDirectory = 'build-windows',
    [switch] $Deploy
)

$ErrorActionPreference = 'Stop'
$sourceRoot = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '..')).Path
$buildRoot = Join-Path $sourceRoot $BuildDirectory

cmake -S $sourceRoot -B $buildRoot -G 'Visual Studio 17 2022' -A x64 `
    "-DCMAKE_PREFIX_PATH=$QtRoot"
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
cmake --build $buildRoot --config Release --parallel
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
ctest --test-dir $buildRoot -C Release --output-on-failure
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

$binary = Join-Path $buildRoot 'Release\Stellaria Auralis.exe'
$env:PATH = (Join-Path $QtRoot 'bin') + ';' + $env:PATH
if ($Deploy) {
    $package = Join-Path $buildRoot 'package'
    New-Item -ItemType Directory -Force -Path $package | Out-Null
    Copy-Item -LiteralPath $binary -Destination $package -Force
    Copy-Item -LiteralPath (Join-Path $buildRoot 'Release\CapabilityPacks') `
        -Destination $package -Recurse -Force
    & (Join-Path $QtRoot 'bin\windeployqt.exe') --release --qmldir `
        (Join-Path $sourceRoot 'Sources\UI') `
        (Join-Path $package 'Stellaria Auralis.exe')
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    $binary = Join-Path $package 'Stellaria Auralis.exe'
}

& (Join-Path $PSScriptRoot 'verify_windows_release.ps1') `
    -Executable $binary -OutputDirectory (Join-Path $buildRoot 'acceptance-ui')
