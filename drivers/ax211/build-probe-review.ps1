#requires -Version 7.2
# Offline rebuild for a prospective publisher. No signing or live inventory.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$WdkRoot,
    [Parameter(Mandatory)][string]$Output,
    [Parameter(Mandatory)][string]$ProbeLinkRoot,
    [string]$OriginalSubmission,
    [string]$SdkRoot = "${env:ProgramFiles(x86)}\Windows Kits\10",
    [string]$VisualStudioRoot
)
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot/probe-review.ps1"
$wdk = (Get-WindfallRegularItem $WdkRoot $true).FullName
$neutral = (Get-WindfallRegularItem $ProbeLinkRoot $true).FullName
$dest = [IO.Path]::GetFullPath($Output, $PWD.Path)
$repo = (Get-Item -LiteralPath "$PSScriptRoot/../..").FullName
if ($neutral -notmatch '^[a-zA-Z]:\\' -or $neutral -match '(?i)^[a-z]:\\users\\' -or
    $neutral.StartsWith($env:USERPROFILE + '\', [StringComparison]::OrdinalIgnoreCase)) {
    throw 'Use a private, profile-neutral local directory for the temporary link inputs.'
}
if ($OriginalSubmission) {
    $retained = Read-WindfallProbeSubmission $OriginalSubmission
}
foreach ($path in $repo,$wdk,$OriginalSubmission) {
    if (!$path) { continue }
    $prefix = (Get-Item -LiteralPath $path).FullName.TrimEnd('\') + '\'
    if ($dest.StartsWith($prefix, [StringComparison]::OrdinalIgnoreCase)) {
        throw 'Choose a new review output outside the checkout, WDK and original submission.'
    }
}
$null = New-Item -ItemType Directory -Path $dest
function Get-ProbeSourceHashes {
    $hashes = [ordered]@{}
    foreach ($name in 'driver.c','session.h','probe.h','WindfallAx211.inx','build.ps1','prepare-probe.ps1',
            'probe-review.ps1','build-probe-review.ps1','verify-signed-probe.ps1','test-probe-submission.ps1',
            'test-probe-review.ps1','sdk-sign-tool.ps1') {
        $inputFile = Get-WindfallRegularItem "$PSScriptRoot/$name"
        # Compare the same repository text on LF and CRLF checkouts.
        $source = [IO.File]::ReadAllText($inputFile.FullName).Replace([string][char]13 + [char]10, [string][char]10)
        $hashes[$name] = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData([Text.Encoding]::UTF8.GetBytes($source)))
    }
    return $hashes
}
$inputs = Get-ProbeSourceHashes
$builds = [ordered]@{}
$toolRoots = @{SdkRoot=$SdkRoot; VisualStudioRoot=$VisualStudioRoot}
foreach ($name in 'first','second') {
    $run = Join-Path $dest $name
    $instrument = $name -eq 'first'
    & "$PSScriptRoot/build.ps1" @toolRoots -WdkRoot $wdk -Output $run -PrepareProbeSubmission -ProbeLinkRoot $neutral -SanitizeHostTests:$instrument *> "$dest/$name.log"
    $log = [IO.File]::ReadAllLines("$dest/$name.log")
    foreach ($pattern in '^PASS: identity probe callbacks, 64 power cycles, 128 simulated reads\. No driver loaded\.$',
            '^PASS: \d+ host checks, including 1000 simulated sleep/resume cycles\. No driver loaded\.$') {
        $hits = @($log -cmatch $pattern)
        if ($hits.Count -ne (1 + [int]$instrument) -or $hits[0] -cne $hits[-1]) {
            throw "Incomplete probe evidence in $name.log."
        }
    }
    if ($instrument -and $log -cnotcontains 'PASS: AddressSanitizer host tests') {
        throw 'Missing sanitized host test results.'
    }
    $builds[$name] = Read-WindfallProbeSubmission "$run/submission"
    & "$PSScriptRoot/test-probe-submission.ps1" -Submission "$run/submission" -SdkRoot $SdkRoot
    Write-Output "PASS: identity-only candidate $name."
}
Compare-WindfallProbeBuilds $builds.first $builds.second
& "$PSScriptRoot/test-probe-review.ps1" -Submission "$dest/first/submission" -Output "$dest/negative"
if ($OriginalSubmission) {
    Compare-WindfallProbeBuilds $retained $builds.first
    Write-Output 'PASS: the retained identity SYS and INF match the new build.'
}
if (($inputs | ConvertTo-Json -Compress) -cne ((Get-ProbeSourceHashes) | ConvertTo-Json -Compress)) {
    throw 'Probe sources changed during the review.'
}
$report = [ordered]@{
    schema = 1
    purpose = 'AX211 identity probe build comparison only'
    target = $builds.first.hardwareId
    architecture = 'Windows 11 x64'
    receipt = 'Unsigned local candidates'
    kernelTested = $false
    firmwareIncluded = $false
    installationApproved = $false
    matchingFiles = @($builds.first.members | Where-Object file -in 'WindfallAx211.sys','WindfallAx211.inf')
    retainedCompared = [bool]$OriginalSubmission
    sourceSha256Utf8Lf = $inputs
    firstCabSha256 = $builds.first.sha256
    secondCabSha256 = $builds.second.sha256
}
$report | ConvertTo-Json -Depth 5 | Set-Content -LiteralPath "$dest/review.json" -Encoding utf8
Write-Output 'PASS: two independently built probe SYS and INF files matched. No installation, submission or hardware access.'
