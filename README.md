# spca533-cam

Userspace-Treiber für die Sunplus-Kamera SPCA533 (USB `04fc:5330`) unter Windows 11 x64.
Das Programm liest die JPEG-Bilder der Kamera aus und stellt sie als MJPEG-Strom auf
`http://127.0.0.1:8080/video` bereit. OBS macht daraus eine virtuelle Webcam.

**Status:** Protokoll und Bildaufbau sind gegen einen echten Mitschnitt geprüft
(48 von 48 Bildern dekodierbar). Das Rust-Programm selbst wurde noch **nicht**
kompiliert oder unter Windows getestet. Meldungen und Fehler bitte zurückgeben.

## 1. Voraussetzungen

- Rust mit MSVC-Toolchain: https://rustup.rs
- Visual Studio Build Tools mit "Desktopentwicklung mit C++"
- Zadig: https://zadig.akeo.ie
- OBS Studio: https://obsproject.com

## 2. Treiber mit Zadig binden

1. Kamera einstecken, Zadig **als Administrator** starten.
2. *Options → List All Devices*.
3. Das Gerät mit der ID **04FC 5330** wählen. Es ist ein Verbundgerät.
   Wähle nur den Eintrag **(Interface 0)**, das ist der Video-Teil.
   Das Still-Image-Interface (Interface 1) und das Audio bleiben unberührt.
4. Zieltreiber **WinUSB**, dann *Replace Driver*, danach Kamera neu einstecken.
5. Wenn später "Isochron-Submit fehlgeschlagen" erscheint: dasselbe mit **libusbK**.

Zurück zum Windows-Treiber: Geräte-Manager → Gerät → *Gerät deinstallieren* mit
Haken bei "Treibersoftware löschen", Kamera neu einstecken.

## 3. Bauen und starten

```
cd spca533-cam
cargo build --release
target\release\spca533-cam.exe
```

Es erscheint einmal pro Sekunde eine Zeile mit den Bildern pro Sekunde.
Im Browser unter http://127.0.0.1:8080/ sollte das Livebild laufen.

Optionen:

```
--size 464|320        Auflösung (Standard 464x480; 320x240 ist ungetestet)
--port 8080
--alt 6               USB-Alt-Setting (6 = 896 Byte/Paket wie unter Linux)
--brightness -128..127
--contrast 0..255
--saturation 0..255
--launch "C:\Pfad\Programm.exe"   startet beim Start ein weiteres Programm (z. B. den
                                      Tray-Teil der virtuellen Kamera), falls es nicht laeuft
```

## 4. Als virtuelle Webcam (OBS)

1. In OBS unter *Quellen* ein **+** drücken, **Medienquelle** wählen.
2. Haken bei *Lokale Datei* entfernen.
3. Bei *Eingabe* eintragen: `http://127.0.0.1:8080/video`
4. Haken bei *Neu starten, wenn Wiedergabe endet* setzen, OK.
5. Quelle auf Leinwandgröße ziehen, bei Bedarf spiegeln oder drehen.
6. Rechts *Virtuelle Kamera starten*.
7. In Teams, Zoom, Browser usw. die Kamera **OBS Virtual Camera** wählen.

## 4b. Eigene Windows-Kamera (ohne OBS)

Die Kamera-DLL steckt in der .exe. Einmalig als **Administrator** (PowerShell als Administrator):

```
.\spca533-cam.exe --install
```

Das kopiert die DLL nach `C:\ProgramData\spca533-cam` und registriert sie. Danach reicht es,
`spca533-cam.exe` normal zu starten. Solange das Programm laeuft, gibt es die Kamera
**SPCA533 Kamera** in Zoom, Teams, Discord, der Windows-Kamera-App usw.
Mit `--no-vcam` startest du nur den HTTP-Strom, mit `--uninstall` nimmst du die Registrierung zurueck.
Fehlersuche: `C:\ProgramData\spca533-cam\log\vcam.log`.

Zum Bauen wird die DLL vorher mit MSVC kompiliert (siehe `.github/workflows/build.yml`).

## 5. Grenzen

- USB 1.1 Full Speed: bei 464x480 sind etwa 10 Bilder pro Sekunde zu erwarten.
- Das Bild ist dunkel, wenn der Raum dunkel ist. Das liegt an Sensor und Belichtung,
  nicht am Programm. Helligkeit lässt sich mit `--brightness` anheben.
- Eine eigene, von OBS unabhängige Windows-Kamera (Media Foundation Virtual Camera)
  ist ein möglicher späterer Schritt. Der Videostrom auf localhost wäre dafür die
  Quelle.

## Lizenz

GPL-2.0-only. Registerfolge und Paketformat stammen aus dem Linux-Treiber
`drivers/media/usb/gspca/sunplus.c`.
