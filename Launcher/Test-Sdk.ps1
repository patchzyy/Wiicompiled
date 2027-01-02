[CmdletBinding(PositionalBinding = $false)]
param(
    [string]$SdkPath = (Join-Path $PSScriptRoot 'dist/WiiCompiled-SDK-win-x64.zip'),
    [Parameter(Mandatory)][string]$WorkDirectory
)
$ErrorActionPreference = 'Stop'
& python (Join-Path $PSScriptRoot 'test_sdk.py') $SdkPath $WorkDirectory
if ($LASTEXITCODE) { throw 'Windows SDK smoke test failed.' }
