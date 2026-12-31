#requires -Version 7.2
# Synthetic summaries only. No helper process or device.
[CmdletBinding()]
param([Parameter(Mandatory)][string]$Output)
$ErrorActionPreference = 'Stop'
$folder = (New-Item -ItemType Directory -Path $Output).FullName
$open = 'AX211 mapped open tx=0 rx=0 commands=1 retired=0 vectors=3 q0=0 ivar=8 alive=1 ack=0'
$close = 'AX211 mapped close tx=23 rx=19 commands=1 retired=0 vectors=3 q0=42 ivar=8 alive=1 ack=42'
$withdrawn = 'PASS: Confirmed channel withdrawal during upload. No files retained.'
$fresh = 'PASS: Fresh discovery and consent. Both original names and hashes matched.'
$good = @($open, $close, $withdrawn, $open, $fresh, $close)
$samples = @{ valid=0; invalid=0 }
function Test-InterruptionSample([string]$Name, [string[]]$Lines, [switch]$Portable, [switch]$Valid) {
    $path = Join-Path $folder "$Name.log"
    [IO.File]::WriteAllLines($path, $Lines)
    try {
        $trace = & "$PSScriptRoot/read-interruption-log.ps1" -Log $path -Mode withdrawal -Mapped:(!$Portable)
    } catch {
        if ($Valid -or $_.Exception.Message -notmatch '^Interruption ') { throw }
        ++$samples.invalid
        return
    }
    $count = if ($Portable) { 0 } else { 2 }
    if (!$Valid -or $trace.summaries -ne 2 -or $trace.sessions -ne $count -or $trace.sent -ne $count * 23 -or
        $trace.received -ne $count * 19 -or $trace.acknowledged -ne $count * 42) { throw "Bad result in $Name." }
    ++$samples.valid
}
Test-InterruptionSample valid $good -Valid
Test-InterruptionSample portable $good[2,4] -Portable -Valid
Test-InterruptionSample noCallbacks $good[2,4]
Test-InterruptionSample wrongMode $good -Portable
Test-InterruptionSample reversed $good[4,2] -Portable
Test-InterruptionSample missingClose $good[0..4]
Test-InterruptionSample replay ($good + $good)
Test-InterruptionSample retryBeforeCleanup $good[0,1,3,2,4,5]
Test-InterruptionSample missingRetry $good[0,1,2,4,5]
Test-InterruptionSample doubleConsent $good[0,1,2,3,4,4,5]
Test-InterruptionSample missingVector ($good -creplace 'vectors=3','vectors=2')
Test-InterruptionSample falseAck ($good -creplace 'ack=42','ack=41')
Test-InterruptionSample falseQueue ($good -creplace 'q0=42','q0=43')
Test-InterruptionSample inactive ($good -creplace 'rx=19','rx=0')
Test-InterruptionSample stale ($good -creplace 'open tx=0','open tx=1')
Test-InterruptionSample tooLarge ($good -creplace 'tx=23 rx=19','tx=65536 rx=19' -creplace '=42','=65555')
Test-InterruptionSample malformed ($good -creplace 'commands=1','commands=01')
Test-InterruptionSample renewal ($good + 'AX211 renewal endpoint=0 epoch=1 ticket=65536 old=7 new=8')
Test-InterruptionSample failed ($good + 'Integrated test failed at 12')
if ($samples.valid -ne 2 -or $samples.invalid -ne 17) { throw 'Missing interruption log tests.' }
Write-Output 'PASS: two complete and 17 invalid interruption traces.'

# Small repeated transfers do not necessarily reach a queue boundary.
$rounds = "$folder/repeated.log"
[IO.File]::WriteAllLines($rounds, [string[]]@($open,$close,$open,'Round 1/1','Round 1 completed in 50 ms.',$close))
$trace = & "$PSScriptRoot/read-mapped-log.ps1" -Log $rounds -MinimumFrames 18 -RequireRouting -Rounds 1
if ($trace.acknowledged -ne 42 -or $trace.retired -ne 0) { throw 'Wrong short transfer counts.' }
foreach ($wrong in 2, 50) {
    try {
        $null = & "$PSScriptRoot/read-mapped-log.ps1" -Log $rounds -MinimumFrames 18 -RequireRouting -Rounds $wrong
        throw 'Accepted wrong round count.'
    } catch { if ($_.Exception.Message -notmatch '^Mapped ') { throw } }
}
Write-Output 'PASS: short mapped repeat and two wrong round counts.'
