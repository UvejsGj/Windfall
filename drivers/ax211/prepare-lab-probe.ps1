#requires -Version 7.2
# Offline development only. No certificate import, driver staging or installation.
using namespace System.Security.Cryptography
using namespace System.Security.Cryptography.X509Certificates

[CmdletBinding()]
param(
    [Parameter(Mandatory)][string] $Build,
    [Parameter(Mandatory)][string] $WdkRoot,
    [Parameter(Mandatory)][string] $Output
)
$ErrorActionPreference = 'Stop'
if (!$IsWindows) { throw 'Windows is required.' }
$sdk = [Environment]::GetFolderPath('ProgramFilesX86')
$tool = (Get-Item -LiteralPath "$sdk\Windows Kits\10\bin\10.0.26100.0\x64\signtool.exe").FullName
$catTool = (Get-Item -LiteralPath "$WdkRoot\bin\10.0.26100.0\x86\Inf2Cat.exe").FullName
# Exact reproducible identity-only build. Never accept a receive or firmware image.
$pins = [ordered]@{
    'WindfallAx211.sys' = '274C15B8670C44CD7A630B0BA187628087B8167CDDA9B2EFA9D0AF195DFD356E'
    'WindfallAx211.inf' = 'BA452F5A5DFA5B5223BF782E6D3B41162AE325221F11FC999CCF88FBB64133F8'
}
$root = (New-Item -ItemType Directory -Path $Output).FullName
$package = (New-Item -ItemType Directory -Path "$root\untrusted-probe").FullName
$work = (New-Item -ItemType Directory -Path "$root\digests").FullName
foreach ($name in $pins.Keys) {
    $file = Get-Item -LiteralPath "$Build\$name"
    if ($file.PSIsContainer -or ($file.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
        throw "Expected a regular file for $name."
    }
    $copy = Copy-Item -LiteralPath $file.FullName -Destination $package -PassThru
    if ((Get-FileHash -LiteralPath $copy.FullName).Hash -ne $pins[$name]) {
        throw "Unrecognized identity probe input $name. Stopping before signing."
    }
}

function Add-WindfallLabSignature([string] $Name) {
    $target = Join-Path $package $Name
    $unsigned = [IO.File]::ReadAllBytes($target)
    # SignTool sees only the public certificate. The private key stays in memory.
    & $tool sign /q /fd SHA256 /f $public /dg $work $target
    if ($LASTEXITCODE) { throw "Cannot prepare $Name for signing." }
    $digest = [Convert]::FromBase64String([IO.File]::ReadAllText("$work\$Name.dig"))
    if ($digest.Length -ne 32) { throw 'Unexpected signing digest length.' }
    $signed = $key.SignHash($digest, [HashAlgorithmName]::SHA256, [RSASignaturePadding]::Pkcs1)
    [IO.File]::WriteAllText("$work\$Name.dig.signed", [Convert]::ToBase64String($signed))
    & $tool sign /q /di $work $target
    if ($LASTEXITCODE) { throw "Cannot assemble $Name." }
    $bytes = [IO.File]::ReadAllBytes($target)
    $cms = [Pkcs.SignedCms]::new()
    if ($Name -eq 'WindfallAx211.sys') {
        # The pinned PE32+ image is already aligned and contains no certificate.
        # Signing may append WIN_CERTIFICATE and update two header fields.
        $pe = [BitConverter]::ToUInt32($unsigned, 60)
        $start = [BitConverter]::ToUInt32($bytes, $pe + 168)
        $size = [BitConverter]::ToUInt32($bytes, $pe + 172)
        if ($start -ne $unsigned.Length -or $size -lt 9 -or $size -ne ($bytes.Length - $start) -or
            [BitConverter]::ToUInt32($bytes, $start) -ne $size -or
            [BitConverter]::ToUInt32($bytes, $start + 4) -ne 0x20200) {
            throw 'Unexpected embedded signature layout.'
        }
        [Array]::Copy($bytes, $pe + 88, $unsigned, $pe + 88, 4)
        [Array]::Copy($bytes, $pe + 168, $unsigned, $pe + 168, 8)
        if (![Linq.Enumerable]::SequenceEqual($unsigned, [byte[]]$bytes[0..($start-1)])) {
            throw 'The signed probe changed beyond its signature fields.'
        }
        $cms.Decode([byte[]]$bytes[($start+8)..($bytes.Length-1)])
    } else {
        $before = [Pkcs.SignedCms]::new()
        $before.Decode($unsigned)
        $cms.Decode($bytes)
        if (![Linq.Enumerable]::SequenceEqual($before.ContentInfo.Content, $cms.ContentInfo.Content)) {
            throw 'Catalog contents changed while signing.'
        }
    }
    # Validate the signatures without adding any certificate to a trust store.
    $cms.CheckSignature($true)
    if ($cms.SignerInfos.Count -ne 1 -or
        $cms.SignerInfos[0].Certificate.Thumbprint -ne $cert.Thumbprint -or
        ![Linq.Enumerable]::SequenceEqual($cms.SignerInfos[0].GetSignature(), $signed)) {
        throw "Unexpected $Name signature."
    }
}

$key = [RSA]::Create(3072)
$cert = $null
try {
    $request = [CertificateRequest]::new('CN=Windfall AX211 identity lab only', $key,
        [HashAlgorithmName]::SHA256, [RSASignaturePadding]::Pkcs1)
    $eku = [OidCollection]::new()
    [void]$eku.Add([Oid]::new('1.3.6.1.5.5.7.3.3'))
    $request.CertificateExtensions.Add([X509EnhancedKeyUsageExtension]::new($eku, $false))
    $request.CertificateExtensions.Add([X509BasicConstraintsExtension]::new($false, $false, 0, $true))
    $request.CertificateExtensions.Add([X509KeyUsageExtension]::new([X509KeyUsageFlags]::DigitalSignature, $true))
    $now = [DateTimeOffset]::UtcNow
    $cert = $request.CreateSelfSigned($now.AddMinutes(-5), $now.AddDays(7))
    $public = "$root\lab-public.cer"
    [IO.File]::WriteAllBytes($public, $cert.Export([X509ContentType]::Cert))
    Add-WindfallLabSignature 'WindfallAx211.sys'
    & $catTool "/driver:$package" /os:10_CO_X64,10_NI_X64,10_GE_X64
    if ($LASTEXITCODE) { throw 'Test catalog generation failed.' }
    Add-WindfallLabSignature 'WindfallAx211.cat'
    $expected = @($pins.Keys) + 'WindfallAx211.cat'
    $entries = @(Get-ChildItem -LiteralPath $package -Force)
    if (($entries | Where-Object { $_.PSIsContainer -or ($_.Attributes -band [IO.FileAttributes]::ReparsePoint) }) -or
        $entries.Count -ne 3 -or (Compare-Object $expected @($entries.Name))) {
        throw 'Unexpected lab package layout.'
    }
    if ((Get-FileHash -LiteralPath "$package\WindfallAx211.inf").Hash -ne $pins['WindfallAx211.inf']) {
        throw 'The probe INF changed.'
    }
    [ordered]@{
        purpose = 'Untrusted lab identity probe only. No radio or firmware.'
        thumbprint = $cert.Thumbprint
        expiresUtc = $cert.NotAfter.ToUniversalTime().ToString('o')
        members = @(Get-ChildItem -LiteralPath $package -File | ForEach-Object {
            [ordered]@{ file=$_.Name; sha256=(Get-FileHash -LiteralPath $_.FullName).Hash }
        })
    } | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath "$root\lab.json" -Encoding utf8
    Write-Output 'Prepared an untrusted identity-only lab package. No trust or device changes.'
} finally {
    if ($cert) { $cert.Dispose() }
    $key.Dispose()
}
