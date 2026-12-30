#requires -Version 7.2
# Local backup of the currently installed Intel package. Never installs,
# signs, stops or changes a driver. Keep archives out of source control.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string] $OutputDirectory,
    [switch] $VerifyOnly,
    [string] $Checker = "$PSScriptRoot/bin/WindfallAx211Check.exe",
    [string] $SignTool = "${env:ProgramFiles(x86)}\Windows Kits\10\bin\10.0.26100.0\x64\signtool.exe"
)
$ErrorActionPreference = 'Stop'
if (!$IsWindows) { throw 'Windows is required.' }
. "$PSScriptRoot/recovery-layout.ps1"
$checkerPath = (Get-Item -LiteralPath $Checker).FullName
. "$PSScriptRoot/sdk-sign-tool.ps1"
$signPath = Get-WindfallSignTool $SignTool
$destination = Get-Item -LiteralPath $OutputDirectory
if (!$destination.PSIsContainer -or $destination.FullName -notmatch '^[A-Za-z]:\\' -or
    [IO.DriveInfo]::new($destination.FullName).DriveType -ne 'Fixed') {
    throw 'Choose an existing directory on a local fixed drive.'
}

function Read-IntelPackage {
    $result = @(& $checkerPath --driver-info)
    if ($LASTEXITCODE -or $result.Count -ne 1) { throw 'No unique started AX211 with readable driver details.' }
    $info = $result[0] | ConvertFrom-Json -NoEnumerate
    if ($info -is [array] -or $info.version -isnot [string] -or $info.inf -isnot [string] -or
        $info.version -notmatch '\A[0-9]{1,5}(\.[0-9]{1,5}){3}\z' -or
        $info.inf -notmatch '\Aoem[0-9]+\.inf\z' -or
        $info.section -isnot [string] -or $info.service -isnot [string] -or
        $info.section -ne 'Install_GEN_SLR_GfP2_211_AX_6G_2x2_WinT' -or
        $info.service -ne 'Netwtw14') { throw 'Unrecognized Intel package. Nothing to export.' }
    return $info
}

$info = Read-IntelPackage
$version = $info.version
$name = "Windfall-AX211-recovery-$version"
$zip = Join-Path $destination.FullName "$name.zip"
if ($VerifyOnly) {
    $backup = Get-Item -LiteralPath $zip
    if ($backup.PSIsContainer -or ($backup.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
        throw 'Expected a local recovery ZIP file.'
    }
} elseif (Test-Path -LiteralPath $zip) { throw "Already exists. Keeping $zip" }
$installed = Join-Path "$env:windir\INF" $info.inf
$hash = (Get-FileHash -LiteralPath $installed).Hash
$store = "$env:windir\System32\DriverStore\FileRepository"
$packages = @(Get-ChildItem -LiteralPath $store -Directory -Filter 'netwtw6e.inf_amd64_*' |
    Where-Object {
        if ($_.Attributes -band [IO.FileAttributes]::ReparsePoint) { throw 'Unexpected Driver Store link.' }
        $candidate = Get-Item -LiteralPath (Join-Path $_.FullName 'Netwtw6e.inf') -Force
        if ($candidate.Attributes -band [IO.FileAttributes]::ReparsePoint) { throw 'Unexpected INF link.' }
        (Get-FileHash -LiteralPath $candidate.FullName).Hash -eq $hash
    })
if ($packages.Count -ne 1) { throw 'No unique Driver Store match for the active INF.' }
$source = $packages[0].FullName
$entries = @(Get-ChildItem -LiteralPath $source -Force)
$files = @(Select-WindfallRecoveryFiles -Version $version -Entries $entries)
$catalog = Join-Path $source 'Netwtw6e.cat'
$signature = Get-AuthenticodeSignature -LiteralPath $catalog
if ($signature.Status -ne 'Valid' -or
    $signature.SignerCertificate.Subject -notlike 'CN=Microsoft Windows Hardware Compatibility Publisher,*') {
    throw 'Unexpected Intel package catalog signature.'
}

$digests = @{}
foreach ($file in $files) {
    if ($file.Extension -ne '.cat') {
        # Some SDK versions print the full source path even with /q.
        $null = & $signPath verify /q /kp /c $catalog $file.FullName
        if ($LASTEXITCODE) { throw "Catalog verification failed for $($file.Name)." }
    }
    $digests[$file.Name] = (Get-FileHash -LiteralPath $file.FullName).Hash
}
$instructions = @"
Windfall | Offline Intel AX211 backup | Windows x64

Intel driver $version. Keep this copy private. It contains no Wi-Fi passwords.
If your Wi-Fi works, leave the installed driver in place.

If the AX211 driver is missing, extract this ZIP. In Device Manager, check
that the adapter's hardware ID is PCI\VEN_8086&DEV_7A70&SUBSYS_00948086&REV_11.
Choose Update driver, then Browse my computer for drivers and select
the Intel folder. Keep Windows signature checks enabled. If Windows refuses
the package, use the PC manufacturer's support channel.

This is a verified copy of the base driver package. Recovery has not been
tested. It cannot undo changes to other software or Windows settings.
"@
$manifest = ($files | ForEach-Object { "$($digests[$_.Name])  Intel/$($_.Name)" }) -join [Environment]::NewLine
$notes = @{'README.txt'=$instructions; 'SHA256.txt'=$manifest}

function Test-IntelArchive([IO.Stream] $Stream) {
    $Stream.Position = 0
    $archive = [IO.Compression.ZipArchive]::new($Stream, 'Read', $true)
    try {
        if ($archive.Entries.Count -ne $files.Count + $notes.Count) { throw 'Unexpected archive entry count.' }
        foreach ($file in $files) {
            $member = $archive.GetEntry("Intel/$($file.Name)")
            if (!$member -or $member.Length -ne $file.Length) { throw "Missing or wrong-sized file: $($file.Name)" }
            $entry = $member.Open()
            try { $actual = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($entry)) }
            finally { $entry.Dispose() }
            if ($actual -ne $digests[$file.Name]) { throw "Archive mismatch for $($file.Name)." }
        }
        foreach ($item in $notes.GetEnumerator()) {
            $member = $archive.GetEntry($item.Key)
            if (!$member -or $member.Length -gt 16384) { throw "Missing or oversized $($item.Key)." }
            $reader = [IO.StreamReader]::new($member.Open())
            try { $value = $reader.ReadToEnd() } finally { $reader.Dispose() }
            $expected = $item.Value + [Environment]::NewLine
            if ($value.Replace("`r`n","`n") -cne $expected.Replace("`r`n","`n")) {
                throw "Archive mismatch for $($item.Key)."
            }
        }
    } finally { $archive.Dispose() }
    $current = Read-IntelPackage
    if ($current.version -ne $version -or $current.inf -ne $info.inf -or
        (Get-FileHash -LiteralPath $installed).Hash -ne $hash) {
        throw 'Installed driver changed during verification.'
    }
    # Bind the receipt to the exact bytes we verified through the same
    # open handle. Never generate a receipt from an unverified copy.
    $Stream.Position = 0
    return [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($Stream))
}

if ($VerifyOnly) {
    $stream = [IO.File]::OpenRead($zip)
    try { $receipt = Test-IntelArchive $stream } finally { $stream.Dispose() }
    Write-Output "PASS: $($files.Count) signed package files match the installed Intel $version package. Recovery ZIP unchanged."
    Write-Output "Verified ZIP SHA-256 (keep separately) $receipt"
    return
}

$partial = Join-Path $destination.FullName ([IO.Path]::GetRandomFileName())
$stream = [IO.File]::Open($partial, 'CreateNew', 'ReadWrite', 'None')
try {
    try {
        $archive = [IO.Compression.ZipArchive]::new($stream, 'Create', $true)
        try {
            foreach ($file in $files) {
                [void][IO.Compression.ZipFileExtensions]::CreateEntryFromFile(
                    $archive, $file.FullName, "Intel/$($file.Name)", 'Fastest')
            }
            foreach ($item in $notes.GetEnumerator()) {
                $writer = [IO.StreamWriter]::new($archive.CreateEntry($item.Key).Open())
                try { $writer.WriteLine($item.Value) } finally { $writer.Dispose() }
            }
        } finally { $archive.Dispose() }

        $receipt = Test-IntelArchive $stream
    } finally { $stream.Dispose() }
    [IO.File]::Move($partial, $zip)
    Write-Output "Verified $($files.Count) package files in $zip"
    Write-Output "Verified ZIP SHA-256 (keep separately) $receipt"
} finally {
    if ([IO.File]::Exists($partial)) { [IO.File]::Delete($partial) }
}
