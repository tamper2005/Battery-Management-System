param(
    [ValidateSet('kill', 'monitor', 'bridge', 'status')]
    [string]$Mode = 'status',
    [int]$Baud = 115200,
    [string]$Port = ''
)

$ErrorActionPreference = 'Stop'

function Get-WorkspaceRoot {
    return (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
}

function Get-BmsPort {
    param([string]$PreferredPort)

    if ($PreferredPort) {
        return $PreferredPort.ToUpper()
    }

    $pnp = Get-CimInstance Win32_PnPEntity -ErrorAction SilentlyContinue |
        Where-Object { $_.Name -match '\(COM\d+\)' }

    $priority = @(
        'teensy',
        'usb serial',
        'serial'
    )

    foreach ($needle in $priority) {
        $match = $pnp | Where-Object { ($_.Name -as [string]).ToLower().Contains($needle) } | Select-Object -First 1
        if ($match -and $match.Name -match '\((COM\d+)\)') {
            return $Matches[1].ToUpper()
        }
    }

    $fallback = [System.IO.Ports.SerialPort]::GetPortNames() | Sort-Object | Select-Object -First 1
    if ($fallback) {
        return $fallback.ToUpper()
    }

    throw 'No COM port detected. Connect Teensy or pass -Port COMx.'
}

function Get-Lockers {
    return Get-CimInstance Win32_Process -ErrorAction SilentlyContinue |
        Where-Object {
            $cmd = ($_.CommandLine -as [string])
            if (-not $cmd) { return $false }

            # Match monitor and bridge by script/tool name, not only full command shape.
            ($cmd -match 'platformio\.exe' -and $cmd -match 'device monitor') -or
            ($cmd -match 'serial_bridge\.py')
        }
}

function Stop-Lockers {
    $lockers = Get-Lockers
    if (-not $lockers) {
        Write-Host '[serial] No serial lockers found.'
        return
    }

    foreach ($p in $lockers) {
        try {
            Stop-Process -Id $p.ProcessId -Force -ErrorAction Stop
            Write-Host ("[serial] Stopped PID {0} ({1})" -f $p.ProcessId, $p.Name)
        } catch {
            Write-Warning ("[serial] Failed to stop PID {0}: {1}" -f $p.ProcessId, $_.Exception.Message)
        }
    }
}

function Show-Status {
    $port = $null
    try {
        $port = Get-BmsPort -PreferredPort $Port
        Write-Host "[serial] Active target port: $port"
    } catch {
        Write-Warning $_.Exception.Message
    }

    $lockers = Get-Lockers
    if (-not $lockers) {
        Write-Host '[serial] No locker processes currently running.'
        return
    }

    Write-Host '[serial] Locker processes:'
    $lockers | Select-Object ProcessId, Name, CommandLine | Format-Table -AutoSize
}

$workspace = Get-WorkspaceRoot
$platformio = 'C:\Users\krita\.platformio\penv\Scripts\platformio.exe'
$pythonExe = Join-Path $workspace '.venv\Scripts\python.exe'

switch ($Mode) {
    'status' {
        Show-Status
    }
    'kill' {
        Stop-Lockers
        Show-Status
    }
    'monitor' {
        Stop-Lockers
        $targetPort = Get-BmsPort -PreferredPort $Port
        Write-Host "[serial] Starting monitor on $targetPort @ $Baud"
        Set-Location $workspace
        & $platformio device monitor --environment teensy41 --port $targetPort --baud $Baud
    }
    'bridge' {
        Stop-Lockers
        $targetPort = Get-BmsPort -PreferredPort $Port
        Write-Host "[serial] Starting bridge on $targetPort @ $Baud"
        Set-Location $workspace
        & $pythonExe gui/serial_bridge.py --serial-port $targetPort --baud $Baud --host 127.0.0.1 --ws-port 8765
    }
}
