#requires -Version 7.2
# Test only the file selection log reader. The summaries are synthetic.
[CmdletBinding()]
param([Parameter(Mandatory)][string]$Output)
$ErrorActionPreference = 'Stop'
$folder = (New-Item -ItemType Directory -Path $Output).FullName
$lines = @(
    'PASS: Interrupted upload left no files.'
    'PASS: Declined transfer.'
    'PASS: 65537 bytes identical.'
    'Round 1/3'
    'PASS: selection 1, files=1, bytes=0. Names, lengths and SHA-256 matched.'
    'Round 1 completed in 71 ms.'
    'Round 2/3'
    'PASS: selection 2, files=10, bytes=13192. Names, lengths and SHA-256 matched.'
    'Round 2 completed in 97 ms.'
    'Round 3/3'
    'PASS: selection 3, files=8, bytes=169803776. Names, lengths and SHA-256 matched.'
    'Round 3 completed in 22000 ms.'
)
$read = "$PSScriptRoot/read-transfer-log.ps1"
$good = Join-Path $folder 'complete.log'
[IO.File]::WriteAllLines($good, $lines)
$sample = @(& $read -Log $good -Mode file-cases)
if ($sample.Count -ne 3 -or ($sample.files -join ',') -cne '1,10,8' -or
    ($sample.fileBytes -join ',') -cne '0,13192,169803776' -or
    ($sample.elapsedMs -join ',') -cne '71,97,22000') { throw 'Incomplete file selection evidence.' }

function Assert-InvalidSelectionLog([string]$Name, [string[]]$Records) {
    $path = Join-Path $folder "$Name.log"
    [IO.File]::WriteAllLines($path, $Records)
    try {
        $null = & $read -Log $path -Mode file-cases
        throw "Accepted invalid evidence for $Name."
    } catch {
        if ($_.Exception.Message -notmatch '^(Unexpected or missing summary|Missing or incorrect timer|Unexpected extra transfer results)') { throw }
    }
}
Assert-InvalidSelectionLog 'missing-decline' $lines[0,2,3,4,5,6,7,8,9,10,11]
Assert-InvalidSelectionLog 'missing-empty' $lines[0,1,2,6,7,8,9,10,11]
Assert-InvalidSelectionLog 'wrong-size' ($lines -creplace 'bytes=0','bytes=1')
Assert-InvalidSelectionLog 'missing-file' ($lines -creplace 'files=10','files=9')
Assert-InvalidSelectionLog 'stale' ($lines -creplace 'selection 3','selection 2')
Assert-InvalidSelectionLog 'changed-result' ($lines -creplace 'SHA-256 matched','SHA-256 mismatch')
Assert-InvalidSelectionLog 'timer' ($lines -creplace '22000 ms','-1 ms')
Assert-InvalidSelectionLog 'truncated' $lines[0..10]
Assert-InvalidSelectionLog 'duplicate' ($lines + $lines[10])
Write-Output 'PASS: three file selections and nine invalid transfer logs. Offline only.'
