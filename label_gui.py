"""Windows desktop editor and BLE sender for the Hanshow 437 label."""

import asyncio
from dataclasses import dataclass
from pathlib import Path
import queue
import secrets
import struct
import threading
import tkinter as tk
from tkinter import filedialog, ttk
import zlib

from bleak import BleakClient, BleakScanner
from PIL import Image, ImageDraw, ImageFont, ImageOps, ImageTk


SIZE = (480, 176)
FRAME_BYTES = SIZE[0] * SIZE[1] // 4
COLOURS = ("#ffffff", "#111111", "#bf2e25", "#e9b523")
SERVICE = "48043700-7511-4c96-9d63-7b74aa5c915e"
RX = "48043701-7511-4c96-9d63-7b74aa5c915e"
STATUS = "48043702-7511-4c96-9d63-7b74aa5c915e"
IDLE, RECEIVING, QUEUED, DRAWING, SHOWN, ERROR = range(6)
ERRORS = {
    1: "Fabryczny rekord lub waveform nie pasuje do sterownika.",
    2: "Etykieta odrzuciła uszkodzoną lub niekompletną transmisję.",
    3: "Upłynął czas oczekiwania na dane.",
    0xE1: "Zegar panelu nie został uruchomiony.",
    0xE2: "Panel nie odpowiedział na pomiar temperatury.",
    0xE3: "Błąd konfiguracji sygnału danych panelu.",
    0xE4: "Temperatura panelu jest poza zakresem próby 15–30°C.",
    0xE5: "Brak poprawnego waveform dla temperatury panelu.",
    0xE6: "Panel nie potwierdził końca odświeżenia.",
}


def label_font(size):
    for name in ("C:/Windows/Fonts/segoeuib.ttf", "DejaVuSans-Bold.ttf"):
        try:
            return ImageFont.truetype(name, size)
        except OSError:
            continue
    return ImageFont.load_default(size=size)


def render_text(text, colour="#111111"):
    img = Image.new("RGB", SIZE, "white")
    drawer = ImageDraw.Draw(img)
    for size in range(60, 7, -2):
        font = label_font(size)
        lines = []
        for paragraph in text.strip().splitlines():
            line = ""
            for word in paragraph.split():
                candidate = f"{line} {word}" if line else word
                if line and drawer.textlength(candidate, font=font) > 444:
                    lines.append(line)
                    line = word
                else:
                    line = candidate
            lines.append(line)
        wrapped = "\n".join(lines)
        if not wrapped.strip():
            return img
        box = drawer.multiline_textbbox((0, 0), wrapped, font=font, spacing=5, align="center")
        if box[2] - box[0] <= 448 and box[3] - box[1] <= 148:
            x = (SIZE[0] - box[2] + box[0]) // 2 - box[0]
            y = (SIZE[1] - box[3] + box[1]) // 2 - box[1]
            drawer.multiline_text((x, y), wrapped, font=font, fill=colour, spacing=5, align="center")
            return img
    raise ValueError("Tekst jest za długi na ekran. Skróć go i spróbuj ponownie.")


def render_photo(path):
    with Image.open(path) as original:
        if original.width * original.height > 20_000_000:
            raise ValueError("Obraz może mieć najwyżej 20 milionów pikseli.")
        source = ImageOps.exif_transpose(original).convert("RGBA")
        fitted = ImageOps.contain(source, SIZE, Image.Resampling.LANCZOS)
    img = Image.new("RGB", SIZE, "white")
    img.paste(fitted, ((SIZE[0] - fitted.width) // 2, (SIZE[1] - fitted.height) // 2), fitted)
    return img


def quantize(img):
    palette = Image.new("P", (1, 1))
    colours = bytes.fromhex("FFFFFF111111BF2E25E9B523")
    palette.putpalette(colours * 64)
    return img.quantize(palette=palette, dither=Image.Dither.FLOYDSTEINBERG)


def pack_frame(preview, upside_down=False):
    if upside_down:
        preview = preview.transpose(Image.Transpose.ROTATE_180)
    scan = preview.transpose(Image.Transpose.ROTATE_90).transpose(Image.Transpose.FLIP_LEFT_RIGHT)
    values = scan.tobytes()
    if len(values) != FRAME_BYTES * 4:
        raise ValueError("Niepoprawny rozmiar obrazu etykiety.")
    return bytes(((a & 3) << 6) | ((b & 3) << 4) | ((c & 3) << 2) | (d & 3)
                 for a, b, c, d in zip(values[::4], values[1::4], values[2::4], values[3::4]))


def packets(frame):
    def repeat_at(position):
        last = min(len(frame), position + 256)
        end = position + 1
        while end < last and frame[end] == frame[position]:
            end += 1
        return end - position

    offset = 0
    while offset < len(frame):
        run = repeat_at(offset)
        if run >= 8:
            yield struct.pack("<BHHB", 4, offset, run, frame[offset]), offset + run
            offset += run
        else:
            end = offset + 1
            while end < min(offset + 17, len(frame)) and repeat_at(end) < 8:
                end += 1
            yield struct.pack("<BH", 2, offset) + frame[offset:end], end
            offset = end


@dataclass
class TagStatus:
    state: int
    error: int
    size: int
    transaction: int

    @classmethod
    async def read(cls, client):
        raw = await client.read_gatt_char(STATUS)
        if len(raw) != 8 or raw[0] != 1:
            raise RuntimeError("Niepoprawna odpowiedź etykiety.")
        return cls(raw[1], raw[2], int.from_bytes(raw[3:5], "little"), int.from_bytes(raw[5:7], "little"))


async def find_tag():
    devices = await BleakScanner.discover(timeout=12, return_adv=True)
    candidates = [dev for dev, adv in devices.values() if SERVICE in adv.service_uuids]
    if len(candidates) != 1:
        if candidates:
            raise RuntimeError("Wykryto kilka etykiet Hanshow-437. Włącz tylko etykietę, do której wysyłasz.")
        raise RuntimeError("Nie znaleziono Hanshow-437. Sprawdź zasilanie etykiety i Bluetooth w Windows.")
    return candidates[0]


async def upload_frame(frame, progress):
    if len(frame) != FRAME_BYTES:
        raise ValueError("Niepoprawny rozmiar ramki.")
    progress("Szukam etykiety przez Bluetooth…", 0)
    device = await find_tag()
    async with BleakClient(device, timeout=15, services=[SERVICE], winrt={"use_cached_services": False}) as client:
        previous = await TagStatus.read(client)
        if previous.state in (QUEUED, DRAWING):
            raise RuntimeError("Etykieta kończy poprzednie odświeżenie.")
        if previous.error == 1:
            raise RuntimeError(ERRORS[1])
        transaction = secrets.randbelow(65536)
        await client.write_gatt_char(RX, struct.pack("<BHI", 1, transaction, zlib.crc32(frame)), response=True)
        state = await TagStatus.read(client)
        if state.state != RECEIVING or state.transaction != transaction:
            raise RuntimeError(ERRORS.get(state.error, "Etykieta nie rozpoczęła odbioru."))
        for packet, sent in packets(frame):
            await client.write_gatt_char(RX, packet, response=True)
            progress(f"Wysyłanie {sent * 100 // FRAME_BYTES}%", sent * 100 / FRAME_BYTES)
        await client.write_gatt_char(RX, struct.pack("<BH", 3, transaction), response=True)
        deadline = asyncio.get_running_loop().time() + 110
        while asyncio.get_running_loop().time() < deadline:
            state = await TagStatus.read(client)
            if state.transaction != transaction:
                raise RuntimeError("Identyfikator transmisji zmienił się w trakcie odświeżania.")
            if state.state == SHOWN and state.size == FRAME_BYTES:
                progress("Etykieta potwierdziła odświeżenie.", 100)
                return
            if state.state == ERROR:
                raise RuntimeError(ERRORS.get(state.error, f"Błąd etykiety 0x{state.error:02X}."))
            progress("Etykieta odświeża ekran…", 100)
            await asyncio.sleep(1)
        raise RuntimeError("Etykieta nie potwierdziła odświeżenia w wyznaczonym czasie.")


class Editor:
    def __init__(self, root):
        self.root = root
        self.events = queue.SimpleQueue()
        self.photo = None
        self.preview = quantize(Image.new("RGB", SIZE, "white"))
        self.colour = tk.StringVar(value="Czarny")
        self.flip = tk.BooleanVar()
        self.status = tk.StringVar(value="Gotowe do wysłania")
        root.title("Hanshow 437 — edytor etykiety")
        root.geometry("760x550")
        root.minsize(560, 520)
        root.configure(bg="#eef1f4")
        style = ttk.Style()
        style.theme_use("clam")
        style.configure("TFrame", background="#eef1f4")
        style.configure("TLabel", background="#eef1f4", foreground="#152232", font=("Segoe UI", 10))
        style.configure("Title.TLabel", font=("Segoe UI", 19, "bold"))
        style.configure("TCheckbutton", background="#eef1f4", foreground="#152232")
        style.configure("TButton", padding=(10, 7), font=("Segoe UI", 10))
        style.configure("Send.TButton", background="#155e59", foreground="white", font=("Segoe UI", 11, "bold"))
        style.map("Send.TButton", background=[("active", "#24746d"), ("disabled", "#687a79")])

        shell = ttk.Frame(root, padding=22)
        shell.pack(fill="both", expand=True)
        ttk.Label(shell, text="Hanshow 437", style="Title.TLabel").pack(anchor="w")
        self.tabs = ttk.Notebook(shell)
        self.tabs.pack(fill="x", pady=(13, 12))
        text_tab = ttk.Frame(self.tabs, padding=9)
        photo_tab = ttk.Frame(self.tabs, padding=9)
        self.tabs.add(text_tab, text=" Tekst ")
        self.tabs.add(photo_tab, text=" Zdjęcie ")
        self.text = tk.Text(text_tab, height=3, wrap="word", font=("Segoe UI", 12), borderwidth=0, padx=8, pady=7)
        self.text.pack(side="left", fill="both", expand=True, padx=(0, 10))
        colours = ttk.Combobox(text_tab, state="readonly", textvariable=self.colour, width=9,
                               values=("Czarny", "Czerwony", "Żółty"))
        colours.pack(side="right", anchor="n")
        ttk.Button(photo_tab, text="Wybierz zdjęcie…", command=self.choose_photo).pack(side="left", padx=(0, 10))
        self.filename = ttk.Label(photo_tab, text="Brak wybranego pliku")
        self.filename.pack(side="left", fill="x", expand=True)

        canvas = tk.Frame(shell, bg="#263743", padx=10, pady=10)
        canvas.pack(fill="x")
        self.screen = tk.Label(canvas, bg="#ffffff", padx=0, pady=0, borderwidth=0)
        self.screen.pack()
        bar = ttk.Frame(shell)
        bar.pack(fill="x", pady=(12, 8))
        ttk.Checkbutton(bar, text="Obróć obraz o 180°", variable=self.flip).pack(side="left")
        self.send = ttk.Button(bar, text="Wyślij przez Bluetooth", style="Send.TButton", command=self.send_frame)
        self.send.pack(side="right")
        self.meter = ttk.Progressbar(shell, maximum=100)
        self.meter.pack(fill="x", pady=(2, 8))
        ttk.Label(shell, textvariable=self.status, wraplength=600).pack(anchor="w")

        self.text.bind("<<Modified>>", self.text_changed)
        self.tabs.bind("<<NotebookTabChanged>>", self.preview_changed)
        colours.bind("<<ComboboxSelected>>", self.preview_changed)
        self.flip.trace_add("write", self.preview_changed)
        self.preview_changed()
        root.after(100, self.process_events)

    def text_changed(self, _event):
        if self.text.edit_modified():
            self.text.edit_modified(False)
            self.preview_changed()

    def choose_photo(self):
        name = filedialog.askopenfilename(filetypes=[("Zdjęcia", "*.png *.jpg *.jpeg *.webp *.bmp *.gif *.tif *.tiff"),
                                                     ("Wszystkie pliki", "*.*")])
        if not name:
            return
        try:
            self.photo = render_photo(name)
            self.filename.config(text=Path(name).name)
            self.preview_changed()
        except OSError as error:
            self.status.set(f"Nie można otworzyć obrazu. {error}")

    def preview_changed(self, *_args):
        try:
            if self.tabs.index("current") == 0:
                shade = COLOURS[("", "Czarny", "Czerwony", "Żółty").index(self.colour.get())]
                image = render_text(self.text.get("1.0", "end"), shade)
            else:
                image = self.photo or Image.new("RGB", SIZE, "white")
            self.preview = quantize(image)
            display = self.preview.transpose(Image.Transpose.ROTATE_180) if self.flip.get() else self.preview
            self.photo_image = ImageTk.PhotoImage(display)
            self.screen.configure(image=self.photo_image)
            self.preview_valid = True
        except ValueError as error:
            self.preview_valid = False
            self.status.set(str(error))

    def send_frame(self):
        if not self.preview_valid:
            return
        if self.tabs.index("current") == 1 and self.photo is None:
            self.status.set("Najpierw wybierz zdjęcie.")
            return
        frame = pack_frame(self.preview, self.flip.get())
        self.send.state(["disabled"])
        self.meter["value"] = 0
        self.status.set("Szukam etykiety przez Bluetooth…")
        threading.Thread(target=self.send_in_background, args=(frame,), daemon=True).start()

    def send_in_background(self, frame):
        try:
            asyncio.run(upload_frame(frame, lambda message, value: self.events.put((message, value, False))))
        except Exception as error:
            self.events.put((str(error), None, False))
        finally:
            self.events.put((None, None, True))

    def process_events(self):
        while not self.events.empty():
            message, percent, finished = self.events.get_nowait()
            if message is not None:
                self.status.set(message)
            if percent is not None:
                self.meter["value"] = percent
            if finished:
                self.send.state(["!disabled"])
        self.root.after(100, self.process_events)


if __name__ == "__main__":
    root = tk.Tk()
    Editor(root)
    root.mainloop()
