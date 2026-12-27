@ECHO OFF
REM Runs preview.py in the OpenUSD environment; ctest calls it.
REM Usage: run_preview.bat <output directory>
SETLOCAL
CALL "%~dp0..\..\setup_usd_env.bat" >NUL || EXIT /B 1
python "%~dp0preview.py" "%~1"
EXIT /B %ERRORLEVEL%
