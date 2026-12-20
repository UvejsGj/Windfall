# Optional local fixtures. Always use the offline path, even on invalid input.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Firmware,
    [Parameter(Mandatory)][string]$Pnvm,
    [string]$Checker = "$PSScriptRoot/bin/WindfallAx211Check.exe"
)
$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $false
$exe = (Get-Item -LiteralPath $Checker).FullName
$fw = (Get-Item -LiteralPath $Firmware).FullName
$pn = (Get-Item -LiteralPath $Pnvm).FullName

function Test-OfflinePair {
    param([int]$Expected, [string[]]$Files)
    $result = & $exe --inspect-pair @Files
    if ($LASTEXITCODE -ne $Expected) {
        throw "Expected $Expected, got $LASTEXITCODE. $result"
    }
    if (!$Expected -and !($result -like '*No profile selected*')) {
        throw 'Missing hardware limitation in checker output.'
    }
    if (!$Expected -and $result -notcontains 'PNVM also lists MAC 043 / RF 10D in 4 of 4 profiles.') {
        throw 'Unexpected SOF/GF calibration declarations.'
    }
    if (!$Expected -and $result -notcontains 'Offline layout: 15 LMAC, 17 UMAC, 26 paging sections, 1685196 payload bytes.') {
        throw 'Unexpected section layout for the pinned image.'
    }
    if (!$Expected -and $result -notcontains 'Firmware startup notification: ALIVE v6.') {
        throw 'Unexpected firmware startup notification for the pinned image.'
    }
    if (!$Expected -and $result -notcontains 'Firmware advertises the reset handshake. No reset issued.') {
        throw 'Missing reset capability in the pinned image.'
    }
    if (!$Expected -and $result -notcontains 'Offline packet formats match the simulator. No radio commands sent.') {
        throw 'Missing channel, queue, transmit or receive format check.'
    }
    if (!$Expected -and $result -notcontains 'Offline copy verified: 13944 loader bytes and 58 runtime sections.') {
        throw 'Startup copy was not verified.'
    }
}

Test-OfflinePair 0 @($fw, $pn)
Test-OfflinePair 1 @($fw)
Test-OfflinePair 5 @($pn, $fw)
$dummy = Join-Path ([IO.Path]::GetTempPath()) ([IO.Path]::GetRandomFileName())
Test-OfflinePair 5 @($dummy, $pn)
Test-OfflinePair 5 @($fw, $dummy)
foreach ($size in 1, 1737112, 55208) {
    # Only new, zero-filled files. The original fixtures stay untouched.
    $dummy = Join-Path ([IO.Path]::GetTempPath()) ([IO.Path]::GetRandomFileName())
    $stream = [IO.File]::Open($dummy, 'CreateNew', 'Write', 'None')
    try {
        try { $stream.SetLength($size) } finally { $stream.Dispose() }
        if ($size -in 1, 1737112) { Test-OfflinePair 5 @($dummy, $pn) }
        if ($size -in 1, 55208) { Test-OfflinePair 5 @($fw, $dummy) }
    } finally {
        [IO.File]::Delete($dummy)
    }
}
Write-Output 'PASS: 9 offline checker cases. No driver or hardware required.'
