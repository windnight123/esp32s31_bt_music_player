param(
    [string]$Port = "COM8",
    [int]$HttpPort = 8098,
    [switch]$NoBrowser
)
$ErrorActionPreference = 'Stop'
# Prefer the ESP-IDF Python environment on this workstation; fall back to python on PATH.
$candidates = @(
    'D:\Espressif\tools\python\v6.1\venv\Scripts\python.exe',
    (Get-Command python -ErrorAction SilentlyContinue | Select-Object -ExpandProperty Source -ErrorAction SilentlyContinue)
) | Where-Object { $_ -and (Test-Path -LiteralPath $_) }
if (-not $candidates) { throw 'Python not found. Install Python 3.11+ with pyserial.' }
$python = $candidates[0]
$script = Join-Path $PSScriptRoot 'tools\control_server.py'
$serverArgs = @($script, '--port', $Port, '--http-port', "$HttpPort")
if ($NoBrowser) { $serverArgs += '--no-browser' }
Write-Output "Python: $python"
& $python @serverArgs
