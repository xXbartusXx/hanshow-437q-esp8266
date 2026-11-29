"""Windows setup and launcher for the 437Q-N project."""

import argparse
from datetime import datetime
import hashlib
import importlib.metadata
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
from urllib.request import urlopen
import zipfile


ROOT = Path(__file__).resolve().parent
SDK_COMMIT = "903fd6174e858d5fdd70c7ad66cbce14c06c29f8"
SDK_URL = f"https://codeload.github.com/atc1441/ATC_TLSR_Paper/zip/{SDK_COMMIT}"
SDK_SHA = "19b6843c0e735ae020503523d1241972bd3fe297a568c2085209280ca1fcba35"
TOOLS_URL = "https://doc.telink-semi.cn/tools/vsc/windows/toolchains/tc32_130_Windows.tar.xz"
TOOLS_SHA = "f1763ed4a212000dd0b585fc718a7a602bbe059638b13cc7bb0c8b4e189ee620"


def python(*args):
    subprocess.run([sys.executable, *map(str, args)], cwd=ROOT, check=True)


def dependencies(*, programmer=False):
    requirements = (ROOT / "requirements.txt").read_text().splitlines()
    if programmer:
        requirements += ["platformio==6.1.19", "esptool==5.2.0"]
    pending = []
    for requirement in requirements:
        package, version = requirement.split("==")
        try:
            if importlib.metadata.version(package) == version:
                continue
        except importlib.metadata.PackageNotFoundError:
            pass
        pending.append(requirement)
    if pending:
        python("-m", "pip", "install", *pending)


def download(url, output, checksum):
    cache = ROOT / ".local" / "downloads" / url.rsplit("/", 1)[-1]
    if cache.is_file():
        print(f"Używam lokalnego archiwum {cache.name}", flush=True)
        shutil.copyfile(cache, output)
    else:
        print(f"Pobieram {url}", flush=True)
        curl = shutil.which("curl.exe")
        try:
            if curl:
                subprocess.run([curl, "--fail", "--location", "--retry", "2", "--retry-max-time", "2400",
                                "--connect-timeout", "20", "--speed-limit", "512", "--speed-time", "60",
                                "--max-time", "1800", "--output", str(output), url], check=True)
            else:
                with urlopen(url, timeout=90) as response, output.open("wb") as stream:
                    shutil.copyfileobj(response, stream)
        except (OSError, subprocess.CalledProcessError) as error:
            raise RuntimeError(f"Pobierz {url} i połóż plik w {cache}, a następnie ponów instalację.") from error
    with output.open("rb") as stream:
        if hashlib.file_digest(stream, "sha256").hexdigest() != checksum:
            raise RuntimeError(f"Suma SHA-256 pobranego archiwum nie pasuje ({output.name}).")


def build_tools():
    ref = ROOT / "references" / "ATC_TLSR_Paper"
    tc32 = ROOT / ".pio" / "telink-tc32"
    tar = shutil.which("tar.exe") if not tc32.exists() else None
    if not tc32.exists() and not tar:
        raise RuntimeError("Do wypakowania kompilatora potrzebny jest systemowy tar.exe.")
    with tempfile.TemporaryDirectory(dir=ROOT) as temporary:
        temp = Path(temporary)
        if not ref.exists():
            archive = temp / "sdk.zip"
            download(SDK_URL, archive, SDK_SHA)
            with zipfile.ZipFile(archive) as files:
                files.extractall(temp)
            ref.parent.mkdir(exist_ok=True)
            (temp / f"ATC_TLSR_Paper-{SDK_COMMIT}").rename(ref)
        if not tc32.exists():
            archive = temp / "tc32.tar.xz"
            download(TOOLS_URL, archive, TOOLS_SHA)
            unpacked = temp / "tools"
            unpacked.mkdir()
            subprocess.run([tar, "-xf", str(archive), "-C", str(unpacked)], check=True)
            tc32.parent.mkdir(exist_ok=True)
            unpacked.rename(tc32)
    if not (tc32 / "tc32/bin/tc32-elf-gcc.exe").is_file() or not (ref / "Firmware/make").is_dir():
        raise RuntimeError("Brak kompletnych narzędzi TC32 lub przypiętego SDK.")


def choose_port():
    from serial.tools import list_ports

    usb_ports = {port.device.upper(): port.description for port in list_ports.comports() if port.vid is not None}
    if not usb_ports:
        raise RuntimeError("Brak portu USB–COM. Podłącz ESP8266 kablem z transmisją danych.")
    for name, description in sorted(usb_ports.items()):
        print(f"{name}   {description}")
    default = next(iter(usb_ports)) if len(usb_ports) == 1 else ""
    port = input(f"Port ESP8266{f' [{default}]' if default else ''}: ").strip().upper() or default
    if port not in usb_ports or not re.fullmatch(r"COM[1-9][0-9]*", port):
        raise RuntimeError("Wybierz jeden z wykrytych portów USB–COM.")
    return port


def probe_esp(port):
    python("-m", "esptool", "--chip", "esp8266", "--port", port, "--no-stub", "read-mac")


def install():
    dependencies(programmer=True)
    port = choose_port()
    probe_esp(port)
    if input(f"Wpisz ESP, aby zastąpić firmware ESP8266 na {port}: ").strip().upper() != "ESP":
        return
    python("-m", "platformio", "run", "-e", "esp8266_sws", "-t", "upload", "--upload-port", port)
    print("Programator ESP8266 gotowy. Jeśli etykieta już działa przez BLE, możesz od razu otworzyć panel.")
    if input("Aby przygotować instalację w etykiecie, wpisz nadruk HSEL4Q_04_37M_33: ").strip().upper() != "HSEL4Q_04_37M_33":
        return
    capture = ROOT / ".local" / "captures" / datetime.now().strftime("%Y%m%d-%H%M%S-%f")
    python("hanshow.py", "backup", "--port", port, "--width", 3, "--sws-baud", 921600, "--clock", 32, "--output", capture)
    from flash_install import matches_board

    matches_board((capture / "factory_backup_1.bin").read_bytes())
    build_tools()
    python("tag/build.py", "--backup-dir", capture)
    plan_path = capture / "install-plan.json"
    python("flash_install.py", "--backup-dir", capture, "--port", port, "--report", plan_path)
    plan = json.loads(plan_path.read_text(encoding="utf-8"))["plan"]
    if not plan["sectors_in_write_order"]:
        print("Aplikacja już jest w etykiecie.")
        return
    print(f"Kopie i plan zapisano w {capture}")
    if input("Wpisz ZAPISZ, aby zapisać powyższe sektory aplikacji w Hanshow: ").strip().upper() != "ZAPISZ":
        return
    python("flash_install.py", "--backup-dir", capture, "--port", port, "--apply", plan["image_sha256"],
           "--report", capture / "install-result.json")
    print("Zapis zweryfikowany. Możesz odpiąć przewody SWS i NRST od etykiety.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=("setup", "panel", "api"), nargs="?")
    args = parser.parse_args()
    mode = args.mode
    if not mode:
        print("1  Zainstaluj lub zaktualizuj programator i otwórz panel\n2  Otwórz panel\n3  Uruchom samo API")
        mode = {"1": "setup", "2": "panel", "3": "api"}.get(input("Wybór [2]: ").strip() or "2")
        if not mode:
            raise RuntimeError("Wybierz 1, 2 lub 3.")
    if mode == "setup":
        install()
    dependencies()
    python("serve.py", *("--open",) if mode != "api" else ())


if __name__ == "__main__":
    try:
        main()
    except (OSError, RuntimeError, subprocess.CalledProcessError) as error:
        sys.exit(str(error))
