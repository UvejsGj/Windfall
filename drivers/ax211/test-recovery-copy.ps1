#requires -Version 7.2
# Offline integrity check only. No driver inventory, signature lookup,
# archive extraction, installation or network connection.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string] $ArchivePath,
    [Parameter(Mandatory)][ValidatePattern('\A[0-9a-fA-F]{64}\z')][string] $ExpectedSha256
)
$ErrorActionPreference = 'Stop'
if (!$IsWindows) { throw 'Use PowerShell on Windows.' }
$path = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($ArchivePath)
if ($path -notmatch '^[A-Za-z]:\\' -or $path.Substring(2).Contains(':') -or
    [IO.DriveInfo]::new($path).DriveType -notin 'Fixed','Removable') {
    throw 'Choose a ZIP on a local fixed or removable drive.'
}
# Do not follow a directory junction or a file link into another location.
$walk = $path
while ($walk) {
    if ([IO.File]::GetAttributes($walk) -band [IO.FileAttributes]::ReparsePoint) {
        throw 'Choose a local copy without links or redirection.'
    }
    $walk = [IO.Path]::GetDirectoryName($walk)
}
if ([IO.Path]::GetExtension($path) -ine '.zip' -or ![IO.File]::Exists($path)) {
    throw 'Expected a local ZIP file.'
}
$stream = [IO.File]::Open($path, 'Open', 'Read', 'Read')
try {
    $actual = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($stream))
    if ($actual -ne $ExpectedSha256) {
        throw 'Recovery copy differs from the verified ZIP. Keep the original and do not use this copy.'
    }
} finally { $stream.Dispose() }
Write-Output 'PASS: Exact match to the supplied recovery ZIP receipt. Driver compatibility and restoration were not tested.'
