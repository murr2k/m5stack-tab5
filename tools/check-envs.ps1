# Guard for the separate ESP-IDF environments (docs/idf-6.1-port-plan.md,
# "Separate environment"). Run with -Snapshot before installing or updating
# anything in the v6 environment, and with -Compare afterwards.
#
#   pwsh -NoProfile -File tools\check-envs.ps1 -Snapshot <file.json>
#   pwsh -NoProfile -File tools\check-envs.ps1 -Compare  <file.json>
#
# Records SHA-256 of every file directly in C:\Espressif\tools, the venvs'
# pyvenv.cfg files, the tool folders present, and the HEAD and dirty-file
# count of each IDF checkout v0.1.0 relies on. -Compare reports differences
# and then runs idf.py --version and esptool under every activation profile.
param(
    [string]$Snapshot,
    [string]$Compare,
    [switch]$SkipVersions
)
$ErrorActionPreference = 'Stop'

$Shared = 'C:\Espressif\tools'
$IdfTrees = @('C:\esp\v5.5.3\esp-idf', 'C:\esp\v5.5.6\esp-idf')
$Profiles = [ordered]@{
    'v5.5.3' = 'C:\Espressif\tools\Microsoft.v5.5.3.PowerShell_profile.ps1'
    'v5.5.6' = 'C:\Espressif\tools\Microsoft.v5.5.6.PowerShell_profile.ps1'
    'v6.1.1' = (Get-ChildItem 'C:\esp6\tools' -Filter 'Microsoft.v6.1*.PowerShell_profile.ps1' -ErrorAction SilentlyContinue | Select-Object -First 1).FullName
}

function Get-State {
    $s = [ordered]@{ files = [ordered]@{}; dirs = @(); trees = [ordered]@{} }
    Get-ChildItem $Shared -File | Sort-Object Name | ForEach-Object {
        $s.files[$_.FullName] = (Get-FileHash $_.FullName -Algorithm SHA256).Hash
    }
    Get-ChildItem "$Shared\python" -Recurse -Filter pyvenv.cfg -Depth 3 -ErrorAction SilentlyContinue | ForEach-Object {
        $s.files[$_.FullName] = (Get-FileHash $_.FullName -Algorithm SHA256).Hash
    }
    $s.dirs = @(Get-ChildItem $Shared -Directory | ForEach-Object {
        $sub = Get-ChildItem $_.FullName -Directory -ErrorAction SilentlyContinue | ForEach-Object Name
        "$($_.Name): $(($sub | Sort-Object) -join ', ')"
    })
    foreach ($t in $IdfTrees) {
        if (Test-Path $t) {
            $head = git -C $t rev-parse HEAD
            $dirty = @(git -C $t status --porcelain --ignore-submodules=dirty).Count
            $s.trees[$t] = "$head dirty=$dirty"
        }
    }
    return $s
}

if ($Snapshot) {
    Get-State | ConvertTo-Json -Depth 4 | Set-Content -Encoding utf8 $Snapshot
    "snapshot written: $Snapshot"
    exit 0
}

if (-not $Compare) { throw 'give -Snapshot <file> or -Compare <file>' }

$old = Get-Content $Compare -Raw | ConvertFrom-Json -AsHashtable
$new = Get-State
$diffs = 0
foreach ($k in $old.files.Keys) {
    if (-not $new.files.Contains($k)) { "REMOVED  $k"; $diffs++ }
    elseif ($new.files[$k] -ne $old.files[$k]) { "CHANGED  $k"; $diffs++ }
}
foreach ($k in $new.files.Keys) { if (-not $old.files.ContainsKey($k)) { "ADDED    $k"; $diffs++ } }
$od = @($old.dirs); $nd = @($new.dirs)
foreach ($d in (Compare-Object $od $nd)) { "DIRS $($d.SideIndicator) $($d.InputObject)"; $diffs++ }
foreach ($k in $old.trees.Keys) {
    if ($new.trees[$k] -ne $old.trees[$k]) { "TREE     $k : $($old.trees[$k]) -> $($new.trees[$k])"; $diffs++ }
}
"differences: $diffs"

if (-not $SkipVersions) {
    foreach ($name in $Profiles.Keys) {
        $p = $Profiles[$name]
        if (-not $p -or -not (Test-Path $p)) { "[$name] no profile"; continue }
        # idf.py refuses to run when it sees MSYSTEM (inherited from Git Bash)
        $out = pwsh -NoProfile -Command "Remove-Item Env:MSYSTEM -ErrorAction SilentlyContinue; . '$p' *> `$null; idf.py --version 2>&1; esptool.py version 2>&1 | Select-Object -Last 1" 2>&1
        "[$name] " + (($out | Where-Object { $_ -match '\S' } | Select-Object -Last 2) -join ' | ')
    }
}
exit ([int]($diffs -gt 0))
