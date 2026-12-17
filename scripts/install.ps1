# Installs Nubols on Windows. In PowerShell:
#
#   irm https://nubols.com/install.ps1 | iex
#
# By default this installs the native Windows binary (nubols.exe) into
# %LOCALAPPDATA%\Nubols\bin and adds it to your user PATH (no admin rights
# or WSL required).
#
# To install inside WSL instead and add a Windows shim, set $env:NUBOLS_WSL = '1':
#   $env:NUBOLS_WSL = '1'; irm https://nubols.com/install.ps1 | iex
#
# Settings (environment variables, since `iex` takes no arguments):
#   NUBOLS_WSL            set to '1' to install inside WSL instead of native Windows
#   NUBOLS_VERSION        specific version to install (default: latest)
#   NUBOLS_INSTALL_BASE   release hosting URL (default: https://nubols.com/releases/agent)
#   NUBOLS_BIN_DIR        install folder (default: %LOCALAPPDATA%\Nubols\bin)
#   NUBOLS_WSL_DISTRO     WSL distribution to use when NUBOLS_WSL=1
#   NUBOLS_INSTALL_SCRIPT install.sh URL when NUBOLS_WSL=1 (default: https://nubols.com/install.sh)
#   NUBOLS_INSTALL_PREFIX Linux install prefix when NUBOLS_WSL=1 (default: ~/.local)

& {
    $ErrorActionPreference = 'Stop'
    function Stop-Install([string]$message) {
        Write-Host $message -ForegroundColor Red
        throw 'Nubols was not installed.'
    }

    # Windows PowerShell 5.1 returns a body served as application/octet-stream
    # (GitHub release assets) as bytes, not text.
    function Get-Text([string]$uri) {
        $content = (Invoke-WebRequest -UseBasicParsing -Uri $uri).Content
        if ($content -is [byte[]]) { return [System.Text.Encoding]::UTF8.GetString($content) }
        return [string]$content
    }
    function Add-UserPath([string]$dir) {
        $userPath = [Environment]::GetEnvironmentVariable('Path', 'User')
        $entries = @(if ($userPath) { $userPath -split ';' | Where-Object { $_ } })
        if ($entries -notcontains $dir) {
            [Environment]::SetEnvironmentVariable('Path', (($entries + $dir) -join ';'), 'User')
        }
        if (($env:Path -split ';') -notcontains $dir) { $env:Path = "$env:Path;$dir" }
    }

    $bin = if ($env:NUBOLS_BIN_DIR) { $env:NUBOLS_BIN_DIR } else { Join-Path $env:LOCALAPPDATA 'Nubols\bin' }

    if ($env:NUBOLS_WSL -eq '1') {
        if (-not (Get-Command wsl.exe -ErrorAction SilentlyContinue)) {
            Stop-Install "WSL is not installed. Run 'wsl --install', restart Windows, then run this command again."
        }

        # WSL prints UTF-16 unless asked for UTF-8.
        $env:WSL_UTF8 = '1'
        $listing = @(& wsl.exe --list --verbose 2>$null | ForEach-Object { "$_".Trim([char]0, ' ') } | Where-Object { $_ })
        $distros = @($listing | Select-Object -Skip 1 | ForEach-Object { ($_ -replace '^\*\s*', '') -split '\s+' | Select-Object -First 1 })
        if ($distros.Count -eq 0) {
            Stop-Install "WSL has no Linux distribution yet. Run 'wsl --install -d Ubuntu', finish its setup, then run this command again."
        }
        $distro = $env:NUBOLS_WSL_DISTRO
        if (-not $distro) {
            $default = $listing | Where-Object { $_ -like '`**' } | Select-Object -First 1
            $distro = if ($default) { (($default -replace '^\*\s*', '') -split '\s+')[0] } else { $distros[0] }
        }
        if ($distros -notcontains $distro) {
            Stop-Install "WSL has no distribution named '$distro'. Installed: $($distros -join ', ')."
        }
        # Nubols Desktop keeps its own distribution; the command line gets yours.
        if ($distro -in @('Nubols', 'Nebula')) {
            Stop-Install "'$distro' belongs to Nubols Desktop. Set NUBOLS_WSL_DISTRO to another distribution (installed: $($distros -join ', '))."
        }

        $script = if ($env:NUBOLS_INSTALL_SCRIPT) { $env:NUBOLS_INSTALL_SCRIPT } else { 'https://nubols.com/install.sh' }
        $arguments = ''
        if ($env:NUBOLS_INSTALL_BASE) { $arguments += " --base-url '$($env:NUBOLS_INSTALL_BASE)'" }
        if ($env:NUBOLS_INSTALL_PREFIX) { $arguments += " --prefix '$($env:NUBOLS_INSTALL_PREFIX)'" }
        Write-Host "Installing Nubols in WSL ($distro)..."
        $command = "command -v curl >/dev/null 2>&1 || { echo 'Install curl in $distro first (for example: sudo apt install curl).' >&2; exit 1; }; " +
                   "curl -fsSL '$script' | sh -s -- $arguments"
        & wsl.exe -d $distro -e sh -c $command
        if ($LASTEXITCODE -ne 0) { Stop-Install 'The installer inside WSL failed; see its message above.' }

        $linuxHome = (& wsl.exe -d $distro -e sh -c 'printf %s "$HOME"' | Out-String).Trim()
        if (-not $linuxHome) { Stop-Install "Could not find your home folder in $distro." }
        $prefix = if ($env:NUBOLS_INSTALL_PREFIX) { $env:NUBOLS_INSTALL_PREFIX } else { "$linuxHome/.local" }
        $binary = "$prefix/bin/nubols"
        & wsl.exe -d $distro -e test -x $binary
        if ($LASTEXITCODE -ne 0) { Stop-Install "The installer finished, but $binary is missing." }

        New-Item -ItemType Directory -Force -Path $bin | Out-Null
        $shim = "@echo off`r`nwsl.exe -d $distro --cd `"%CD%`" --exec `"$binary`" %*`r`n"
        [System.IO.File]::WriteAllText((Join-Path $bin 'nubols.cmd'), $shim, [System.Text.Encoding]::ASCII)
        Add-UserPath $bin

        Write-Host ''
        Write-Host 'Nubols is installed. Run: nubols' -ForegroundColor Green
        Write-Host "It runs in WSL ($distro), in the folder you start it from. New terminals find it automatically."
        return
    }

    # Native Windows x86_64 installation.
    $arch = $env:PROCESSOR_ARCHITECTURE
    if ($arch -ne 'AMD64' -and $env:PROCESSOR_ARCHITEW6432 -ne 'AMD64') {
        Stop-Install "Native Windows builds currently require x86_64 (detected: $arch). Set `$env:NUBOLS_WSL = '1' to install via WSL."
    }

    $base = if ($env:NUBOLS_INSTALL_BASE) { $env:NUBOLS_INSTALL_BASE.TrimEnd('/') } else { 'https://nubols.com/releases/agent' }
    $version = if ($env:NUBOLS_VERSION) { $env:NUBOLS_VERSION.Trim().TrimStart('v') } else {
        (Get-Text "$base/latest.txt").Trim().TrimStart('v')
    }
    if (-not $version) { Stop-Install "Could not determine the latest Nubols version from $base/latest.txt." }

    $archiveName = 'nubols-windows-x86_64.zip'
    $archiveUrl = "$base/v$version/$archiveName"
    $sumsUrl = "$base/v$version/SHA256SUMS"

    $stage = Join-Path ([System.IO.Path]::GetTempPath()) ("nubols-install-" + [System.Guid]::NewGuid().ToString('N'))
    New-Item -ItemType Directory -Force -Path $stage | Out-Null
    try {
        $zipPath = Join-Path $stage $archiveName
        $sumsPath = Join-Path $stage 'SHA256SUMS'
        Write-Host "Downloading Nubols v$version for Windows..."
        Invoke-WebRequest -UseBasicParsing -Uri $archiveUrl -OutFile $zipPath
        Invoke-WebRequest -UseBasicParsing -Uri $sumsUrl -OutFile $sumsPath

        $expectedLine = Get-Content $sumsPath | Where-Object { $_ -match "\s+\*?$([regex]::Escape($archiveName))$" } | Select-Object -First 1
        if (-not $expectedLine) { Stop-Install "Checksum for $archiveName not found in SHA256SUMS." }
        $expectedHash = ($expectedLine -split '\s+')[0].ToLowerInvariant()
        $actualHash = (Get-FileHash -Algorithm SHA256 -Path $zipPath).Hash.ToLowerInvariant()
        if ($actualHash -ne $expectedHash) {
            Stop-Install "SHA-256 verification failed for $archiveName (expected $expectedHash, got $actualHash)."
        }

        $extractDir = Join-Path $stage 'extract'
        Expand-Archive -Path $zipPath -DestinationPath $extractDir -Force
        $extractedExe = Join-Path $extractDir 'nubols.exe'
        if (-not (Test-Path $extractedExe)) { Stop-Install "Release archive did not contain nubols.exe." }

        New-Item -ItemType Directory -Force -Path $bin | Out-Null
        $targetExe = Join-Path $bin 'nubols.exe'
        Copy-Item -Path $extractedExe -Destination $targetExe -Force
        # Remove any legacy WSL shim so native nubols.exe is invoked directly.
        $oldShim = Join-Path $bin 'nubols.cmd'
        if (Test-Path $oldShim) { Remove-Item -Path $oldShim -Force }

        Add-UserPath $bin

        & $targetExe --version | Out-Null
        if ($LASTEXITCODE -ne 0) { Stop-Install "Installed $targetExe, but --version failed." }

        Write-Host ''
        Write-Host "Nubols v$version is installed at $targetExe" -ForegroundColor Green
        Write-Host 'Run: nubols (open a new terminal if PowerShell does not pick up PATH immediately).'
    } finally {
        Remove-Item -Path $stage -Recurse -Force -ErrorAction SilentlyContinue
    }
}
