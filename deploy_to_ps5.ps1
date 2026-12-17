param(
    [string]$Ps5Ip = "",
    [int]$ElfPort = 9021,
    [string]$UsbDrive = ""
)

$ErrorActionPreference = "Stop"
$projDir = $PSScriptRoot
$elfPath = Join-Path $projDir "garlic-savehub.elf"
$bundleDir = Join-Path $projDir "dist\homebrew\GarlicSaveHub"

if (-not (Test-Path $elfPath)) {
    throw "garlic-savehub.elf not found. Run build_ps5.ps1 first."
}

if ($UsbDrive) {
    $driveRoot = $UsbDrive.TrimEnd('\','/')
    if ($driveRoot -match '^[A-Za-z]:$') { $driveRoot += "\" }
    $targetDir = Join-Path $driveRoot "homebrew\GarlicSaveHub"
    Write-Host "Copying exFAT USB Homebrew bundle to $targetDir ..." -ForegroundColor Cyan
    New-Item -ItemType Directory -Force -Path $targetDir | Out-Null
    Copy-Item -Recurse -Force "$bundleDir\*" $targetDir
    Write-Host "Copied! Plug USB into PS5 and launch Garlic SaveHub from Homebrew Launcher (websrv)." -ForegroundColor Green
}

if ($Ps5Ip) {
    Write-Host "Sending garlic-savehub.elf to ${Ps5Ip}:${ElfPort} (elfldr)..." -ForegroundColor Cyan
    $bytes = [System.IO.File]::ReadAllBytes($elfPath)
    $client = New-Object System.Net.Sockets.TcpClient
    $client.Connect($Ps5Ip, $ElfPort)
    $stream = $client.GetStream()
    $stream.Write($bytes, 0, $bytes.Length)
    $stream.Flush()
    $client.Close()
    Write-Host "Sent $($bytes.Length) bytes! PS5 will start SaveHub on port 8085 and open its browser." -ForegroundColor Green
}

if (-not $UsbDrive -and -not $Ps5Ip) {
    Write-Host "Usage examples:" -ForegroundColor Yellow
    Write-Host "  1) Copy to exFAT USB drive E:\homebrew\GarlicSaveHub\:"
    Write-Host "       .\deploy_to_ps5.ps1 -UsbDrive E:"
    Write-Host "  2) Send ELF one-time over LAN to elfldr (port 9021):"
    Write-Host "       .\deploy_to_ps5.ps1 -Ps5Ip 192.168.1.50"
}
