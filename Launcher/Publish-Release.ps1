# publishes one tag from package.yml with gh. a release that is already out never changes.
[CmdletBinding(PositionalBinding = $false)]
param(
    [Parameter(Mandatory)][string]$Tag,
    [Parameter(Mandatory)][string]$ArtifactRoot,
    [string]$Rids
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'ReleaseRules.ps1')
$release = Get-ReleasePlan $Tag (Get-PinnedVersion)

function Invoke-Gh([string[]]$Arguments) {
    $output = gh @Arguments
    if ($LASTEXITCODE -ne 0) { throw "gh $($Arguments[0..2] -join ' ') failed with exit code $LASTEXITCODE." }
    return $output
}

function Get-Releases {
    $list = Invoke-Gh @('release', 'list', '--limit', '1000', '--json', 'tagName,isDraft,isPrerelease') |
        ConvertFrom-Json
    return $list
}

function Test-Published($Releases, [string]$Name) {
    return @($Releases | Where-Object { $_.tagName -ceq $Name -and -not $_.isDraft }).Count -gt 0
}

# an interrupted run can leave a draft behind. only call this when nothing is published yet.
function Remove-Drafts($Releases, [string]$Name) {
    foreach ($draft in $Releases | Where-Object { $_.tagName -ceq $Name -and $_.isDraft }) {
        Invoke-Gh @('release', 'delete', $draft.tagName, '--yes') | Out-Null
    }
}

function Get-Assets([string]$Name) {
    $view = Invoke-Gh @('release', 'view', $Name, '--json', 'isPrerelease,assets') | ConvertFrom-Json
    return [pscustomobject]@{ IsPrerelease = $view.isPrerelease; Names = @($view.assets | ForEach-Object { $_.name }) }
}

$releases = @(Get-Releases)
$published = Test-Published $releases $Tag
if ($published) {
    Write-Host "$Tag is already published and stays as it is."
} else {
    $assets = @(Get-PublishRids $Rids | ForEach-Object { Get-ReleaseFile $ArtifactRoot "WiiCompiled-SDK-$_.zip" })
    $assets += Get-ReleaseFile $ArtifactRoot 'sdk.json'
    $options = @('--title', $Tag, '--verify-tag', '--generate-notes')
    if ($release.Kind -eq 'stable') {
        # Wheel Wizard looks for exactly these names.
        foreach ($name in 'WiiCompiled-Setup.exe', 'WiiCompiled-Setup-x86_64.AppImage',
            'WiiCompiled-Setup-aarch64.AppImage', 'WiiCompiled-Setup.pkg', 'WiiCompiled-Setup-macos.run') {
            $assets += Get-ReleaseFile $ArtifactRoot $name
        }
    } else {
        $options += '--prerelease', '--latest=false'
    }
    $previous = Select-PreviousTag @($releases | Where-Object { -not $_.isDraft } | ForEach-Object { $_.tagName }) $release
    if ($previous) { $options += '--notes-start-tag', $previous }
    Remove-Drafts $releases $Tag
    # gh uploads to a draft first, so players never see half a release.
    Invoke-Gh (@('release', 'create', $Tag) + $assets + $options)
}
if ($release.Kind -eq 'stable') { return }

$view = Get-Assets $Tag
if (-not $view.IsPrerelease -or $view.Names -like 'WiiCompiled-Setup*') {
    if (-not $published) { Invoke-Gh @('release', 'delete', $Tag, '--yes') | Out-Null }
    throw "$Tag is not a pre-release or has setup files."
}

# the fixed nightly release holds a copy of the newest nightly's sdk.json.
$work = Join-Path ([IO.Path]::GetTempPath()) ('sdk-nightly-' + [guid]::NewGuid().ToString('N'))
function Get-PublishedSdk([string]$Name) {
    $folder = Join-Path $work $Name
    [IO.Directory]::CreateDirectory($folder) | Out-Null
    Invoke-Gh @('release', 'download', $Name, '--pattern', 'sdk.json', '--dir', $folder) | Out-Null
    $file = Join-Path $folder 'sdk.json'
    $version = ([IO.File]::ReadAllText($file) | ConvertFrom-Json).version
    return [pscustomobject]@{ File = $file; Release = Read-ReleaseTag "v$version" }
}
try {
    $new = Get-PublishedSdk $Tag
    if (-not $new.Release -or $new.Release.Tag -cne $Tag) { throw "sdk.json of $Tag has another version." }
    $current = $Tag
    if (Test-Published $releases 'nightly') {
        $old = $null
        # the file is gone when an earlier upload was interrupted.
        if ((Get-Assets 'nightly').Names -ccontains 'sdk.json') { $old = (Get-PublishedSdk 'nightly').Release }
        if (-not $old -or (Test-NewerRelease $release $old)) {
            Invoke-Gh @('release', 'upload', 'nightly', $new.File, '--clobber')
        } else {
            $current = $old.Tag
        }
    } else {
        Remove-Drafts $releases 'nightly'
        Invoke-Gh @('release', 'create', 'nightly', $new.File, '--target', 'main', '--prerelease', '--latest=false',
            '--title', 'Nightly', '--notes', 'Points WiiWizard to the newest nightly SDK.')
    }
    Write-Host "nightly points to $current"
} finally {
    if ([IO.Directory]::Exists($work)) { [IO.Directory]::Delete($work, $true) }
}

$tags = @(Get-Releases | Where-Object { $_.isPrerelease -and -not $_.isDraft } | ForEach-Object { $_.tagName })
foreach ($old in Select-OldNightlies $tags $current) {
    Invoke-Gh @('release', 'delete', $old, '--cleanup-tag', '--yes') | Out-Null
    Write-Host "removed $old"
}
