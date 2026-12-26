@echo off
setlocal EnableDelayedExpansion

REM set PATH=%USERPROFILE%\.cflat-compiler-deps\vcpkg_installed\x64-windows-static\tools\llvm;%PATH%

REM ===========================================================================
REM Worker mode: compile and run a single .c test, write result file
REM All compiler/exe output goes to a log file; nothing printed to console.
REM ===========================================================================
if "%CFLAT_CONFIG%"=="" set CFLAT_CONFIG=Release
if not defined CFLAT_LOCALE_DIR set CFLAT_LOCALE_DIR=%~dp0cflat\locales

if "%~1"=="--worker-c" (
    set NAME=%~2
    set COMPILER=x64\%CFLAT_CONFIG%\cflat.exe
    set SRC=Test
    if not defined CFLAT_OUT set CFLAT_OUT=out
    set OUT=%CFLAT_OUT%
    if not defined CFLAT_PLATFORM_FLAG set CFLAT_PLATFORM_FLAG=
    set DONEFILE=!OUT!\results\done\!NAME!.done
    set T0=!TIME!
    !COMPILER! !SRC!\!NAME!.c -o !OUT!\!NAME!.exe --nologo --out-lli !OUT!\!NAME!.ll --locale-dir "!CFLAT_LOCALE_DIR!" !CFLAT_PLATFORM_FLAG! !CFLAT_EXTRA! > "!OUT!\results\!NAME!.log" 2>&1
    if !ERRORLEVEL! neq 0 (
        echo FAILED: !NAME! - compiler error>"!OUT!\results\!NAME!.result"
        goto :WorkerDone
    )
    !OUT!\!NAME!.exe >> "!OUT!\results\!NAME!.log" 2>&1
    if !ERRORLEVEL! neq 0 (
        echo FAILED: !NAME! - run error>"!OUT!\results\!NAME!.result"
        goto :WorkerDone
    )
    set T1=!TIME!
    for /f "tokens=1-4 delims=:." %%a in ("!T0: =0!") do set /a CS0=1%%a*360000+1%%b*6000+1%%c*100+1%%d-36610100
    for /f "tokens=1-4 delims=:." %%a in ("!T1: =0!") do set /a CS1=1%%a*360000+1%%b*6000+1%%c*100+1%%d-36610100
    set /a ECS=CS1-CS0
    if !ECS! lss 0 set /a ECS+=8640000
    set /a ES=ECS/100
    set /a EF=ECS-ES*100
    if !EF! lss 10 set EF=0!EF!
    echo PASS !ES!.!EF!s>"!OUT!\results\!NAME!.result"
    goto :WorkerDone
)

REM ===========================================================================
REM Worker mode: compile and run a single .cb test, write result file
REM ===========================================================================
if "%~1"=="--worker-cb" (
    set NAME=%~2
    set COMPILER=x64\%CFLAT_CONFIG%\cflat.exe
    set SRC=Test
    set LIB=Test\library
    if not defined CFLAT_OUT set CFLAT_OUT=out
    set OUT=%CFLAT_OUT%
    if not defined CFLAT_PLATFORM_FLAG set CFLAT_PLATFORM_FLAG=
    set DONEFILE=!OUT!\results\done\!NAME!.done
    REM Per-test compiler flags: a test whose FIRST line is `// cflat-args: <flags>` is
    REM compiled with those flags appended (test.sh has the same convention).
    set CB_ARGS=
    REM /n numbers the matches; the ":1:" filter keeps LINE 1 only, so a mid-file mention of the
    REM marker cannot add flags on Windows that test.sh (head -n 1) would never see.
    for /f "usebackq tokens=1,2,* delims=:" %%A in (`findstr /n /b /c:"// cflat-args:" !SRC!\!NAME!.cb ^| findstr /b /c:"1:"`) do set CB_ARGS=%%C
    REM Every test compile parses each C/C++ TU at most once (legacy C++ mode reparses by design).
    REM The budget comes from the switch only; an inherited env budget would leak.
    set CFLAT_CPP_MAX_HEADER_PARSES=
    set TU_CHECK=
    if "!CFLAT_CPP_BUDGET_ENABLED!"=="1" set TU_CHECK=--error-on-cpp-reparse
    set T0=!TIME!
    !COMPILER! !SRC!\!NAME!.cb -i !LIB! --locale-dir "!CFLAT_LOCALE_DIR!" -o !OUT!\!NAME!.exe --nologo --out-lli !OUT!\!NAME!.ll !CFLAT_PLATFORM_FLAG! !TU_CHECK! !CB_ARGS! !CFLAT_EXTRA! > "!OUT!\results\!NAME!.log" 2>&1
    if !ERRORLEVEL! neq 0 (
        echo FAILED: !NAME! - compiler error>"!OUT!\results\!NAME!.result"
        goto :WorkerDone
    )
    !OUT!\!NAME!.exe >> "!OUT!\results\!NAME!.log" 2>&1
    if !ERRORLEVEL! neq 0 (
        echo FAILED: !NAME! - run error>"!OUT!\results\!NAME!.result"
        goto :WorkerDone
    )
    set T1=!TIME!
    for /f "tokens=1-4 delims=:." %%a in ("!T0: =0!") do set /a CS0=1%%a*360000+1%%b*6000+1%%c*100+1%%d-36610100
    for /f "tokens=1-4 delims=:." %%a in ("!T1: =0!") do set /a CS1=1%%a*360000+1%%b*6000+1%%c*100+1%%d-36610100
    set /a ECS=CS1-CS0
    if !ECS! lss 0 set /a ECS+=8640000
    set /a ES=ECS/100
    set /a EF=ECS-ES*100
    if !EF! lss 10 set EF=0!EF!
    echo PASS !ES!.!EF!s>"!OUT!\results\!NAME!.result"
    goto :WorkerDone
)

REM ===========================================================================
REM Worker mode: run one group of error tests via test_err.bat --group N
REM ===========================================================================
if "%~1"=="--worker-err" (
    set GRP=%~2
    if not defined CFLAT_OUT set CFLAT_OUT=out
    set OUT=%CFLAT_OUT%
    set DONEFILE=!OUT!\results\done\test_err_!GRP!.done
    set T0=!TIME!
    call "%~dp0test_err.bat" --group !GRP! > "!OUT!\results\test_err_!GRP!.log" 2>&1
    set ERR_GROUP_RC=!ERRORLEVEL!
    set ERR_POLICY_ONLY=0
    if !ERR_GROUP_RC! neq 0 (
        findstr /c:"POLICY_ONLY_FAILURES" "!OUT!\results\test_err_!GRP!.log" >nul
        if !ERRORLEVEL! equ 0 set ERR_POLICY_ONLY=1
    )
    if !ERR_GROUP_RC! neq 0 if !ERR_POLICY_ONLY! equ 0 (
        echo FAILED: test_err_!GRP!>"!OUT!\results\test_err_!GRP!.result"
        goto :WorkerDone
    )
    set T1=!TIME!
    for /f "tokens=1-4 delims=:." %%a in ("!T0: =0!") do set /a CS0=1%%a*360000+1%%b*6000+1%%c*100+1%%d-36610100
    for /f "tokens=1-4 delims=:." %%a in ("!T1: =0!") do set /a CS1=1%%a*360000+1%%b*6000+1%%c*100+1%%d-36610100
    set /a ECS=CS1-CS0
    if !ECS! lss 0 set /a ECS+=8640000
    set /a ES=ECS/100
    set /a EF=ECS-ES*100
    if !EF! lss 10 set EF=0!EF!
    echo PASS !ES!.!EF!s>"!OUT!\results\test_err_!GRP!.result"
    goto :WorkerDone
)

REM ===========================================================================
REM Worker mode: run the HPC -O2 IR checks via test_hpc.bat
REM ===========================================================================
if "%~1"=="--worker-hpc" (
    if not defined CFLAT_OUT set CFLAT_OUT=out
    set OUT=%CFLAT_OUT%
    set DONEFILE=!OUT!\results\done\hpc_o2_checks.done
    set T0=!TIME!
    call "%~dp0test_hpc.bat" %CFLAT_CONFIG% > "!OUT!\results\hpc_o2_checks.log" 2>&1
    if !ERRORLEVEL! neq 0 (
        echo FAILED: hpc_o2_checks>"!OUT!\results\hpc_o2_checks.result"
        goto :WorkerDone
    )
    set T1=!TIME!
    for /f "tokens=1-4 delims=:." %%a in ("!T0: =0!") do set /a CS0=1%%a*360000+1%%b*6000+1%%c*100+1%%d-36610100
    for /f "tokens=1-4 delims=:." %%a in ("!T1: =0!") do set /a CS1=1%%a*360000+1%%b*6000+1%%c*100+1%%d-36610100
    set /a ECS=CS1-CS0
    if !ECS! lss 0 set /a ECS+=8640000
    set /a ES=ECS/100
    set /a EF=ECS-ES*100
    if !EF! lss 10 set EF=0!EF!
    echo PASS !ES!.!EF!s>"!OUT!\results\hpc_o2_checks.result"
    goto :WorkerDone
)

REM ===========================================================================
REM Main: launch all tests in parallel, wait, collect results
REM ===========================================================================
set SRC=Test
set LIB=Test\library
if not defined CFLAT_PLATFORM set CFLAT_PLATFORM=win64
if "%CFLAT_PLATFORM%"=="win32" (set CFLAT_OUT=out32) else (set CFLAT_OUT=out)
set CFLAT_PLATFORM_FLAG=-p %CFLAT_PLATFORM%
set OUT=%CFLAT_OUT%
set _CFG_ARG=%~1
set CFLAT_EXTRA=%*
if /I "%_CFG_ARG%"=="Debug" (
    set CFLAT_CONFIG=Debug
    set CFLAT_EXTRA=%2 %3 %4 %5 %6 %7 %8 %9
) else if /I "%_CFG_ARG%"=="Release" (
    set CFLAT_CONFIG=Release
    set CFLAT_EXTRA=%2 %3 %4 %5 %6 %7 %8 %9
)
set COMPILER=x64\%CFLAT_CONFIG%\cflat.exe
set EXCLUDE=test_helper
REM Whole-suite wait (not per test): the Windows suite runs ~580-650 s, test_cpp_interop alone
REM ~520 s; 900 matches test.sh's heavy-test budget.
set TIMEOUT_SECS=900
set CFLAT_CPP_BUDGET_ENABLED=1
if /I "%CFLAT_CPP_INCREMENTAL%"=="0" set CFLAT_CPP_BUDGET_ENABLED=0
if /I "%CFLAT_CPP_INCREMENTAL%"=="off" set CFLAT_CPP_BUDGET_ENABLED=0
if /I "%CFLAT_CPP_INCREMENTAL%"=="false" set CFLAT_CPP_BUDGET_ENABLED=0
set SCRIPT=%~f0
set START_TIME=%TIME%

if not exist "%OUT%" mkdir "%OUT%"
if not exist "%OUT%\results" mkdir "%OUT%\results"
if not exist "%OUT%\results\done" mkdir "%OUT%\results\done"
del /q "%OUT%\results\*.result" 2>nul
del /q "%OUT%\results\*.log" 2>nul
REM Stale group batches from a run with another CFLAT_ERR_GROUPS would mispair in the leg lint.
del /q "%OUT%\results\err_group_*.rsp" 2>nul
del /q "%OUT%\results\done\*.done" 2>nul

REM Warm the compiler cache (linker paths + core-library bitcode) once up front so the
REM parallel worker compiles load bitcode instead of re-parsing the stdlib closure each time.
REM Use the compiler under test; --init-local must succeed - a failure is a real regression.
REM --init-local (not --init) so the cache lands in <exe dir>\.cflat: two worktrees or a
REM Debug/Release pair testing concurrently then cannot collide on one %USERPROFILE%\.cflat,
REM and the suite never overwrites the developer's own per-user cache. The -prune form also deletes
REM cache generations this build cannot read (other cheaders\v<N>, other runtime\<hash>).
"%COMPILER%" --init-local-prune --nologo >"%OUT%\results\init.log" 2>&1
if errorlevel 1 (
    echo FAILED: cflat.exe --init-local-prune
    type "%OUT%\results\init.log"
    exit /b 1
)

REM Probe --isolated once. The allow_all_ok sidecar supplies these exact flags.
REM A non-macOS host currently rejects --isolated before policy enforcement exists.
set CFLAT_POLICY_SUPPORTED=1
"%COMPILER%" "Test\errors\policy\err_policy_allow_all_ok.cb" -i "%LIB%" --locale-dir "%CFLAT_LOCALE_DIR%" --check --nologo --isolated Test/errors/policy/policies/deny_fsnet.json >"%OUT%\results\policy_probe.log" 2>&1
findstr /c:"policy-output-unsupported: --isolated is not supported on this host platform" "%OUT%\results\policy_probe.log" >nul
if not errorlevel 1 (
    set CFLAT_POLICY_SUPPORTED=0
    echo Policy tests skipped - --isolated is not supported on this host platform
)


REM Pre-build the C-interop fixture library so test_c_package.cb can bind it.
REM (Uses the clang-cl/lld-link deployed next to cflat.exe for this config.)
if exist "%SRC%\cinterop\build_mathlib.bat" (
    call "%SRC%\cinterop\build_mathlib.bat" %CFLAT_CONFIG% >nul 2>&1
    if errorlevel 1 echo WARNING: failed to build cinterop fixture lib - test_c_package may fail
)

REM Test-leg lint, static checks 2-5 (sources only), before the workers launch. Each failing
REM check writes one lint_*.result into results, so :Collect counts it as a failed test.
call :RunLegLint static

set /a LAUNCHED=0

REM Launch the error tests as CFLAT_ERR_GROUPS parallel groups - files are distributed
REM round-robin across the groups by test_err.bat, which reads the same variable. Each group
REM also merges its diagnostic templates into en-pseudo.json (no serial discovery pass).
if not defined CFLAT_ERR_GROUPS set CFLAT_ERR_GROUPS=8
for /l %%G in (1,1,%CFLAT_ERR_GROUPS%) do (
    set /a LAUNCHED+=1
    start "" /b cmd /c "%SCRIPT% --worker-err %%G"
)

REM Launch the HPC -O2 IR checks (vectorize keyword + span noalias) as one worker.
set /a LAUNCHED+=1
start "" /b cmd /c "%SCRIPT% --worker-hpc"

for %%F in (%SRC%\test_*.c) do (
    call :IsExcluded %%~nF
    if not errorlevel 1 (
        set /a LAUNCHED+=1
        start "" /b cmd /c "%SCRIPT% --worker-c %%~nF"
    )
)

for %%F in (%SRC%\test_*.cb) do (
    call :IsExcluded %%~nF
    if not errorlevel 1 (
        set /a LAUNCHED+=1
        start "" /b cmd /c "%SCRIPT% --worker-cb %%~nF"
    )
)

REM Wait for all workers to finish, up to TIMEOUT_SECS.
REM Count the per-worker sentinels in results\done, NOT the .result files: one error-group
REM worker writes a .result per policy test, so counting results overshoots LAUNCHED and the
REM loop falls through while slow workers are still compiling - a false green.
set /a WAITED=0
:WaitLoop
set /a DONE=0
for %%R in (%OUT%\results\done\*.done) do set /a DONE+=1
if !DONE! lss !LAUNCHED! (
    if !WAITED! geq !TIMEOUT_SECS! (
        echo TIMEOUT: only !DONE! of !LAUNCHED! workers completed after !TIMEOUT_SECS!s
        taskkill /f /im cflat.exe >nul 2>&1
        for %%F in (%OUT%\test_*.exe) do taskkill /f /im "%%~nxF" >nul 2>&1
        goto :Collect
    )
    ping -n 2 127.0.0.1 >nul 2>&1
    set /a WAITED+=1
    goto WaitLoop
)

REM Tooling regression: a static-local move must retain its sanitizer origin and DI record.
set TOOLING_NAME=static_local_tooling
set TOOLING_LOG=%OUT%\results\%TOOLING_NAME%.log
set TOOLING_EXE=%OUT%\%TOOLING_NAME%.exe
set TOOLING_LL=%OUT%\%TOOLING_NAME%.ll
"%COMPILER%" "%SRC%\test_function_ptr.cb" -i "%LIB%" -o "%TOOLING_EXE%" --out-lli "%TOOLING_LL%" --sanitize=ownership %CFLAT_PLATFORM_FLAG% >"%TOOLING_LOG%" 2>&1
if errorlevel 1 (
    echo FAILED: sanitizer probe did not compile >"%OUT%\results\%TOOLING_NAME%.result"
) else (
    "%TOOLING_EXE%" static-origin-check >>"%TOOLING_LOG%" 2>&1
    REM abort() traps via __fastfail, so the exit code is 0xC0000409 - negative to cmd's
    REM signed `if errorlevel`. Compare the value itself: any non-zero exit is a trap.
    set TOOLING_RC=!ERRORLEVEL!
    if !TOOLING_RC! equ 0 (
        echo FAILED: sanitizer probe did not trap >"%OUT%\results\%TOOLING_NAME%.result"
    ) else (
        findstr /c:"ownership violation: value moved at" "%TOOLING_LOG%" >nul
        if errorlevel 1 (
            echo FAILED: sanitizer probe lost the move origin >"%OUT%\results\%TOOLING_NAME%.result"
        ) else (
            findstr /c:".static.node.own_origin" "%TOOLING_LL%" >nul
            if errorlevel 1 (
                echo FAILED: static origin metadata is missing >"%OUT%\results\%TOOLING_NAME%.result"
            ) else (
                findstr /r /c:"name: .*node.*isLocal: true" "%TOOLING_LL%" >nul
                if errorlevel 1 (
                    echo FAILED: static-local debug metadata is missing >"%OUT%\results\%TOOLING_NAME%.result"
                ) else (
                    echo PASS 0.00s >"%OUT%\results\%TOOLING_NAME%.result"
                )
            )
        )
    )
)

REM Sanitizer pass: test_core.cb carries legs gated on `if const (__SANITIZE_OWNERSHIP__)`
REM (init_capacity poison fill). The ordinary worker compiles without the sanitizer, so those
REM arms fold away and never run. Compile and run the same fixture once more with
REM --sanitize=ownership (AOT -o, not --run: the sanitizer implies -g) and report it as
REM test_core.sanitize. The fixture raises its own expected-leg total under the gate, so a
REM sanitized total no higher than the plain worker's means the gate did not take.
set SAN_NAME=test_core.sanitize
set SAN_LOG=%OUT%\results\%SAN_NAME%.log
set SAN_EXE=%OUT%\%SAN_NAME%.exe
set SAN_RESULT=%OUT%\results\%SAN_NAME%.result
set SAN_PLAIN_LOG=%OUT%\results\test_core.log
"%COMPILER%" "%SRC%\test_core.cb" -i "%LIB%" --locale-dir "%CFLAT_LOCALE_DIR%" --sanitize=ownership -o "%SAN_EXE%" --nologo %CFLAT_PLATFORM_FLAG% >"%SAN_LOG%" 2>&1
if errorlevel 1 (
    echo FAILED: sanitized test_core did not compile >"%SAN_RESULT%"
    goto SanitizeDone
)
"%SAN_EXE%" >>"%SAN_LOG%" 2>&1
if errorlevel 1 (
    echo FAILED: sanitized test_core failed at run time >"%SAN_RESULT%"
    goto SanitizeDone
)
set SAN_TOTAL=
set SAN_PLAIN_TOTAL=
REM Line is "<passed> / <total> tests passed." - token 3 is the expected-leg total.
for /f "tokens=3" %%a in ('findstr /c:"tests passed." "%SAN_LOG%"') do set SAN_TOTAL=%%a
if exist "%SAN_PLAIN_LOG%" for /f "tokens=3" %%a in ('findstr /c:"tests passed." "%SAN_PLAIN_LOG%"') do set SAN_PLAIN_TOTAL=%%a
if not defined SAN_TOTAL (
    echo FAILED: sanitized test_core printed no leg total >"%SAN_RESULT%"
    goto SanitizeDone
)
if defined SAN_PLAIN_TOTAL if !SAN_TOTAL! leq !SAN_PLAIN_TOTAL! (
    echo FAILED: sanitizer-gated legs did not run >"%SAN_RESULT%"
    goto SanitizeDone
)
echo PASS 0.00s >"%SAN_RESULT%"
:SanitizeDone

REM CLI regression: -D global defines. Covers the attached and separated spellings, an int
REM and a string value, later-wins ordering, defines used as ordinary values and as
REM compile-time constants in generic code, and the reserved-name rejection.
set DEFINES_NAME=cli_defines
set DEFINES_LOG=%OUT%\results\%DEFINES_NAME%.log
set DEFINES_OFF_LOG=%OUT%\results\%DEFINES_NAME%.off.log
set DEFINES_IR=%OUT%\results\%DEFINES_NAME%.ll
set DEFINES_RESULT=%OUT%\results\%DEFINES_NAME%.result
"%COMPILER%" "%SRC%\cli_defines_fixture.cb" -i "%LIB%" -DCLI_DEF_ON=0 -DCLI_DEF_ON -D CLI_DEF_LEVEL=6 -DCLI_DEF_LEVEL=7 -DCLI_DEF_TAG=nightly -DCLI_SIMD_LANES=8 -DCAP=4 -DCLI_DEF_BIG=3000000000 -DCLI_DEF_U=7u -DCLI_DEF_HEX=0x80000000 -DCLI_DEF_NEGU=-5u -DCLI_DEF_U64MAX=18446744073709551615 --run --nologo %CFLAT_PLATFORM_FLAG% >"%DEFINES_LOG%" 2>&1
if errorlevel 1 (
    echo FAILED: -D fixture did not compile or run >"%DEFINES_RESULT%"
    goto DefinesDone
)
findstr /c:"mode=on level=7 tag=nightly" "%DEFINES_LOG%" >nul
if errorlevel 1 (
    echo FAILED: -D value or later-wins ordering is wrong >"%DEFINES_RESULT%"
    goto DefinesDone
)
findstr /c:"wide big=3000000000 u=7 umin8=4294967295 hex=2147483648 ifc=1" "%DEFINES_LOG%" >nul
if errorlevel 1 (
    echo FAILED: a wide -D integer is not typed as its literal >"%DEFINES_RESULT%"
    goto DefinesDone
)
findstr /c:"neg u=4294967291" "%DEFINES_LOG%" >nul
if errorlevel 1 (
    echo FAILED: a negative unsigned -D is not typed as its literal >"%DEFINES_RESULT%"
    goto DefinesDone
)
findstr /c:"u64 max=18446744073709551615" "%DEFINES_LOG%" >nul
if errorlevel 1 (
    echo FAILED: a u64 -D is folded as a signed value argument >"%DEFINES_RESULT%"
    goto DefinesDone
)
findstr /c:"value sum=21 scaled=14" "%DEFINES_LOG%" >nul
if errorlevel 1 (
    echo FAILED: -D constant did not fold as a value >"%DEFINES_RESULT%"
    goto DefinesDone
)
findstr /c:"generic cap=8 alias=8 count=2 pick=10" "%DEFINES_LOG%" >nul
if errorlevel 1 (
    echo FAILED: -D constant did not reach generic code >"%DEFINES_RESULT%"
    goto DefinesDone
)
findstr /c:"value member=80 function=8 negative=-1 nested=8" "%DEFINES_LOG%" >nul
if errorlevel 1 (
    echo FAILED: generic value parameter specialization is wrong >"%DEFINES_RESULT%"
    goto DefinesDone
)
findstr /c:"value bare=4 constarg=16" "%DEFINES_LOG%" >nul
if errorlevel 1 (
    echo FAILED: a bare -D define or const global did not fold as a value argument >"%DEFINES_RESULT%"
    goto DefinesDone
)
findstr /c:"simd define=3 const=4" "%DEFINES_LOG%" >nul
if errorlevel 1 (
    echo FAILED: -D or const global did not reach simd lane count >"%DEFINES_RESULT%"
    goto DefinesDone
)
REM Decision #6: the FOLDED VALUE is mangled, so Buf<int,8> and Buf<int,CAP*2> must be ONE
REM instantiation. Counted in the IR because nothing observable at runtime distinguishes them.
"%COMPILER%" "%SRC%\cli_defines_fixture.cb" -i "%LIB%" -DCLI_DEF_ON=1 -DCLI_DEF_LEVEL=7 -DCLI_DEF_TAG=nightly -DCLI_SIMD_LANES=8 -DCAP=4 -DCLI_DEF_BIG=3000000000 -DCLI_DEF_U=7u -DCLI_DEF_HEX=0x80000000 -DCLI_DEF_NEGU=-5u -DCLI_DEF_U64MAX=18446744073709551615 --out-lli "%DEFINES_IR%" --nologo %CFLAT_PLATFORM_FLAG% >>"%DEFINES_LOG%" 2>&1
if errorlevel 1 (
    echo FAILED: value-parameter IR probe did not compile >"%DEFINES_RESULT%"
    goto DefinesDone
)
set DEFINES_IR_COUNT=0
REM Count with a for /f loop, not `| find /c /v ""` - a Git-for-Windows PATH puts GNU find.exe
REM ahead of the Windows one, which reads /c and /v as paths and scans the whole drive.
for /f "delims=" %%c in ('findstr /r /c:"^%%.Buf\$int\$.8. = type" "%DEFINES_IR%"') do set /a DEFINES_IR_COUNT+=1
if not "%DEFINES_IR_COUNT%"=="1" (
    echo FAILED: equivalent folded values did not share one generic instantiation >"%DEFINES_RESULT%"
    goto DefinesDone
)
"%COMPILER%" "%SRC%\cli_defines_fixture.cb" -i "%LIB%" -DCLI_DEF_ON=0 -DCLI_DEF_LEVEL=7 -DCLI_DEF_TAG=nightly -DCLI_SIMD_LANES=8 -DCAP=4 -DCLI_DEF_BIG=3000000000 -DCLI_DEF_U=7u -DCLI_DEF_HEX=0x80000000 -DCLI_DEF_NEGU=-5u -DCLI_DEF_U64MAX=18446744073709551615 --run --nologo %CFLAT_PLATFORM_FLAG% >"%DEFINES_OFF_LOG%" 2>&1
if errorlevel 1 (
    echo FAILED: -D fixture did not run with the off define set >"%DEFINES_RESULT%"
    goto DefinesDone
)
findstr /c:"mode=off level=7 tag=nightly" "%DEFINES_OFF_LOG%" >nul
if errorlevel 1 (
    echo FAILED: flipping a -D did not respecialize the generic >"%DEFINES_RESULT%"
    goto DefinesDone
)
findstr /c:"generic cap=8 alias=8 count=2 pick=20" "%DEFINES_OFF_LOG%" >nul
if errorlevel 1 (
    echo FAILED: flipping a -D did not reselect the if const arm >"%DEFINES_RESULT%"
    goto DefinesDone
)
findstr /c:"simd define=3 const=4" "%DEFINES_OFF_LOG%" >nul
if errorlevel 1 (
    echo FAILED: -D or const global did not reach simd lane count >"%DEFINES_RESULT%"
    goto DefinesDone
)
"%COMPILER%" "%SRC%\cli_defines_fixture.cb" -i "%LIB%" -D__MACOS__=0 --check %CFLAT_PLATFORM_FLAG% >>"%DEFINES_LOG%" 2>&1
if not errorlevel 1 (
    echo FAILED: -D redefined a builtin macro >"%DEFINES_RESULT%"
    goto DefinesDone
)
"%COMPILER%" "%SRC%\cli_defines_fixture.cb" "%SRC%\no_such_extra_input.cpp" -i "%LIB%" -o "%OUT%\cli_defines_extra.exe" %CFLAT_PLATFORM_FLAG% >"%DEFINES_OFF_LOG%" 2>&1
findstr /c:"is not a C source (.c)" "%DEFINES_OFF_LOG%" >nul
if errorlevel 1 (
    echo FAILED: an extra input that is not a .c file was ignored >"%DEFINES_RESULT%"
) else (
    echo PASS 0.00s >"%DEFINES_RESULT%"
)
:DefinesDone

:Collect
REM Test-leg lint check 1 (bare-leg count) reads the err logs the workers kept in results.
call :RunLegLint outputs
set /a ERRORS=0
set /a SKIPS=0
set FAILED_NAMES=
for %%R in (%OUT%\results\*.result) do (
    set /p RESULT=<"%%R"
    if /I "!RESULT:~0,4!"=="SKIP" (
        echo SKIPPED: %%~nR
        set /a SKIPS+=1
    ) else if /I "!RESULT:~0,4!" neq "PASS" (
        echo.
        echo === %%~nR ===
        type "%%~dpnR.log"
        echo !RESULT!
        set /a ERRORS+=1
        if !ERRORS! leq 3 (
            if defined FAILED_NAMES (
                set FAILED_NAMES=!FAILED_NAMES!, %%~nR
            ) else (
                set FAILED_NAMES=%%~nR
            )
        )
        if !ERRORS! equ 4 set FAILED_NAMES=!FAILED_NAMES!, ...
    ) else (
        set ELAPSED=!RESULT:~5!
        echo PASSED: %%~nR  [!ELAPSED!]
    )
)

echo.
call :ElapsedTime "%START_TIME%" "%TIME%"
if %ERRORS% EQU 0 (
    echo All tests passed. !SKIPS! tests skipped.
    exit /b 0
) else (
    echo %ERRORS% tests failed, !SKIPS! skipped. [!FAILED_NAMES!]
    exit /b 1
)

:ElapsedTime
setlocal
set T0=%~1
set T1=%~2
for /f "tokens=1-4 delims=:." %%a in ("%T0: =0%") do set /a S0=1%%a*3600+1%%b*60+1%%c-366100
for /f "tokens=1-4 delims=:." %%a in ("%T1: =0%") do set /a S1=1%%a*3600+1%%b*60+1%%c-366100
set /a SECS=S1-S0
if !SECS! lss 0 set /a SECS+=86400
echo Elapsed: !SECS!s
endlocal
exit /b 0

REM :RunLegLint <phase> - run utilities\lint_test_legs.py. Exit 1 with its summary line is a
REM verdict (the lint_*.result files carry it); any other failure (no python, a traceback) is
REM recorded as one failed lint_<phase>_crashed test.
:RunLegLint
set "LINT_LOG=%OUT%\results\_lint_%~1.log"
python utilities\lint_test_legs.py --phase %~1 --platform windows --results "%OUT%\results" >"!LINT_LOG!" 2>&1
set LINT_RC=!ERRORLEVEL!
findstr /b /c:"LINT " "!LINT_LOG!"
if !LINT_RC! neq 0 (
    findstr /r /b /c:"LINT: [0-9]* failure" "!LINT_LOG!" >nul
    if errorlevel 1 (
        echo FAILED: leg lint %~1 exited !LINT_RC!>"%OUT%\results\lint_%~1_crashed.result"
        copy /y "!LINT_LOG!" "%OUT%\results\lint_%~1_crashed.log" >nul
    )
)
exit /b 0

REM Every worker mode ends here. The sentinel is what the wait loop counts, so it must be
REM written on every path out of a worker, pass or fail.
:WorkerDone
if defined DONEFILE echo done>"!DONEFILE!"
exit /b

:IsExcluded
for %%E in (%EXCLUDE%) do (
    if /I "%~1"=="%%E" exit /b 1
)
exit /b 0
