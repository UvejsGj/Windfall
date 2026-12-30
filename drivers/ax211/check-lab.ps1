#requires -Version 7.2
# Read-only baseline with the Intel driver active. No driver installation,
# interface query, firmware command, network test packet or machine configuration.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$RecoveryDirectory,
    [string]$Checker = "$PSScriptRoot/bin/WindfallAx211Check.exe",
    [string]$Submission,
    [string]$Returned,
    [string]$SdkRoot = "${env:ProgramFiles(x86)}\Windows Kits\10"
)
$ErrorActionPreference = 'Stop'
if (!$IsWindows -or ![Environment]::Is64BitProcess) { throw 'Use 64-bit PowerShell on Windows.' }
if (!!$Submission -ne !!$Returned) { throw 'Use both submission and return directories, or omit both.' }
. "$PSScriptRoot/lab-state.ps1"
$exe = (Get-Item -LiteralPath $Checker).FullName

function Read-WindfallInventory([string]$Mode) {
    $lines = @(& $exe $Mode)
    if ($LASTEXITCODE -or $lines.Count -ne 1) { throw "Incomplete AX211 inventory for $Mode." }
    $lines[0] | ConvertFrom-Json
}

function Read-WindfallBaseline {
    $secure = Get-ItemPropertyValue -LiteralPath 'HKLM:\SYSTEM\CurrentControlSet\Control\SecureBoot\State' -Name UEFISecureBootEnabled
    if ($secure -ne 1) { throw 'Secure Boot is not confirmed enabled.' }
    $guard = Get-CimInstance -Namespace root\Microsoft\Windows\DeviceGuard -ClassName Win32_DeviceGuard
    if ($null -eq $guard.SecurityServicesRunning) { throw 'Cannot determine memory integrity status.' }
    $wired = Select-WindfallWiredIndex -Adapters @(Get-NetAdapter -Physical) -Profiles @(Get-NetConnectionProfile) -Routes @(
        Get-NetRoute -PolicyStore ActiveStore -DestinationPrefix '0.0.0.0/0')
    $driver = @(Get-CimInstance Win32_PnPSignedDriver -Filter "DeviceClass='NET'" | Where-Object {
        $_.DeviceID -like 'PCI\VEN_8086&DEV_7A70&SUBSYS_00948086&REV_11\*'
    })
    if ($driver.Count -ne 1) { throw 'Expected one exact AX211 with the Intel driver.' }
    $package = Read-WindfallInventory '--driver-info'
    $resources = Read-WindfallInventory '--check-resources'
    Assert-WindfallIntelBaseline $package $driver[0] $resources
    # Never log the instance path, interface index, IP address or PCI base.
    [ordered]@{wired=$wired; memoryIntegrity=($guard.SecurityServicesRunning -contains 2)
        package=$package; resources=$resources}
}

$before = Read-WindfallBaseline
$signTool = "$SdkRoot\bin\10.0.26100.0\x64\signtool.exe"
$verified = @(& "$PSScriptRoot/save-recovery.ps1" -VerifyOnly -OutputDirectory $RecoveryDirectory -Checker $exe -SignTool $signTool)
if (!($verified -match '^PASS: \d+ signed package files match the installed Intel ')) { throw 'Unverified Intel archive.' }
if ($Returned) {
    $null = & "$PSScriptRoot/verify-signed-probe.ps1" -Submission $Submission -Returned $Returned -SdkRoot $SdkRoot
}
$after = Read-WindfallBaseline
if (($before | ConvertTo-Json -Compress) -cne ($after | ConvertTo-Json -Compress)) {
    throw 'System or adapter state changed during the inventory. Discard this result.'
}
$r = $after.resources
Write-Output "Secure Boot enabled. Memory integrity running: $($after.memoryIntegrity). Physical Ethernet has an IPv4 internet route."
Write-Output "Intel $($after.package.version) matched the recovery archive. Restoration untested."
Write-Output "Memory bytes: $($r.memoryBytes). Probe window fits. Controller span fits: $($r.controllerSpan)."
Write-Output "Interrupt descriptors: $($r.irqDescriptors). Hardware message maximum: $($r.maximumMessages)."
if (Test-WindfallThreeInterruptSample $r) {
    Write-Output 'Windows reports three distinct edge-triggered interrupts with no sharing. The simulator matches those properties. MSI-X routing remains unknown.'
} elseif (!$r.singleIrqDescriptor) {
    Write-Output 'No verified match to the three-interrupt simulation. Check the resource details and checker version.'
}
if ($r.irqDescriptors -eq 3) {
    Write-Output 'The experimental driver requires matching Windows messages and verified hardware routes. Inventory cannot establish either.'
} elseif (!$r.singleIrqDescriptor) { Write-Output 'Unsupported interrupt count for the radio driver.' }
if ($Returned) { Write-Output 'Returned identity package passed local catalog checks. Lab review still required.' }
else { Write-Output 'No signed return checked. Driver test blocked.' }
Write-Output 'Intel remains in control. Inventory only. No installation or transmit approval.'
