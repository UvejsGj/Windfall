#requires -Version 7.2
# Synthetic directory entries only. No Driver Store, device, ZIP or signature access.
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot/recovery-layout.ps1"

# Keep both reference inventories independent of the generation rules.
$lab = @(
    'IntelIHVRouter14.dll','IntelIHVRouter16.dll','Netwaw14.sys','Netwaw16.sys',
    'netwfw14.dat','netwfw16.dat','Netwtw14.sys','Netwtw16.sys','Netwtw6e.cat','Netwtw6e.INF'
)
$original = @(
    'IntelIHVRouter14.dll','IntelIHVRouter16.dll','IntelIHVRouter18.dll','IntelIHVRouter20.dll',
    'Netwaw14.sys','Netwaw18.sys','Netwaw20.sys','netwfw14.dat','netwfw16.dat','netwfw18.dat',
    'netwfw20.dat','Netwtw14.sys','Netwtw16.sys','Netwtw18.sys','Netwtw20.sys','Netwtw6e.cat','Netwtw6e.inf'
)
function New-TestEntry([string]$Name, [switch]$Directory, [switch]$Link) {
    [pscustomobject]@{
        Name=$Name
        Extension=[IO.Path]::GetExtension($Name)
        PSIsContainer=$Directory.IsPresent
        Attributes=if ($Link) { [IO.FileAttributes]::ReparsePoint } else { [IO.FileAttributes]::Normal }
    }
}
$refusals = 0
function Assert-LayoutRejected($Version, $Entries, [string]$Reason) {
    try {
        $null = Select-WindfallRecoveryFiles $Version $Entries
        throw "Unexpectedly accepted $Version inventory."
    } catch {
        if (!$_.Exception.Message.StartsWith($Reason)) { throw }
        ++$script:refusals
    }
}
foreach ($version in '23.60.1.2','24.90.0.3') {
    $names = if ($version -eq '23.60.1.2') { $lab } else { $original }
    $items = @($names | ForEach-Object { New-TestEntry $_ })
    $withCache = @((New-TestEntry 'Netwtw6e.PNF')) + $items
    foreach ($inventory in $items,$withCache) {
        $files = @(Select-WindfallRecoveryFiles $version $inventory)
        if (($files.Name -join '|') -cne ($names -join '|')) { throw "Changed inventory for $version." }
    }
    foreach ($name in $names) {
        $missing = @($items | Where-Object Name -ne $name)
        Assert-LayoutRejected $version $missing 'Incomplete'
        Assert-LayoutRejected $version ($missing + (New-TestEntry 'wrong.sys')) 'Unexpected'
    }
    Assert-LayoutRejected $version @() 'Incomplete'
    Assert-LayoutRejected $version ($items + (New-TestEntry 'extra.dll')) 'Unexpected'
    Assert-LayoutRejected $version ($items + (New-TestEntry 'NETWTW14.SYS')) 'Unexpected'
    Assert-LayoutRejected $version ($items + (New-TestEntry 'folder.pnf' -Directory)) 'Expected a flat'
    Assert-LayoutRejected $version ($items + (New-TestEntry 'Netwtw6e.pnf' -Link)) 'Expected a flat'
    $others = @($items | Where-Object Name -ne 'Netwtw14.sys')
    Assert-LayoutRejected $version ($others + (New-TestEntry 'Netwtw14.sys' -Directory)) 'Expected a flat'
    Assert-LayoutRejected $version ($others + (New-TestEntry 'Netwtw14.sys' -Link)) 'Expected a flat'
}
$ten = @($lab | ForEach-Object { New-TestEntry $_ })
$seventeen = @($original | ForEach-Object { New-TestEntry $_ })
Assert-LayoutRejected '23.60.1.2' $seventeen 'Unexpected'
foreach ($other in '23.60.1.3','23.60.1.20','24.90.0.3') {
    Assert-LayoutRejected $other $ten 'Unexpected'
}
if ($refusals -ne 72) { throw 'Missing layout refusal cases.' }
Write-Output "PASS: 10- and 17-file Intel layouts with and without PNF caches, $refusals refusals. Offline only."
