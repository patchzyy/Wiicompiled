[CmdletBinding(PositionalBinding = $false)]
param(
    [string]$SdkDirectory = 'Launcher/artifacts/sdk/win-x64',
    [string]$ToolkitReleaseTag = $env:GITHUB_REF_NAME
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 3.0

& (Join-Path $PSScriptRoot 'Build-Installer.ps1') -SdkDirectory $SdkDirectory -ToolkitReleaseTag $ToolkitReleaseTag

Write-Host 'The release artifact is ready. It contains no translated game executable, game image, Code.pul, or Retro-WFC payload.'
