@echo off
set "IDF_TOOLS_PATH=D:\C_Project_IDE\esp\v5.3.4"
set "IDF_PYTHON_ENV_PATH=D:\C_Project_IDE\esp\v5.3.4\tools\python\v5.3.4\venv"
call "D:\C_Project_IDE\esp\v5.3.4\esp-idf\export.bat"
cd /d "f:\C202606\project\ESP\esp32-multitask-av-terminal\ai_xiaozhi"
idf.py build
