@echo off
rem Build the release exe (GTAV_GAME_DLL: no recompiled game code inside; it loads gtav_game.dll).
rem Tree: C:\IRIS SOURCE\build-dll. Usage: build_release_exe.cmd [jobs]
set JOBS=%1
if "%JOBS%"=="" set JOBS=4
set "REX_DIR=C:\IRIS DEPS\rexglue-sdk"
set "SRC_DIR=C:\IRIS SOURCE"
set "BUILD_DIR=%SRC_DIR%\build-dll"
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul
set "PATH=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Tools\Llvm\x64\bin;C:\Program Files\CMake\bin;%PATH%"
cd /d "%SRC_DIR%\gtav" || exit /b 1
echo [%date% %time%] configure
if not exist "%BUILD_DIR%\build.ninja" (
  cmake --preset win-amd64-relwithdebinfo -B "%BUILD_DIR%" -DGTAV_GAME_DLL=ON -DGTAV_D3D_PROBES=OFF -Drexglue_DIR="%REX_DIR%\out\install\win-amd64\lib\cmake\rexglue" -DREXSDK="%REX_DIR%\out\install\win-amd64" -DREX_SDK_SRC="%REX_DIR%\src" || (echo CONFIGURE_FAILED & exit /b 4)
)
echo [%date% %time%] build
cmake --build "%BUILD_DIR%" -j %JOBS% || (echo BUILD_FAILED & exit /b 5)
copy /y "%BUILD_DIR%\gtav.exe" "%BUILD_DIR%\gtav_fast.exe" >nul
copy /y "%BUILD_DIR%\gtav.pdb" "%BUILD_DIR%\gtav_fast.pdb" >nul
echo [%date% %time%] EXE_DONE
