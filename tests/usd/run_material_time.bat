@ECHO OFF
REM Runs material_time.py in the OpenUSD environment; ctest calls it.
REM Usage: run_material_time.bat <output directory>
SETLOCAL
CALL "%~dp0..\..\setup_usd_env.bat" >NUL || EXIT /B 1
python "%~dp0material_time.py" "%~1"
EXIT /B %ERRORLEVEL%
