#requires -Version 7.2
# Check the callback endpoint independently of the portable queue trace.
# Large and stress use three round trips. Rejection requires a fresh session.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Log,
    [Parameter(Mandatory)][ValidateRange(1,2147483647)][long]$MinimumFrames,
    [switch]$Rejected,
    [switch]$RequireVectors,
    [switch]$RequireRouting,
    [ValidateRange(1,50)][int]$Rounds = 3,
    [switch]$Exhausted
)
$ErrorActionPreference = 'Stop'
$repeated = $PSBoundParameters.ContainsKey('Rounds')
$restart = $Rejected -or $Exhausted
if (($restart -and $repeated) -or ($Rejected -and $Exhausted)) { throw 'Mapped test modes conflict.' }
$pattern = '^AX211 mapped (open|renew|receive|rejected|exhausted|close) tx=(0|[1-9]\d*) rx=(0|[1-9]\d*) commands=([1-9]\d*) retired=(0|[1-9]\d*)(?: vectors=3 q0=(0|[1-9]\d*)(?: ivar=8 alive=1 ack=(0|[1-9]\d*))?)?$'
$deliveries = 0
$declined = $false
$cleanup = if ($Exhausted) {
    'PASS: Mapped send limit interrupted upload. Clean inbox, no rediscovery and no replay.'
} else {
    'PASS: Queue renewal rejected during upload. Clean inbox, no rediscovery and no replay.'
}
$success = 'PASS: Fresh discovery and consent. Both original names and hashes matched.'
$vectors = $routing = $null
$session = 0
$active = $started = $finished = $denied = $cleared = $false
$tx = $rx = $renewals = $received = 0L
foreach ($line in [IO.File]::ReadLines((Get-Item -LiteralPath $Log).FullName)) {
    if ($Exhausted -and $line -cmatch '^PASS: Mapped delivery ([1-9][0-9]?)\. Both files matched on the original link\.$') {
        if ($session -ne 1 -or !$active -or $denied -or [int]$Matches[1] -ne $deliveries + 1 -or $deliveries -ge 11) {
            throw 'Mapped original delivery sequence is incorrect.'
        }
        ++$deliveries
        continue
    }
    if ($Exhausted -and $line -ceq 'PASS: Fresh mapped session declined the first offer. No files retained.') {
        if (!$started -or !$active -or $declined -or $finished) { throw 'Mapped decline out of order.' }
        $declined = $true
        continue
    }
    if ($Exhausted -and $line -match '^PASS:' -and $line -cnotin $cleanup,$success) {
        throw 'Mapped unexpected limit summary.'
    }
    if ($restart -and $line -ceq $cleanup) {
        if (!$denied -or $session -ne 1 -or $active -or $cleared) { throw 'Mapped rejection was not closed.' }
        $cleared = $true
    }
    if (!$restart -and $line -ceq "Round 1/$Rounds") {
        if ($session -ne 2 -or !$active -or $started) { throw 'Mapped start outside the file session.' }
        $started = $true
    }
    if ((!$restart -and $line -cmatch "^Round $Rounds completed in [0-9]+ ms\.$") -or
        ($restart -and $line -ceq $success)) {
        if (!$started -or !$active -or $finished -or ($Exhausted -and !$declined)) { throw 'Mapped finish outside the file session.' }
        $finished = $true
    }
    if ($line -match 'Integrated test failed') { throw 'Mapped callback assertion failed.' }
    if ($line -notmatch 'AX211 mapped') { continue }
    if ($line -cnotmatch $pattern) { throw 'Mapped trace is malformed.' }
    $eventName = $Matches[1]
    $sent, $taken, $commands, $retired = [long]$Matches[2], [long]$Matches[3], [long]$Matches[4], [long]$Matches[5]
    $hasVectors = $Matches.ContainsKey(6)
    if ($null -eq $vectors) { $vectors = $hasVectors }
    if ($vectors -ne $hasVectors -or ($RequireVectors -and !$vectors)) {
        throw 'Mapped vector evidence missing or inconsistent.'
    }
    if ($vectors) {
        $q0 = [long]$Matches[6]
        if ($q0 -ne $sent + $taken + 2L * $retired) { throw 'Mapped interrupt count disagrees.' }
    }
    $hasRouting = $Matches.ContainsKey(7)
    if ($null -eq $routing) { $routing = $hasRouting }
    if ($routing -ne $hasRouting -or ($RequireRouting -and !$routing)) {
        throw 'Mapped post-reset route evidence missing or inconsistent.'
    }
    if ($routing -and [long]$Matches[7] -ne $q0) { throw 'Mapped hardware acknowledgements disagree.' }
    if ($eventName -eq 'open') {
        if ($active -or $session -ge 2 -or $sent -or $taken) { throw 'Mapped open is unexpected.' }
        $session++
        if ($restart -and $session -eq 2) {
            if (!$cleared) { throw 'Mapped retry preceded cleanup.' }
            $started = $true
        }
        $active = $true
        $tx = $rx = $renewals = $received = 0L
    }
    if (!$active -or $sent -lt $tx -or $taken -lt $rx) { throw 'Mapped counters are stale.' }
    if ($denied -and $session -eq 1 -and ($eventName -ne 'close' -or $tx -ne $sent -or $rx -ne $taken)) {
        throw 'Mapped traffic continued after rejection.'
    }
    $tx = $sent
    $rx = $taken
    if ($eventName -eq 'exhausted') {
        if (!$Exhausted -or $session -ne 1 -or !$deliveries -or $tx -ne 31L * 65536 -or
            $renewals -ne 30 -or !$routing -or $rx -lt [math]::Ceiling($deliveries * 384MB / 2346.0)) {
            throw 'Mapped send limit is inconsistent.'
        }
        $denied = $true
        $limit = [ordered]@{ sent=$tx; received=$rx; retired=$retired; commands=$commands
            acknowledged=$q0; completedBeforeStop=$deliveries }
    }
    if ($eventName -eq 'rejected') {
        if (!$Rejected -or $session -ne 1 -or $tx -ne 65536 -or $renewals) { throw 'Mapped unexpected rejection.' }
        $denied = $true
        $renewals++
    }
    if ($eventName -eq 'renew') {
        $renewals++
        if ($tx -ne 65536L * $renewals) { throw 'Mapped send boundary is incorrect.' }
    }
    if ($eventName -eq 'receive') {
        $received++
        if ($rx -ne 65536L * $received) { throw 'Mapped receive boundary is incorrect.' }
    }
    if ($retired -ne $renewals -or $commands -ne 1 + 2 * $renewals -or $commands -gt 61 -or
        $tx -gt 65536L * ($renewals + 1) -or $rx -ge 65536L * ($received + 1)) {
        throw 'Mapped publication, retirement or receive counts disagree.'
    }
    if ($eventName -eq 'close') {
        if (!$tx -or !$rx -or ($renewals -and $tx -le 65536L * $renewals -and !($denied -and $session -eq 1))) {
            throw 'Mapped close before both directions completed.'
        }
        $active = $false
    }
}
# Short repeats can finish before the first 65,536-frame boundary. All
# observed boundaries must still be accounted for, even in these runs.
if ($session -ne 2 -or $active -or !$finished -or (!$repeated -and (!$renewals -or !$received)) -or
    $tx -lt $MinimumFrames -or $rx -lt $MinimumFrames) { throw 'Mapped transfer evidence is incomplete.' }
$result = [ordered]@{ sent = $tx; received = $rx; retired = $renewals; commands = $commands; rejected = $denied }
if ($vectors) { $result.vectors = 3; $result.q0 = $q0 }
if ($routing) { $result.ivarWrites = 8; $result.alive = 1; $result.acknowledged = $q0 }
if ($Exhausted) { $result.limit = $limit }
[pscustomobject]$result
