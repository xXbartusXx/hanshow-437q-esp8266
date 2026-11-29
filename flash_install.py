"""Plan, verify and install the exact local Hanshow application over ESP8266."""

import argparse
import json
from pathlib import Path
import struct
import sys
import zlib

from hanshow import BULK, Bridge, digest, inspect_factory, read_range


ROOT = Path(__file__).resolve().parent
FIRMWARE = ROOT / ".pio/tag-ble/hanshow_ble.bin"
SECTOR = 4096
APP_END = 0x20000
FLASH_BYTES = 0x80000
ENABLE = 0x34333742


def validated_image(path):
    image = path.read_bytes()
    if not 0x1000 < len(image) <= APP_END or image[8:12] != b"KNLT":
        raise RuntimeError("Unexpected application header or length")
    if struct.unpack_from("<I", image, 0x18)[0] != len(image):
        raise RuntimeError("Application header length differs from the file")
    if struct.unpack_from("<I", image, len(image) - 4)[0] != (zlib.crc32(image[:-4]) ^ 0xFFFFFFFF):
        raise RuntimeError("Application image CRC is invalid")
    return image


def matches_board(backup):
    if len(backup) != FLASH_BYTES:
        raise RuntimeError("Niepoprawny rozmiar kopii flash.")
    factory = inspect_factory(backup)
    if not factory["matches_437q_n_record_fields"] or not factory["waveform_crc_valid"]:
        raise RuntimeError("Factory record or waveform is invalid")
    if (factory["factory_signature"], factory["factory_revision_byte_2e"], factory["crc_stored"]) != (
        "6d a8", "0x02", "0x06AD"
    ):
        raise RuntimeError("Rekord lub waveform nie odpowiada obsługiwanemu wariantowi _33.")


def prepare(backup_dir, previous_app=None):
    backup = (backup_dir / "factory_backup_1.bin").read_bytes()
    copy = (backup_dir / "factory_backup_2.bin").read_bytes()
    if backup != copy:
        raise RuntimeError("The complete same-tag backups do not match")
    matches_board(backup)
    image = validated_image(FIRMWARE)
    previous = validated_image(previous_app) if previous_app is not None else b""
    expected_before = previous + backup[len(previous):]
    expected = image + backup[len(image):]
    sectors = [offset for offset in range(0, APP_END, SECTOR)
               if expected_before[offset:offset + SECTOR] != expected[offset:offset + SECTOR]]
    sectors = sorted(sectors, key=lambda offset: (offset == 0, offset))
    plan = {
        "image_sha256": digest(image), "image_bytes": len(image),
        "factory_sha256": digest(backup), "expected_flash_sha256": digest(expected),
        "expected_before_sha256": digest(expected_before),
        "sectors_in_write_order": [f"0x{offset:05X}" for offset in sectors],
        "highest_changed_address": f"0x{len(image) - 1:05X}",
        "all_bytes_above_application_file_preserved": expected[len(image):] == backup[len(image):],
        "flash_status": "0x002C",
    }
    return expected_before, expected, sectors, plan


def read_sector(bridge, offset):
    return b"".join(bridge.read(address, BULK) for address in range(offset, offset + SECTOR, BULK))


def write_sector(bridge, offset, data):
    bridge.request(17, offset, SECTOR, payload=data)


def install(port, backup, expected, sectors, plan, report):
    with Bridge(port) as bridge:
        bridge.port.timeout = 18
        bridge.ping()
        target = bridge.attach([3], [921600], [32], [])
        report["target"] = target
        touched = []
        try:
            if (target["mcu_register_bytes"], target["jedec"], target["flash_bytes"], target["flash_status"]) != (
                "02 62 55", "eb 60 13", FLASH_BYTES, "0x002C"
            ):
                raise RuntimeError("Live MCU, JEDEC or protection status differs from the plan")
            print("Odczyt przed zapisem", flush=True)
            before = read_range(bridge, FLASH_BYTES, progress=True, block=BULK)
            report["live_before_sha256"] = digest(before)
            if before != backup:
                raise RuntimeError("Full live flash differs from the planned pre-install image")
            bridge.request(16, ENABLE)
            report["sectors_completed"] = []
            for offset in sectors:
                original = backup[offset:offset + SECTOR]
                replacement = expected[offset:offset + SECTOR]
                if read_sector(bridge, offset) != original:
                    raise RuntimeError(f"Live sector 0x{offset:05X} changed before programming")
                print(f"Zapis i odczyt kontrolny 0x{offset:05X}", flush=True)
                touched.append(offset)
                write_sector(bridge, offset, replacement)
                report["sectors_completed"].append(f"0x{offset:05X}")
            print("Pełny odczyt po zapisie przed startem etykiety", flush=True)
            after = read_range(bridge, FLASH_BYTES, progress=True, block=BULK)
            report["live_after_sha256"] = digest(after)
            if after != expected:
                raise RuntimeError("Full post-write flash differs from the plan")
            bridge.request(16, ENABLE)  # Rechecks chip, factory record and both status bytes.
            report["write_verified"] = report["live_after_sha256"] == plan["expected_flash_sha256"]
            if bridge.request(4) != b"\x07":
                raise RuntimeError("Application install verified but NRST release did not verify")
        except BaseException:
            if not report.get("write_verified") and touched:
                report["rollback"] = []
                try:
                    # Keep the CPU halted. Rewriting sector zero is always the last operation.
                    bridge.request(16, ENABLE)
                    for offset in sorted(touched, key=lambda value: (value == 0, value)):
                        original = backup[offset:offset + SECTOR]
                        current = read_sector(bridge, offset)
                        if current != read_sector(bridge, offset):
                            raise RuntimeError(f"Rollback reads disagree at 0x{offset:05X}")
                        if current != original:
                            write_sector(bridge, offset, original)
                        report["rollback"].append(f"0x{offset:05X}")
                    bridge.request(4)
                    report["rollback_verified"] = True
                except (OSError, RuntimeError) as error:
                    report["rollback_error"] = str(error)
            elif not touched:
                try:
                    bridge.request(4)
                except (OSError, RuntimeError) as error:
                    report["reset_error"] = str(error)
            raise


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--backup-dir", type=Path, required=True)
    parser.add_argument("--apply", metavar="EXPECTED_IMAGE_SHA256")
    parser.add_argument("--port", default="COM15")
    parser.add_argument("--report", type=Path)
    parser.add_argument("--previous-app", type=Path, help="Exact previous version for a verified in-place upgrade")
    args = parser.parse_args()
    report = {}
    try:
        if args.report and args.report.exists():
            parser.error("Use a new report path")
        backup, expected, sectors, plan = prepare(args.backup_dir, args.previous_app)
        report["plan"] = plan
        if args.apply:
            if not args.report:
                raise RuntimeError("An installation report path is required")
            if args.apply.lower() != plan["image_sha256"]:
                raise RuntimeError("Explicit image hash does not match the installation plan")
            install(args.port, backup, expected, sectors, plan, report)
    except (OSError, RuntimeError, KeyboardInterrupt) as error:
        report["error"] = str(error) or type(error).__name__
    output = json.dumps(report, indent=2) + "\n"
    if args.report:
        args.report.parent.mkdir(parents=True, exist_ok=True)
        with args.report.open("x", encoding="utf-8") as stream:
            stream.write(output)
    print(output, end="", flush=True)
    return int("error" in report)


if __name__ == "__main__":
    sys.exit(main())
