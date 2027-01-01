# checks the tag rules, sdk.json and what gets published. uses a fake gh, so nothing leaves this computer.
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'ReleaseRules.ps1')
Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem

function Assert-Equal($Actual, $Expected, [string]$Description) {
    if (($Actual -join '|') -cne ($Expected -join '|')) {
        throw "${Description}: expected '$($Expected -join '|')', got '$($Actual -join '|')'."
    }
}

function Assert-Refused([scriptblock]$Action, [string]$Message, [string]$Description) {
    try { & $Action | Out-Null } catch {
        if ($_.Exception.Message -notlike "*$Message*") { throw }
        return
    }
    throw "$Description was accepted."
}

# --- Tags.
foreach ($case in @(
    @('', 'build', '0.10.0'), @('v0.10.0', 'stable', '0.10.0'),
    @('v0.10.0-nightly.7', 'nightly', '0.10.0-nightly.7'), @('v0.10.0-nightly.10', 'nightly', '0.10.0-nightly.10')
)) {
    $plan = Get-ReleasePlan $case[0] '0.10.0'
    Assert-Equal @($plan.Kind, $plan.Version) $case[1..2] "Tag '$($case[0])'"
}
foreach ($tag in 'v0.10.0-beta.1', 'v0.10.0-rc.1', 'v0.10.0-nightly', 'v0.10.0-nightly.', 'v0.10.0-nightly.07',
    'v0.10.0-nightly.1.2', 'v0.10.0-nightly.1+build', 'v0.10.0-Nightly.1', 'V0.10.0', 'v0.10', 'v0.10.0.0',
    'v00.10.0', 'v0.10.0+build', '0.10.0', 'nightly', 'vnext', 'v0.10.0 ', "v0.10.0`n", 'v0.10.0;id', 'v0.10.0$(id)') {
    Assert-Refused { Get-ReleasePlan $tag '0.10.0' } 'is refused' "Tag '$tag'"
}
foreach ($tag in 'v0.10.1', 'v0.9.15', 'v0.11.0-nightly.1') {
    Assert-Refused { Get-ReleasePlan $tag '0.10.0' } 'does not match' "Tag '$tag'"
}

$sorted = 'v0.9.15', 'v0.10.0-nightly.9', 'v0.10.0-nightly.10', 'v0.10.0', 'v0.11.0-nightly.1' |
    ForEach-Object { Read-ReleaseTag $_ }
for ($i = 1; $i -lt $sorted.Count; $i++) {
    Assert-Equal (Test-NewerRelease $sorted[$i] $sorted[$i - 1]) $true "$($sorted[$i].Tag) is newer"
    Assert-Equal (Test-NewerRelease $sorted[$i - 1] $sorted[$i]) $false "$($sorted[$i - 1].Tag) is older"
}
Assert-Equal (Test-NewerRelease $sorted[0] $sorted[0]) $false 'A release is not newer than itself'

# --- Platforms.
Assert-Equal @(Get-PublishRids '') @('win-x64') 'Default platforms'
Assert-Equal @(Get-PublishRids 'win-x64, linux-x64 win-x64') @('win-x64', 'linux-x64') 'Platform list'
Assert-Refused { Get-PublishRids 'win-x64,linux' } 'unknown platform' 'An unknown platform'

$root = Join-Path ([IO.Path]::GetTempPath()) ('sdk-release-' + [guid]::NewGuid().ToString('N'))
$global:fakeGh = @{ Releases = [ordered]@{}; Calls = [Collections.Generic.List[string]]::new() }

function New-Info([string]$Rid) {
    $shared = [ordered]@{}
    foreach ($name in 'compile', 'translator', 'runtime', 'native', 'glue', 'toolchain') { $shared[$name] = 'a' * 64 }
    return [ordered]@{
        schema = 1; version = '0.10.0-nightly.7'; commit = 'c' * 40; minWiiWizard = '0.1.0-nightly.1'; guestAbi = 14
        buildId = 'B' * 64; netplay = 'd' * 64; rid = $Rid; shared = $shared
        games = [ordered]@{
            SNC = [ordered]@{ title = 'Sonic Colors'; status = 'in-game'; ids = @{}; code = $null; versions = @{} }
            ABC = [ordered]@{ title = 'Example'; status = 'untested'; ids = @{ ABCJ01 = @{ status = 'in-game' } }
                code = 'e' * 64; versions = @{ 'ABCE01-0' = [ordered]@{ dol = 'f' * 64; data = '1' * 64 } } }
        }
    }
}

function Write-Package($Info, [string]$Rid) {
    $path = Join-Path $root "WiiCompiled-SDK-$Rid.zip"
    [IO.File]::Delete($path)
    $zip = [IO.Compression.ZipFile]::Open($path, [IO.Compression.ZipArchiveMode]::Create)
    try {
        $files = @{ 'runtime/CMakeLists.txt' = 'x' * 1000 }
        if ($Info) { $files['sdk-info.json'] = ConvertTo-Json -InputObject $Info -Depth 10 }
        foreach ($name in $files.Keys) {
            $writer = [IO.StreamWriter]::new($zip.CreateEntry($name).Open())
            try { $writer.Write($files[$name]) } finally { $writer.Dispose() }
        }
    } finally { $zip.Dispose() }
    if ($Info) { return 1000 + $files['sdk-info.json'].Length }
}

function Write-Manifest([string]$Rids) {
    & (Join-Path $PSScriptRoot 'Write-SdkManifest.ps1') -PackageRoot $root -Version '0.10.0-nightly.7' `
        -Commit ('c' * 40) -Rids $Rids
}

# stands in for the real gh, with releases kept in memory.
function global:gh {
    $global:LASTEXITCODE = 0
    $releases = $global:fakeGh.Releases
    $tag = [string]$args[2]
    $global:fakeGh.Calls.Add($args -join ' ')
    switch ("$($args[0]) $($args[1])") {
        'release list' {
            $list = foreach ($name in $releases.Keys) {
                @{ tagName = $name; isDraft = $releases[$name].Draft; isPrerelease = $releases[$name].Prerelease }
            }
            ConvertTo-Json -InputObject @($list) -Compress
        }
        'release view' {
            $assets = @(foreach ($name in $releases[$tag].Files.Keys) { @{ name = $name } })
            ConvertTo-Json -InputObject @{ isPrerelease = $releases[$tag].Prerelease; assets = $assets } -Compress -Depth 5
        }
        'release create' {
            if ($releases.Contains($tag)) { $global:LASTEXITCODE = 1; return }
            $files = @{}
            foreach ($value in $args) {
                if ([IO.Path]::IsPathRooted($value)) { $files[[IO.Path]::GetFileName($value)] = [IO.File]::ReadAllText($value) }
            }
            $releases[$tag] = @{ Draft = $false; Prerelease = $args -ccontains '--prerelease'; Files = $files }
        }
        'release upload' { $releases[$tag].Files['sdk.json'] = [IO.File]::ReadAllText($args[3]) }
        'release download' {
            $folder = $args[[Array]::IndexOf($args, '--dir') + 1]
            [IO.File]::WriteAllText((Join-Path $folder 'sdk.json'), $releases[$tag].Files['sdk.json'])
        }
        'release delete' { $releases.Remove($tag) }
        default { throw "Unexpected gh call: $args" }
    }
}

function Add-Release([string]$Tag, [bool]$Prerelease, [bool]$Draft = $false) {
    $global:fakeGh.Releases[$Tag] = @{ Draft = $Draft; Prerelease = $Prerelease; Files = @{ 'sdk.json' = '{}' } }
}

# returns the calls that changed something.
function Publish([string]$Tag, [string]$Rids) {
    [IO.File]::WriteAllText((Join-Path $root 'sdk.json'), "{`"version`":`"$($Tag.Substring(1))`"}")
    $global:fakeGh.Calls.Clear()
    & (Join-Path $PSScriptRoot 'Publish-Release.ps1') -Tag $Tag -ArtifactRoot $root -Rids $Rids | Out-Null
    return @($global:fakeGh.Calls | Where-Object { $_ -match '^release (create|upload|delete|edit) ' })
}

function Get-FileNames([string]$Tag) { return @($global:fakeGh.Releases[$Tag].Files.Keys | Sort-Object) }

try {
    [IO.Directory]::CreateDirectory($root) | Out-Null

    # --- sdk.json.
    $installedSize = Write-Package (New-Info 'win-x64') 'win-x64'
    Write-Manifest ''
    $json = [IO.File]::ReadAllText((Join-Path $root 'sdk.json'))
    $manifest = $json | ConvertFrom-Json
    $windows = $manifest.platforms.'win-x64'
    $zip = Get-Item -LiteralPath (Join-Path $root 'WiiCompiled-SDK-win-x64.zip')
    Assert-Equal @($manifest.PSObject.Properties.Name) @('schema', 'version', 'commit', 'published', 'minWiiWizard',
        'guestAbi', 'buildId', 'netplay', 'games', 'platforms') 'Fields of sdk.json'
    Assert-Equal @($windows.file, $windows.size, $windows.installedSize, $windows.sha256, $windows.shared.glue) @(
        $zip.Name, $zip.Length, $installedSize,
        (Get-FileHash -LiteralPath $zip.FullName -Algorithm SHA256).Hash.ToLowerInvariant(), ('a' * 64)) 'Windows SDK'
    Assert-Equal @($manifest.games.ABC.versions.'ABCE01-0'.data, $manifest.games.ABC.ids.ABCJ01.status) `
        @(('1' * 64), 'in-game') 'Games'
    if ($json -notmatch '"published":\s*"\d{4}-\d\d-\d\dT\d\d:\d\d:\d\dZ"') { throw 'sdk.json has no UTC date.' }

    # platforms may have their own fingerprints and key order, but not their own games.
    $linux = New-Info 'linux-x64'
    $linux.shared.runtime = '2' * 64
    $games = $linux.games
    $linux.games = [ordered]@{ ABC = $games.ABC; SNC = $games.SNC }
    Write-Package $linux 'linux-x64' | Out-Null
    Write-Manifest 'win-x64,linux-x64'
    $manifest = [IO.File]::ReadAllText((Join-Path $root 'sdk.json')) | ConvertFrom-Json
    Assert-Equal @($manifest.platforms.PSObject.Properties.Name) @('win-x64', 'linux-x64') 'Two platforms'
    Assert-Equal $manifest.platforms.'linux-x64'.shared.runtime ('2' * 64) 'Linux fingerprint'

    foreach ($case in @(
        @('version', '0.10.0', 'expected'), @('commit', ('0' * 40), 'expected'), @('rid', 'osx-x64', 'was built for'),
        @('schema', 2, 'unknown schema'), @('guestAbi', 15, 'disagrees'), @('buildId', ('0' * 64), 'disagrees'),
        @('netplay', ('0' * 64), 'disagrees'), @('minWiiWizard', '0.2.0', 'disagrees'),
        @('games', @{ ABC = $games.ABC }, 'disagrees'), @('netplay', '', 'invalid hash')
    )) {
        $bad = New-Info 'linux-x64'
        $bad[$case[0]] = $case[1]
        Write-Package $bad 'linux-x64' | Out-Null
        Assert-Refused { Write-Manifest 'win-x64,linux-x64' } $case[2] "A wrong $($case[0])"
    }
    $bad = New-Info 'linux-x64'
    $bad.Remove('games')
    Write-Package $bad 'linux-x64' | Out-Null
    Assert-Refused { Write-Manifest 'win-x64,linux-x64' } "no 'games'" 'A package without games'
    Write-Package $null 'linux-x64' | Out-Null
    Assert-Refused { Write-Manifest 'win-x64,linux-x64' } 'no sdk-info.json' 'A package without sdk-info.json'
    Write-Manifest 'win-x64'
    Assert-Refused { Write-Manifest 'win-x64,osx-arm64' } 'missing' 'A missing package'

    # --- Publishing.
    $setup = 'WiiCompiled-Setup.exe', 'WiiCompiled-Setup-x86_64.AppImage', 'WiiCompiled-Setup-aarch64.AppImage',
        'WiiCompiled-Setup.pkg', 'WiiCompiled-Setup-macos.run'
    foreach ($name in $setup) { [IO.File]::WriteAllText((Join-Path $root $name), 'setup') }
    $sdk = 'WiiCompiled-SDK-win-x64.zip', 'sdk.json'
    $stable = "v$(Get-PinnedVersion)"
    $releases = $global:fakeGh.Releases

    Add-Release 'v0.9.15' $false
    Add-Release $stable $false $true
    foreach ($number in 1..11) { Add-Release "$stable-nightly.$number" $true }

    # the setup files are in the folder too, and must not end up in a nightly.
    Publish "$stable-nightly.12" | Out-Null
    Assert-Equal $releases["$stable-nightly.12"].Prerelease $true 'A nightly is a pre-release'
    Assert-Equal (Get-FileNames "$stable-nightly.12") ($sdk | Sort-Object) 'Files of a nightly'
    Assert-Equal $releases['nightly'].Prerelease $true 'The pointer is a pre-release'
    Assert-Equal $releases['nightly'].Files['sdk.json'] $releases["$stable-nightly.12"].Files['sdk.json'] 'The pointer'
    Assert-Equal @($releases.Keys | Where-Object { $_ -like '*-nightly.*' }) `
        @(3..12 | ForEach-Object { "$stable-nightly.$_" }) 'Ten nightlies are kept'
    Assert-Equal @($releases.Contains('v0.9.15'), $releases.Contains('nightly')) @($true, $true) 'Other releases are kept'

    $pointer = $releases['nightly'].Files['sdk.json']
    Assert-Equal @(Publish "$stable-nightly.12").Count 0 'Changes by a rerun of a nightly'
    $releases["$stable-nightly.11"].Files['sdk.json'] = "{`"version`":`"$($stable.Substring(1))-nightly.11`"}"
    Assert-Equal @(Publish "$stable-nightly.11").Count 0 'Changes by a rerun of an older nightly'
    Assert-Equal $releases['nightly'].Files['sdk.json'] $pointer 'The pointer never goes back'
    $releases['nightly'].Files.Remove('sdk.json')
    Publish "$stable-nightly.12" | Out-Null
    Assert-Equal $releases['nightly'].Files['sdk.json'] $pointer 'A lost pointer is restored'
    Publish "$stable-nightly.13" | Out-Null
    Assert-Equal $releases['nightly'].Files['sdk.json'] $releases["$stable-nightly.13"].Files['sdk.json'] 'The moved pointer'

    # the other platforms are in the folder as well, and only go out once they are chosen.
    $rids = 'win-x64', 'linux-x64', 'linux-arm64', 'osx-arm64', 'osx-x64'
    foreach ($rid in $rids) { Write-Package (New-Info $rid) $rid | Out-Null }
    Publish "$stable-nightly.14" | Out-Null
    Assert-Equal (Get-FileNames "$stable-nightly.14") ($sdk | Sort-Object) 'Files while only Windows is published'
    Write-Manifest ($rids -join ',')
    $manifest = [IO.File]::ReadAllText((Join-Path $root 'sdk.json')) | ConvertFrom-Json
    Assert-Equal @($manifest.platforms.PSObject.Properties.Name) $rids 'Every platform in sdk.json'
    Publish "$stable-nightly.15" ($rids -join ',') | Out-Null
    Assert-Equal (Get-FileNames "$stable-nightly.15") (@($rids | ForEach-Object { "WiiCompiled-SDK-$_.zip" }) +
        'sdk.json' | Sort-Object) 'Files of every platform'
    [IO.File]::Delete((Join-Path $root 'WiiCompiled-SDK-osx-x64.zip'))
    Assert-Refused { Publish "$stable-nightly.16" 'win-x64,osx-x64' } 'missing' 'Publishing a platform that failed'
    Assert-Equal $releases.Contains("$stable-nightly.16") $false 'A release without all of its platforms'

    # the draft of an interrupted run is replaced.
    $changes = @(Publish $stable)
    Assert-Equal @($releases[$stable].Draft, $releases[$stable].Prerelease) @($false, $false) 'A stable release is full'
    Assert-Equal (Get-FileNames $stable) (@($setup) + $sdk | Sort-Object) 'Files of a stable release'
    Assert-Equal $changes.Count 2 'Changes by a stable release'
    Assert-Equal ($changes[0] -ceq "release delete $stable --yes") $true 'The tag of a draft is kept'
    Assert-Equal ($changes[1] -like '* --notes-start-tag v0.9.15') $true 'Notes start at the last stable release'
    Assert-Equal @(Publish $stable).Count 0 'Changes by a rerun of a stable release'

    Assert-Refused { Publish "$stable-beta.1" } 'is refused' 'Publishing a beta tag'
    Assert-Equal $global:fakeGh.Calls.Count 0 'Calls for a refused tag'
} finally {
    Remove-Item -LiteralPath Function:\gh
    Remove-Variable -Name fakeGh -Scope Global
    if ([IO.Directory]::Exists($root)) { [IO.Directory]::Delete($root, $true) }
}
Write-Host 'Release checks passed: tags, platforms, sdk.json and publishing.'
