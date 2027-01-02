# Packages WiiCompiled.Setup.Windows and a staged SDK (see Package-Sdk.ps1) as one setup executable.
[CmdletBinding(PositionalBinding = $false)]
param(
    [string]$SdkDirectory = 'Launcher/artifacts/sdk/win-x64',
    [string]$OutputDirectory = 'Launcher/dist',
    [string]$LlvmReadobjPath = 'Launcher/artifacts/portable-tools/llvm-mingw/bin/llvm-readobj.exe',
    [string]$ToolkitReleaseTag = $env:GITHUB_REF_NAME
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 3.0

. (Join-Path $PSScriptRoot 'NativeBuildFlags.ps1')

$repoRoot = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
function Resolve-RepoPath([string]$Path) { return [IO.Path]::GetFullPath([IO.Path]::Combine($repoRoot, $Path)) }
$sdk = Resolve-RepoPath $SdkDirectory
$outputRoot = Resolve-RepoPath $OutputDirectory
$readobj = Resolve-RepoPath $LlvmReadobjPath
$workRoot = Join-Path $PSScriptRoot 'artifacts\installer-build'
$publish = Join-Path $workRoot 'publish'
$payloadRoot = Join-Path $workRoot 'payload'
$setupProject = Join-Path $PSScriptRoot 'WiiCompiled.Setup.Windows\WiiCompiled.Setup.Windows.csproj'

function Reset-Directory([string]$Path) {
    $full = [IO.Path]::GetFullPath($Path)
    $allowed = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot 'artifacts')).TrimEnd('\') + '\'
    if (-not $full.StartsWith($allowed, [StringComparison]::OrdinalIgnoreCase)) {
        throw "Refusing to reset a directory outside Launcher/artifacts: $full"
    }
    if (Test-Path -LiteralPath $full) { Remove-Item -LiteralPath $full -Recurse -Force }
    [IO.Directory]::CreateDirectory($full) | Out-Null
}
function Compress-Zip([string]$Source, [string]$Destination, [string[]]$Entries) {
    $tar = Join-Path $env:SystemRoot 'System32\tar.exe'
    Assert-File $tar 'Windows archive tool'
    if (Test-Path -LiteralPath $Destination) { Remove-Item -LiteralPath $Destination -Force }
    & $tar -a -c -f $Destination -C $Source @Entries
    if ($LASTEXITCODE -ne 0) { throw "ZIP creation failed with exit code $LASTEXITCODE." }
    Assert-File $Destination 'ZIP output'
}

Assert-File $setupProject '.NET setup project'
Assert-File (Join-Path $sdk 'sdk.json') 'Staged SDK (run Package-Sdk.ps1 first)'
Assert-File $readobj 'llvm-readobj (run Prepare-PortableTools.ps1 first)'

Reset-Directory $workRoot
foreach ($path in @($publish, $payloadRoot, $outputRoot)) { [IO.Directory]::CreateDirectory($path) | Out-Null }

Write-Host '[1/4] Publishing the self-contained setup...'
& dotnet publish $setupProject -c Release -r win-x64 --self-contained true `
    -p:PublishSingleFile=true -p:IncludeNativeLibrariesForSelfExtract=true -p:EnableCompressionInSingleFile=true `
    -p:DebugType=None -o $publish
if ($LASTEXITCODE -ne 0) { throw "Setup publish failed with exit code $LASTEXITCODE." }
$setupHost = Join-Path $publish 'WiiCompiled.Setup.exe'
Assert-File $setupHost 'Published setup host'
$productVersion = ((& $setupHost --version) -join '').Trim()
if ($LASTEXITCODE -ne 0 -or [string]::IsNullOrWhiteSpace($productVersion)) { throw 'The setup host did not report its version.' }

Write-Host '[2/4] Staging the payload...'
$releases = @(Get-MkwReleases (Join-Path $sdk 'tools\translator.exe') $repoRoot)
& (Join-Path $PSScriptRoot 'Test-PinnedFacts.ps1') -RepositoryRoot $repoRoot -Releases $releases
Copy-Item -LiteralPath $sdk -Destination (Join-Path $payloadRoot 'Sdk') -Recurse
Copy-Item -LiteralPath (Join-Path $sdk 'assets\common\licenses') -Destination (Join-Path $payloadRoot 'licenses') -Recurse
[IO.Directory]::CreateDirectory((Join-Path $payloadRoot 'host')) | Out-Null
Copy-Item -LiteralPath $setupHost -Destination (Join-Path $payloadRoot 'host\WiiCompiled-Setup.exe')
# Schema 4 left the identities of the old compiler toolkit out. The SDK describes itself.
[ordered]@{
    SchemaVersion = 4
    ProductVersion = $productVersion
    SupportedReleases = @($releases | Select-Object GameId, DolSha256, RelSha256)
    ToolkitReleaseTag = if ($ToolkitReleaseTag) { $ToolkitReleaseTag } else { '' }
} | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath (Join-Path $payloadRoot 'payload-manifest.json') -Encoding UTF8

# Both audits throw on failure.
& (Join-Path $PSScriptRoot 'Test-PayloadBoundary.ps1') -PayloadRoot $payloadRoot
& (Join-Path $PSScriptRoot 'Test-NativeDependencies.ps1') -PayloadRoot $payloadRoot -SetupHost $setupHost -LlvmReadobjPath $readobj

Write-Host '[3/4] Creating the payload archive...'
$payloadZip = Join-Path $workRoot 'payload.zip'
Compress-Zip $payloadRoot $payloadZip @('Sdk', 'host', 'licenses', 'payload-manifest.json')

Write-Host '[4/4] Producing the single-file setup executable...'
$outputSetup = Join-Path $outputRoot 'WiiCompiled-Setup.exe'
Copy-Item $setupHost $outputSetup -Force
$outputStream = [IO.File]::Open($outputSetup, [IO.FileMode]::Append, [IO.FileAccess]::Write, [IO.FileShare]::None)
try {
    $offset = $outputStream.Position
    $input = [IO.File]::OpenRead($payloadZip)
    try { $input.CopyTo($outputStream) } finally { $input.Dispose() }
    $length = $outputStream.Position - $offset
    $writer = [IO.BinaryWriter]::new($outputStream, [Text.Encoding]::ASCII, $true)
    try {
        $writer.Write([Text.Encoding]::ASCII.GetBytes('MKWCPAY1'))
        $writer.Write([Int64]$offset)
        $writer.Write([Int64]$length)
    } finally { $writer.Dispose() }
} finally { $outputStream.Dispose() }

# Proves that the archive tar wrote (links, name encoding, changed files) is still the staged SDK.
Write-Host 'Verifying the embedded SDK...'
& $outputSetup --verify-payload
if ($LASTEXITCODE -ne 0) { throw "The embedded SDK does not match its description (exit code $LASTEXITCODE)." }

$setupItem = Get-Item -LiteralPath $outputSetup
Write-Host ("{0}: {1} MiB; SHA-256 {2}" -f $setupItem.Name,
    [math]::Round($setupItem.Length / 1MB, 1), (Get-MkwFileSha256 $outputSetup))
