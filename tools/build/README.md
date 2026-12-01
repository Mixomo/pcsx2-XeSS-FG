# Build local (Windows x64)

Este fork se compila con `build.bat`, en la raíz del repo. Ya no usa GitHub Actions.

```bat
build.bat                 :: Release incremental (también con doble clic)
build.bat devel -Run      :: Devel y lanza pcsx2-qt al terminar
build.bat debug -Clean    :: Debug desde cero
build.bat -Tests          :: compila y ejecuta los tests unitarios
build.bat -UpdateDeps     :: vuelve a descargar las dependencias precompiladas
build.bat -SetupOnly      :: solo prepara el entorno
build.bat -Help           :: todas las opciones
```

Opciones extra para CMake: `build.bat -Reconfigure -CMakeArgs "-DENABLE_GSRUNNER=ON"`.

## Actualizar con PCSX2 oficial

`update.bat` trae los commits nuevos de `PCSX2/pcsx2` (`master`) a la rama actual con un *merge*, sin perder los cambios del fork:

```bat
update.bat -DryRun        :: qué entraría y qué archivos podrían chocar, sin cambiar nada
update.bat                :: fusiona (pregunta qué hacer con los cambios sin commit: commit o stash)
update.bat -Build         :: fusiona y compila con -Reconfigure (agrega -UpdateDeps si cambiaron las dependencias)
update.bat -Stash         :: guarda los cambios sin commit, fusiona y los repone
update.bat -Commit        :: hace commit de los cambios sin commit antes de fusionar
```

Antes de fusionar crea la rama `backup/<rama>-<fecha>`; para volver atrás: `git reset --hard backup/...`. El remoto `upstream` queda solo para lectura (push desactivado). Los workflows de GitHub que upstream modifique se vuelven a borrar solos. El resto de los conflictos (traducciones `.ts`, `GSState.cpp`, `GSDevice12.cpp`...) se resuelve a mano, o se deshace con `git merge --abort`.

## Qué hace `tools/build/build.ps1`

1. Busca Visual Studio 2022 17.10+ (o 2026) con MSVC x64 mediante `vswhere` y carga `vcvars64`.
2. Usa CMake ≥ 3.25, Ninja y 7-Zip del sistema. Si falta alguno, lo descarga portable a `.local/tools`.
3. Prepara `deps/`:
   - Por defecto descarga el paquete oficial `PCSX2/pcsx2-windows-dependencies` y verifica su SHA256 con la API de GitHub.
   - Con `-DepsFromSource` lo compila desde código con `tools/scripts/windows/build-dependencies.bat`. Tarda más de una hora y necesita 7-Zip y Git for Windows.
4. Descarga el Intel XeSS SDK 3.0.2 (XeFG, que usa XeLL internamente) a `.local/sdk/xess-3.0.2`, fijado por versión y SHA256. CMake lo detecta solo, define `ENABLE_XEFG` y copia `libxess_fg.dll` y `libxell.dll` a `bin/`.
5. Descarga `bin/resources/patches.zip` si falta. Se puede omitir con `-SkipPatches`.
6. Configura con CMake + Ninja en `build/<config>`. Solo vuelve a configurar si cambian los argumentos. Después compila y ejecuta `cmake --install`, que copia el exe, las DLLs y Qt a `bin/`.

Todo lo descargado se guarda en `.local/` y `deps/`, que están ignorados por git. Para empezar de cero, borra esas dos carpetas y `build/`.

## Estructura

- `build.bat`: punto de entrada.
- `tools/build/`: script de bootstrap y build.
- `tools/scripts/`: scripts que antes estaban en `.github/workflows/scripts`: dependencias de Windows, Linux y macOS, AppImage, Flatpak, etc.
