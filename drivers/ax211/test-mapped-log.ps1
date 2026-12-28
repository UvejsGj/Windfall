#requires -Version 7.2
# Synthetic traces only. Never place these in a file transfer log.
[CmdletBinding()]
param([Parameter(Mandatory)][string]$Output)
$ErrorActionPreference = 'Stop'
$folder = (New-Item -ItemType Directory -Path $Output).FullName
$open = 'AX211 mapped open tx=0 rx=0 commands=1 retired=0'
$loop = 'AX211 mapped close tx=125 rx=128 commands=1 retired=0'
$start = 'Round 1/3'
$renew = 'AX211 mapped renew tx=65536 rx=31000 commands=3 retired=1'
$receive = 'AX211 mapped receive tx=67000 rx=65536 commands=3 retired=1'
$finish = 'Round 3 completed in 580 ms.'
$close = 'AX211 mapped close tx=85000 rx=81000 commands=3 retired=1'
$valid = @($open,$loop,$open,$start,$renew,$receive,$finish,$close)
$samples = @{complete = 0; invalid = 0}
function Test-MappedSample([string]$Name, [string[]]$Lines, [bool]$Pass = $false, [switch]$Rejected, [switch]$RequireVectors, [switch]$RequireRouting) {
    $path = Join-Path $folder "$Name.log"
    [IO.File]::WriteAllLines($path, $Lines)
    try {
        $trace = & "$PSScriptRoot/read-mapped-log.ps1" -Log $path -MinimumFrames 75000 -Rejected:$Rejected -RequireVectors:$RequireVectors -RequireRouting:$RequireRouting
    } catch {
        if ($Pass -or $_.Exception.Message -notmatch '^Mapped ') { throw }
        ++$samples.invalid
        return
    }
    if (!$Pass -or $trace.rejected -ne [bool]$Rejected -or $trace.sent -ne 85000 -or $trace.received -ne 81000 -or
        $trace.retired -ne 1 -or $trace.commands -ne 3) { throw "Incorrect evidence in $Name." }
    if ($RequireVectors -and ($trace.vectors -ne 3 -or $trace.q0 -ne 166002)) { throw "Missing vector counts in $Name." }
    if ($RequireRouting -and ($trace.ivarWrites -ne 8 -or $trace.alive -ne 1 -or
        $trace.acknowledged -ne 166002)) { throw "Missing routing counts in $Name." }
    ++$samples.complete
}
Test-MappedSample valid $valid $true
Test-MappedSample truncated $valid[0..6]
Test-MappedSample missing $valid[0,1,2,3,5,6,7]
Test-MappedSample duplicate $valid[0,1,2,3,4,4,5,6,7]
Test-MappedSample ignored $valid[0,1,2,3,4,6,7]
Test-MappedSample restart $valid[0,1,2,3,4,7,0,5,6,7]
Test-MappedSample late $valid[0,1,3,2,4,5,6,7]
Test-MappedSample early $valid[0,1,2,3,4,5,7,6]
Test-MappedSample failed ($valid + 'Integrated test failed at 1')
Test-MappedSample malformed ($valid -replace 'commands=3','commands=03')
Test-MappedSample wrongTicket ($valid -replace 'tx=65536','tx=65535')
Test-MappedSample wrongRx ($valid -replace 'rx=65536','rx=65535')
Test-MappedSample wrongRetired ($valid -replace 'retired=1','retired=2')
Test-MappedSample wrongCommand ($valid -replace 'commands=3','commands=2')
Test-MappedSample stale ($valid -replace 'tx=67000','tx=65000')
Test-MappedSample tooShort ($valid -replace 'rx=81000','rx=74999')
Test-MappedSample skipped ($valid -replace 'tx=85000','tx=131073')
$denied = $renew.Replace(' renew ', ' rejected ')
$ended = $renew.Replace(' renew ', ' close ')
$clean = 'PASS: Queue renewal rejected during upload. Clean inbox, no rediscovery and no replay.'
$fresh = 'PASS: Fresh discovery and consent. Both original names and hashes matched.'
$recovery = @($open,$denied,$ended,$clean,$open,$renew,$receive,$fresh,$close)
Test-MappedSample recovery $recovery $true -Rejected
Test-MappedSample unmarked $recovery[0,2,3,4,5,6,7,8] -Rejected
Test-MappedSample replay ($recovery -replace 'close tx=65536','close tx=65537') -Rejected
Test-MappedSample unsolicited $recovery[0,1,2,4,3,5,6,7,8] -Rejected
Test-MappedSample noConsent $recovery[0,1,2,3,4,5,6,8] -Rejected
Test-MappedSample openAfterReject $recovery[0,1,3,4,5,6,7,8] -Rejected
Test-MappedSample wrongMode $recovery
$three = @("$open vectors=3 q0=0","$loop vectors=3 q0=253","$open vectors=3 q0=0",$start,
    "$renew vectors=3 q0=96538","$receive vectors=3 q0=132538",$finish,"$close vectors=3 q0=166002")
Test-MappedSample vectors $three $true -RequireVectors
Test-MappedSample vectorRetry @($three[0],"$denied vectors=3 q0=96538","$ended vectors=3 q0=96538",
    $clean,$three[2],$three[4],$three[5],$fresh,$three[7]) $true -RequireVectors -Rejected
Test-MappedSample absent $valid -RequireVectors
Test-MappedSample loseVector ($three -replace ' vectors=3 q0=253','')
Test-MappedSample wrongVector ($three -replace 'vectors=3','vectors=1') -RequireVectors
Test-MappedSample staleVector ($three -replace 'q0=166002','q0=166001') -RequireVectors
Test-MappedSample missingRenewals ($three -replace 'q0=96538','q0=96536') -RequireVectors
Test-MappedSample carriedOver @($three[0],"$denied vectors=3 q0=96538","$ended vectors=3 q0=96538",
    $clean,"$open vectors=3 q0=96538",$three[4],$three[5],$fresh,$three[7]) -RequireVectors -Rejected
$routed = $three -replace 'q0=(\d+)$','q0=$1 ivar=8 alive=1 ack=$1'
Test-MappedSample routed $routed $true -RequireRouting
Test-MappedSample routedRetry @($routed[0],"$denied vectors=3 q0=96538 ivar=8 alive=1 ack=96538",
    "$ended vectors=3 q0=96538 ivar=8 alive=1 ack=96538",$clean,$routed[2],$routed[4],$routed[5],$fresh,$routed[7]) $true -RequireRouting -Rejected
Test-MappedSample noRoutes $three -RequireRouting
Test-MappedSample noVectors $valid -RequireRouting
Test-MappedSample lostRoutes ($routed -replace ' ivar=8 alive=1 ack=253','')
Test-MappedSample partial ($routed -replace 'ivar=8','ivar=7') -RequireRouting
Test-MappedSample duplicateBoot ($routed -replace 'alive=1','alive=2') -RequireRouting
Test-MappedSample missingAck ($routed -replace 'ack=166002','ack=166001') -RequireRouting
Test-MappedSample staleAck ($routed -replace 'ack=0','ack=253') -RequireRouting
if ($samples.complete -ne 6 -or $samples.invalid -ne 35) { throw 'Incomplete mapped trace fixtures.' }
Write-Output "PASS: $($samples.complete) complete and $($samples.invalid) invalid callback traces."
