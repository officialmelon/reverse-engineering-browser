<#
.SYNOPSIS
Builds the pinned, instrumented Brave for Windows x64, on your PC or in CI.

.DESCRIPTION
The Windows counterpart of bootstrap-brave.sh, sync-browser-integration.sh and
brave-toolchain.sh build. Run it again with the same -Root after an
interruption; it continues where it stopped.

Needs, and checks before doing anything:
  Visual Studio 2026 with "Desktop development with C++" and the ATL and MFC
  components; Windows SDK 10.0.28000.0 with "Debugging Tools for Windows";
  Node.js 24.16 or newer (below 27) with corepack or pnpm; Git; Python 3;
  Windows Developer Mode; an NTFS or ReFS folder with a short path and no
  spaces, and about 120 GB free.

Steps: Check, Sync (download about 30 GB, apply the integration), Build,
Package (copy the runnable browser to -Destination), Test (let that copy open
a page). The default, All, runs them in that order.

.EXAMPLE
powershell -ExecutionPolicy Bypass -File scripts\windows\build-brave.ps1 -Root D:\b -Step Check
.EXAMPLE
powershell -ExecutionPolicy Bypass -File scripts\windows\build-brave.ps1 -Root D:\b
#>
param(
    # The work directory, on any drive. Keep it short: Chromium's paths are long.
    [Parameter(Mandatory = $true)][string]$Root,
    [ValidateSet('All', 'Check', 'Sync', 'Overlay', 'Build', 'Package', 'Test')][string]$Step = 'All',
    # Where Package puts the browser. Defaults to <Root>\dist.
    [string]$Destination,
    # Parallel compile jobs. Lower it if the PC runs out of memory.
    [int]$Jobs = 0,
    # Unix time in seconds at which a Build stops with exit code 124 (CI).
    [long]$Deadline = 0,
    # Free space to insist on. Defaults to what the remaining work needs.
    [int]$MinimumFreeGB = -1
)

$ErrorActionPreference = 'Stop'
$repository = (Resolve-Path "$PSScriptRoot\..\..").Path
$integration = "$repository\browser\integration\brave"
$stage = "$PSScriptRoot\build-brave-stage.py"
$Root = [IO.Path]::GetFullPath($Root).TrimEnd('\')
if (-not $Destination) { $Destination = "$Root\dist" }
$chromium = "$Root\src"
$brave = "$chromium\brave"
$output = "$chromium\out\Static"
$state = "$Root\reb-state"
# Brave asks for any pnpm from this one up, and Corepack then takes the newest,
# prereleases included, which can refuse Brave's settings.
# This is the version web-discovery-project, one of Brave's parts, insists on.
$pnpmVersion = '11.25.0'
$stacks = @(
    @{ Name = 'brave'; Source = "$integration\patches"; Checkout = $brave },
    @{ Name = 'chromium'; Source = "$integration\patches\chromium"; Checkout = $chromium },
    @{ Name = 'v8'; Source = "$integration\patches\v8"; Checkout = "$chromium\v8" }
)

function Get-Pin([string]$Name) {
    (Get-Content -Raw "$repository\browser\config\$Name").Trim()
}

function Invoke-Checked([string]$Program) {
    & $Program @args
    if ($LASTEXITCODE -ne 0) { throw "$Program $args failed with exit code $LASTEXITCODE" }
}

# Windows PowerShell turns redirected stderr into a terminating error.
function Get-Output([scriptblock]$Command) {
    $previous = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try { & $Command 2>$null }
    catch { }
    finally { $ErrorActionPreference = $previous }
}

function Find-VisualStudio {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    if (-not (Test-Path $vswhere)) { return $null }
    & $vswhere -latest -version '[18.0,19.0)' -products * -property installationPath `
        -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 Microsoft.VisualStudio.Component.VC.ATLMFC
}

function Set-BuildEnvironment {
    $env:DEPOT_TOOLS_WIN_TOOLCHAIN = '0'
    if (-not $env:vs2026_install) { $env:vs2026_install = Find-VisualStudio }
    $env:COREPACK_ENABLE_DOWNLOAD_PROMPT = '0'
    $env:PYTHONUTF8 = '1'
    # Brave's scripts call pnpm by name and must get the same version.
    if (Get-Command corepack -ErrorAction SilentlyContinue) {
        $shims = "$state\bin"
        if ($Step -ne 'Check') {
            New-Item -ItemType Directory -Force $shims | Out-Null
            Set-Content -Encoding ascii "$shims\pnpm.cmd" "@corepack pnpm@$pnpmVersion %*"
            $env:PATH = "$shims;$env:PATH"
        }
    }
    # Brave cannot be checked out beneath another repository's discovery.
    $env:GIT_CEILING_DIRECTORIES = $Root
    # For every Git process of this build only; your own settings stay as they are.
    $env:GIT_CONFIG_COUNT = '3'
    $env:GIT_CONFIG_KEY_0 = 'core.autocrlf'; $env:GIT_CONFIG_VALUE_0 = 'false'
    $env:GIT_CONFIG_KEY_1 = 'core.longpaths'; $env:GIT_CONFIG_VALUE_1 = 'true'
    $env:GIT_CONFIG_KEY_2 = 'core.filemode'; $env:GIT_CONFIG_VALUE_2 = 'false'
}

function Test-Prerequisites {
    $missing = New-Object System.Collections.Generic.List[string]

    if (-not [Environment]::Is64BitOperatingSystem) { $missing.Add('A 64-bit Windows.') }
    if (-not (Find-VisualStudio)) {
        $missing.Add('Visual Studio 2026 (Community is enough) with the "Desktop development with C++" workload and the "C++ ATL" and "C++ MFC" components for the latest build tools. Add them in the Visual Studio Installer, or install with: winget install Microsoft.VisualStudio.Community --override "--add Microsoft.VisualStudio.Workload.NativeDesktop --add Microsoft.VisualStudio.Component.VC.ATLMFC --includeRecommended --passive"')
    }
    $kits = "${env:ProgramFiles(x86)}\Windows Kits\10"
    if (-not (Test-Path "$kits\Include\10.0.28000.0\um\windows.h")) {
        $missing.Add('Windows SDK 10.0.28000.0: https://developer.microsoft.com/windows/downloads/windows-sdk/')
    }
    if (-not (Test-Path "$kits\Debuggers\x64\dbghelp.dll")) {
        $missing.Add('"Debugging Tools for Windows": Settings > Apps > Installed apps > Windows Software Development Kit > Modify > Change.')
    }

    $node = $null
    if (Get-Command node -ErrorAction SilentlyContinue) { $node = [string](Get-Output { node -p process.versions.node }) }
    if (-not $node -or [version]$node -lt [version]'24.16.0' -or [version]$node -ge [version]'27.0.0') {
        $missing.Add("Node.js 24.16 or newer, below 27 (found: $(if ($node) { $node } else { 'none' })). https://nodejs.org/")
    }
    if (-not (Get-Command corepack -ErrorAction SilentlyContinue) -and -not (Get-Command pnpm -ErrorAction SilentlyContinue)) {
        $missing.Add('corepack or pnpm: npm install -g corepack')
    }
    if (-not (Get-Command git -ErrorAction SilentlyContinue)) { $missing.Add('Git: https://git-scm.com/') }
    $python = [string](Get-Output { python -c "import sys; print(sys.version_info >= (3, 9))" })
    if ($python -ne 'True') { $missing.Add('Python 3.9 or newer, started by "python": https://www.python.org/downloads/') }

    $unlock = Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\AppModelUnlock' -ErrorAction SilentlyContinue
    if (-not $unlock -or $unlock.AllowDevelopmentWithoutDevLicense -ne 1) {
        $missing.Add('Developer Mode (Brave refuses to build without it): Settings > System > For developers (or Advanced) > Developer Mode.')
    }
    $files = Get-ItemProperty 'HKLM:\SYSTEM\CurrentControlSet\Control\FileSystem' -ErrorAction SilentlyContinue
    if (-not $files -or $files.LongPathsEnabled -ne 1) {
        Write-Warning 'Windows long paths are off. If the build reports a path that is too long, enable LongPathsEnabled.'
    }

    if ($Root -match '\s') { $missing.Add("A work directory without spaces, not '$Root'.") }
    if ($Root.Length -gt 24) { Write-Warning "'$Root' is long; something short such as D:\b is safer." }
    $drive = New-Object IO.DriveInfo ([IO.Path]::GetPathRoot($Root))
    if (-not $drive.IsReady) {
        $missing.Add("Drive $($drive.Name) is not ready.")
    }
    else {
        if ($drive.DriveFormat -notin 'NTFS', 'ReFS') {
            $missing.Add("An NTFS or ReFS drive; $($drive.Name) is $($drive.DriveFormat).")
        }
        $needed = $MinimumFreeGB
        if ($needed -lt 0) {
            $needed = if (Test-Path "$output\obj") { 20 } elseif (Test-Path "$state\sources") { 70 } else { 120 }
        }
        $free = [math]::Floor($drive.AvailableFreeSpace / 1GB)
        Write-Host "Free on $($drive.Name) $free GB; this run asks for $needed GB."
        if ($free -lt $needed) { $missing.Add("$needed GB free on $($drive.Name) (found $free GB).") }
    }

    if ($missing.Count) {
        Write-Host ''
        Write-Host 'Missing:' -ForegroundColor Red
        foreach ($item in $missing) { Write-Host "  - $item" }
        throw "Install what is listed above, then run this again. ($($missing.Count) missing)"
    }
    Write-Host 'Prerequisites are present.'
}

# The stacks as Git can apply them: a checkout with autocrlf has CRLF patches.
function Copy-Patches {
    $copy = "$state\new-patches"
    if (Test-Path $copy) { Remove-Item -Recurse -Force $copy }
    foreach ($stack in $stacks) {
        New-Item -ItemType Directory -Force "$copy\$($stack.Name)" | Out-Null
        foreach ($patch in Get-ChildItem "$($stack.Source)\*.patch" -File) {
            $text = [IO.File]::ReadAllText($patch.FullName).Replace("`r`n", "`n")
            [IO.File]::WriteAllText("$copy\$($stack.Name)\$($patch.Name)", $text, (New-Object Text.UTF8Encoding $false))
        }
    }
    $copy
}

function Get-Patches([string]$Directory) {
    Get-ChildItem "$Directory\*.patch" -File -ErrorAction SilentlyContinue | Sort-Object Name -Culture ''
}

function Get-StackHash([string]$Directory) {
    ($stacks | ForEach-Object { Get-Patches "$Directory\$($_.Name)" } |
        ForEach-Object { (Get-FileHash $_.FullName).Hash }) -join ''
}

# Takes the applied stacks off again, last first, from the copies kept of them.
function Remove-Patches {
    $record = "$state\applied.txt"
    if (-not (Test-Path $record)) { return }
    $applied = @(Get-Content $record)
    for ($index = $applied.Count - 1; $index -ge 0; $index--) {
        $name, $file = $applied[$index].Split('/')
        $stack = $stacks | Where-Object { $_.Name -eq $name }
        Invoke-Checked git -C $stack.Checkout apply --reverse --whitespace=nowarn "$state\patches\$name\$file"
        Set-Content -Encoding ascii $record @($applied | Select-Object -First $index)
    }
    Remove-Item $record
}

function Add-Patches {
    $record = "$state\applied.txt"
    $applied = @()
    if (Test-Path $record) { $applied = @(Get-Content $record) }
    foreach ($stack in $stacks) {
        foreach ($patch in Get-Patches "$state\patches\$($stack.Name)") {
            $entry = "$($stack.Name)/$($patch.Name)"
            if ($applied -contains $entry) { continue }
            # One applied just before an interruption is only recorded.
            Get-Output { git -C $stack.Checkout apply --reverse --check $patch.FullName } | Out-Null
            if ($LASTEXITCODE -ne 0) {
                Invoke-Checked git -C $stack.Checkout apply --whitespace=nowarn $patch.FullName
            }
            Add-Content -Encoding ascii $record $entry
        }
    }
    Write-Host 'The patch stacks are applied.'
}

function Copy-Overlay {
    Invoke-Checked python $stage overlay "$integration\overlay" $brave
}

function Sync-Sources {
    New-Item -ItemType Directory -Force $state | Out-Null
    $pins = 'brave-core.rev', 'chromium.rev', 'v8.rev', 'depot_tools.rev' | ForEach-Object { Get-Pin $_ }
    $pins = $pins -join ' '
    $new = Copy-Patches
    $synced = (Test-Path "$state\sources") -and ((Get-Content -Raw "$state\sources").Trim() -eq $pins)
    if (-not $synced -or (Get-StackHash $new) -ne (Get-StackHash "$state\patches")) {
        Remove-Patches
    }
    if (Test-Path "$state\patches") { Remove-Item -Recurse -Force "$state\patches" }
    Rename-Item $new patches

    if (-not $synced) {
        if (-not (Test-Path "$brave\.git")) {
            New-Item -ItemType Directory -Force $brave | Out-Null
            Invoke-Checked git -C $brave init -q
            Invoke-Checked git -C $brave remote add origin https://github.com/brave/brave-core.git
        }
        $tag = Get-Pin 'brave-core.rev'
        Invoke-Checked git -C $brave fetch -q --depth 1 origin "refs/tags/${tag}:refs/tags/${tag}"
        Invoke-Checked git -C $brave checkout -q --detach "refs/tags/$tag"

        # Brave otherwise takes depot_tools at its moving tip, and a resumed
        # sync without lean_sync can fetch every Chromium branch.
        Set-Content -Encoding ascii "$brave\.env" @(
            "projects_depot_tools_revision=$(Get-Pin 'depot_tools.rev')",
            'lean_sync=true')

        Push-Location $brave
        try {
            $init = 'run', 'init', '--target_os=win', '--target_arch=x64', '--no-history'
            if (Get-Command corepack -ErrorAction SilentlyContinue) { Invoke-Checked corepack "pnpm@$pnpmVersion" @init }
            else { Invoke-Checked pnpm @init }
        }
        finally { Pop-Location }

        # From the commit: Brave writes its own version into the working file.
        $version = (git -C $chromium show HEAD:chrome/VERSION | ForEach-Object { $_.Split('=')[1] }) -join '.'
        if ($version -ne (Get-Pin 'chromium.rev')) {
            throw "Chromium $version does not match the pin $(Get-Pin 'chromium.rev')"
        }
        $v8 = ([string](git -C "$chromium\v8" rev-parse HEAD)).Trim()
        if ($v8 -ne (Get-Pin 'v8.rev')) { throw "V8 $v8 does not match the pin $(Get-Pin 'v8.rev')" }
        Set-Content -Encoding ascii "$state\sources" $pins
    }

    Copy-Overlay
    Add-Patches
    # Siso loads this Brave module from the Chromium root.
    # Brave's hook makes it a hard link, which cannot be copied onto itself.
    $module = 'build\config\siso\brave_siso_config.star'
    if (-not (Test-Path "$chromium\$module") -or
        (Get-FileHash "$brave\$module").Hash -ne (Get-FileHash "$chromium\$module").Hash) {
        Copy-Item "$brave\$module" "$chromium\$module" -Force
    }
}

function Build-Browser {
    if (-not (Test-Path "$state\sources")) { throw 'Run -Step Sync first.' }
    $gn = @(
        'symbol_level:0', 'blink_symbol_level:0', 'v8_symbol_level:0',
        'dcheck_always_on:false', 'treat_warnings_as_errors:false',
        # The Mac build the patches were written on has no DrumBrake
        # interpreter, so its patched sources have never been compiled.
        'v8_enable_drumbrake:false'
    ) | ForEach-Object { "--gn=$_" }
    $common = @('build/commands/scripts/build.ts', 'Static', '--target_os=win', '--target_arch=x64') + $gn
    if ($Jobs -gt 0) { $common += "--ninja=j:$Jobs" }
    # The integration's own targets and V8 first: a compile error in them
    # shows early instead of near the end of the whole build.
    $component = 'brave/components/reverse_engineering_browser'
    # The offline replay program is not part of the browser, so it is named too.
    # Brave's ads page imports a generated script it does not depend on, and
    # fails when the page is bundled before that script exists.
    $script = 'brave/components/services/bat_ads/public/interfaces:interfaces_js'
    $first = "--target=${component}:browser,${component}:renderer,${component}:renderer_sink,v8,v8:reb-replay,$script"
    Push-Location $brave
    try {
        foreach ($target in @($first, '')) {
            # Every error in one run, not only the first.
            $arguments = $common + '--ninja=k:0'
            if ($target) { $arguments += $target }
            # A step that only ran too early succeeds the second time.
            foreach ($attempt in 1, 2) {
                if ($Deadline) { python $stage run --deadline $Deadline -- node @arguments }
                else { node @arguments }
                if ($LASTEXITCODE -in 0, 124) { break }
                Write-Host "Build attempt $attempt failed with exit code $LASTEXITCODE."
            }
            if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
        }
    }
    finally { Pop-Location }
    if (-not (Test-Path "$output\brave.exe")) { throw 'The build ended without brave.exe' }
}

function Copy-Browser {
    New-Item -ItemType Directory -Force $Destination | Out-Null
    # The build folder also holds the build's own tools, so programs are named.
    $programs = 'brave.exe', 'chrome_proxy.exe', 'chrome_pwa_launcher.exe', 'notification_helper.exe'
    foreach ($name in $programs) {
        if (Test-Path "$output\$name") { Copy-Item "$output\$name" $Destination -Force }
    }
    Get-ChildItem $output -File |
        Where-Object { $_.Extension -in '.dll', '.pak', '.bin', '.dat', '.manifest' -or $_.Name -eq 'vk_swiftshader_icd.json' } |
        Copy-Item -Destination $Destination -Force
    foreach ($folder in 'locales', 'resources', 'MEIPreload', 'PrivacySandboxAttestationsPreloaded', 'hyphen-data') {
        if (Test-Path "$output\$folder") { Copy-Item -Recurse -Force "$output\$folder" $Destination }
    }

    # Where the backend looks for it: in reb-replay beside the browser.
    New-Item -ItemType Directory -Force "$Destination\reb-replay" | Out-Null
    foreach ($name in 'reb-replay.exe', 'icudtl.dat', 'snapshot_blob.bin') {
        Copy-Item "$output\$name" "$Destination\reb-replay" -Force
    }

    Write-Host "Packaged browser at $Destination"
    Write-Host "To use it with run-live-session.ps1: `$env:REB_BRAVE_BINARY = '$Destination\brave.exe'"
}

# The copy, not the build folder, must start and open a page. It is asked over
# DevTools, because --dump-dom never ends in this browser.
function Test-Browser {
    $name = Join-Path ([IO.Path]::GetTempPath()) "reb-smoke-$PID"
    $log = "$name.log"
    $process = Start-Process "$Destination\brave.exe" -PassThru -ArgumentList @(
        '--headless=new', '--no-first-run', "--user-data-dir=$name", '--enable-logging', "--log-file=$log",
        '--remote-debugging-port=0', '"data:text/html,<title>reb-smoke</title>"')
    $answer = 'DevTools did not answer.'
    $opened = $false
    $until = [DateTime]::UtcNow.AddSeconds(120)
    while (-not $opened -and -not $process.HasExited -and [DateTime]::UtcNow -lt $until) {
        Start-Sleep 1
        try {
            $port = @(Get-Content "$name\DevToolsActivePort" -ErrorAction Stop)[0]
            $answer = (Invoke-WebRequest "http://127.0.0.1:$port/json/list" -UseBasicParsing -TimeoutSec 10).Content
            $opened = $answer -match '"title": "reb-smoke"'
        }
        catch { }
    }
    $ended = $process.HasExited
    if (-not $ended) { taskkill /F /T /PID $process.Id | Out-Null }
    if ($opened) { Write-Host 'The packaged browser opened a page.'; return }

    Write-Host $answer
    if (Test-Path $log) { Get-Content $log -Tail 200 | Write-Host }
    throw "The packaged browser failed its test (ended by itself: $ended)."
}

Set-BuildEnvironment
switch ($Step) {
    'All' { Test-Prerequisites; Sync-Sources; Build-Browser; Copy-Browser; Test-Browser }
    'Check' { Test-Prerequisites }
    'Sync' { Test-Prerequisites; Sync-Sources }
    # For a resumed tree: only the project's own sources are refreshed.
    'Overlay' { Copy-Overlay }
    'Build' { Test-Prerequisites; Build-Browser }
    'Package' { Copy-Browser }
    'Test' { Test-Browser }
}
