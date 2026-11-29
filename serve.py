"""Local web panel and HTTP API for a BLE-enabled Hanshow 437Q-N."""

import argparse
import asyncio
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from io import BytesIO
import json
from pathlib import Path
from threading import Lock, Thread, Timer
from time import monotonic
from urllib.parse import parse_qs, urlsplit
from uuid import uuid4
import webbrowser

from PIL import Image

from label_gui import COLOURS, pack_frame, quantize, render_photo, render_text, upload_frame


MAX_BYTES = 8 * 1024 * 1024
TEXT_COLORS = dict(zip(("black", "red", "yellow"), COLOURS[1:]))
PAGE = Path(__file__).with_name("panel.html").read_bytes()


class Jobs:
    def __init__(self):
        self.lock = Lock()
        self.job = None

    def status(self):
        with self.lock:
            if self.job is None:
                return {"state": "idle"}
            end = self.job.get("finished", monotonic())
            return dict(self.job, elapsed_seconds=round(end - self.job["started"], 1))

    def start(self, frame):
        with self.lock:
            if self.job and self.job["state"] == "sending":
                return None
            job_id = uuid4().hex
            self.job = dict(id=job_id, state="sending", progress=0, message="Łączenie z etykietą…", started=monotonic())
        Thread(target=self.run, args=(frame,), daemon=True).start()
        return job_id

    def update(self, **fields):
        with self.lock:
            self.job.update(fields)

    def run(self, frame):
        def progress(message, percent):
            self.update(message=message, progress=round(percent, 1))

        try:
            asyncio.run(upload_frame(frame, progress))
        except TimeoutError:
            self.update(state="error", message="Bluetooth nie odpowiedział. Sprawdź zasilanie etykiety i zakończ inne połączenie z nią.",
                        finished=monotonic())
        except Exception as error:
            self.update(state="error", message=str(error) or type(error).__name__, finished=monotonic())
        else:
            self.update(state="shown", progress=100, message="Etykieta potwierdziła odświeżenie.", finished=monotonic())


class PanelServer(ThreadingHTTPServer):
    def __init__(self, port):
        super().__init__(("127.0.0.1", port), PanelHandler)
        self.jobs = Jobs()


class PanelHandler(BaseHTTPRequestHandler):
    timeout = 20

    def send_data(self, status, mime, data):
        self.send_response(status)
        self.send_header("Content-Type", mime)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("X-Content-Type-Options", "nosniff")
        self.end_headers()
        self.wfile.write(data)

    def reply(self, status, data):
        self.send_data(status, "application/json; charset=utf-8", json.dumps(data, ensure_ascii=False).encode())

    def local_request(self):
        port = self.server.server_port
        allowed = {f"127.0.0.1:{port}", f"localhost:{port}"}
        host, origin = self.headers.get("Host"), self.headers.get("Origin")
        if host in allowed and (origin is None or origin == f"http://{host}"):
            return True
        self.reply(403, {"error": "Panel akceptuje tylko żądania lokalne."})
        return False

    def do_GET(self):
        if not self.local_request():
            return
        path = urlsplit(self.path).path
        if path == "/":
            self.send_data(200, "text/html; charset=utf-8", PAGE)
        elif path == "/api/status":
            current = self.server.jobs.status()
            current.pop("started", None)
            current.pop("finished", None)
            self.reply(200, current)
        else:
            self.reply(404, {"error": "Nieznany adres."})

    def do_POST(self):
        if not self.local_request():
            return
        url = urlsplit(self.path)
        path = url.path
        if path not in ("/api/text", "/api/image", "/api/preview/text", "/api/preview/image"):
            self.reply(404, {"error": "Nieznany adres."})
            return
        try:
            size = int(self.headers.get("Content-Length", "0"))
        except ValueError:
            size = 0
        if not 0 < size <= (4096 if path.endswith("/text") else MAX_BYTES):
            self.reply(413, {"error": "Brak danych lub przekroczony rozmiar żądania."})
            return
        mime = self.headers.get_content_type()
        is_text = path.endswith("/text")
        if (is_text and mime != "application/json") or (not is_text and mime not in {"image/jpeg", "image/png", "image/webp"}):
            self.reply(415, {"error": "Oczekiwany JSON dla tekstu lub PNG/JPEG/WebP dla obrazu."})
            return
        try:
            body = self.rfile.read(size)
            if len(body) != size:
                raise ValueError("Przerwane przesyłanie danych.")
            if is_text:
                request = json.loads(body)
                if not isinstance(request, dict) or not isinstance(request.get("text"), str):
                    raise ValueError("Pole text musi być napisem.")
                color = request.get("color", "black")
                if not isinstance(color, str) or color not in TEXT_COLORS:
                    raise ValueError("Dostępne kolory tekstu to black, red i yellow.")
                rotate = request.get("rotate180", False)
                if not isinstance(rotate, bool):
                    raise ValueError("Pole rotate180 przyjmuje true albo false.")
                preview = quantize(render_text(request["text"], TEXT_COLORS[color]))
            else:
                rotate = parse_qs(url.query).get("rotate180") == ["1"]
                preview = quantize(render_photo(BytesIO(body)))
        except (ValueError, OSError, Image.DecompressionBombError) as error:
            self.reply(400, {"error": str(error)})
            return
        if path.startswith("/api/preview/"):
            if rotate:
                preview = preview.transpose(Image.Transpose.ROTATE_180)
            image = BytesIO()
            preview.save(image, "PNG")
            self.send_data(200, "image/png", image.getvalue())
            return
        job_id = self.server.jobs.start(pack_frame(preview, rotate))
        if job_id is None:
            self.reply(409, {"error": "Poprzednie wysyłanie wciąż trwa."})
        else:
            self.reply(202, {"id": job_id, "state": "sending", "status_url": "/api/status"})


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=int, default=8765)
    parser.add_argument("--open", action="store_true")
    args = parser.parse_args()
    with PanelServer(args.port) as server:
        url = f"http://127.0.0.1:{server.server_port}"
        print(f"Hanshow 437 · {url}", flush=True)
        if args.open:
            Timer(0.3, webbrowser.open, args=(url,)).start()
        try:
            server.serve_forever()
        except KeyboardInterrupt:
            pass


if __name__ == "__main__":
    main()
