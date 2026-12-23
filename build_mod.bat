@echo off
rem Builds the packaged mod (FH2VR.exe + bin\FH2VR.dll) into the folder given as argument (default tmp\mod).
rem Same sources as build.bat with FH2VR_MOD defined; no debug information, so no folder names of this PC end up in the files.
setlocal
set "ROOT=%~dp0"
set "ROOT=%ROOT:~0,-1%"
for /f "usebackq tokens=*" %%i in (`call "C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe" -latest -property installationPath`) do set "VSDIR=%%i"
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul 2>nul || ( echo vcvars64 failed & exit /b 1 )
set "TEMP=%ROOT%\tmp"
set "TMP=%ROOT%\tmp"
set "OUT=%~1"
if "%OUT%"=="" set "OUT=%ROOT%\tmp\mod"
if not exist "%OUT%\bin" mkdir "%OUT%\bin"
if not exist "%ROOT%\tmp\obj-mod" mkdir "%ROOT%\tmp\obj-mod"
cd /d "%ROOT%\src"
set "O=..\tmp\obj-mod"
set "MH=..\third_party\minhook"
cl /nologo /c /O2 /MT /W3 /GS /I"%MH%\include" /Fo"%O%\\" "%MH%\src\hook.c" "%MH%\src\buffer.c" "%MH%\src\trampoline.c" "%MH%\src\hde\hde64.c" slots.c || exit /b 1
fxc /nologo /T vs_5_0 /E VSMain /O3 /Vn g_vrcopyVS /Fh "%O%\vrcopy_vs.h" vrcopy.hlsl >nul || exit /b 1
fxc /nologo /T ps_5_0 /E PSMain /O3 /Vn g_vrcopyPS /Fh "%O%\vrcopy_ps.h" vrcopy.hlsl >nul || exit /b 1
fxc /nologo /T vs_5_0 /E VSMain /O3 /Vn g_vrcomposeVS /Fh "%O%\vrcompose_vs.h" vrcompose.hlsl >nul || exit /b 1
fxc /nologo /T ps_5_0 /E PSMain /O3 /Vn g_vrcomposePS /Fh "%O%\vrcompose_ps.h" vrcompose.hlsl >nul || exit /b 1
ml64 /nologo /c /Fo"%O%\gamestubs.obj" gamestubs.asm || exit /b 1
cl /nologo /c /O2 /MT /W4 /wd4127 /EHa /std:c++17 /permissive- /GS /DFH2VR_MOD /I"%MH%\include" /I"%O%" /Fo"%O%\\" ^
   core.cpp hooks_d3d12.cpp hooks_dxgi_dinput.cpp capture.cpp camtools.cpp watch.cpp gamecode.cpp vrxr.cpp vrcopy.cpp vrcompose.cpp vrstereo.cpp vrdepth.cpp vrdepthdump.cpp hands.cpp hands_xr.cpp hands_input.cpp hands_draw.cpp || exit /b 1
rc /nologo /fo "%O%\dll.res" fh2vr.rc || exit /b 1
rc /nologo /dEXE /fo "%O%\exe.res" fh2vr.rc || exit /b 1
cd /d "%ROOT%\tmp\obj-mod"
link /nologo /DLL /OPT:REF /OPT:NOICF /OUT:"%OUT%\bin\FH2VR.dll" core.obj hooks_d3d12.obj hooks_dxgi_dinput.obj capture.obj camtools.obj watch.obj gamecode.obj vrxr.obj vrcopy.obj vrcompose.obj vrstereo.obj vrdepth.obj vrdepthdump.obj ^
   hands.obj hands_xr.obj hands_input.obj hands_draw.obj gamestubs.obj slots.obj hook.obj buffer.obj trampoline.obj hde64.obj dll.res kernel32.lib user32.lib advapi32.lib dxguid.lib runtimeobject.lib || exit /b 1
cl /nologo /O2 /MT /W4 /EHsc /std:c++17 /permissive- /Fo"fh2vr.obj" "..\..\src\fh2vr.cpp" exe.res /Fe"%OUT%\FH2VR.exe" ^
   /link /MANIFEST:NO /SUBSYSTEM:WINDOWS /INCREMENTAL:NO user32.lib gdi32.lib advapi32.lib shell32.lib ole32.lib version.lib || exit /b 1
echo === mod build OK
endlocal
