#requires -Version 7.2
# Validate only the harness summary lines. Interleaved radio traces are diagnostic.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Log,
    [Parameter(Mandatory)][ValidateSet('repeated','large','stress','sustained','file-cases')][string]$Mode,
    [ValidateRange(1,50)][int]$Rounds
)
$ErrorActionPreference = 'Stop'
if (($Mode -eq 'repeated') -ne $PSBoundParameters.ContainsKey('Rounds')) {
    throw 'Specify -Rounds only for repeated transfers.'
}
$lengths = @(switch ($Mode) {
    repeated { @(3MB + 19) * $Rounds }
    large    { 10MB; 50MB; 100MB }
    stress   { 100MB; 500MB; 1GB }
    sustained { @(1GB) * 5 }
    file-cases { 0; 13192; 169803776 }
})
$lines = @(Get-Content -LiteralPath $Log | Where-Object { $_ -cmatch '^(PASS:|Round )' })
$index = 0
function Assert-TransferLine([string]$Expected, [int]$At) {
    if ($lines[$At] -cne $Expected) {
        throw "Unexpected or missing summary at position $At in $Log. Expected $Expected"
    }
}
Assert-TransferLine 'PASS: Interrupted upload left no files.' ($index++)
if ($Mode -notin 'repeated','file-cases') {
    Assert-TransferLine 'PASS: Receiver disconnected at 1 MiB. Rediscovered peer.' ($index++)
    Assert-TransferLine 'PASS: Missing final response was not success. Rediscovered peer.' ($index++)
}
Assert-TransferLine 'PASS: Declined transfer.' ($index++)
Assert-TransferLine 'PASS: 65537 bytes identical.' ($index++)

$measurements = foreach ($n in 1..$lengths.Count) {
    Assert-TransferLine "Round $n/$($lengths.Count)" ($index++)
    if ($Mode -eq 'file-cases') {
        $files = @(1,10,8)[$n - 1]
        $bytes = $lengths[$n - 1]
        Assert-TransferLine "PASS: selection $n, files=$files, bytes=$bytes. Names, lengths and SHA-256 matched." ($index++)
    } else {
        $bytes = $lengths[$n - 1] + 200001
        Assert-TransferLine "PASS: Rust and .NET transferred $bytes bytes across two files in both directions. SHA-256 matched." ($index++)
    }
    if ($lines[$index++] -cnotmatch "^Round $n completed in ([0-9]+) ms\.$") {
        throw "Missing or incorrect timer for round $n in $Log."
    }
    if ($Mode -eq 'file-cases') {
        [pscustomobject]@{ round = $n; files = $files; fileBytes = $bytes; elapsedMs = [long]$Matches[1] }
    } else {
        [pscustomobject]@{ round = $n; pairBytes = $bytes; elapsedMs = [long]$Matches[1] }
    }
}
if ($index -ne $lines.Count) { throw "Unexpected extra transfer results in $Log." }
$measurements
