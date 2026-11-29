# Hanshow 437Q-N z ESP8266

Wyświetlaj zdjęcia i tekst na czterokolorowej etykiecie **Hanshow Nebular Pro 437Q-N, PCB `HSEL4Q_04_37M_33`, 480 × 176**. ESP8266 pod USB programuje etykietę przez SWS. Po instalacji lokalny panel Windows wysyła obrazy bezpośrednio do etykiety przez Bluetooth LE. ESP8266 można wtedy odłączyć. Projekt działa z adapterem BLE w komputerze i nie wymaga Atom Echo ani stacji bazowej.

## Podłączenie

Wersja sprawdzona na ESP8266 NodeMCU z konwerterem CH340. Złącza na innych płytkach opisane jako `D1`, `D6` i `D7` potwierdź według numerów GPIO. Wykonaj połączenia przy odłączonym zasilaniu. Etykietę zasil z jej baterii 3 V, ESP8266 z USB.

| ESP8266 | Hanshow `_33` |
| --- | --- |
| `D7` / `GPIO13` → rezystor 1 kΩ | `SWS` |
| `D6` / `GPIO12` bezpośrednio | ten sam `SWS` |
| `D1` / `GPIO5` | `NRST` procesora |
| `GND` | `GND` i minus baterii |
| `3V3`, `VIN`, `TX`, `RX` | zostaw rozłączone, tak samo jak `VCC`, `TX`, `RX` etykiety |

```text
ESP8266                           Hanshow 437Q-N
D7 / GPIO13 ──[ 1 kΩ ]──┐
D6 / GPIO12 ────────────┴─────── SWS
D1 / GPIO5  ──────────────────── NRST
GND          ──────────────────── GND / minus baterii
USB → komputer                    bateria 3 V → Hanshow
```

`NRST` to reset procesora na złączu serwisowym. `RST` obok taśmy dotyczy panelu i nie jest potrzebny do programowania. Programator steruje `NRST` w trybie otwartego drenu.

## Windows 10 / 11

1. Pobierz repozytorium jako ZIP i rozpakuj. Zainstaluj [Python 3.11](https://www.python.org/downloads/windows/), jeśli go brakuje. Podłącz ESP8266. Włącz Bluetooth w Windows.
2. Dwukrotnie kliknij **`Start.bat`** i wybierz **1**. Skrypt tworzy własne środowisko, dobiera port COM, identyfikuje ESP8266 i po potwierdzeniu zastępuje jego dotychczasowy program.
3. Jeśli etykieta pracuje już z `Hanshow-437`, możesz przejść do panelu. Przy pierwszej instalacji aplikacji wpisz nadruk płytki, gdy skrypt o to poprosi. Skrypt wykonuje dwa pełne odczyty, sprawdza ich zgodność i sprawdza rekord panelu oraz CRC waveform. Kompilator TC32 i SDK pobiera automatycznie i weryfikuje ich SHA-256.
4. Po wyświetleniu planu wpisz **`ZAPISZ`**, żeby zatwierdzić wymianę aplikacji Hanshow. Skrypt zapisuje tylko zmienione sektory aplikacji poniżej `0x20000`, z sektorem startowym na końcu. Odczytuje cały flash po zapisie. Kopie i raporty zostają lokalnie w `.local/captures/`.
5. Otworzy się panel pod `http://127.0.0.1:8765`. Wybierz **Tekst** lub **Zdjęcie**, sprawdź podgląd i kliknij **Wyślij na ekran**. Pusty tekst daje białą planszę. Przy kolejnych uruchomieniach wybierz **2** albo `Start.bat panel`. Tryb `Start.bat api` uruchamia serwer bez otwierania przeglądarki.

Aplikacja działa z profilem `_33`, który ma rekord `6D A8`, bajt rewizji `02`, identyfikator modelu `2B`, bank waveform z CRC `06AD` i zweryfikowany układ flash. Etykieta korzysta z własnego waveform, MAC i danych kalibracyjnych. Zakres temperatur obecnego sterownika to **15–30°C**. Przy innej wersji PCB lub waveform instalator odmówi zapisu. Jeśli Atom Echo wcześniej wysyłał obrazy do tej etykiety, wyłącz jego wysyłanie na czas korzystania z panelu.

Jeśli serwer Telink przerwie pobieranie, pobierz plik `tc32_130_Windows.tar.xz`, zapisz go w `.local/downloads/` i ponownie uruchom instalację. Instalator sprawdzi SHA-256 także dla pliku pobranego ręcznie. [Archiwum TC32 dla Windows](https://doc.telink-semi.cn/tools/vsc/windows/toolchains/tc32_130_Windows.tar.xz)

## HTTP API

API działa lokalnie na komputerze Windows pod `http://127.0.0.1:8765`. Po zakończeniu operacji status odczytuje się przez `GET /api/status`. API zachowuje tylko bieżące lub ostatnie zadanie.

| Metoda i ścieżka | Format |
| --- | --- |
| `POST /api/text` | JSON `text`, opcjonalne `color` (`black`, `red`, `yellow`) oraz `rotate180` (`true` lub `false`) |
| `POST /api/image` | Zawartość pliku PNG, JPEG lub WebP do 8 MiB. Ustaw `Content-Type` na odpowiedni typ. Opcjonalne `?rotate180=1`. |
| `POST /api/preview/text`, `POST /api/preview/image` | Te same dane wejściowe. Zwraca podgląd PNG 480 × 176. |
| `GET /api/status` | `idle`, `sending`, `shown` lub `error`, a dla zadania też `id`, `progress`, `message` i `elapsed_seconds` |

Przyjęcie wysyłki zwraca `202`. `409` oznacza trwające zadanie. `shown` wymaga potwierdzenia całej ramki i zakończenia odświeżenia zgłoszonego przez etykietę. Postęp wysyłania może już wynosić 100%, gdy fizyczne odświeżanie wciąż trwa.

```powershell
$json = @{ text = 'Dzień dobry'; color = 'black' } | ConvertTo-Json
Invoke-RestMethod http://127.0.0.1:8765/api/text -Method Post -ContentType 'application/json; charset=utf-8' -Body ([Text.Encoding]::UTF8.GetBytes($json))
curl.exe -H 'Content-Type: image/png' --data-binary '@obraz.png' http://127.0.0.1:8765/api/image
Invoke-RestMethod http://127.0.0.1:8765/api/status
```

## Kod i narzędzia

- `src/`, `platformio.ini` — ESP8266, USB–COM i SWS. Wi-Fi programatora jest wyłączone.
- `tag/`, `ram/` — oprogramowanie etykiety, sterownik panelu i diagnostyka RAM.
- `label_gui.py`, `serve.py`, `panel.html` — kod renderowania, transport BLE, panel i API. `python label_gui.py` uruchamia oryginalny edytor okienkowy jako alternatywę.
- `hanshow.py`, `flash_install.py` — odczyty flash, plan zapisu i weryfikacja.

Protokół BLE wykorzystuje usługę `48043700-7511-4c96-9d63-7b74aa5c915e`, charakterystykę zapisu `48043701-7511-4c96-9d63-7b74aa5c915e` i status `48043702-7511-4c96-9d63-7b74aa5c915e`. Pakiety składają się na ramkę 21 120 bajtów, 2 bity na piksel. `label_gui.py` opisuje pakowanie pikseli, numer transakcji, fragmenty, wypełnienia i CRC32.

Do kompilacji źródła korzystają z przypiętej wersji SDK wykorzystywanego przez ATC TLSR Paper i kompilatora Telink. Repozytorium zawiera własny kod, a skrypt pobiera zewnętrzne narzędzia na komputer użytkownika. [ATC TLSR Paper](https://github.com/atc1441/ATC_TLSR_Paper/tree/903fd6174e858d5fdd70c7ad66cbce14c06c29f8) · [Telink TC32](https://doc.telink-semi.cn/doc/en/software/res/tools/vscode_ext/telink_vscode_ext_ug_en/)
