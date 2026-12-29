# Build actual Windows executables from the shared Go package. No third-party deps.
param([string]$OutDir = (Join-Path $PSScriptRoot "bin"))
$ErrorActionPreference = 'Stop'
Push-Location $PSScriptRoot
try {
    $go = (Get-Command go.exe -ErrorAction Stop).Source
    & $go version
    if ($LASTEXITCODE -ne 0) { throw "Go compiler unavailable" }
    & $go test ./...
    if ($LASTEXITCODE -ne 0) { throw "Go tests failed" }
    New-Item -ItemType Directory -Force $OutDir | Out-Null
    $OutDir = (Resolve-Path $OutDir).Path
    $tools = @('mouse','keyboard','screen','window_detect','window_focus','process','filesystem','clipboard','audio','ipc')
    foreach ($tool in $tools) {
        & $go build -trimpath -ldflags "-s -w -X main.boundTool=$tool" -o (Join-Path $OutDir "zti-$tool.exe") ./cmd/tool
        if ($LASTEXITCODE -ne 0) { throw "Build failed: $tool" }
    }
    & $go build -trimpath -ldflags "-s -w" -o (Join-Path $OutDir "zti-smoke-fixture.exe") ./cmd/smoke-fixture
    if ($LASTEXITCODE -ne 0) { throw "Smoke fixture build failed" }
    Get-ChildItem $OutDir -Filter 'zti-*.exe' | ForEach-Object {
        [pscustomobject]@{ name = $_.Name; bytes = $_.Length; sha256 = (Get-FileHash $_.FullName -Algorithm SHA256).Hash }
    } | ConvertTo-Json | Set-Content -Encoding utf8 (Join-Path $OutDir 'build-manifest.json')
    Write-Host "Built ten tool executables and one disposable smoke fixture in $OutDir"
} finally { Pop-Location }
