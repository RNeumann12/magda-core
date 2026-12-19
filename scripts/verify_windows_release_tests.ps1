param(
    [Parameter(Mandatory)][string]$BuildDirectory,
    [Parameter(Mandatory)][string]$ReportDirectory,
    [string]$ModelFixtureRoot
)

$ErrorActionPreference = 'Stop'
$build = (Resolve-Path -LiteralPath $BuildDirectory).Path
$reports = (New-Item -ItemType Directory -Path $ReportDirectory -Force).FullName

if ($ModelFixtureRoot) {
    $modelRoot = (Resolve-Path -LiteralPath $ModelFixtureRoot).Path
    $modelPaths = @{
        MAGDA_COMMAND_MODEL_DIR = 'command'
        MAGDA_COMMAND_TOKENIZER = 'command/tokenizer.json'
        MAGDA_MEDIA_DB_CLAP_MODEL = 'clap/clap_audio.onnx'
        MAGDA_MEDIA_DB_CLAP_TEXT_MODEL = 'clap/clap_text.onnx'
        MAGDA_MEDIA_DB_TOKENIZER_JSON = 'clap/tokenizer.json'
        MAGDA_STEM_DEMUCS_MODEL = 'demucs/htdemucs.onnx'
        MAGDA_STEM_SPLEETER_DIR = 'spleeter'
    }
    foreach ($relative in ($modelPaths.Values | Where-Object { $_ -notin 'command', 'spleeter' }) +
        @('command/command_model.onnx', 'command/maps.json', 'command/parity_cases.json',
          'spleeter/vocals.onnx', 'spleeter/accompaniment.onnx')) {
        $path = Join-Path $modelRoot $relative
        $file = Get-Item -LiteralPath $path -ErrorAction SilentlyContinue
        if ($null -eq $file -or $file.PSIsContainer -or $file.Length -eq 0) {
            throw "Missing or empty model fixture: $path"
        }
    }
}

& ctest --test-dir $build -C Release --parallel 4 --output-on-failure --no-tests=error `
    --output-junit (Join-Path $reports 'ctest.xml') --output-log (Join-Path $reports 'ctest.log')
$ctestExit = $LASTEXITCODE

$juceTests = Join-Path $build 'tests\magda_juce_tests_artefacts\Release\magda_juce_tests.exe'
$juceOutput = Join-Path $reports 'juce.log'
$juceErrors = Join-Path $reports 'juce-stderr.log'
$juce = Start-Process -FilePath $juceTests -Wait -PassThru -WindowStyle Hidden `
    -RedirectStandardOutput $juceOutput -RedirectStandardError $juceErrors
Get-Content -LiteralPath $juceOutput, $juceErrors -Tail 12

if ($ctestExit -ne 0 -or $juce.ExitCode -ne 0) {
    throw "Windows Release tests failed (CTest exit $ctestExit, JUCE exit $($juce.ExitCode)). Reports are in $reports."
}

if ($ModelFixtureRoot) {
    $previous = @{}
    $results = Join-Path $reports 'model-tests.xml'
    try {
        foreach ($name in $modelPaths.Keys) {
            $previous[$name] = [Environment]::GetEnvironmentVariable($name, 'Process')
            [Environment]::SetEnvironmentVariable($name, (Join-Path $modelRoot $modelPaths[$name]), 'Process')
        }
        & (Join-Path $build 'tests\magda_tests.exe') '[needs-model]' --reporter junit --out $results
        if ($LASTEXITCODE -ne 0) { throw "Model tests failed (exit $LASTEXITCODE). See $results." }

        [xml]$report = Get-Content -LiteralPath $results -Raw
        $cases = $report.SelectNodes('/testsuites/testsuite/testcase')
        # Catch2 emits additional JUnit rows for nested sections.
        $modelCases = @($cases | ForEach-Object { $_.GetAttribute('name').Split('/')[0] } | Sort-Object -Unique)
        $incomplete = $report.SelectNodes('/testsuites/testsuite/testcase/*[self::skipped or self::failure or self::error]')
        # The bundled Basic Pitch test plus the thirteen external-fixture cases.
        if ($modelCases.Count -lt 14 -or $incomplete.Count -gt 0) {
            throw "Model tests were incomplete ($($modelCases.Count) results, $($incomplete.Count) non-passing). See $results."
        }
        Write-Output "$($modelCases.Count) model-backed tests passed. See $results."
    } finally {
        foreach ($name in $previous.Keys) {
            if ($null -eq $previous[$name]) {
                [Environment]::SetEnvironmentVariable($name, [NullString]::Value, 'Process')
            } else {
                [Environment]::SetEnvironmentVariable($name, $previous[$name], 'Process')
            }
        }
    }
}
