param(
    [string]$Case = "all",
    [string]$ToolsRoot = $(if ($env:BENCH_TOOLS_ROOT) { $env:BENCH_TOOLS_ROOT } else { "" }),
    [string]$PtpnBin = $(if ($env:PTPN_BIN) { $env:PTPN_BIN } else { "" }),
    [string]$VerifytaBin = $(if ($env:UPPAAL_VERIFYTA) { $env:UPPAAL_VERIFYTA } else { "" }),
    [string]$Jdk24Home = $(if ($env:JDK24_HOME) { $env:JDK24_HOME } else { "" }),
    [string]$OrisHome = $(if ($env:ORIS_HOME) { $env:ORIS_HOME } else { "" }),
    [string]$RomeoCli = $(if ($env:ROMEO_CLI) { $env:ROMEO_CLI } else { "" }),
    [string]$PtopnerBin = $(if ($env:PTOPNER_BIN) { $env:PTOPNER_BIN } else { "" }),
    [string]$TinaContainer = $(if ($env:TINA_CONTAINER) { $env:TINA_CONTAINER } else { "ubuntu-test" })
)

$ErrorActionPreference = "Stop"
$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..\..")).Path
Push-Location $RepoRoot

function Resolve-ToolBinary {
    param([string]$Explicit, [string]$SubFolder, [string]$Filter, [string]$Hint)
    if ($Explicit) {
        if (-not (Test-Path $Explicit)) { throw "Configured path not found for ${Hint}: $Explicit" }
        return (Resolve-Path $Explicit).Path
    }
    $searchDir = Join-Path $ToolsRoot $SubFolder
    if (Test-Path $searchDir) {
        $match = Get-ChildItem -Path $searchDir -Filter $Filter -Recurse -File -ErrorAction SilentlyContinue | Select-Object -First 1
        if ($match) { return $match.FullName }
    }
    throw "Tool not found for $Hint. Place it under '$searchDir' or set the corresponding environment variable / parameter. See benchmarks\tools\README.md."
}

function Resolve-PtpnBinary {
    if ($PtpnBin) {
        if (-not (Test-Path $PtpnBin)) { throw "PTPN_BIN not found: $PtpnBin" }
        return (Resolve-Path $PtpnBin).Path
    }
    foreach ($cand in @("builds\release\bin\ptpn.exe", "builds\debug\bin\ptpn.exe", "builds\release\ptpn.exe", "build-vs\Release\ptpn.exe", "build\Release\ptpn.exe", "build\ptpn.exe")) {
        if (Test-Path $cand) { return (Resolve-Path $cand).Path }
    }
    throw "ptpn.exe not found. Build PrioritizedTPN first or set `$env:PTPN_BIN."
}

function Resolve-OrisDir {
    if ($OrisHome) {
        if (-not (Test-Path $OrisHome)) { throw "ORIS_HOME not found: $OrisHome" }
        return (Resolve-Path $OrisHome).Path
    }
    $searchDir = Join-Path $ToolsRoot "oris"
    if (Test-Path $searchDir) {
        $jar = Get-ChildItem -Path $searchDir -Filter "sirio-*.jar" -Recurse -File -ErrorAction SilentlyContinue | Select-Object -First 1
        if ($jar) { return $jar.DirectoryName }
    }
    throw "Oris/Sirio JARs not found under '$searchDir'. Place them there or set `$env:ORIS_HOME. See benchmarks\tools\README.md."
}

function Resolve-Jdk24 {
    if ($Jdk24Home) {
        if (-not (Test-Path (Join-Path $Jdk24Home "bin\java.exe"))) { throw "Invalid JDK24_HOME: $Jdk24Home" }
        return (Resolve-Path $Jdk24Home).Path
    }
    if ($env:JAVA_HOME -and (Test-Path (Join-Path $env:JAVA_HOME "bin\java.exe"))) {
        return $env:JAVA_HOME
    }
    $cmdJava = Get-Command java -ErrorAction SilentlyContinue
    if ($cmdJava) { return (Split-Path (Split-Path $cmdJava.Source -Parent) -Parent) }
    throw "Java 24+ not found. Set `$env:JDK24_HOME (or `$env:JAVA_HOME) to a JDK 24+ installation."
}

if (-not $ToolsRoot) {
    $ToolsRoot = Join-Path $RepoRoot "benchmarks\tools"
}

$Cases = @(
    @{ Name = "hw_zero_comm";     Tdg = "benchmarks\multi_tool_hw\cases\hw_zero_comm.json";     Net = "hw_zero_comm.net" },
    @{ Name = "hw";               Tdg = "benchmarks\multi_tool_hw\cases\hw.json";               Net = "hw_bounded.net" },
    @{ Name = "hw_comm2";         Tdg = "benchmarks\multi_tool_hw\cases\hw_comm2.json";         Net = "hw_comm2_bounded.net" },
    @{ Name = "hw_multi_preempt"; Tdg = "benchmarks\multi_tool_hw\cases\hw_multi_preempt.json"; Net = "hw_multi_preempt_bounded.net" },
    @{ Name = "hw_prio_swap";     Tdg = "benchmarks\multi_tool_hw\cases\hw_prio_swap.json";     Net = "hw_prio_swap_bounded.net" },
    @{ Name = "hw_jitter_cancel"; Tdg = "benchmarks\multi_tool_hw\cases\hw_jitter_cancel.json"; Net = "hw_jitter_cancel_bounded.net" }
)

if ($Case -ne "all") {
    $Cases = $Cases | Where-Object { $_.Name -eq $Case }
    if ($Cases.Count -eq 0) { throw "Unknown case '$Case'." }
}

function Invoke-Timed {
    param([string]$Label, [scriptblock]$Action)
    Write-Host "`n==================== $Label ====================" -ForegroundColor Cyan
    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    & $Action
    $sw.Stop()
    Write-Host ("[{0}] ElapsedMs={1:N2}" -f $Label, $sw.Elapsed.TotalMilliseconds) -ForegroundColor Green
}

try {
    $PtpnExe = Resolve-PtpnBinary
    $VerifytaExe = Resolve-ToolBinary -Explicit $VerifytaBin -SubFolder "uppaal" -Filter "verifyta.exe" -Hint "UPPAAL_VERIFYTA"
    $OrisDir = Resolve-OrisDir
    $JdkDir = Resolve-Jdk24
    $RomeoExe = Resolve-ToolBinary -Explicit $RomeoCli -SubFolder "romeo" -Filter "romeo-cli.exe" -Hint "ROMEO_CLI"
    $PtopnerExe = Resolve-ToolBinary -Explicit $PtopnerBin -SubFolder "ptopner" -Filter "ptopner.exe" -Hint "PTOPNER_BIN"

    $javac = Join-Path $JdkDir "bin\javac.exe"
    $java = Join-Path $JdkDir "bin\java.exe"
    $orisOut = "builds\bench\oris_classes"
    New-Item -ItemType Directory -Force $orisOut | Out-Null
    cmd /c "`"$javac`" -cp `"$OrisDir\*`" -d `"$orisOut`" benchmarks\multi_tool_hw\oris\RunHwSirio.java 2>&1"
    if ($LASTEXITCODE -ne 0) { throw "javac RunHwSirio failed ($LASTEXITCODE)" }

    docker start $TinaContainer | Out-Null
    docker exec $TinaContainer bash -lc "mkdir -p /workspace/tina" | Out-Null

    foreach ($c in $Cases) {
        $n = $c.Name
        Write-Host "`n################################################################" -ForegroundColor Yellow
        Write-Host "CASE: $n" -ForegroundColor Yellow
        Write-Host "################################################################" -ForegroundColor Yellow

        Invoke-Timed "PrioritizedTPN [$n]" {
            cmd /c "`"$PtpnExe`" analyze -f `"$($c.Tdg)`" --diagnostics json 2>&1"
            if ($LASTEXITCODE -ne 0) { throw "ptpn failed on $n ($LASTEXITCODE)" }
        }

        Invoke-Timed "UPPAAL 5.0.0 [$n]" {
            cmd /c "`"$VerifytaExe`" -s -u `"benchmarks\multi_tool_hw\uppaal\$n.xml`" `"benchmarks\multi_tool_hw\uppaal\$n.q`" 2>&1"
            if ($LASTEXITCODE -ne 0) { throw "verifyta failed on $n ($LASTEXITCODE)" }
        }

        Invoke-Timed "Oris / Sirio 2.0.5 [$n]" {
            cmd /c "`"$java`" -cp `"$orisOut;$OrisDir\*`" RunHwSirio `"$n`" 2>&1"
            if ($LASTEXITCODE -ne 0) { throw "RunHwSirio failed on $n ($LASTEXITCODE)" }
        }

        Invoke-Timed "Romeo 3.10.13 CLI [$n]" {
            cmd /c "`"$RomeoExe`" `"benchmarks\multi_tool_hw\romeo\$n.cts`" 2>&1"
            if ($LASTEXITCODE -ne 0) { throw "romeo-cli failed on $n ($LASTEXITCODE)" }
        }

        Invoke-Timed "PToPNer [$n]" {
            cmd /c "`"$PtopnerExe`" verify `"benchmarks\multi_tool_hw\ptopner\$n.ppn`" --json 2>&1"
            if ($LASTEXITCODE -ne 0) { throw "ptopner failed on $n ($LASTEXITCODE)" }
        }

        Invoke-Timed "Tina 4.0.0 Docker ($TinaContainer) [$n]" {
            $netName = $c.Net
            docker cp "benchmarks\multi_tool_hw\tina\$netName" "${TinaContainer}:/workspace/tina/$netName"
            docker exec $TinaContainer bash -lc "sed -i 's/\r\$//' `"/workspace/tina/$netName`""
            Write-Host "--- tina -W ($netName) ---"
            docker exec $TinaContainer bash -lc "tina -W -s 0 -c 100 -q `"/workspace/tina/$netName`" 2>&1"
            Write-Host "--- tina -S ($netName) ---"
            docker exec $TinaContainer bash -lc "tina -S -s 0 -c 100 -q `"/workspace/tina/$netName`" 2>&1"
        }
    }
} finally {
    Pop-Location
}
