@echo off
setlocal

if "%VCPKG_ROOT%"=="" (
  echo ERROR: Set VCPKG_ROOT to your vcpkg folder first.
  exit /b 1
)

where cmake >nul 2>nul || (echo ERROR: CMake 3.21+ was not found. & exit /b 1)
where git >nul 2>nul || (echo ERROR: Git was not found. & exit /b 1)

if not exist "external\CommonLibF4RD\CommonLibF4\CMakeLists.txt" (
  if exist ".git" (
    git submodule update --init --recursive
    if errorlevel 1 exit /b 1
  ) else (
    if not exist "external" mkdir external
    git clone --recursive https://github.com/Zzyxz/CommonLibF4RD.git external\CommonLibF4RD
    if errorlevel 1 exit /b 1
  )
)

cmake --preset vs2022-windows-vcpkg
if errorlevel 1 exit /b 1

cmake --build --preset vs2022-release
if errorlevel 1 exit /b 1

echo.
echo Build complete: build\output\REW_UniversalWeaponSkinRandomizer.dll
endlocal
