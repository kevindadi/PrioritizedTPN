param(
    [string]$Case = "all",
    [string]$PtpnBin = $(if ($env:PTPN_BIN) { $env:PTPN_BIN } else { "build-vs\Release\ptpn.exe" }),
    [string]$VerifytaBin = $(if ($env:UPPAAL_VERIFYTA) { $env:UPPAAL_VERIFYTA } else { "E:\petrinet\UPPAAL-5.0.0\bin\verifyta.exe" }),
    [string]$Jdk24Home = $(if ($env:JDK24_HOME) { $env:JDK24_HOME } else { "C:\Program Files\BellSoft\LibericaJDK-24-Full" }),
    [string]$OrisHome = $(if ($env:ORIS_HOME) { $env:ORIS_HOME } else { "E:\petrinet\oris" }),
    [string]$RomeoCli = $(if ($env:ROMEO_CLI) { $env:ROMEO_CLI } else { "E:\petrinet\romeo-3.10.13-win64\romeo-3.10.13\bin\romeo-cli.exe" }),
    [string]$PtopnerBin = $(if ($env:PTOPNER_BIN) { $env:PTOPNER_BIN } else { "build-bench\PToPNer\build\Release\ptopner.exe" }),
    [string]$TinaContainer = $(if ($env:TINA_CONTAINER) { $env:TINA_CONTAINER } else { "ubuntu-test" })
)

$ErrorActionPreference = "Stop"
$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..\..")).Path
Push-Location $RepoRoot

$Cases = @(
    @{ Name = "hw_zero_comm";     Tdg = "benchmarks\hw_comparison\cases\hw_zero_comm.json";     Net = "hw_zero_comm.net" },
    @{ Name = "hw";               Tdg = "test\fixtures\motivating-examples\hw.json";            Net = "hw_bounded.net" },
    @{ Name = "hw_comm2";         Tdg = "benchmarks\hw_comparison\cases\hw_comm2.json";         Net = "hw_comm2_bounded.net" },
    @{ Name = "hw_multi_preempt"; Tdg = "benchmarks\hw_comparison\cases\hw_multi_preempt.json"; Net = "hw_multi_preempt_bounded.net" },
    @{ Name = "hw_prio_swap";     Tdg = "benchmarks\hw_comparison\cases\hw_prio_swap.json";     Net = "hw_prio_swap_bounded.net" }
)

if ($Case -ne "all") {
    $Cases = $Cases | Where-Object { $_.Name -eq $Case }
    if ($Cases.Count -eq 0) { throw "Unknown case '$Case'. Expected: all | hw_zero_comm | hw | hw_comm2 | hw_multi_preempt | hw_prio_swap" }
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
    $javac = Join-Path $Jdk24Home "bin\javac.exe"
    $java = Join-Path $Jdk24Home "bin\java.exe"
    $orisOut = "build-bench\oris_classes"
    New-Item -ItemType Directory -Force $orisOut | Out-Null
    cmd /c "`"$javac`" -cp `"$OrisHome\*`" -d `"$orisOut`" benchmarks\hw_comparison\oris\RunHwSirio.java 2>&1"
    if ($LASTEXITCODE -ne 0) { throw "javac RunHwSirio failed ($LASTEXITCODE)" }

    docker start $TinaContainer | Out-Null
    docker exec $TinaContainer bash -lc "mkdir -p /workspace/tina" | Out-Null

    foreach ($c in $Cases) {
        $n = $c.Name
        Write-Host "`n################################################################" -ForegroundColor Yellow
        Write-Host "CASE: $n" -ForegroundColor Yellow
        Write-Host "################################################################" -ForegroundColor Yellow

        Invoke-Timed "PrioritizedTPN [$n]" {
            cmd /c "`"$PtpnBin`" analyze -f `"$($c.Tdg)`" --diagnostics json 2>&1"
            if ($LASTEXITCODE -ne 0) { throw "ptpn failed on $n ($LASTEXITCODE)" }
        }

        Invoke-Timed "UPPAAL 5.0.0 [$n]" {
            cmd /c "`"$VerifytaBin`" -s -u `"benchmarks\hw_comparison\uppaal\$n.xml`" `"benchmarks\hw_comparison\uppaal\$n.q`" 2>&1"
            if ($LASTEXITCODE -ne 0) { throw "verifyta failed on $n ($LASTEXITCODE)" }
        }

        Invoke-Timed "Oris / Sirio 2.0.5 [$n]" {
            cmd /c "`"$java`" -cp `"$orisOut;$OrisHome\*`" RunHwSirio `"$n`" 2>&1"
            if ($LASTEXITCODE -ne 0) { throw "RunHwSirio failed on $n ($LASTEXITCODE)" }
        }

        Invoke-Timed "Romeo 3.10.13 CLI [$n]" {
            cmd /c "`"$RomeoCli`" `"benchmarks\hw_comparison\romeo\$n.cts`" 2>&1"
            if ($LASTEXITCODE -ne 0) { throw "romeo-cli failed on $n ($LASTEXITCODE)" }
        }

        Invoke-Timed "PToPNer [$n]" {
            cmd /c "`"$PtopnerBin`" verify `"benchmarks\hw_comparison\ptopner\$n.ppn`" --json 2>&1"
            if ($LASTEXITCODE -ne 0) { throw "ptopner failed on $n ($LASTEXITCODE)" }
        }

        Invoke-Timed "Tina 4.0.0 Docker ($TinaContainer) [$n]" {
            $netName = $c.Net
            docker cp "benchmarks\hw_comparison\tina\$netName" "${TinaContainer}:/workspace/tina/$netName"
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
