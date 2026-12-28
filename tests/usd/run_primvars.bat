@ECHO OFF
REM Runs primvars.py in the OpenUSD environment; ctest calls it.
REM Usage: run_primvars.bat <output directory>
SETLOCAL
CALL "%~dp0..\..\setup_usd_env.bat" >NUL || EXIT /B 1
python "%~dp0primvars.py" "%~1"
EXIT /B %ERRORLEVEL%
