#requires -Version 7.2
# Generate two local identity records. Every invocation uses the offline mode.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Checker,
    [Parameter(Mandatory)][string]$Output
)
$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $false
$folder = (New-Item -ItemType Directory -Path $Output).FullName
$original = Join-Path $folder 'first.bin'
$second = Join-Path $folder 'second.bin'
$words = [int[]]@(32,2,0x7a708086,0x00948086,0x11,0x370,0x10d000,0)
$report = [byte[]]::new(32)
[Buffer]::BlockCopy($words,0,$report,0,32)
[IO.File]::WriteAllBytes($original,$report)
$valid = 'Probe v2. MAC type 037, RF type 10D. Radio inactive in report. SKU unknown.'
$bad = 'Missing or malformed inactive v2 probe report.'
$differ = 'Stop. Saved chip revision fields differ.'
$other = 'Stop. Chip types differ from the identity target.'
$results = @{ accepted=0; refused=0 }
function Test-SavedProbe([int]$Code,[string]$Last,[string[]]$Paths) {
    $lines = @(& $Checker --inspect-probe @Paths)
    $equal = $Code -eq 0 -and $Paths.Count -eq 2
    if ($LASTEXITCODE -ne $Code -or $lines.Count -ne 2 + [int]$equal -or
        $lines[0] -cne 'Saved probe data only. Origin and hardware operation are unverified.' -or
        $lines[-1] -cne $Last -or ($equal -and $lines[1] -cne 'Both saved reports agree on the full revision fields.')) {
        throw "Unexpected offline probe result $LASTEXITCODE. $lines"
    }
    if ($Code -eq 0) { ++$results.accepted } else { ++$results.refused }
}
Test-SavedProbe 0 $valid @($original)
Test-SavedProbe 5 $bad @($original,$second)
[IO.File]::WriteAllBytes($second,$report)
Test-SavedProbe 0 $valid @($original,$second)
foreach ($size in 0..31 + @(33,48)) {
    $partial = [byte[]]::new($size)
    [Array]::Copy($report,$partial,[Math]::Min(32,$size))
    [IO.File]::WriteAllBytes($second,$partial)
    Test-SavedProbe 5 $bad @($second)
}
foreach ($bit in 0..255) {
    $changed = $report.Clone()
    $offset = $bit -shr 3
    $changed[$offset] = $changed[$offset] -bxor (1 -shl ($bit % 8))
    [IO.File]::WriteAllBytes($second,$changed)
    if ($bit -lt 160 -or $bit -ge 224) {
        Test-SavedProbe 5 $bad @($original,$second)
    } elseif ($bit -in 164..175 -or $bit -in 204..215) {
        Test-SavedProbe 6 $other @($original,$second)
    } else {
        Test-SavedProbe 6 $differ @($original,$second)
    }
}
foreach ($offset in 20,24) {
    foreach ($fill in 0,255) {
        $changed = $report.Clone()
        foreach ($n in 0..3) { $changed[$offset + $n] = $fill }
        [IO.File]::WriteAllBytes($second,$changed)
        Test-SavedProbe 5 $bad @($second)
    }
}
# One record alone can have a different stepping. Two records must agree.
$step = $report.Clone()
$step[20] = 0x71
[IO.File]::WriteAllBytes($second,$step)
Test-SavedProbe 0 $valid @($second)
Test-SavedProbe 6 $differ @($second,$original)
$step[20] = 0x30
$step[21] = 4
[IO.File]::WriteAllBytes($second,$step)
Test-SavedProbe 6 $other @($second)
if ($results.accepted -ne 3 -or $results.refused -ne 297) { throw 'Missing saved probe cases.' }
Write-Output 'PASS: 3 saved probe matches and 297 refusals, including all 256 single-bit differences. Synthetic data only.'
