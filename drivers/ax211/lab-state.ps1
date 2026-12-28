# Interpret local snapshots. No hardware queries here. A match never authorizes a driver change.
function Test-WindfallThreeInterruptSample($Resources) {
    # Compare the observable portion of the lab fixture. There is no
    # inference about the active interrupt mode or the routing table.
    $expected = @{deviceType=4; baseClass=2; subClass=128; progIf=0; barTypes=256
        interruptSupport=7; maximumMessages=16; memoryRanges=1; memoryBytes=16384
        largeRanges=0; ioRanges=0; irqDescriptors=3; edgeIrqs=3; sharedIrqs=0; distinctIrqNumbers=3}
    foreach ($key in $expected.Keys) {
        $value = $Resources.$key
        if (($value -isnot [int] -and $value -isnot [long]) -or $value -ne $expected[$key]) { return $false }
    }
    return $Resources.controllerSpan -is [bool] -and $Resources.controllerSpan -and
        $Resources.probeWindow -is [bool] -and $Resources.probeWindow -and
        $Resources.hardwareReady -is [bool] -and !$Resources.hardwareReady
}

function Select-WindfallWiredIndex {
    param([array]$Adapters, [array]$Profiles, [array]$Routes)
    $indices = foreach ($adapter in $Adapters) {
        $index = $adapter.ifIndex
        # NdisPhysicalMedium802_3. Do not infer the medium from a friendly name.
        if ($index -le 0 -or $adapter.Status -ne 'Up' -or $adapter.HardwareInterface -ne $true -or
            $adapter.Virtual -ne $false -or $adapter.NdisPhysicalMedium -ne 14) { continue }
        if (!($Profiles | Where-Object { $_.InterfaceIndex -eq $index -and $_.IPv4Connectivity -eq 'Internet' })) {
            continue
        }
        if ($Routes | Where-Object { $_.InterfaceIndex -eq $index -and
            $_.DestinationPrefix -eq '0.0.0.0/0' -and $_.State -eq 'Alive' }) { $index }
    }
    if (@($indices).Count -ne 1) { throw 'No unique physical Ethernet connection with IPv4 internet and an active default route.' }
    $indices
}

function Assert-WindfallIntelBaseline {
    param($Info, $Driver, $Resources)
    if ($Driver.IsSigned -isnot [bool] -or !$Driver.IsSigned -or $Driver.DriverProviderName -ne 'Intel' -or
        $Info.service -ne 'Netwtw14' -or $Info.section -ne 'Install_GEN_SLR_GfP2_211_AX_6G_2x2_WinT' -or
        $Info.version -notmatch '^\d{1,5}(\.\d{1,5}){3}$' -or $Info.version -ne $Driver.DriverVersion -or
        $Info.inf -notmatch '^oem\d+\.inf$' -or $Info.inf -ne $Driver.InfName) {
        throw 'Windows and Windfall do not agree on the signed Intel driver.'
    }
    if ($Resources.schema -ne 1 -or $Resources.hardwareReady -isnot [bool] -or $Resources.hardwareReady -or
        $Resources.probeWindow -isnot [bool] -or !$Resources.probeWindow -or
        $Resources.memoryRanges -ne 1 -or $Resources.memoryBytes -lt 160 -or
        $null -eq $Resources.irqDescriptors -or $Resources.irqDescriptors -lt 0 -or
        $Resources.singleIrqDescriptor -isnot [bool] -or
        $Resources.singleIrqDescriptor -ne ($Resources.irqDescriptors -eq 1)) {
        throw 'No consistent inventory for the identity probe.'
    }
}
