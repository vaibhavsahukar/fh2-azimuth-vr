@echo off
rem Builds and runs the unit tests (no game, no headset). Output goes to tmp\.
setlocal
set "ROOT=%~dp0"
set "ROOT=%ROOT:~0,-1%"
for /f "usebackq tokens=*" %%i in (`call "C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe" -latest -property installationPath`) do set "VSDIR=%%i"
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul 2>nul || ( echo vcvars64 failed & exit /b 1 )
set "OUT=%ROOT%\tmp\hands"
set "TEMP=%OUT%\temp"
set "TMP=%OUT%\temp"
if not exist "%OUT%\obj" mkdir "%OUT%\obj"
if not exist "%TEMP%" mkdir "%TEMP%"
set "MH=%ROOT%\third_party\minhook"
cl /nologo /c /O2 /MT /W3 /I"%MH%\include" /Fo"%OUT%\obj\\" "%MH%\src\hook.c" "%MH%\src\buffer.c" "%MH%\src\trampoline.c" "%MH%\src\hde\hde64.c" || exit /b 1
rem same switches as vrhook.dll
cl /nologo /c /O2 /MT /W4 /wd4201 /EHa /std:c++17 /permissive- /GS /Zi /Fd"%OUT%\obj\hands.pdb" /I"%MH%\include" /Fo"%OUT%\obj\\" ^
   "%ROOT%\src\hands_input.cpp" "%ROOT%\src\hands_xr.cpp" "%ROOT%\src\hands.cpp" "%ROOT%\src\hands_draw.cpp" "%ROOT%\src\handstest.cpp" || exit /b 1
link /nologo /DEBUG /INCREMENTAL:NO /OPT:REF /OPT:NOICF /OUT:"%OUT%\handstest.exe" /PDB:"%OUT%\handstest.pdb" "%OUT%\obj\hands_input.obj" "%OUT%\obj\hands_xr.obj" "%OUT%\obj\hands.obj" "%OUT%\obj\hands_draw.obj" "%OUT%\obj\handstest.obj" ^
   "%OUT%\obj\hook.obj" "%OUT%\obj\buffer.obj" "%OUT%\obj\trampoline.obj" "%OUT%\obj\hde64.obj" kernel32.lib user32.lib advapi32.lib runtimeobject.lib || exit /b 1
"%OUT%\handstest.exe" "%OUT%" || exit /b 1
set "OBJ=%ROOT%\tmp\test"
if not exist "%OBJ%" mkdir "%OBJ%"
cd /d "%OBJ%"
fxc /nologo /T vs_5_0 /E VSMain /O3 /Vn g_vrcopyVS /Fh vrcopy_vs.h "%ROOT%\src\vrcopy.hlsl" >nul || exit /b 1
fxc /nologo /T ps_5_0 /E PSMain /O3 /Vn g_vrcopyPS /Fh vrcopy_ps.h "%ROOT%\src\vrcopy.hlsl" >nul || exit /b 1
fxc /nologo /T vs_5_0 /E VSMain /O3 /Vn g_vrcomposeVS /Fh vrcompose_vs.h "%ROOT%\src\vrcompose.hlsl" >nul || exit /b 1
fxc /nologo /T ps_5_0 /E PSMain /O3 /Vn g_vrcomposePS /Fh vrcompose_ps.h "%ROOT%\src\vrcompose.hlsl" >nul || exit /b 1
cl /nologo /O2 /MT /W4 /EHsc /std:c++17 /permissive- /I"%OBJ%" "%ROOT%\src\vrselftest.cpp" "%ROOT%\src\vrcopy.cpp" "%ROOT%\src\vrcompose.cpp" "%ROOT%\src\vrdepth.cpp" /Fevrselftest.exe /link d3d12.lib dxgi.lib advapi32.lib || exit /b 1
.\vrselftest.exe || exit /b 1
if /i "%~1"=="wgi" ( "%OUT%\handstest.exe" --wgi || exit /b 1 )
endlocal
