@echo off
setlocal EnableDelayedExpansion
set "ROOT=%~dp0"
cd /d "%ROOT%"

rem Same project-name resolution as build.cmd -- see there / CMakeLists.txt for why, including
rem why this needs delayed expansion (!VAR!) rather than %VAR% inside the block below.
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
rem Must match build.cmd's CMAKE_DIR -- that's where the actual CMake/MSBuild working
rem tree lives, kept out of %BUILD_DIR% (see CMakeLists.txt / build.cmd for why).
set "CMAKE_DIR=.cforms-build\%PROJECT_NAME%_cmake"

echo Stopping running instance (if any)...
powershell -NoProfile -Command "Get-Process '%PROJECT_NAME%' -ErrorAction SilentlyContinue | Stop-Process -Force"

echo Building %PROJECT_NAME% (Release, incremental)...
cmake --build "%CMAKE_DIR%" --config Release --target %PROJECT_NAME%
if errorlevel 1 exit /b %errorlevel%

echo.
echo Quick build complete: %BUILD_DIR%\%PROJECT_NAME%.exe
