#requires -Version 7.2
# Reject substitutions before generating a key. Only touches fresh test folders.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string] $Build,
    [Parameter(Mandatory)][string] $WdkRoot
)
$ErrorActionPreference = 'Stop'
$root = (New-Item -ItemType Directory -Path "$Build\reject-$([guid]::NewGuid())").FullName
$sys = 'WindfallAx211.sys'
$inf = 'WindfallAx211.inf'
foreach ($case in 'changed-image','changed-inf','receive-image') {
    $sample = (New-Item -ItemType Directory -Path "$root\$case").FullName
    Copy-Item -LiteralPath "$Build\$inf" -Destination $sample
    $expected = $sys
    if ($case -eq 'receive-image') {
        Copy-Item -LiteralPath "$Build\receive-lab\WindfallAx211Rx.sys" -Destination "$sample\$sys"
    } else {
        Copy-Item -LiteralPath "$Build\$sys" -Destination $sample
        if ($case -eq 'changed-inf') { $expected = $inf }
        [IO.File]::AppendAllText("$sample\$expected", 'x')
    }
    try {
        & "$PSScriptRoot\prepare-lab-probe.ps1" -Build $sample -WdkRoot $WdkRoot -Output "$sample\out"
        throw "Incorrectly accepted $case."
    } catch {
        if ($_.Exception.Message -ne "Unrecognized identity probe input $expected. Stopping before signing.") { throw }
    }
    if ((Test-Path -LiteralPath "$sample\out\lab-public.cer") -or
        (Test-Path -LiteralPath "$sample\out\lab.json")) {
        throw "Unexpected signing output for $case."
    }
}
Write-Output 'PASS: rejected altered SYS, altered INF and substituted receive driver before signing.'
