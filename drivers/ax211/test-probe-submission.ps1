# Negative cases only. This suite never signs a file or installs a driver.
param(
    [Parameter(Mandatory)][string] $Submission,
    [string]$SdkRoot = "${env:ProgramFiles(x86)}\Windows Kits\10"
)
$ErrorActionPreference = 'Stop'
$root = (Get-Item -LiteralPath $Submission).FullName
$stage = "$root\probe"
$sample = (New-Item -ItemType Directory -Path (Join-Path ([IO.Path]::GetTempPath()) "Windfall-Probe-$([guid]::NewGuid())")).FullName
function Assert-ProbeRejected([string] $message) {
    try {
        & "$PSScriptRoot\verify-signed-probe.ps1" -Submission $root -Returned $sample -SdkRoot $SdkRoot
    } catch {
        if ($_.Exception.Message -notlike "$message*") { throw }
        return
    }
    throw "Invalid package accepted. Expected $message"
}
$names = 'WindfallAx211.inf','WindfallAx211.sys','WindfallAx211.cat','WindfallAx211.pdb'
try {
    Assert-ProbeRejected 'Provide a separate folder'
    foreach ($name in $names[0..1]) { Copy-Item -LiteralPath "$stage\$name" -Destination $sample }
    Assert-ProbeRejected 'Provide a separate folder'
    Copy-Item -LiteralPath "$stage\WindfallAx211.cat" -Destination $sample
    Assert-ProbeRejected 'A valid Microsoft hardware publisher catalog'
    Add-Content -LiteralPath "$sample\WindfallAx211.inf" -Value '; changed file'
    Assert-ProbeRejected 'Returned INF differs'
    Copy-Item -LiteralPath "$stage\WindfallAx211.pdb" -Destination $sample
    Assert-ProbeRejected 'Provide a separate folder'
    Write-Output 'PASS: 5 negative signing checks, including rejection of the unsigned probe.'
} finally {
    foreach ($name in $names) {
        $file = Join-Path $sample $name
        if (Test-Path -LiteralPath $file -PathType Leaf) { Remove-Item -LiteralPath $file }
    }
    [IO.Directory]::Delete($sample, $false)
}
