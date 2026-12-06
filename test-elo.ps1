param(
    [ValidateSet('staged', 'tuned', 'mobility')][string]$Candidate = 'staged',
    [ValidateRange(1, 1000)][int]$Pairs = 100,
    [ValidateRange(1, 64)][int]$Jobs = 2,
    [int]$StockfishElo = 2770,
    [string]$Python = 'python',
    [string]$Compiler = 'gcc'
)
$ErrorActionPreference = 'Stop'
$runDirectory = Join-Path $PSScriptRoot ('build/elo-tests/' + (Get-Date -Format 'yyyyMMdd-HHmmss-fff'))
$baselineDirectory = Join-Path $runDirectory 'baseline'
$candidateDirectory = Join-Path $runDirectory $Candidate
$buildScript = Join-Path $PSScriptRoot 'build-benchmarks.ps1'
$options = @{}
switch ($Candidate) {
    'staged' { $options.StagedPicker = $true }
    'mobility' { $options.MinorMobility = $true }
    'tuned' {
        $weights = Join-Path $PSScriptRoot 'build/elo/weights.h'
        if (!(Test-Path -LiteralPath $weights)) { throw "Missing fitted weights: $weights" }
        $options.EvalWeights = $weights
    }
}
& $buildScript -Versions 17 -Compiler $Compiler -OutDir $baselineDirectory
& $buildScript -Versions 17 -Compiler $Compiler -OutDir $candidateDirectory @options
Write-Host "Testing $Candidate against the reference, both versus Stockfish $StockfishElo."
Write-Host "$($Pairs * 4) games at 3 seconds + 50 ms, with $Jobs concurrent pairs."
& $Python (Join-Path $PSScriptRoot 'benchmarks/ab.py') match `
    --baseline-binary (Join-Path $baselineDirectory 'v17.exe') `
    --candidate-binary (Join-Path $candidateDirectory 'v17.exe') `
    --stockfish (Join-Path $PSScriptRoot 'stockfish.exe') --sf-elo $StockfishElo `
    --stockfish-only --time-control 3000+50 --pairs $Pairs --jobs $Jobs `
    --openings (Join-Path $PSScriptRoot 'test_pos_dataset_normal.txt') `
    --out (Join-Path $runDirectory 'results')
if ($LASTEXITCODE -ne 0) { throw "Elo test failed (exit $LASTEXITCODE)." }
Write-Host "Results: $(Join-Path $runDirectory 'results/summary.json')"
