# Builds everything, runs every test exe with a timeout, and writes out\report.txt.
# Usage (from tests\):  powershell -File run_all.ps1 [-Filter pattern] [-TimeoutSec 300]
param([string]$Filter = "*", [int]$TimeoutSec = 300)
Set-Location $PSScriptRoot
Remove-Item "out\report.txt" -ErrorAction SilentlyContinue      # never let an old report pass for this run's
$buildOut = cmd /c ".\build.bat" 2>&1
$buildCode = $LASTEXITCODE
$buildOut | Select-String "FAILED" | ForEach-Object { Write-Host $_.Line }
if ($buildCode -ne 0) { Write-Host "BUILD FAILED (exit $buildCode): not running tests against stale or missing binaries"; exit 1 }
$report = "out\report.txt"; "" | Set-Content $report
$summary = @()
foreach ($exe in Get-ChildItem out\t_$Filter.exe | Sort-Object Name) {
    $n = $exe.BaseName
    $p = Start-Process $exe.FullName -NoNewWindow -PassThru -RedirectStandardOutput "out\$n.out.txt" -RedirectStandardError "out\$n.err.txt"
    $null = $p.Handle      # touching Handle caches the process handle so ExitCode is readable later
    $t0 = Get-Date
    if (-not $p.WaitForExit($TimeoutSec * 1000)) { $p.Kill(); $status = "TIMEOUT" }
    else { $p.WaitForExit(); $status = "exit $($p.ExitCode)" }      # second call makes ExitCode available
    $secs = [math]::Round(((Get-Date) - $t0).TotalSeconds, 1)
    Add-Content $report "##### $n  [$status, ${secs}s]"
    Add-Content $report (Get-Content "out\$n.out.txt")
    $err = @(Get-Content "out\$n.err.txt" -ErrorAction SilentlyContinue)
    if ($err.Count) { Add-Content $report "-- stderr ($($err.Count) lines), first 3:"; Add-Content $report ($err | Select-Object -First 3) }
    Add-Content $report ""
    $summary += "{0,-34} {1,-9} {2,6}s" -f $n, $status, $secs
}
Add-Content $report "##### SUMMARY"; Add-Content $report $summary
$bad = @($summary | Where-Object { $_ -notmatch "exit 0" })
Add-Content $report ""; Add-Content $report $(if ($bad.Count) { "OVERALL: FAIL ($($bad.Count) test(s) failed or timed out)" } else { "OVERALL: PASS (all $($summary.Count) tests)" })
Get-Content $report
if ($bad.Count) { exit 1 }
