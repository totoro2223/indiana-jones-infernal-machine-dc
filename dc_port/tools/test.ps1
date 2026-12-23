# Prueba de la base (planificador, VMU, guardado) en Flycast: oculto y sin sonido.
$root = (Resolve-Path "$PSScriptRoot\..\..").Path
Push-Location $root
try {
    & "$PSScriptRoot\build.ps1" -Options '-DIJIM_SELFTEST=ON' | Out-File dc_port\build\build.log -Encoding utf8
    & "$PSScriptRoot\run_flycast.ps1" -Seconds 50 -StopOn 'selftest\] (OK|FALLO)|xception|ASSERT' | Out-Null
    $log = Get-Content dc_port\build\dc-serial.txt | Where-Object { $_.Trim() }
    $log | Select-String 'ijim\]|selftest|vmu\]|quick\]|asm\]|^  \[|xception|ASSERT'
    if (-not ($log -match 'selftest\] OK')) { exit 1 }
} finally {
    & "$PSScriptRoot\build.ps1" -Options '-DIJIM_SELFTEST=OFF' | Out-File dc_port\build\build.log -Encoding utf8 # el disco vuelve al juego
    Pop-Location
}
