#requires -Version 7.2
# Build only an isolated simulator in a fresh sibling of the prepared radio sources.
# Never run a setup tool, real radio helper, or driver. No downloads.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$RadioSource,
    [Parameter(Mandatory)][string]$Stage,
    [string]$MappedWdkRoot,
    [string]$SdkRoot = "${env:ProgramFiles(x86)}\Windows Kits\10",
    [string]$VisualStudioRoot
)
$ErrorActionPreference = 'Stop'
if (!$IsWindows) { throw 'The simulator uses Windows local named pipes.' }
$source = (Resolve-Path -LiteralPath $RadioSource).Path
$stagePath = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Stage)
if ($stagePath.StartsWith($source + [IO.Path]::DirectorySeparatorChar, [StringComparison]::OrdinalIgnoreCase)) {
    throw 'Choose a fresh build folder outside the radio sources.'
}
function Get-NormalizedHash([string]$Path) {
    $bytes = [Text.Encoding]::UTF8.GetBytes([IO.File]::ReadAllText($Path).Replace("`r`n","`n"))
    [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($bytes))
}

$original = Join-Path $source 'crates/app/src/bin/windfall-t2u.rs'
if ((Get-NormalizedHash $original) -ne '4ED8714AD143D277B0E7B126010552D52618BE6410EAE87B4F09021B772486A7') {
    throw 'Expected the Preview 12 helper from docs/archer-radio.patch.'
}
$root = (New-Item -ItemType Directory -Path $stagePath).FullName
foreach ($item in 'assets','crates','smoltcp-0.12.0','Cargo.toml','Cargo.lock','LICENSE','THIRD_PARTY_LICENSES.md','windfall-tcp.patch') {
    Copy-Item -LiteralPath (Join-Path $source $item) -Destination $root -Recurse
}
# Check both prerequisites without modifying the prepared source.
$preview = (Resolve-Path "$PSScriptRoot/../../docs/archer-radio.patch").Path
git -C $root -c core.autocrlf=false apply --no-index --check --reverse $preview
if ($LASTEXITCODE) { throw 'Apply docs/archer-radio.patch to the pinned WinDrop source first.' }
git -C $root -c core.autocrlf=false apply --no-index --check --reverse --directory=smoltcp-0.12.0 windfall-tcp.patch
if ($LASTEXITCODE) { throw 'The prepared source needs the matching smoltcp patch.' }
$bin = Join-Path $root 'crates/app/src/bin'
$helper = Join-Path $bin 'windfall-sim.rs'
if ((Test-Path -LiteralPath $helper) -or (Test-Path -LiteralPath "$bin/sim")) {
    throw 'Use a clean radio source without simulator overlays.'
}
[IO.File]::WriteAllText($helper, [IO.File]::ReadAllText($original).Replace("`r`n","`n"))
$patch = Join-Path $root 'bridge.patch'
[IO.File]::WriteAllText($patch, [IO.File]::ReadAllText("$PSScriptRoot/sim/bridge.patch").Replace("`r`n","`n"))
git -C $bin -c core.autocrlf=false apply --no-index $patch
if ($LASTEXITCODE -or (Get-NormalizedHash $helper) -ne '5E60DEC0F157FBB73434A5C3B3C124036ACA98876A8DB1E4E905C78E144B4A3B') {
    throw 'Unexpected simulation entry point. Stopping before compilation.'
}
$modules = (New-Item -ItemType Directory -Path "$bin/sim").FullName
foreach ($module in 'firmware.rs','mod.rs','tests.rs','decoder.rs','transmit.rs','session.rs','scheduler.rs','packet-host.c') {
    Copy-Item -LiteralPath "$PSScriptRoot/sim/$module" -Destination $modules
}
foreach ($header in 'packet.h','probe.h','channel.h','pnvm-status.h','pnvm-wait.h','transmit.h','queue.h','queue-renew.h','tx-ring.h','rx-ring.h','packet-life.h','stream.h','service.h','capture.h','packet-work.h','packet-transport.h','startup.h','rx.h','session.h','bootstrap.h','layout.h','firmware.h') {
    Copy-Item -LiteralPath "$PSScriptRoot/$header" -Destination $modules
}
# Only the staged simulator compiles the host shim. Reuse the locked cc package.
git -C $root -c core.autocrlf=false apply --no-index "$PSScriptRoot/sim/decoder.patch"
if ($LASTEXITCODE) { throw 'Failed to prepare the offline packet codecs.' }
$target = if ($env:CARGO_TARGET_DIR) {
    [IO.Path]::GetFullPath($env:CARGO_TARGET_DIR, $PWD.Path)
} else {
    Join-Path $root 'target'
}
if ($MappedWdkRoot) {
    # Never overwrite the portable simulator used by the ordinary suite.
    $target = Join-Path $target 'mapped-lab'
    $objects = Join-Path $root 'mapped-objects'
    $toolRoots = @{SdkRoot=$SdkRoot; VisualStudioRoot=$VisualStudioRoot}
    & "$PSScriptRoot/build.ps1" @toolRoots -WdkRoot $MappedWdkRoot -Output $objects -MappedHostOnly
}
$flags = @('--manifest-path', "$root/Cargo.toml", '--locked', '--offline', '--release',
    '--bin', 'windfall-sim', '--target-dir', $target)
cargo test @flags
if ($LASTEXITCODE) { throw 'Simulation tests failed.' }
if ($MappedWdkRoot) {
    # Only the dedicated file test gets a single Windows callback endpoint.
    # The regular test suite uses multiple independent pairs in the same process.
    Copy-Item -LiteralPath "$PSScriptRoot/sim/mapped-lab.h" -Destination $modules
    $hostSource = Join-Path $modules 'packet-host.c'
    [IO.File]::WriteAllText($hostSource, "#define WF_MAPPED_LAB 1`n" + [IO.File]::ReadAllText($hostSource))
    cargo rustc @flags -p windrop -- -C "link-arg=$objects/mapped-lab.obj" -C "link-arg=$objects/mapped-thread.obj" -C link-arg=bcrypt.lib
} else {
    cargo build @flags
}
if ($LASTEXITCODE) { throw 'Simulator build failed.' }
Write-Output "Simulation only. Built $target/release/windfall-sim.exe"
