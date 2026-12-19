# Internal build step, invoked only after the build's host tests pass.
# Creates an UNSIGNED CAB for local review. Never accesses a certificate
# store, sends a file, binds a device, or changes the driver store.
function New-WindfallProbeSubmission {
    $parent = if ($ProbeLinkRoot) { (Get-Item -LiteralPath $ProbeLinkRoot).FullName } else { $bin }
    if ($parent -match '(?i)^[a-z]:\\users\\|^\\\\' -or $parent.StartsWith($env:USERPROFILE + '\', [StringComparison]::OrdinalIgnoreCase)) {
        throw 'Use -ProbeLinkRoot with a local build directory outside the user profile.'
    }
    $root = (New-Item -ItemType Directory -Path (Join-Path $bin 'submission')).FullName
    $stage = (New-Item -ItemType Directory -Path "$root\probe").FullName
    $compare = (New-Item -ItemType Directory -Path "$root\readback").FullName
    $files = 'WindfallAx211.inf','WindfallAx211.sys','WindfallAx211.pdb','WindfallAx211.cat'
    $cab = 'WindfallAx211-probe-unsigned.cab'
    Push-Location -LiteralPath $root
    try {
        # Use just the identity source, with no receive or radio objects.
        & "$tools\cl.exe" @common @kernel @archiveFlags /analyze /analyze:external- /Z7 /c /UWF_AX211_RX "$PSScriptRoot\driver.c" /Foprobe.obj
        if ($LASTEXITCODE) { throw 'Identity probe compilation failed.' }
        # Public PDBs still contain the linker's absolute object/library
        # paths. Link from fresh, profile-neutral inputs. Never copy a PDB
        # with local source records into the submission.
        $scratch = (New-Item -ItemType Directory -Path (Join-Path $parent 'WindfallProbeInputs')).FullName
        $inputs = @()
        try {
            foreach ($name in @('probe.obj') + $driverLibs) {
                $from = if ($name -eq 'probe.obj') { $root } elseif ($name -like 'Wdf*') { $wdf } else { $km }
                $copy = Copy-Item -LiteralPath "$from\$name" -Destination $scratch -PassThru
                $inputs += $copy.FullName
                if ((Get-FileHash -LiteralPath $copy.FullName).Hash -ne (Get-FileHash -LiteralPath "$from\$name").Hash) {
                    throw "Link input mismatch for $name"
                }
            }
            $flags = @($driverFlags | Where-Object { $_ -notlike '/libpath:*' })
            Push-Location -LiteralPath $scratch
            try {
                & "$tools\link.exe" @flags /debug:full /incremental:no /opt:ref /opt:icf "/pdb:$root\private.pdb" /pdbaltpath:WindfallAx211.pdb "/pdbstripped:$stage\WindfallAx211.pdb" "/out:$stage\WindfallAx211.sys" probe.obj @driverLibs
                if ($LASTEXITCODE) { throw 'Probe symbol generation failed.' }
            } finally {
                Pop-Location
            }
        } finally {
            foreach ($copy in $inputs) { Remove-Item -LiteralPath $copy }
            [IO.Directory]::Delete($scratch, $false)
        }
        Copy-Item -LiteralPath $inf -Destination $stage
        $headers = & "$tools\dumpbin.exe" /nologo /headers probe\WindfallAx211.sys
        if ($LASTEXITCODE) { throw 'Cannot inspect candidate headers.' }
        foreach ($flag in 'Dynamic base','Check integrity','NX compatible','Control Flow Guard') {
            if (!$headers.Where({ $_.Trim() -eq $flag }).Count) { throw "Missing $flag" }
        }
        $pdb = & "$tools\dumpbin.exe" /nologo /pdbpath:verbose probe\WindfallAx211.sys
        if ($LASTEXITCODE -or !($pdb -like "*PDB file found at '$stage\WindfallAx211.pdb'*")) {
            throw 'Public symbol file does not match the candidate.'
        }
        $imports = & "$tools\dumpbin.exe" /nologo /imports probe\WindfallAx211.sys
        if ($LASTEXITCODE) { throw 'Cannot inspect probe imports.' }
        $imports | Set-Content -LiteralPath "$root\imports.txt"
        $actual = foreach ($line in $imports) {
            if ($line -match '^\s+Summary\s*$') { break }
            if ($line -match '^\s+(\S+\.(sys|exe|dll))\s*$') { $Matches[1] }
            if ($line -match '^\s+[0-9A-Fa-f]+\s+([A-Za-z_]\w*)\s*$') { $Matches[1] }
        }
        $expected = 'WDFLDR.SYS','ntoskrnl.exe','WdfLdrQueryInterface','WdfVersionUnbind','WdfVersionBindClass','WdfVersionUnbindClass',
            'WdfVersionBind','MmMapIoSpaceEx','RtlCopyUnicodeString','DbgPrintEx','MmUnmapIoSpace'
        if (!$actual -or (Compare-Object $expected $actual -CaseSensitive)) {
            throw "Unexpected probe imports. Review the candidate before packaging. $actual"
        }
        foreach ($mode in '/w','/h') {
            & "$wdk\tools\$SdkVersion\x64\infverif.exe" $mode "$stage\WindfallAx211.inf"
            if ($LASTEXITCODE) { throw "Candidate InfVerif $mode failed." }
        }
        & "$wdk\bin\$SdkVersion\x86\Inf2Cat.exe" "/driver:$stage" /os:10_CO_X64,10_NI_X64,10_GE_X64
        if ($LASTEXITCODE) { throw 'Probe catalog generation failed.' }
        $names = @(Get-ChildItem -LiteralPath $stage -Force | ForEach-Object Name)
        if (Compare-Object $files $names) { throw 'Unexpected submission contents.' }
        foreach ($name in $files) {
            $raw = [IO.File]::ReadAllBytes("$stage\$name")
            foreach ($encoding in [Text.Encoding]::ASCII,[Text.Encoding]::Unicode) {
                $content = $encoding.GetString($raw)
                if ($content -match '(?i)[a-z]:[\\/]users[\\/]' -or
                    $content.Contains($env:USERPROFILE, [StringComparison]::OrdinalIgnoreCase)) {
                    throw "User profile path found in $name"
                }
            }
        }
        $directives = @('.OPTION EXPLICIT', '.Set Cabinet=ON', '.Set Compress=ON',
            '.Set CompressionType=MSZIP', '.Set MaxDiskSize=0', '.Set DiskDirectory1=.',
            ".Set CabinetNameTemplate=$cab", '.Set DestinationDir=WindfallAx211')
        $directives += $files | ForEach-Object { "probe\$_" }
        Set-Content -LiteralPath "$root\probe.ddf" -Value $directives -Encoding ascii
        & "$env:SystemRoot\System32\makecab.exe" /F probe.ddf
        if ($LASTEXITCODE) { throw 'CAB creation failed.' }
        & "$env:SystemRoot\System32\expand.exe" $cab '-F:*' $compare
        if ($LASTEXITCODE) { throw 'CAB expansion failed.' }
        $members = @(Get-ChildItem -LiteralPath $compare -Force -Recurse -File |
            ForEach-Object { [IO.Path]::GetRelativePath($compare, $_.FullName) })
        if (Compare-Object @($files | ForEach-Object { "WindfallAx211\$_" }) $members) {
            throw "Unexpected CAB layout. $members"
        }
        $hashes = foreach ($name in $files) {
            $file = Get-Item -LiteralPath "$stage\$name"
            $hash = (Get-FileHash -LiteralPath $file.FullName -Algorithm SHA256).Hash
            if (!$file.Length -or $hash -ne (Get-FileHash -LiteralPath "$compare\WindfallAx211\$name").Hash) {
                throw "CAB verification failed for $name"
            }
            [ordered]@{file=$name; bytes=$file.Length; sha256=$hash}
        }
        [ordered]@{
            purpose='Unsigned AX211 identity probe only'
            hardwareId=$model
            submitted=$false
            cab=$cab
            sha256=(Get-FileHash -LiteralPath "$root\$cab").Hash
            members=$hashes
        } | ConvertTo-Json -Depth 5 | Set-Content -LiteralPath "$root\manifest.json" -Encoding utf8
        Write-Output "PASS: verified four-file unsigned identity probe CAB at $root\$cab"
    } finally {
        Pop-Location
    }
}
