@echo off
setlocal

set VCDIR=C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Tools\MSVC\14.44.35207
set OUTDIR=%~dp0atl_pkg\atlmfc\lib\x86

if not exist "%OUTDIR%" mkdir "%OUTDIR%"

echo int _atl_stub_dummy = 0; > "%~dp0atl_pkg\atl_stub.c"

"%VCDIR%\bin\Hostx64\x86\cl.exe" /c /nologo /Fo"%~dp0atl_pkg\atl_stub.obj" "%~dp0atl_pkg\atl_stub.c"
"%VCDIR%\bin\Hostx64\x86\lib.exe" /nologo /OUT:"%OUTDIR%\atls.lib" /MACHINE:X86 "%~dp0atl_pkg\atl_stub.obj"

if exist "%OUTDIR%\atls.lib" (
    echo Created atls.lib stub successfully.
) else (
    echo FAILED to create atls.lib
)
