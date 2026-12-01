# Runs the integration tests (Tests\integration_test.cpp) against a real S3-compatible server.
#
#   scripts\integration-tests.ps1                  # moto in a local Python venv (default; also used by CI)
#   scripts\integration-tests.ps1 -Server minio    # MinIO via docker compose (needs Docker Desktop)
#   scripts\integration-tests.ps1 -Server external -Endpoint https://... -AccessKey ... # any server
#
# Notes:
# - moto does not verify request signatures; the signature test is skipped there. SigV4 itself is
#   covered by the unit tests on AWS's published examples, and by MinIO, which does verify.
# - The keys used here belong to a throwaway local server. They are passed to the test process in
#   environment variables; the Bucketfold app itself only ever reads keys from Credential Manager.
param(
    [ValidateSet('moto', 'minio', 'external')] [string]$Server = 'moto',
    [string]$Endpoint = 'http://127.0.0.1:9000',
    [string]$AccessKey = 'bucketfold-test',
    [string]$SecretKey = 'bucketfold-test-secret',
    [string]$Configuration = 'Debug',
    [string]$Filter = 'Integration.*'
)
$ErrorActionPreference = 'Stop'
$repo = Split-Path $PSScriptRoot -Parent
$tests = Join-Path $repo "build\x64\$Configuration\BucketfoldTests.exe"
if (-not (Test-Path $tests)) { throw "Build first: $tests not found" }

function Wait-Port([string]$url) {
    for ($i = 0; $i -lt 60; $i++) {
        try { Invoke-WebRequest -Uri $url -UseBasicParsing -TimeoutSec 2 | Out-Null; return } catch {
            if ($_.Exception.Response) { return }  # any HTTP answer (even 403) means it is up
        }
        Start-Sleep -Milliseconds 500
    }
    throw "server at $url did not start"
}

$serverProcess = $null
try {
    switch ($Server) {
        'moto' {
            $venv = Join-Path $repo 'build\it-venv'
            if (-not (Test-Path "$venv\Scripts\moto_server.exe")) {
                Write-Host "Creating $venv with moto[server] (about 250 MB) ..."
                if (Get-Command py -ErrorAction SilentlyContinue) { py -3 -m venv $venv } else { python -m venv $venv }
                & "$venv\Scripts\python.exe" -m pip install --quiet --disable-pip-version-check "moto[server]>=5,<6"
            }
            $port = ([Uri]$Endpoint).Port
            $serverProcess = Start-Process "$venv\Scripts\moto_server.exe" -ArgumentList '-H', '127.0.0.1', '-p', $port `
                -PassThru -WindowStyle Hidden -RedirectStandardError (Join-Path $repo 'build\moto.log')
        }
        'minio' {
            $env:MINIO_ROOT_USER = $AccessKey
            $env:MINIO_ROOT_PASSWORD = $SecretKey
            docker compose -f (Join-Path $PSScriptRoot 'docker-compose.minio.yml') up -d --wait
        }
        'external' { }
    }
    Wait-Port $Endpoint

    $env:BF_IT_ENDPOINT = $Endpoint
    $env:BF_IT_ACCESS_KEY = $AccessKey
    $env:BF_IT_SECRET_KEY = $SecretKey
    & $tests "--gtest_filter=$Filter" "--gtest_output=xml:$(Join-Path $repo 'build\integration-results.xml')"
    $code = $LASTEXITCODE
} finally {
    Remove-Item Env:BF_IT_ENDPOINT, Env:BF_IT_ACCESS_KEY, Env:BF_IT_SECRET_KEY -ErrorAction SilentlyContinue
    if ($serverProcess) { Stop-Process -Id $serverProcess.Id -Force -ErrorAction SilentlyContinue }
    if ($Server -eq 'minio') { docker compose -f (Join-Path $PSScriptRoot 'docker-compose.minio.yml') down }
}
exit $code
