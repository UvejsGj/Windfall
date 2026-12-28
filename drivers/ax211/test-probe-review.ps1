#requires -Version 7.2
# Negative cases use disposable copies only. No returned driver runs here.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Submission,
    [Parameter(Mandatory)][string]$Output
)
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot/probe-review.ps1"
$root = (Get-WindfallRegularItem $Submission $true).FullName
$reference = Read-WindfallProbeSubmission $root
$dest = [IO.Path]::GetFullPath($Output, $PWD.Path)
if ($dest.StartsWith($root.TrimEnd('\') + '\', [StringComparison]::OrdinalIgnoreCase)) {
    throw 'Put test copies outside the retained submission.'
}
$null = New-Item -ItemType Directory -Path $dest
$fields = 'purpose','device','submitted','name','cabHash','count','duplicate','length','hash','symbol','readback','extra'
foreach ($field in $fields) {
    $case = (New-Item -ItemType Directory -Path (Join-Path $dest $field)).FullName
    foreach ($file in 'manifest.json','WindfallAx211-probe-unsigned.cab') {
        Copy-Item -LiteralPath "$root/$file" -Destination $case
    }
    foreach ($part in 'probe','readback/WindfallAx211') {
        $null = New-Item -ItemType Directory -Path "$case/$part"
        foreach ($file in $reference.members.file) {
            Copy-Item -LiteralPath "$root/$part/$file" -Destination "$case/$part"
        }
    }
    $record = Read-WindfallProbeSubmission $case
    $reason = 'Invalid identity manifest fields.'
    switch ($field) {
        purpose { $record.purpose = 'Receive experiment' }
        device { $record.hardwareId += 'X' }
        submitted { $record.submitted = 'false' }
        name { $record.cab = 'different.cab' }
        cabHash {
            $reason = 'The retained CAB differs'
            $record.sha256 = '0' * 64
        }
        count { $record.members = $record.members[0..2] }
        duplicate {
            $reason = 'Original build file or manifest changed'
            $record.members[2] = $record.members[0]
        }
        length {
            $reason = 'Original build file or manifest changed'
            $record.members[1].bytes++
        }
        hash {
            $reason = 'Original build file or manifest changed'
            $record.members[0].sha256 = '0' * 64
        }
        symbol {
            $reason = 'Original build file or manifest changed'
            [IO.File]::WriteAllBytes("$case/probe/WindfallAx211.pdb", [byte[]]@(1,2,3))
        }
        readback {
            $reason = 'Original build file or manifest changed'
            [IO.File]::WriteAllBytes("$case/readback/WindfallAx211/WindfallAx211.sys", [byte[]]@(1,2,3))
        }
        extra {
            $reason = 'Unexpected original probe files.'
            [IO.File]::WriteAllText("$case/probe/extra.txt", 'Unexpected')
        }
    }
    $record | ConvertTo-Json -Depth 6 | Set-Content -LiteralPath "$case/manifest.json" -Encoding utf8
    try {
        $null = Read-WindfallProbeSubmission $case
        throw "Accepted bad submission: $field"
    } catch {
        if (!$_.Exception.Message.StartsWith($reason)) { throw }
    }
}
foreach ($name in 'WindfallAx211.inf','WindfallAx211.sys') {
    $other = Read-WindfallProbeSubmission $root
    $entry = $other.members | Where-Object file -CEQ $name
    $entry.sha256 = '0' * 64
    try {
        Compare-WindfallProbeBuilds $reference $other
        throw "Accepted different $name"
    } catch {
        if ($_.Exception.Message -cne "Independent builds disagree on $name.") { throw }
    }
}
Compare-WindfallProbeBuilds $reference (Read-WindfallProbeSubmission $root)
Write-Output 'PASS: 12 damaged submission copies and 2 different build digests rejected.'
