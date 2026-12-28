@echo off
rem Build the launcher (loader\). Tree: C:\IRIS SOURCE\build-launcher.
set "REX_DIR=C:\IRIS DEPS\rexglue-sdk"
set "SRC_DIR=C:\IRIS SOURCE"
set "BUILD_DIR=%SRC_DIR%\build-launcher"
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul
set "PATH=C:\Program Files\CMake\bin;%PATH%"
cd /d "%SRC_DIR%\loader" || exit /b 1
if not exist "%BUILD_DIR%\build.ninja" (
  cmake -G Ninja -B "%BUILD_DIR%" -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=cl -DCMAKE_C_COMPILER=cl -DGTAV_SDK_THIRDPARTY="%REX_DIR%\thirdparty" || (echo CONFIGURE_FAILED & exit /b 4)
)
cmake --build "%BUILD_DIR%" || (echo BUILD_FAILED & exit /b 5)
echo LAUNCHER_DONE
