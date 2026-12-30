@ECHO OFF
REM Runs background_refinement.py in the OpenUSD environment; ctest calls it.
REM Usage: run_background_refinement.bat <output directory>
SETLOCAL
CALL "%~dp0..\..\setup_usd_env.bat" >NUL || EXIT /B 1
python "%~dp0background_refinement.py" "%~1"
EXIT /B %ERRORLEVEL%
