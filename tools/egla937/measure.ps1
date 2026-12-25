$ErrorActionPreference = 'Continue'
New-Item -ItemType Directory out -Force | Out-Null
$root = $PWD.Path
$guest = "$root\tools\egla937\guest.nro"
function Run($name, $build, $arguments, $envs = @{}) {
  $dir = "$root\out\$name"; New-Item -ItemType Directory "$dir\user" -Force | Out-Null
  Push-Location $dir
  foreach ($k in $envs.Keys) { Set-Item "env:$k" $envs[$k] }
  $out = & "$root\packs\pack-$build\commit_guest.exe" $guest @arguments 2>&1
  $code = $LASTEXITCODE
  foreach ($k in $envs.Keys) { Remove-Item "env:$k" }
  Pop-Location
  Write-Host "--- $name (exit $code)"
  $out | Select-String 'RESULT' | ForEach-Object { Write-Host $_ }
  Get-ChildItem $dir -Recurse -Include *.txt | Get-Content -Encoding UTF8 | Select-String 'commit|Host fault|out of memory|Not enough|Failed to allocate|fastmem|reserves' | Select-Object -First 25 | ForEach-Object { Write-Host "    $_" }
}
$builds = @('nx2', 'pr2240', 'fix')
Write-Host '===== 4 GB console, 2 GiB heap, 3 launches'
foreach ($b in $builds) { Run "small-$b" $b @(3, 0, 256, 8, 3) }
Write-Host '===== 12 GB console, 4 GiB heap in 256 MiB steps, 5 launches'
foreach ($b in $builds) { Run "big-$b" $b @(5, 4, 256, 16, 2) }
Run 'big-fix-commit-all' 'fix' @(2, 4, 256, 16, 2) @{ EDEN_BACKING_COMMIT_ALL = '1' }
Write-Host '===== 12 GB console, one 4 GiB request, 3 launches'
foreach ($b in $builds) { Run "once-$b" $b @(3, 4, 4096, 1, 2) }
Write-Host '===== small steps: 2 MiB at a time to 1 GiB'
foreach ($b in $builds) { Run "steps-$b" $b @(2, 4, 2, 512, 2) }
Write-Host '===== ten launches in a row'
foreach ($b in @('nx2', 'fix')) { Run "ten-$b" $b @(10, 4, 512, 4, 1) }
function Hog($leave) {
  Remove-Item hog.ready -ErrorAction SilentlyContinue
  $p = Start-Process "$root\bench.exe" -ArgumentList 'hog', $leave -PassThru -NoNewWindow
  foreach ($i in 1..120) { if (Test-Path hog.ready) { break }; Start-Sleep 1 }
  $p
}
foreach ($leave in 3000, 1200) {
  Write-Host "===== low page file: $leave MiB of commit left"
  foreach ($b in $builds) {
    $hog = Hog $leave
    Run "low$leave-steps-$b" $b @(2, 4, 256, 16, 1)
    Run "low$leave-once-$b" $b @(1, 4, 4096, 1, 1)
    Stop-Process $hog; Start-Sleep 2
  }
}
