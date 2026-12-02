param(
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

function Invoke-Timed {
    param([string]$Label, [scriptblock]$Action)
    Write-Host "`n==================== $Label ====================" -ForegroundColor Cyan
    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    & $Action
    $sw.Stop()
    Write-Host ("[{0}] ElapsedMs={1:N2}" -f $Label, $sw.Elapsed.TotalMilliseconds) -ForegroundColor Green
}

try {
    Invoke-Timed "PrioritizedTPN (hw.json)" {
        cmd /c "`"$PtpnBin`" analyze -f test\fixtures\motivating-examples\hw.json --diagnostics json 2>&1"
        if ($LASTEXITCODE -ne 0) { throw "ptpn failed ($LASTEXITCODE)" }
    }

    Invoke-Timed "UPPAAL 5.0.0 (uppaal/hw.xml)" {
        cmd /c "`"$VerifytaBin`" -s -u benchmarks\hw_comparison\uppaal\hw.xml benchmarks\hw_comparison\uppaal\hw.q 2>&1"
        if ($LASTEXITCODE -ne 0) { throw "verifyta failed ($LASTEXITCODE)" }
    }

    Invoke-Timed "Oris / Sirio 2.0.5 (JDK 24)" {
        $javac = Join-Path $Jdk24Home "bin\javac.exe"
        $java = Join-Path $Jdk24Home "bin\java.exe"
        $outDir = "build-bench\oris_classes"
        New-Item -ItemType Directory -Force $outDir | Out-Null
        cmd /c "`"$javac`" -cp `"$OrisHome\*`" -d `"$outDir`" benchmarks\hw_comparison\oris\RunHwSirio.java 2>&1"
        if ($LASTEXITCODE -ne 0) { throw "javac failed ($LASTEXITCODE)" }
        cmd /c "`"$java`" -cp `"$outDir;$OrisHome\*`" RunHwSirio 2>&1"
        if ($LASTEXITCODE -ne 0) { throw "java RunHwSirio failed ($LASTEXITCODE)" }
    }

    Invoke-Timed "Romeo 3.10.13 CLI (romeo/hw.cts)" {
        cmd /c "`"$RomeoCli`" benchmarks\hw_comparison\romeo\hw.cts 2>&1"
        if ($LASTEXITCODE -ne 0) { throw "romeo-cli failed ($LASTEXITCODE)" }
    }

    Invoke-Timed "PToPNer (ptopner/hw.ppn)" {
        cmd /c "`"$PtopnerBin`" verify benchmarks\hw_comparison\ptopner\hw.ppn --json 2>&1"
        if ($LASTEXITCODE -ne 0) { throw "ptopner failed ($LASTEXITCODE)" }
    }

    Invoke-Timed "Tina 4.0.0 Linux via Docker ($TinaContainer)" {
        docker start $TinaContainer | Out-Null
        docker cp benchmarks\hw_comparison\tina\hw.net "${TinaContainer}:/workspace/tina/hw.net"
        docker cp benchmarks\hw_comparison\tina\hw_bounded.net "${TinaContainer}:/workspace/tina/hw_bounded.net"
        docker exec $TinaContainer bash -lc "sed -i 's/\r\$//' /workspace/tina/*.net"
        Write-Host "--- tina -W (hw.net) ---"
        docker exec $TinaContainer bash -lc "tina -W -s 0 -c 100 -q /workspace/tina/hw.net 2>&1"
        Write-Host "--- tina -S (hw_bounded.net) ---"
        docker exec $TinaContainer bash -lc "tina -S -s 0 -q /workspace/tina/hw_bounded.net 2>&1"
        Write-Host "--- tina -S -sw (hw.net) ---"
        docker exec $TinaContainer bash -lc "tina -S -s 0 -sw -q /workspace/tina/hw.net 2>&1"
    }
} finally {
    Pop-Location
}
