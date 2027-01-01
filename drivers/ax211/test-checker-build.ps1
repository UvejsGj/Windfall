#requires -Version 7.2
# Build and inspect the user-mode checker without starting it or querying a PC.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Output,
    [string]$SdkRoot = "${env:ProgramFiles(x86)}\Windows Kits\10",
    [string]$VisualStudioRoot,
    [string]$ReferenceChecker
)
$ErrorActionPreference = 'Stop'
$build = "$PSScriptRoot/build.ps1"
$target = [IO.Path]::GetFullPath($Output, $PWD.Path)
if (Test-Path -LiteralPath $target) { throw 'Choose a fresh checker test directory.' }
$settings = @{Output=$target; SdkRoot=$SdkRoot; VisualStudioRoot=$VisualStudioRoot}
$conflicts = 'ProbeCallbacksOnly','MappedHostOnly','IntelRadioOnly','IntelObserveOnly','BuildReceiveDriver',
    'BuildStartupLibrary','BuildControllerLibrary','BuildPhysicalLibrary','BuildLifecycleLibrary',
    'PrepareProbeSubmission','ProbeLinkRoot','FirmwareFixture','PnvmFixture','SanitizeHostTests'
foreach ($flag in $conflicts) {
    $option = @{$flag=if ($flag -in 'ProbeLinkRoot','FirmwareFixture','PnvmFixture') { $target } else { $true }}
    try {
        & $build -CheckerOnly @settings @option
        throw "Accepted incompatible option $flag."
    } catch {
        if ($_.Exception.Message -notmatch '^(Choose one host test target|Checker-only builds do not run tests)') { throw }
    }
    if (Test-Path -LiteralPath $target) { throw "Rejected $flag after creating output." }
}
& $build -CheckerOnly @settings
$items = @(Get-ChildItem -LiteralPath $target -Force)
if ($items.Count -ne 2 -or (Compare-Object @('check.obj','WindfallAx211Check.exe') $items.Name) -or
    ($items | Where-Object { $_.PSIsContainer -or !$_.Length -or ($_.Attributes -band [IO.FileAttributes]::ReparsePoint) })) {
    throw 'Unexpected checker-only output.'
}
$hash = (Get-FileHash -LiteralPath "$target/WindfallAx211Check.exe").Hash
if ($ReferenceChecker -and $hash -cne (Get-FileHash -LiteralPath $ReferenceChecker).Hash) {
    throw 'The inventory checker differs from the reference build.'
}
Write-Output "PASS: checker only, $($conflicts.Count) conflicting options rejected, SHA-256 $hash"
