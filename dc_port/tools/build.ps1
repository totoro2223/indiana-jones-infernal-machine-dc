# Compila dc_port\build\ijim_dc.elf y arma el disco de prueba ijim_dc.cdi.
param([string]$Sdk = 'D:\DreamSDK', [int]$Jobs = 2, [string[]]$Options = @(), [string]$Rom = '', [switch]$Iso, [string]$Build = '')
$ErrorActionPreference = 'Stop'
$src = (Resolve-Path "$PSScriptRoot\..").Path
if (-not $Build) { $Build = "$src\build" }
$data = "$src\build\data" # de los convert_*.py, compartido por todas las compilaciones
$dc = "$Sdk\opt\toolchains\dc"
$env:PATH = "$Sdk\mingw64\bin;$Sdk\usr\bin;$env:PATH"
$env:KOS_BASE = ("$dc\kos" -replace '\\', '/')
$env:KOS_CC_BASE = ("$dc\sh-elf" -replace '\\', '/')
$env:PYTHONDONTWRITEBYTECODE = '1'
$py = (Get-Command python -All | Where-Object Source -notlike "$Sdk*" | Select-Object -First 1).Source
function Invoke-Tool($exe) { & $exe @args; if ($LASTEXITCODE) { throw "$exe fallo ($LASTEXITCODE)" } }

if (-not $Rom) { $Rom = "$src\..\..\rom\ijim_usa.z64" }
$Options += "-DIJIM_ROM=$($Rom -replace '\\', '/')"
Invoke-Tool cmake -S $src -B $Build -G Ninja "-DCMAKE_TOOLCHAIN_FILE=$src\cmake\dreamcast.cmake" -DCMAKE_BUILD_TYPE= "-DPython3_EXECUTABLE=$py" @Options
Invoke-Tool cmake --build $Build -j $Jobs
if (Test-Path $rom) {
    Invoke-Tool $py "$src\tools\gen_gamedata.py" --check "$src\..\pc_port" "$dc\sh-elf\bin\sh-elf-nm.exe" "$Build\ijim_dc.elf" $rom
}
Push-Location $Build
try {
    Invoke-Tool "$dc\sh-elf\bin\sh-elf-size.exe" ijim_dc.elf
    Invoke-Tool "$dc\sh-elf\bin\sh-elf-objcopy.exe" -R .stack -O binary ijim_dc.elf ijim_dc.bin
    New-Item -ItemType Directory -Force disc | Out-Null
    Invoke-Tool "$dc\kos\utils\scramble\scramble.exe" ijim_dc.bin disc\1ST_READ.BIN
    Invoke-Tool "$dc\kos\utils\makeip\makeip.exe" -f -g IJIM -n IJIMDC IP.BIN
    $sort = @()
    if ((Test-Path $rom) -and (Test-Path "$data\UI.BIN")) { # los convert_*.py ya se ejecutaron
        Invoke-Tool $py "$src\tools\make_disc.py" $rom $data disc
        $sort = '-sort', 'disc.sort'
    }
    Invoke-Tool "$Sdk\usr\bin\mkisofs.exe" -quiet @sort -C '0,11702' -V IJIM -G IP.BIN -r -J -l -o ijim_dc.iso disc
    Invoke-Tool "$Sdk\usr\bin\cdi4dc.exe" ijim_dc.iso ijim_dc.cdi | Out-Null
    if ($Iso) { # DreamShell (SD/IDE): una sola sesion, sin el -C del CDI; KOS lee por DMA
        Invoke-Tool "$Sdk\usr\bin\mkisofs.exe" -quiet @sort -V IJIM -G IP.BIN -r -J -l -o ijim_dc_dma.iso disc
    }
} finally { Pop-Location }
