#requires -Version 7.2
# Synthetic end-of-session and retry records. No driver or hardware access.
[CmdletBinding()]
param([Parameter(Mandatory)][string]$Output)
$ErrorActionPreference = 'Stop'
$folder = (New-Item -ItemType Directory -Path $Output).FullName
function New-LimitTrace([string]$Kind, [int]$Tx, [int]$Rx, [int]$Retired) {
    $q0 = $Tx + $Rx + 2 * $Retired
    $commands = 1 + 2 * $Retired
    "AX211 mapped $Kind tx=$Tx rx=$Rx commands=$commands retired=$Retired vectors=3 q0=$q0 ivar=8 alive=1 ack=$q0"
}
function New-LimitExchanges([int]$Count) {
    foreach ($n in 1..$Count) {
        $ticket = $n * 65536
        $old = 1 + ((5 + $n) % 31)
        $next = 1 + ($old % 31)
        New-LimitTrace renew $ticket ($ticket - 1) $n
        foreach ($side in 0,1) {
            "AX211 renewal endpoint=$side epoch=1 ticket=$ticket old=$old new=$next"
        }
        New-LimitTrace receive $ticket $ticket $n
    }
}
$start = New-LimitTrace open 0 0 0
$limit = New-LimitTrace exhausted 2031616 2031615 30
$end = New-LimitTrace close 2031616 2031615 30
$clean = 'PASS: Mapped send limit interrupted upload. Clean inbox, no rediscovery and no replay.'
$decline = 'PASS: Fresh mapped session declined the first offer. No files retained.'
$retry = 'PASS: Fresh discovery and consent. Both original names and hashes matched.'
$first = @($start; New-LimitExchanges 30; 'PASS: Mapped delivery 1. Both files matched on the original link.')
$second = @($start; $decline; New-LimitExchanges 2; $retry; New-LimitTrace close 180000 180001 2)
$valid = $first + @($limit,$end,$clean) + $second
$samples = @{ good=0; invalid=0 }
function Test-LimitSample([string]$Name, [string[]]$Lines, [switch]$Pass) {
    $path = Join-Path $folder "$Name.log"
    [IO.File]::WriteAllLines($path, $Lines)
    try {
        $trace = & "$PSScriptRoot/read-mapped-log.ps1" -Log $path -MinimumFrames 171634 -RequireRouting -Exhausted
        $changes = & "$PSScriptRoot/read-renewal-log.ps1" -Log $path -Minimum 2 -Exhausted
    } catch {
        if ($Pass -or $_.Exception.Message -notmatch '^(Mapped |Unexpected (queue|exhaustion)|Expected at least)') { throw }
        ++$samples.invalid
        return
    }
    if (!$Pass -or $trace.limit.sent -ne 2031616 -or $trace.limit.commands -ne 61 -or
        $trace.limit.retired -ne 30 -or $trace.limit.completedBeforeStop -ne 1 -or
        $trace.retired -ne 2 -or $trace.sent -ne 180000 -or $trace.received -ne 180001 -or
        $changes.local -ne 2 -or $changes.peer -ne 2 -or $changes.peerBeforeRejection -ne 30) {
        throw "Wrong result in $Name."
    }
    ++$samples.good
}
Test-LimitSample valid $valid -Pass
Test-LimitSample missing ($valid -cne $limit)
Test-LimitSample missingStop ($valid -cne $end)
Test-LimitSample cleanup ($valid -cne $clean)
Test-LimitSample noDecline ($valid -cne $decline)
Test-LimitSample noRetry ($valid -cne $retry)
Test-LimitSample noDelivery ($valid -cnotlike 'PASS: Mapped delivery *')
Test-LimitSample replay ($valid -creplace 'delivery 1','delivery 2')
Test-LimitSample noSecondClose $valid[0..($valid.Count - 2)]
Test-LimitSample afterStop ($first + @($limit,(New-LimitTrace close 2031616 2031616 30),$clean) + $second)
Test-LimitSample early ($first + @((New-LimitTrace exhausted 2031615 2031615 30),$end,$clean) + $second)
Test-LimitSample doubleLimit ($first + @($limit,$limit,$end,$clean) + $second)
Test-LimitSample missingFinalId ($valid -cnotlike 'AX211 renewal endpoint=0 *ticket=1966080 *')
Test-LimitSample staleQueue ($valid -creplace 'old=31 new=1','old=31 new=7')
Test-LimitSample missingPeer ($valid -cnotlike 'AX211 renewal endpoint=1 *ticket=131072 *')
Test-LimitSample outOfOrder ($first + @($limit,$end,$decline,$clean) + $second)
if ($samples.good -ne 1 -or $samples.invalid -ne 15) { throw 'Missing limit samples.' }
Write-Output 'PASS: one full queue cycle with a new session and 15 invalid traces.'
