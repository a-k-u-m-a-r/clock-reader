<#
.SYNOPSIS
  Runs r2clock_sync.py in the background on Windows, started automatically by Task Scheduler.

.DESCRIPTION
  1. Creates a private Python environment in host\.venv and installs pyserial + psutil.
  2. Registers the scheduled task "R2Clock Sync", which runs the sync script with pythonw.exe
     (no console window) and logs to a file.

  Default (-Mode Startup): runs as SYSTEM as soon as Windows boots, before anyone logs in,
  and keeps running across log-offs. Needs admin (you get one UAC prompt).

  -Mode Logon: runs as you when you log in. Use this if you want the dial's volume keys to
  work, since a SYSTEM task has no desktop to send them to.

.EXAMPLE
  .\install_task.ps1                  # start at boot
  .\install_task.ps1 --24h            # any extra args go to r2clock_sync.py
  .\install_task.ps1 -Mode Logon
  .\install_task.ps1 -Uninstall
#>
[CmdletBinding()]
param(
    [ValidateSet("Startup", "Logon")] [string] $Mode = "Startup",
    [switch] $Uninstall,
    [string] $Python,              # base Python to build the venv from (default: newest "py -3")
    [string] $User,                # internal: the user who started the install, kept across UAC
    [switch] $Elevated,            # internal: this is the elevated copy
    [Parameter(ValueFromRemainingArguments = $true)] [string[]] $SyncArgs
)
$ErrorActionPreference = "Stop"

$TaskName = "R2Clock Sync"
$HostDir  = Split-Path -Parent $PSScriptRoot
$Script   = Join-Path $HostDir "r2clock_sync.py"
$Venv     = Join-Path $HostDir ".venv"
$PythonW  = Join-Path $Venv "Scripts\pythonw.exe"
if (-not $User) { $User = [Security.Principal.WindowsIdentity]::GetCurrent().Name }

function Test-Admin {
    $p = New-Object Security.Principal.WindowsPrincipal([Security.Principal.WindowsIdentity]::GetCurrent())
    return $p.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

function Quote-Arg([string] $a) {
    if ($a -match '[\s"]') { return '"' + ($a -replace '"', '\"') + '"' }
    return $a
}

function Invoke-Elevated {
    # Re-run this script as admin for the Task Scheduler part, then return.
    $argList = @("-NoProfile", "-ExecutionPolicy", "Bypass", "-File", (Quote-Arg $PSCommandPath),
                 "-Mode", $Mode, "-User", (Quote-Arg $User), "-Elevated")
    if ($Uninstall) { $argList += "-Uninstall" }
    foreach ($a in $SyncArgs) { $argList += (Quote-Arg $a) }
    Write-Host "Asking for admin rights to register the scheduled task..."
    $p = Start-Process powershell.exe -Verb RunAs -ArgumentList $argList -Wait -PassThru
    exit $p.ExitCode
}

function Remove-Task {
    $t = Get-ScheduledTask -TaskName $TaskName -ErrorAction SilentlyContinue
    if ($t) {
        Stop-ScheduledTask -TaskName $TaskName -ErrorAction SilentlyContinue
        Unregister-ScheduledTask -TaskName $TaskName -Confirm:$false
        Write-Host "Removed scheduled task '$TaskName'."
    }
}

function New-Venv {
    if (-not $Python) {
        $Python = $null
        if (Get-Command py.exe -ErrorAction SilentlyContinue) {
            $Python = (& py.exe -3 -c "import sys; print(sys.executable)" | Select-Object -First 1)
        }
        if (-not $Python -and (Get-Command python.exe -ErrorAction SilentlyContinue)) {
            $Python = (Get-Command python.exe).Source
        }
        if (-not $Python) { throw "Python 3 not found. Install it from python.org and run this again." }
    }
    & $Python -c "import sys; sys.exit(0 if sys.version_info >= (3, 7) else 1)"
    if ($LASTEXITCODE -ne 0) { throw "$Python is older than Python 3.7." }
    if ($Python -like "*\WindowsApps\*" -and $Mode -eq "Startup") {
        throw "Microsoft Store Python can't run as SYSTEM. Install Python from python.org, or use -Mode Logon."
    }

    if (-not (Test-Path $PythonW)) {
        Write-Host "Creating Python environment in $Venv (from $Python)..."
        & $Python -m venv $Venv
        if ($LASTEXITCODE -ne 0) { throw "Could not create the venv." }
    }
    $vpy = Join-Path $Venv "Scripts\python.exe"
    Write-Host "Installing pyserial and psutil..."
    & $vpy -m pip install --disable-pip-version-check -q --upgrade pyserial psutil
    if ($LASTEXITCODE -ne 0) { throw "pip install failed." }
}

function Register-Task {
    if ($Mode -eq "Startup") {
        $logDir = Join-Path $env:ProgramData "R2Clock"
        $triggers = @(
            (New-ScheduledTaskTrigger -AtStartup),
            # Backup: also (re)start it at any log-on if it isn't running.
            (New-ScheduledTaskTrigger -AtLogOn)
        )
        $principal = New-ScheduledTaskPrincipal -UserId "SYSTEM" -LogonType ServiceAccount -RunLevel Highest
    } else {
        # LOCALAPPDATA of the installing user (the elevated copy may be a different account).
        $sid = (New-Object Security.Principal.NTAccount($User)).Translate([Security.Principal.SecurityIdentifier]).Value
        $profileDir = (Get-ItemProperty "HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion\ProfileList\$sid").ProfileImagePath
        $logDir = Join-Path $profileDir "AppData\Local\R2Clock"
        $triggers = @(New-ScheduledTaskTrigger -AtLogOn -User $User)
        $principal = New-ScheduledTaskPrincipal -UserId $User -LogonType Interactive -RunLevel Limited
    }
    $log = Join-Path $logDir "r2clock_sync.log"

    $argLine = @("-u", (Quote-Arg $Script), "--log", (Quote-Arg $log)) + ($SyncArgs | ForEach-Object { Quote-Arg $_ })
    $action = New-ScheduledTaskAction -Execute $PythonW -Argument ($argLine -join " ") -WorkingDirectory $HostDir
    $settings = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries `
        -StartWhenAvailable -ExecutionTimeLimit ([TimeSpan]::Zero) -MultipleInstances IgnoreNew `
        -RestartCount 999 -RestartInterval (New-TimeSpan -Minutes 1)

    Remove-Task
    Register-ScheduledTask -TaskName $TaskName -Action $action -Trigger $triggers -Principal $principal `
        -Settings $settings -Description "Keeps the R2 e-paper clock in sync over USB ($Script)" | Out-Null
    Start-ScheduledTask -TaskName $TaskName

    Write-Host ""
    Write-Host "Installed '$TaskName' ($Mode mode) and started it."
    Write-Host "  Runs:  $PythonW $($argLine -join ' ')"
    Write-Host "  Log:   $log"
}

try {
    if ($Uninstall) {
        if (-not (Test-Admin)) { Invoke-Elevated }
        Remove-Task
    } else {
        if (-not $Elevated) { New-Venv }      # as the normal user, so the venv is theirs
        if (-not (Test-Admin)) { Invoke-Elevated }
        Register-Task
    }
    $code = 0
} catch {
    Write-Host "ERROR: $($_.Exception.Message)" -ForegroundColor Red
    $code = 1
}
if ($Elevated) { Read-Host "Press Enter to close" | Out-Null }
exit $code
