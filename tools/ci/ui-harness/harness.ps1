param([Parameter(Mandatory)][string]$AppDir, [Parameter(Mandatory)][string]$OutDir, [string]$Label = 'local',
      [ValidateSet('window', 'art', 'banner')][string]$Mode = 'window')
$ErrorActionPreference = 'Stop'
Add-Type -Path (Join-Path $PSScriptRoot 'Win.cs') -ReferencedAssemblies System.Drawing
[void][Win]::SetProcessDpiAwarenessContext((New-Object IntPtr -ArgumentList -4))
Add-Type -AssemblyName System.Drawing

New-Item -ItemType Directory -Force $OutDir | Out-Null
$OutDir = (Resolve-Path $OutDir).Path
$summary = [ordered]@{ label = $Label; notes = New-Object System.Collections.ArrayList; steps = New-Object System.Collections.ArrayList }
$script:shotIndex = 0
$script:t0 = [Diagnostics.Stopwatch]::StartNew()

function Note([string]$text) { Write-Host "NOTE: $text"; [void]$summary.notes.Add($text) }

function Shot([string]$name) {
    $script:shotIndex++
    $file = '{0:D3}-{1}.png' -f $script:shotIndex, $name
    $bmp = [Win]::Grab()
    try { $bmp.Save((Join-Path $OutDir $file), [Drawing.Imaging.ImageFormat]::Png) } finally { $bmp.Dispose() }
    return $file
}

function Windows() { [Win]::TopLevel($script:proc.Id, $true) | ForEach-Object { [Win]::Describe($_) } }

function Step([string]$name, [string]$note = '') {
    $wins = @(Windows)
    $file = Shot $name
    $rec = [ordered]@{ step = $name; ms = $script:t0.ElapsedMilliseconds; shot = $file; foreground = [Win]::Foreground(); note = $note; windows = $wins }
    [void]$summary.steps.Add($rec)
    $brief = ($wins | ForEach-Object { "$($_.hwnd) '$($_.title)' win=$($_.window -join ',') client=$($_.client -join ',') zoomed=$($_.zoomed) ex=$($_.exstyle) rgn=$($_.rgnType) $($_.rgnBox -join ',')" }) -join ' | '
    Write-Host "STEP $name -> $file :: $brief"
}

function Burst([string]$name, [int]$count, [int]$intervalMs) {
    $frames = New-Object System.Collections.ArrayList
    $sw = [Diagnostics.Stopwatch]::StartNew()
    for ($i = 0; $i -lt $count; $i++) {
        $target = $i * $intervalMs
        while ($sw.ElapsedMilliseconds -lt $target) { Start-Sleep -Milliseconds 5 }
        $hw = @()
        if ($script:proc -and -not $script:proc.HasExited) {
            $hw = @([Win]::TopLevel($script:proc.Id, $true) | ForEach-Object {
                $d = [Win]::Describe($_); "$($d.hwnd) '$($d.title)' $($d.window -join ',') ex=$($d.exstyle) rgn=$($d.rgnType)" })
        }
        [void]$frames.Add(@{ ms = $sw.ElapsedMilliseconds; bmp = [Win]::Grab(); windows = $hw })
    }
    $out = New-Object System.Collections.ArrayList
    foreach ($f in $frames) {
        $file = '{0}-burst-{1:D4}ms.png' -f $name, $f.ms
        $f.bmp.Save((Join-Path $OutDir $file), [Drawing.Imaging.ImageFormat]::Png); $f.bmp.Dispose()
        [void]$out.Add([ordered]@{ ms = $f.ms; shot = $file; windows = $f.windows })
    }
    [void]$summary.steps.Add([ordered]@{ step = "$name-burst"; frames = $out })
}

function Focus([long]$h) {
    [void][Win]::Activate($h)
    Start-Sleep -Milliseconds 400
    $fg = [Win]::GetForegroundWindow().ToInt64()
    if ($fg -ne $h) { Note ('focus: foreground is 0x{0:X}, wanted 0x{1:X}' -f $fg, $h) }
}

function Click([int]$x, [int]$y) {
    [void][Win]::MoveTo($x, $y); Start-Sleep -Milliseconds 250
    [void][Win]::LeftDown(); Start-Sleep -Milliseconds 80
    [void][Win]::LeftUp()
}

function FindMaxButton([long]$h, [switch]$Fallback) {
    $d = [Win]::Describe($h); $r = $d.window
    $seen = @{}
    for ($y = $r[1] + 4; $y -le $r[1] + 80; $y += 2) {
        for ($x = $r[2] - 2; $x -ge [Math]::Max($r[0], $r[2] - 400); $x -= 2) {
            $hit = [Win]::HitTest($h, $x, $y); $seen[$hit] = 1 + [int]$seen[$hit]
            if ($hit -eq 9) {
                if ([Win]::HitTest($h, $x - 8, $y + 8) -eq 9) { return @(($x - 8), ($y + 8)) }
                return @($x, $y)
            }
        }
    }
    Note ("no HTMAXBUTTON on {0}; hit codes seen: {1}" -f $d.hwnd, (($seen.GetEnumerator() | ForEach-Object { "$($_.Key)x$($_.Value)" }) -join ' '))
    $row = for ($x = $r[2] - 120; $x -le $r[2] - 1; $x += 4) { "$($x - $r[2]):$([Win]::HitTest($h, $x, $r[1] + 32))" }
    Note ("hit codes along y=top+32 (x relative to right edge): {0}" -f ($row -join ' '))
    if ($Fallback) {
        $cx = $d.clientOrigin[0] + $d.client[2] - 59; $cy = $d.clientOrigin[1] + 32
        Note "falling back to the drawn maximize button at client right-59, top+32 = $cx,$cy (hit $([Win]::HitTest($h, $cx, $cy)))"
        return @($cx, $cy)
    }
    return $null
}

function MaximizeTest([long]$h, [string]$prefix) {
    Focus $h
    Step "$prefix-before-max"
    $p = FindMaxButton $h -Fallback
    if (-not $p) { return }
    Note "$prefix maximize button at $($p -join ',')"
    Click $p[0] $p[1]
    Burst "$prefix-max" 6 150
    Start-Sleep -Milliseconds 700
    Step "$prefix-maximized"
    $p = FindMaxButton $h -Fallback
    if (-not $p) { return }
    Note "$prefix restore button at $($p -join ',')"
    Click $p[0] $p[1]
    Start-Sleep -Milliseconds 1500
    Step "$prefix-restored"
}

function FindCorner([long]$h) {
    $r = ([Win]::Describe($h)).window
    $trace = @()
    for ($i = 1; $i -le 16; $i++) {
        $x = $r[2] - $i; $y = $r[3] - $i
        $hit = [Win]::HitTest($h, $x, $y); $root = [Win]::RootAt($x, $y)
        $trace += ('{0}:{1}/{2}' -f $i, $hit, $(if ($root -eq $h) { 'own' } else { 'other' }))
        if ($hit -eq 17 -and $root -eq $h) { Note "corner probe (inset:hit/window under cursor): $($trace -join ' ')"; return @($x, $y, $i) }
    }
    Note "bottom-right resize grip unreachable on 0x$('{0:X}' -f $h): probe (inset:hit/window under cursor) $($trace -join ' ')"
    return $null
}

function Drag([long]$h, [string]$name, [int]$dir, [int]$steps = 10) {
    $c = FindCorner $h
    if (-not $c) { return }
    Note "$name corner at $($c[0]),$($c[1]) (inset $($c[2])), step $dir px"
    [void][Win]::MoveTo($c[0], $c[1]); Start-Sleep -Milliseconds 250
    [void][Win]::LeftDown(); Start-Sleep -Milliseconds 200
    for ($i = 1; $i -le $steps; $i++) {
        [void][Win]::MoveTo($c[0] + $dir * $i, $c[1] + $dir * $i); Start-Sleep -Milliseconds 100
        if ($i -eq 5) { Step "$name-mid-drag" }
    }
    Start-Sleep -Milliseconds 400
    Step "$name-drag-held"
    [void][Win]::LeftUp()
    Start-Sleep -Milliseconds 300
    Step "$name-released"
    Start-Sleep -Milliseconds 1500
    Step "$name-settled"
}

function ResizeTest([long]$h, [string]$prefix) {
    Focus $h
    $d = [Win]::Describe($h)
    $roomX = $d.work[2] - $d.window[2]; $roomY = $d.work[3] - $d.window[3]
    $dir = if ($roomX -ge 200 -and $roomY -ge 200) { 20 } else { -20 }
    Note "$prefix resize: room $roomX x $roomY, first drag $(if ($dir -gt 0) {'grows'} else {'shrinks'})"
    Drag $h "$prefix-resize1" $dir
    Drag $h "$prefix-resize2" (-$dir)
}

function LibraryTiles([long]$h) {
    Add-Type -AssemblyName UIAutomationClient, UIAutomationTypes
    $root = [Windows.Automation.AutomationElement]::FromHandle([IntPtr]$h)
    $all = $root.FindAll([Windows.Automation.TreeScope]::Descendants, [Windows.Automation.Condition]::TrueCondition)
    $tiles = @()
    foreach ($e in $all) {
        $c = $e.Current
        if ([string]::IsNullOrEmpty($c.Name) -or $c.ControlType -ne [Windows.Automation.ControlType]::ListItem) { continue }
        foreach ($g in $script:fixtureGames) {
            if ($c.Name -like "*$($g.title)*" -or $c.Name -like "*$($g.file)*") {
                $r = $c.BoundingRectangle
                $tiles += [pscustomobject]@{ title = $g.title; id = $g.id; name = $c.Name; type = $c.ControlType.ProgrammaticName
                    offscreen = $c.IsOffscreen; x = [int]$r.X; y = [int]$r.Y; w = [int]$r.Width; h = [int]$r.Height }
            }
        }
    }
    return $tiles
}

function WaitArt([string[]]$paths, [int]$count, [int]$seconds) {
    $sw = [Diagnostics.Stopwatch]::StartNew()
    do {
        $have = @($paths | Where-Object { Test-Path $_ }).Count
        if ($have -ge $count) { break }
        Start-Sleep -Milliseconds 500
    } while ($sw.Elapsed.TotalSeconds -lt $seconds)
    return @{ have = $have; ms = $sw.ElapsedMilliseconds }
}

function ArtRun([long]$h) {
    $art = Join-Path $user 'artwork'
    $hero = Join-Path $art 'hero'
    Focus $h
    Start-Sleep -Seconds 3
    Step 'library'
    $tiles = @(LibraryTiles $h)
    $summary.tiles = $tiles
    Note "library tiles found through UI Automation: $(($tiles | ForEach-Object { "'$($_.title)' $($_.type) $($_.x),$($_.y) $($_.w)x$($_.h)$(if ($_.offscreen) {' offscreen'})" }) -join '; ')"
    $missing = @($script:fixtureGames | Where-Object { $t = $_.title; -not ($tiles | Where-Object { $_.title -eq $t }) } | ForEach-Object { $_.title })
    if ($missing.Count) { Note "fixture games without a tile: $($missing -join ', ')" }

    $square = @($script:fixtureGames | Where-Object { -not $_.icon } | ForEach-Object { Join-Path $art "$($_.id).png" })
    $w = WaitArt $square $square.Count 60
    Note "square art: $($w.have) of $($square.Count) icon-less games after $($w.ms) ms"
    Step 'library-art'

    foreach ($title in 'Super Mario Odyssey', 'Hollow Knight', 'Donkey Kong Bananza') {
        $g = $script:fixtureGames | Where-Object { $_.title -eq $title }
        $t = @(LibraryTiles $h | Where-Object { $_.title -eq $title -and -not $_.offscreen -and $_.w -gt 0 -and $_.h -gt 0 }) | Select-Object -First 1
        $slug = $g.file
        if (-not $t) { Note "no visible tile for '$title'"; continue }
        # Top left of the tile: the play button sits at its bottom right.
        Focus $h
        Click ([int]($t.x + $t.w * 0.3)) ([int]($t.y + $t.h * 0.3))
        Start-Sleep -Milliseconds 300
        # Off the window, so the hovered tile's name and play button do not cover its art.
        [void][Win]::MoveTo([Win]::GetSystemMetrics(0) - 5, [Win]::GetSystemMetrics(1) / 2)
        $w = WaitArt @(Join-Path $hero "$($g.id).jpg") 1 20
        Start-Sleep -Milliseconds 1500
        Note "selected '$title' ($($g.id)): hero art $(if ($w.have) { "arrived after $($w.ms) ms" } else { 'missing after 20 s' })"
        Step "selected-$slug"
    }
    Start-Sleep -Seconds 2
    Step 'library-end'
}

function FindNamed([long]$h, [string]$name) {
    Add-Type -AssemblyName UIAutomationClient, UIAutomationTypes
    $root = [Windows.Automation.AutomationElement]::FromHandle([IntPtr]$h)
    $cond = New-Object Windows.Automation.PropertyCondition([Windows.Automation.AutomationElement]::NameProperty, $name)
    $e = $root.FindFirst([Windows.Automation.TreeScope]::Descendants, $cond)
    if (-not $e) { return $null }
    $r = $e.Current.BoundingRectangle
    return [pscustomobject]@{ x = [int]$r.X; y = [int]$r.Y; w = [int]$r.Width; h = [int]$r.Height; type = $e.Current.ControlType.ProgrammaticName }
}

# The banner's resize grip: a 10 px strip on its bottom edge, named for accessibility.
function BannerGrip([long]$h) {
    $g = FindNamed $h 'Resize banner'
    if ($g -and $g.w -gt 0) { return @(($g.x + [int]($g.w / 2)), ($g.y + [int]($g.h / 2)), 'uia') }
    # Fallback: the library header starts right under the banner; its Artwork size button sits 7 px down.
    $a = FindNamed $h 'Artwork size'
    if ($a) { return @(($a.x - 200), ($a.y - 7 - 5), 'artwork-size') }
    return $null
}

function BannerDrag([long]$h, [string]$name, [int]$dy) {
    $g = BannerGrip $h
    if (-not $g) { Note "${name}: banner grip not found"; return }
    Note "${name}: grip at $($g[0]),$($g[1]) (found by $($g[2])), dragging $dy px"
    [void][Win]::MoveTo($g[0], $g[1]); Start-Sleep -Milliseconds 300
    [void][Win]::LeftDown(); Start-Sleep -Milliseconds 150
    $steps = 12
    for ($i = 1; $i -le $steps; $i++) { [void][Win]::MoveTo($g[0], $g[1] + [int]($dy * $i / $steps)); Start-Sleep -Milliseconds 60 }
    Start-Sleep -Milliseconds 300
    [void][Win]::LeftUp(); Start-Sleep -Milliseconds 300
    [void][Win]::MoveTo([Win]::GetSystemMetrics(0) - 5, [Win]::GetSystemMetrics(1) / 2)
    Start-Sleep -Milliseconds 1200
    $after = BannerGrip $h
    if ($after) { Note "${name}: grip now at y=$($after[1])" }
    Step $name
}

function GridWalk([long]$h, [string]$prefix) {
    $t = @(LibraryTiles $h | Where-Object { -not $_.offscreen -and $_.w -gt 0 -and $_.h -gt 0 } | Sort-Object y, x) | Select-Object -First 1
    if (-not $t) { Note "${prefix}: no visible tile"; return }
    Focus $h
    Click ([int]($t.x + $t.w * 0.3)) ([int]($t.y + $t.h * 0.3))
    [void][Win]::MoveTo([Win]::GetSystemMetrics(0) - 5, [Win]::GetSystemMetrics(1) / 2)
    for ($i = 1; $i -le 3; $i++) {
        [void][Win]::Keys([uint16[]]@(0x28)); Start-Sleep -Milliseconds 900
    }
    Step "$prefix-down3"
    for ($i = 1; $i -le 3; $i++) {
        [void][Win]::Keys([uint16[]]@(0x26)); Start-Sleep -Milliseconds 900
    }
    Step "$prefix-up3"
}

function BannerRun([long]$h) {
    Focus $h
    $p = FindMaxButton $h -Fallback
    if ($p) { Click $p[0] $p[1]; Start-Sleep -Seconds 2 }
    [void][Win]::MoveTo([Win]::GetSystemMetrics(0) - 5, [Win]::GetSystemMetrics(1) / 2)
    Start-Sleep -Seconds 3
    Step 'banner-default'
    try { GridWalk $h 'banner-default' } catch { Note "default grid walk failed: $_" }
    BannerDrag $h 'banner-minimum' -400
    try { GridWalk $h 'banner-minimum' } catch { Note "minimum grid walk failed: $_" }
    BannerDrag $h 'banner-maximum' 600
    try { GridWalk $h 'banner-maximum' } catch { Note "maximum grid walk failed: $_" }
    $g = BannerGrip $h
    if ($g) {
        [void][Win]::MoveTo($g[0], $g[1]); Start-Sleep -Milliseconds 300
        [void][Win]::LeftDown(); Start-Sleep -Milliseconds 40; [void][Win]::LeftUp(); Start-Sleep -Milliseconds 60
        [void][Win]::LeftDown(); Start-Sleep -Milliseconds 40; [void][Win]::LeftUp()
        [void][Win]::MoveTo([Win]::GetSystemMetrics(0) - 5, [Win]::GetSystemMetrics(1) / 2)
        Start-Sleep -Milliseconds 1200
        Note "double-click reset: grip now at y=$((BannerGrip $h)[1])"
        Step 'banner-reset'
    }
    BannerDrag $h 'banner-saved' -100
}

# Environment
$cv = Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion'
$summary.os = "$($cv.ProductName) build $($cv.CurrentBuild).$($cv.UBR)"
Note "OS: $($summary.os); session $([Diagnostics.Process]::GetCurrentProcess().SessionId); VK_ICD_FILENAMES=$env:VK_ICD_FILENAMES"
$before = "$([Win]::GetSystemMetrics(0))x$([Win]::GetSystemMetrics(1))"
foreach ($res in @(@(1920, 1080), @(1600, 900), @(1280, 1024))) {
    try { Set-DisplayResolution -Width $res[0] -Height $res[1] -Force -ErrorAction Stop; Note "Set-DisplayResolution $($res -join 'x') ok" }
    catch { Note "Set-DisplayResolution $($res -join 'x'): $($_.Exception.Message)"; Note "ChangeDisplaySettings $($res -join 'x'): $([Win]::SetResolution($res[0], $res[1]))" }
    Start-Sleep -Seconds 2
    if ([Win]::GetSystemMetrics(0) -eq $res[0]) { break }
}
$summary.screen = "$([Win]::GetSystemMetrics(0))x$([Win]::GetSystemMetrics(1))"
Note "screen $before -> $($summary.screen)"
Note "SPI_GETDRAGFULLWINDOWS before: $([Win]::DragFullWindows()); set on: $([Win]::SetDragFullWindows($true)); now: $([Win]::DragFullWindows())"
$comp = $false; [void][Win]::DwmIsCompositionEnabled([ref]$comp); Note "DWM composition: $comp"

# App
$exe = Get-ChildItem -Recurse -Filter lichii.exe $AppDir | Select-Object -First 1
if (-not $exe) { throw "lichii.exe not found under $AppDir" }
$user = Join-Path $exe.DirectoryName 'user'
New-Item -ItemType Directory -Force $user | Out-Null
Note "exe $($exe.FullName); portable user dir $user"
if ($Mode -in 'art', 'banner') {
    $fixture = Join-Path $(if ($env:RUNNER_TEMP) { $env:RUNNER_TEMP } else { $env:TEMP }) 'lichii-fixture'
    $script:fixtureGames = @(& python (Join-Path $PSScriptRoot 'make_fixture.py') $fixture $(if ($Mode -eq 'banner') { 41 } else { 0 }) | ForEach-Object {
        $f = $_ -split "\t"
        [pscustomobject]@{ file = [IO.Path]::GetFileNameWithoutExtension($f[0]); id = $f[1]; icon = $f[2] -eq 'icon'; title = $f[3] } })
    if ($LASTEXITCODE -ne 0 -or -not $script:fixtureGames.Count) { throw 'make_fixture.py failed' }
    $summary.fixture = $script:fixtureGames
    New-Item -ItemType Directory -Force (Join-Path $user 'config') | Out-Null
    $ini = '[UI]', 'Paths\gamedirs\size=1', "Paths\gamedirs\1\path=$($fixture -replace '\\', '/')", 'Paths\gamedirs\1\deep_scan=false', 'Paths\gamedirs\1\expanded=true'
    Set-Content -Encoding ASCII (Join-Path $user 'config\qt-config.ini') $ini
    Note "fixture $fixture with $($script:fixtureGames.Count) games added as the only game folder"
}
[void](Shot 'desktop-before-launch')

if ($env:HARNESS_QTLOG -eq '1') {
    $env:QT_LOGGING_RULES = 'qt.qpa.window.debug=true;qt.qpa.events.debug=false'
    $env:QT_FORCE_STDERR_LOGGING = '1'
    $env:QT_MESSAGE_PATTERN = '%{time process} %{category}: %{message}'
    Note "Qt window logging on; harness t0 offset at launch $($script:t0.ElapsedMilliseconds) ms"
    $script:proc = Start-Process -FilePath $exe.FullName -WorkingDirectory $exe.DirectoryName -PassThru -RedirectStandardError (Join-Path $OutDir 'qt-stderr.txt') -RedirectStandardOutput (Join-Path $OutDir 'qt-stdout.txt')
} else {
    $script:proc = Start-Process -FilePath $exe.FullName -WorkingDirectory $exe.DirectoryName -PassThru
}
[void][Win]::AllowSetForegroundWindow($script:proc.Id)
if ($Mode -eq 'window') { Burst 'launch' 30 100 }

$main = $null
for ($i = 0; $i -lt 120 -and -not $main; $i++) {
    if ($script:proc.HasExited) { Note "lichii exited during startup with code $($script:proc.ExitCode)"; break }
    $cands = @([Win]::TopLevel($script:proc.Id, $true) | ForEach-Object { [Win]::Describe($_) } | Where-Object { $_.thickframe -and $_.owner -eq '0x0' })
    if ($cands.Count) { $main = ($cands | Sort-Object { ($_.window[2] - $_.window[0]) * ($_.window[3] - $_.window[1]) } -Descending | Select-Object -First 1) }
    else { Start-Sleep -Milliseconds 500 }
}
Start-Sleep -Seconds 3
Step 'launch-steady'

try {
    if (-not $main) { throw 'no main window' }
    $mainH = [Convert]::ToInt64($main.hwnd.Substring(2), 16)
    Note "main window $($main.hwnd) '$($main.title)'"
    $summary.main = $main.hwnd
    if ($Mode -eq 'art') { ArtRun $mainH; return }
    if ($Mode -eq 'banner') { BannerRun $mainH; return }

    try { MaximizeTest $mainH 'main' } catch { Note "main maximize test failed: $_" }
    try { ResizeTest $mainH 'main' } catch { Note "main resize test failed: $_" }

    $existing = @([Win]::TopLevel($script:proc.Id, $true))
    Focus $mainH
    [void][Win]::Keys([uint16[]]@(0x11, 0xBC))
    $settingsH = $null
    for ($i = 0; $i -lt 40 -and -not $settingsH; $i++) {
        Start-Sleep -Milliseconds 250
        $new = @([Win]::TopLevel($script:proc.Id, $true) | Where-Object { $existing -notcontains $_ } | ForEach-Object { [Win]::Describe($_) } |
            Sort-Object { ($_.window[2] - $_.window[0]) * ($_.window[3] - $_.window[1]) } -Descending)
        if ($new.Count -and (($new[0].window[2] - $new[0].window[0]) -gt 300)) { $settingsH = [Convert]::ToInt64($new[0].hwnd.Substring(2), 16) }
    }
    if ($settingsH) {
        Burst 'settings-open' 10 100
        Start-Sleep -Seconds 2
        Note "settings window 0x$('{0:X}' -f $settingsH)"
        $summary.settings = '0x{0:X}' -f $settingsH
        Step 'settings-open'
        try { ResizeTest $settingsH 'settings-fresh' } catch { Note "settings fresh resize test failed: $_" }
        try {
            Focus $settingsH
            $d = [Win]::Describe($settingsH)
            $n = [Math]::Floor(([Math]::Min($d.work[2] - $d.window[2], $d.work[3] - $d.window[3]) - 10) / 20)
            if ($n -ge 2) {
                Note "settings grow test: $n steps of 20 px past the opening size"
                Drag $settingsH 'settings-grow' 20 ([Math]::Min($n, 6))
                Drag $settingsH 'settings-ungrow' -20 ([Math]::Min($n, 6))
            } else { Note 'settings grow test skipped: no room' }
        } catch { Note "settings grow test failed: $_" }
        try { MaximizeTest $settingsH 'settings' } catch { Note "settings maximize test failed: $_" }
        try { ResizeTest $settingsH 'settings' } catch { Note "settings resize test failed: $_" }
        Focus $settingsH
        [void][Win]::Keys([uint16[]]@(0x1B))
        Start-Sleep -Milliseconds 1500
        if ([Win]::IsWindowVisible([IntPtr]$settingsH)) {
            Note 'settings still visible after Escape; sending WM_CLOSE'
            [void][Win]::PostMessage([IntPtr]$settingsH, 0x10, [IntPtr]::Zero, [IntPtr]::Zero)
            Start-Sleep -Milliseconds 1500
        }
        Step 'settings-closed'
    } else {
        Note 'Settings window did not appear after Ctrl+,'
        Step 'settings-missing'
    }
} catch { Note "harness error: $_" }
finally {
    if (-not $script:proc.HasExited) {
        if ($mainH) { [void][Win]::PostMessage([IntPtr]$mainH, 0x10, [IntPtr]::Zero, [IntPtr]::Zero) }
        if (-not $script:proc.WaitForExit(30000)) { Note 'lichii did not exit after WM_CLOSE; killing'; Step 'close-timeout'; $script:proc.Kill() }
    }
    Note "lichii exit code $($script:proc.ExitCode)"
    if ($Mode -eq 'banner') {
        $saved = Select-String -Path (Join-Path $user 'config\qt-config.ini') -Pattern 'banner_height' -ErrorAction SilentlyContinue
        Note "saved banner height: $(if ($saved) { ($saved | ForEach-Object { $_.Line }) -join '; ' } else { 'none' })"
    }
    foreach ($sub in 'log', 'config', 'artwork') {
        $src = Join-Path $user $sub
        if (Test-Path $src) { Copy-Item -Recurse -Force $src (Join-Path $OutDir "user-$sub") }
    }
    if ($Mode -eq 'art') {
        $art = Join-Path $user 'artwork'
        $listing = if (Test-Path $art) { Get-ChildItem -Recurse -File $art | ForEach-Object { '{0,10} {1}' -f $_.Length, $_.FullName.Substring($art.Length + 1) } } else { '(no artwork folder)' }
        Set-Content -Encoding UTF8 (Join-Path $OutDir 'artwork-listing.txt') $listing
        $log = Join-Path $user 'log\eden_log.txt'
        if (Test-Path $log) { Select-String -Path $log -Pattern 'SteamGridDB' | ForEach-Object { $_.Line } | Set-Content -Encoding UTF8 (Join-Path $OutDir 'steamgriddb-log.txt') }
    }
    $summary | ConvertTo-Json -Depth 12 | Set-Content -Encoding UTF8 (Join-Path $OutDir 'summary.json')
}
