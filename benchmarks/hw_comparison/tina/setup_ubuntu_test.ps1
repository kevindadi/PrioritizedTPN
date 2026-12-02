param(
    [string]$TinaTgz = "E:\petrinet\tina-4.0.0-amd64-linux.tgz",
    [string]$Container = "ubuntu-test"
)

$ErrorActionPreference = "Stop"

if (-not (Test-Path $TinaTgz)) {
    throw "Tina Linux archive not found: $TinaTgz"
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
