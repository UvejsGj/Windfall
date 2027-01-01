#requires -Version 7.2
# Offline SDK build regression. Never launch the physical observation program.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Output,
    [string]$SdkRoot = "${env:ProgramFiles(x86)}\Windows Kits\10",
    [string]$VisualStudioRoot,
    [switch]$SanitizeHostTests
)
$ErrorActionPreference = 'Stop'
$target = [IO.Path]::GetFullPath($Output, $PWD.Path)
if (Test-Path -LiteralPath $target) { throw 'Choose a fresh observer test directory.' }
$settings = @{ SdkRoot=$SdkRoot; VisualStudioRoot=$VisualStudioRoot }
$build = "$PSScriptRoot/build.ps1"
$conflicts = 'ProbeCallbacksOnly','MappedHostOnly','IntelRadioOnly','CheckerOnly','BuildReceiveDriver',
    'BuildStartupLibrary','BuildControllerLibrary','BuildPhysicalLibrary','BuildLifecycleLibrary',
    'PrepareProbeSubmission','ProbeLinkRoot','FirmwareFixture','PnvmFixture'
foreach ($flag in $conflicts) {
    $option = @{$flag=if ($flag -in 'ProbeLinkRoot','FirmwareFixture','PnvmFixture') { $target } else { $true }}
    try {
        & $build -IntelObserveOnly @settings -Output $target @option
        throw "Accepted incompatible option $flag."
    } catch {
        if ($_.Exception.Message -notlike 'Choose one host test target*') { throw }
    }
    if (Test-Path -LiteralPath $target) { throw "Rejected $flag after creating output." }
}

$null = New-Item -ItemType Directory -Path $target
$checks = foreach ($name in 'first','second') {
    $dest = Join-Path $target $name
    $asan = $name -eq 'first' -and $SanitizeHostTests
    $lines = @(& $build -IntelObserveOnly @settings -Output $dest -SanitizeHostTests:$asan)
    if (@($lines -cmatch '^PASS: 64 capability sizes, operation modes, counter bounds and 21 inconsistent samples\. Offline only\.$').Count -ne 1 + [int]$asan) {
        throw 'Missing or inconsistent synthetic observation evidence.'
    }
    $files = @(Get-ChildItem -LiteralPath $dest -Recurse -Force -File)
    if ($files | Where-Object { $_.Extension -in '.sys','.inf','.inx','.cab','.cat' -or $_.Name -eq 'WindfallIntelRadio.exe' }) {
        throw 'Unexpected driver or scan-capable diagnostic in observer output.'
    }
    (Get-FileHash -LiteralPath "$dest/WindfallIntelObserve.exe").Hash
}
if ($checks.Count -ne 2 -or $checks[0] -cne $checks[1]) { throw 'Observer builds differ.' }
Write-Output "PASS: two identical SDK-only observer builds and $($conflicts.Count) refused combinations. SHA-256 $($checks[0])"
