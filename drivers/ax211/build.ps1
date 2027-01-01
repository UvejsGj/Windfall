# Build only. No driver staging, device changes, signing or elevation.
param(
    [string] $WdkRoot,
    [string] $SdkRoot = "${env:ProgramFiles(x86)}\Windows Kits\10",
    [string] $SdkVersion = '10.0.26100.0',
    [string] $Output = "$PSScriptRoot\bin",
    [switch] $SanitizeHostTests,
    [switch] $ProbeCallbacksOnly,
    [switch] $MappedHostOnly,
    [switch] $IntelRadioOnly,
    [switch] $BuildReceiveDriver,
    [switch] $BuildStartupLibrary,
    [switch] $BuildControllerLibrary,
    [switch] $BuildPhysicalLibrary,
    [switch] $BuildLifecycleLibrary,
    [switch] $PrepareProbeSubmission,
    [string] $ProbeLinkRoot,
    [string] $FirmwareFixture,
    [string] $PnvmFixture,
    [string] $VisualStudioRoot,
    [switch] $CheckerOnly,
    [switch] $IntelObserveOnly
)
$ErrorActionPreference = 'Stop'
$hostModes = [int]$ProbeCallbacksOnly.IsPresent + [int]$MappedHostOnly.IsPresent + [int]$IntelRadioOnly.IsPresent +
    [int]$CheckerOnly.IsPresent + [int]$IntelObserveOnly.IsPresent
if ($hostModes -and ($hostModes -gt 1 -or
    $BuildReceiveDriver -or $BuildStartupLibrary -or
    $BuildControllerLibrary -or $BuildPhysicalLibrary -or $BuildLifecycleLibrary -or
    $PrepareProbeSubmission -or $ProbeLinkRoot -or $FirmwareFixture -or $PnvmFixture)) {
    throw 'Choose one host test target without driver, library, package or fixture options.'
}
if ($PnvmFixture -and !$FirmwareFixture) { throw 'Provide the pinned firmware with its calibration fixture.' }
if ($CheckerOnly -or $IntelObserveOnly) {
    if ($CheckerOnly -and $SanitizeHostTests) { throw 'Checker-only builds do not run tests.' }
    if (Test-Path -LiteralPath $Output) { throw 'Choose a fresh output directory for this SDK-only build.' }
} else {
    if (!$WdkRoot) { throw 'Provide -WdkRoot, or choose -CheckerOnly or -IntelObserveOnly.' }
    $wdk = (Resolve-Path -LiteralPath $WdkRoot).Path
}
if ($VisualStudioRoot) {
    $vs = (Get-Item -LiteralPath $VisualStudioRoot).FullName
} else {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    $vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
}
$SdkRoot = (Get-Item -LiteralPath $SdkRoot).FullName
if (!$vs) { throw 'Install Visual Studio C++ x64 build tools.' }
$version = (Get-Content "$vs\VC\Auxiliary\Build\Microsoft.VCToolsVersion.default.txt").Trim()
$vc = "$vs\VC\Tools\MSVC\$version"
$tools = "$vc\bin\Hostx64\x64"
$bin = (New-Item -ItemType Directory -Path $Output -Force).FullName
$km = "$wdk\Lib\$SdkVersion\km\x64"
$wdf = "$wdk\Lib\wdf\kmdf\x64\1.33"
$common = @('/nologo','/std:c17','/W4','/WX','/O2','/GS','/guard:cf','/external:W0',
    "/external:I$vc\include","/external:I$SdkRoot\Include\$SdkVersion\shared",
    "/external:I$SdkRoot\Include\$SdkVersion\ucrt")
if (!$CheckerOnly -and !$IntelObserveOnly) { $common += "/external:I$wdk\Include\$SdkVersion\shared" }
$wdkHeaders = @('/D_AMD64_','/DAMD64','/D_WIN64','/D_WIN32_WINNT=0x0A00',
    '/DNTDDI_VERSION=0x0A00000B','/DKMDF_VERSION_MAJOR=1','/DKMDF_VERSION_MINOR=33',
    "/external:I$wdk\Include\$SdkVersion\km","/external:I$wdk\Include\wdf\kmdf\1.33")
$userPaths = @("/libpath:$vc\lib\x64", "/libpath:$SdkRoot\Lib\$SdkVersion\ucrt\x64",
    "/libpath:$SdkRoot\Lib\$SdkVersion\um\x64")

$user = @('/MT',"/external:I$SdkRoot\Include\$SdkVersion\um")
$userLibs = $userPaths + @('cfgmgr32.lib', 'bcrypt.lib','advapi32.lib', 'iphlpapi.lib', 'ole32.lib')
function Build-WindfallUserProgram([string]$Target, [string]$Name) {
    & "$tools\cl.exe" @common @user "$PSScriptRoot\$Target.c" "/Fo$bin\$Target.obj" "/Fe$bin\$Name.exe" /link /WX /guard:cf /Brepro @userLibs
    if ($LASTEXITCODE) { throw "$Name compilation failed." }
}
if ($CheckerOnly) {
    Build-WindfallUserProgram 'check' 'WindfallAx211Check'
    Write-Output 'Built the Windows inventory checker only. No device access or driver build.'
    return
}

if ($IntelRadioOnly -or $IntelObserveOnly) {
    # Never launch the live diagnostic from a build. The offline fixture
    # has no WLAN import and exercises only the evidence rules.
    $windows = @('/MT',"/external:I$SdkRoot\Include\$SdkVersion\um")
    $diagnostic, $source, $test = if ($IntelObserveOnly) {
        'WindfallIntelObserve','intel-observe','intel-observe-tests'
    } else {
        'WindfallIntelRadio','intel-radio','intel-scan-tests'
    }
    foreach ($name in @($test,$diagnostic)) {
        $unit = if ($name -eq $diagnostic) { $source } else { $name }
        $libs = if ($name -eq $diagnostic) {
            @('wlanapi.lib','cfgmgr32.lib','advapi32.lib','iphlpapi.lib','ole32.lib')
        } else { @() }
        & "$tools\cl.exe" @common @windows "$PSScriptRoot\$unit.c" "/Fo$bin\$name.obj" "/Fe$bin\$name.exe" /link /WX /guard:cf /Brepro @userPaths @libs
        if ($LASTEXITCODE) { throw "$name compilation failed." }
    }
    $imports = & "$tools\dumpbin.exe" /nologo /imports "$bin\$diagnostic.exe"
    if ($LASTEXITCODE) { throw 'Cannot check Native Wi-Fi imports.' }
    $wlanCalls = foreach ($line in $imports) {
        if ($line -match '^\s+[0-9A-Fa-f]+\s+(Wlan\w+)\s*$') { $Matches[1] }
    }
    $expected = 'WlanOpenHandle','WlanCloseHandle','WlanQueryInterface','WlanFreeMemory'
    if ($IntelObserveOnly) { $expected += 'WlanGetInterfaceCapability' }
    else { $expected += 'WlanRegisterNotification','WlanScan' }
    if (!$wlanCalls -or (Compare-Object $expected $wlanCalls -CaseSensitive)) { throw 'Unexpected Native Wi-Fi imports.' }
    $deps = & "$tools\dumpbin.exe" /nologo /dependents "$bin\$test.exe"
    if ($LASTEXITCODE -or ($deps -match 'wlanapi\.dll')) { throw 'Offline tests cannot depend on WLAN.' }
    & "$bin\$test.exe"
    if ($LASTEXITCODE) { throw 'Intel radio policy tests failed.' }
    if ($SanitizeHostTests) {
        & "$tools\cl.exe" @common @windows /fsanitize=address /Z7 "$PSScriptRoot\$test.c" "/Fo$bin\intel-asan.obj" "/Fe$bin\intel-asan.exe" /link /WX /debug /incremental:no @userPaths
        if ($LASTEXITCODE) { throw 'Intel radio AddressSanitizer build failed.' }
        $previous = $env:PATH
        try {
            $env:PATH = "$tools;$previous"
            & "$bin\intel-asan.exe"
            if ($LASTEXITCODE) { throw 'Intel radio AddressSanitizer tests failed.' }
        } finally { $env:PATH = $previous }
    }
    Write-Output 'Built user-mode Intel diagnostic. No live test or scan performed.'
    return
}

if ($MappedHostOnly) {
    # Match the Rust simulator's dynamic CRT. No kernel objects or import libraries.
    & "$tools\cl.exe" @common /MD /c /DWF_RADIO_HOST_TEST "/external:I$SdkRoot\Include\$SdkVersion\um" `
        "$PSScriptRoot\renewal-thread.c" "/Fo$bin\mapped-thread.obj"
    if ($LASTEXITCODE) { throw 'Mapped test thread compilation failed.' }
    & "$tools\cl.exe" @common @wdkHeaders /MD /c /DWF_RADIO_HOST_TEST /DWF_MAPPED_LAB `
        /DWDF_EVERYTHING_ALWAYS_AVAILABLE "$PSScriptRoot\mapped-lab.c" "/Fo$bin\mapped-lab.obj"
    if ($LASTEXITCODE) { throw 'Mapped packet harness compilation failed.' }
    return
}

# This target can run independently of every kernel build and has no SYS input.
function Test-DriverCallbacks([switch] $Sanitize, [switch] $Radio) {
    $name = if ($Sanitize) { 'probe-callbacks-asan' } else { 'probe-callbacks' }
    $unit = 'probe-callback-tests.c'
    $define = '/DWF_PROBE_HOST_TEST'
    $arguments = @()
    $libs = @()
    $extra = @()
    $expected = @('KERNEL32.dll')
    if ($Radio) {
        $name = $name.Replace('probe-', 'radio-')
        $unit = 'radio-driver-tests.c'
        $define = '/DWF_RADIO_HOST_TEST'
        $arguments = @((Get-Item -LiteralPath $FirmwareFixture).FullName, (Get-Item -LiteralPath $PnvmFixture).FullName)
        $libs += 'bcrypt.lib'
        $expected += 'bcrypt.dll'
    }
    if ($Sanitize) {
        $extra = @('/fsanitize=address','/Z7')
        $expected += 'clang_rt.asan_dynamic-x86_64.dll'
    }
    if ($Radio) {
        # SDK synchronization for the user-mode harness only. Keep its
        # headers and linked object out of the driver and static libraries.
        $thread = "$bin\$name-thread.obj"
        & "$tools\cl.exe" @common /MT /c $define @extra "/external:I$SdkRoot\Include\$SdkVersion\um" `
            "$PSScriptRoot\renewal-thread.c" "/Fo$thread"
        if ($LASTEXITCODE) { throw "$name worker compilation failed." }
        $libs += $thread
    }
    & "$tools\cl.exe" @common @wdkHeaders /MT $define /DWDF_EVERYTHING_ALWAYS_AVAILABLE @extra `
        "$PSScriptRoot\$unit" "/Fo$bin\$name.obj" "/Fe$bin\$name.exe" /link /WX /incremental:no @userPaths @libs
    if ($LASTEXITCODE) { throw "$name compilation failed." }
    $deps = & "$tools\dumpbin.exe" /nologo /dependents "$bin\$name.exe"
    if ($LASTEXITCODE) { throw 'Cannot inspect callback test dependencies.' }
    $images = @($deps | Where-Object { $_ -match '^\s+\S+\.(dll|sys|exe)\s*$' } | ForEach-Object { $_.Trim() })
    if (Compare-Object $expected $images) { throw 'Unexpected callback test dependencies.' }
    $previousPath = $env:PATH
    try {
        if ($Sanitize) { $env:PATH = "$tools;$previousPath" }
        & "$bin\$name.exe" @arguments
        if ($LASTEXITCODE) { throw "$name tests failed." }
    } finally { $env:PATH = $previousPath }
}
Test-DriverCallbacks
if ($SanitizeHostTests) { Test-DriverCallbacks -Sanitize }
if ($ProbeCallbacksOnly) { return }
if ($PnvmFixture) {
    Test-DriverCallbacks -Radio
    if ($SanitizeHostTests) { Test-DriverCallbacks -Radio -Sanitize }
}

$kernel = @('/kernel','/Zl') + $wdkHeaders
& "$tools\cl.exe" @common @kernel /c "$PSScriptRoot\driver.c" "/Fo$bin\driver.obj"
if ($LASTEXITCODE) { throw 'KMDF compilation failed.' }
# Only driver.obj enters the read-only probe. The opt-in RX binary has no INF.
$archiveFlags = @('/experimental:deterministic',"/pathmap:$bin=.")
& "$tools\cl.exe" @common @kernel @archiveFlags /c "$PSScriptRoot\common-buffer.c" "/Fo$bin\common-buffer.obj"
if ($LASTEXITCODE) { throw 'Common-buffer adapter compilation failed.' }
$driverFlags = @('/nologo','/WX','/driver','/machine:x64','/subsystem:native','/entry:FxDriverEntry',
    '/nodefaultlib','/guard:cf','/dynamicbase','/nxcompat','/integritycheck','/Brepro',"/libpath:$km","/libpath:$wdf")
$driverLibs = @('WdfDriverEntry.lib','WdfLdr.lib','ntoskrnl.lib','hal.lib','wmilib.lib','wdmguid.lib','BufferOverflowFastFailK.lib')
& "$tools\link.exe" @driverFlags "/out:$bin\WindfallAx211.sys" "$bin\driver.obj" @driverLibs
if ($LASTEXITCODE) { throw 'KMDF link failed.' }
& "$tools\dumpbin.exe" /nologo /imports "$bin\WindfallAx211.sys" | Set-Content "$bin\imports.txt"
if ($LASTEXITCODE) { throw 'Image inspection failed.' }

if ($BuildReceiveDriver) {
    $rx = (New-Item -ItemType Directory -Path "$bin\receive-lab" -Force).FullName
    # Analyze packet code separately. Neither driver links these functions.
    & "$tools\cl.exe" @common @kernel @archiveFlags /analyze /analyze:external- /c "$PSScriptRoot\packet-kernel.c" "/Fo$rx\packet-kernel.obj"
    if ($LASTEXITCODE) { throw 'Offline packet analysis failed.' }
    & "$tools\cl.exe" @common @kernel /DWF_AX211_RX=1 /c "$PSScriptRoot\driver.c" "/Fo$rx\receive.obj"
    if ($LASTEXITCODE) { throw 'Receive driver compilation failed.' }
    & "$tools\link.exe" @driverFlags "/out:$rx\WindfallAx211Rx.sys" "/map:$rx\receive.map" "$rx\receive.obj" "$bin\common-buffer.obj" @driverLibs
    if ($LASTEXITCODE) { throw 'Receive driver link failed.' }
    & "$tools\dumpbin.exe" /nologo /imports "$rx\WindfallAx211Rx.sys" | Set-Content "$rx\imports.txt"
    if ($LASTEXITCODE) { throw 'Receive driver inspection failed.' }
    Write-Output 'Built unsigned receive-lab image only. Package checks below cover the identity probe.'
}

if ($BuildStartupLibrary -or $BuildPhysicalLibrary -or $BuildLifecycleLibrary) {
    $startup = (New-Item -ItemType Directory -Path "$bin\startup" -Force).FullName
    & "$tools\cl.exe" @common @kernel @archiveFlags /analyze /analyze:external- /c "$PSScriptRoot\startup-kmdf.c" "/Fo$startup\startup-kmdf.obj"
    if ($LASTEXITCODE) { throw 'Startup callbacks failed to compile.' }
    # Relative member names keep local workspace paths out of the archive.
    Push-Location -LiteralPath $bin
    try {
        & "$tools\lib.exe" /nologo /WX /Brepro /out:startup\WindfallStartup.lib startup\startup-kmdf.obj
        if ($LASTEXITCODE) { throw 'Startup library build failed.' }
    } finally {
        Pop-Location
    }
    Write-Output 'Built standalone KMDF startup library. Neither SYS includes these callbacks.'
}

if ($BuildPhysicalLibrary -or $BuildLifecycleLibrary) {
    $physical = (New-Item -ItemType Directory -Path "$bin\physical" -Force).FullName
    & "$tools\cl.exe" @common @kernel @archiveFlags /analyze /analyze:external- /c "$PSScriptRoot\physical-kmdf.c" "/Fo$physical\physical-kmdf.obj"
    if ($LASTEXITCODE) { throw 'Physical backend failed to compile.' }
    Push-Location -LiteralPath $bin
    try {
        & "$tools\lib.exe" /nologo /WX /Brepro /out:physical\WindfallPhysical.lib physical\physical-kmdf.obj startup\startup-kmdf.obj
        if ($LASTEXITCODE) { throw 'Physical library build failed.' }
    } finally {
        Pop-Location
    }
    Write-Output 'Built static physical backend only. Neither SYS includes this code.'
}

if ($BuildLifecycleLibrary) {
    $life = (New-Item -ItemType Directory -Path "$bin\lifecycle" -Force).FullName
    & "$tools\cl.exe" @common @kernel @archiveFlags /analyze /analyze:external- /c "$PSScriptRoot\lifecycle-kmdf.c" "/Fo$life\lifecycle-kmdf.obj"
    if ($LASTEXITCODE) { throw 'KMDF lifecycle compilation failed.' }
    Push-Location -LiteralPath $bin
    try {
        & "$tools\lib.exe" /nologo /WX /Brepro /out:lifecycle\WindfallLifecycle.lib lifecycle\lifecycle-kmdf.obj physical\physical-kmdf.obj startup\startup-kmdf.obj
        if ($LASTEXITCODE) { throw 'Lifecycle library build failed.' }
        $symbols = & "$tools\dumpbin.exe" /nologo /linkermember:1 lifecycle\WindfallLifecycle.lib
        if ($LASTEXITCODE) { throw 'Lifecycle library inspection failed.' }
        if ($symbols -match '\b(?:Fx)?DriverEntry\b') { throw 'Lifecycle library includes a driver entry point.' }
        foreach ($entry in 'Create','OpenPackets','OpenWatched','ReplyExpired','BindStation','RevokeChannel','Enqueue','Capture','Signal','Wake','SubmitPage','Service','ServiceAt','Next','Poll','StageTx','Handoff','HandoffAt','Tx','Refill','PostRx') {
            if (!($symbols -match "\bWfLifecycle$entry\b")) { throw "Missing WfLifecycle$entry" }
        }
    } finally {
        Pop-Location
    }
    Write-Output 'Built static lifecycle library only. Neither SYS includes this code.'

    # Resolve the entire entry-to-device graph. No runnable provider, INF,
    # embedded firmware, service, installer or signing target for this check.
    foreach ($unit in 'radio-driver','radio-link-check') {
        & "$tools\cl.exe" @common @kernel @archiveFlags /analyze /analyze:external- /c "$PSScriptRoot\$unit.c" "/Fo$life\$unit.obj"
        if ($LASTEXITCODE) { throw "Compilation failed for $unit." }
    }
    & "$tools\link.exe" @driverFlags "/out:$life\link-check.bin" "/map:$life\link-check.map" `
        "$life\radio-driver.obj" "$life\radio-link-check.obj" "$life\WindfallLifecycle.lib" @driverLibs cng.lib
    if ($LASTEXITCODE) { throw 'Integrated KMDF link check failed.' }
    $map = Get-Content -LiteralPath "$life\link-check.map" -Raw
    foreach ($symbol in 'DriverEntry','WfRadioSource','WfLifecycleCreate','WfPhysicalOpen',
        'WfStartupWait','WfLifecycleOpenWatched','WfLifecycleTx','WfLifecycleNext','WfPhysicalClose',
        'WfLifecycleControl','WfPhysicalPort','WfStartupReceive','WfStartupAssign') {
        if ($map -notmatch "\b$symbol\b") { throw "Missing integrated symbol $symbol." }
    }
    Write-Output 'PASS: integrated KMDF link check with PCIe control, no firmware or packet attachment.'
}

if ($BuildControllerLibrary) {
    $control = (New-Item -ItemType Directory -Path "$bin\controller" -Force).FullName
    & "$tools\cl.exe" @common @kernel @archiveFlags /analyze /analyze:external- /c "$PSScriptRoot\controller-kmdf.c" "/Fo$control\controller-kmdf.obj"
    if ($LASTEXITCODE) { throw 'Controller callbacks failed to compile.' }
    Push-Location -LiteralPath $control
    try {
        & "$tools\lib.exe" /nologo /WX /Brepro /out:WindfallController.lib controller-kmdf.obj
        if ($LASTEXITCODE) { throw 'Controller library build failed.' }
    } finally {
        Pop-Location
    }
    Write-Output 'Built standalone power controller library. No SYS or startup integration.'
}

# Run the WDK's static checks on a private build copy. Never call SetupAPI
# to install this package. Catalog generation is a separate opt-in step.
$template = [IO.File]::ReadAllText("$PSScriptRoot\WindfallAx211.inx")
$header = [IO.File]::ReadAllText("$PSScriptRoot\probe.h")
$model = [regex]::Match($header, '(?m)^#define WF_PCI_ID L"([^"]+)"').Groups[1].Value.Replace('\\','\')
$matchesInInf = [regex]::Matches($template, '(?im)^%Device%\s*=\s*Probe,\s*(\S+)')
if (!$model -or $matchesInInf.Count -ne 1 -or $matchesInInf[0].Groups[1].Value -cne $model) {
    throw 'The probe and INF must match exactly one identical hardware ID.'
}
$inf = "$bin\WindfallAx211.inf"
[IO.File]::WriteAllText($inf, ($template -replace '\r?\n', [Environment]::NewLine), [Text.Encoding]::Unicode)
foreach ($mode in '/w','/h') {
    & "$wdk\tools\$SdkVersion\x64\infverif.exe" $mode $inf
    if ($LASTEXITCODE) { throw "InfVerif $mode failed." }
    Write-Output "PASS: InfVerif $mode"
}

# Limit signability checks to a private copy of these two files. No catalog,
# signing key, installation, or changes to the Windows driver store.
$package = (New-Item -ItemType Directory -Path (Join-Path $bin ('validation-' + [guid]::NewGuid()))).FullName
try {
    Copy-Item -LiteralPath $inf, "$bin\WindfallAx211.sys" -Destination $package
    & "$wdk\bin\$SdkVersion\x86\Inf2Cat.exe" "/driver:$package" /os:10_CO_X64,10_NI_X64,10_GE_X64 /nocat
    if ($LASTEXITCODE) { throw 'Inf2Cat signability checks failed.' }
    Write-Output 'PASS: Inf2Cat /nocat'
} finally {
    foreach ($name in 'WindfallAx211.inf','WindfallAx211.sys') {
        $copy = Join-Path $package $name
        if (Test-Path -LiteralPath $copy -PathType Leaf) { Remove-Item -LiteralPath $copy }
    }
    [IO.Directory]::Delete($package, $false)
}

Build-WindfallUserProgram 'check' 'WindfallAx211Check'
Build-WindfallUserProgram 'tests' 'WindfallAx211Tests'
$hostArgs = @()
if ($FirmwareFixture) {
    $hostArgs = @('--cycle-file', (Get-Item -LiteralPath $FirmwareFixture).FullName)
    if ($PnvmFixture) {
        $hostArgs += @('--pnvm-file', (Get-Item -LiteralPath $PnvmFixture).FullName)
    }
}
& "$bin\WindfallAx211Tests.exe" @hostArgs
if ($LASTEXITCODE) { throw 'Probe tests failed.' }

if ($SanitizeHostTests) {
    # Separate host executable. Keep sanitizer dependencies out of the checker and SYS.
    & "$tools\cl.exe" @common @user /fsanitize=address /Z7 "$PSScriptRoot\tests.c" "/Fo$bin\tests-asan.obj" "/Fe$bin\tests-asan.exe" /link /WX /debug /incremental:no @userLibs
    if ($LASTEXITCODE) { throw 'AddressSanitizer compilation failed.' }
    $previous = $env:PATH
    try {
        $env:PATH = "$tools;$previous"
        & "$bin\tests-asan.exe" @hostArgs
        if ($LASTEXITCODE) { throw 'AddressSanitizer tests failed.' }
        Write-Output 'PASS: AddressSanitizer host tests'
    } finally {
        $env:PATH = $previous
    }
}

if ($PrepareProbeSubmission) {
    # The submission has its own object, detached public symbols and
    # private staging directory. Never enumerate an existing build tree.
    . "$PSScriptRoot\prepare-probe.ps1"
    New-WindfallProbeSubmission
}
