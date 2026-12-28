#requires -Version 7.2
# Offline consistency checks for a retained, locally built submission.
# A matching manifest is not a signature. Keep the original under your control.
function Get-WindfallRegularItem([string]$Path, [bool]$Folder = $false) {
    $entry = Get-Item -LiteralPath $Path -Force -ErrorAction Stop
    if ($entry.PSProvider.Name -ne 'FileSystem' -or $entry.PSIsContainer -ne $Folder -or
        ($entry.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
        throw 'Unexpected directory, file or link in the original submission.'
    }
    return $entry
}

function Read-WindfallProbeSubmission([string]$Submission) {
    $root = (Get-WindfallRegularItem $Submission $true).FullName
    $file = Get-WindfallRegularItem "$root/manifest.json"
    if (!$file.Length -or $file.Length -gt 16384) { throw 'Invalid identity manifest size.' }
    $manifest = [IO.File]::ReadAllText($file.FullName) | ConvertFrom-Json -Depth 6 -NoEnumerate
    $names = 'WindfallAx211.inf','WindfallAx211.sys','WindfallAx211.pdb','WindfallAx211.cat'
    if ($manifest -isnot [pscustomobject] -or $manifest.purpose -isnot [string] -or
        $manifest.purpose -cne 'Unsigned AX211 identity probe only' -or
        $manifest.hardwareId -isnot [string] -or $manifest.hardwareId -cne 'PCI\VEN_8086&DEV_7A70&SUBSYS_00948086&REV_11' -or
        $manifest.submitted -isnot [bool] -or $manifest.submitted -or
        $manifest.cab -isnot [string] -or $manifest.cab -cne 'WindfallAx211-probe-unsigned.cab' -or
        $manifest.sha256 -isnot [string] -or $manifest.sha256 -cnotmatch '\A[A-F0-9]{64}\z' -or
        $manifest.members -isnot [array] -or $manifest.members.Count -ne 4) {
        throw 'Invalid identity manifest fields.'
    }
    $cab = Get-WindfallRegularItem "$root/WindfallAx211-probe-unsigned.cab"
    if (!$cab.Length -or (Get-FileHash -LiteralPath $cab.FullName).Hash -cne $manifest.sha256) {
        throw 'The retained CAB differs from the identity manifest.'
    }
    $null = Get-WindfallRegularItem "$root/readback" $true
    if (@(Get-ChildItem -LiteralPath "$root/readback" -Force).Count -ne 1) {
        throw 'Unexpected files beside the extracted device folder.'
    }
    foreach ($dir in 'probe','readback/WindfallAx211') {
        $folder = Get-WindfallRegularItem "$root/$dir" $true
        $items = @(Get-ChildItem -LiteralPath $folder.FullName -Force)
        if ($items.Count -ne 4 -or (Compare-Object $names @($items.Name))) {
            throw 'Unexpected original probe files.'
        }
        foreach ($name in $names) {
            $member = @($manifest.members | Where-Object { $_.file -is [string] -and $_.file -ceq $name })
            $source = Get-WindfallRegularItem "$root/$dir/$name"
            if ($member.Count -ne 1 -or $member[0].bytes -isnot [long] -or
                $member[0].bytes -le 0 -or $member[0].bytes -ne $source.Length -or
                $member[0].sha256 -isnot [string] -or $member[0].sha256 -cnotmatch '\A[A-F0-9]{64}\z' -or
                (Get-FileHash -LiteralPath $source.FullName).Hash -cne $member[0].sha256) {
                throw "Original build file or manifest changed. $name"
            }
        }
    }
    $template = [IO.File]::ReadAllText("$PSScriptRoot/WindfallAx211.inx") -replace '\r?\n', [Environment]::NewLine
    $bytes = [Text.Encoding]::Unicode.GetBytes([string][char]0xfeff + $template)
    $expected = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($bytes))
    if ((Get-FileHash -LiteralPath "$root/probe/WindfallAx211.inf").Hash -cne $expected) {
        throw 'The identity probe INF differs from this checkout.'
    }
    return $manifest
}

function Compare-WindfallProbeBuilds($Left, $Right) {
    # The public PDB and generated catalog can differ between clean builds.
    # Both complete sets are checked independently by Read-WindfallProbeSubmission.
    foreach ($file in 'WindfallAx211.inf','WindfallAx211.sys') {
        $a = @($Left.members | Where-Object file -CEQ $file)
        $b = @($Right.members | Where-Object file -CEQ $file)
        if ($a.Count -ne 1 -or $b.Count -ne 1 -or $a[0].sha256 -cne $b[0].sha256) {
            throw "Independent builds disagree on $file."
        }
    }
}
