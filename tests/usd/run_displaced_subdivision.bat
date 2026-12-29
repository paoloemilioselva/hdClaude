@ECHO OFF
REM Runs displaced_subdivision.py in the OpenUSD environment; ctest calls it.
REM Usage: run_displaced_subdivision.bat <output directory>
SETLOCAL
CALL "%~dp0..\..\setup_usd_env.bat" >NUL || EXIT /B 1
python "%~dp0displaced_subdivision.py" "%~1"
EXIT /B %ERRORLEVEL%
