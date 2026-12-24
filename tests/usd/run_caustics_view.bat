@ECHO OFF
REM Runs caustics_view.py in the OpenUSD environment; ctest calls it.
REM Usage: run_caustics_view.bat <output directory>
SETLOCAL
CALL "%~dp0..\..\setup_usd_env.bat" >NUL || EXIT /B 1
python "%~dp0caustics_view.py" "%~1"
EXIT /B %ERRORLEVEL%
