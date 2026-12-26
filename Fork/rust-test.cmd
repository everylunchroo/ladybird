@echo off
rem Runs the Rust unit tests of one crate: Fork\rust-test.cmd libwebview_rust
rem
rem Upstream's Windows test targets do not link the C++ libraries that a crate's dependencies call into, so the test
rem binary fails with unresolved externals. link.exe takes extra inputs from the LINK variable.
rem These tests are not part of Fork\verify.ps1: ctest does not run them on Windows.
setlocal
if "%~1"=="" echo usage: rust-test.cmd ^<crate^> 1>&2 & exit /b 1
set "LIBRARIES=%~dp0..\Build\release\lib"
set "LINK=%LIBRARIES%\lagom-unicode.lib %LIBRARIES%\lagom-core.lib %LIBRARIES%\lagom-ipc.lib"
call "%~dp0env.cmd" ninja -C Build\release %~1-test
exit /b %ERRORLEVEL%
