@ECHO OFF
REM Runs uv_texture_remap.py in the OpenUSD environment; ctest calls it.
REM Usage: run_uv_texture_remap.bat <output directory>
SETLOCAL
CALL "%~dp0..\..\setup_usd_env.bat" >NUL || EXIT /B 1
python "%~dp0uv_texture_remap.py" "%~1"
EXIT /B %ERRORLEVEL%
