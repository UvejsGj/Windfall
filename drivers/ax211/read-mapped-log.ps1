#requires -Version 7.2
# Check the callback endpoint independently of the portable queue trace.
# Only for the large and stress profiles, each with three complete round trips.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Log,
    [Parameter(Mandatory)][ValidateRange(1,2147483647)][long]$MinimumFrames
)
$ErrorActionPreference = 'Stop'
$pattern = '^AX211 mapped (open|renew|receive|close) tx=(0|[1-9]\d*) rx=(0|[1-9]\d*) commands=([1-9]\d*) retired=(0|[1-9]\d*)$'
$session = 0
$active = $started = $finished = $false
$tx = $rx = $renewals = $received = 0L
foreach ($line in [IO.File]::ReadLines((Get-Item -LiteralPath $Log).FullName)) {
    if ($line -cmatch '^Round 1/3$') {
        if ($session -ne 2 -or !$active -or $started) { throw 'Mapped start outside the file session.' }
        $started = $true
    }
    if ($line -cmatch '^Round 3 completed in [0-9]+ ms\.$') {
        if (!$started -or !$active -or $finished) { throw 'Mapped finish outside the file session.' }
        $finished = $true
    }
    if ($line -match 'Integrated test failed') { throw 'Mapped callback assertion failed.' }
    if ($line -notmatch 'AX211 mapped') { continue }
    if ($line -cnotmatch $pattern) { throw 'Mapped trace is malformed.' }
    $eventName = $Matches[1]
    $sent, $taken, $commands, $retired = [long]$Matches[2], [long]$Matches[3], [long]$Matches[4], [long]$Matches[5]
    if ($eventName -eq 'open') {
        if ($active -or $session -ge 2 -or $sent -or $taken) { throw 'Mapped open is unexpected.' }
        $session++
        $active = $true
        $tx = $rx = $renewals = $received = 0L
    }
    if (!$active -or $sent -lt $tx -or $taken -lt $rx) { throw 'Mapped counters are stale.' }
    $tx = $sent
    $rx = $taken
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
        if (!$tx -or !$rx -or ($renewals -and $tx -le 65536L * $renewals)) {
            throw 'Mapped close before both directions completed.'
        }
        $active = $false
    }
}
if ($session -ne 2 -or $active -or !$finished -or !$renewals -or !$received -or
    $tx -lt $MinimumFrames -or $rx -lt $MinimumFrames) { throw 'Mapped transfer evidence is incomplete.' }
[pscustomobject]@{ sent = $tx; received = $rx; retired = $renewals; commands = $commands }
