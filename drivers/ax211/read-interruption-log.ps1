#requires -Version 7.2
# Only short upload interruptions. Large transfers have their own queue trace.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Log,
    [Parameter(Mandatory)][ValidateSet('withdrawal','reply-loss','confirmation-loss','recovery')][string]$Mode,
    [switch]$Mapped
)
$ErrorActionPreference = 'Stop'
$fresh = 'PASS: Fresh discovery and consent. Both original names and hashes matched.'
$plan = @(switch ($Mode) {
    withdrawal {
        'open'; 'close'
        'PASS: Confirmed channel withdrawal during upload. No files retained.'
        'open'; $fresh; 'close'
    }
    reply-loss {
        'open'; 'close'; 'open'
        'PASS: TX reply expired during upload. Clean inbox, automatic rediscovery and no replay.'
        'PASS: New offer declined on the recovered link. No files retained.'
        $fresh; 'close'
    }
    confirmation-loss {
        'open'; 'close'; 'open'
        'PASS: Final confirmation lost after commit. Sender unconfirmed, automatic rediscovery and no replay.'
        'PASS: New offer declined. Exactly one copy of each committed file, both hashes matched.'
        'close'
    }
    recovery {
        foreach ($fault in 'Missing','BeforeReady','Exit','Cancel','Close','Connect','Timeout') {
            # Closing the session prevents a third helper from starting.
            'open'; 'close'
            if ($fault -ne 'Close') { 'open' }
            "PASS: Replacement $fault. No stale link, helper or replay."
            if ($fault -ne 'Close') { 'close' }
        }
    }
})
if (!$Mapped) { $plan = @($plan | Where-Object { $_ -clike 'PASS:*' }) }
$index = $sessions = $summaries = 0
$sent = $received = $acknowledged = 0L
$open = 'AX211 mapped open tx=0 rx=0 commands=1 retired=0 vectors=3 q0=0 ivar=8 alive=1 ack=0'
$close = '^AX211 mapped close tx=([1-9][0-9]{0,4}) rx=([1-9][0-9]{0,4}) commands=1 retired=0 vectors=3 q0=([1-9][0-9]{0,5}) ivar=8 alive=1 ack=([1-9][0-9]{0,5})$'
foreach ($line in [IO.File]::ReadLines((Get-Item -LiteralPath $Log).FullName)) {
    if ($line -match 'Integrated test failed|AX211 renewal') { throw 'Interruption callback or queue error.' }
    if ($line -match 'AX211 mapped') {
        if ($line -ceq $open) { $eventName = 'open' }
        elseif ($line -cmatch $close) {
            $eventName = 'close'
            $tx, $rx, $q0, $ack = [long]$Matches[1], [long]$Matches[2], [long]$Matches[3], [long]$Matches[4]
            if ($tx -ge 65536 -or $rx -ge 65536 -or $q0 -ne $tx + $rx -or $ack -ne $q0) {
                throw 'Interruption callback counts disagree.'
            }
            $sent += $tx
            $received += $rx
            $acknowledged += $ack
            ++$sessions
        } else { throw 'Interruption trace is malformed.' }
    } elseif ($line -match '^\s*PASS:') {
        $eventName = $line
        ++$summaries
    } else { continue }
    if ($index -ge $plan.Count -or $eventName -cne $plan[$index++]) {
        throw "Interruption evidence out of order for $Mode."
    }
}
if ($index -ne $plan.Count) { throw "Interruption evidence incomplete for $Mode." }
[pscustomobject]@{
    summaries = $summaries; sessions = $sessions; sent = $sent
    received = $received; acknowledged = $acknowledged
}
