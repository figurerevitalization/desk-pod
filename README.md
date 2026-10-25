# Desk Pod — desk assistant (Windows 11 + ESP32-WROOM-32)

```
 [Encoder] + [TFT] + [MAX98357A speaker]      ESP32 ── your Wi-Fi ──  Windows PC  (pc_agent/agent.py, port 8765)
   voice, sound effects, themes, clock          HTTP + bearer token      opens sites / apps / shortcuts,
                                                UDP discovery :8766      streams music + 2nd screen, CPU/RAM/battery
```

## What it does
- **Home carousel** of your PC actions (websites, apps, shortcuts) plus built-in cards: Status & clock, Focus timer, What time is it, **Music & screen**, Settings.
- **Music on the Desk Pod itself**: *Music & screen > Play music here* streams MP3 from the PC to the Desk Pod's own speaker (the PC plays nothing; no PC speaker or Bluetooth needed). Sources: **internet radio** (6 stations built in), **MP3 files** from the PC's Music folder, and **YouTube** (search with the on-screen keyboard). Dial = volume, press = pause, hold the button and turn = next / previous, hold = stop. The equalizer bars are measured from the sound actually being played.
- **Second screen**: *Second screen* shows an extra Windows display on the Desk Pod (an extended desktop, not a mirror): drag a window onto it. Needs a virtual display, see below.
- **Idle clock** (digital LED or analog), 7 themes, voice + sound effects, Wi-Fi setup with network scan and on-screen keyboard, offline mode.
- **Web dashboard** at `http://127.0.0.1:8765`: add/delete actions, custom applications and key shortcuts, custom icons (upload an image), and the screen settings.

## Music: what you need
| Source | Needs |
|---|---|
| Internet radio | nothing extra |
| MP3 files | MP3s in `%USERPROFILE%\Music` (change `music.dir` in `pc_agent\config.json`); other formats need ffmpeg |
| YouTube | `py -m pip install yt-dlp` and **ffmpeg** (`winget install Gyan.FFmpeg`). yt-dlp may conflict with YouTube's terms of service: use it for your own listening only |

The audio is 128 kbit/s MP3 over your Wi-Fi, mixed to mono for the single speaker. Sound effects and the voice are muted while music plays. A paused track keeps its place while the PC stays connected; paused live radio reconnects.

Honest limits: the speaker is the small MAX98357A one (clear, not hi-fi). A **Bluetooth speaker on the Desk Pod is not possible** with this ESP32-WROOM-32: A2DP needs Bluetooth Classic, and with Wi-Fi plus the interface only about 56 KB of RAM is left (measured). It would need an ESP32-WROVER (PSRAM) or an external Bluetooth audio transmitter on the I2S line.

## Second screen (extended display)
Windows can only extend the desktop onto a display it knows about, and the Desk Pod is not one, so a **virtual display** is needed:
1. Install an open-source virtual display driver, e.g. [Virtual-Display-Driver](https://github.com/VirtualDrivers/Virtual-Display-Driver). It needs Administrator and installs a kernel-mode driver, so download it only from the official release page and check the signature. Add a small mode such as 640x480 or 1280x960 (4:3 matches the Desk Pod's 320x240 picture).
2. Windows Settings > System > Display: set it to **Extend** and drag windows onto it.
3. Desk Pod: *Music & screen > Second screen* (the *Screen* row picks Second display / Main display / YouTube window).

Without a second display the Desk Pod says "No second display"; pick *Main display* to mirror instead. The picture is sent as JPEG over Wi-Fi, so expect roughly 10-15 frames per second, not full-motion video. DRM-protected video is black.

## Selling it: shipping to customers
Customers never touch Python, tokens or Arduino.
1. **Pre-flash each unit**: plug the Desk Pod into your PC and double-click `factorylash_unit.bat` (hold BOOT if it sits on "Connecting"). All units use the same firmware: there is no secret or Wi-Fi password inside it.
   To update a unit already in use without losing its Wi-Fi settings, run `factory\update_unit.bat` instead.
2. **Build the PC installer once**: run `installerbuild_installer.bat` (needs Inno Setup 6 and `pip install pywebview pyinstaller pillow numpy yt-dlp`). Result: `installer\Output\DeskPod-Setup.exe` (about 80-100 MB, ffmpeg and yt-dlp included). It installs to Program Files, adds the firewall rule (local subnet only) and installs a normal desktop app: a native window, no browser, and closing the window quits it completely (no background process, no autostart).
3. **Give the customer**: the device, a link to `DeskPod-Setup.exe`, and `CUSTOMER_GUIDE.md` (4 steps). First start: Wi-Fi on the device, then a 6-digit code typed into the PC page pairs them.
Notes: the PC app stores its settings in `%LOCALAPPDATA%\DeskPod`. The installer is unsigned, so Windows SmartScreen shows "unknown publisher" until you buy a code-signing certificate. Check YouTube/yt-dlp terms before selling a feature that downloads from YouTube.

## Setup
1. **Agent**: Python 3.9+. Run `pc_agent\start_windows.bat`; open <http://127.0.0.1:8765> and sign in with `api_token` from `pc_agent\config.json`.
   For the second screen: `py -m pip install pillow` (numpy is only for the PC-sound equalizer). For YouTube music see above.
2. **Firewall** (Administrator PowerShell): `powershell -ExecutionPolicy Bypass -File pc_agent\setup_firewall.ps1` (TCP 8765 and UDP 8766, local subnet only).
3. **Firmware** (Arduino IDE): board *ESP32 Dev Module*, **Partition Scheme: Huge APP (3MB)**. Libraries: Adafruit GFX, Adafruit ILI9341, ArduinoJson 7, ESP8266Audio, ESP8266SAM (clone from GitHub), TJpg_Decoder. Set `API_TOKEN` (and Wi-Fi defaults) at the top of `desk_pod.ino`, upload. Some boards need BOOT held while "Connecting..." shows.
4. The PC must be on the same Wi-Fi as the Desk Pod (2.4 GHz) with client isolation off.

## Wiring
| Part | ESP32 | Part | ESP32 |
|---|---|---|---|
| TFT SCK / MOSI / MISO | 18 / 23 / 19 | Encoder CLK / DT / SW | 16 / 4 / 17 |
| TFT CS / D/C / RESET | 21 / 25 / 22 | Encoder + / GND | 3.3 V / GND |
| Amp DIN / BCLK / LRC | 13 / 27 / 14 | Amp VIN / SD / GAIN | 5 V / 3.3 V / unconnected |

## Security model
- Every `/api/*` call needs `Authorization: Bearer <token>` (constant-time compare, lockout after repeated failures) from a LAN address in `allowed_networks`.
- The Desk Pod can only run actions **by ID**, read status, control media/volume, and receive the cast streams. Creating actions, custom apps/shortcuts, icons and the dashboard work only from this PC (loopback + `localhost` Host header).
- Custom applications: only `.exe/.bat/.cmd/.com/.lnk`, no shell, no network paths. Custom shortcuts are key combinations only (never typed text). Switch either off with `allow_custom_apps` / `allow_custom_shortcuts` in `config.json`.
- **The second screen shows a display of your PC to the Desk Pod** (it needs the token). Turn it off with `"allow_cast": false`.
- **Music streams** are requested only by index into the station / file lists or by an 11-character YouTube id; the Desk Pod can never name a path or URL. Turn it off with `"allow_music": false`.
- Discovery uses an HMAC of a random nonce keyed by the token, so the token is only sent to the real agent. Traffic is plain HTTP on your LAN: use WPA2/3 and never port-forward 8765.

## Troubleshooting
| Symptom | Check |
|---|---|
| "PC not connected" | Agent running? Same Wi-Fi? Firewall script run? Or type the PC's IP in Settings > PC address |
| Screen says it needs Pillow | `py -m pip install pillow`, restart the agent |
| "No second display" | Install a virtual display driver and set Windows to Extend (see above) |
| Picture ahead of / behind the sound | Cast menu > A/V sync (or the dashboard slider) |
| Choppy video | Cast menu > Quality > Smooth; keep the Desk Pod close to the router |
| Music says "PC answered HTTP 404" | Restart the agent (close old windows, run `start_windows.bat`) |
| YouTube says it needs ffmpeg | `winget install Gyan.FFmpeg`, then restart the agent |
| Music stutters | Move closer to the router; avoid heavy transfers on the same Wi-Fi |
| No sound at all | Settings > Sound must not be Off; music volume is the dial in the player |
| Screen noise/glitches | Lower `TFT_SPI_HZ` to 27000000 |
| Ghost scrolling | Settings > Sound Off / lower Dial level; add 100 nF capacitors CLK/DT/SW to GND |

## Status
PC agent, dashboard endpoints, capture and streaming were tested on Windows. The firmware compiles and runs on the board; the Cast screens were built against measured numbers but check them on your hardware first (see the notes in the chat).

## Not in this repository
`pc_agent/tools/ffmpeg.exe` (download from <https://www.gyan.dev/ffmpeg/builds/>), `factory/esptool.exe` (from the esptool releases), the built `DeskPod.exe` and the firmware `.bin` files. Build the firmware with Arduino IDE / arduino-cli (see Setup), then copy `desk_pod.ino.merged.bin` to `factory/DeskPod-firmware.bin` and `desk_pod.ino.bin` to `factory/DeskPod-app.bin`.
The logo (`hacker.png`) may need attribution depending on where it came from; check its license before making the repo public.
