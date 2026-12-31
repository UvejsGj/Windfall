#requires -Version 7.2
# A transfer run uses one pair of RAM radios, starting on queue 7.
# Verify the entire sequence for each side independently of interleaving.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Log,
    [Parameter(Mandatory)][ValidateRange(0,2147483647)][int]$Minimum,
    [switch]$Rejected,
    [switch]$Exhausted
)
$ErrorActionPreference = 'Stop'
$counts = [long[]]@(0, 0)
$split = $false
$priorPeer = 0L
if ($Rejected -and $Exhausted) { throw 'Choose one restart reason.' }
$pattern = '^AX211 renewal endpoint=([01]) epoch=1 ticket=([1-9][0-9]*) old=([1-9][0-9]?) new=([1-9][0-9]?)$'
foreach ($line in [IO.File]::ReadLines((Get-Item -LiteralPath $Log).FullName)) {
    if ($line -ceq 'PASS: Mapped send limit interrupted upload. Clean inbox, no rediscovery and no replay.') {
        if (!$Exhausted -or $split -or $counts[0] -ne 30) { throw "Unexpected exhaustion boundary in $Log." }
        $priorPeer = $counts[1]
        $counts[0] = $counts[1] = 0L
        $split = $true
        continue
    }
    if ($line -ceq 'PASS: Queue renewal rejected during upload. Clean inbox, no rediscovery and no replay.') {
        # The peer may already have renewed while the local first ADD failed.
        # The new helper starts both ticket sequences at zero. Never give the
        # fresh transfer credit for a queue on the rejected link.
        if (!$Rejected -or $split -or $counts[0]) { throw "Unexpected rejection boundary in $Log." }
        $priorPeer = $counts[1]
        $counts[1] = 0
        $split = $true
        continue
    }
    if ($line -notmatch 'AX211 renewal') { continue }
    if ($line -cnotmatch $pattern) { throw "Malformed renewal in $Log." }
    $side = [int]$Matches[1]
    $expected = $counts[$side] + 1
    $old = 1 + ((6 + $counts[$side]) % 31)
    if ([long]$Matches[2] -ne $expected * 65536L -or
        [int]$Matches[3] -ne $old -or [int]$Matches[4] -ne 1 + ($old % 31)) {
        throw "Unexpected queue or ticket on endpoint $side at renewal $expected in $Log."
    }
    $counts[$side] = $expected
}
if (($Rejected -or $Exhausted) -and !$split) { throw "Missing rejection boundary in $Log." }
if ($counts[0] -lt $Minimum -or $counts[1] -lt $Minimum) {
    throw "Expected at least $Minimum renewals per endpoint in $Log."
}
[pscustomobject]@{
    local = $counts[0]
    peer = $counts[1]
    minimumPerEndpoint = $Minimum
    peerBeforeRejection = $priorPeer
}
