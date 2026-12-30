# Starts one live capture session and opens a page in it.
#   -Practice       open the practice targets (needs Node.js)
#   -Url <address>  open this page
#   -Setup          add shortcuts to the desktop and the Start menu
#   -ConnectClaude  let Claude Code use this build at Full access
param([switch]$Practice, [string]$Url, [switch]$Setup, [switch]$ConnectClaude)
$ErrorActionPreference = 'Stop'

# A package has this file beside bin/; a checkout has it in scripts/windows/.
$packaged = Test-Path "$PSScriptRoot\bin"
$root = if ($packaged) { $PSScriptRoot } else { Split-Path (Split-Path $PSScriptRoot) }
$api = if ($packaged) { "$root\bin\reb-api.exe" } else { "$root\apps\origin-trace-backend\target\release\reb-api.exe" }
$targets = if ($packaged) { "$root\practice-targets" } else { "$root\apps\practice-targets" }
$skill = if ($packaged) { "$root\skills\reb-reverse-target" } else { "$root\.agents\skills\reb-reverse-target" }
$practiceUrl = 'http://127.0.0.1:7340/'

function Add-Shortcut([string]$Folder, [string]$Name, [string]$Arguments) {
    $shortcut = (New-Object -ComObject WScript.Shell).CreateShortcut("$Folder\$Name.lnk")
    $shortcut.TargetPath = "$env:SystemRoot\System32\WindowsPowerShell\v1.0\powershell.exe"
    $shortcut.Arguments = "-NoProfile -ExecutionPolicy Bypass -File `"$PSScriptRoot\start.ps1`" $Arguments".Trim()
    $shortcut.WorkingDirectory = $root
    $browser = "$root\browser\brave.exe"
    if (Test-Path $browser) { $shortcut.IconLocation = "$browser,0" }
    $shortcut.Save()
    Write-Host "Added $Folder\$Name.lnk"
}

function Test-Targets {
    try { (Invoke-WebRequest -UseBasicParsing -TimeoutSec 2 $practiceUrl).Content -match '<title>Practice targets</title>' }
    catch { $false }
}

try {
    if (-not (Test-Path $api)) { throw "Missing program: $api" }

    if ($Setup) {
        foreach ($folder in [Environment]::GetFolderPath('Desktop'), [Environment]::GetFolderPath('Programs')) {
            Add-Shortcut $folder 'Reverse Engineering Browser' ''
            Add-Shortcut $folder 'Reverse Engineering Browser (practice)' '-Practice'
        }
    }
    if ($ConnectClaude) {
        if (-not (Get-Command claude -ErrorAction SilentlyContinue)) { throw 'Claude Code (the claude command) is not installed.' }
        # Full access also sends captured page content to the model provider.
        & claude mcp add --scope user origin-trace -- $api mcp --permission full
        if ($LASTEXITCODE) { throw 'Claude Code did not accept the server. If it is there already: claude mcp remove --scope user origin-trace' }
        $destination = "$env:USERPROFILE\.claude\skills\reb-reverse-target"
        New-Item -ItemType Directory -Force $destination | Out-Null
        Copy-Item "$skill\SKILL.md" $destination -Force
        Write-Host 'Claude Code can now start and drive its own capture sessions. Restart it to see the tools.'
    }
    if ($Setup -or $ConnectClaude) { exit 0 }

    if ($Practice) {
        if (-not (Test-Targets)) {
            if (-not (Get-Command node -ErrorAction SilentlyContinue)) { throw 'The practice targets need Node.js: https://nodejs.org' }
            Start-Process node -ArgumentList "`"$targets\serve.mjs`"" -WindowStyle Hidden
            for ($try = 0; $try -lt 20 -and -not (Test-Targets); $try++) { Start-Sleep -Milliseconds 250 }
            if (-not (Test-Targets)) { throw 'The practice targets did not start. Another program may use port 7340.' }
        }
        $Url = $practiceUrl
    }

    Write-Host 'Starting the capture browser. This can take a minute.'
    # Starting it yourself is the consent for request content, as in the app.
    $arguments = @('session', 'start', '--confirm-sensitive-capture', '--publish-canonical-endpoint')
    if ($Url) { $arguments += @('--url', $Url) }
    & $api @arguments
    if ($LASTEXITCODE) { throw 'The session did not start. The reason is above.' }
    Write-Host 'Running. Close the capture browser to end the session.'
    Start-Sleep -Seconds 3
}
catch {
    Write-Host "Could not start: $($_.Exception.Message)" -ForegroundColor Red
    if (-not [Console]::IsInputRedirected) { Read-Host 'Press Enter to close' | Out-Null }
    exit 1
}
