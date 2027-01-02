# publish a previously examined candidate without rebuilding or rewriting any files.
[CmdletBinding(PositionalBinding = $false)]
param(
    [Parameter(Mandatory)][string]$Tag,
    [Parameter(Mandatory)][string]$ArtifactRoot,
    [Parameter(Mandatory)][string[]]$Report,
    [string]$Rids
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'ReleaseRules.ps1')
$release = Get-ReleasePlan $Tag (Get-PinnedVersion)
if ($release.Kind -eq 'build') { throw 'A release tag is required.' }
$verify = @((Join-Path $PSScriptRoot '../tests/exam/exam.py'), 'verify', '--candidate', $ArtifactRoot)
foreach ($file in $Report) { $verify += @('--report', $file) }
& python @verify
if ($LASTEXITCODE -ne 0) { throw 'The candidate did not pass the exam.' }
$manifestPath = Get-ReleaseFile $ArtifactRoot 'sdk.json'
$manifest = Get-Content -LiteralPath $manifestPath -Raw | ConvertFrom-Json
if ($manifest.version -cne $release.Version) { throw "The examined candidate is not for $Tag." }
Assert-ReleaseCommit $manifest.commit
foreach ($file in $Report) {
    $exam = Get-Content -LiteralPath $file -Raw | ConvertFrom-Json
    Assert-ReleaseCommit $exam.commit
    Assert-ReleaseCommit $exam.sdk.commit
    if ($exam.commit -cne $manifest.commit -or $exam.sdk.commit -cne $manifest.commit -or
        $exam.sdk.version -cne $manifest.version -or $exam.sdk.buildId -cne $manifest.buildId) {
        throw "Exam report $file does not match the candidate commit and SDK."
    }
}
$platforms = @($manifest.platforms.PSObject.Properties.Name)
if (-not $platforms.Count) { throw 'The examined candidate has no platforms.' }
$examinedRids = @(Get-PublishRids ($platforms -join ','))
if ($Rids -and (Compare-Object $examinedRids @(Get-PublishRids $Rids))) {
    throw 'The requested platforms differ from the examined candidate.'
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
Assert-ReleaseTagCommit $Tag $manifest.commit
$published = Test-Published $releases $Tag
if ($published) {
    Write-Host "$Tag is already published and stays as it is."
} else {
    $assets = @($examinedRids | ForEach-Object { Get-ReleaseFile $ArtifactRoot "WiiCompiled-SDK-$_.zip" })
    $assets += $manifestPath
    $options = @('--title', $Tag, '--verify-tag', '--target', $manifest.commit, '--generate-notes')
    if ($release.Kind -eq 'stable') {
        # Wheel Wizard looks for exactly these names.
        foreach ($name in 'WiiCompiled-Setup.exe', 'WiiCompiled-Setup-x86_64.AppImage') {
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
    if ((Get-FileHash -LiteralPath $new.File).Hash -cne (Get-FileHash -LiteralPath $manifestPath).Hash) {
        throw "Published sdk.json of $Tag differs from the examined candidate."
    }
    $current = $Tag
    if (Test-Published $releases 'nightly') {
        $old = $null
        # the file is gone when an earlier upload was interrupted.
        $pointer = Get-Assets 'nightly'
        if (-not $pointer.IsPrerelease) { throw 'The nightly pointer is not a pre-release.' }
        if ($pointer.Names -ccontains 'sdk.json') { $old = Get-PublishedSdk 'nightly' }
        if ($old -and $old.Release -and (Test-NewerRelease $old.Release $release)) {
            $current = $old.Release.Tag
        } else {
            # only the rolling alias moves, and only by fast-forward
            if ((Get-ReleaseTagCommit 'nightly') -cne $manifest.commit) {
                Invoke-Gh @('api', '--method', 'PATCH', 'repos/{owner}/{repo}/git/refs/tags/nightly',
                    '-f', "sha=$($manifest.commit)") | Out-Null
                Assert-ReleaseTagCommit 'nightly' $manifest.commit
            }
            if (-not $old -or (Get-FileHash -LiteralPath $old.File).Hash -cne (Get-FileHash -LiteralPath $new.File).Hash) {
                Invoke-Gh @('release', 'upload', 'nightly', $new.File, '--clobber')
            }
        }
    } else {
        Assert-ReleaseTagCommit 'nightly' $manifest.commit -AllowMissing
        Remove-Drafts $releases 'nightly'
        Invoke-Gh @('release', 'create', 'nightly', $new.File, '--target', $manifest.commit, '--prerelease', '--latest=false',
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
