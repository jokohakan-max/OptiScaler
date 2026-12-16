param([ValidateRange(30,300)][int]$Seconds=300)
$ErrorActionPreference='Stop'
$identity=[Security.Principal.WindowsIdentity]::GetCurrent()
$principal=New-Object Security.Principal.WindowsPrincipal($identity)
if(-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)){
  Write-Host 'Right-click Start-Engine-Capture.cmd and select Run as administrator.'
  exit 1
}
$p=Get-Process -Name Starfield -ErrorAction SilentlyContinue | Select-Object -First 1
if(-not $p){
  Write-Host 'Ready. Launch Starfield normally. Capture starts automatically.'
  $wait=[Diagnostics.Stopwatch]::StartNew()
  while(-not $p -and $wait.Elapsed.TotalMinutes -lt 10){
    Start-Sleep -Seconds 1
    $p=Get-Process -Name Starfield -ErrorAction SilentlyContinue | Select-Object -First 1
  }
  if(-not $p){Write-Host 'Starfield was not detected within 10 minutes. Run again.';exit 1}
}
$gameId=$p.Id
$reportRoot=Join-Path $PSScriptRoot 'report'
New-Item -ItemType Directory -Path $reportRoot -Force | Out-Null
$dir=Join-Path $reportRoot ('GTXLab-Engine-'+(Get-Date -Format 'yyyyMMdd-HHmmss')+'-'+$gameId)
New-Item -ItemType Directory -Path $dir | Out-Null
$meta=Join-Path $dir 'session.txt'
@("GTXLab Engine Accelerator v0.1c","UTC start: $([DateTime]::UtcNow.ToString('o'))","PID: $gameId","Requested seconds: $Seconds","Logical processors: $([Environment]::ProcessorCount)") | Set-Content $meta
try {
  $exe=$p.MainModule.FileName
  "Game file version: $([Diagnostics.FileVersionInfo]::GetVersionInfo($exe).FileVersion)" | Add-Content $meta
} catch { 'Game version unavailable' | Add-Content $meta }
$wpr=Get-Command wpr.exe -ErrorAction SilentlyContinue
$owned=$false
$rows=New-Object 'System.Collections.Generic.List[object]'
$threads=New-Object 'System.Collections.Generic.List[object]'
$prev=@{}
$clock=[Diagnostics.Stopwatch]::StartNew()
try {
  if($wpr){
    $oldPreference=$ErrorActionPreference
    try {
      $ErrorActionPreference='Continue'
      $start=& $wpr.Source -start CPU.light 2>&1
      $code=$LASTEXITCODE
    } finally { $ErrorActionPreference=$oldPreference }
    $start | Out-File (Join-Path $dir 'wpr-start.txt')
    if($code -eq 0){$owned=$true}
    else { 'WPR did not start; existing recording or unavailable profile. No external session will be stopped.' | Add-Content $meta }
  }
  Write-Host "Recording for up to $Seconds seconds, or until Starfield exits. Play normally."
  $clock.Restart()
  while($clock.Elapsed.TotalSeconds -lt $Seconds){
    $p=Get-Process -Id $gameId -ErrorAction SilentlyContinue
    if(-not $p){break}
    $now=[DateTime]::UtcNow.ToString('o')
    $t=$clock.Elapsed.TotalSeconds
    $rows.Add([pscustomobject]@{utc=$now;seconds=[math]::Round($t,3);cpu_total_ms=$p.TotalProcessorTime.TotalMilliseconds;private_bytes=$p.PrivateMemorySize64;working_set_bytes=$p.WorkingSet64;threads=$p.Threads.Count;handles=$p.HandleCount})
    foreach($th in $p.Threads){
      try{
        $id=$th.Id
        $cpu=$th.TotalProcessorTime.TotalMilliseconds
        if($prev.ContainsKey($id)){
          $last=$prev[$id];$dt=$t-$last.t
          if($dt -gt 0 -and $cpu -ge $last.cpu){
            $threads.Add([pscustomobject]@{utc=$now;seconds=[math]::Round($t,3);tid=$id;cpu_ms_delta=[math]::Round($cpu-$last.cpu,3);interval_seconds=[math]::Round($dt,3);one_core_pct=[math]::Round(($cpu-$last.cpu)/($dt*10),2)})
          }
        }
        $prev[$id]=@{cpu=$cpu;t=$t}
      } catch {}
    }
    Start-Sleep -Seconds 2
  }
} finally {
  if($owned){
    $oldPreference=$ErrorActionPreference
    try {
      $ErrorActionPreference='Continue'
      $stop=& $wpr.Source -stop (Join-Path $dir 'engine.etl') 2>&1
      $stopCode=$LASTEXITCODE
    } finally { $ErrorActionPreference=$oldPreference }
    $stop | Out-File (Join-Path $dir 'wpr-stop.txt')
    "WPR stop exit code: $stopCode" | Add-Content $meta
  }
  $rows | Export-Csv (Join-Path $dir 'process.csv') -NoTypeInformation
  $threads | Export-Csv (Join-Path $dir 'threads.csv') -NoTypeInformation
  $threads | Group-Object tid | ForEach-Object {
    [pscustomobject]@{tid=$_.Name;cpu_ms=($_.Group | Measure-Object cpu_ms_delta -Sum).Sum;sample_count=$_.Count}
  } | Sort-Object cpu_ms -Descending | Select-Object -First 25 | Export-Csv (Join-Path $dir 'top-threads.csv') -NoTypeInformation
  "UTC end: $([DateTime]::UtcNow.ToString('o'))" | Add-Content $meta
  $small=Get-ChildItem -LiteralPath $dir -File | Where-Object Extension -ne '.etl' | Select-Object -ExpandProperty FullName
  if($small){Compress-Archive -LiteralPath $small -DestinationPath ($dir+'.zip') -Force}
  Write-Host "Report: $dir.zip"
  Write-Host "Keep engine.etl locally for Windows Performance Analyzer. It may contain system-wide process names and paths."
}
