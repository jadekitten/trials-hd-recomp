@echo off
rem Phase 6 instruction tests: generate, recompile, build and run. No game files needed.
setlocal
set ROOT=%~dp0..\..
set T=%~dp0
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul
set PATH=C:\Program Files\LLVM\bin;%PATH%
python "%T%gen_tests.py" || exit /b 1
"%ROOT%\build\XenonRecomp\XenonRecomp\XenonRecomp.exe" --insn-tests "%T%build\insn_list.txt" "%T%build\insn_code.cpp"
clang-cl /nologo /O2 /EHsc /std:c++20 /clang:-march=x86-64-v3 -Wno-unused-label -Wno-unused-variable -Wno-unused-parameter ^
  /I "%ROOT%\XenonRecomp\XenonUtils" /I "%ROOT%\XenonRecomp\thirdparty\simde" /I "%T%build" ^
  "%T%runner.cpp" "%T%build\insn_code.cpp" /Fo"%T%build\\" /Fe"%T%build\insn_tests.exe" || exit /b 1
"%T%build\insn_tests.exe" %*
