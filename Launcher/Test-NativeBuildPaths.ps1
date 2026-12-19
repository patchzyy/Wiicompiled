# Run with Windows PowerShell, the shell used by LocalBuildService.
$ErrorActionPreference = 'Stop'
$originalLocation = $PWD.Path
Set-Location -LiteralPath $PSScriptRoot
try { . .\NativeBuildFlags.ps1 } finally { Set-Location -LiteralPath $originalLocation }

$programData = $env:ProgramData
$public = $env:PUBLIC
$base = [IO.Path]::GetTempPath()
if ($base -cnotmatch '^[A-Za-z0-9._\\:-]+$') { $base = $public }
$root = Join-Path $base ('mkw-paths-' + [guid]::NewGuid().ToString('N'))
try {
    try {
        Invoke-Checked "$PSHOME\powershell.exe" @('-NoProfile', '-Command', 'exit 1') 'Testing a failed build tool' -TimeoutSeconds 15
        throw 'A failing build tool returned success.'
    } catch {
        if ($_.Exception.Data['BuildExitCode'] -ne 1) { throw }
    }
    $env:ProgramData = $root
    $env:PUBLIC = $null
    $marker = 'runtime\CMakeLists.txt'
    foreach ($name in @('E', '[Emulators]', 'Games [RR]', 'a`[b]', 'unfinished[')) {
        $workspace = Join-Path $root $name
        [IO.Directory]::CreateDirectory((Join-Path $workspace 'runtime')) | Out-Null
        [IO.File]::WriteAllText((Join-Path $workspace $marker), $name)

        # E also matches the wildcard [Emulators] and has the same marker.
        $alias = Get-MkwBuildSafePath $workspace 'workspace' $marker
        if (($name -eq 'E') -ne ($alias -eq $workspace)) {
            throw "Unexpected use of a build junction for $workspace"
        }
        if ([IO.File]::ReadAllText((Join-Path $alias $marker)) -cne $name) {
            throw "Build path selected the wrong directory for $workspace"
        }
        if ((Get-MkwBuildSafePath $workspace 'workspace' $marker) -ne $alias) {
            throw "Build path changed on reuse for $workspace"
        }
    }
} finally {
    $env:ProgramData = $programData
    $env:PUBLIC = $public
    $links = Join-Path $root 'WiiCompiled'
    if ([IO.Directory]::Exists($links)) {
        foreach ($link in Get-ChildItem -LiteralPath $links -Directory) {
            if ($link.LinkType -eq 'Junction') { [IO.Directory]::Delete($link.FullName) }
        }
    }
    if ([IO.Directory]::Exists($root)) { [IO.Directory]::Delete($root, $true) }
}
