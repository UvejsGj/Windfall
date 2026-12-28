# Pure fixtures only. No device enumeration, store access, signing or network calls.
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot/lab-state.ps1"
$adapter = @{ifIndex=7; Status='Up'; HardwareInterface=$true; Virtual=$false; NdisPhysicalMedium=14}
$profile = @{InterfaceIndex=7; IPv4Connectivity='Internet'}
$route = @{InterfaceIndex=7; State='Alive'; DestinationPrefix='0.0.0.0/0'}
$wifi = @{ifIndex=8; Status='Up'; HardwareInterface=$true; Virtual=$false; NdisPhysicalMedium=9}
if ((Select-WindfallWiredIndex @($wifi,$adapter) @($profile) @($route)) -ne 7) { throw 'Missing wired baseline.' }
$driver = @{IsSigned=$true; DriverProviderName='Intel'; DriverVersion='1.2.3.4'; InfName='oem5.inf'}
$info = @{service='Netwtw14'; section='Install_GEN_SLR_GfP2_211_AX_6G_2x2_WinT'; version='1.2.3.4'; inf='oem5.inf'}
$resources = @{schema=1; hardwareReady=$false; probeWindow=$true; memoryRanges=1; memoryBytes=16384
    irqDescriptors=3; singleIrqDescriptor=$false}
Assert-WindfallIntelBaseline $info $driver $resources
$cases = 0
function Test-WindfallRefusal($Record, $Changes, [scriptblock]$Check, $Message) {
    foreach ($key in $Changes.Keys) {
        $old = $Record[$key]
        $Record[$key] = $Changes[$key]
        try {
            $null = & $Check
            throw "Unexpected match for $key"
        } catch {
            if (!$_.Exception.Message.StartsWith($Message)) { throw }
            ++$script:cases
        } finally { $Record[$key] = $old }
    }
}
$link = { Select-WindfallWiredIndex @($adapter) @($profile) @($route) }
Test-WindfallRefusal $adapter @{Status='Down'; HardwareInterface=$false; Virtual=$true; NdisPhysicalMedium=9; ifIndex=0} $link 'No unique'
Test-WindfallRefusal $profile @{InterfaceIndex=8; IPv4Connectivity='LocalNetwork'} $link 'No unique'
Test-WindfallRefusal $route @{InterfaceIndex=8; State='Dead'; DestinationPrefix='10.0.0.0/8'} $link 'No unique'
$baseline = { Assert-WindfallIntelBaseline $info $driver $resources }
Test-WindfallRefusal $driver @{IsSigned=$false; DriverProviderName='Other'; DriverVersion='1.2.3.5'; InfName='oem10.inf'} $baseline 'Windows and Windfall'
Test-WindfallRefusal $info @{service='WindfallAx211'; section='Probe'; version=''; inf=''} $baseline 'Windows and Windfall'
Test-WindfallRefusal $resources @{schema=0; hardwareReady=$true; probeWindow='false'; memoryRanges=2; memoryBytes=159
    irqDescriptors=1; singleIrqDescriptor=$null} $baseline 'No consistent'
if ($cases -ne 25) { throw 'Missing refusal cases.' }
Write-Output 'PASS: wired and Intel baselines plus 25 refusal cases. Offline only.'
$cpu = $resources + @{deviceType=4; baseClass=2; subClass=128; progIf=0; barTypes=256; interruptSupport=7
    maximumMessages=16; largeRanges=0; ioRanges=0; edgeIrqs=3; sharedIrqs=0; distinctIrqNumbers=3; controllerSpan=$true}
$sample = $cpu | ConvertTo-Json | ConvertFrom-Json
if (!(Test-WindfallThreeInterruptSample $sample)) { throw 'Missing three-interrupt sample.' }
foreach ($key in $cpu.Keys) {
    if ($key -in 'schema','singleIrqDescriptor') { continue }
    $sample.$key = $null
    if (Test-WindfallThreeInterruptSample $sample) { throw "Missing $key was accepted." }
    $sample.$key = if ($cpu[$key] -is [bool]) { !$cpu[$key] } else { $cpu[$key] + 1 }
    if (Test-WindfallThreeInterruptSample $sample) { throw "Changed $key was accepted." }
    $sample.$key = $cpu[$key]
}
Write-Output 'PASS: three-interrupt comparison rejects incomplete or different samples.'
