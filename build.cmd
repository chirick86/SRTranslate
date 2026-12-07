@echo off
setlocal EnableDelayedExpansion
set "ROOT=%~dp0"
cd /d "%ROOT%"

rem Project name/output folder come either from an explicit -<name> argument -- needed once src\
rem holds more than one project's .cpp -- or, with
rem no argument, auto-detected from whichever single .cpp lives in src\ (the original behavior,
rem still fine for a repo with only one active project). Either way it's passed to CMake as
rem -DC_FORMS_PROJECT_NAME=, which is what lets CMake skip its own glob-based detection here.
rem Delayed expansion (!VAR! instead of %VAR%) is needed inside this if/else block specifically
rem because the whole parenthesized block is percent-substituted once, at parse time, before any
rem of the `set` statements inside it actually run -- without it, the exist-check below would see
rem PROJECT_NAME's value from *before* the "%~1" argument's leading "-" was stripped.
set "PROJECT_NAME=%~1"
if defined PROJECT_NAME (
    if not "!PROJECT_NAME:~0,1!"=="-" (
        echo Usage: %~nx0 [-project-name]
        echo   e.g. %~nx0 -MyTool    builds src\MyTool.cpp
        echo   with no argument, only works while src\ has exactly one .cpp
        exit /b 1
    )
    set "PROJECT_NAME=!PROJECT_NAME:~1!"
    if not exist "src\!PROJECT_NAME!.cpp" (
        echo src\!PROJECT_NAME!.cpp not found. Projects available in src\:
        powershell -NoProfile -Command "Get-ChildItem 'src\*.cpp' | ForEach-Object { '  -' + $_.BaseName }"
        exit /b 1
    )
) else (
    for /f "usebackq delims=" %%N in (`powershell -NoProfile -Command "$f=@(Get-ChildItem -Path 'src\*.cpp'); if ($f.Count -ne 1) { exit 1 }; $f[0].BaseName"`) do set "PROJECT_NAME=%%N"
    if not defined PROJECT_NAME (
        echo Couldn't auto-detect a single project .cpp in src\ -- pass -project-name explicitly,
        echo e.g. -MyTool. Projects available in src\:
        powershell -NoProfile -Command "Get-ChildItem 'src\*.cpp' | ForEach-Object { '  -' + $_.BaseName }"
        exit /b 1
    )
)
set "BUILD_DIR=builds\%PROJECT_NAME%"
rem The actual CMake/MSBuild working tree (.sln, .vcxproj, CMakeFiles\, x64\, *.dir\) is kept
rem out of %BUILD_DIR% entirely -- CMakeLists.txt pins CMAKE_RUNTIME_OUTPUT_DIRECTORY_RELEASE to
rem %BUILD_DIR% directly (no Release\ subfolder) independently of where -B points, so %BUILD_DIR%\
rem ends up containing only the portable output (exe + resources\), flat. .cforms-build\ already
rem holds other build-time-only scratch (the Python venv, PyInstaller specs), so the CMake tree
rem lives alongside it there. Every project's portable output lands under one builds\ folder
rem instead of cluttering the repo root.
set "CMAKE_DIR=.cforms-build\%PROJECT_NAME%_cmake"
rem Every scanned script and tool list lives under this project's own subfolder of src\,
rem dot-prefixed to keep it out of the src\*.cpp glob CMakeLists.txt uses -- see the project .cpp's
rem FindScriptsRoot(). This is what lets several independent projects' scripts coexist under
rem one src\ (src\.template\, src\.MyTool\, ...) instead of each needing a full repo copy.
set "PROJECT_SRC=%ROOT%src\.%PROJECT_NAME%"

if not defined VCPKG_ROOT set "VCPKG_ROOT=%USERPROFILE%\scoop\apps\vcpkg\current"

if not exist "%VCPKG_ROOT%\vcpkg.exe" (
    echo Vcpkg not found. Please install it or set VCPKG_ROOT.
    exit /b 1
)

set "TOOLCHAIN=%VCPKG_ROOT%\scripts\buildsystems\vcpkg.cmake"
set "TRIPLET=x64-windows-static"

rem Everything the app needs at runtime besides the exe itself and settings.ini lives under
rem one resources\ folder -- see FindScriptsRoot()/GetPortableResourcesRoot() in the project .cpp --
rem instead of bin\/modules\/py_scripts\/ps_scripts\/cmd_scripts\ sitting loose next to the exe.
set "RESOURCES_DIR=%BUILD_DIR%\resources"

echo Building "%PROJECT_NAME%" into %BUILD_DIR% ...

echo Installing/checking static wxWidgets...
"%VCPKG_ROOT%\vcpkg.exe" install wxwidgets:%TRIPLET%
if errorlevel 1 exit /b %errorlevel%

powershell -NoProfile -ExecutionPolicy Bypass -File "%ROOT%build-portable-tools.ps1" -SourceRoot "%PROJECT_SRC%\ps_scripts" -OutputRoot "%ROOT%%RESOURCES_DIR%" -BinsListPath "%PROJECT_SRC%\bins.txt"
if errorlevel 1 exit /b %errorlevel%

rem The Visual Studio generator defaults to VS 2022; set C_FORMS_GENERATOR to override it
rem (e.g. "Visual Studio 18 2026" -- the release workflow does this from vswhere).
if not defined C_FORMS_GENERATOR set "C_FORMS_GENERATOR=Visual Studio 17 2022"

cmake -S . -B "%CMAKE_DIR%" -G "%C_FORMS_GENERATOR%" -A x64 ^
    -DCMAKE_TOOLCHAIN_FILE="%TOOLCHAIN%" ^
    -DVCPKG_TARGET_TRIPLET=%TRIPLET% ^
    -DC_FORMS_STATIC=ON ^
    -DC_FORMS_PROJECT_NAME=%PROJECT_NAME%
if errorlevel 1 exit /b %errorlevel%

cmake --build "%CMAKE_DIR%" --config Release
if errorlevel 1 exit /b %errorlevel%

rem py_scripts\ is NOT robocopied -- unlike ps_scripts/cmd_scripts, its released form is
rem built entirely by build-python-apps.ps1 below (packaged exes + one shared _internal\),
rem never the raw .py source.
rem ps_scripts\/cmd_scripts\ are themselves optional -- a project that ships none of one kind
rem just has no folder for it in src\.<name>\, so skip robocopy entirely rather than letting
rem it fail on a nonexistent source (robocopy's "source directory doesn't exist" is a fatal
rem error, exit code 16, which the errorlevel 8 check below would otherwise treat as a hard
rem build failure).
rem %errorlevel% would expand at parse time for the whole parenthesized block (stale, from
rem before robocopy ran) rather than after it -- delayed expansion (!errorlevel!, already
rem enabled at the top of this script) is required here for that reason.
if exist "%PROJECT_SRC%\ps_scripts" (
    robocopy "%PROJECT_SRC%\ps_scripts" "%RESOURCES_DIR%\ps_scripts" /E >nul
    if errorlevel 8 exit /b !errorlevel!
) else (
    echo No ps_scripts folder for %PROJECT_NAME% -- skipping.
)

if exist "%PROJECT_SRC%\cmd_scripts" (
    robocopy "%PROJECT_SRC%\cmd_scripts" "%RESOURCES_DIR%\cmd_scripts" /E >nul
    if errorlevel 8 exit /b !errorlevel!
) else (
    echo No cmd_scripts folder for %PROJECT_NAME% -- skipping.
)

rem PYTHON_EXE picks the interpreter used to create the build venv (default: the "py" launcher).
if not defined PYTHON_EXE set "PYTHON_EXE=py"
powershell -NoProfile -ExecutionPolicy Bypass -File "%ROOT%build-python-apps.ps1" -PythonExe "%PYTHON_EXE%" -SourceRoot "%PROJECT_SRC%\py_scripts" -OutputRoot "%ROOT%%RESOURCES_DIR%"
if errorlevel 1 exit /b %errorlevel%

echo.
echo Portable build complete: %BUILD_DIR%\%PROJECT_NAME%.exe
