@echo off
rem Build tests + benchmark with MSVC. Run from a "x64 Native Tools" prompt,
rem or let this script locate vcvarsall itself.
setlocal
where cl >nul 2>&1
if errorlevel 1 (
    rem -vcvars_ver pins a toolset whose headers are fully installed
    call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvarsall.bat" x64 -vcvars_ver=14.44.35207 >nul 2>&1
)
if not exist bin mkdir bin
cl /nologo /std:c++20 /O2 /EHsc /W4 /Iinclude tests\order_book_tests.cpp /Fe:bin\tests.exe /Fo:bin\ || exit /b 1
cl /nologo /std:c++20 /O2 /EHsc /W4 /Iinclude bench\benchmark.cpp /Fe:bin\benchmark.exe /Fo:bin\ || exit /b 1
echo build ok: bin\tests.exe, bin\benchmark.exe
