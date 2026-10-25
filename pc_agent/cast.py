"""Desk Pod cast: use the Desk Pod as a second screen and remote for what plays on this PC.

- Video: the PC screen (or a window) is mirrored as small JPEG frames for the Desk Pod's 320x240 TFT.
- Audio: stays on the PC and goes to whatever speaker Windows uses (pair a Bluetooth speaker with the PC once).
  The agent only *measures* the system audio (WASAPI loopback) to drive the Desk Pod's equalizer and to tell
  whether something is playing. No audio is sent to the Desk Pod.
- The picture is delayed slightly (video_delay_ms) so it lines up with Bluetooth speakers, which add 150-300 ms.

Video needs Pillow (py -m pip install pillow); the equalizer needs numpy. Both are optional.
Nothing here runs until the Desk Pod asks for a stream.
"""
import ctypes
import io
import sys
import threading
import time
import uuid

try:
    import numpy as np
except ImportError:            # the equalizer is unavailable without it
    np = None
try:
    from PIL import Image, ImageGrab
except ImportError:            # video mirroring is unavailable without it
    Image = ImageGrab = None

SCREEN_W, SCREEN_H = 320, 240
BANDS = 8
BAND_EDGES = [40, 120, 250, 500, 1000, 2000, 4000, 8000, 16000]
FFT_SIZE = 2048

# name -> (frames per second, JPEG quality)
PRESETS = {"smooth": (15, 45), "balanced": (12, 55), "sharp": (8, 72)}


# --------------------------------------------------------------------------- COM helpers (stdlib only)
class _GUID(ctypes.Structure):
    _fields_ = [("Data1", ctypes.c_uint32), ("Data2", ctypes.c_uint16), ("Data3", ctypes.c_uint16),
                ("Data4", ctypes.c_ubyte * 8)]

    @classmethod
    def of(cls, text):
        u = uuid.UUID(text)
        g = cls()
        g.Data1, g.Data2, g.Data3 = u.time_low, u.time_mid, u.time_hi_version
        for i, b in enumerate(u.bytes[8:]):
            g.Data4[i] = b
        return g


class _WAVEFORMATEX(ctypes.Structure):
    _pack_ = 1
    _fields_ = [("tag", ctypes.c_uint16), ("channels", ctypes.c_uint16), ("rate", ctypes.c_uint32),
                ("avg_bytes", ctypes.c_uint32), ("block_align", ctypes.c_uint16), ("bits", ctypes.c_uint16),
                ("cb_size", ctypes.c_uint16)]


def _vcall(obj, index, *args):
    vtable = ctypes.cast(obj, ctypes.POINTER(ctypes.POINTER(ctypes.c_void_p))).contents
    proto = ctypes.WINFUNCTYPE(ctypes.c_long, ctypes.c_void_p, *[a[0] for a in args])
    hr = proto(vtable[index])(obj, *[a[1] for a in args])
    if hr < 0:
        raise OSError(f"audio API call #{index} failed (0x{hr & 0xFFFFFFFF:08X})")


def _release(p):
    if p:
        ctypes.WINFUNCTYPE(ctypes.c_ulong, ctypes.c_void_p)(
            ctypes.cast(p, ctypes.POINTER(ctypes.POINTER(ctypes.c_void_p))).contents[2])(p)


CLSID_ENUMERATOR = "BCDE0395-E52F-467C-8E3D-C4579291692E"
IID_ENUMERATOR = "A95664D2-9614-4F35-A746-DE8DB63617E6"
IID_AUDIO_CLIENT = "1CB9AD4C-DBFA-4C32-B178-C2F568A703B2"
IID_CAPTURE_CLIENT = "C8ADBD64-E71E-48A0-A4DE-185C395CD317"
LOOPBACK = 0x00020000
BUFFERFLAGS_SILENT = 0x2


# --------------------------------------------------------------------------- audio: what is the PC playing right now?
class AudioMeter(threading.Thread):
    """Listens to the default speakers (loopback) and keeps an 8-band spectrum plus a "something is playing" flag."""

    def __init__(self):
        super().__init__(daemon=True, name="cast-audio-meter")
        self.stop_event = threading.Event()
        self.ready = threading.Event()
        self.error = None
        self.mix_rate = 48000
        self.bands = [0] * BANDS
        self.last_loud = 0.0
        self._mono = np.zeros(FFT_SIZE, dtype=np.float32)
        self._window = np.hanning(FFT_SIZE).astype(np.float32)
        self._last_calc = 0.0

    def run(self):
        ole32 = ctypes.windll.ole32
        inited = ole32.CoInitializeEx(None, 0) in (0, 1)
        enum, dev, client, cap = (ctypes.c_void_p() for _ in range(4))
        try:
            ole32.CoCreateInstance(ctypes.byref(_GUID.of(CLSID_ENUMERATOR)), None, 23,
                                   ctypes.byref(_GUID.of(IID_ENUMERATOR)), ctypes.byref(enum))
            if not enum:
                raise OSError("no audio device enumerator")
            _vcall(enum, 4, (ctypes.c_int, 0), (ctypes.c_int, 0), (ctypes.POINTER(ctypes.c_void_p), ctypes.byref(dev)))
            _vcall(dev, 3, (ctypes.POINTER(_GUID), ctypes.byref(_GUID.of(IID_AUDIO_CLIENT))), (ctypes.c_uint32, 23),
                   (ctypes.c_void_p, None), (ctypes.POINTER(ctypes.c_void_p), ctypes.byref(client)))
            pfmt = ctypes.c_void_p()
            _vcall(client, 8, (ctypes.POINTER(ctypes.c_void_p), ctypes.byref(pfmt)))            # GetMixFormat
            fmt = _WAVEFORMATEX.from_address(pfmt.value)
            subtype = ctypes.c_uint32.from_address(pfmt.value + 24).value if fmt.tag == 0xFFFE else fmt.tag
            self.is_float = subtype == 3
            self.channels, self.mix_rate, self.bits, self.block = fmt.channels, fmt.rate, fmt.bits, fmt.block_align
            if not (self.is_float and self.bits == 32) and not (subtype == 1 and self.bits == 16):
                raise OSError(f"unsupported audio mix format (tag {subtype}, {self.bits} bit)")
            _vcall(client, 3, (ctypes.c_int, 0), (ctypes.c_uint32, LOOPBACK), (ctypes.c_int64, 10_000_000),
                   (ctypes.c_int64, 0), (ctypes.c_void_p, pfmt.value), (ctypes.c_void_p, None))  # Initialize
            ole32.CoTaskMemFree(ctypes.c_void_p(pfmt.value))
            _vcall(client, 14, (ctypes.POINTER(_GUID), ctypes.byref(_GUID.of(IID_CAPTURE_CLIENT))),
                   (ctypes.POINTER(ctypes.c_void_p), ctypes.byref(cap)))                          # GetService
            _vcall(client, 10)                                                                    # Start
            self.ready.set()
            while not self.stop_event.is_set():
                time.sleep(0.01)
                while True:
                    n = ctypes.c_uint32()
                    _vcall(cap, 5, (ctypes.POINTER(ctypes.c_uint32), ctypes.byref(n)))            # GetNextPacketSize
                    if n.value == 0:
                        break
                    data, frames, flags = ctypes.c_void_p(), ctypes.c_uint32(), ctypes.c_uint32()
                    dev_pos, qpc = ctypes.c_uint64(), ctypes.c_uint64()
                    _vcall(cap, 3, (ctypes.POINTER(ctypes.c_void_p), ctypes.byref(data)),
                           (ctypes.POINTER(ctypes.c_uint32), ctypes.byref(frames)),
                           (ctypes.POINTER(ctypes.c_uint32), ctypes.byref(flags)),
                           (ctypes.POINTER(ctypes.c_uint64), ctypes.byref(dev_pos)),
                           (ctypes.POINTER(ctypes.c_uint64), ctypes.byref(qpc)))                  # GetBuffer
                    nbytes = frames.value * self.block
                    raw = bytes(nbytes) if flags.value & BUFFERFLAGS_SILENT else ctypes.string_at(data.value, nbytes)
                    _vcall(cap, 4, (ctypes.c_uint32, frames.value))                               # ReleaseBuffer
                    self._push(raw)
                if time.time() - self._last_calc > 0.12:   # no packets while the PC is silent: let the bars fall
                    self._decay()
        except Exception as exc:
            self.error = str(exc)
            self.ready.set()
        finally:
            if client:
                try:
                    _vcall(client, 11)                                                            # Stop
                except OSError:
                    pass
            for p in (cap, client, dev, enum):
                _release(p)
            if inited:
                ole32.CoUninitialize()

    def _push(self, raw):
        a = np.frombuffer(raw, dtype=np.float32 if self.is_float else np.int16).reshape(-1, self.channels)
        mono = a.mean(axis=1).astype(np.float32)
        if not self.is_float:
            mono /= 32768.0
        self._mono = np.concatenate([self._mono, mono])[-FFT_SIZE:]
        now = time.time()
        if now - self._last_calc >= 0.045:
            self._last_calc = now
            self._analyse()

    def _analyse(self):
        if float(np.abs(self._mono).max()) > 0.004:
            self.last_loud = time.time()
        spec = np.abs(np.fft.rfft(self._mono * self._window))
        freqs = np.fft.rfftfreq(FFT_SIZE, 1.0 / self.mix_rate)
        for i in range(BANDS):
            sel = (freqs >= BAND_EDGES[i]) & (freqs < BAND_EDGES[i + 1])
            v = float(spec[sel].mean()) if sel.any() else 0.0
            db = 20.0 * np.log10(v / (FFT_SIZE / 4.0) + 1e-6)
            level = int(np.clip((db + 62.0) / 62.0 * 255.0, 0, 255))
            self.bands[i] = max(level, int(self.bands[i] * 0.82))      # rise at once, fall smoothly

    def _decay(self):
        self._last_calc = time.time()
        self.bands = [int(b * 0.7) for b in self.bands]

    def get_bands(self):
        return bytes(self.bands)

    def playing(self):
        return time.time() - self.last_loud < 1.5

    def stop(self):
        self.stop_event.set()


# --------------------------------------------------------------------------- video: screen / window -> 320x240 JPEG
def list_windows():
    """Visible top-level windows: [(hwnd, title, (l, t, r, b))]."""
    user32 = ctypes.windll.user32
    found = []

    @ctypes.WINFUNCTYPE(ctypes.c_bool, ctypes.c_void_p, ctypes.c_void_p)
    def cb(hwnd, _lparam):
        if user32.IsWindowVisible(hwnd) and not user32.IsIconic(hwnd):
            n = user32.GetWindowTextLengthW(hwnd)
            if n:
                buf = ctypes.create_unicode_buffer(n + 1)
                user32.GetWindowTextW(hwnd, buf, n + 1)
                rect = (ctypes.c_long * 4)()
                if user32.GetWindowRect(hwnd, rect) and rect[2] - rect[0] > 100 and rect[3] - rect[1] > 100:
                    found.append((hwnd, buf.value, tuple(rect)))
        return True

    user32.EnumWindows(cb, 0)
    return found


def find_window(substring):
    s = substring.lower()
    for hwnd, title, rect in list_windows():
        if s in title.lower():
            return hwnd, title, rect
    return None


MEDIA_WORDS = ("youtube music", "youtube", "spotify", "vlc", "soundcloud", "netflix")
BROWSER_SUFFIXES = (" - Google Chrome", " - Microsoft Edge", " - Mozilla Firefox", " - Brave", " - Opera")


def now_playing():
    """Best guess at what is playing: the title of a media window, cleaned up."""
    for word in MEDIA_WORDS:
        w = find_window(word)
        if w:
            title = w[1]
            for suffix in BROWSER_SUFFIXES:
                if title.endswith(suffix):
                    title = title[: -len(suffix)]
            for tail in (" - YouTube Music", " - YouTube"):
                if title.endswith(tail):
                    title = title[: -len(tail)]
            return title.strip()
    return ""


def list_monitors():
    """[(left, top, right, bottom, is_primary)] for every display Windows knows about, virtual ones included."""
    import ctypes
    from ctypes import wintypes
    found = []

    class MONITORINFO(ctypes.Structure):
        _fields_ = [("cbSize", wintypes.DWORD), ("rcMonitor", wintypes.RECT), ("rcWork", wintypes.RECT),
                    ("dwFlags", wintypes.DWORD)]

    proc_t = ctypes.WINFUNCTYPE(ctypes.c_int, wintypes.HANDLE, wintypes.HDC, ctypes.POINTER(wintypes.RECT),
                                wintypes.LPARAM)

    def cb(hmon, _hdc, _rect, _lp):
        info = MONITORINFO()
        info.cbSize = ctypes.sizeof(MONITORINFO)
        if ctypes.windll.user32.GetMonitorInfoW(hmon, ctypes.byref(info)):
            r = info.rcMonitor
            found.append((r.left, r.top, r.right, r.bottom, bool(info.dwFlags & 1)))
        return 1

    user32 = ctypes.windll.user32
    try:                              # report real pixels, the same coordinates Pillow's grabber uses
        previous = user32.SetThreadDpiAwarenessContext(ctypes.c_void_p(-4))
    except (AttributeError, OSError):
        previous = None
    try:
        user32.EnumDisplayMonitors(None, None, proc_t(cb), 0)
    finally:
        if previous:
            user32.SetThreadDpiAwarenessContext(ctypes.c_void_p(previous))
    return found


def secondary_monitor():
    """The first display that is not the primary one (the Desk Pod's extended screen), or None."""
    try:
        for l, t, r, b, primary in list_monitors():
            if not primary:
                return (l, t, r, b)
    except Exception:
        pass
    return None


class ScreenGrabber:
    def __init__(self, source="screen", quality=55):
        self.source = source          # "screen", "secondary" or "window:<text in the title>"
        self.quality = quality

    def _bbox(self):
        if self.source == "secondary":
            box = secondary_monitor()
            if box is None:
                raise RuntimeError("No second display. See README")
            return box
        if self.source.startswith("window:"):
            w = find_window(self.source[7:])
            if w:
                l, t, r, b = w[2]
                return (max(0, l), max(0, t), r, b)
        return None                   # whole primary screen

    def frame(self):
        """One 320x240 baseline JPEG (letter-boxed to keep the aspect ratio)."""
        img = ImageGrab.grab(bbox=self._bbox(), all_screens=True)
        w, h = img.size
        scale = min(SCREEN_W / w, SCREEN_H / h)
        nw, nh = max(1, int(w * scale)), max(1, int(h * scale))
        factor = min(w // (nw * 2), h // (nh * 2))
        if factor >= 2:
            img = img.reduce(factor)  # cheap box downscale first, then a smooth resize
        img = img.resize((nw, nh), Image.BILINEAR)
        canvas = Image.new("RGB", (SCREEN_W, SCREEN_H))
        canvas.paste(img, ((SCREEN_W - nw) // 2, (SCREEN_H - nh) // 2))
        out = io.BytesIO()
        canvas.save(out, "JPEG", quality=self.quality, subsampling=2)   # 4:2:0, baseline: what the ESP32 decoder handles
        return out.getvalue()


# --------------------------------------------------------------------------- settings + shared state
class Cast:
    """Cast settings plus the shared audio meter. One Desk Pod stream per kind (a new connection replaces the old)."""

    def __init__(self, cfg):
        c = cfg.get("cast", {}) if isinstance(cfg.get("cast"), dict) else {}
        self.lock = threading.Lock()
        self.source = c.get("source", "screen")
        self.video_delay_ms = int(c.get("video_delay_ms", 250))    # typical Bluetooth speaker delay
        self.fps = max(2, min(20, int(c.get("fps", 12))))
        self.quality = max(20, min(90, int(c.get("quality", 55))))
        self.meter = None
        self.meter_clients = 0
        self.video_epoch = 0
        self.viz_epoch = 0

    def settings(self):
        preset = next((n for n, (f, q) in PRESETS.items() if f == self.fps and q == self.quality), "custom")
        return {"source": self.source, "video_delay_ms": self.video_delay_ms, "fps": self.fps,
                "quality": self.quality, "preset": preset}

    def update(self, data):
        with self.lock:
            if "preset" in data and data["preset"] in PRESETS:
                self.fps, self.quality = PRESETS[data["preset"]]
            if "source" in data:
                s = str(data["source"])
                if s == "youtube":
                    s = "window:YouTube"
                if not (s in ("screen", "secondary") or (s.startswith("window:") and 1 <= len(s) - 7 <= 60 and s.isprintable())):
                    raise ValueError("source must be 'screen', 'secondary', 'youtube' or 'window:<part of the window title>'")
                self.source = s
            if "video_delay_ms" in data:
                self.video_delay_ms = max(0, min(1500, int(data["video_delay_ms"])))
            if "fps" in data:
                self.fps = max(2, min(20, int(data["fps"])))
            if "quality" in data:
                self.quality = max(20, min(90, int(data["quality"])))
        return self.settings()

    def new_epoch(self, kind):
        with self.lock:
            if kind == "video":
                self.video_epoch += 1
                return self.video_epoch
            self.viz_epoch += 1
            return self.viz_epoch

    def acquire_meter(self):
        if np is None:
            raise RuntimeError("The equalizer needs numpy: py -m pip install numpy")
        with self.lock:
            if self.meter is None or not self.meter.is_alive():
                self.meter = AudioMeter()
                self.meter.start()
            self.meter_clients += 1
            meter = self.meter
        meter.ready.wait(3.0)
        if meter.error:
            self.release_meter()
            raise RuntimeError("Could not listen to the system audio: " + meter.error)
        return meter

    def release_meter(self):
        with self.lock:
            self.meter_clients = max(0, self.meter_clients - 1)
            if self.meter_clients == 0 and self.meter is not None:
                self.meter.stop()
                self.meter = None

    def is_playing(self):
        with self.lock:
            return bool(self.meter and self.meter.playing())

    def grabber(self):
        if Image is None:
            raise RuntimeError("Video mirroring needs Pillow: py -m pip install pillow")
        grab = ScreenGrabber(self.source, self.quality)
        grab._bbox()                  # fail now (with a readable reason) if the chosen display or window is missing
        return grab
