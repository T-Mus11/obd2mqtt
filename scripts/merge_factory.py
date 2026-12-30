"""Build the blank-device image from PlatformIO's actual generated partitions."""
import pathlib
import re
import struct
import subprocess
import sys

build = pathlib.Path(".pio/build/esp32dev")
packages = pathlib.Path.home() / ".platformio/packages"
partition = (build / "partitions.bin").read_bytes()
entries = []
for i in range(0, len(partition) - 31, 32):
    magic, typ, subtype, offset, size, label, flags = struct.unpack_from(
        "<HBBII16sI", partition, i
    )
    if magic != 0x50AA:
        break
    entries.append((typ, subtype, offset, size, label.split(b"\0")[0]))
app = next(e for e in entries if e[0] == 0 and e[1] == 0x10)
fs = next(e for e in entries if e[0] == 1 and e[1] == 0x82)
assert app[2] == 0x10000, app
assert fs[2] + fs[3] <= 4 * 1024 * 1024, fs
assert (build / "firmware.bin").stat().st_size <= app[3]
assert (build / "littlefs.bin").stat().st_size == fs[3]
version_match = re.search(r'FW_VERSION=\\?"([^"\\]+)', pathlib.Path("platformio.ini").read_text())
assert version_match, "FW_VERSION missing from platformio.ini"
output = pathlib.Path(f"firmware/obd2mqtt-v{version_match.group(1)}-esp32dev-factory.bin")
subprocess.run([
    sys.executable, str(packages / "tool-esptoolpy/esptool.py"), "--chip", "esp32",
    "merge_bin", "-o", str(output), "--flash_mode", "dio", "--flash_size", "4MB",
    "0x1000", str(build / "bootloader.bin"),
    "0x8000", str(build / "partitions.bin"),
    "0xe000", str(packages / "framework-arduinoespressif32/tools/partitions/boot_app0.bin"),
    hex(app[2]), str(build / "firmware.bin"),
    hex(fs[2]), str(build / "littlefs.bin"),
], check=True)
assert output.stat().st_size == fs[2] + fs[3]
print("New classic ESP32 factory image:", output)
