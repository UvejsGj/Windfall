# Inspect a local return from Microsoft's signing service. No install,
# trust-store updates or driver execution. Keep the original build private.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string] $Submission,
    [Parameter(Mandatory)][string] $Returned,
    [string] $SdkVersion = '10.0.26100.0',
    [string]$SdkRoot = "${env:ProgramFiles(x86)}\Windows Kits\10"
)
$ErrorActionPreference = 'Stop'
$signTool = "$SdkRoot\bin\$SdkVersion\x64\signtool.exe"
if ($SdkVersion -notmatch '^\d+\.\d+\.\d+\.\d+$' -or !(Test-Path -LiteralPath $signTool -PathType Leaf)) {
    throw 'Windows SDK SignTool is required.'
}
. "$PSScriptRoot/sdk-sign-tool.ps1"
$signTool = Get-WindfallSignTool $signTool
. "$PSScriptRoot/probe-review.ps1"
$root = (Get-WindfallRegularItem $Submission $true).FullName
$folder = (Get-WindfallRegularItem $Returned $true).FullName
$null = Read-WindfallProbeSubmission $root
$expected = 'WindfallAx211.inf','WindfallAx211.sys','WindfallAx211.cat'
$entries = @(Get-ChildItem -LiteralPath $folder -Force)
if (($entries | Where-Object { $_.PSIsContainer -or ($_.Attributes -band [IO.FileAttributes]::ReparsePoint) }) -or
    !$entries.Count -or (Compare-Object $expected @($entries.Name))) {
    throw 'Provide a separate folder containing only the returned INF, SYS and CAT.'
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
