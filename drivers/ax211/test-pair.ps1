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
$script:cases = 0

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
    if (!$Expected -and ($result -notcontains 'SCD queue v3/reply v2 and TX flush v2/reply v1. No DMA retirement observed.' -or
                         $result -notcontains 'LAR 1, Wi-Fi MCC API 1, multi-MCC 0, 11ax MCC 1. Metadata only.')) {
        throw 'Unexpected queue or regulatory capabilities in the pinned image.'
    }
    if (!$Expected -and ($result -notcontains 'MAC v2 and link v2. Station version unlisted. Physical setup disabled.' -or
                         $result -notcontains 'NVM reply v4 and MCC reply v6. No live channel permissions checked.')) {
        throw 'Unexpected station or channel metadata in the pinned firmware.'
    }
    if (!$Expected -and $result -notcontains 'Offline copy verified: 13944 loader bytes and 58 runtime sections.') {
        throw 'Startup copy was not verified.'
    }
    if (!$Expected -and $result -notcontains 'Verified 8 calibration payloads across 4 candidates, 54824 bytes in memory.') {
        throw 'Calibration copies were not verified.'
    }
    ++$script:cases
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

function Test-SavedReplies {
    param([int]$Expected, [byte[]]$First, [byte[]]$Second, [string]$Message, [switch]$Identity,
          [byte[]]$Completion)
    $created = [Collections.Generic.List[string]]::new()
    try {
        $bodies = $First,$Second
        if ($Completion) { $bodies += ,$Completion }
        foreach ($body in $bodies) {
            $path = Join-Path ([IO.Path]::GetTempPath()) ([IO.Path]::GetRandomFileName())
            $stream = [IO.File]::Open($path, 'CreateNew', 'Write', 'None')
            try {
                $created.Add($path)
                $stream.Write($body, 0, $body.Length)
            } finally { $stream.Dispose() }
        }
        if ($Completion) {
            $result = & $exe --inspect-calibration $fw $pn $created[0] $created[1] $created[2]
        } elseif ($Identity) {
            $result = & $exe --inspect-identity $fw $pn $created[0] $created[1]
        } else {
            $result = & $exe --inspect-channel $created[0] $created[1]
        }
        if ($LASTEXITCODE -ne $Expected -or $result -notcontains $Message) {
            throw "Unexpected offline report. $LASTEXITCODE $result"
        }
        if ($Identity -or $Completion) {
            $expectedLines = if ($Completion -and $result[1] -eq 'Image types and one calibration profile match the supplied records.') { 3 } else { 2 }
            if ($result.Count -ne $expectedLines -or
                $result[0] -cne 'Unauthenticated snapshots only. No profile applied. Physical startup disabled.') {
                throw 'Unexpected output or missing identity warning.'
            }
        } elseif ($Expected -ne 5 -and $result -notcontains 'Unauthenticated snapshots only. Physical transmission remains disabled.') {
            throw 'Missing offline-only warning.'
        }
        ++$script:cases
    } finally {
        foreach ($path in $created) { [IO.File]::Delete($path) }
    }
}

$nv = [byte[]]::new(468)
$mc = [byte[]]::new(44)
$nv[8] = $nv[12] = $nv[16] = $nv[20] = 1
$nv[24] = $mc[16] = 6
$nv[48] = 11
$mc[40] = 9
$nv[49] = $mc[41] = 1
Test-SavedReplies 6 $nv $mc 'No specific regional code in the reply.'
$mc[4] = 83
$mc[5] = 85
Test-SavedReplies 6 $nv $mc 'Regional source is missing, a query or inconclusive.'
$mc[12] = 5
Test-SavedReplies 0 $nv $mc 'Channel 6 offline flags. NVM 0000010B (6 entries), MCC 00000109 (6 entries).'
$nv[48] = 9
Test-SavedReplies 6 $nv $mc 'Legacy NVM check flags no initiation of radiation. Review the current rules.'
$nv[48] = 11
$mc[40] = 1
Test-SavedReplies 6 $nv $mc 'Active channel flag missing.'
$mc[0] = 2
Test-SavedReplies 6 $nv $mc 'Regional profile unavailable or inconclusive.'
$bad = 'Missing or malformed offline reply bodies. No channel decision.'
Test-SavedReplies 5 $nv $mc[0..42] $bad
Test-SavedReplies 5 ($nv + 0) $mc $bad
Test-SavedReplies 5 $mc $nv $bad

# Six synthetic, address-redacted files. Exercise the same bounded
# reader and argument validation that a saved lab trace would use.
function Test-SavedQueue([int]$Expected, [string]$Issued, [string]$Confirmed, [string]$Message) {
    $created = [Collections.Generic.List[string]]::new()
    try {
        foreach ($body in $add,$allocated,$flush,$flushed,$remove,$removed) {
            $path = Join-Path ([IO.Path]::GetTempPath()) ([IO.Path]::GetRandomFileName())
            $stream = [IO.File]::Open($path, 'CreateNew', 'Write', 'None')
            try {
                $created.Add($path)
                $stream.Write($body, 0, $body.Length)
            } finally { $stream.Dispose() }
        }
        $files = $created.ToArray()
        $lines = & $exe --inspect-retirement $Issued $Confirmed @files
        if ($LASTEXITCODE -ne $Expected -or $lines -notcontains $Message -or
            $lines -notcontains 'Offline records only. DMA retirement unverified. Never reuse buffers based on this result.') {
            throw "Incorrect queue observation. $LASTEXITCODE $lines"
        }
        ++$script:cases
    } finally {
        foreach ($path in $created) { [IO.File]::Delete($path) }
    }
}
$add = [byte[]]::new(44)
([byte[]](23,5,4,0,36,0,0,3)).CopyTo($add,0)
$add[12] = 8
$add[24] = 4
$allocated = [byte[]](12,0,0,0,23,5,4,0,7,0,0,0,240,255,0,0)
$flush = [byte[]](30,1,5,0,8,0,0,2,3,0,0,0,1,0,0,0)
$flushed = [byte[]]::new(140)
([byte[]](136,0,0,0,30,1,5,0,3,0,1,0,0,0,7,0,240,255,240,255)).CopyTo($flushed,0)
$remove = $add.Clone()
$remove[2] = 6
$remove[8] = 1
$remove[24] = 0
$removed = [byte[]](4,0,0,0,23,5,6,0)
Test-SavedQueue 0 65536 65536 'Queue records agree. Capture origin and timing remain unverified.'
Test-SavedQueue 6 65536 0 'Some sends are unconfirmed.'
Test-SavedQueue 6 65535 65535 'The final pointer disagrees with the submission count.'
Test-SavedQueue 6 0 0 'No submissions to verify.'
foreach ($badCount in '00','-1','0x10','65537','9999999999999999999') {
    Test-SavedQueue 5 $badCount 0 'Expected full per-queue counts with 0 <= confirmed <= issued <= 65536.'
}
Test-SavedQueue 5 1 2 'Expected full per-queue counts with 0 <= confirmed <= issued <= 65536.'
$allocated[10] = 1
Test-SavedQueue 5 65536 65536 'Missing, unsupported or mismatched queue allocation.'
$allocated[10] = 0
$flushed[16] = 239
Test-SavedQueue 6 65536 65536 'The flush advanced the read pointer. Frames may have been discarded.'
$flushed[16] = 240
$remove[12] = 4
Test-SavedQueue 5 65536 65536 'Missing, unsupported or mismatched queue removal.'
$remove[12] = 8
$removed = [byte[]](12,0,0,0,23,5,6,0,7,0,0,0,240,255,0,0)
Test-SavedQueue 6 65536 65536 'REMOVE has a payload. This differs from the header-only simulation.'
$flushed = [byte[]]($flushed + 0)
Test-SavedQueue 5 65536 65536 'Missing, unsupported or mismatched flush records.'

# Synthetic report and ALIVE only. Exercise all four calibration records
# without storing firmware or SKU values in the repository or logs.
$stream = [IO.File]::OpenRead($pn)
try {
    $cal = [byte[]]::new(55208)
    if ($stream.Length -ne $cal.Length -or $stream.Read($cal,0,$cal.Length) -ne $cal.Length -or
        [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($cal)) -ne
        '7340883F82BF6151C7494B32C73AEFC690817B1FD3F67C39FD54070AC8F30345') {
        throw 'Calibration fixture changed.'
    }
} finally { $stream.Dispose() }
$report = [byte[]]::new(32)
$words = @(32,2,0x7a708086,0x00948086,0x11,0x370,0x10d000,0)
[Buffer]::BlockCopy([int[]]$words,0,$report,0,32)
$alive = [byte[]]::new(152)
$alive[0] = 148
$alive[4] = 1
$alive[8] = 0xfe
$alive[9] = 0xca
$profiles = 0
$completion = [byte[]]@(8,0,0,0,254,12,0,128,0,0,0,0)
for ($p = 0; $p -lt $cal.Length; $p += 8 + (($length + 3) -band -4)) {
    $length = [BitConverter]::ToUInt32($cal,$p + 4)
    if ([BitConverter]::ToUInt32($cal,$p) -ne 64) { continue }
    if ($length -ne 12) { throw 'Unexpected SKU length.' }
    [Buffer]::BlockCopy($cal,$p + 8,$alive,124,12)
    Test-SavedReplies 0 $report $alive 'Image types and one calibration profile match the supplied records.' -Identity
    Test-SavedReplies 0 $report $alive 'PNVM completion reports zero status. Session association unverified.' -Completion $completion
    $sof = $report.Clone()
    $sof[20] = 0x30
    $sof[21] = 4
    Test-SavedReplies 6 $sof $alive 'Calibration declaration only. Controller type differs from the firmware image.' -Identity
    Test-SavedReplies 6 $sof $alive 'Calibration declaration only. Controller type differs from the firmware image.' -Completion $completion
    ++$profiles
}
if ($profiles -ne 4) { throw 'Unexpected calibration profile count.' }
$badCompletion = 'Missing or malformed PNVM completion v1 record.'
Test-SavedReplies 5 $report $alive $badCompletion -Completion $completion[0..10]
Test-SavedReplies 5 $report $alive $badCompletion -Completion ($completion + 0)
foreach ($offset in 0,2,4,5,7,8,9,10,11) {
    $wrong = $completion.Clone()
    $bit = if ($offset -eq 7) { 64 } else { 1 }
    $wrong[$offset] = $wrong[$offset] -bxor $bit
    if ($offset -lt 8) {
        Test-SavedReplies 5 $report $alive $badCompletion -Completion $wrong
    } else {
        Test-SavedReplies 6 $report $alive 'PNVM completion reports nonzero status. No hardware conclusion.' -Completion $wrong
    }
}
foreach ($offset in 127,131,135) {
    $wrong = $alive.Clone()
    $wrong[$offset] = $wrong[$offset] -bxor 128
    Test-SavedReplies 6 $report $wrong 'No unique calibration match for this identity and all three SKU words.' -Identity
}
$badReport = 'Missing or malformed identity report.'
$badAlive = 'Missing or malformed ALIVE v6 record.'
Test-SavedReplies 5 $report[0..30] $alive $badReport -Identity
Test-SavedReplies 5 ($report + 0) $alive $badReport -Identity
Test-SavedReplies 5 $report $alive[0..150] $badAlive -Identity
Test-SavedReplies 5 $report ($alive + 0) $badAlive -Identity
foreach ($offset in 0,4,8,12,16,28) {
    $wrong = $report.Clone()
    $wrong[$offset] = $wrong[$offset] -bxor 1
    Test-SavedReplies 5 $wrong $alive $badReport -Identity
}
foreach ($offset in 20,26) {
    $wrong = $report.Clone()
    $wrong[$offset] = $wrong[$offset] -bxor 16
    Test-SavedReplies 6 $wrong $alive 'Controller or radio type outside the pinned pair.' -Identity
}
foreach ($offset in 0,2,4,5,7,8) {
    $wrong = $alive.Clone()
    $bit = if ($offset -eq 2) { 1 } else { 64 }
    $wrong[$offset] = $wrong[$offset] -bxor $bit
    Test-SavedReplies 5 $report $wrong $badAlive -Identity
}
[Array]::Clear($alive,124,12)
Test-SavedReplies 5 $report $alive $badAlive -Identity
Write-Output "PASS: $script:cases offline checker cases. No driver or hardware required."
