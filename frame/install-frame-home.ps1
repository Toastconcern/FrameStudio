# Installs Frame Home on a Steam Frame from a Windows PC, without Frame Studio: the same steps as Studio's
# Frame > Install on Steam Frame. Needs ssh access to the headset (its developer key, or a password) and an ssh
# client: Windows' own OpenSSH (Settings > Optional features) or Git for Windows'.
#
#   powershell -ExecutionPolicy Bypass -File install-frame-home.ps1 [-HostName HOST] [environment.fenv | bundle.fbundle ...]
#   powershell -ExecutionPolicy Bypass -File install-frame-home.ps1 [-HostName HOST] -Uninstall [-KeepEnvironments | -DeleteEnvironments]
#
# HOST: the headset's ssh address (default "steamos@frame": an entry named frame in ~/.ssh/config, or the headset's
# name on the network; an IP works too, e.g. steamos@192.168.1.50). Environments (.fenv) given are copied into its
# selector as well; the first .fenv is the one shown. Bundles (.fbundle) are copied as they are and the headset's
# Environments panel unpacks them into their environments (they never change the one shown). -Uninstall removes Frame
# Home and everything it made from the headset and gives the environment back to SteamVR; it asks whether to keep the
# environments installed on the headset unless -KeepEnvironments or -DeleteEnvironments says.
param(
    [string]$HostName = "steamos@frame",
    [switch]$Uninstall,
    [switch]$KeepEnvironments,
    [switch]$DeleteEnvironments,
    [Parameter(ValueFromRemainingArguments = $true)][string[]]$Environments = @()
)
$ErrorActionPreference = "Stop"
function Say($text) { Write-Host "frame-home: $text" }

# ssh / scp: Windows' OpenSSH, else Git for Windows' copy (as Frame Studio finds them)
function Find-Tool($name) {
    $onPath = Get-Command "$name.exe" -ErrorAction SilentlyContinue
    if ($onPath) { return $onPath.Source }
    $tries = @("$env:WINDIR\System32\OpenSSH\$name.exe")
    foreach ($root in @($env:ProgramW6432, $env:ProgramFiles, $env:LOCALAPPDATA)) {
        if ($root) { $tries += "$root\Git\usr\bin\$name.exe"; $tries += "$root\Programs\Git\usr\bin\$name.exe" }
    }
    foreach ($t in $tries) { if (Test-Path $t) { return $t } }
    throw "No $name found: turn on Windows' OpenSSH Client (Settings > Apps > Optional features), or install Git for Windows."
}
$ssh = Find-Tool "ssh"
$scp = Find-Tool "scp"
# remembered as typed, for next time (the .bat files and Frame Studio read it)
try {
    $hostDir = Join-Path $env:APPDATA "FrameStudio"
    New-Item -ItemType Directory -Force $hostDir | Out-Null
    Set-Content -Path (Join-Path $hostDir "frame-host.txt") -Value $HostName -Encoding ascii
} catch {}
if ($HostName -notmatch "@") { $HostName = "steamos@$HostName" }

# The name an environment gets on the headset: lowercase, spaces as dashes, only [a-z0-9._-] (as Studio names them).
# When that drops characters (accents, other scripts) a short hash of the real name is added, so two such names don't
# become the same file, and an all-non-Latin one doesn't become a bare ".fenv".
function Frame-Name($path) {
    $base = [IO.Path]::GetFileName($path)
    $low = $base.ToLowerInvariant() -replace " ", "-"
    $n = $low -replace "[^a-z0-9._-]", ""
    $dot = $n.LastIndexOf(".")
    $stem = if ($dot -ge 0) { $n.Substring(0, $dot) } else { $n }
    if ($n -ne $low -or $stem -eq "") {
        $sha = [Security.Cryptography.SHA1]::Create().ComputeHash([Text.Encoding]::UTF8.GetBytes($base))
        $h = -join ($sha[0..3] | ForEach-Object { $_.ToString("x2") })
        $ext = if ($dot -ge 0) { $n.Substring($dot) } else { "" }
        if ($stem -eq "") { $stem = "environment" }
        $n = "$stem-$h$ext"
    }
    return $n
}

$payload = Join-Path $PSScriptRoot "payload"
if (-not $Uninstall -and -not (Test-Path (Join-Path $payload "install.sh"))) { throw "The headset files are missing: expected $payload\install.sh" }

Say "connecting to $HostName"
$arch = & $ssh -o ConnectTimeout=8 $HostName "mkdir -p frame-home/envs frame-home/.install && uname -m"
if ($LASTEXITCODE -ne 0) { throw "Can't reach $HostName over ssh (is the headset on, in developer mode, with ssh enabled?)" }
if ("$arch".Trim() -ne "aarch64") { throw "$HostName is a $arch machine, not a Steam Frame" }

if ($Uninstall) {
    $keep = if ($DeleteEnvironments) { "all" } elseif ($KeepEnvironments) { "keep" } else { "" }
    if (-not $keep) {
        Add-Type -AssemblyName System.Windows.Forms
        $answer = [System.Windows.Forms.MessageBox]::Show(
            "Remove Frame Home from the headset ($HostName)?`r`n`r`nEverything Frame Home put there goes, and SteamVR gets its own environment back.`r`n`r`nKeep the environments installed on the headset?`r`n  Yes: keep them (a reinstall finds them again)`r`n  No: delete them too",
            "Uninstall Frame Home", [System.Windows.Forms.MessageBoxButtons]::YesNoCancel, [System.Windows.Forms.MessageBoxIcon]::Question)
        if ($answer -eq [System.Windows.Forms.DialogResult]::Cancel) { Say "cancelled"; exit 0 }
        $keep = if ($answer -eq [System.Windows.Forms.DialogResult]::Yes) { "keep" } else { "all" }
    }
    # (never uninstalled with a copy like this one: the installed Frame Home's own script knows what it put there)
    & $ssh $HostName "if [ -f frame-home/uninstall.sh ]; then sh frame-home/uninstall.sh uninstall $keep; elif [ -f frame-home/.install/frame/install.sh ]; then sh frame-home/.install/frame/install.sh uninstall $keep; elif [ -x frame-home/bin/frame-home ]; then frame-home/bin/frame-home --uninstall; else echo 'frame-install: Frame Home is not installed on this headset'; fi"
    if ($LASTEXITCODE -ne 0) { throw "Uninstalling on the headset failed (see above)" }
} else {
    Say "copying Frame Home"
    & $ssh $HostName "rm -rf frame-home/.install/frame"
    # Relative source from its own folder: scp would read "C:\..." as a host named C.
    Push-Location $PSScriptRoot
    try { & $scp -q -r payload "${HostName}:frame-home/.install/frame" } finally { Pop-Location }
    if ($LASTEXITCODE -ne 0) { throw "Copying to the headset failed" }
    foreach ($f in $Environments) {
        if (-not (Test-Path $f)) { Say "no such file: $f"; continue }
        $name = Frame-Name $f
        Say "copying $([IO.Path]::GetFileName($f)) -> $name"
        Push-Location (Split-Path -Parent (Resolve-Path $f))
        try { & $scp -q ([IO.Path]::GetFileName($f)) "${HostName}:frame-home/envs/$name.part" } finally { Pop-Location }
        if ($LASTEXITCODE -ne 0) {   # (no half-copied file left behind, and the one shown stays as it was)
            & $ssh $HostName "rm -f frame-home/envs/$name.part"
            Say "couldn't copy $([IO.Path]::GetFileName($f)) (the headset's disk is full, or the connection dropped)"
            continue
        }
        & $ssh $HostName "mv -f frame-home/envs/$name.part frame-home/envs/$name"
    }
    & $ssh $HostName "sed -i 's/\r`$//' frame-home/.install/frame/install.sh; sh frame-home/.install/frame/install.sh"
    if ($LASTEXITCODE -ne 0) { throw "The installer on the headset failed (see above)" }
    # The first environment given is the one shown (a bundle's are only known once the headset unpacks it: skipped).
    $first = $Environments | Where-Object { $_ -match "\.fenv$" } | Select-Object -First 1
    if ($first -and (Test-Path $first)) {
        $name = Frame-Name $first
        & $ssh $HostName "if [ -f 'frame-home/envs/$name' ]; then printf '%s\n' '$name' > frame-home/current; fi"
    }
}
Say "done"
