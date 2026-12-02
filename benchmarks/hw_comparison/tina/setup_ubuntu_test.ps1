param(
    [string]$TinaTgz = $env:TINA_TGZ,
    [string]$Container = $(if ($env:TINA_CONTAINER) { $env:TINA_CONTAINER } else { "ubuntu-test" })
)

$ErrorActionPreference = "Stop"
$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..\..\..")).Path

if (-not $TinaTgz) {
    $tinaDir = Join-Path $RepoRoot "benchmarks\tools\tina"
    $found = Get-ChildItem -Path $tinaDir -Filter "*linux*.tgz" -Recurse -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($found) { $TinaTgz = $found.FullName }
}

if (-not $TinaTgz -or -not (Test-Path $TinaTgz)) {
    throw "Linux TINA archive not found. Place tina-4.0.0-amd64-linux.tgz under benchmarks\tools\tina\ or pass -TinaTgz / set `$env:TINA_TGZ. See benchmarks\tools\README.md."
}

$existing = docker ps -a --filter "name=^/$Container$" --format "{{.Names}}"
if ($existing -eq $Container) {
    Write-Host "[tina-docker] Starting existing container '$Container'..."
    docker start $Container | Out-Null
} else {
    Write-Host "[tina-docker] Creating container '$Container' from ubuntu:latest..."
    docker run -dit --name $Container ubuntu:latest /bin/bash | Out-Null
}

Write-Host "[tina-docker] Copying $TinaTgz into '$Container'..."
docker cp $TinaTgz "${Container}:/tmp/tina.tgz"

Write-Host "[tina-docker] Installing /opt/tina-4.0.0 and libpolka ldconfig..."
docker exec $Container bash -lc "rm -rf /opt/tina-4.0.0 && tar -xzf /tmp/tina.tgz -C /opt && ln -sf /opt/tina-4.0.0/bin/* /usr/local/bin/ && echo '/opt/tina-4.0.0/lib' > /etc/ld.so.conf.d/tina.conf && ldconfig && rm -f /tmp/tina.tgz && mkdir -p /workspace/tina && tina -v 2>&1 | head -n 4"
Write-Host "[tina-docker] Ready."
