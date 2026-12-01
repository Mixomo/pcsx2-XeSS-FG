<#
.SYNOPSIS
    Bootstrap y build de PCSX2 (Windows x64, MSVC + CMake + Ninja).

.DESCRIPTION
    Prepara un entorno de compilacion autocontenido en la carpeta del repo:
      - Localiza Visual Studio 2022/2026 (vswhere) y carga el entorno de MSVC x64.
      - Usa CMake / Ninja / 7-Zip del sistema; si faltan, los descarga a .local\tools.
      - Descarga las dependencias precompiladas oficiales (PCSX2/pcsx2-windows-dependencies)
        a deps\, o las compila desde codigo con -DepsFromSource.
      - Descarga patches.zip (opcional) a bin\resources.
      - Configura, compila e instala (copia exe + DLLs + Qt) en bin\.

    Todo lo descargado vive en .local\ (ignorado por git) y deps\.

.EXAMPLE
    build.bat                      # Release, incremental
    build.bat devel -Run           # Devel y lanza el emulador
    build.bat debug -Clean         # Debug desde cero
    build.bat -UpdateDeps          # Fuerza re-descarga de dependencias
    build.bat -SetupOnly           # Solo prepara el entorno (sin compilar)
#>
[CmdletBinding()]
param(
    [Parameter(Position = 0)]
    [ValidateSet('Release', 'Devel', 'Debug')]
    [string]$Config = 'Release',

    [switch]$Clean,            # Borra la carpeta de build de esta configuracion
    [switch]$Reconfigure,      # Fuerza re-ejecutar la configuracion de CMake
    [switch]$UpdateDeps,       # Vuelve a descargar las dependencias precompiladas
    [switch]$DepsFromSource,   # Compila las dependencias desde codigo (lento, >1h)
    [switch]$SkipPatches,      # No descarga patches.zip
    [switch]$Lto,              # Activa LTO/LTCG (mas lento de compilar)
    [switch]$Tests,            # Compila y ejecuta los tests unitarios
    [switch]$NoInstall,        # No copia el resultado a bin\
    [switch]$Run,              # Lanza pcsx2-qt al terminar
    [switch]$SetupOnly,        # Solo prepara herramientas y dependencias
    [switch]$Help,
    [string[]]$CMakeArgs = @() # Argumentos extra para la configuracion de CMake
)

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'   # Invoke-WebRequest es muy lento con barra de progreso en PS 5.1
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12

if ($Help) { Get-Help $PSCommandPath -Detailed; exit 0 }

# ---------------------------------------------------------------------------
# Rutas
# ---------------------------------------------------------------------------
$Root      = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
$LocalDir  = Join-Path $Root '.local'
$Downloads = Join-Path $LocalDir 'downloads'
$ToolsDir  = Join-Path $LocalDir 'tools'
$TmpDir    = Join-Path $LocalDir 'tmp'
$DepsDir   = Join-Path $Root 'deps'
$BinDir    = Join-Path $Root 'bin'
$BuildDir  = Join-Path $Root ('build\' + $Config.ToLower())
$DepsMarker = Join-Path $DepsDir '.bootstrap-deps.json'

# Versiones de herramientas portables (solo se usan si no hay una en el sistema/VS).
$CMakePortableVersion = '3.31.6'
$NinjaPortableVersion = '1.12.1'
$CMakeMinVersion      = [version]'3.25'

$DepsRepo  = 'PCSX2/pcsx2-windows-dependencies'
$DepsTag   = 'latest-windows-dependencies'
$DepsAsset = 'pcsx2-windows-dependencies.7z'
$PatchesUrl = 'https://github.com/PCSX2/pcsx2_patches/releases/latest/download/patches.zip'

# Intel XeSS SDK (incluye XeFG = frame generation y XeLL = baja latencia). Version fijada.
$XeSSVersion = '3.0.2'
$XeSSSha256  = '88b8a373f30e33f3558a77a93e634f11b8132fc3047ea1a8edeead32b8471990'
$XeSSUrl     = "https://github.com/intel/xess/releases/download/v$XeSSVersion/XeSS_SDK_$XeSSVersion.zip"
$XeSSDir     = Join-Path $LocalDir "sdk\xess-$XeSSVersion"

foreach ($d in @($LocalDir, $Downloads, $ToolsDir, $TmpDir)) {
    if (-not (Test-Path $d)) { New-Item -ItemType Directory -Path $d | Out-Null }
}

# ---------------------------------------------------------------------------
# Utilidades
# ---------------------------------------------------------------------------
$script:StepTimer = [Diagnostics.Stopwatch]::StartNew()
function Write-Step([string]$msg) { Write-Host ''; Write-Host "==> $msg" -ForegroundColor Cyan }
function Write-Info([string]$msg) { Write-Host "    $msg" }
function Write-Warn([string]$msg) { Write-Host "    AVISO: $msg" -ForegroundColor Yellow }
function Test-LaunchedFromExplorer {
    # powershell <- cmd (build.bat) <- explorer.exe  => doble clic: mantenemos la ventana abierta.
    try {
        $me  = Get-CimInstance Win32_Process -Filter "ProcessId=$PID"
        $cmd = Get-CimInstance Win32_Process -Filter "ProcessId=$($me.ParentProcessId)"
        $gp  = Get-CimInstance Win32_Process -Filter "ProcessId=$($cmd.ParentProcessId)"
        return ($cmd.Name -eq 'cmd.exe') -and ($gp.Name -eq 'explorer.exe')
    } catch { return $false }
}
$script:PauseAtExit = Test-LaunchedFromExplorer
function Exit-Script([int]$code) {
    if ($script:PauseAtExit) { Write-Host ''; Read-Host 'Pulsa Enter para cerrar' | Out-Null }
    exit $code
}
function Fail([string]$msg) { Write-Host ''; Write-Host "ERROR: $msg" -ForegroundColor Red; Exit-Script 1 }

function Invoke-Native {
    # Ejecuta un programa externo y aborta si devuelve error.
    param([string]$Exe, [string[]]$Arguments)
    Write-Host "    > $Exe $($Arguments -join ' ')" -ForegroundColor DarkGray
    & $Exe @Arguments
    if ($LASTEXITCODE -ne 0) { Fail "'$Exe' termino con codigo $LASTEXITCODE" }
}

function Get-RemoteFile {
    param([string]$Url, [string]$Dest, [string]$Sha256 = '')
    $part = "$Dest.part"
    Write-Info "Descargando $Url"
    $curl = Join-Path $env:SystemRoot 'System32\curl.exe'
    if (Test-Path $curl) {
        & $curl -L --fail --retry 3 --retry-delay 2 --progress-bar -o $part $Url
        if ($LASTEXITCODE -ne 0) { Remove-Item $part -ErrorAction SilentlyContinue; throw "curl fallo ($LASTEXITCODE) descargando $Url" }
    } else {
        Invoke-WebRequest -UseBasicParsing -Uri $Url -OutFile $part
    }
    if ($Sha256) {
        $actual = (Get-FileHash -Algorithm SHA256 $part).Hash.ToLower()
        if ($actual -ne $Sha256.ToLower()) {
            Remove-Item $part -ErrorAction SilentlyContinue
            throw "SHA256 no coincide para $Url (esperado $Sha256, obtenido $actual)"
        }
        Write-Info 'SHA256 verificado.'
    }
    Move-Item -Force $part $Dest
}

function Expand-Zip([string]$Zip, [string]$Dest) {
    if (Test-Path $Dest) { Remove-Item -Recurse -Force $Dest }
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    [IO.Compression.ZipFile]::ExtractToDirectory($Zip, $Dest)
}

function Get-ToolVersion([string]$Exe) {
    try {
        $out = & $Exe --version 2>$null | Select-Object -First 1
        if ($out -match '(\d+\.\d+(\.\d+)?)') { return [version]$Matches[1] }
    } catch { }
    return $null
}

# ---------------------------------------------------------------------------
# 1. Visual Studio / MSVC
# ---------------------------------------------------------------------------
function Import-VsEnvironment {
    Write-Step 'Visual Studio (MSVC x64)'
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (-not (Test-Path $vswhere)) {
        Fail "No se encontro Visual Studio. Instala VS 2022 (17.10+) con 'Desarrollo para el escritorio con C++'."
    }
    $vsPath = $null
    # Igual que el script de dependencias: preferimos VS2022 y luego VS2026.
    foreach ($range in @('[17.10,18.0)', '[18.0,19.0)')) {
        $vsPath = & $vswhere -version $range -latest -products * `
            -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
        if ($vsPath) { break }
    }
    if (-not $vsPath) {
        Fail 'No hay un Visual Studio 17.10+ con las herramientas MSVC x64 instaladas.'
    }
    $vsVersion = & $vswhere -path $vsPath -property catalog_productDisplayVersion
    Write-Info "Visual Studio $vsVersion en $vsPath"

    $vcvars = Join-Path $vsPath 'VC\Auxiliary\Build\vcvars64.bat'
    if (-not (Test-Path $vcvars)) { Fail "No existe $vcvars" }

    # Ejecutamos vcvars en un cmd y copiamos su entorno a este proceso.
    $probe = Join-Path $TmpDir 'vsenv.cmd'
    Set-Content -Path $probe -Encoding ASCII -Value "@call `"$vcvars`" >nul 2>&1 || exit /b 1`r`n@set"
    $lines = & cmd.exe /d /c $probe
    if ($LASTEXITCODE -ne 0) { Fail 'vcvars64.bat fallo.' }
    foreach ($line in $lines) {
        if ($line -match '^([^=]+)=(.*)$') { Set-Item -Path "env:$($Matches[1])" -Value $Matches[2] }
    }

    # Igual que en CI: quitamos LLVM del PATH para que CMake no elija clang por accidente.
    $env:PATH = (($env:PATH -split ';') | Where-Object { $_ -and ($_ -notmatch '\\LLVM\\bin\\?$') }) -join ';'

    if (-not (Get-Command cl.exe -ErrorAction SilentlyContinue)) { Fail 'cl.exe no esta en el PATH tras cargar vcvars.' }
    Write-Info ("MSVC $env:VCToolsVersion, Windows SDK $env:WindowsSDKVersion".TrimEnd('\'))
}

# ---------------------------------------------------------------------------
# 2. Herramientas: CMake, Ninja, 7-Zip
# ---------------------------------------------------------------------------
function Resolve-CMake {
    $cands = @()
    $sys = Get-Command cmake.exe -All -ErrorAction SilentlyContinue | ForEach-Object { $_.Source }
    if ($sys) { $cands += $sys }
    $portable = Join-Path $ToolsDir "cmake\cmake-$CMakePortableVersion-windows-x86_64\bin\cmake.exe"
    $cands += $portable
    foreach ($c in ($cands | Select-Object -Unique)) {
        if (-not (Test-Path $c)) { continue }
        $v = Get-ToolVersion $c
        if ($v -and $v -ge $CMakeMinVersion) { return @{ Path = $c; Version = $v } }
    }
    Write-Info "CMake >= $CMakeMinVersion no encontrado; descargando CMake $CMakePortableVersion portable..."
    $zip = Join-Path $Downloads "cmake-$CMakePortableVersion-windows-x86_64.zip"
    if (-not (Test-Path $zip)) {
        Get-RemoteFile "https://github.com/Kitware/CMake/releases/download/v$CMakePortableVersion/cmake-$CMakePortableVersion-windows-x86_64.zip" $zip
    }
    Expand-Zip $zip (Join-Path $ToolsDir 'cmake')
    return @{ Path = $portable; Version = (Get-ToolVersion $portable) }
}

function Resolve-Ninja {
    $sys = Get-Command ninja.exe -ErrorAction SilentlyContinue
    if ($sys) { return $sys.Source }
    $portable = Join-Path $ToolsDir 'ninja\ninja.exe'
    if (Test-Path $portable) { return $portable }
    Write-Info "Ninja no encontrado; descargando Ninja $NinjaPortableVersion portable..."
    $zip = Join-Path $Downloads "ninja-$NinjaPortableVersion-win.zip"
    if (-not (Test-Path $zip)) {
        Get-RemoteFile "https://github.com/ninja-build/ninja/releases/download/v$NinjaPortableVersion/ninja-win.zip" $zip
    }
    Expand-Zip $zip (Join-Path $ToolsDir 'ninja')
    return $portable
}

function Resolve-SevenZip {
    foreach ($c in @("$env:ProgramFiles\7-Zip\7z.exe", "${env:ProgramFiles(x86)}\7-Zip\7z.exe")) {
        if (Test-Path $c) { return $c }
    }
    $sys = Get-Command 7z.exe -ErrorAction SilentlyContinue
    if ($sys) { return $sys.Source }
    $portable = Join-Path $ToolsDir '7zr.exe'
    if (-not (Test-Path $portable)) {
        Write-Info '7-Zip no encontrado; descargando 7zr.exe (oficial, solo .7z)...'
        Get-RemoteFile 'https://www.7-zip.org/a/7zr.exe' $portable
    }
    return $portable
}

function Initialize-Tools {
    Write-Step 'Herramientas de build'
    $cm = Resolve-CMake
    $script:CMake = $cm.Path
    Write-Info "CMake $($cm.Version): $($script:CMake)"
    $script:Ninja = Resolve-Ninja
    Write-Info "Ninja $(Get-ToolVersion $script:Ninja): $($script:Ninja)"
    $env:PATH = (Split-Path $script:Ninja) + ';' + (Split-Path $script:CMake) + ';' + $env:PATH
    $script:SevenZip = $null   # se resuelve solo si hay que extraer dependencias
}

# ---------------------------------------------------------------------------
# 3. Dependencias (deps\)
# ---------------------------------------------------------------------------
function Test-DepsValid {
    return (Test-Path (Join-Path $DepsDir 'lib\cmake\Qt6\Qt6Config.cmake')) -and
           (Test-Path (Join-Path $DepsDir 'bin\SDL3.dll'))
}

function Get-DepsReleaseInfo {
    try {
        $rel = Invoke-RestMethod -UseBasicParsing -Headers @{ 'User-Agent' = 'pcsx2-build-bootstrap' } `
            -Uri "https://api.github.com/repos/$DepsRepo/releases/tags/$DepsTag"
        $asset = $rel.assets | Where-Object { $_.name -eq $DepsAsset } | Select-Object -First 1
        if (-not $asset) { throw "La release no contiene $DepsAsset" }
        $sha = ''
        if ($asset.PSObject.Properties['digest'] -and $asset.digest -match '^sha256:([0-9a-fA-F]{64})$') { $sha = $Matches[1] }
        return @{ Url = $asset.browser_download_url; Sha256 = $sha; Updated = $asset.updated_at; Size = $asset.size }
    } catch {
        Write-Warn "No se pudo consultar la API de GitHub ($($_.Exception.Message)); se descargara sin verificar SHA256."
        return @{ Url = "https://github.com/$DepsRepo/releases/download/$DepsTag/$DepsAsset"; Sha256 = ''; Updated = ''; Size = 0 }
    }
}

function Install-PrebuiltDeps {
    $info = Get-DepsReleaseInfo
    if ($info.Updated) { Write-Info ("Paquete publicado {0} ({1:N0} MB)" -f $info.Updated, ($info.Size / 1MB)) }
    $archive = Join-Path $Downloads $DepsAsset
    $stamp = Join-Path $Downloads "$DepsAsset.stamp"
    $cached = (Test-Path $archive) -and (Test-Path $stamp) -and $info.Updated -and
              ((Get-Content $stamp -Raw).Trim() -eq $info.Updated)
    if (-not $cached) {
        Get-RemoteFile $info.Url $archive $info.Sha256
        if ($info.Updated) { Set-Content -Path $stamp -Value $info.Updated -Encoding ASCII }
    } else {
        Write-Info 'Usando el paquete ya descargado en .local\downloads.'
    }

    if (-not $script:SevenZip) { $script:SevenZip = Resolve-SevenZip }
    $extract = Join-Path $TmpDir 'deps-extract'
    if (Test-Path $extract) { Remove-Item -Recurse -Force $extract }
    Write-Info 'Extrayendo...'
    Invoke-Native $script:SevenZip @('x', '-y', '-bso0', '-bsp0', "-o$extract", $archive)

    # El paquete puede traer una carpeta raiz; buscamos donde esta lib\cmake\Qt6.
    $qtCfg = Get-ChildItem -Path $extract -Recurse -Filter 'Qt6Config.cmake' -ErrorAction SilentlyContinue |
        Where-Object { $_.FullName -match '\\lib\\cmake\\Qt6\\Qt6Config\.cmake$' } | Select-Object -First 1
    if (-not $qtCfg) { Fail 'El paquete de dependencias no tiene la estructura esperada (lib\cmake\Qt6).' }
    $depsRoot = $qtCfg.Directory.Parent.Parent.Parent.FullName

    if (Test-Path $DepsDir) { Remove-Item -Recurse -Force $DepsDir }
    Move-Item $depsRoot $DepsDir
    if (Test-Path $extract) { Remove-Item -Recurse -Force $extract }

    @{ source = 'prebuilt'; url = $info.Url; published = $info.Updated; sha256 = $info.Sha256;
       installed = (Get-Date).ToString('s') } | ConvertTo-Json | Set-Content -Path $DepsMarker -Encoding ASCII
}

function Initialize-Deps {
    Write-Step 'Dependencias (deps\)'
    if ($DepsFromSource) {
        Write-Info 'Compilando dependencias desde codigo (tools\scripts\windows\build-dependencies.bat). Esto tarda mucho.'
        if (-not (Test-Path "$env:ProgramFiles\7-Zip\7z.exe")) { Fail 'build-dependencies.bat necesita 7-Zip instalado en Program Files.' }
        if (-not (Test-Path "$env:ProgramFiles\Git\usr\bin\patch.exe")) { Fail 'build-dependencies.bat necesita Git for Windows (patch.exe).' }
        $env:DEBUG = '0'
        Invoke-Native 'cmd.exe' @('/d', '/c', (Join-Path $Root 'tools\scripts\windows\build-dependencies.bat'))
        @{ source = 'source'; installed = (Get-Date).ToString('s') } | ConvertTo-Json | Set-Content -Path $DepsMarker -Encoding ASCII
    } elseif ($UpdateDeps -or -not (Test-DepsValid)) {
        Install-PrebuiltDeps
    } else {
        $desc = 'existentes'
        if (Test-Path $DepsMarker) {
            $m = Get-Content $DepsMarker -Raw | ConvertFrom-Json
            $desc = "$($m.source), publicadas $($m.published), instaladas $($m.installed)"
        }
        Write-Info "Usando deps\ $desc. (-UpdateDeps para actualizar)"
    }
    if (-not (Test-DepsValid)) { Fail 'deps\ esta incompleto tras la instalacion.' }
}

function Initialize-XeSS {
    Write-Step "Intel XeSS SDK $XeSSVersion (XeFG + XeLL)"
    if (Test-Path (Join-Path $XeSSDir '.ok')) { Write-Info "Usando $XeSSDir"; return }
    $zip = Join-Path $Downloads "XeSS_SDK_$XeSSVersion.zip"
    if (-not (Test-Path $zip)) { Get-RemoteFile $XeSSUrl $zip $XeSSSha256 }
    Write-Info 'Extrayendo...'
    Expand-Zip $zip $XeSSDir
    Set-Content -Path (Join-Path $XeSSDir '.ok') -Value $XeSSVersion -Encoding ASCII
}

function Initialize-Patches {
    if ($SkipPatches) { return }
    $dest = Join-Path $BinDir 'resources\patches.zip'
    if (Test-Path $dest) { return }
    Write-Step 'Patches de juegos (bin\resources\patches.zip)'
    try { Get-RemoteFile $PatchesUrl $dest } catch { Write-Warn "No se pudo descargar patches.zip: $($_.Exception.Message)" }
}

# ---------------------------------------------------------------------------
# 4. Configurar / compilar / instalar
# ---------------------------------------------------------------------------
function Invoke-Configure {
    $cfgArgs = @(
        '-S', $Root, '-B', $BuildDir, '-G', 'Ninja',
        "-DCMAKE_MAKE_PROGRAM=$($script:Ninja)",
        "-DCMAKE_BUILD_TYPE=$Config",
        "-DCMAKE_PREFIX_PATH=$DepsDir",
        '-DCMAKE_C_COMPILER=cl', '-DCMAKE_CXX_COMPILER=cl',
        '-DQT_BUILD=ON',
        '-DDISABLE_ADVANCE_SIMD=ON'
    )
    if ($Lto) { $cfgArgs += '-DCMAKE_INTERPROCEDURAL_OPTIMIZATION=ON' } else { $cfgArgs += '-DCMAKE_INTERPROCEDURAL_OPTIMIZATION=OFF' }
    $cfgArgs += $CMakeArgs

    # Solo reconfiguramos si cambian los argumentos (o se pide); si no, Ninja ya
    # re-ejecuta CMake por su cuenta cuando cambia algun CMakeLists.
    $sig = ($cfgArgs + @($script:CMake, $env:VCToolsVersion)) -join '|'
    $sigFile = Join-Path $BuildDir '.bootstrap-configure'

    # Si se actualizo Visual Studio, la cache apunta a un cl.exe que ya no existe: se regenera.
    $cache = Join-Path $BuildDir 'CMakeCache.txt'
    if (Test-Path $cache) {
        $line = Select-String -Path $cache -Pattern '^CMAKE_CXX_COMPILER:\w+=(.+)$' | Select-Object -First 1
        if ($line -and -not (Test-Path $line.Matches[0].Groups[1].Value.Trim())) {
            Write-Warn 'El compilador de la cache de CMake ya no existe (Visual Studio actualizado). Regenerando cache.'
            Remove-Item -Force $cache
            Remove-Item -Recurse -Force (Join-Path $BuildDir 'CMakeFiles') -ErrorAction SilentlyContinue
        }
    }
    $needed = $Reconfigure -or -not (Test-Path (Join-Path $BuildDir 'build.ninja')) -or
              -not (Test-Path $sigFile) -or ((Get-Content $sigFile -Raw).Trim() -ne $sig)
    Write-Step "Configurar CMake ($Config)"
    if (-not $needed) { Write-Info 'Configuracion al dia.'; return }
    Invoke-Native $script:CMake $cfgArgs
    Set-Content -Path $sigFile -Value $sig -Encoding UTF8
}

function Invoke-Build {
    Write-Step "Compilar ($Config)"
    Invoke-Native $script:CMake @('--build', $BuildDir)
    if ($Tests) {
        Write-Step 'Tests unitarios'
        $env:PATH = "$BinDir;" + $env:PATH
        Invoke-Native $script:CMake @('--build', $BuildDir, '--target', 'unittests')
    }
    if (-not $NoInstall) {
        Write-Step 'Instalar en bin\'
        Invoke-Native $script:CMake @('--install', $BuildDir)
    }
}

# ---------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------
Write-Host "PCSX2 bootstrap  |  repo: $Root  |  config: $Config" -ForegroundColor Green
if ($Root -match '[()]') { Fail 'La ruta del repo no puede contener parentesis (limitacion del build de PCSX2).' }

Import-VsEnvironment
Initialize-Tools
Initialize-Deps
Initialize-XeSS
Initialize-Patches

if ($SetupOnly) {
    Write-Step 'Entorno listo (-SetupOnly).'
    Exit-Script 0
}

if ($Clean -and (Test-Path $BuildDir)) {
    Write-Step "Limpiando $BuildDir"
    Remove-Item -Recurse -Force $BuildDir
}

Invoke-Configure
Invoke-Build

$exe = Get-ChildItem -Path $BinDir -Filter 'pcsx2-qt*.exe' -ErrorAction SilentlyContinue |
    Sort-Object LastWriteTime -Descending | Select-Object -First 1
$elapsed = $script:StepTimer.Elapsed
Write-Host ''
Write-Host ("OK en {0:mm\:ss}." -f $elapsed) -ForegroundColor Green
if ($exe -and -not $NoInstall) { Write-Host "Ejecutable: $($exe.FullName)" -ForegroundColor Green }

if ($Run) {
    if (-not $exe) { Fail 'No se encontro pcsx2-qt*.exe en bin\.' }
    Start-Process -FilePath $exe.FullName -WorkingDirectory $BinDir
}
Exit-Script 0
