# Windows counterpart of scripts/run-live-session.sh: starts the event broker,
# artifact receiver, recorder, VM analyzer, evidence backend and the
# instrumented Brave, then waits until Brave or the backend ends the session.
# Settings are the same REB_* environment variables the macOS launcher reads.
#Requires -Version 5.1
$ErrorActionPreference = 'Stop'

function Get-Setting([string]$Name, [string]$Default = '') {
    $value = [Environment]::GetEnvironmentVariable($Name)
    if ([string]::IsNullOrEmpty($value)) { $Default } else { $value }
}

function Stop-Session([int]$Code, [string]$Message) {
    [Console]::Error.WriteLine("REB_LIVE_SESSION_FAILURE: $Message")
    $script:exitCode = $Code
    throw [System.OperationCanceledException]::new($Message)
}

function Assert-Switch([string]$Name, [string]$Value) {
    if ($Value -ne '0' -and $Value -ne '1') { Stop-Session 2 "$Name must be 0 or 1." }
}

# Arguments are joined with the quoting rules of the Microsoft C runtime,
# because Start-Process in Windows PowerShell does not quote them itself.
function ConvertTo-CommandLine([string[]]$Arguments) {
    ($Arguments | ForEach-Object {
        if ($_ -ne '' -and $_ -notmatch '[\s"]') { $_ }
        else {
            $escaped = [regex]::Replace($_, '(\\*)"', '$1$1\"')
            $escaped = [regex]::Replace($escaped, '(\\+)$', '$1$1')
            '"' + $escaped + '"'
        }
    }) -join ' '
}

$script:children = [System.Collections.Generic.List[System.Diagnostics.Process]]::new()
# The process itself, not a shell around it: its id is given to the backend and
# names the event that asks a service to stop.
function Start-Child([string]$Path, [string[]]$Arguments, [string]$Log) {
    $options = @{ FilePath = $Path; ArgumentList = (ConvertTo-CommandLine $Arguments); PassThru = $true }
    if ($Log) {
        $options.WindowStyle = 'Hidden'
        $options.RedirectStandardOutput = "$Log.out"
        $options.RedirectStandardError = $Log
    }
    $process = Start-Process @options
    $null = $process.Handle
    $script:children.Add($process)
    $process
}

# The Windows form of SIGTERM for the C++ services (docs/development/windows-ipc.md).
function Request-Stop([System.Diagnostics.Process]$Process, [int]$Seconds) {
    if (-not $Process -or $Process.HasExited) { return }
    try {
        $signal = [System.Threading.EventWaitHandle]::OpenExisting("Local\reb-signal-v1-$($Process.Id)-15")
        $signal.Set() | Out-Null
        $signal.Dispose()
        $Process.WaitForExit($Seconds * 1000) | Out-Null
    }
    catch { Write-Warning "Could not ask process $($Process.Id) to stop cleanly: $($_.Exception.Message)" }
}

function Stop-Tree([System.Diagnostics.Process]$Process) {
    if ($Process -and -not $Process.HasExited) {
        & "$env:SystemRoot\System32\taskkill.exe" /pid $Process.Id /t /f 2>&1 | Out-Null
    }
}

function Wait-File([string]$Path, [System.Diagnostics.Process]$Process, [string]$What, [string]$Log, [int]$Seconds = 15) {
    $deadline = [DateTime]::UtcNow.AddSeconds($Seconds)
    while ([DateTime]::UtcNow -lt $deadline) {
        if (Test-Path -LiteralPath $Path) { return }
        if ($Process.HasExited) { Stop-Session 1 "$What stopped during startup. See: $Log" }
        Start-Sleep -Milliseconds 50
    }
    Stop-Session 1 "$What did not become ready. See: $Log"
}

# Owner-only access, the Windows form of chmod 700.
function Protect-Directory([string]$Path) {
    New-Item -ItemType Directory -Force -Path $Path | Out-Null
    $user = [System.Security.Principal.WindowsIdentity]::GetCurrent().User.Value
    & "$env:SystemRoot\System32\icacls.exe" $Path /inheritance:r /grant:r "*${user}:(OI)(CI)F" "*S-1-5-18:(OI)(CI)F" | Out-Null
    if ($LASTEXITCODE -ne 0) { Stop-Session 1 "Could not make $Path private." }
}

$script:exitCode = 0
$braveProcess = $recorderProcess = $receiverProcess = $brokerProcess = $socketBase = $null
try {
    # A checkout has scripts/windows/ under its root; a packaged build has this
    # file beside bin/ and browser/.
    $root = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
    $packaged = Test-Path (Join-Path $PSScriptRoot 'bin')
    if ($packaged) { $root = $PSScriptRoot }
    $nativeBin = if ($packaged) { Join-Path $root 'bin' } else { Join-Path $root 'build\windows\bin' }
    $rustBin = if ($packaged) { Join-Path $root 'bin' } else { Join-Path $root 'apps\origin-trace-backend\target\release' }

    $broker = Get-Setting REB_BROKER_BINARY "$nativeBin\reb-event-broker.exe"
    $receiver = Get-Setting REB_ARTIFACT_RECEIVER_BINARY "$nativeBin\reb-artifact-receiver.exe"
    $recorder = Get-Setting REB_RECORDER_BINARY "$nativeBin\reb-recorder.exe"
    $decoder = Get-Setting REB_DECODER_BINARY "$nativeBin\reb-decoder.exe"
    $backend = Get-Setting REB_ORIGIN_TRACE_BACKEND "$rustBin\origin-trace-backend.exe"
    $analyzer = Get-Setting REB_VM_ANALYZER "$rustBin\origin-trace-vm.exe"
    $brave = Get-Setting REB_BRAVE_BINARY
    if (-not $brave) {
        $brave = @(
            "$root\browser\brave.exe",
            "$root\browser\worktree\src\out\Release\brave.exe",
            "$root\browser\worktree\src\out\Component\brave.exe"
        ) | Where-Object { Test-Path -LiteralPath $_ } | Select-Object -First 1
    }
    foreach ($needed in @($broker, $receiver, $decoder, $backend, $analyzer)) {
        if (-not (Test-Path -LiteralPath $needed)) { Stop-Session 1 "Missing program: $needed" }
    }
    if (-not $brave -or -not (Test-Path -LiteralPath $brave)) {
        Stop-Session 1 'A complete instrumented Brave build is required. Set REB_BRAVE_BINARY to its brave.exe.'
    }

    $categoryText = Get-Setting REB_CAPTURE_CATEGORY_MASK '4095'
    $mask = 0
    if ($categoryText -match '^[0-9]{1,10}$') { $mask = [long]$categoryText }
    elseif ($categoryText -match '^0[xX][0-9a-fA-F]{1,8}$') { $mask = [Convert]::ToInt64($categoryText.Substring(2), 16) }
    if ($mask -lt 1 -or $mask -gt 4095) { Stop-Session 2 'REB_CAPTURE_CATEGORY_MASK must be a category mask from 1 to 4095.' }
    function Test-Mask([int]$Bits) { if (($mask -band $Bits) -eq $Bits) { '1' } else { '0' } }

    $complete = Get-Setting REB_COMPLETE_RECORDING '0'
    $light = Get-Setting REB_LIGHT_RECORDING '0'
    Assert-Switch REB_COMPLETE_RECORDING $complete
    Assert-Switch REB_LIGHT_RECORDING $light
    if ($complete -eq '1' -and $light -eq '1') { Stop-Session 2 'Set only one of REB_COMPLETE_RECORDING and REB_LIGHT_RECORDING.' }
    $recording = $complete -eq '1' -or $light -eq '1'

    $guest = Get-Setting REB_NATIVE_WASM_GUEST_ADAPTER
    $wasmDefault = if ($recording) { '0' } else { Test-Mask 1536 }
    $wasmDispatch = Get-Setting REB_NATIVE_WASM_DISPATCH $(if ($complete -eq '1' -and $guest) { '1' } else { $wasmDefault })
    $wasmIndirect = Get-Setting REB_NATIVE_WASM_CALL_INDIRECT $wasmDefault
    $everyRecord = Get-Setting REB_NATIVE_WASM_EVERY_RECORD $(if ($complete -eq '1' -and ($wasmDispatch -eq '1' -or $wasmIndirect -eq '1')) { '1' } else { '0' })
    $quiet = Get-Setting REB_NATIVE_QUIET_MODE '1'
    $requestStacks = Get-Setting REB_NATIVE_REQUEST_STACKS (Test-Mask 1280)
    $promiseStacks = Get-Setting REB_NATIVE_PROMISE_STACKS '0'
    $canvas = Get-Setting REB_CAPTURE_CANVAS_IMAGES (Test-Mask 1025)
    $content = Get-Setting REB_CAPTURE_REQUEST_CONTENT (Test-Mask 1280)
    $documentStart = Get-Setting REB_CONSOLE_DOCUMENT_START '1'
    $debuggerOn = Get-Setting REB_NATIVE_DEBUGGER '0'
    $internal = Get-Setting REB_CAPTURE_BROWSER_INTERNAL '0'
    $extensions = Get-Setting REB_CAPTURE_EXTENSION_TRAFFIC '0'
    $localhostOnly = Get-Setting REB_LOCALHOST_ONLY '0'
    $embedded = Get-Setting REB_EMBEDDED_SESSION '0'
    $fresh = Get-Setting REB_FRESH_PROFILE '0'
    foreach ($pair in @(
            @('REB_NATIVE_WASM_DISPATCH', $wasmDispatch), @('REB_NATIVE_WASM_CALL_INDIRECT', $wasmIndirect),
            @('REB_NATIVE_QUIET_MODE', $quiet), @('REB_NATIVE_REQUEST_STACKS', $requestStacks),
            @('REB_NATIVE_PROMISE_STACKS', $promiseStacks), @('REB_CAPTURE_CANVAS_IMAGES', $canvas),
            @('REB_CAPTURE_REQUEST_CONTENT', $content), @('REB_CONSOLE_DOCUMENT_START', $documentStart),
            @('REB_NATIVE_DEBUGGER', $debuggerOn), @('REB_CAPTURE_BROWSER_INTERNAL', $internal),
            @('REB_CAPTURE_EXTENSION_TRAFFIC', $extensions), @('REB_LOCALHOST_ONLY', $localhostOnly),
            @('REB_EMBEDDED_SESSION', $embedded), @('REB_FRESH_PROFILE', $fresh))) {
        Assert-Switch $pair[0] $pair[1]
    }
    if ($recording -and $content -ne '1') { Stop-Session 2 'A recording keeps request content, so REB_CAPTURE_REQUEST_CONTENT cannot be 0.' }
    if ($canvas -eq '1' -and (Test-Mask 1025) -ne '1') { Stop-Session 2 'REB_CAPTURE_CANVAS_IMAGES requires mask bits 1025.' }
    if ($content -eq '1' -and (Test-Mask 1280) -ne '1') { Stop-Session 2 'REB_CAPTURE_REQUEST_CONTENT requires mask bits 1280.' }
    if ($recording -and -not (Test-Path -LiteralPath $recorder)) { Stop-Session 1 "Missing program: $recorder" }

    if (Get-Setting REB_BRAVE_COMPONENTS) { Stop-Session 2 'Shields filter lists are not supported on Windows yet. Leave out REB_BRAVE_COMPONENTS.' }

    $duration = Get-Setting REB_CAPTURE_DURATION_SECONDS '2147483647'
    if ($duration -notmatch '^[1-9][0-9]{0,9}$') { Stop-Session 2 'REB_CAPTURE_DURATION_SECONDS must be a positive whole number.' }

    $bytes = [byte[]]::new(8)
    [System.Security.Cryptography.RandomNumberGenerator]::Create().GetBytes($bytes)
    $sessionId = [BitConverter]::ToUInt64($bytes, 0)
    if ($sessionId -eq 0) { $sessionId = 1 }

    $appData = Join-Path $env:LOCALAPPDATA 'Origin Trace'
    $sessionRoot = [IO.Path]::GetFullPath((Get-Setting REB_LIVE_SESSION_ROOT "$appData\sessions\live"))
    $storeRoot = if ($sessionRoot -eq "$appData\sessions\live") { $appData } else { $sessionRoot }
    $session = Join-Path $sessionRoot "$sessionId"
    $artifacts = "$session\artifacts"
    $consoleDirectory = "$session\native-console"
    Protect-Directory $session
    New-Item -ItemType Directory -Force -Path $artifacts, $consoleDirectory | Out-Null

    $profilePath = Get-Setting REB_BRAVE_PROFILE
    if (-not $profilePath) {
        $profilePath = if ($fresh -eq '1') { "$session\brave-profile" }
        else { Join-Path (Get-Setting REB_RESEARCH_PROFILE_ROOT "$storeRoot\research-profiles") 'default' }
    }
    Protect-Directory $profilePath
    if ($fresh -eq '1' -and -not (Test-Path "$profilePath\Default\Preferences")) {
        New-Item -ItemType Directory -Force -Path "$session\downloads", "$profilePath\Default" | Out-Null
        $preferences = @{ download = @{ default_directory = "$session\downloads"; prompt_for_download = $false } }
        [IO.File]::WriteAllText("$profilePath\Default\Preferences", ($preferences | ConvertTo-Json -Compress))
    }

    $utf8 = [System.Text.UTF8Encoding]::new($false)
    $budgetReset = "$session\wasm-sample-budget-reset"
    [IO.File]::WriteAllText($budgetReset, "0`n", $utf8)
    $generation = "$session\js-invocation-sites-generation"

    # AF_UNIX paths are limited to 107 bytes, so sockets live in the short temp
    # directory and not in the session folder.
    $socketBase = Join-Path ([IO.Path]::GetTempPath()) "reb-$sessionId"
    $socketPath = "$socketBase.sock"
    $artifactSocket = "$socketBase-a.sock"
    $recorderSocket = "$socketBase-r.sock"
    $tokenPath = "$session\broker.token"
    $store = "$session\events.jsonl"
    $trace = "$session\origin-trace.jsonl"
    $signals = "$session\request-signals.jsonl"
    $recordingDirectory = "$session\recording"
    $logs = @{
        broker = "$session\broker.log"; receiver = "$session\artifact-receiver.log"
        recorder = "$session\recorder.log"; analyzer = "$session\vm-analyzer.log"
        ui = "$session\research-ui.log"
    }

    # Probe files are rewritten into the one spelling Brave accepts.
    function ConvertTo-ProbeFile([string]$Setting, [string]$Kind, [string]$Source, [string]$Output) {
        $cause = & $analyzer --prepare $Kind --input $Source --output $Output 2>&1
        if ($LASTEXITCODE -ne 0) { Stop-Session 2 "$Setting $Source $cause" }
        $Output
    }
    if ($guest) { $guest = ConvertTo-ProbeFile REB_NATIVE_WASM_GUEST_ADAPTER guest-adapter $guest "$session\native-wasm-guest-adapter.json" }
    $dispatchSites = Get-Setting REB_NATIVE_JS_DISPATCH_SITES
    if ($dispatchSites) { $dispatchSites = ConvertTo-ProbeFile REB_NATIVE_JS_DISPATCH_SITES js-dispatch-sites $dispatchSites "$session\native-js-dispatch-sites.json" }
    $invocationSites = Get-Setting REB_NATIVE_JS_INVOCATION_SITES
    $digests = Get-Setting REB_NATIVE_JS_INVOCATION_DIGESTS $(if ($invocationSites -and $content -eq '1') { '1' } else { '0' })
    $invocationLive = Get-Setting REB_NATIVE_JS_INVOCATION_LIVE '0'

    $brokerProcess = Start-Child $broker @(
        '--store', $store, '--trace-store', $trace, '--signal-store', $signals,
        '--socket', $socketPath, '--token-file', $tokenPath, '--session-id', "$sessionId",
        '--category-mask', "$mask", '--duration-seconds', $duration) $logs.broker
    Wait-File $socketPath $brokerProcess 'Event broker' $logs.broker

    $reserve = Get-Setting REB_ARTIFACT_DISK_RESERVE_MIB
    if ($reserve -and $reserve -notmatch '^(0|[1-9][0-9]{0,9})$') { Stop-Session 2 'REB_ARTIFACT_DISK_RESERVE_MIB must be a whole number of MiB.' }
    if (($mask -band (512 -bor 1024)) -ne 0) {
        $receiverArguments = @('--store', $artifacts, '--socket', $artifactSocket,
            '--token-file', $tokenPath, '--session-id', "$sessionId")
        if ($canvas -eq '1' -or $content -eq '1') { $receiverArguments += '--allow-sensitive' }
        if ($reserve) { $receiverArguments += @('--disk-reserve-bytes', "$([long]$reserve * 1MB)") }
        $receiverProcess = Start-Child $receiver $receiverArguments $logs.receiver
        Wait-File $artifactSocket $receiverProcess 'Artifact receiver' $logs.receiver
    }

    $recorderProcess = $null
    if ($recording) {
        $recorderArguments = @('--directory', $recordingDirectory, '--socket', $recorderSocket,
            '--token-file', $tokenPath, '--session-id', "$sessionId")
        if ($reserve) { $recorderArguments += @('--disk-reserve-bytes', "$([long]$reserve * 1MB)") }
        $recorderProcess = Start-Child $recorder $recorderArguments $logs.recorder
        Wait-File $recorderSocket $recorderProcess 'Recorder' $logs.recorder
    }

    Start-Child $analyzer @('--artifacts', $artifacts, '--events', $store, '--follow', "$PID") $logs.analyzer | Out-Null

    $endpointFile = "$session\research-ui.endpoint"
    $activeEndpoint = Get-Setting REB_ACTIVE_ENDPOINT_FILE "$env:USERPROFILE\.config\origin-trace\reb-api.endpoint"
    $collectionStore = Get-Setting REB_API_COLLECTION_STORE "$storeRoot\api-collection-v1.json"
    $analystStore = Get-Setting REB_LOCAL_ANALYST_STORE "$storeRoot\local-analyst-workspace-v1.json"
    $siteStore = Get-Setting REB_JS_INVOCATION_SITE_STORE "$storeRoot\js-invocation-sites-v1.json"
    $uiArguments = @('--host', '127.0.0.1', '--port', '0', '--endpoint-file', $endpointFile,
        '--active-endpoint-file', $activeEndpoint,
        '--store', $store, '--trace-store', $trace, '--signal-store', $signals, '--artifacts', $artifacts,
        '--api-collection', $collectionStore,
        '--local-analyst', $analystStore,
        '--js-invocation-site-store', $siteStore,
        '--decoder', $decoder, '--socket', $socketPath, '--artifact-socket', $artifactSocket,
        '--capture-session-id', "$sessionId", '--broker-pid', "$($brokerProcess.Id)",
        '--brave-binary', $brave, '--brave-profile', $profilePath, '--launcher-pid', "$PID",
        '--wasm-budget-reset-file', $budgetReset,
        '--native-console-live-directory', $consoleDirectory)
    $debuggerSocket = ''
    if ($debuggerOn -eq '1') {
        $debuggerDirectory = "$socketBase-d"
        Protect-Directory $debuggerDirectory
        $debuggerSocket = "$debuggerDirectory\socket"
        $uiArguments += @('--native-debugger-socket', $debuggerSocket)
    }
    if ($content -eq '1') { $uiArguments += '--session-request-content' }
    if ($canvas -eq '1') { $uiArguments += '--session-canvas-images' }
    if ($documentStart -eq '1') { $uiArguments += '--session-document-start' }
    if ($requestStacks -eq '1') { $uiArguments += '--session-request-stacks' }
    if ($complete -eq '1') { $uiArguments += @('--session-complete-recording', '--recording-directory', $recordingDirectory) }
    elseif ($light -eq '1') { $uiArguments += @('--session-light-recording', '--recording-directory', $recordingDirectory) }
    if ($wasmDispatch -eq '1') { $uiArguments += '--session-wasm-dispatch' }
    if ($wasmIndirect -eq '1') { $uiArguments += '--session-wasm-call-indirect' }
    if ($everyRecord -eq '1') { $uiArguments += '--session-wasm-every-record' }
    if ($invocationSites) {
        $uiArguments += @('--js-invocation-session-sites', $invocationSites, '--js-invocation-session-state', 'armed')
        if ($digests -eq '1') { $uiArguments += '--js-invocation-session-digests' }
        if ($invocationLive -eq '1') { $uiArguments += @('--js-invocation-session-generation', $generation) }
    }
    $uiProcess = Start-Child $backend $uiArguments $logs.ui
    Wait-File $endpointFile $uiProcess 'Research UI' $logs.ui 30
    Start-Sleep -Milliseconds 100
    # The backend keeps this file open, which ReadAllText does not accept.
    $endpoint = ([string](Get-Content -Raw -LiteralPath $endpointFile)).Trim()
    $uiUrl = "$endpoint/?native=1&canvas_images=$canvas&request_content=$content"

    # Windows otherwise stops drawing a covered window, which an agent then
    # cannot read or photograph.
    $braveArguments = @(
        "--user-data-dir=$profilePath", '--disable-features=CalculateNativeWinOcclusion', '--disable-background-networking', '--disable-sync',
        '--no-default-browser-check', '--no-first-run', '--hide-crash-restore-bubble', '--disable-component-update',
        "--reb-broker-socket=$socketPath", "--reb-artifact-socket=$artifactSocket",
        "--reb-broker-token-file=$tokenPath", "--reb-session-id=$sessionId",
        "--reb-category-mask=$mask", "--reb-duration-seconds=$duration")
    $jsFlags = @()
    if ($quiet -eq '1') { $jsFlags += '--reb-ignore-debugger-statements' }
    if ($wasmDispatch -eq '1') { $jsFlags += '--reb-wasm-br-table-dispatch' }
    if ($wasmIndirect -eq '1') { $jsFlags += '--reb-wasm-call-indirect-dispatch' }
    if ($guest) { $jsFlags += '--reb-wasm-guest-capture' }
    if ($dispatchSites) { $jsFlags += '--reb-js-dispatch-capture' }
    if ($complete -eq '1') { $jsFlags += '--reb-recording' }
    if ($light -eq '1') { $jsFlags += '--reb-recording-inputs' }
    if ($requestStacks -eq '1') { $jsFlags += '--reb-request-stacks' }
    if ($promiseStacks -eq '1') { $jsFlags += '--reb-promise-stacks' }
    if ($invocationSites) { $jsFlags += '--reb-js-invocation-capture' }
    if ($recording) { $jsFlags += '--code-cache-source-hash-sha256' }
    if ($jsFlags) { $braveArguments += "--js-flags=$($jsFlags -join ' ')" }
    if ($guest) { $braveArguments += "--reb-wasm-guest-adapter=$guest" }
    if ($everyRecord -eq '1') { $braveArguments += '--reb-wasm-every-record' }
    foreach ($pair in @(
            @('REB_NATIVE_WASM_SAMPLES_PER_FUNCTION', 'reb-wasm-samples-per-function'),
            @('REB_NATIVE_WASM_SAMPLES_PER_INDIRECT_SITE', 'reb-wasm-samples-per-indirect-site'),
            @('REB_NATIVE_WASM_FUNCTION_ALLOW', 'reb-wasm-function-allow'),
            @('REB_NATIVE_WASM_FUNCTION_DENY', 'reb-wasm-function-deny'),
            @('REB_NATIVE_WASM_MODULE_ALLOWLIST', 'reb-wasm-module-allowlist'))) {
        $value = Get-Setting $pair[0]
        if ($value) { $braveArguments += "--$($pair[1])=$value" }
    }
    $braveArguments += "--reb-wasm-budget-reset-file=$budgetReset"
    if ($dispatchSites) { $braveArguments += "--reb-js-dispatch-sites=$dispatchSites" }
    if ($invocationSites) {
        $braveArguments += "--reb-js-invocation-sites=$invocationSites"
        if ($digests -eq '1') { $braveArguments += '--reb-js-invocation-digests' }
        if ($invocationLive -eq '1') { $braveArguments += "--reb-js-invocation-sites-generation=$generation" }
    }
    if ($canvas -eq '1') { $braveArguments += '--reb-capture-canvas-images' }
    if ($content -eq '1') { $braveArguments += '--reb-capture-request-content' }
    if ($recording) { $braveArguments += @('--reb-complete-recording', "--reb-recorder-socket=$recorderSocket", '--v8-cache-options=none') }
    if ($internal -eq '1') { $braveArguments += '--reb-capture-browser-internal' }
    if ($extensions -eq '1') { $braveArguments += '--reb-capture-extension-traffic' }
    if ($debuggerSocket) { $braveArguments += "--reb-native-debugger=$debuggerSocket" }
    if ($localhostOnly -eq '1') {
        $braveArguments += @('--proxy-server=http://127.0.0.1:9', '--proxy-bypass-list=localhost;127.0.0.1;[::1]',
            '--host-resolver-rules=MAP * ~NOTFOUND, EXCLUDE localhost, EXCLUDE 127.0.0.1, EXCLUDE [::1]')
    }

    # The backend writes the native Console binding once its socket listens.
    $deadline = [DateTime]::UtcNow.AddSeconds(20)
    while ([DateTime]::UtcNow -lt $deadline -and
        -not (Test-Path "$consoleDirectory\binding") -and -not (Test-Path "$consoleDirectory\binding.absent")) {
        Start-Sleep -Milliseconds 50
    }
    if (Test-Path "$consoleDirectory\binding") {
        $binding = @(Get-Content -LiteralPath "$consoleDirectory\binding" -Encoding UTF8)
        if ($binding.Count -ge 3 -and $binding[0] -match '^[1-9][0-9]{0,19}$') {
            $braveArguments += @('--reb-native-console', '--reb-native-console-live-binding',
                "--reb-native-console-socket=$($binding[1])", "--reb-native-console-token-file=$($binding[2])",
                "--reb-native-console-session-id=$($binding[0])")
            if ($documentStart -eq '1') { $braveArguments += '--reb-native-console-document-start' }
        }
    }

    $braveProcess = Start-Child $brave $braveArguments ''
    Start-Sleep -Milliseconds 500
    if ($braveProcess.HasExited) { Stop-Session 1 'Brave stopped during native startup.' }

    [IO.File]::WriteAllText("$artifacts\capture-provenance-v1.json",
        "{`"contract_version`":1,`"sessions`":[{`"session_id`":`"$sessionId`",`"capture_mode`":`"native-stealth`"}]}`n", $utf8)

    if ($embedded -eq '1') {
        $handshake = Get-Setting REB_SESSION_HANDSHAKE
        if (-not $handshake) { Stop-Session 2 'Embedded sessions require REB_SESSION_HANDSHAKE.' }
        [IO.File]::WriteAllText("$handshake.tmp", "$uiUrl`n", $utf8)
        Move-Item -Force -LiteralPath "$handshake.tmp" -Destination $handshake
    }
    else {
        # Origin Trace opens as its own app window, in the capture browser's
        # build but with a separate profile so it is never recorded.
        $edge = "${env:ProgramFiles(x86)}\Microsoft\Edge\Application\msedge.exe"
        if (Test-Path $edge) {
            Start-Process $edge -ArgumentList (ConvertTo-CommandLine @("--app=$uiUrl", "--user-data-dir=$appData\ui-profile", '--no-first-run'))
        }
        else { Start-Process $uiUrl }
    }
    # reb-api reads these lines, the ready line last (session_launch/stores.rs).
    Write-Host "Names and comments: $analystStore"
    Write-Host "Saved API collection: $collectionStore"
    Write-Host "Saved invocation sites: $siteStore"
    Write-Host "Browser profile folder: $profilePath"
    Write-Host "Origin Trace live session $sessionId"
    Write-Host "Evidence store: $store"
    Write-Host "Origin Trace: $uiUrl"
    Write-Host 'Close Brave (or press Ctrl+C here) to end the session.'

    $owner = Get-Setting REB_SESSION_OWNER_PID
    while (-not $braveProcess.HasExited) {
        if ($brokerProcess.HasExited) { Stop-Session 1 "Event broker stopped. See: $($logs.broker)" }
        if ($uiProcess.HasExited) { break }
        if ($owner -and -not (Get-Process -Id ([int]$owner) -ErrorAction SilentlyContinue)) { break }
        if ($recorderProcess -and $recorderProcess.HasExited) { Stop-Session 1 "Recorder stopped. See: $($logs.recorder)" }
        Start-Sleep -Milliseconds 500
    }
}
catch [System.OperationCanceledException] { }
catch {
    [Console]::Error.WriteLine("REB_LIVE_SESSION_FAILURE: $($_.Exception.Message)")
    $script:exitCode = 1
}
finally {
    # Brave first, then the recorder, so its page threads can hand over what is left.
    $ordered = @($script:children)
    [array]::Reverse($ordered)
    # Ask Brave to close its windows before it is ended, so its profile is saved.
    if ($braveProcess -and -not $braveProcess.HasExited -and $braveProcess.CloseMainWindow()) { $braveProcess.WaitForExit(10000) | Out-Null }
    Stop-Tree $braveProcess
    Request-Stop $recorderProcess 30
    Request-Stop $receiverProcess 10
    Request-Stop $brokerProcess 10
    foreach ($child in $ordered) { Stop-Tree $child }
    if ($socketBase) { Remove-Item -Force -Recurse -ErrorAction SilentlyContinue "$socketBase*" }
}
exit $script:exitCode
