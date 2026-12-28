param([string]$GameBin32 = 'D:\SteamLibrary\steamapps\common\Resident Evil 4\Bin32')
$ErrorActionPreference = 'Stop'

$exe = Join-Path $GameBin32 'bio4.exe'
if (-not (Test-Path -LiteralPath $exe)) { throw "bio4.exe not found in $GameBin32" }

$bytes = [IO.File]::ReadAllBytes($exe)
$pe = [BitConverter]::ToInt32($bytes, 0x3c)
$stamp = [BitConverter]::ToUInt32($bytes, $pe + 8)
if ($stamp -ne 0x5A6192E5) { throw ('Unsupported bio4.exe timestamp: 0x{0:X8}' -f $stamp) }

$running = Get-Process bio4 -ErrorAction SilentlyContinue | Where-Object { $_.Path -eq $exe }
if ($running) { throw 'Close Resident Evil 4 before installing.' }

# Prefer the project's own dinput8 loader + plugin (works standalone and can chain other mods).
$loaderCandidates = @(
  (Join-Path $PSScriptRoot 'dist\dinput8.dll'),
  (Join-Path $PSScriptRoot 'build-mingw\dinput8.dll'),
  (Join-Path $PSScriptRoot 'build\Release\dinput8.dll'),
  (Join-Path $PSScriptRoot 'build\dinput8.dll')
)
$pluginCandidates = @(
  (Join-Path $PSScriptRoot 'dist\re4bettermovement.dll'),
  (Join-Path $PSScriptRoot 'build-mingw\re4bettermovement.dll'),
  (Join-Path $PSScriptRoot 'build\Release\re4bettermovement.dll'),
  (Join-Path $PSScriptRoot 'build\re4bettermovement.dll')
)
$loader = $loaderCandidates | Where-Object { Test-Path -LiteralPath $_ } | Select-Object -First 1
$plugin = $pluginCandidates | Where-Object { Test-Path -LiteralPath $_ } | Select-Object -First 1

# Fallback: legacy Ultimate ASI Loader + ASI.
$asiCandidates = @(
  (Join-Path $PSScriptRoot 'dist\RE4OGAimWalk.asi'),
  (Join-Path $PSScriptRoot 'build-mingw\RE4OGAimWalk.asi'),
  (Join-Path $PSScriptRoot 'build\Release\RE4OGAimWalk.asi'),
  (Join-Path $PSScriptRoot 'build\RE4OGAimWalk.asi')
)
$asi = $asiCandidates | Where-Object { Test-Path -LiteralPath $_ } | Select-Object -First 1
$ultimateAsiLoader = Join-Path $PSScriptRoot 'third_party\ultimate-asi-loader\dinput8.dll'

$useOwnLoader = $loader -and $plugin
if (-not $useOwnLoader) {
  if (-not $asi) { throw 'Build output missing: re4bettermovement.dll / RE4OGAimWalk.asi not found.' }
  if (-not (Test-Path -LiteralPath $ultimateAsiLoader)) { throw "ASI loader missing: $ultimateAsiLoader (or build the project's dinput8 loader)" }
}

$targetDinput8 = Join-Path $GameBin32 'dinput8.dll'
if (Test-Path -LiteralPath $targetDinput8) {
  throw "dinput8.dll already exists in $GameBin32. If this is another mod (e.g. Co-op), rename it to a chain name like RE4CoopDinput8.dll or dinput8_original.dll, then re-run. Use install-coop.ps1 for Co-op."
}

$state = Join-Path $GameBin32 'RE4OGAimWalk'
if (Test-Path -LiteralPath $state) { throw "Install state already exists: $state" }

$toInstall = @()
if ($useOwnLoader) {
  $toInstall += @{ Source = $loader; Name = 'dinput8.dll' }
  $toInstall += @{ Source = $plugin; Name = 're4bettermovement.dll' }
} else {
  $toInstall += @{ Source = $ultimateAsiLoader; Name = 'dinput8.dll' }
  $toInstall += @{ Source = $asi; Name = 'RE4OGAimWalk.asi' }
}

foreach ($item in $toInstall) {
  $dest = Join-Path $GameBin32 $item.Name
  if (Test-Path -LiteralPath $dest) { throw "Will not overwrite existing $($item.Name); inspect the existing mod or loader first." }
}

New-Item -ItemType Directory -Path $state | Out-Null
foreach ($item in $toInstall) {
  Copy-Item -LiteralPath $item.Source -Destination (Join-Path $GameBin32 $item.Name)
}

$rows = @("file`tsha256")
foreach ($item in $toInstall) {
  $hash = (Get-FileHash -LiteralPath (Join-Path $GameBin32 $item.Name) -Algorithm SHA256).Hash
  $rows += "$($item.Name)`t$hash"
}
Set-Content -LiteralPath (Join-Path $state 'installed.tsv') -Value $rows -Encoding utf8

$names = ($toInstall | ForEach-Object { $_.Name }) -join ', '
"Installed RE4 OG Aim Walk into $GameBin32 ($names)"
