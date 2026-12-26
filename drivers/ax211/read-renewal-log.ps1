#requires -Version 7.2
# A transfer run uses one pair of RAM radios, starting on queue 7.
# Verify the entire sequence for each side independently of interleaving.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Log,
    [Parameter(Mandatory)][ValidateRange(0,2147483647)][int]$Minimum
)
$ErrorActionPreference = 'Stop'
$counts = [long[]]@(0, 0)
$pattern = '^AX211 renewal endpoint=([01]) epoch=1 ticket=([1-9][0-9]*) old=([1-9][0-9]?) new=([1-9][0-9]?)$'
foreach ($line in [IO.File]::ReadLines((Get-Item -LiteralPath $Log).FullName)) {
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
if ($counts[0] -lt $Minimum -or $counts[1] -lt $Minimum) {
    throw "Expected at least $Minimum renewals per endpoint in $Log."
}
[pscustomobject]@{
    local = $counts[0]
    peer = $counts[1]
    minimumPerEndpoint = $Minimum
}
