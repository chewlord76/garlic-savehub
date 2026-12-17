$ErrorActionPreference = "Stop"
$projDir = $PSScriptRoot
$wslPath = (wsl -d Ubuntu -- wslpath -a $projDir).Trim()
Write-Host "Building Garlic SaveHub PS5 ELF in WSL ($wslPath)..." -ForegroundColor Cyan
wsl -d Ubuntu -- bash -lc "cd '$wslPath' && make PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk"
if ($LASTEXITCODE -ne 0) {
    throw "PS5 ELF build failed with exit code $LASTEXITCODE"
}
Write-Host "Build succeeded!" -ForegroundColor Green
Get-Item "$projDir\garlic-savehub.elf","$projDir\dist\homebrew\GarlicSaveHub\eboot.elf" | Select-Object Name, Length, LastWriteTime | Format-Table -AutoSize
