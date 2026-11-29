#!/usr/bin/env python3
"""Read a local Hanshow tag through the ESP8266 SWS programmer."""

import argparse
import binascii
import hashlib
from getpass import json
from pathlib import Path
import struct
import sys
import time

import serial
from serial.tools import list_ports


BAUDS = (921600, 460800, 1500000, 2000000)
STAGES = ("argument", "SWS line", "NRST", "SWS divider", "CPU halt", "MCU ID", "JEDEC", "status")
STATUS = (
    "OK", "invalid request", "no active tag", "SWS line test failed",
    "GPIO12 did not see the request", "no tag reply after the request",
    "SWS rising edge timed out", "SWS falling edge timed out", "invalid SWS stop pulse",
    "SWS divider read differs", "CPU halt did not verify", "invalid or inconsistent ID",
    "NRST did not go low and return high", "flash range outside the detected capacity", "Wi-Fi still enabled",
    "flash stayed busy", "flash protection or write enable differs", "sector readback differs",
)
BLOCK = 256
BULK = 4 * BLOCK


def crc(data):
    return binascii.crc_hqx(data, 0xFFFF)


def digest(data):
    return hashlib.sha256(data).hexdigest()


def blank(data):
    return data == b"\x00" * len(data) or data == b"\xff" * len(data)


class Bridge:
    def __init__(self, port):
        self.port = serial.Serial(baudrate=460800, timeout=2, write_timeout=2)
        self.port.port = port
        self.port.dtr = False
        self.port.rts = False

    def __enter__(self):
        self.port.open()
        time.sleep(0.25)
        self.port.reset_input_buffer()
        return self

    def __exit__(self, *exc):
        self.port.close()

    def exact(self, count):
        reply = self.port.read(count)
        if len(reply) != count:
            raise RuntimeError(f"COM reply timed out ({len(reply)}/{count} bytes)")
        return reply

    def request(self, opcode, argument=0, count=0, *, diagnostic=False, payload=b""):
        body = struct.pack("<BIH", opcode, argument, count)
        request = b"\xa5\x5a" + body + struct.pack("<H", crc(body))
        if payload:
            request += payload + struct.pack("<H", crc(payload))
        self.port.write(request)
        if self.exact(2) != b"\x5a\xa5":
            raise RuntimeError("Invalid COM reply prefix")
        header = self.exact(4)
        response, status, length = struct.unpack("<BBH", header)
        if response != opcode or length > (BULK if opcode == 9 else BLOCK) or status >= len(STATUS):
            raise RuntimeError("Invalid COM reply header")
        data = self.exact(length)
        if self.exact(2) != struct.pack("<H", crc(header + data)):
            raise RuntimeError("COM reply CRC mismatch")
        if diagnostic:
            return status, data
        if status:
            raise RuntimeError(STATUS[status])
        return data

    def ping(self):
        data = self.request(1)
        if data != b"ESWS\x01\xa0\x00":
            raise RuntimeError(f"Unexpected programmer protocol, CPU rate or Wi-Fi mode: {data.hex()}")
        return {"protocol": data[4], "esp_cpu_mhz": data[5], "esp_wifi_mode": data[6]}

    def read(self, offset, size):
        try:
            data = self.request(3 if size <= BLOCK else 9, offset, size)
            if len(data) != size:
                raise RuntimeError("short data block")
        except RuntimeError as error:
            raise RuntimeError(f"Flash address 0x{offset:06X}: {error}") from error
        return data

    def attach(self, widths, bauds, clocks, attempts):
        for width in widths:
            for index, baud in enumerate(BAUDS):
                if baud not in bauds:
                    continue
                for clock in clocks:
                    if round(clock * 2_000_000 / baud) > 127:
                        continue
                    arg = width | (index << 8) | (clock << 16)
                    status, data = self.request(2, arg, diagnostic=True)
                    if len(data) != 10 or data[9] >= len(STAGES):
                        raise RuntimeError("Invalid attach reply")
                    info = dict(sws_address_bytes=width, sws_uart_equivalent_baud=baud,
                                divider_clock_setting_mhz=clock, divider=data[8], stage=STAGES[data[9]],
                                result=STATUS[status])
                    if status == 9:
                        info["divider_read"] = data[0]
                    if status == 12:
                        info["nrst_initial_high"] = bool(data[0] & 1)
                        info["nrst_assertion_low"] = bool(data[0] & 2)
                        info["nrst_release_high"] = bool(data[0] & 4)
                    if data[9] >= 6:
                        info["mcu_register_bytes"] = data[:3].hex(" ")
                    if data[9] >= 7:
                        info["jedec"] = data[3:6].hex(" ")
                    attempts.append(info)
                    print(json.dumps(info), flush=True)
                    if status == 0:
                        return dict(info, mcu_id=f"0x{int.from_bytes(data[1:3], 'little'):04X}",
                                    flash_status=f"0x{int.from_bytes(data[6:8], 'little'):04X}",
                                    flash_bytes=1 << data[5])
                    if status in (3, 12):
                        raise RuntimeError(STATUS[status])
        raise RuntimeError("No timing and address-width combination passed SWS identification")


def inspect_factory(data):
    if len(data) != 0x80000:
        return {"status": "437Q-N inspection requires a full 512 KiB dump"}
    record = data[0x7E000:0x7E000 + 92]
    width, height, diagonal = struct.unpack_from("<HHH", record, 0x12)
    waveform = data[0x78000:0x7B000]
    expected = int.from_bytes(waveform[:2], "little")
    calculated = binascii.crc_hqx(waveform[2:], 0x1D0F)
    # badge437 documents S437 as a controller family. Size/code alone do not identify it.
    return {
        "factory_record_sha256": digest(record),
        "factory_signature": record[:2].hex(" "),
        "factory_revision_byte_2e": f"0x{record[0x2E]:02X}",
        "model_code": f"0x{record[0x2F]:02X}", "panel_scan_width": width,
        "panel_scan_height": height, "diagonal_code": diagonal,
        "matches_437q_n_record_fields": (width, height, diagonal, record[0x2F]) == (176, 480, 437, 0x2B),
        "s437_marker_found_in_dump": b"S437" in data,
        "waveform_start": "0x78000", "waveform_bytes": len(waveform),
        "waveform_sha256": digest(waveform), "crc_stored": f"0x{expected:04X}",
        "crc_calculated": f"0x{calculated:04X}", "waveform_crc_valid": expected == calculated and not blank(waveform),
        "badge437_pcb_33_compatibility": "unconfirmed",
    }


def read_range(bridge, size, *, progress=False, block=BLOCK):
    data = bytearray()
    for offset in range(0, size, block):
        data.extend(bridge.read(offset, min(block, size - offset)))
        if progress and len(data) % 0x10000 == 0:
            print(f"  {len(data):,}/{size:,}", flush=True)
    return bytes(data)


def run(args, report, output):
    with Bridge(args.port) as bridge:
        report["programmer"] = bridge.ping()
        lines = bridge.request(5)
        if len(lines) != 1:
            raise RuntimeError("Invalid SWS line-test reply")
        report["lines"] = {key: bool(lines[0] & (1 << bit)) for bit, key in enumerate(
            ("sws_idle_high", "sws_sense_follows_output_low", "sws_recovers_high", "nrst_initial_high"))}
        print(json.dumps(report["lines"]), flush=True)
        if args.action == "link":
            if not all(report["lines"].values()):
                raise RuntimeError("SWS or NRST line check failed")
            return
        if args.action == "trace-lines":
            sample_names = ("idle", "low_8us", "low_100us", "released", "sense_floating_idle",
                            "sense_floating_low", "pullup_restored", "nrst_held", "nrst_held_drive_low",
                            "after_reset_release")
            data = bridge.request(10)
            if len(data) != len(sample_names):
                raise RuntimeError("Invalid SWS trace reply")
            report["line_trace"] = {
                step: {pin: bool(value & (1 << i)) for i, pin in enumerate(("gpio13_tx", "gpio12_rx", "gpio5_nrst"))}
                for step, value in zip(sample_names, data)
            }
            return
        report["attempts"] = []
        info = bridge.attach(args.width or [3, 2], args.sws_baud or BAUDS,
                             args.clock or [24, 16, 32, 48], report["attempts"])
        report["tag"] = info
        if args.action in ("ram-test", "panel-test", "white-test"):
            opcode = {"ram-test": 6, "panel-test": 7, "white-test": 8}[args.action]
            if opcode == 8:
                bridge.port.timeout = 110
            status, data = bridge.request(opcode, diagnostic=True)
            report["test"] = {"transport": STATUS[status], "response_hex": data.hex()}
            if status or data[-1:] != b"\x07":
                raise RuntimeError("Diagnostic or return to stock firmware did not verify")
            if opcode == 6:
                if data != b"\x04\x35\xa7\x07":
                    raise RuntimeError("SRAM marker did not verify")
                return
            if len(data) != 10 or data[0] != 3:
                raise RuntimeError("Unexpected panel diagnostic response")
            report["test"]["panel_result"] = f"0x{data[1]:02X}"
            if data[1] != 0xA7:
                raise RuntimeError("Panel probe did not complete")
            temperature = int.from_bytes(data[5:6], "little", signed=True) + data[6] / 256
            report["test"].update(busy_idle_before=bool(data[2]), busy_asserted=bool(data[3]),
                                  busy_released=bool(data[4]), temperature_c=temperature,
                                  completed_draw_passes=data[8])
            if not data[3] or not data[4] or not -10 <= temperature <= 50:
                raise RuntimeError("Panel response did not verify")
            if opcode == 8 and data[8] != 2:
                raise RuntimeError("White refresh did not complete both passes")
            return
        try:
            sample_a = read_range(bridge, 4096)
            sample_b = read_range(bridge, 4096)
            if sample_a != sample_b or blank(sample_a):
                raise RuntimeError("First two 4 KiB flash reads differ or are blank")
            report["sample_sha256"] = digest(sample_a)
            if args.action == "probe":
                return
            report["backups"] = []
            captures = []
            for index in (1, 2):
                print(f"Capture {index}/2", flush=True)
                data = read_range(bridge, info["flash_bytes"], progress=True)
                if blank(data) or data[:4096] != sample_a:
                    raise RuntimeError(f"Capture {index} disagrees with the verified sample")
                path = output / f"factory_backup_{index}.bin"
                with path.open("xb") as stream:
                    stream.write(data)
                captures.append(path.read_bytes())
                report["backups"].append({"file": path.name, "size": len(data), "sha256": digest(captures[-1])})
            if captures[0] != captures[1]:
                offset = next(i for i, (a, b) in enumerate(zip(*captures)) if a != b)
                raise RuntimeError(f"Full backups differ, first at 0x{offset:06X}")
            report["factory"] = inspect_factory(captures[0])
        finally:
            if sys.exc_info()[0] is None:
                bridge.request(4)
                report["nrst_pulse_verified"] = True
            else:
                try:
                    bridge.request(4)
                    report["nrst_pulse_verified"] = True
                except (RuntimeError, OSError) as error:
                    report["nrst_cleanup_error"] = str(error)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=("ports", "link", "trace-lines", "probe", "backup", "ram-test", "panel-test", "white-test"))
    parser.add_argument("--port", default="COM15")
    parser.add_argument("--width", type=int, choices=(2, 3), action="append")
    parser.add_argument("--sws-baud", type=int, choices=BAUDS, action="append")
    parser.add_argument("--clock", type=int, choices=(16, 24, 32, 48), action="append")
    parser.add_argument("--output", type=Path, help="New directory for capture and JSON report")
    args = parser.parse_args()
    if args.action == "ports":
        for port in sorted(list_ports.comports()):
            print(f"{port.device}  {port.description}  {port.hwid}")
        return 0
    if args.action == "backup" and args.output is None:
        parser.error("backup requires --output")
    if args.output is not None:
        args.output.mkdir(parents=True, exist_ok=False)
    report = {"port": args.port, "action": args.action, "verified": False}
    try:
        run(args, report, args.output)
        report["verified"] = True
    except (RuntimeError, OSError, KeyboardInterrupt) as error:
        report["error"] = str(error) or type(error).__name__
    finally:
        content = json.dumps(report, indent=2) + "\n"
        if args.output is not None:
            (args.output / "readback.json").write_text(content, encoding="utf-8")
        print(content, end="", flush=True)
    return 0 if report["verified"] else 1


if __name__ == "__main__":
    sys.exit(main())
