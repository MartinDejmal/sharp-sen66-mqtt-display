"""Run OTA protocol tests against the same ArduinoJson headers as the firmware."""
import os
from pathlib import Path
import shutil
import subprocess

root = Path(__file__).resolve().parents[1]
output = root / ".pio/ota-tests"
output.mkdir(parents=True, exist_ok=True)
includes = [root / "src", root / ".pio/libdeps/esp32-c3-devkitm-1/ArduinoJson/src"]
sources = [root / "test/ota/protocol_test.cpp", root / "src/ota_client/Protocol.cpp"]
binary = output / ("protocol_test.exe" if os.name == "nt" else "protocol_test")
cxx = os.environ.get("CXX") or shutil.which("g++") or shutil.which("clang++")
if cxx:
    subprocess.run([cxx, "-std=c++17", "-Wall", "-Wextra", "-pedantic",
                    *("-I" + str(path) for path in includes), *sources, "-o", binary],
                   cwd=output, check=True)
elif os.name == "nt":
    vswhere = Path(os.environ["ProgramFiles(x86)"]) / "Microsoft Visual Studio/Installer/vswhere.exe"
    install = subprocess.check_output(
        [vswhere, "-latest", "-products", "*", "-requires",
         "Microsoft.VisualStudio.Component.VC.Tools.x86.x64", "-property", "installationPath"],
        text=True,
    ).strip()
    vcvars = Path(install) / "VC/Auxiliary/Build/vcvars64.bat"
    cl = ["cl", "/nologo", "/utf-8", "/std:c++17", "/EHsc", "/W3",
          *('/I"' + str(path) + '"' for path in includes), *(f'"{path}"' for path in sources),
          f'/Fe:"{binary}"']
    batch = output / "compile.cmd"
    batch.write_text(f'@echo off\ncall "{vcvars}" >nul\n' + " ".join(cl) + "\n", encoding="utf-8")
    subprocess.run(["cmd", "/d", "/c", str(batch)], cwd=output, check=True)
else:
    raise SystemExit("Install g++ or clang++ or set CXX.")
subprocess.run([binary], cwd=output, check=True)
