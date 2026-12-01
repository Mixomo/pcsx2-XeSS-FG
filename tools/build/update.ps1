<#
.SYNOPSIS
    Trae los cambios nuevos de PCSX2 oficial a la rama del fork sin perder los propios, y opcionalmente compila.

.DESCRIPTION
    Uso (desde la raiz del repo):
      update.bat                     # fusiona upstream/master en la rama actual
      update.bat -DryRun             # solo muestra que entraria y que archivos podrian chocar
      update.bat -Build              # fusiona y compila (build.bat -Reconfigure)
      update.bat -Build -UpdateDeps  # idem, volviendo a descargar las dependencias
      update.bat -Stash              # guarda los cambios sin commit, fusiona y los repone
      update.bat -Commit             # hace commit de los cambios sin commit antes de fusionar

    Pasos:
      1. Agrega el remoto 'upstream' (PCSX2 oficial, solo lectura) si falta y descarga su rama master.
      2. Crea una rama de respaldo backup/<rama>-<fecha> en el estado actual.
      3. Fusiona (merge, no rebase) upstream/master: el historial y los cambios del fork se mantienen.
         Los workflows de GitHub que el fork borro y upstream modifico se vuelven a borrar solos.
      4. Si queda algun conflicto, lo lista y explica como resolverlo o deshacerlo. No compila.
      5. Con -Build llama a tools\build\build.ps1 -Reconfigure (CMake puede haber cambiado).

    Nunca hace push ni toca GitHub: solo lee de upstream.
    Needs proper testing: conflictos en las traducciones (.ts) y en archivos que el fork cambio mucho
    (GSState.cpp, GSDevice12.cpp, Config.h) hay que resolverlos a mano.
#>
param(
    [switch]$DryRun,
    [switch]$Build,
    [switch]$UpdateDeps,
    [switch]$Stash,
    [switch]$Commit,
    [string]$Config = 'Release',
    [string]$UpstreamUrl = 'https://github.com/PCSX2/pcsx2.git',
    [string]$UpstreamBranch = 'master',
    [switch]$Help
)

$ErrorActionPreference = 'Stop'
$Root = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path

function Write-Step([string]$msg) { Write-Host ''; Write-Host "==> $msg" -ForegroundColor Cyan }
function Write-Info([string]$msg) { Write-Host "    $msg" }
function Write-Warn([string]$msg) { Write-Host "    AVISO: $msg" -ForegroundColor Yellow }
function Fail([string]$msg) { Write-Host ''; Write-Host "ERROR: $msg" -ForegroundColor Red; exit 1 }

# git con salida capturada; falla si el codigo de salida no es 0 (salvo -AllowFail).
function RunGit {
    param([Parameter(ValueFromRemainingArguments = $true)][string[]]$GitArgs)
    $ErrorActionPreference = 'Continue'  # PowerShell 5 convierte el stderr de git en errores
    $out = @(& git -C $Root @GitArgs 2>&1 | ForEach-Object { "$_" })
    if ($LASTEXITCODE -ne 0) { Fail ("git $($GitArgs -join ' ') fallo:`n" + ($out -join "`n")) }
    return $out
}
function GitTry {
    param([Parameter(ValueFromRemainingArguments = $true)][string[]]$GitArgs)
    $ErrorActionPreference = 'Continue'  # PowerShell 5 convierte el stderr de git en errores
    $out = @(& git -C $Root @GitArgs 2>&1 | ForEach-Object { "$_" })
    return @{ Code = $LASTEXITCODE; Out = $out }
}

if ($Help) { Get-Help $PSCommandPath -Detailed; exit 0 }
if ($Stash -and $Commit) { Fail 'Usa -Stash o -Commit, no los dos.' }
if (-not (Get-Command git -ErrorAction SilentlyContinue)) { Fail 'No se encontro git. Instala Git for Windows.' }

Write-Step 'Estado del repositorio'
$branch = (RunGit rev-parse --abbrev-ref HEAD | Select-Object -First 1).Trim()
if ($branch -eq 'HEAD') { Fail 'HEAD esta desacoplado: cambia a la rama del fork (git switch fg-exp).' }
if ($branch -eq $UpstreamBranch) { Fail "Estas en '$branch'. Cambia a la rama del fork (git switch fg-exp) antes de actualizar." }
Write-Info "Rama: $branch"
if ((GitTry rev-parse -q --verify MERGE_HEAD).Code -eq 0) {
    Fail 'Hay una fusion a medio hacer. Terminala (git commit) o deshazla (git merge --abort).'
}

$dirty = @(RunGit status --porcelain)
if ($dirty.Count -gt 0) {
    Write-Info "$($dirty.Count) archivos con cambios sin commit."
    if (-not $DryRun -and -not $Stash -and -not $Commit) {
        Write-Host ''
        Write-Host '    La fusion necesita el arbol limpio. Elige:' -ForegroundColor Yellow
        Write-Host '      C = hacer commit de todo ahora (recomendado: queda en el historial de la rama)'
        Write-Host '      S = guardarlos aparte (stash), fusionar y reponerlos'
        Write-Host '      otra tecla = cancelar'
        $answer = Read-Host '    Opcion'
        switch -Regex ($answer) {
            '^[cC]' { $Commit = $true }
            '^[sS]' { $Stash = $true }
            default { Write-Info 'Cancelado, no se cambio nada.'; exit 0 }
        }
    }
}

Write-Step "Descargando upstream ($UpstreamBranch)"
$remotes = @(RunGit remote)
if ($remotes -notcontains 'upstream') {
    RunGit remote add upstream $UpstreamUrl | Out-Null
    Write-Info "Remoto 'upstream' agregado."
}
# Solo lectura: el fork nunca empuja a upstream.
RunGit remote set-url --push upstream DISABLED | Out-Null
$fetch = GitTry fetch --no-tags upstream $UpstreamBranch
if ($fetch.Code -ne 0) { Fail ("No se pudo descargar upstream:`n" + ($fetch.Out -join "`n")) }
$target = "upstream/$UpstreamBranch"

$behind = [int]((RunGit rev-list --count "HEAD..$target") | Select-Object -First 1)
$ahead = [int]((RunGit rev-list --count "$target..HEAD") | Select-Object -First 1)
Write-Info "Commits nuevos en upstream: $behind. Commits propios de la rama: $ahead."
if ($behind -eq 0) {
    Write-Info 'Ya esta al dia con upstream.'
    if ($Build -and -not $DryRun) { & (Join-Path $PSScriptRoot 'build.ps1') -Config $Config; exit $LASTEXITCODE }
    exit 0
}
RunGit log --oneline --no-decorate -n 15 "HEAD..$target" | ForEach-Object { Write-Info "  $_" }
if ($behind -gt 15) { Write-Info "  ... y $($behind - 15) mas" }

if ($DryRun) {
    Write-Step 'Simulacion (no se cambia nada)'
    # merge-tree hace la fusion en memoria; incluye los cambios con commit, no los pendientes.
    $sim = GitTry merge-tree --write-tree --name-only --no-messages HEAD $target
    if ($sim.Code -eq 0) {
        Write-Info 'La fusion entraria sin conflictos (contando solo lo que tiene commit).'
    } else {
        $files = @($sim.Out | Select-Object -Skip 1 | Where-Object { $_ })
        $auto = @($files | Where-Object { $_ -like '.github/workflows/*' })
        $manual = @($files | Where-Object { $_ -notlike '.github/workflows/*' })
        if ($auto.Count) { Write-Info "$($auto.Count) conflictos en workflows borrados: se resuelven solos." }
        if ($manual.Count) {
            Write-Warn "$($manual.Count) archivos chocarian y habria que resolverlos a mano:"
            $manual | ForEach-Object { Write-Info "  $_" }
        }
    }
    if ($dirty.Count -gt 0) {
        # Los cambios sin commit no entran en merge-tree: avisa de los archivos que tocan los dos lados.
        $theirs = @(RunGit diff --name-only "HEAD...$target")
        $mine = @(RunGit diff --name-only HEAD) + @(RunGit ls-files --others --exclude-standard)
        $both = @($theirs | Where-Object { $mine -contains $_ })
        if ($both.Count) {
            Write-Warn "Archivos con cambios sin commit que upstream tambien cambio ($($both.Count)); pueden chocar:"
            $both | ForEach-Object { Write-Info "  $_" }
        } else {
            Write-Info 'Ningun archivo con cambios sin commit fue cambiado en upstream.'
        }
    }
    exit 0
}

$stashed = $false
if ($dirty.Count -gt 0) {
    if ($Commit) {
        Write-Step 'Commit de los cambios pendientes'
        RunGit add -A | Out-Null
        RunGit commit -q -m "fg-exp: cambios locales antes de actualizar con upstream" | Out-Null
        Write-Info 'Hecho.'
    } elseif ($Stash) {
        Write-Step 'Guardando los cambios pendientes (stash)'
        RunGit stash push -u -m "update.ps1 $(Get-Date -Format s)" | Out-Null
        $stashed = $true
    }
}

$backup = "backup/$branch-$(Get-Date -Format 'yyyyMMdd-HHmmss')"
RunGit branch $backup | Out-Null
Write-Step "Respaldo: rama $backup"
Write-Info "Para volver atras: git reset --hard $backup"

Write-Step "Fusionando $target en $branch"
$merge = GitTry merge --no-edit -m "Merge $target into $branch" $target
if ($merge.Code -ne 0) {
    # El fork borro los workflows de GitHub; si upstream los cambio, se vuelven a borrar.
    $conflicts = @(RunGit diff --name-only --diff-filter=U)
    foreach ($f in $conflicts | Where-Object { $_ -like '.github/workflows/*' }) {
        RunGit rm -q --ignore-unmatch -- $f | Out-Null
        Write-Info "Workflow borrado otra vez: $f"
    }
    $left = @(RunGit diff --name-only --diff-filter=U)
    if ($left.Count -eq 0) {
        RunGit commit -q --no-edit | Out-Null
        Write-Info 'Conflictos resueltos solos.'
    } else {
        Write-Warn "Quedan $($left.Count) archivos en conflicto:"
        $left | ForEach-Object { Write-Info "  $_" }
        Write-Host ''
        Write-Info 'Opciones:'
        Write-Info '  - Resolverlos (buscar <<<<<<< en cada archivo), luego: git add -A  y  git commit --no-edit'
        Write-Info '  - Deshacer la fusion: git merge --abort'
        if ($stashed) { Write-Info '  Tus cambios sin commit estan guardados: despues ejecuta git stash pop' }
        Write-Info 'Despues vuelve a ejecutar build.bat -Reconfigure.'
        exit 1
    }
}
Write-Info 'Fusion hecha.'

if ($stashed) {
    Write-Step 'Reponiendo los cambios pendientes'
    $pop = GitTry stash pop
    if ($pop.Code -ne 0) {
        Write-Warn 'Los cambios pendientes chocan con lo nuevo de upstream. Resuelve los conflictos;'
        Write-Warn 'la copia sigue guardada (git stash list) hasta que hagas git stash drop.'
        exit 1
    }
}

if ($Build) {
    Write-Step 'Compilando'
    $buildArgs = @{ Config = $Config; Reconfigure = $true }
    if ($UpdateDeps) { $buildArgs.UpdateDeps = $true }
    & (Join-Path $PSScriptRoot 'build.ps1') @buildArgs
    exit $LASTEXITCODE
}
Write-Host ''
Write-Info 'Listo. Para compilar: build.bat -Reconfigure  (con -UpdateDeps si upstream cambio las dependencias)'
exit 0
