"""Build the Hanshow BLE application from the local Telink 8258 SDK checkout."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import hashlib
import os
import re
import struct
import subprocess
import sys
import zlib


ROOT = Path(__file__).resolve().parents[1]
TAG = ROOT / "tag"
SDK = ROOT / "references/ATC_TLSR_Paper/Firmware"
TOOLS = ROOT / ".pio/telink-tc32"
BIN = TOOLS / "tc32/bin"
OUT = ROOT / ".pio/tag-ble"


def command(*args):
    env = os.environ.copy()
    env["PATH"] = os.pathsep.join((str(BIN), str(TOOLS / "mingw/bin"), str(TOOLS / "bin"), env["PATH"]))
    result = subprocess.run([str(arg) for arg in args], capture_output=True, text=True, env=env)
    if result.returncode:
        raise RuntimeError(f"{args[0]} failed ({result.returncode})\n{result.stdout}{result.stderr}")
    return result.stdout


def sdk_sources():
    for makefile in ("application", "common", "vendor_common", "tinyFlash", "drivers_8258"):
        text = (SDK / "make" / f"{makefile}.mk").read_text()
        for name in re.findall(r"\$\(OUT_PATH\)/([\w/]+)\.o", text):
            if name != "drivers/8258/flash":
                yield SDK / "components" / f"{name}.c"
    yield SDK / "components/boot/div_mod.S"
    yield SDK / "static_src/cstartup_825x.S"


def compile_source(item):
    index, source = item
    target = OUT / f"{index:02d}-{source.stem}.o"
    if source.suffix == ".S":
        flags = ("-DMCU_STARTUP_825X",)
    else:
        flags = ("-ffunction-sections", "-fdata-sections", "-fpack-struct", "-fshort-enums",
                 "-funsigned-char", "-fshort-wchar", "-fms-extensions", "-std=gnu99", "-Os",
                 "-fno-jump-tables", "-DCHIP_TYPE=CHIP_TYPE_8258", "-DPANEL_BLE",
                 "-I", SDK / "components", "-I", TAG, "-I", OUT)
    command(BIN / "tc32-elf-gcc.exe", *flags, "-c", source, "-o", target)
    return target


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--backup-dir", type=Path, required=True)
    args = parser.parse_args()
    OUT.mkdir(parents=True, exist_ok=True)
    backup = (args.backup_dir / "factory_backup_1.bin").read_bytes()
    if len(backup) != 0x80000 or backup != (args.backup_dir / "factory_backup_2.bin").read_bytes():
        raise RuntimeError("The two full factory backups must match")
    address = bytearray(hashlib.sha256(b"Hanshow-437 BLE v1\x00" + backup[0x7f000:]).digest()[:6])
    address[-1] |= 0xC0
    values = ", ".join(f"0x{byte:02x}" for byte in address)
    (OUT / "tag_address.h").write_text(f"#define LABEL_BLE_RANDOM_ADDRESS {{{values}}}\n", encoding="ascii")
    sources = [TAG / "label.c", TAG / "flash_read.c", ROOT / "ram/panel_probe.c", *sdk_sources()]
    with ThreadPoolExecutor(max_workers=min(8, os.cpu_count() or 1)) as pool:
        objects = list(pool.map(compile_source, enumerate(sources)))
    elf = OUT / "hanshow_ble.elf"
    command(BIN / "tc32-elf-ld.exe", "--gc-sections", "--wrap=bls_ota_procTimeout",
            "--wrap=flash_write_page", "--wrap=flash_erase_sector", "-L", SDK / "components/proj_lib",
            "-T", SDK / "static_src/boot.link", "-Map", OUT / "hanshow_ble.map", "-o", elf,
            *objects, "-llt_8258")
    symbols = {}
    for line in command(BIN / "tc32-elf-nm.exe", "--defined-only", elf).splitlines():
        bits = line.split()
        if len(bits) == 3:
            symbols[bits[2]] = int(bits[0], 16)
    forbidden = sorted(name for name in symbols if re.match(r"^(?:flash_(?:write|erase|lock|unlock)|bls_ota)", name))
    if forbidden:
        raise RuntimeError(f"A persistent-write routine remained linked: {', '.join(forbidden)}")
    if symbols["_end_bss_"] > 0x84F400:
        raise RuntimeError("Insufficient RAM headroom for stack and IRQ")
    raw = OUT / "hanshow_ble.raw"
    command(BIN / "tc32-elf-objcopy.exe", "-O", "binary", elf, raw)
    image = bytearray(raw.read_bytes())
    image.extend(b"\xff" * (-len(image) % 16))
    struct.pack_into("<I", image, 0x18, len(image) + 4)
    image.extend(struct.pack("<I", zlib.crc32(image) ^ 0xFFFFFFFF))
    if image[8:12] != b"KNLT" or len(image) > 0x20000:
        raise RuntimeError("Image header or length outside the application slot")
    (OUT / "hanshow_ble.bin").write_bytes(image)
    print(f"{len(image)} bytes, SHA-256 {hashlib.sha256(image).hexdigest()}")
    print(f"BSS end {symbols['_end_bss_']:#010x}; no flash write/erase routines linked")


if __name__ == "__main__":
    try:
        main()
    except (RuntimeError, OSError) as error:
        sys.exit(str(error))
