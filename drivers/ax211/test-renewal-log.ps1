#requires -Version 7.2
# Keep synthetic logs separate from actual transfer evidence.
[CmdletBinding()]
param([Parameter(Mandatory)][string]$Output)
$ErrorActionPreference = 'Stop'
$folder = (New-Item -ItemType Directory -Path $Output).FullName
$reader = Join-Path $PSScriptRoot 'read-renewal-log.ps1'
function Test-RenewalLogCase([string]$Name, [string[]]$Lines, [int]$Minimum, [bool]$Valid) {
    $file = Join-Path $folder "$Name.log"
    [IO.File]::WriteAllLines($file, $Lines)
    $accepted = $true
    try {
        $result = & $reader -Log $file -Minimum $Minimum
    } catch {
        if ($Valid -or $_.Exception.Message -notmatch '^(Expected at least|Unexpected queue or ticket|Malformed renewal)') {
            throw
        }
        $accepted = $false
    }
    if ($Valid -ne $accepted) { throw "Unexpected result for $Name." }
    if ($Valid -and ($result.local -ne $Minimum -or $result.peer -ne $Minimum)) {
        throw "Wrong count for $Name."
    }
}
$a = 'AX211 renewal endpoint=0 epoch=1 ticket=65536 old=7 new=8'
$b = 'AX211 renewal endpoint=1 epoch=1 ticket=65536 old=7 new=8'
$c = 'AX211 renewal endpoint=0 epoch=1 ticket=131072 old=8 new=9'
Test-RenewalLogCase small @('Round 1/1') 0 $true
Test-RenewalLogCase both @($a,'member . (directory)',$b) 1 $true
Test-RenewalLogCase missing @($a) 1 $false
Test-RenewalLogCase short @($a,$b) 2 $false
Test-RenewalLogCase duplicate @($a,$b,$a) 1 $false
Test-RenewalLogCase skipped @($b,$c) 1 $false
Test-RenewalLogCase truncated @($a,$b,'AX211 renewal') 1 $false
Test-RenewalLogCase stale @($a.Replace('epoch=1','epoch=2'),$b) 1 $false
Test-RenewalLogCase malformed @($a.Replace('65536','065536'),$b) 1 $false
Test-RenewalLogCase endpoint @($a.Replace('endpoint=0','endpoint=2'),$b) 1 $false
Test-RenewalLogCase queue @($a.Replace('new=8','new=7'),$b) 1 $false
Test-RenewalLogCase old @($a.Replace('old=7','old=6'),$b) 1 $false
Test-RenewalLogCase ticket @($a.Replace('65536','65535'),$b) 1 $false
$lap = foreach ($side in 1,0) {
    $previous = 7
    foreach ($n in 1..32) {
        $next = if ($previous -eq 31) { 1 } else { $previous + 1 }
        "AX211 renewal endpoint=$side epoch=1 ticket=$($n * 65536) old=$previous new=$next"
        $previous = $next
    }
}
Test-RenewalLogCase wrap $lap 32 $true
Write-Output 'PASS: 14 queue renewal log checks.'
