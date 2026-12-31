<#
FEAT-RT-180: plays one session of GT Sport or GT7 with Vulkan's validation layer on and reports what
it found, ready to paste into a pull request.

  .\check-vulkan.ps1 -Build D:\RyGT -Game gt7
  .\check-vulkan.ps1 -Log D:\somewhere\checker.log      only sorts a log made before

Needs the Vulkan SDK (it has the layer) and a build that starts the game from its launcher.
Changes no settings: the layer is switched on through the environment, for this start only.
Exit code: 0 nothing new, 1 new messages, 2 not run.
#>
param(
    [string]$Build,
    [ValidateSet('gts', 'gt7')][string]$Game = 'gt7',
    [string]$Out,
    [string]$Log,
    [int]$Repeat = 40,
    [switch]$NoPush,
    [string]$Known = (Join-Path $PSScriptRoot 'known-messages.txt')
)
$ErrorActionPreference = 'Stop'

function Stop-Check([string]$Text) { Write-Host "Not run: $Text" -ForegroundColor Yellow; exit 2 }

function Read-Shared([string]$Path) {
    $stream = [IO.File]::Open($Path, 'Open', 'Read', 'ReadWrite,Delete')
    try { (New-Object IO.StreamReader($stream)).ReadToEnd() } finally { $stream.Dispose() }
}

function Get-Known([string]$Path) {
    $known = @{}
    foreach ($line in [IO.File]::ReadAllLines($Path)) {
        $text = $line.Trim()
        if ($text -eq '' -or $text.StartsWith('#')) { continue }
        $id, $why = $text -split '\s*\|\s*', 2
        $known[$id] = $why
    }
    $known
}

# The layer's text log: one block a message, "Validation Error: [ ID ] | MessageID = ... text".
function Get-Messages([string]$Text) {
    $found = [ordered]@{}
    foreach ($block in [regex]::Split($Text, '(?m)^(?=Validation (?:Error|Warning|Performance))')) {
        $head = [regex]::Match($block, '^Validation (\w+)[^:]*: \[ ([^\]]+) \]')
        if (-not $head.Success) { continue }
        $id = $head.Groups[2].Value.Trim()
        if (-not $found.Contains($id)) {
            $words = ($block -replace '\s+', ' ') -replace '^.*?MessageID = 0x[0-9a-f]+ ', ''
            $words = $words -replace '^\(Warning - This VUID.*?reporting it\)\. ', ''
            $words = $words -replace ' ?The Vulkan spec states:.*$', '' -replace ' Objects: \d+.*$', '' -replace '0x[0-9a-f]{6,}', '0x..'
            $found[$id] = [pscustomobject]@{
                Id = $id; Kind = $head.Groups[1].Value; Count = 0; Capped = $false
                Stages = New-Object 'Collections.Generic.SortedSet[string]'
                Example = $words.Substring(0, [Math]::Min(400, $words.Length)).Trim()
            }
        }
        $entry = $found[$id]
        $entry.Count++
        if ($block -match 'this will be the last time reporting it') { $entry.Capped = $true }
        foreach ($stage in [regex]::Matches($block, 'VK_SHADER_STAGE_([A-Z_]+?)_BIT')) {
            [void]$entry.Stages.Add($stage.Groups[1].Value.ToLower().Replace('_', ' '))
        }
    }
    $found.Values
}

function Write-Report($Messages, $KnownIds, [string[]]$About, [bool]$Lost, [bool]$Crashed) {
    $new = @($Messages | Where-Object { -not $KnownIds.ContainsKey($_.Id) } | Sort-Object @{ e = 'Kind' }, @{ e = 'Count'; d = $true })
    $old = @($Messages | Where-Object { $KnownIds.ContainsKey($_.Id) } | Sort-Object Count -Descending)
    $lines = New-Object Collections.Generic.List[string]
    $lines.Add('### Vulkan check'); $lines.Add('')
    foreach ($line in $About) { $lines.Add("- $line") }
    if ($Lost) { $lines.Add('- **The GPU was lost in this session.** Attach stdout.log and stderr.log.') }
    if ($Crashed) { $lines.Add('- **The game ended with a fatal error.** Attach stdout.log and stderr.log.') }
    $lines.Add('')
    if ($new.Count -eq 0) { $lines.Add('**Nothing new.**') } else {
        $lines.Add("**$($new.Count) new kind$(if ($new.Count -ne 1) { 's' }) of message:**"); $lines.Add('')
        foreach ($m in $new) {
            $lines.Add("- ``$($m.Id)`` ($($m.Kind.ToLower())), $($m.Count)$(if ($m.Capped) { ' or more' }) times$(if ($m.Stages.Count) { ', stages: ' + ($m.Stages -join ', ') })")
            $lines.Add("  > $($m.Example)")
        }
    }
    if ($old.Count) {
        $lines.Add(''); $lines.Add('Known already (see `tools/validate/known-messages.txt`):')
        foreach ($m in $old) { $lines.Add("- ``$($m.Id)``, $($m.Count)$(if ($m.Capped) { ' or more' }) times") }
    }
    $lines.Add(''); $lines.Add('This finds wrong use of Vulkan in what was played. It does not show that a build is stable.')
    @{ Text = ($lines -join "`r`n") + "`r`n"; New = $new.Count }
}

if (-not (Test-Path -LiteralPath $Known)) { Stop-Check "the list of known messages is missing: $Known" }
$knownIds = Get-Known $Known

if ($Log) {
    if (-not (Test-Path -LiteralPath $Log)) { Stop-Check "there is no log at $Log" }
    $report = Write-Report (Get-Messages (Read-Shared $Log)) $knownIds @('From a log made before') $false $false
    Write-Host $report.Text
    exit [int]($report.New -ne 0)
}

if (-not $Build) { Stop-Check 'give the build''s folder: -Build <folder with RyGTLauncher.exe>' }
$Build = (Resolve-Path -LiteralPath $Build).ProviderPath.TrimEnd('\')
$launcher = Join-Path $Build 'RyGTLauncher.exe'
if (-not (Test-Path -LiteralPath $launcher)) { Stop-Check "there is no RyGTLauncher.exe in $Build" }
$layers = @(foreach ($hive in 'HKLM:', 'HKCU:') {
    $key = Get-Item "$hive\SOFTWARE\Khronos\Vulkan\ExplicitLayers" -ErrorAction SilentlyContinue
    if ($key) { $key.Property | Where-Object { $_ -match 'khronos_validation' -and (Test-Path -LiteralPath $_) } }
})
if (-not $layers.Count) { Stop-Check 'the Vulkan validation layer is not installed. It comes with the Vulkan SDK from LunarG.' }
if (Get-Process RyGTLauncher -ErrorAction SilentlyContinue) { Stop-Check 'a RyGT launcher is open. Close it and the game first.' }

function Get-GameProcess {
    Get-Process -ErrorAction SilentlyContinue | Where-Object {
        $_.ProcessName -match '^(GTSport|GT7|Gran Turismo (Sport|7))$'
    } | Select-Object -First 1
}
if (Get-GameProcess) { Stop-Check 'a game is open. Close it first.' }

if (-not $Out) { $Out = Join-Path ([IO.Path]::GetTempPath()) ('rygt-vulkan-check-' + (Get-Date -Format 'yyyyMMdd-HHmmss')) }
[void](New-Item -ItemType Directory -Force $Out)
$Out = (Resolve-Path -LiteralPath $Out).ProviderPath
$checkerLog = Join-Path $Out 'checker.log'
[IO.File]::WriteAllLines((Join-Path $Out 'vk_layer_settings.txt'), @(
    'khronos_validation.debug_action = VK_DBG_LAYER_ACTION_LOG_MSG'
    'khronos_validation.log_filename = ' + $checkerLog.Replace('\', '/')
    'khronos_validation.report_flags = error,warn'
    'khronos_validation.enable_message_limit = true'
    "khronos_validation.duplicate_message_limit = $Repeat"
))

$set = [ordered]@{
    VK_INSTANCE_LAYERS          = 'VK_LAYER_KHRONOS_validation'
    VK_LAYER_SETTINGS_PATH      = $Out
    SHADGT_SHADER_STORE_TAG     = 'vkcheck' # shaders of its own, apart from the player's
    SHADGT_PIPELINE_CACHE_FILES = '0'
    SHADGT_DRIVER_CACHE         = '0'
    SHADGT_GPU_WAIT_LIMIT       = '120' # the layer is slow: that alone is not a lost GPU
}
if ($NoPush) { $set.SHADGT_PUSH_DESCRIPTORS = '0' }
$before = @{}
foreach ($name in $set.Keys) { $before[$name] = [Environment]::GetEnvironmentVariable($name) }
$started = Get-Date
try {
    foreach ($name in $set.Keys) { [Environment]::SetEnvironmentVariable($name, $set[$name]) }
    Start-Process -FilePath $launcher -ArgumentList '--game', $Game, '--play' -WorkingDirectory $Build
} finally {
    foreach ($name in $set.Keys) { [Environment]::SetEnvironmentVariable($name, $before[$name]) }
}
Write-Host 'Starting the game with the checker on. It will be slow; the first time it also builds all shaders.'
Write-Host 'Play what you want checked (menus, then a race), then close the game. This window waits.'
$playing = $null
for ($i = 0; $i -lt 180 -and -not $playing; $i++) { Start-Sleep 1; $playing = Get-GameProcess }
if (-not $playing) { Stop-Check 'the game did not start within three minutes.' }
$playing.WaitForExit()
Start-Sleep 3
if (-not (Test-Path -LiteralPath $checkerLog)) { Stop-Check 'the layer wrote no log, so nothing was checked.' }

$title = if ($Game -eq 'gt7') { 'CUSA24769' } else { 'CUSA03220' }
$text = @{}
foreach ($name in 'stdout', 'stderr') {
    $path = Join-Path $Build "logs\$title\$name.log"
    $text[$name] = if ((Test-Path -LiteralPath $path) -and (Get-Item -LiteralPath $path).LastWriteTime -ge $started) { Read-Shared $path } else { '' }
}
function Find-First([string]$Pattern) { $m = [regex]::Match($text.stdout, $Pattern); if ($m.Success) { $m.Groups[1].Value.Trim() } else { 'not in the log (set the log level to Info)' } }
$about = @(
    "Game: $(if ($Game -eq 'gt7') { 'GT7' } else { 'GT Sport' }), $([int]((Get-Date) - $started).TotalMinutes) min"
    "Card: $(Find-First 'GPU_Model: (.+)'), driver: $(Find-First 'GPU_Vulkan_Driver: (.+)')"
    "Build: $(Find-First 'renderer built from RyGT commit\s+(.+)')"
)
$lost = $text.stdout -match 'DIAG-243: the GPU device was lost'
$crashed = $text.stderr -match '(?m)^FATAL'
$report = Write-Report (Get-Messages (Read-Shared $checkerLog)) $knownIds $about $lost $crashed
[IO.File]::WriteAllText((Join-Path $Out 'report.md'), $report.Text)
Write-Host ''; Write-Host $report.Text
if ($text.stderr -match 'VkLayer_khronos_validation') {
    Write-Host 'The layer itself crashed. That is known without bindless: try again with -NoPush.' -ForegroundColor Yellow
}
Write-Host "Report and full log: $Out"
Write-Host "The shaders of this run are in the build's shaders folder, in $title*-vkcheck*. You can delete those."
exit [int]($report.New -ne 0 -or $lost -or $crashed)
