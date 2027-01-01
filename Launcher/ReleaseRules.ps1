# tag, version and platform rules shared by package.yml, the release scripts and Test-Releases.ps1.
Set-StrictMode -Version 3.0

function Get-PinnedVersion {
    $props = [xml][IO.File]::ReadAllText((Join-Path $PSScriptRoot 'Directory.Build.props'))
    return [string]$props.Project.PropertyGroup.Version
}

# only vX.Y.Z and vX.Y.Z-nightly.N are release tags. anything else gives nothing.
function Read-ReleaseTag([string]$Tag) {
    $number = '(?:0|[1-9][0-9]*)'
    $match = [regex]::Match($Tag, "\Av($number\.$number\.$number)(?:-nightly\.($number))?\z")
    if (-not $match.Success) { return }
    $nightly = $match.Groups[2].Success
    [pscustomobject]@{
        Tag = $Tag
        Version = $Tag.Substring(1)
        Kind = if ($nightly) { 'nightly' } else { 'stable' }
        Base = [version]$match.Groups[1].Value
        # the finished version comes after all of its nightlies.
        Number = if ($nightly) { [int]$match.Groups[2].Value } else { [int]::MaxValue }
    }
}

# an empty tag is a build started by hand, which publishes nothing.
function Get-ReleasePlan([string]$Tag, [string]$PinnedVersion) {
    if (-not $Tag) { return [pscustomobject]@{ Kind = 'build'; Version = $PinnedVersion } }
    $release = Read-ReleaseTag $Tag
    if (-not $release) { throw "Tag '$Tag' is refused: use vX.Y.Z or vX.Y.Z-nightly.N." }
    if ([string]$release.Base -cne $PinnedVersion) {
        throw "Tag '$Tag' does not match version $PinnedVersion in Launcher/Directory.Build.props."
    }
    return $release
}

function Test-NewerRelease($Release, $Other) {
    return $Release.Base -gt $Other.Base -or
        ($Release.Base -eq $Other.Base -and $Release.Number -gt $Other.Number)
}

# release notes of a stable version start at the last stable one, not at a nightly.
function Select-PreviousTag([string[]]$Tags, $Release) {
    $Tags | ForEach-Object { Read-ReleaseTag $_ } |
        Where-Object { $Release.Kind -eq 'nightly' -or $_.Kind -eq 'stable' } |
        Where-Object { Test-NewerRelease $Release $_ } |
        Sort-Object Base, Number -Descending | Select-Object -First 1 -ExpandProperty Tag
}

function Select-OldNightlies([string[]]$Tags, [string]$Current, [int]$Keep = 10) {
    $Tags | ForEach-Object { Read-ReleaseTag $_ } | Where-Object Kind -eq 'nightly' |
        Sort-Object Base, Number -Descending | Select-Object -Skip $Keep |
        Where-Object Tag -cne $Current | Select-Object -ExpandProperty Tag
}

# the value of SDK_PUBLISH_RIDS. platforms that are left out stay CI artifacts.
function Get-PublishRids([string]$Value) {
    $known = @('win-x64', 'linux-x64', 'linux-arm64', 'osx-arm64', 'osx-x64')
    $rids = @($Value -split '[,\s]+' | Where-Object { $_ } | Select-Object -Unique)
    if ($rids.Count -eq 0) { return 'win-x64' }
    foreach ($rid in $rids) {
        if ($known -cnotcontains $rid) { throw "SDK_PUBLISH_RIDS has an unknown platform: $rid" }
    }
    return $rids
}

function Get-ReleaseFile([string]$Root, [string]$Name) {
    $found = @(Get-ChildItem -LiteralPath $Root -Recurse -File -Filter $Name)
    if ($found.Count -ne 1 -or $found[0].Length -eq 0) {
        throw "Release file is missing, empty or there more than once: $Name"
    }
    return $found[0].FullName
}
