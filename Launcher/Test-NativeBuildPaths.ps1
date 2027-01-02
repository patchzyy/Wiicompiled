# run with Windows PowerShell, where a native command's exit code is the hardest to get right.
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'NativeBuildFlags.ps1')

try {
    Invoke-Checked "$PSHOME\powershell.exe" @('-NoProfile', '-Command', 'exit 1') 'Testing a failed build tool' -TimeoutSeconds 15
} catch {
    if ($_.Exception.Data['BuildExitCode'] -ne 1) { throw }
    return
}
throw 'A failing build tool returned success.'
