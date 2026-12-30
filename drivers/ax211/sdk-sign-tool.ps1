# Check the verifier before trusting either a recovery copy or a returned catalog.
function Get-WindfallSignTool([string]$Path) {
    $tool = Get-Item -LiteralPath $Path -Force -ErrorAction Stop
    if ($tool.Name -ine 'signtool.exe' -or $tool.PSIsContainer -or
        ($tool.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
        throw 'Expected Windows SDK signtool.exe.'
    }
    $signature = Get-AuthenticodeSignature -LiteralPath $tool.FullName
    if ($tool.VersionInfo.OriginalFilename -ine 'signtool.exe' -or
        $signature.Status -ne 'Valid' -or !$signature.SignerCertificate -or
        $signature.SignerCertificate.GetNameInfo('SimpleName', $false) -ne 'Microsoft Corporation') {
        throw 'Expected Microsoft-signed Windows SDK SignTool.'
    }
    return $tool.FullName
}
