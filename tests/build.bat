@echo off
rem Builds every t_*.c with MSVC x64. If cl.exe is already on PATH (CI, or a Developer prompt) it is used as is;
rem otherwise vcvars64.bat is loaded. Override VCVARS if your Build Tools live elsewhere.
rem Old executables are deleted first, so a failed build can never leave a stale test to run.
if not exist out mkdir out
del /q out\t_*.exe 2>nul

where cl >nul 2>&1 && goto have_cl
if "%VCVARS%"=="" set "VCVARS=C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
call "%VCVARS%" >nul 2>&1
where cl >nul 2>&1 || (echo BUILD FAILED: cl.exe not found, set VCVARS & exit /b 1)
:have_cl

set FAILED=0
for %%f in (t_*.c) do (
  cl /nologo /O1 /W3 /wd4996 /I.. /Fo:out\ /Fe:out\%%~nf.exe %%f > out\%%~nf.build.txt 2>&1
  if errorlevel 1 (echo BUILD FAILED: %%f & set FAILED=1) else (echo built %%~nf)
)
exit /b %FAILED%
