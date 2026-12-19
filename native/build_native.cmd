@echo off
setlocal
if "%~1"=="" exit /b 2
if "%~2"=="" exit /b 2
call "%~1" >nul || exit /b 1

rem The Visual Studio generator cannot find this Build Tools instance when the VS
rem installer has not registered it. NMake Makefiles in a vcvars64 shell works.
if not exist "%~dp0build\CMakeCache.txt" (
  "%~2" -S "%~dp0." -B "%~dp0build" -G "NMake Makefiles" -DCMAKE_BUILD_TYPE=Release -DFSR4_PUBLIC=ON || exit /b 1
) else (
  findstr /C:"CMAKE_GENERATOR:INTERNAL=Visual Studio" "%~dp0build\CMakeCache.txt" >nul 2>&1 && rmdir /s /q "%~dp0build"
  if not exist "%~dp0build\CMakeCache.txt" "%~2" -S "%~dp0." -B "%~dp0build" -G "NMake Makefiles" -DCMAKE_BUILD_TYPE=Release -DFSR4_PUBLIC=ON || exit /b 1
)
"%~2" --build "%~dp0build" || exit /b 1
exit /b 0
