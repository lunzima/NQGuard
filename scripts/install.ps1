[CmdletBinding()]
param(
    [switch]$Uninstall,
    [switch]$EnableLog
)

$ErrorActionPreference = 'Stop'
$ServiceName = 'NQGuard'
$InstallDir = 'C:\ProgramData\NQGuard'
$RunKey = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run'
$RunValue = 'NQGuardAgent'
$Root = Split-Path -Parent $PSScriptRoot
$SourceDir = Join-Path $Root 'build'
$ExePath = Join-Path $InstallDir 'NQGuard.exe'
$AgentPath = Join-Path $InstallDir 'NQGuardAgent.exe'
$NaviPath = Join-Path $InstallDir 'navi33adj.exe'
$InstallMarker = Join-Path $InstallDir 'install.marker'
$InstallMarkerText = 'NQGuard install root'
$WinRingService = 'NQGuardWinRing0'
$WinRingSys = Join-Path $InstallDir 'WinRing0x64.sys'
$WinRingMarker = Join-Path $InstallDir 'winring0-owned'

function Assert-TrustedInstallDir {
    if (-not (Test-Path -LiteralPath $InstallDir -PathType Container)) {
        throw "Install directory not found: $InstallDir"
    }
    $dir = Get-Item -LiteralPath $InstallDir -Force
    if (($dir.Attributes -band [IO.FileAttributes]::ReparsePoint) -ne 0) {
        throw "Refusing uninstall through reparse point: $InstallDir"
    }
    $ownerSid = (Get-Acl -LiteralPath $InstallDir).GetOwner([Security.Principal.SecurityIdentifier]).Value
    if ($ownerSid -notin @('S-1-5-32-544', 'S-1-5-18')) {
        throw "Refusing uninstall: unexpected owner $ownerSid for $InstallDir"
    }
    if (-not (Test-Path -LiteralPath $InstallMarker -PathType Leaf)) {
        throw "Refusing uninstall: installation marker is missing; install the current version before uninstalling"
    }
    $marker = Get-Item -LiteralPath $InstallMarker -Force
    if (($marker.Attributes -band [IO.FileAttributes]::ReparsePoint) -ne 0 -or
        [IO.File]::ReadAllText($InstallMarker) -ne $InstallMarkerText) {
        throw "Refusing uninstall: invalid installation marker at $InstallMarker"
    }
    foreach ($exe in @($ExePath, $AgentPath, $NaviPath)) {
        if (Test-Path -LiteralPath $exe) {
            $item = Get-Item -LiteralPath $exe -Force
            if ($item.PSIsContainer -or (($item.Attributes -band [IO.FileAttributes]::ReparsePoint) -ne 0)) {
                throw "Refusing uninstall through invalid executable path: $exe"
            }
        }
    }
}

function Stop-NqAgent {
    $wanted = [IO.Path]::GetFullPath($AgentPath)
    Get-CimInstance Win32_Process -Filter "Name = 'NQGuardAgent.exe'" -ErrorAction SilentlyContinue | ForEach-Object {
        $path = $_.ExecutablePath
        if ($path -and [string]::Equals([IO.Path]::GetFullPath($path), $wanted, [StringComparison]::OrdinalIgnoreCase)) {
            Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue
        }
    }
    Start-Sleep -Milliseconds 200
}

function Stop-NqService {
    $svc = Get-Service -Name $ServiceName -ErrorAction SilentlyContinue
    if (-not $svc) { return }
    if ($svc.Status -ne 'Stopped') {
        Stop-Service -Name $ServiceName -Force
        $svc.WaitForStatus('Stopped', [TimeSpan]::FromSeconds(120))
    }
}

function Get-WinRingService {
    $svc = Get-Service -Name $WinRingService -ErrorAction SilentlyContinue
    if (-not $svc) { return $null }
    $reg = Get-ItemProperty -LiteralPath "HKLM:\SYSTEM\CurrentControlSet\Services\$WinRingService" -ErrorAction Stop
    [pscustomobject]@{ Name = $WinRingService; State = $svc.Status; PathName = $reg.ImagePath }
}

function Assert-WinRingImage {
    param($Service)
    $path = $Service.PathName
    if (-not $path) { throw "Cannot determine the image path of $WinRingService" }
    $normalized = $path.Trim().Trim('"')
    if ($normalized.StartsWith('\??\')) { $normalized = $normalized.Substring(4) }
    $normalized = [IO.Path]::GetFullPath($normalized)
    $expected = [IO.Path]::GetFullPath($WinRingSys)
    if (-not [string]::Equals($normalized, $expected, [StringComparison]::OrdinalIgnoreCase)) {
        throw "Service $WinRingService points elsewhere ($path); refusing to modify it"
    }
}

function Stop-WinRingService {
    $svc = Get-WinRingService
    if (-not $svc) { return }
    Assert-WinRingImage $svc
    if ($svc.State -ne 'Stopped') {
        Stop-Service -Name $WinRingService -Force
        (Get-Service -Name $WinRingService).WaitForStatus('Stopped', [TimeSpan]::FromSeconds(10))
    }
}

function Ensure-WinRingService {
    $svc = Get-WinRingService
    if ($svc) {
        Assert-WinRingImage $svc
    } else {
        & sc.exe create $WinRingService type= kernel start= demand error= normal binPath= $WinRingSys | Out-Null
        if ($LASTEXITCODE -ne 0) { throw "sc.exe create failed for $WinRingService (exit $LASTEXITCODE)" }
        [IO.File]::WriteAllText($WinRingMarker, $WinRingSys, [Text.UTF8Encoding]::new($false))
    }
}

function Remove-WinRingService {
    $svc = Get-WinRingService
    if (-not $svc) { return }
    if (-not (Test-Path -LiteralPath $WinRingMarker -PathType Leaf) -or
        [IO.File]::ReadAllText($WinRingMarker) -ne $WinRingSys) {
        Write-Host "WinRing0 driver service is not owned by this installation; left installed."
        return
    }
    Assert-WinRingImage $svc
    Stop-WinRingService
    & sc.exe delete $WinRingService | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "sc.exe delete failed for $WinRingService (exit $LASTEXITCODE)" }
    Remove-Item -LiteralPath $WinRingMarker -Force
}

if ($Uninstall) {
    Assert-TrustedInstallDir
    Stop-NqAgent
    Stop-NqService
    if (Test-Path -LiteralPath $ExePath) {
        & $ExePath --restore | Out-Host
        if ($LASTEXITCODE -ne 0) { throw "GPU restore failed (exit $LASTEXITCODE); keeping installed files" }
    }
    $svc = Get-Service -Name $ServiceName -ErrorAction SilentlyContinue
    if ($svc) {
        & sc.exe delete $ServiceName | Out-Null
        if ($LASTEXITCODE -ne 0) { throw "sc.exe delete failed (exit $LASTEXITCODE); refusing to remove files" }
    }
    Start-Sleep -Milliseconds 300
    if (Test-Path -LiteralPath $NaviPath) {
        & $NaviPath --uninstall-driver | Out-Host
        if ($LASTEXITCODE -ne 0) { throw "driver removal failed (exit $LASTEXITCODE); keeping installed files" }
    }
    Remove-WinRingService
    Remove-ItemProperty -Path $RunKey -Name $RunValue -ErrorAction SilentlyContinue
    $files = @(
        'NQGuard.exe', 'NQGuardAgent.exe', 'navi33adj.exe', 'inpoutx64.dll',
        'WinRing0x64.sys'
    )
    foreach ($f in $files) {
        $p = Join-Path $InstallDir $f
        if (Test-Path -LiteralPath $p) { Remove-Item -LiteralPath $p -Force }
    }
    if (Test-Path -LiteralPath (Join-Path $InstallDir 'assets')) {
        Remove-Item -LiteralPath (Join-Path $InstallDir 'assets') -Recurse -Force
    }
    if (Test-Path -LiteralPath $InstallMarker) { Remove-Item -LiteralPath $InstallMarker -Force }
    Write-Host 'NQGuard uninstalled. Configuration and log were kept in C:\ProgramData\NQGuard.'
    exit 0
}

foreach ($need in @('NQGuard.exe', 'NQGuardAgent.exe', 'navi33adj.exe', 'inpoutx64.dll', 'WinRing0x64.sys', 'assets\icons\quiet.png', 'assets\icons\balanced.png', 'assets\icons\performance.png', 'assets\icons\guard.png', 'assets\lang\en.ini', 'assets\lang\zh-CN.ini')) {
    $p = Join-Path $SourceDir $need
    if (-not (Test-Path -LiteralPath $p)) {
        throw "Build artifact missing: $p. Run mingw32-make all in the project root first."
    }
}

Stop-NqAgent
Stop-NqService
Stop-WinRingService
& sc.exe delete $ServiceName | Out-Null
Start-Sleep -Milliseconds 300

$protectedPaths = @($InstallDir, (Join-Path $InstallDir 'assets'), (Join-Path $InstallDir 'assets\icons'), (Join-Path $InstallDir 'assets\lang'))
foreach ($p in $protectedPaths) {
    if (Test-Path -LiteralPath $p) {
        $item = Get-Item -LiteralPath $p -Force
        if (-not $item.PSIsContainer -or (($item.Attributes -band [IO.FileAttributes]::ReparsePoint) -ne 0)) {
            throw "Refusing to install through reparse point or non-directory: $p"
        }
    }
}
if (Test-Path -LiteralPath $InstallDir) {
    Get-ChildItem -LiteralPath $InstallDir -Recurse -Force | ForEach-Object {
        if (($_.Attributes -band [IO.FileAttributes]::ReparsePoint) -ne 0) {
            throw "Refusing to install over reparse point: $($_.FullName)"
        }
    }
}
if (Test-Path -LiteralPath $InstallDir) {
    & takeown.exe /F $InstallDir /R /D Y | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "takeown failed for $InstallDir (exit $LASTEXITCODE); refusing to install" }
    & icacls.exe $InstallDir /reset /T /C /Q | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "icacls reset failed for $InstallDir (exit $LASTEXITCODE); refusing to install" }
}
New-Item -ItemType Directory -Path $InstallDir -Force | Out-Null
New-Item -ItemType Directory -Path (Join-Path $InstallDir 'assets\icons') -Force | Out-Null
New-Item -ItemType Directory -Path (Join-Path $InstallDir 'assets\lang') -Force | Out-Null
& icacls.exe $InstallDir /inheritance:r /grant:r '*S-1-5-18:(OI)(CI)F' '*S-1-5-32-544:(OI)(CI)F' '*S-1-5-32-545:(OI)(CI)RX' | Out-Null
if ($LASTEXITCODE -ne 0) { throw "icacls grant failed for $InstallDir (exit $LASTEXITCODE); refusing to install" }
& icacls.exe $InstallDir /setowner '*S-1-5-32-544' /T /C /Q | Out-Null
if ($LASTEXITCODE -ne 0) { throw "icacls setowner failed for $InstallDir (exit $LASTEXITCODE); refusing to install" }

Copy-Item -LiteralPath (Join-Path $SourceDir 'NQGuard.exe') -Destination $ExePath -Force
Copy-Item -LiteralPath (Join-Path $SourceDir 'NQGuardAgent.exe') -Destination $AgentPath -Force
Copy-Item -LiteralPath (Join-Path $SourceDir 'navi33adj.exe') -Destination $NaviPath -Force
foreach ($f in @('inpoutx64.dll', 'WinRing0x64.sys')) {
    Copy-Item -LiteralPath (Join-Path $SourceDir $f) -Destination (Join-Path $InstallDir $f) -Force
}
Ensure-WinRingService
Copy-Item -Path (Join-Path $SourceDir 'assets\icons\*.png') -Destination (Join-Path $InstallDir 'assets\icons') -Force
Copy-Item -Path (Join-Path $SourceDir 'assets\lang\*.ini') -Destination (Join-Path $InstallDir 'assets\lang') -Force
[IO.File]::WriteAllText($InstallMarker, $InstallMarkerText, [Text.UTF8Encoding]::new($false))

$IniPath = Join-Path $InstallDir 'NQGuard.ini'
if (-not (Test-Path -LiteralPath $IniPath)) {
    $defaultIni = @'
[guard]
start_mode=2
gfx_min_mhz=auto

[mode1]
name=QUIET
gfx_max_mhz=1720
ppt_limit_mw=70000

[mode2]
name=BALANCED
gfx_max_mhz=1940
ppt_limit_mw=80000

[mode3]
name=PERFORMANCE
gfx_max_mhz=2200
ppt_limit_mw=100000

[log]
enabled=0

[ui]
language=auto
name=amd
hotkey=Alt+Shift+Q

'@
    [IO.File]::WriteAllText($IniPath, $defaultIni, [Text.ASCIIEncoding]::new())
}
if ($EnableLog) {
    $bytes = [IO.File]::ReadAllBytes($IniPath)
    if ($bytes.Length -ge 2 -and $bytes[0] -eq 0xFF -and $bytes[1] -eq 0xFE) {
        $enc = [Text.UnicodeEncoding]::new($false, $true)
    } elseif ($bytes.Length -ge 3 -and $bytes[0] -eq 0xEF -and $bytes[1] -eq 0xBB -and $bytes[2] -eq 0xBF) {
        $enc = [Text.UTF8Encoding]::new($true)
    } else {
        $enc = [Text.UTF8Encoding]::new($false)
    }
    $text = [IO.File]::ReadAllText($IniPath, $enc)
    $newline = if ($text.Contains("`r`n")) { "`r`n" } elseif ($text.Contains("`n")) { "`n" } else { "`r" }
    $lines = $text -split "`r`n|`n|`r"
    $inLog = $false
    $found = $false
    for ($i = 0; $i -lt $lines.Length; $i++) {
        if ($lines[$i] -match '^\s*\[([^\]]+)\]\s*$') {
            $inLog = $matches[1] -ieq 'log'
        } elseif ($inLog -and $lines[$i] -match '^(\s*enabled\s*=\s*)(\d+)(\s*)$') {
            $lines[$i] = $matches[1] + '1' + $matches[3]
            $found = $true
        }
    }
    if (-not $found) { throw "Cannot enable logging: [log] enabled is missing in $IniPath" }
    $tmp = $IniPath + '.tmp'
    [IO.File]::WriteAllText($tmp, ($lines -join $newline), $enc)
    Move-Item -LiteralPath $tmp -Destination $IniPath -Force
}

New-Service -Name $ServiceName -BinaryPathName ('"' + $ExePath + '"') -DisplayName 'NQGuard GPU Guard' -StartupType Automatic -Description 'Guards RX 7600M XT SMU power and GFX clock limits with three switchable modes.' | Out-Null
& sc.exe failure $ServiceName reset= 86400 actions= restart/5000/restart/15000/restart/60000 | Out-Null
Start-Service -Name $ServiceName
(Get-Service -Name $ServiceName).WaitForStatus('Running', [TimeSpan]::FromSeconds(8))

New-Item -Path $RunKey -Force | Out-Null
New-ItemProperty -Path $RunKey -Name $RunValue -Value ('"' + $AgentPath + '"') -PropertyType String -Force | Out-Null

Write-Host 'NQGuard service installed and started.'
Write-Host ('Agent autostart registered: ' + $RunValue)
Write-Host 'Start the OSD agent now, or sign out and back in:'
Write-Host ('  ' + $AgentPath)
Write-Host ('Standalone CLI installed: ' + $NaviPath)
