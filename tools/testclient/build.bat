@echo off
rem Builds test_client.exe against this repo's Debug x64 server build.
rem Build the server (Debug x64) first: it installs the vcpkg libs and generates proto\*.pb.cc.
rem Usage: build.bat        then: test_client.exe <pub port> <router port>  (run it with no arguments for all modes)
setlocal
for %%I in ("%~dp0..\..") do set SRV=%%~fI
set VI=%SRV%\FPS-Multiplayer-Sample-Server\vcpkg_installed\x64-windows\x64-windows
set GEN=%SRV%\FPS-Multiplayer-Sample-Server\x64\Debug\proto
if not exist "%GEN%\envelope.pb.cc" (echo Generated proto sources not found in %GEN%. Build the server Debug x64 first. & exit /b 1)
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0"
set PBCC=
for %%F in ("%GEN%\*.pb.cc") do call set PBCC=%%PBCC%% "%%~fF"
cl /nologo /std:c++14 /EHsc /MDd /Zi /W3 /wd4251 /wd4275 /D_DEBUG /I"%VI%\include" /I"%GEN%" /I"%SRV%\FPS-Multiplayer-Sample-Server" test_client.cpp "%SRV%\FPS-Multiplayer-Sample-Server\Config.cpp" "%SRV%\FPS-Multiplayer-Sample-Server\Map.cpp" "%SRV%\FPS-Multiplayer-Sample-Server\Collision.cpp" "%SRV%\FPS-Multiplayer-Sample-Server\Bullets.cpp" "%SRV%\FPS-Multiplayer-Sample-Server\Text.cpp" "%SRV%\FPS-Multiplayer-Sample-Server\AuthRules.cpp" "%SRV%\FPS-Multiplayer-Sample-Server\Password.cpp" "%SRV%\FPS-Multiplayer-Sample-Server\Scoring.cpp" %PBCC% /Fe:test_client.exe /link /LIBPATH:"%VI%\debug\lib" libzmq-mt-gd-4_3_5.lib libprotobufd.lib "%SRV%\FPS-Multiplayer-Sample-Server\mysql\libmysql.lib" || exit /b 1
copy /y "%VI%\debug\bin\libzmq-mt-gd-4_3_5.dll" . >nul
copy /y "%VI%\debug\bin\libprotobufd.dll" . >nul
rem S18 (A81): the match mode reads rankings rows from fps_test: the server's vendored libmysql (D21).
for %%D in (libmysql.dll libcrypto-3-x64.dll libssl-3-x64.dll) do copy /y "%SRV%\FPS-Multiplayer-Sample-Server\mysql\%%D" . >nul || exit /b 1
rem Keep copies of the sample configs here, like the server build does next to its exe.
rem config\server.cfg and config\game.cfg are the sources; these tracked copies are refreshed on every build
rem (a diff here means the two differ). A server started with --config limits.cfg reads game.cfg here (A74).
copy /y "%SRV%\config\server.cfg" . >nul || exit /b 1
copy /y "%SRV%\config\game.cfg" . >nul || exit /b 1
rem The map too: the parser checks read it, and a server started with --config limits.cfg (this folder) finds it here.
copy /y "%SRV%\config\arena.map" . >nul || exit /b 1
echo BUILD OK
