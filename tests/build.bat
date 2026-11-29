@echo off
rem Builds every t_*.c with MSVC x64. Override VCVARS if your Build Tools live elsewhere.
if "%VCVARS%"=="" set VCVARS=C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvars64.bat
call "%VCVARS%" >nul
if not exist out mkdir out
for %%f in (t_*.c) do (
  cl /nologo /O1 /W3 /wd4996 /Fo:out\ /Fe:out\%%~nf.exe %%f > out\%%~nf.build.txt 2>&1
  if errorlevel 1 (echo BUILD FAILED: %%f) else (echo built %%~nf)
)
