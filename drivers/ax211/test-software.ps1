#requires -Version 7.2
# Offline Windows qualification. This command has no hardware or install mode.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$WdkRoot,
    [Parameter(Mandatory)][string]$RadioSource,
    [Parameter(Mandatory)][string]$Output,
    [string]$FirmwareFixture,
    [string]$PnvmFixture,
    [ValidateRange(1,50)][int]$Rounds = 10,
    [switch]$Stress,
    [switch]$MappedTransfers,
    [switch]$Sustained,
    [string]$SdkRoot = "${env:ProgramFiles(x86)}\Windows Kits\10",
    [string]$VisualStudioRoot,
    [switch]$FileCases,
    [switch]$MappedLimit
)
$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $false
if (!$IsWindows -or ![Environment]::Is64BitProcess) { throw 'Use 64-bit PowerShell on Windows.' }
if ([bool]$FirmwareFixture -ne [bool]$PnvmFixture) { throw 'Provide both fixtures or neither.' }
if ($MappedTransfers -and !$FirmwareFixture) { throw 'The mapped transfer test needs both pinned fixtures.' }
if ($MappedLimit -and !$MappedTransfers) { throw 'Use -MappedLimit with -MappedTransfers.' }
$repo = (Get-Item -LiteralPath "$PSScriptRoot/../..").FullName
$wdk = (Get-Item -LiteralPath $WdkRoot).FullName
$radio = (Get-Item -LiteralPath $RadioSource).FullName
$run = [IO.Path]::GetFullPath($Output, $PWD.Path)
foreach ($source in $repo, $wdk, $radio) {
    if ($run.StartsWith($source.TrimEnd('\') + '\', [StringComparison]::OrdinalIgnoreCase)) {
        throw 'Choose an output directory outside the source trees.'
    }
}
if (Test-Path -LiteralPath $run) { throw 'Choose a fresh output directory. Existing results are never reused.' }
$fixtureArgs = @{}
if ($FirmwareFixture) {
    $fixtureArgs.FirmwareFixture = (Get-Item -LiteralPath $FirmwareFixture).FullName
    $pnvm = (Get-Item -LiteralPath $PnvmFixture).FullName
    $fixtureArgs.PnvmFixture = $pnvm
}
$target = if ($env:CARGO_TARGET_DIR) {
    [IO.Path]::GetFullPath($env:CARGO_TARGET_DIR, $PWD.Path)
} else {
    Join-Path $run 'target'
}
$run = (New-Item -ItemType Directory -Path $run).FullName
$results = [ordered]@{
    schema = 1
    scope = 'AX211 software simulation'
    status = 'running'
    fixtures = [bool]$FirmwareFixture
    stress = [bool]$Stress
    sustained = [bool]$Sustained
    fileCases = [bool]$FileCases
    mappedLimit = [bool]$MappedLimit
    mapped = [ordered]@{}
    rounds = $Rounds
    startedUtc = [DateTime]::UtcNow.ToString('o')
    stages = [ordered]@{}
    counts = [ordered]@{}
    transfers = [ordered]@{}
    renewals = [ordered]@{}
    sha256 = [ordered]@{}
}
function Save-SoftwareReport {
    $json = $results | ConvertTo-Json -Depth 6
    [IO.File]::WriteAllText("$run/report.tmp", $json)
    [IO.File]::Move("$run/report.tmp", "$run/report.json", $true)
}
function Invoke-SoftwareStep([string]$StepName, [scriptblock]$Check) {
    $stage = [ordered]@{ status = 'running'; elapsedMs = 0 }
    $results.stages[$StepName] = $stage
    Save-SoftwareReport
    $timer = [Diagnostics.Stopwatch]::StartNew()
    $log = "$run/$StepName.log"
    try {
        & $Check *> $log
        $stage.status = 'passed'
        Write-Output "PASS $StepName"
    } catch {
        $stage.status = 'failed'
        throw "Failed $StepName. See $log. $($_.Exception.Message)"
    } finally {
        $stage.elapsedMs = $timer.ElapsedMilliseconds
        Save-SoftwareReport
    }
}
function Assert-SoftwareLog([string]$Name, [string]$Pattern, [int]$Expected = 1) {
    $found = @(Select-String -LiteralPath "$run/$Name.log" -Pattern $Pattern)
    if ($found.Count -ne $Expected) {
        throw "Missing or unexpected test results in $Name.log. Expected $Expected, found $($found.Count)."
    }
    return $found[0].Matches[0]
}
function Invoke-SimulatedTransfers([string]$Name, [string[]]$Flags, [int]$Expected, [switch]$Mapped) {
    $mode = $Name
    $program = $sim
    if ($Mapped) {
        $Name = "mapped-$Name"
        $program = $mappedSim
    }
    Invoke-SoftwareStep $Name {
        & dotnet $test --ax211 $program @Flags
        if ($LASTEXITCODE) { throw "Simulator returned $LASTEXITCODE." }
    }
    Invoke-SoftwareStep "$Name-evidence" {
        if ($Expected) {
            $parameters = @{}
            if ($mode -eq 'repeated') { $parameters.Rounds = $Expected }
            $measurements = @(& "$PSScriptRoot/read-transfer-log.ps1" -Log "$run/$Name.log" -Mode $mode @parameters)
            if ($measurements.Count -ne $Expected) { throw "Incomplete $Name run." }
            # Count only the large incompressible members for the lower bound.
            # The file cases have one such member in the last selection.
            $randomBytes = if ($mode -eq 'file-cases') { 160MB } else {
                ($measurements | Measure-Object -Property pairBytes -Sum).Sum - (200001L * $Expected)
            }
            $minimum = [int][Math]::Floor(($randomBytes - 1) / (2346L * 65536L))
            if ($Name -eq 'sustained' -and $minimum -lt 31) {
                throw 'Sustained transfer must exhaust all queue IDs on both RAM endpoints.'
            }
            $results.renewals[$Name] = & "$PSScriptRoot/read-renewal-log.ps1" -Log "$run/$Name.log" -Minimum $minimum -Rejected:$false
            if ($Mapped) {
                $frames = [long][Math]::Ceiling($randomBytes / 2346.0)
                $trace = & "$PSScriptRoot/read-mapped-log.ps1" -Log "$run/$Name.log" -MinimumFrames $frames -RequireVectors -RequireRouting @parameters
                if ($trace.retired -ne $results.renewals[$Name].local) {
                    throw 'Local simulator and Windows callback renewal counts disagree.'
                }
                $results.mapped[$mode] = $trace
            }
            $results.transfers[$Name] = $measurements
            $results.counts[$Name] = $Expected
        } elseif ($mode -eq 'limit') {
            # Check the original link and the retry independently. The fresh
            # upload must carry a full 384 MiB random member both ways.
            $frames = [long][Math]::Ceiling(384MB / 2346.0)
            $trace = & "$PSScriptRoot/read-mapped-log.ps1" -Log "$run/$Name.log" -MinimumFrames $frames -RequireVectors -RequireRouting -Exhausted
            $changes = & "$PSScriptRoot/read-renewal-log.ps1" -Log "$run/$Name.log" -Minimum 2 -Exhausted
            if ($trace.retired -ne $changes.local) { throw 'Inconsistent queue counts after exhaustion.' }
            $results.renewals[$Name] = $changes
            $results.mapped[$mode] = $trace
        } elseif ($mode -eq 'rejected-renewal') {
            $null = Assert-SoftwareLog $Name '^PASS: Queue renewal rejected during upload\. Clean inbox, no rediscovery and no replay\.$'
            $null = Assert-SoftwareLog $Name '^PASS: Fresh discovery and consent\. Both original names and hashes matched\.$'
            $results.renewals[$Name] = & "$PSScriptRoot/read-renewal-log.ps1" -Log "$run/$Name.log" -Minimum 1 -Rejected
            if ($Mapped) {
                $frames = [long][Math]::Ceiling(160MB / 2346.0)
                $trace = & "$PSScriptRoot/read-mapped-log.ps1" -Log "$run/$Name.log" -MinimumFrames $frames -Rejected -RequireVectors -RequireRouting
                if ($trace.retired -ne $results.renewals[$Name].local) {
                    throw 'The fresh simulator and Windows callback renewal counts disagree.'
                }
                $results.mapped[$mode] = $trace
            }
        } else {
            $trace = & "$PSScriptRoot/read-interruption-log.ps1" -Log "$run/$Name.log" -Mode $mode -Mapped:$Mapped
            if ($mode -eq 'recovery') { $results.counts[$Name] = $trace.summaries }
            if ($Mapped) { $results.mapped[$mode] = $trace }
        }
    }
}
$previousTarget = $env:CARGO_TARGET_DIR
$previousOffline = $env:CARGO_NET_OFFLINE
Push-Location -LiteralPath $repo
try {
    $env:CARGO_TARGET_DIR = $target
    $env:CARGO_NET_OFFLINE = 'true'
    $toolRoots = @{SdkRoot=$SdkRoot; VisualStudioRoot=$VisualStudioRoot}
    $base = "$run/baseline"
    $full = "$run/full"
    Invoke-SoftwareStep 'baseline' {
        & "$PSScriptRoot/build.ps1" @toolRoots -WdkRoot $wdk -Output $base -BuildReceiveDriver
    }
    Invoke-SoftwareStep 'saved-probe' {
        & "$PSScriptRoot/test-saved-probe.ps1" -Checker "$base/WindfallAx211Check.exe" -Output "$run/probe-samples"
    }
    Invoke-SoftwareStep 'intel-radio-policy' {
        & "$PSScriptRoot/build.ps1" @toolRoots -WdkRoot $wdk -Output "$run/intel" -IntelRadioOnly -SanitizeHostTests
        $results.sha256.intelDiagnostic = (Get-FileHash -LiteralPath "$run/intel/WindfallIntelRadio.exe").Hash
    }
    Invoke-SoftwareStep 'libraries' {
        & "$PSScriptRoot/build.ps1" @toolRoots -WdkRoot $wdk -Output $full -BuildReceiveDriver -BuildLifecycleLibrary -BuildControllerLibrary -SanitizeHostTests @fixtureArgs
    }
    Invoke-SoftwareStep 'driver-boundaries' {
        $null = Assert-SoftwareLog 'intel-radio-policy' '^PASS: 64 PHY sizes, target changes, notification ordering and counter bounds\. No WLAN calls\.$' 2
        $results.counts.intelPhySizesPerRun = 64
        & "$PSScriptRoot/test-lab-state.ps1"
        & "$PSScriptRoot/test-recovery-layout.ps1"
        $null = Assert-SoftwareLog 'baseline' '^PASS: Windows allocation samples, bounded memory descriptors and BAR checks\. No device access\.$'
        $null = Assert-SoftwareLog 'libraries' '^PASS: Windows allocation samples, bounded memory descriptors and BAR checks\. No device access\.$' 2
        $normal = Assert-SoftwareLog 'baseline' '^PASS: (\d+) host checks,'
        $results.counts.generated = [int]$normal.Groups[1].Value
        $checked = @(Select-String -LiteralPath "$run/libraries.log" -Pattern '^PASS: (\d+) host checks,')
        if ($checked.Count -ne 2 -or $checked[0].Line -ne $checked[1].Line) {
            throw 'Expected equal regular and sanitized host results.'
        }
        $results.counts.sanitized = [int]$checked[1].Matches[0].Groups[1].Value
        if ($results.counts.generated -le 0 -or
            ($FirmwareFixture -and $results.counts.sanitized -le $results.counts.generated) -or
            (!$FirmwareFixture -and $results.counts.sanitized -ne $results.counts.generated)) {
            throw 'Unexpected host check count for the selected fixture mode.'
        }
        $null = Assert-SoftwareLog 'libraries' '^PASS: AddressSanitizer host tests'
        $callbacks = '^PASS: identity probe callbacks, 64 power cycles, 128 simulated reads\. No driver loaded\.$'
        $null = Assert-SoftwareLog 'baseline' $callbacks
        $null = Assert-SoftwareLog 'libraries' $callbacks 2
        $results.counts.probeCallbackCyclesPerRun = 64
        $null = Assert-SoftwareLog 'libraries' '^PASS: integrated KMDF link check with PCIe control, no firmware or packet attachment\.$'
        $timerEvidence = '^PASS: passive watchdog, quiet expiry and 128 Windows timer callback races\.$'
        $null = Assert-SoftwareLog 'baseline' $timerEvidence
        $null = Assert-SoftwareLog 'libraries' $timerEvidence 2
        $results.counts.timerCallbacksPerRun = 128
        $ownership = '^PASS: calibration ownership and 720 capture, dispatch, stop and expiry orderings\.$'
        $null = Assert-SoftwareLog 'baseline' $ownership
        $null = Assert-SoftwareLog 'libraries' $ownership 2
        $results.counts.calibrationOrderings = 720
        $positions = '^PASS: saved queue exchanges, all 65536 positions and full-count aliasing\. No DMA evidence\.$'
        $null = Assert-SoftwareLog 'baseline' $positions
        $null = Assert-SoftwareLog 'libraries' $positions 2
        $results.counts.retirementPositionsPerRun = 65536
        if ($FirmwareFixture) {
            $null = Assert-SoftwareLog 'libraries' '^PASS: integrated registration, 24 startup faults and 64 RX/TX cycles\. CPU only\.$' 2
            $results.counts.integratedFaultsPerRun = 24
            $results.counts.integratedCyclesPerRun = 64
            $null = Assert-SoftwareLog 'libraries' '^PASS: PCIe control transport, 4 profiles and 37 injected faults\. RAM only\.$' 2
            $results.counts.controlProfilesPerRun = 4
            $results.counts.controlFaultsPerRun = 37
            $null = Assert-SoftwareLog 'libraries' '^PASS: mapped packet queues, 4 profiles and 19 injected faults\. RAM only\.$' 2
            $results.counts.mappedPacketFaultsPerRun = 19
            $null = Assert-SoftwareLog 'libraries' '^PASS: 24 receive IRQ scenarios, 8200 frames and two ring wraps\. RAM only\.$' 2
            $null = Assert-SoftwareLog 'libraries' '^PASS: 28 mixed IRQ scenarios, 65536 sends and 16 ring wraps\. RAM only\.$' 2
            $results.counts.mixedIrqScenariosPerRun = 28
            $null = Assert-SoftwareLog 'libraries' '^PASS: three interrupt descriptors, 64 generations and 52 RX/TX scenarios per route \(3 routes\)\. RAM only\.$' 2
            $results.counts.threeVectorScenariosPerRoute = 52
            $results.counts.threeVectorRoutesPerRun = 3
            $null = Assert-SoftwareLog 'libraries' '^PASS: KMDF MSI-X callbacks, six enable and disable orders\. RAM only\.$' 2
            $results.counts.msixCallbackOrdersPerRun = 6
            $null = Assert-SoftwareLog 'libraries' '^PASS: 21 interrupted or invalid final enables\. No context published\.$' 2
            $results.counts.msixRejectedEnablesPerRun = 21
            $null = Assert-SoftwareLog 'libraries' '^PASS: 8192 table and pending offsets, 14 interrupt mapping cases\. RAM only\.$' 2
            $results.counts.msixWindowCasesPerRun = 14
            $null = Assert-SoftwareLog 'libraries' '^PASS: 16 post-reset routing and DMA handoffs\. RAM only\.$' 2
            $results.counts.msixHandoffsPerRun = 16
            $null = Assert-SoftwareLog 'libraries' '^PASS: AX211 routing after 64 resets, 270 removal points and 42 injected faults\. RAM only\.$' 2
            $results.counts.msixResetsPerRun = 64
            $null = Assert-SoftwareLog 'libraries' '^PASS: 64 controller cycles with route loss and 8 failed starts\. RAM only\.$' 2
            $results.counts.msixControllerCyclesPerRun = 64
            $results.counts.msixFailedStartsPerRun = 8
            $results.counts.msixRemovalPointsPerRun = 270
            $results.counts.msixFaultsPerRun = 42
            $null = Assert-SoftwareLog 'libraries' '^PASS: 18 ownership and removal faults before stop or reset\. RAM only\.$' 2
            $results.counts.msixStopFaultsPerRun = 18
            $null = Assert-SoftwareLog 'libraries' '^PASS: 69 transient controller changes blocked all later register access\. RAM only\.$' 2
            $results.counts.msixControllerChangesPerRun = 69
            $null = Assert-SoftwareLog 'libraries' '^PASS: 91 removal points and 12 mode or route faults before mapping\. RAM only\.$' 2
            $results.counts.msixConfirmRemovalPointsPerRun = 91
            $results.counts.msixConfirmFaultsPerRun = 12
            $results.counts.threeVectorGenerationsPerRun = 64
            $results.counts.mixedIrqSequenceSendsPerRun = 65536
            $null = Assert-SoftwareLog 'libraries' '^PASS: 52 scheduler renewal scenarios, 2031616 sustained sends\. RAM only\.$' 2
            $null = Assert-SoftwareLog 'libraries' '^PASS: 65537 more sends after queue ID exhaustion and a fresh DMA lifetime\. RAM only\.$' 2
            $results.counts.renewalScenariosPerRun = 52
            $null = Assert-SoftwareLog 'libraries' '^PASS: 2688 single-bit renewal changes, 20 valid alternate assignments\. RAM only\.$' 2
            $results.counts.renewalBitChangesPerRun = 2688
            $results.counts.renewalResumeSendsPerRun = 65537
            $results.counts.renewalSendsPerRun = 2031616
            $null = Assert-SoftwareLog 'libraries' '^PASS: 128 threaded renewal races, both scheduler commands\. RAM only\.$' 2
            $results.counts.renewalRacesPerRun = 128
            $null = Assert-SoftwareLog 'libraries' '^PASS: 79 mapped scheduler cases, 61 control commands and 2031616 sends\. RAM only\.$' 2
            $results.counts.mappedSchedulerCasesPerRun = 79
            $results.counts.mappedSchedulerCommandsPerRun = 61
            $results.counts.mappedSchedulerSendsPerRun = 2031616
            $null = Assert-SoftwareLog 'libraries' '^PASS: 64 independent retirement races\. RAM only\.$' 2
            $results.counts.retirementRacesPerRun = 64
            $results.counts.receiveIrqScenariosPerRun = 24
            $results.counts.receiveIrqFramesPerRun = 8200
            $null = Assert-SoftwareLog 'libraries' '^PASS: 158 DMA faults,' 2
            $null = Assert-SoftwareLog 'libraries' '^PASS: 8 pinned calibration payloads and 16 boundary changes\. Memory only\.$' 2
            $results.counts.calibrationPayloads = 8
        }
        $null = Assert-SoftwareLog 'libraries' '^PASS: Inf2Cat /nocat'
        foreach ($file in 'WindfallAx211.sys','WindfallAx211.inf','receive-lab/WindfallAx211Rx.sys') {
            $hash = (Get-FileHash -LiteralPath "$full/$file").Hash
            if ((Get-FileHash -LiteralPath "$base/$file").Hash -ne $hash) {
                throw "The separate library build changed $file."
            }
            $results.sha256[$file] = $hash
        }
        foreach ($dir in $base,$full) {
            $packages = @(Get-ChildItem -LiteralPath $dir -File -Recurse | Where-Object Extension -In '.inf','.sys','.cat','.cab')
            if ($packages.Count -ne 3) { throw 'Unexpected driver packaging output.' }
        }
        foreach ($part in 'Lifecycle','Controller','Physical','Startup') {
            $lib = "Windfall$part.lib"
            $results.sha256[$lib] = (Get-FileHash -LiteralPath "$full/$part/$lib").Hash
        }
    }
    if ($FirmwareFixture) {
        Invoke-SoftwareStep 'pinned-pair' {
            & "$PSScriptRoot/test-pair.ps1" -Checker "$full/WindfallAx211Check.exe" -Firmware $fixtureArgs.FirmwareFixture -Pnvm $pnvm
        }
        Invoke-SoftwareStep 'pair-evidence' {
            $pair = Assert-SoftwareLog 'pinned-pair' '^PASS: ([1-9]\d*) offline checker cases\.'
            $results.counts.pair = [int]$pair.Groups[1].Value
        }
    }
    Invoke-SoftwareStep 'renewal-log' {
        & "$PSScriptRoot/test-renewal-log.ps1" -Output "$run/renewal-samples"
    }
    Invoke-SoftwareStep 'simulator' {
        & "$PSScriptRoot/build-sim.ps1" -RadioSource $radio -Stage "$run/radio"
    }
    $sim = "$run/windfall-sim.exe"
    Invoke-SoftwareStep 'simulator-evidence' {
        $rust = Assert-SoftwareLog 'simulator' 'test result: ok\. ([1-9]\d*) passed; 0 failed; 0 ignored;'
        $results.counts.rust = [int]$rust.Groups[1].Value
        Copy-Item -LiteralPath "$target/release/windfall-sim.exe" -Destination $sim
        $results.sha256.simulator = (Get-FileHash -LiteralPath $sim).Hash
    }
    foreach ($project in 'Protocol','App') {
        Invoke-SoftwareStep $project {
            & dotnet test "tests/Windfall.$project.Tests" -c Release --no-restore -m:1 -nr:false -p:UseSharedCompilation=false --disable-build-servers --results-directory "$run/results" --logger "trx;LogFileName=$project.trx"
            if ($LASTEXITCODE) { throw "Test process returned $LASTEXITCODE." }
            [xml]$trx = Get-Content -LiteralPath "$run/results/$project.trx" -Raw
            $counts = $trx.TestRun.ResultSummary.Counters
            if ([int]$counts.passed -lt 1 -or [int]$counts.passed -ne [int]$counts.total) {
                throw 'Not all test cases passed.'
            }
            $results.counts[$project] = [int]$counts.passed
        }
    }
    $test = "$run/harness/Windfall.UsbCheck.dll"
    Invoke-SoftwareStep 'harness' {
        & dotnet build tests/Windfall.UsbCheck -c Release --no-restore -o "$run/harness" -p:UseSharedCompilation=false --disable-build-servers
        if ($LASTEXITCODE) { throw "Build returned $LASTEXITCODE." }
        $results.sha256.harness = (Get-FileHash -LiteralPath $test).Hash
    }
    Invoke-SoftwareStep 'interruption-log' {
        & "$PSScriptRoot/test-interruption-log.ps1" -Output "$run/interruption-samples"
    }
    function Invoke-StandardTransfers([switch]$Mapped) {
        Invoke-SimulatedTransfers 'withdrawal' @('--revoke') 0 -Mapped:$Mapped
        Invoke-SimulatedTransfers 'reply-loss' @('--lose-reply') 0 -Mapped:$Mapped
        Invoke-SimulatedTransfers 'confirmation-loss' @('--lose-confirmation') 0 -Mapped:$Mapped
        Invoke-SimulatedTransfers 'recovery' @('--recovery') 0 -Mapped:$Mapped
        Invoke-SimulatedTransfers 'repeated' @('--rounds',[string]$Rounds) $Rounds -Mapped:$Mapped
        Invoke-SimulatedTransfers 'large' @('--large') 3 -Mapped:$Mapped
    }
    Invoke-StandardTransfers
    if ($FileCases) {
        Invoke-SoftwareStep 'file-log' {
            & "$PSScriptRoot/test-file-log.ps1" -Output "$run/file-samples"
        }
        Invoke-SimulatedTransfers 'file-cases' @('--file-cases') 3
    }
    if ($Stress) {
        Invoke-SimulatedTransfers 'rejected-renewal' @('--reject-renewal') 0
        Invoke-SimulatedTransfers 'stress' @('--stress') 3
    }
    if ($Sustained) { Invoke-SimulatedTransfers 'sustained' @('--sustained') 5 }
    if ($MappedTransfers) {
        $mappedSim = "$run/windfall-mapped.exe"
        Invoke-SoftwareStep 'mapped-log' {
            & "$PSScriptRoot/test-mapped-log.ps1" -Output "$run/mapped-samples"
            & "$PSScriptRoot/test-mapped-limit-log.ps1" -Output "$run/limit-samples"
        }
        Invoke-SoftwareStep 'mapped-build' {
            & "$PSScriptRoot/build-sim.ps1" @toolRoots -RadioSource $radio -Stage "$run/mapped-radio" -MappedWdkRoot $wdk
            Copy-Item -LiteralPath "$target/mapped-lab/release/windfall-sim.exe" -Destination $mappedSim
            $results.sha256.mapped = (Get-FileHash -LiteralPath $mappedSim).Hash
            if ($results.sha256.mapped -eq $results.sha256.simulator) { throw 'Missing Windows packet harness.' }
        }
        $oldImage = $env:WINDFALL_TEST_UCODE
        $oldPnvm = $env:WINDFALL_TEST_PNVM
        try {
            $env:WINDFALL_TEST_UCODE = $fixtureArgs.FirmwareFixture
            $env:WINDFALL_TEST_PNVM = $fixtureArgs.PnvmFixture
            Invoke-StandardTransfers -Mapped
            if ($FileCases) { Invoke-SimulatedTransfers 'file-cases' @('--file-cases') 3 -Mapped }
            if ($MappedLimit) { Invoke-SimulatedTransfers 'limit' @('--mapped-limit') 0 -Mapped }
            if ($Stress) {
                Invoke-SimulatedTransfers 'rejected-renewal' @('--reject-renewal') 0 -Mapped
                Invoke-SimulatedTransfers 'stress' @('--stress') 3 -Mapped
            }
        } finally {
            $env:WINDFALL_TEST_UCODE = $oldImage
            $env:WINDFALL_TEST_PNVM = $oldPnvm
        }
    }
    $results.status = 'passed'
} finally {
    Pop-Location
    $env:CARGO_TARGET_DIR = $previousTarget
    $env:CARGO_NET_OFFLINE = $previousOffline
    if ($results.status -ne 'passed') { $results.status = 'failed' }
    $results.finishedUtc = [DateTime]::UtcNow.ToString('o')
    Save-SoftwareReport
    Write-Output "Software report saved to $run/report.json"
}
