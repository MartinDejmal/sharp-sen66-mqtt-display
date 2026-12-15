"""PlatformIO hook for the lab CHECK_ONLY profile."""
import os
from pathlib import Path

Import("env")

build = int(os.environ.get("SEN66_OTA_BUILD", "101"))
if not 1 <= build <= 2147483647:
    raise ValueError("SEN66_OTA_BUILD must be in 1..2147483647")

certificate = Path(env.subst("$PROJECT_DIR")) / ".pio/ota.myslenka.net.crt"
if not certificate.is_file() or b"-----BEGIN CERTIFICATE-----" not in certificate.read_bytes():
    raise ValueError(f"Install the PEM trust certificate at {certificate}")

env.Append(CPPDEFINES=[("OTA_BUILD", build)])
