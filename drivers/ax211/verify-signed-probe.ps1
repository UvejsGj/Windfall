# Inspect a local return from Microsoft's signing service. No install,
# trust-store updates or driver execution. Keep the original build private.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string] $Submission,
    [Parameter(Mandatory)][string] $Returned,
    [string] $SdkVersion = '10.0.26100.0'
)
$ErrorActionPreference = 'Stop'
$signTool = "${env:ProgramFiles(x86)}\Windows Kits\10\bin\$SdkVersion\x64\signtool.exe"
if ($SdkVersion -notmatch '^\d+\.\d+\.\d+\.\d+$' -or !(Test-Path -LiteralPath $signTool -PathType Leaf)) {
    throw 'Windows SDK SignTool is required.'
}
$root = (Get-Item -LiteralPath $Submission).FullName
$folder = (Get-Item -LiteralPath $Returned).FullName
$manifest = Get-Content -LiteralPath "$root\manifest.json" -Raw | ConvertFrom-Json
$expected = 'WindfallAx211.inf','WindfallAx211.sys','WindfallAx211.cat'
if ($manifest.hardwareId -cne 'PCI\VEN_8086&DEV_7A70&SUBSYS_00948086&REV_11' -or
    $manifest.cab -cne 'WindfallAx211-probe-unsigned.cab' -or
    $manifest.sha256 -ne (Get-FileHash -LiteralPath "$root\WindfallAx211-probe-unsigned.cab").Hash) {
    throw 'The original identity probe submission does not match its manifest.'
}
$entries = @(Get-ChildItem -LiteralPath $folder -Force)
if (($entries | Where-Object { $_.PSIsContainer -or ($_.Attributes -band [IO.FileAttributes]::ReparsePoint) }) -or
    !$entries.Count -or (Compare-Object $expected @($entries.Name))) {
    throw 'Provide a separate folder containing only the returned INF, SYS and CAT.'
}
foreach ($name in $expected) {
    $member = @($manifest.members | Where-Object { $_.file -ceq $name })
    if ($member.Count -ne 1 -or $member[0].sha256 -ne (Get-FileHash -LiteralPath "$root\probe\$name").Hash) {
        throw "Original build file changed. $name"
    }
}
if ((Get-FileHash -LiteralPath "$folder\WindfallAx211.inf").Hash -ne
    (Get-FileHash -LiteralPath "$root\probe\WindfallAx211.inf").Hash) {
    throw 'Returned INF differs from the reviewed identity probe.'
}
$catalog = "$folder\WindfallAx211.cat"
$signature = Get-AuthenticodeSignature -LiteralPath $catalog
if ($signature.Status -ne 'Valid' -or !$signature.SignerCertificate -or
    $signature.SignerCertificate.GetNameInfo([Security.Cryptography.X509Certificates.X509NameType]::SimpleName, $false) -ne
    'Microsoft Windows Hardware Compatibility Publisher') {
    throw 'A valid Microsoft hardware publisher catalog is required.'
}
# An embedded signature can change the whole-file SHA-256. Require the
# returned catalog to cover the original image as well as the returned one.
foreach ($file in "$root\probe\WindfallAx211.sys","$folder\WindfallAx211.sys","$folder\WindfallAx211.inf") {
    & $signTool verify /kp /c $catalog $file
    if ($LASTEXITCODE) { throw "Kernel policy or catalog verification failed. $file" }
}
Write-Output 'PASS: signed identity probe catalog checks. No package installed or hardware tested.'
