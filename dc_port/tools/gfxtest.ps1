# Prueba del render: compila con DC_GFX_TEST en la misma carpeta, arma un disco minimo y lo ejecuta
# en Flycast (oculto y sin sonido) con capturas; EmulateFramebuffer deja la imagen en la VRAM para leerla. Al acabar deja la opcion apagada, salvo -Keep.
param([string]$Sdk = 'D:\DreamSDK', [int]$Jobs = 1, [int]$Level = 0, [int]$Seconds = 90, [int[]]$Shots = @(), [switch]$Keep)
$ErrorActionPreference = 'Stop'
$src = (Resolve-Path "$PSScriptRoot\..").Path
$b = "$src\build"
$dc = "$Sdk\opt\toolchains\dc"
$env:PATH = "$Sdk\mingw64\bin;$Sdk\usr\bin;$env:PATH"
$env:KOS_BASE = ("$dc\kos" -replace '\\', '/')
$env:KOS_CC_BASE = ("$dc\sh-elf" -replace '\\', '/')
$env:PYTHONDONTWRITEBYTECODE = '1'
$py = (Get-Command python -All | Where-Object Source -notlike "$Sdk*" | Select-Object -First 1).Source
function Invoke-Tool($exe) { & $exe @args; if ($LASTEXITCODE) { throw "$exe fallo ($LASTEXITCODE)" } }

Invoke-Tool cmake -S $src -B $b -G Ninja "-DCMAKE_TOOLCHAIN_FILE=$src\cmake\dreamcast.cmake" -DCMAKE_BUILD_TYPE= "-DPython3_EXECUTABLE=$py" -DDC_GFX_TEST=ON | Out-Null
Invoke-Tool cmake --build $b -j $Jobs
New-Item -ItemType Directory -Force "$b\gfxdisc" | Out-Null
Invoke-Tool $py "$src\tools\gfxtest_data.py" "$src\..\..\rom\ijim_usa.z64" "$b\data" "$b\gfxdisc\GFXTEST.BIN" $Level
Push-Location $b
try {
    Invoke-Tool "$dc\sh-elf\bin\sh-elf-objcopy.exe" -R .stack -O binary ijim_dc.elf ijim_dc.bin
    Invoke-Tool "$dc\kos\utils\scramble\scramble.exe" ijim_dc.bin gfxdisc\1ST_READ.BIN
    Invoke-Tool "$dc\kos\utils\makeip\makeip.exe" -f -g IJIM -n IJIMDC IP.BIN
    Invoke-Tool "$Sdk\usr\bin\mkisofs.exe" -quiet -C '0,11702' -V IJIM -G IP.BIN -r -J -l -o gfxtest.iso gfxdisc
    Invoke-Tool "$Sdk\usr\bin\cdi4dc.exe" gfxtest.iso gfxtest.cdi | Out-Null
} finally { Pop-Location }
Push-Location "$src\.."
try {
    & "$PSScriptRoot\run_flycast.ps1" -Cdi dc_port\build\gfxtest.cdi -Out dc_port\build\gfx-serial.txt -Seconds $Seconds -Shots $Shots -FlycastArgs '-config config:aica.Volume=0 -config config:rend.EmulateFramebuffer=yes' -StopOn 'selftest (OK|FALLO)|xception|ASSERT|ssertion' | Out-Null
} finally { Pop-Location }
$log = Get-Content "$b\gfx-serial.txt" | Where-Object { $_.Trim() }
$log | Select-String 'gfx\]|tex\]|xception|ssert|PC|PR '
if (-not $Keep) { Invoke-Tool cmake -S $src -B $b -DDC_GFX_TEST=OFF | Out-Null }
if (-not ($log -match 'selftest OK')) { exit 1 }
