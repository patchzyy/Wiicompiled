# combine the metadata from the tested archives into the download manifest.
[CmdletBinding(PositionalBinding = $false)]
param(
    [Parameter(Mandatory)][string]$PackageRoot,
    [Parameter(Mandatory)][string]$Version,
    [Parameter(Mandatory)][string]$Commit,
    [string]$Rids,
    [string]$OutputPath = (Join-Path $PackageRoot 'sdk.json')
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'ReleaseRules.ps1')
Assert-ReleaseCommit $Commit
Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem

# compares by content, so the key order of the packaging scripts does not matter.
function Get-SortedJson($Value) {
    if ($null -eq $Value) { return 'null' }
    if ($Value -isnot [Management.Automation.PSCustomObject]) {
        return ConvertTo-Json -InputObject $Value -Compress -Depth 10
    }
    $fields = foreach ($field in $Value.PSObject.Properties | Sort-Object Name -CaseSensitive) {
        "$(ConvertTo-Json -InputObject $field.Name):$(Get-SortedJson $field.Value)"
    }
    return "{$($fields -join ',')}"
}

function Assert-Fields($Object, [string[]]$Names, [string]$Description) {
    foreach ($name in $Names) {
        if (-not $Object.PSObject.Properties[$name]) { throw "$Description has no '$name'." }
    }
}

$hash = '\A[0-9a-fA-F]{64}\z'
$common = @('schema', 'version', 'commit', 'minWiiWizard', 'guestAbi', 'buildId', 'netplay', 'games')
$fingerprints = @('compile', 'translator', 'runtime', 'native', 'glue')
$first = $null
$platforms = [ordered]@{}

foreach ($rid in Get-PublishRids $Rids) {
    $file = "WiiCompiled-SDK-$rid.zip"
    $path = Get-ReleaseFile $PackageRoot $file
    $archive = [IO.Compression.ZipFile]::OpenRead($path)
    try {
        $entry = $archive.GetEntry('sdk.json')
        if (-not $entry) { throw "$file has no sdk.json." }
        $reader = [IO.StreamReader]::new($entry.Open())
        try { $info = $reader.ReadToEnd() | ConvertFrom-Json } finally { $reader.Dispose() }
        [long]$installedSize = ($archive.Entries | Measure-Object Length -Sum).Sum
    } finally {
        $archive.Dispose()
    }

    Assert-Fields $info ($common + 'rid', 'shared') "sdk.json in $file"
    Assert-Fields $info.shared $fingerprints "'shared' in $file"
    if ($info.schema -ne 2) { throw "$file has unknown schema $($info.schema)." }
    if ($info.version -cne $Version) { throw "$file has version $($info.version), expected $Version." }
    Assert-ReleaseCommit $info.commit
    if ($info.commit -cne $Commit) { throw "$file was built from $($info.commit), expected $Commit." }
    if ($info.rid -cne $rid) { throw "$file was built for $($info.rid)." }
    foreach ($value in @($info.buildId, $info.netplay) + @($fingerprints | ForEach-Object { $info.shared.$_ })) {
        if ($value -notmatch $hash) { throw "$file has an invalid hash in sdk.json: '$value'" }
    }

    if (-not $first) { $first = $info }
    foreach ($name in $common) {
        if ((Get-SortedJson $info.$name) -cne (Get-SortedJson $first.$name)) {
            throw "$file disagrees with the $($first.rid) SDK about '$name'."
        }
    }

    $platforms[$rid] = [ordered]@{
        file = $file
        size = (Get-Item -LiteralPath $path).Length
        installedSize = $installedSize
        sha256 = (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash.ToLowerInvariant()
        shared = $info.shared
    }
}

$manifest = [ordered]@{
    schema = 2
    version = $Version
    commit = $Commit
    published = [DateTime]::UtcNow.ToString('yyyy-MM-ddTHH:mm:ssZ', [cultureinfo]::InvariantCulture)
    minWiiWizard = $first.minWiiWizard
    guestAbi = $first.guestAbi
    buildId = $first.buildId
    netplay = $first.netplay
    games = $first.games
    platforms = $platforms
}
$json = ConvertTo-Json -InputObject $manifest -Depth 10
# WiiWizard does not read a larger file.
if ([Text.Encoding]::UTF8.GetByteCount($json) -ge 1MB) { throw 'sdk.json is larger than 1 MiB.' }
[IO.File]::WriteAllText([IO.Path]::GetFullPath($OutputPath), "$json`n")
Write-Host "sdk.json $Version for $($platforms.Keys -join ', ')"
