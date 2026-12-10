param(
    [string]$Compiler = 'gcc', [string]$OutDir = '', [int[]]$Versions = @(10,11,12,13,14,15,16,18),
    [switch]$StagedPicker, [switch]$EvalTuner, [string]$EvalWeights, [switch]$MinorMobility, [switch]$Native
)
$ErrorActionPreference = 'Stop'
$compilerPath = (Get-Command $Compiler -ErrorAction Stop).Source
if (($StagedPicker -or $EvalTuner -or $EvalWeights -or $MinorMobility) -and
    ($Versions.Count -ne 1 -or $Versions[0] -ne 18)) { throw 'Experiments require -Versions 18.' }
if ($EvalTuner -and ($StagedPicker -or $EvalWeights -or $MinorMobility)) {
    throw 'Build the default evaluation collector separately with -EvalTuner.'
}
if (-not $OutDir) { $OutDir = Join-Path $PSScriptRoot 'build/benchmarks' }
New-Item -ItemType Directory -Force -Path $outDir | Out-Null
$flags = @('-std=gnu11', '-O3', '-DNDEBUG', '-Wall', '-Wextra', '-I', $PSScriptRoot)
if ($Native) { $flags += @('-march=native', '-flto=auto') }
if ($StagedPicker) { $flags += '-DCHESSBOT_STAGED_PICKER' }
if ($EvalTuner) { $flags += '-DCHESSBOT_EVAL_TUNER' }
if ($MinorMobility) { $flags += '-DCHESSBOT_MINOR_MOBILITY' }
if ($EvalWeights) {
    $EvalWeights = (Resolve-Path -LiteralPath $EvalWeights).Path
    $flags += @('-include', $EvalWeights)
}
$compilerVersion = & $compilerPath --version
$weightsHash = if ($EvalWeights) { (Get-FileHash -LiteralPath $EvalWeights -Algorithm SHA256).Hash }
@{ compiler = $compilerPath; version = $compilerVersion[0]; flags = $flags; weights_sha256 = $weightsHash } |
    ConvertTo-Json | Set-Content -Encoding UTF8 (Join-Path $outDir 'build-info.json')
foreach ($version in $Versions) {
    if ($version -lt 10 -or $version -gt 18 -or $version -eq 17) { throw "Unsupported benchmark version: $version" }
    Write-Host "Building benchmark adapter v$version"
    $sources = @('benchmarks/adapter.c', 'Board.c', 'Position.c', 'Eval.c', 'NNUE.c', 'Data.c', 'Zobrist.c') |
        ForEach-Object { Join-Path $PSScriptRoot $_ }
    & $compilerPath @flags "-DBENCH_VERSION=$version" @sources -o (Join-Path $outDir "v$version.exe") -lm
    if ($LASTEXITCODE -ne 0) { throw "Benchmark build failed for v$version." }
}
