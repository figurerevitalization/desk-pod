"""Desk Pod PC agent for Windows 11. Standard library only.

Security model
  * Every /api/* request needs `Authorization: Bearer <api_token>` (constant-time compare).
  * Clients must come from an allowed network (default: loopback + the ESP32 hotspot subnet).
  * The ESP32 can only (a) list action names and (b) execute an action BY ID. It can never
    send a URL, path, or key sequence.
  * Creating/deleting actions is accepted only from loopback with a localhost Host header
    (blocks other LAN devices and DNS-rebinding).
  * Actions are re-validated right before execution:
      website  -> http/https URL only, no credentials, printable ASCII, <= 2048 chars
      app      -> must be a key in `allowed_apps` in config.json (edit that file by hand)
      shortcut -> must be a key in the built-in SHORTCUTS table
  * No shell is ever invoked.
"""
import ctypes
import hmac
import ipaddress
import json
import logging
import logging.handlers
import os
import queue
import re
import secrets
import shutil
import struct
import subprocess
import sys
import collections
import threading
import time
import uuid
import webbrowser
import zlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, urlsplit

FROZEN = getattr(sys, "frozen", False)
BASE = Path(getattr(sys, "_MEIPASS", None) or Path(__file__).resolve().parent)    # code, static files, bundled tools
DATA = (Path(os.environ.get("LOCALAPPDATA", str(BASE))) / "DeskPod") if FROZEN else BASE   # config, actions, icons, log
DATA.mkdir(parents=True, exist_ok=True)
sys.path.insert(0, str(BASE))   # lets `import cast` work however the agent is started
try:
    import cast as castmod       # optional: screen mirroring + audio capture for the Desk Pod's Bluetooth speaker
except Exception as _exc:        # never let an optional feature stop the agent from starting
    castmod = None
    CAST_IMPORT_ERROR = str(_exc)
MUSIC_IMPORT_ERROR = ""
try:
    import music as musicmod     # optional: radio / local files / YouTube streamed to the Desk Pod's own speaker
except Exception as _exc:
    musicmod = None
    MUSIC_IMPORT_ERROR = str(_exc)
CONFIG_PATH = DATA / "config.json"
ACTIONS_PATH = DATA / "actions.json"
STATIC_DIR = BASE / "static"
LOG_PATH = DATA / "agent.log"

WINDOW_TITLE = "Desk Pod"
MAX_BODY = 4096
PAIRING = {}                      # device id -> {"ip", "code", "t"}: Desk Pods that are showing a pairing code
PAIR_LOCK = threading.Lock()
DEVICES = set()                   # addresses of Desk Pods that talked to us with a valid token
TYPING = {"text": None, "submit": False, "polled": 0.0}   # text typed on this PC for the Desk Pod's on-screen keyboard
TYPING_LOCK = threading.Lock()
TYPING_RE = re.compile(r"^[\x20-\x7e]{0,64}$")                # ASCII only: that is all the Desk Pod keyboard has
# Custom icons are made in the dashboard: 48x48 pixels, RGB565 little-endian (4608 bytes) followed by 8-bit alpha
# (2304 bytes). The browser does the image decoding/resizing, so the agent only stores and serves the raw bytes.
ICON_PX = 48
ICON_BYTES = ICON_PX * ICON_PX * 3
ICONS_DIR = DATA / "icons"

# Icons the Desk Pod can draw (see drawIcon() in gfx.h). "auto" lets the device pick from the action's name.
ICON_IDS = ["auto", "web", "app", "key", "youtube", "ai", "calc", "note", "task", "lock", "shot", "desk",
            "vol", "clock", "timer", "say", "gear", "search", "music", "folder", "term"]

NAME_RE = re.compile(r"^[A-Za-z0-9 .,&'+\-!/()]{1,24}$")  # ASCII only: the TFT font is ASCII
HOST_RE = re.compile(r"^(?=.{1,253}$)([A-Za-z0-9]([A-Za-z0-9-]{0,61}[A-Za-z0-9])?\.)*[A-Za-z0-9]([A-Za-z0-9-]{0,61}[A-Za-z0-9])?$")
PRINTABLE_NO_SPACE = re.compile(r"^[\x21-\x7e]+$")
ACTION_TYPES = ("website", "app", "shortcut")

log = logging.getLogger("deskpod")


def setup_logging():
    log.setLevel(logging.INFO)
    fmt = logging.Formatter("%(asctime)s %(levelname)s %(message)s")
    fh = logging.handlers.RotatingFileHandler(LOG_PATH, maxBytes=512_000, backupCount=2, encoding="utf-8")
    fh.setFormatter(fmt)
    log.addHandler(fh)
    if sys.stderr is not None:  # None under pythonw.exe
        sh = logging.StreamHandler()
        sh.setFormatter(fmt)
        log.addHandler(sh)


# --------------------------------------------------------------------------- config

DEFAULT_APPS = {
    "Notepad": {"path": "notepad.exe"},
    "Calculator": {"path": "calc.exe"},
    "File Explorer": {"path": "explorer.exe"},
    "Task Manager": {"path": "taskmgr.exe"},
    "Paint": {"path": "mspaint.exe"},
    "Windows Terminal": {"path": "wt.exe"},
    "Chrome": {"path": r"C:\Program Files\Google\Chrome\Application\chrome.exe"},
    "Edge": {"path": r"C:\Program Files (x86)\Microsoft\Edge\Application\msedge.exe"},
    "VS Code": {"path": r"%LOCALAPPDATA%\Programs\Microsoft VS Code\Code.exe"},
}


def load_config():
    created = False
    if CONFIG_PATH.exists():
        cfg = json.loads(CONFIG_PATH.read_text(encoding="utf-8"))
    else:
        cfg = {}
        created = True
    cfg.setdefault("host", "0.0.0.0")
    cfg.setdefault("port", 8765)
    cfg.setdefault("api_token", secrets.token_urlsafe(24))
    cfg.setdefault("discovery_port", 8766)
    cfg.setdefault("allow_custom_apps", True)         # dashboard may add any .exe/.bat/.cmd/.lnk (set false to lock down)
    cfg.setdefault("allow_custom_shortcuts", True)    # dashboard may define its own key chords
    cfg.setdefault("allow_music", True)               # the Desk Pod may stream radio / music files / YouTube audio from this PC
    cfg.setdefault("allow_cast", True)               # the Desk Pod may mirror this PC's screen + audio (needs the token)
    cfg.setdefault("allowed_networks", ["127.0.0.0/8", "192.168.0.0/16", "10.0.0.0/8", "172.16.0.0/12"])
    cfg.setdefault("allowed_apps", DEFAULT_APPS)
    cfg.setdefault("max_actions", 24)
    if created:
        CONFIG_PATH.write_text(json.dumps(cfg, indent=2), encoding="utf-8")

    token = cfg["api_token"]
    if not isinstance(token, str) or len(token) < 16:
        raise SystemExit("config.json: api_token must be a string of at least 16 characters.")

    apps = {}
    for name, entry in cfg["allowed_apps"].items():
        if isinstance(entry, str):
            entry = {"path": entry}
        args = entry.get("args", [])
        if not isinstance(entry.get("path"), str) or not isinstance(args, list) or not all(isinstance(a, str) for a in args):
            raise SystemExit(f"config.json: bad allowed_apps entry '{name}'")
        apps[name] = {"path": entry["path"], "args": args}
    cfg["allowed_apps"] = apps
    cfg["_networks"] = [ipaddress.ip_network(n, strict=False) for n in cfg["allowed_networks"]]
    cfg["_created"] = created
    return cfg


# --------------------------------------------------------------------------- shortcuts

VK = {
    "CTRL": 0x11, "SHIFT": 0x10, "ALT": 0x12, "WIN": 0x5B, "TAB": 0x09, "ESC": 0x1B,
    "C": 0x43, "D": 0x44, "E": 0x45, "I": 0x49, "M": 0x4D, "S": 0x53, "V": 0x56, "X": 0x58, "Z": 0x5A,
    "PERIOD": 0xBE,
    "VOL_MUTE": 0xAD, "VOL_DOWN": 0xAE, "VOL_UP": 0xAF,
    "MEDIA_NEXT": 0xB0, "MEDIA_PREV": 0xB1, "MEDIA_STOP": 0xB2, "MEDIA_PLAY": 0xB3,
}

# id -> (label, key names). A key list of None means a special handler (see run_shortcut).
SHORTCUTS = {
    "show_desktop": ("Show desktop (Win+D)", ["WIN", "D"]),
    "minimize_all": ("Minimize all (Win+M)", ["WIN", "M"]),
    "file_explorer": ("File Explorer (Win+E)", ["WIN", "E"]),
    "settings": ("Settings (Win+I)", ["WIN", "I"]),
    "task_view": ("Task View (Win+Tab)", ["WIN", "TAB"]),
    "task_manager": ("Task Manager (Ctrl+Shift+Esc)", ["CTRL", "SHIFT", "ESC"]),
    "screenshot": ("Snip & Sketch (Win+Shift+S)", ["WIN", "SHIFT", "S"]),
    "clipboard_history": ("Clipboard history (Win+V)", ["WIN", "V"]),
    "emoji_panel": ("Emoji panel (Win+.)", ["WIN", "PERIOD"]),
    "alt_tab": ("Switch window (Alt+Tab)", ["ALT", "TAB"]),
    "copy": ("Copy (Ctrl+C)", ["CTRL", "C"]),
    "cut": ("Cut (Ctrl+X)", ["CTRL", "X"]),
    "paste": ("Paste (Ctrl+V)", ["CTRL", "V"]),
    "undo": ("Undo (Ctrl+Z)", ["CTRL", "Z"]),
    "volume_mute": ("Volume mute", ["VOL_MUTE"]),
    "volume_up": ("Volume up (+20%)", ["VOL_UP"]),
    "volume_down": ("Volume down (-20%)", ["VOL_DOWN"]),
    "media_play_pause": ("Media play/pause", ["MEDIA_PLAY"]),
    "media_next": ("Media next", ["MEDIA_NEXT"]),
    "media_prev": ("Media previous", ["MEDIA_PREV"]),
    "lock_pc": ("Lock PC", None),
}

KEYEVENTF_EXTENDEDKEY = 0x0001
KEYEVENTF_KEYUP = 0x0002
# Navigation-cluster keys must be flagged "extended" or Windows treats them as the numpad versions.
EXTENDED_VKS = {0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x28, 0x2D, 0x2E}


def press_keys(codes):
    """Press all keys together, then release them in reverse order."""
    if sys.platform != "win32":
        raise RuntimeError("Shortcuts are only supported on Windows")
    user32 = ctypes.windll.user32
    ext = lambda c: KEYEVENTF_EXTENDEDKEY if c in EXTENDED_VKS else 0
    for c in codes:
        user32.keybd_event(c, 0, ext(c), 0)
        time.sleep(0.01)
    for c in reversed(codes):
        user32.keybd_event(c, 0, ext(c) | KEYEVENTF_KEYUP, 0)
        time.sleep(0.01)


def lock_workstation():
    if sys.platform != "win32" or not ctypes.windll.user32.LockWorkStation():  # synthetic Win+L is blocked by Windows
        raise RuntimeError("LockWorkStation failed")


VOLUME_STEP = 20   # percent per click of Volume up / Volume down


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


def _vcall(obj, index, *args):
    """Call method `index` of a raw COM interface pointer (stdlib-only replacement for comtypes)."""
    vtable = ctypes.cast(obj, ctypes.POINTER(ctypes.POINTER(ctypes.c_void_p))).contents
    proto = ctypes.WINFUNCTYPE(ctypes.c_long, ctypes.c_void_p, *[a[0] for a in args])
    hr = proto(vtable[index])(obj, *[a[1] for a in args])
    if hr < 0:
        raise OSError(f"audio API call failed (0x{hr & 0xFFFFFFFF:08X})")


def next_volume_level(current_percent, direction, step=VOLUME_STEP):
    """Next stop on the 0, 20, 40 ... 100 ladder. A level within 1 point of a stop counts as being on it (rounding
    noise), so 100 down -> 80, 98 down -> 80, 62 down -> 60, 50 up -> 60."""
    cur = int(round(current_percent))
    nearest = int(round(cur / step)) * step
    if abs(cur - nearest) <= 1:
        cur = nearest
    if direction > 0:
        target = (cur // step + 1) * step
    else:
        target = ((cur + step - 1) // step - 1) * step
    return max(0, min(100, target))


def change_volume(direction, delta=None):
    """Step the default speaker volume up (+1) or down (-1) to the next 20% stop, or by exactly `delta` points when
    given (delta=0 just reads it). Returns the new level."""
    if sys.platform != "win32":
        raise RuntimeError("Volume control is only supported on Windows")
    ole32 = ctypes.windll.ole32
    inited = ole32.CoInitializeEx(None, 0) in (0, 1)   # per thread (S_OK / S_FALSE both mean "ready")
    enum = ctypes.c_void_p()
    dev = ctypes.c_void_p()
    vol = ctypes.c_void_p()
    try:
        ole32.CoCreateInstance(ctypes.byref(_GUID.of("BCDE0395-E52F-467C-8E3D-C4579291692E")), None, 23,
                               ctypes.byref(_GUID.of("A95664D2-9614-4F35-A746-DE8DB63617E6")), ctypes.byref(enum))
        if not enum:
            raise OSError("audio device enumerator unavailable")
        _vcall(enum, 4, (ctypes.c_int, 0), (ctypes.c_int, 1), (ctypes.POINTER(ctypes.c_void_p), ctypes.byref(dev)))  # default speakers
        _vcall(dev, 3, (ctypes.POINTER(_GUID), ctypes.byref(_GUID.of("5CDF2C82-841E-4546-9722-0CF74078229A"))),
               (ctypes.c_uint32, 23), (ctypes.c_void_p, None), (ctypes.POINTER(ctypes.c_void_p), ctypes.byref(vol)))
        cur = ctypes.c_float()
        _vcall(vol, 9, (ctypes.POINTER(ctypes.c_float), ctypes.byref(cur)))        # GetMasterVolumeLevelScalar
        if delta is None:
            new = next_volume_level(cur.value * 100, direction) / 100.0
        else:
            new = max(0, min(100, int(round(cur.value * 100)) + int(delta))) / 100.0
        _vcall(vol, 7, (ctypes.c_float, new), (ctypes.c_void_p, None))             # SetMasterVolumeLevelScalar
        if direction > 0 or (delta or 0) > 0:
            _vcall(vol, 14, (ctypes.c_int, 0), (ctypes.c_void_p, None))            # raising the volume also unmutes
        return int(round(new * 100))
    finally:
        for p in (vol, dev, enum):
            if p:
                ctypes.WINFUNCTYPE(ctypes.c_ulong, ctypes.c_void_p)(
                    ctypes.cast(p, ctypes.POINTER(ctypes.POINTER(ctypes.c_void_p))).contents[2])(p)   # IUnknown::Release
        if inited:
            ole32.CoUninitialize()


def run_shortcut(shortcut_id):
    """Returns an optional short message for the Desk Pod to show."""
    keys = SHORTCUTS[shortcut_id][1]
    if keys is None:
        return lock_workstation()
    if shortcut_id in ("volume_up", "volume_down"):
        sign = 1 if shortcut_id == "volume_up" else -1
        try:
            return f"Volume {change_volume(sign)}%"
        except OSError as exc:   # audio API unavailable: fall back to the volume key (2% per press on most PCs)
            log.warning("exact volume change failed (%s); using the volume key instead", exc)
    press_keys([VK[k] for k in keys])
    return None


# ---- custom shortcuts: "ctrl+shift+n" style combinations (a chord only, never typed text)
MODIFIERS = {"ctrl": 0x11, "control": 0x11, "shift": 0x10, "alt": 0x12, "win": 0x5B, "windows": 0x5B, "cmd": 0x5B,
             "super": 0x5B, "meta": 0x5B}
MOD_ORDER = ["ctrl", "shift", "alt", "win"]
KEY_NAMES = {
    "enter": 0x0D, "return": 0x0D, "esc": 0x1B, "escape": 0x1B, "tab": 0x09, "space": 0x20, "backspace": 0x08,
    "delete": 0x2E, "del": 0x2E, "insert": 0x2D, "ins": 0x2D, "home": 0x24, "end": 0x23, "pageup": 0x21, "pgup": 0x21,
    "pagedown": 0x22, "pgdn": 0x22, "left": 0x25, "up": 0x26, "right": 0x27, "down": 0x28, "printscreen": 0x2C,
    "prtsc": 0x2C, "comma": 0xBC, ",": 0xBC, "period": 0xBE, ".": 0xBE, "slash": 0xBF, "/": 0xBF,
    "semicolon": 0xBA, ";": 0xBA, "quote": 0xDE, "'": 0xDE, "minus": 0xBD, "-": 0xBD, "equals": 0xBB, "=": 0xBB,
    "grave": 0xC0, "`": 0xC0, "lbracket": 0xDB, "[": 0xDB, "rbracket": 0xDD, "]": 0xDD, "backslash": 0xDC, "\\": 0xDC,
    "volumemute": 0xAD, "mute": 0xAD, "volumedown": 0xAE, "volumeup": 0xAF, "nexttrack": 0xB0, "prevtrack": 0xB1,
    "stopmedia": 0xB2, "playpause": 0xB3,
}
for _i in range(26):
    KEY_NAMES[chr(97 + _i)] = 0x41 + _i
for _i in range(10):
    KEY_NAMES[str(_i)] = 0x30 + _i
for _i in range(1, 25):
    KEY_NAMES[f"f{_i}"] = 0x6F + _i
CODE_TO_NAME = {}
for _n, _c in KEY_NAMES.items():   # canonical (shortest, first-defined readable) name per virtual-key code
    CODE_TO_NAME.setdefault(_c, _n)
CODE_TO_NAME.update({0x0D: "enter", 0x1B: "esc", 0x2E: "delete", 0x2D: "insert", 0x21: "pageup", 0x22: "pagedown",
                     0xAD: "mute", 0xBC: "comma", 0xBE: "period", 0xBF: "slash", 0xBA: "semicolon", 0xDE: "quote",
                     0xBD: "minus", 0xBB: "equals", 0xC0: "grave", 0xDB: "lbracket", 0xDD: "rbracket", 0xDC: "backslash"})


def parse_keys(spec):
    """'Ctrl+Shift+N' -> ('ctrl+shift+n', [vk codes]). Raises ValueError for anything that is not a plain key chord."""
    if not isinstance(spec, str) or not (1 <= len(spec) <= 60):
        raise ValueError("Keys must be 1-60 characters, like ctrl+shift+n")
    parts = [p.strip().lower() for p in spec.split("+")]
    if any(not p for p in parts):
        raise ValueError("Use names between + signs, e.g. ctrl+alt+t (write the + key as 'equals')")
    mods, main = [], None
    for p in parts:
        if p in MODIFIERS:
            canon = {"control": "ctrl", "windows": "win", "cmd": "win", "super": "win", "meta": "win"}.get(p, p)
            if canon in mods:
                raise ValueError(f"'{canon}' is repeated")
            mods.append(canon)
        elif p in KEY_NAMES:
            if main is not None:
                raise ValueError("Only one non-modifier key is allowed in a shortcut")
            main = KEY_NAMES[p]
        else:
            raise ValueError(f"Unknown key '{p}'")
    mods.sort(key=MOD_ORDER.index)
    codes = [MODIFIERS[m] for m in mods] + ([main] if main is not None else [])
    names = mods + ([CODE_TO_NAME[main]] if main is not None else [])
    if not codes:
        raise ValueError("Enter at least one key")
    return "+".join(names), codes


def run_custom_keys(canon):
    canon, codes = parse_keys(canon)
    if canon == "win+l":
        return lock_workstation()
    press_keys(codes)


# --------------------------------------------------------------------------- validation

def validate_url(url):
    if not isinstance(url, str) or not (1 <= len(url) <= 2048):
        raise ValueError("URL must be 1-2048 characters")
    if not PRINTABLE_NO_SPACE.match(url):
        raise ValueError("URL may only contain printable ASCII without spaces (use punycode / %-encoding)")
    parts = urlsplit(url)
    if parts.scheme.lower() not in ("http", "https"):
        raise ValueError("Only http:// and https:// URLs are allowed")
    if not parts.hostname or not HOST_RE.match(parts.hostname):
        raise ValueError("URL has no valid host")
    if parts.username is not None or parts.password is not None:
        raise ValueError("URLs with embedded credentials are not allowed")
    try:
        parts.port
    except ValueError:
        raise ValueError("Invalid port in URL")
    return url


def validate_action(data, cfg):
    """Return a clean {id?, name, type, target} dict or raise ValueError."""
    if not isinstance(data, dict):
        raise ValueError("Action must be an object")
    name = data.get("name")
    if not isinstance(name, str) or not NAME_RE.match(name.strip()):
        raise ValueError("Name must be 1-24 chars: letters, digits, space and . , & ' + - ! / ( )")
    kind = data.get("type")
    if kind not in ACTION_TYPES:
        raise ValueError("Type must be website, app or shortcut")
    extra = {}
    if kind == "app" and data.get("path"):
        path, args = validate_program(data.get("path"), data.get("args", []), cfg)
        target = Path(os.path.expandvars(path)).name
        extra = {"path": path, "args": args}
    elif kind == "shortcut" and data.get("keys"):
        if not cfg.get("allow_custom_shortcuts", True):
            raise ValueError("Custom shortcuts are disabled (config.json -> allow_custom_shortcuts)")
        target, _ = parse_keys(data.get("keys"))
        extra = {"keys": target}
    else:
        target = data.get("target")
        if not isinstance(target, str):
            raise ValueError("Target is required")
        if kind == "website":
            target = validate_url(target.strip())
        elif kind == "app":
            if target not in cfg["allowed_apps"]:
                raise ValueError("App is not in the allowlist (config.json -> allowed_apps)")
        else:
            if target not in SHORTCUTS:
                raise ValueError("Unknown shortcut")
    return {"name": name.strip(), "type": kind, "target": target, **extra,
            "icon": validate_icon(data.get("icon", "auto"))}


PROGRAM_EXTS = (".exe", ".bat", ".cmd", ".com", ".lnk")


def validate_program(path, args, cfg):
    """Custom application: an .exe/.bat/.cmd/.com/.lnk (absolute path, or a name found on PATH) plus plain arguments.
    Nothing is passed through a shell. Creating these requires the local dashboard and the API token."""
    if not cfg.get("allow_custom_apps", True):
        raise ValueError("Custom applications are disabled (config.json -> allow_custom_apps)")
    if not isinstance(path, str):
        raise ValueError("Path is required")
    path = path.strip().strip('"')
    if not (1 <= len(path) <= 260) or any(ord(c) < 32 for c in path) or any(c in path for c in '"<>|*?'):
        raise ValueError("Path must be 1-260 characters without quotes or wildcards")
    expanded = os.path.expandvars(path)
    if Path(expanded).suffix.lower() not in PROGRAM_EXTS:
        raise ValueError("Only " + ", ".join(PROGRAM_EXTS) + " files can be launched")
    if expanded.replace("/", "\\").startswith("\\\\"):   # also catches //host/share, and never touches the network
        raise ValueError("Network (UNC) paths are not allowed")
    if os.path.isabs(expanded):
        if not os.path.isfile(expanded):
            raise ValueError("That file does not exist on this PC")
    elif os.sep in expanded or "/" in expanded or ":" in expanded:
        raise ValueError("Use a full path (C:\\...) or just a program name that is on PATH")
    elif not shutil.which(expanded):
        raise ValueError("That program was not found on PATH - use its full path")
    if isinstance(args, str):
        import shlex
        args = [a.strip('"') for a in shlex.split(args, posix=False)]
    if not isinstance(args, list) or len(args) > 8 or not all(isinstance(a, str) and len(a) <= 260 and
                                                              not any(ord(c) < 32 for c in a) for a in args):
        raise ValueError("Arguments: up to 8, each up to 260 characters")
    if args and Path(expanded).suffix.lower() == ".lnk":
        raise ValueError("Shortcut (.lnk) files cannot take arguments")
    return path, args


def start_menu_apps():
    """Installed apps for the dashboard's picker: the .lnk files in the Start Menu folders."""
    roots = [os.path.expandvars(r"%ProgramData%\Microsoft\Windows\Start Menu\Programs"),
             os.path.expandvars(r"%APPDATA%\Microsoft\Windows\Start Menu\Programs")]
    found = {}
    for root in roots:
        for dirpath, _dirs, files in os.walk(root):
            for f in files:
                if f.lower().endswith(".lnk") and not f.lower().startswith("uninstall"):
                    found.setdefault(f[:-4].lower(), {"name": f[:-4], "path": os.path.join(dirpath, f)})
            if len(found) > 800:
                break
    return sorted(found.values(), key=lambda a: a["name"].lower())


def validate_icon(icon):
    if icon not in ICON_IDS:
        raise ValueError("Unknown icon")
    return icon


# --------------------------------------------------------------------------- state

class State:
    def __init__(self, cfg):
        self.cfg = cfg
        self.lock = threading.Lock()
        self.fail_log = {}      # ip -> [timestamps of recent auth failures]
        self.last_exec = 0.0
        self.rev = 1            # bumped on every change so the Desk Pod can tell when its list is stale
        self.actions = self._load_actions()

    def _migrate_legacy(self, data):
        """Convert the earlier FastAPI version's schema (kind/url/app_id/shortcut_id)."""
        app_names = {"calculator": "Calculator", "notepad": "Notepad", "task_manager": "Task Manager",
                     "paint": "Paint", "file_explorer": "File Explorer"}
        out = []
        for a in data:
            if not isinstance(a, dict) or not a.get("enabled", True):
                continue
            kind = a.get("kind")
            target = {"website": a.get("url"), "app": app_names.get(a.get("app_id")),
                      "shortcut": a.get("shortcut_id")}.get(kind)
            try:
                clean = validate_action({"name": a.get("name"), "type": kind, "target": target}, self.cfg)
            except ValueError as exc:
                log.warning("dropping legacy action %r: %s", a.get("name"), exc)
                continue
            raw_id = str(a.get("id", ""))
            out.append(dict(clean, id=raw_id if re.fullmatch(r"[0-9a-f]{8}", raw_id) else uuid.uuid4().hex[:8]))
        return out

    def _load_actions(self):
        if ACTIONS_PATH.exists():
            try:
                data = json.loads(ACTIONS_PATH.read_text(encoding="utf-8"))
            except (OSError, json.JSONDecodeError):
                log.warning("actions.json unreadable; starting empty")
                return []
            if not isinstance(data, list):
                return []
            if any(isinstance(a, dict) and "kind" in a for a in data):
                backup = ACTIONS_PATH.with_name("actions.legacy.json")
                if not backup.exists():
                    backup.write_text(json.dumps(data, indent=2), encoding="utf-8")
                migrated = self._migrate_legacy(data)
                self._save(migrated)
                log.info("migrated %d legacy actions (original kept as %s)", len(migrated), backup.name)
                return migrated
            return [a for a in data if isinstance(a, dict) and "id" in a]
        seed = [
            {"name": "YouTube", "type": "website", "target": "https://www.youtube.com"},
            {"name": "Notepad", "type": "app", "target": "Notepad"},
            {"name": "Show Desktop", "type": "shortcut", "target": "show_desktop"},
            {"name": "Mute", "type": "shortcut", "target": "volume_mute"},
        ]
        actions = [dict(a, id=uuid.uuid4().hex[:8]) for a in seed]
        self._save(actions)
        return actions

    @staticmethod
    def _save(actions):
        tmp = ACTIONS_PATH.with_suffix(".tmp")
        tmp.write_text(json.dumps(actions, indent=2), encoding="utf-8")
        os.replace(tmp, ACTIONS_PATH)

    def add(self, clean):
        with self.lock:
            if len(self.actions) >= self.cfg["max_actions"]:
                raise ValueError(f"Action limit reached ({self.cfg['max_actions']})")
            action = dict(clean, id=uuid.uuid4().hex[:8])
            self.actions.append(action)
            self._save(self.actions)
            self.rev += 1
            return action

    def delete(self, action_id):
        with self.lock:
            kept = [a for a in self.actions if a["id"] != action_id]
            if len(kept) == len(self.actions):
                return False
            self.actions = kept
            self._save(kept)
            self._remove_icon_file(action_id)
            self.rev += 1
            return True

    @staticmethod
    def _icon_path(action_id):
        return ICONS_DIR / (action_id + ".bin")   # action ids are validated as 8 hex chars before they get here

    def _remove_icon_file(self, action_id):
        try:
            self._icon_path(action_id).unlink()
        except OSError:
            pass

    def set_icon(self, action_id, icon):
        with self.lock:
            for a in self.actions:
                if a["id"] == action_id:
                    if a.get("icon") == "custom":
                        self._remove_icon_file(action_id)
                    a["icon"] = icon
                    a.pop("ih", None)
                    self._save(self.actions)
                    self.rev += 1
                    return dict(a)
            return None

    def set_custom_icon(self, action_id, data):
        with self.lock:
            for a in self.actions:
                if a["id"] == action_id:
                    ICONS_DIR.mkdir(exist_ok=True)
                    path = self._icon_path(action_id)
                    tmp = path.with_suffix(".tmp")
                    tmp.write_bytes(data)
                    os.replace(tmp, path)
                    a["icon"] = "custom"
                    a["ih"] = format(zlib.crc32(data) & 0xFFFFFFFF, "08x")   # lets the Desk Pod notice a changed image
                    self._save(self.actions)
                    self.rev += 1
                    return dict(a)
            return None

    def read_custom_icon(self, action_id):
        with self.lock:
            if not any(a["id"] == action_id and a.get("icon") == "custom" for a in self.actions):
                return None
            try:
                return self._icon_path(action_id).read_bytes()
            except OSError:
                return None

    def get(self, action_id):
        with self.lock:
            return next((dict(a) for a in self.actions if a["id"] == action_id), None)

    def snapshot(self):
        with self.lock:
            return [dict(a) for a in self.actions]

    # brute-force throttle: 10 failures per 60 s per IP -> locked out until the window clears
    def locked_out(self, ip):
        now = time.time()
        with self.lock:
            recent = [t for t in self.fail_log.get(ip, []) if now - t < 60]
            self.fail_log[ip] = recent
            return len(recent) >= 10

    def record_failure(self, ip):
        with self.lock:
            self.fail_log.setdefault(ip, []).append(time.time())

    def exec_cooldown(self):
        with self.lock:
            now = time.monotonic()
            if now - self.last_exec < 0.25:
                return True
            self.last_exec = now
            return False


def execute(action, cfg):
    clean = validate_action(action, cfg)  # re-validate even though it came from our own file
    kind, target = clean["type"], clean["target"]
    message = None   # optional short text for the Desk Pod toast (e.g. "Volume 60%")
    if kind == "website":
        if not webbrowser.open(target, new=2):
            raise RuntimeError("Could not open the default browser")
    elif kind == "app":
        entry = {"path": clean["path"], "args": clean["args"]} if "path" in clean else cfg["allowed_apps"][target]
        exe = os.path.expandvars(entry["path"])
        resolved = shutil.which(exe) or exe
        if not Path(resolved).exists():
            raise FileNotFoundError(f"{target}: executable not found ({exe})")
        if resolved.lower().endswith(".lnk"):
            os.startfile(resolved)   # Start Menu shortcut: let Windows resolve it
        else:
            flags = getattr(subprocess, "DETACHED_PROCESS", 0) | getattr(subprocess, "CREATE_NEW_PROCESS_GROUP", 0)
            subprocess.Popen([resolved, *entry["args"]], shell=False, close_fds=True, creationflags=flags)
    elif "keys" in clean:
        run_custom_keys(clean["keys"])
    else:
        message = run_shortcut(target)
    log.info("executed %s '%s' (%s)", kind, clean["name"], target)
    return message


# --------------------------------------------------------------------------- HTTP

STATIC_FILES = {
    "/": ("index.html", "text/html; charset=utf-8"),
    "/index.html": ("index.html", "text/html; charset=utf-8"),
    "/app.js": ("app.js", "application/javascript; charset=utf-8"),
    "/style.css": ("style.css", "text/css; charset=utf-8"),
    "/logo.png": ("logo.png", "image/png"),
}
CSP = ("default-src 'none'; script-src 'self'; style-src 'self'; connect-src 'self'; img-src 'self' data: blob:; "
       "base-uri 'none'; form-action 'none'; frame-ancestors 'none'")


class Handler(BaseHTTPRequestHandler):
    server_version = "DeskPod"
    sys_version = ""
    state = None  # set in main()

    def log_message(self, fmt, *args):
        log.info("%s %s", self.client_address[0], fmt % args)

    # -- helpers
    def _ip(self):
        return ipaddress.ip_address(self.client_address[0])

    def _is_local(self):
        port = self.state.cfg["port"]
        host = (self.headers.get("Host") or "").lower()
        return self._ip().is_loopback and host in (f"127.0.0.1:{port}", f"localhost:{port}")

    def _send(self, code, obj=None, raw=None, ctype="application/json"):
        body = raw if raw is not None else json.dumps(obj if obj is not None else {}).encode()
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("X-Content-Type-Options", "nosniff")
        if ctype.startswith("text/html"):
            self.send_header("Content-Security-Policy", CSP)
            self.send_header("X-Frame-Options", "DENY")
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(body)

    def _error(self, code, msg):
        self._send(code, {"error": msg})

    def _authenticated(self):
        ip = str(self._ip())
        if self.state.locked_out(ip):
            self._error(429, "too many failed attempts")
            return False
        header = self.headers.get("Authorization", "")
        supplied = header[7:] if header.startswith("Bearer ") else ""
        if not hmac.compare_digest(supplied.encode(), self.state.cfg["api_token"].encode()):
            self.state.record_failure(ip)
            log.warning("auth failure from %s", ip)
            self._error(401, "invalid token")
            return False
        if not self._ip().is_loopback:
            DEVICES.add(ip)                  # a paired Desk Pod: told to unpair when the app closes
        return True

    def _json_body(self):
        try:
            length = int(self.headers.get("Content-Length", "0"))
        except ValueError:
            raise ValueError("Bad Content-Length")
        if length < 0 or length > MAX_BODY:
            raise ValueError("Body too large")
        if length == 0:
            return {}
        try:
            return json.loads(self.rfile.read(length).decode("utf-8"))
        except (UnicodeDecodeError, json.JSONDecodeError):
            raise ValueError("Body must be valid JSON")

    def _raw_body(self, expected):
        try:
            length = int(self.headers.get("Content-Length", "0"))
        except ValueError:
            raise ValueError("Bad Content-Length")
        if length != expected:
            raise ValueError(f"Body must be exactly {expected} bytes")
        data = self.rfile.read(length)
        if len(data) != expected:
            raise ValueError("Short body")
        return data

    # -- routing
    def do_GET(self):
        self._dispatch("GET")

    def do_POST(self):
        self._dispatch("POST")

    def do_DELETE(self):
        self._dispatch("DELETE")

    def _dispatch(self, method):
        try:
            if not any(self._ip() in n for n in self.state.cfg["_networks"]):
                return self._error(403, "forbidden")
            path = urlsplit(self.path).path

            if method == "GET" and path in STATIC_FILES:
                if not self._is_local():
                    return self._error(403, "dashboard is only available at http://127.0.0.1")
                name, ctype = STATIC_FILES[path]
                try:
                    return self._send(200, raw=(STATIC_DIR / name).read_bytes(), ctype=ctype)
                except OSError:
                    return self._error(404, "not found")

            if method == "GET" and path == "/api/local-token" and self._is_local():
                # Same trust level as config.json on this PC; other websites cannot read it (no CORS headers, Host is checked).
                return self._send(200, {"token": self.state.cfg["api_token"]})
            if not path.startswith("/api/"):
                return self._error(404, "not found")
            if not self._authenticated():
                return
            self._api(method, path)
        except ValueError as exc:
            self._error(400, str(exc))
        except Exception:
            log.exception("unhandled error")
            self._error(500, "internal error")

    # ---- Desk Pod cast: screen mirroring + system audio for the Desk Pod's Bluetooth speaker
    cast = None  # set in main()

    def _cast_ready(self):
        if self.cast is None:
            self._error(503, "cast module unavailable: " + (CAST_IMPORT_ERROR if castmod is None else "not initialised"))
            return False
        if not self.state.cfg.get("allow_cast", True):
            self._error(403, "casting is disabled (config.json -> allow_cast)")
            return False
        return True

    def _begin_stream(self):
        self.send_response(200)
        self.send_header("Content-Type", "application/octet-stream")
        self.send_header("Cache-Control", "no-store")
        self.send_header("Connection", "close")
        self.end_headers()
        self.close_connection = True
        self.connection.settimeout(10)   # a stalled client must not hold the capture forever

    def _persist_cast(self):
        try:
            cfg = json.loads(CONFIG_PATH.read_text(encoding="utf-8"))
            cfg["cast"] = self.cast.settings()
            CONFIG_PATH.write_text(json.dumps(cfg, indent=2), encoding="utf-8")
        except (OSError, ValueError) as exc:
            log.warning("could not save cast settings: %s", exc)

    def _cast_api(self, method, path):
        if not self._cast_ready():
            return
        cs = self.cast
        if method == "GET" and path == "/api/cast/info":
            try:
                volume = change_volume(0, delta=0)            # read only
            except (OSError, RuntimeError):
                volume = -1
            return self._send(200, {"title": castmod.now_playing(), "playing": cs.is_playing(), "volume": volume,
                                    "settings": cs.settings(), "video": castmod.Image is not None,
                                    "audio": castmod.np is not None,
                                    "secondary": castmod.secondary_monitor() is not None})
        if method == "POST" and path == "/api/cast/media":
            codes = {"playpause": 0xB3, "next": 0xB0, "prev": 0xB1, "stop": 0xB2}
            cmd = self._json_body().get("cmd")
            if cmd not in codes:
                raise ValueError("unknown media command")
            press_keys([codes[cmd]])
            return self._send(200, {"ok": True})
        if method == "POST" and path == "/api/cast/volume":   # fine steps from the Desk Pod's dial
            delta = int(self._json_body().get("delta", 0))
            if not -20 <= delta <= 20:
                raise ValueError("delta must be between -20 and 20")
            return self._send(200, {"volume": change_volume(1 if delta > 0 else -1, delta=delta)})
        if method == "POST" and path in ("/api/cast/sync", "/api/cast/source", "/api/cast/preset"):
            body = self._json_body()
            if path.endswith("sync"):
                update = {"video_delay_ms": body.get("video_delay_ms", cs.video_delay_ms)}
            elif path.endswith("source"):
                if body.get("mode") not in ("screen", "secondary", "youtube"):
                    raise ValueError("mode must be 'screen', 'secondary' or 'youtube'")
                update = {"source": body["mode"]}
            else:
                if body.get("name") not in castmod.PRESETS:
                    raise ValueError("unknown preset")
                update = {"preset": body["name"]}
            settings = cs.update(update)
            self._persist_cast()
            return self._send(200, settings)
        if method == "POST" and path == "/api/cast/bluetooth":   # opens Windows' Bluetooth page so a speaker can be paired
            os.startfile("ms-settings:bluetooth")
            return self._send(200, {"ok": True})
        if method == "GET" and path == "/api/cast/viz":
            return self._stream_viz()
        if method == "GET" and path == "/api/cast/video":
            return self._stream_video()
        return self._error(404, "not found")

    def _stream_viz(self):
        """10-byte frames at 20 Hz: 0xA5, eight band levels (0-255), playing flag. Drives the Desk Pod's equalizer."""
        cs = self.cast
        try:
            meter = cs.acquire_meter()
        except RuntimeError as exc:
            return self._error(503, str(exc))
        epoch = cs.new_epoch("viz")
        log.info("cast equalizer: Desk Pod connected (system mix %s Hz)", meter.mix_rate)
        try:
            self._begin_stream()
            while cs.viz_epoch == epoch and meter.is_alive():
                self.wfile.write(b"\xA5" + meter.get_bands() + (b"\x01" if meter.playing() else b"\x00"))
                time.sleep(0.05)
        except OSError:
            pass
        finally:
            cs.release_meter()
            log.info("cast equalizer: stream ended")

    def _stream_video(self):
        cs = self.cast
        try:
            grab = cs.grabber()
        except RuntimeError as exc:
            return self._error(503, str(exc))
        epoch = cs.new_epoch("video")
        pending = collections.deque()        # (time to show, jpeg): holds the picture back to match the Bluetooth audio delay
        log.info("cast video: Desk Pod connected (source %s)", cs.source)
        try:
            self._begin_stream()
            while cs.video_epoch == epoch:
                t0 = time.time()
                grab.source, grab.quality = cs.source, cs.quality     # settings can change while streaming
                pending.append((t0 + cs.video_delay_ms / 1000.0, grab.frame()))
                due, now = None, time.time()
                while pending and pending[0][0] <= now:
                    due = pending.popleft()[1]                          # if several are due, show only the newest
                if due is not None:
                    self.wfile.write(struct.pack(">I", len(due)) + due)
                time.sleep(max(0.0, 1.0 / cs.fps - (time.time() - t0)))
        except (OSError, RuntimeError) as exc:      # Desk Pod left, or the chosen display / window disappeared
            if not isinstance(exc, OSError):
                log.warning("cast video: %s", exc)
        finally:
            log.info("cast video: stream ended")

    # ---- Desk Pod music: MP3 streams played by the Desk Pod's own speaker
    music = None  # set in main()

    def _music_api(self, method, path):
        if self.music is None:
            return self._error(503, "music module unavailable: " + MUSIC_IMPORT_ERROR)
        if not self.state.cfg.get("allow_music", True):
            return self._error(403, "music is disabled (config.json -> allow_music)")
        mu = self.music
        query = parse_qs(urlsplit(self.path).query)
        arg = lambda k, d="": (query.get(k) or [d])[0]
        if method == "GET" and path == "/api/music/info":
            return self._send(200, mu.info())
        if method == "GET" and path == "/api/music/list":
            src = arg("src")
            if src == "radio":
                return self._send(200, mu.station_items())
            if src == "file":
                return self._send(200, mu.track_page(max(0, int(arg("offset", "0"))), min(50, max(1, int(arg("limit", "30"))))))
            if src == "youtube":
                q = arg("q").strip()[:80]
                if not q:
                    raise ValueError("empty search")
                try:
                    return self._send(200, mu.search_youtube(q))
                except RuntimeError as exc:
                    return self._error(503, str(exc))
                except Exception as exc:
                    log.warning("youtube search failed: %s", exc)
                    return self._error(502, "search failed")
            raise ValueError("unknown source")
        if method == "GET" and path == "/api/music/stream":
            return self._stream_music(arg("src"), arg("id"), arg("title")[:90])
        return self._error(404, "not found")

    def _stream_music(self, src, ident, title):
        mu = self.music
        if src not in ("radio", "file", "youtube"):
            raise ValueError("unknown source")
        if src != "youtube" and not ident.isdigit():
            raise ValueError("bad id")
        epoch = mu.new_epoch()           # a new request replaces whatever stream is still running
        started = []

        def write(data):
            if not started:
                self.send_response(200)
                self.send_header("Content-Type", "audio/mpeg")
                self.send_header("Cache-Control", "no-store")
                self.send_header("Connection", "close")
                self.end_headers()
                self.close_connection = True
                self.connection.settimeout(300)     # a paused Desk Pod stops reading; TCP then holds the stream
                started.append(1)
            self.wfile.write(data)

        log.info("music: %s %s", src, ident)
        try:
            if src == "radio":
                mu.stream_radio(int(ident), write, epoch)
            elif src == "file":
                mu.stream_file(int(ident), write, epoch)
            else:
                mu.stream_youtube(ident, write, epoch, title)
        except (OSError, ConnectionError):
            pass                         # Desk Pod stopped listening
        except (ValueError, RuntimeError) as exc:
            if not started:
                return self._error(503 if isinstance(exc, RuntimeError) else 400, str(exc))
        except Exception as exc:
            log.warning("music stream failed: %s", exc)
            if not started:
                return self._error(502, "stream failed")
        else:
            if not started:               # the source ended before producing any audio
                return self._error(502, "No audio received (check ffmpeg / yt-dlp)")
        finally:
            log.info("music: stream ended")

    def _admin_cast(self, method, path):
        if self.cast is None:
            return self._error(503, "cast module unavailable: " + (CAST_IMPORT_ERROR if castmod is None else ""))
        cs = self.cast
        if method == "GET" and path == "/api/admin/cast":
            return self._send(200, {"settings": cs.settings(), "allowed": bool(self.state.cfg.get("allow_cast", True)),
                                    "video": castmod.Image is not None, "audio": castmod.np is not None,
                                    "secondary": castmod.secondary_monitor() is not None,
                                    "windows": [t for _h, t, _r in castmod.list_windows()][:40]})
        if method == "POST" and path == "/api/admin/cast":
            settings = cs.update(self._json_body())
            cfg = json.loads(CONFIG_PATH.read_text(encoding="utf-8"))
            cfg["cast"] = settings
            CONFIG_PATH.write_text(json.dumps(cfg, indent=2), encoding="utf-8")
            return self._send(200, settings)
        if method == "GET" and path == "/api/admin/cast/preview":
            try:
                return self._send(200, raw=cs.grabber().frame(), ctype="image/jpeg")
            except RuntimeError as exc:
                return self._error(503, str(exc))
        return self._error(404, "not found")

    def _api(self, method, path):
        st = self.state

        # ---- endpoints the ESP32 may use
        if method == "GET" and path == "/api/actions":
            out = []
            for a in st.snapshot():
                item = {"id": a["id"], "name": a["name"], "type": a["type"], "icon": a.get("icon", "auto")}
                if item["icon"] == "custom":
                    item["ih"] = a.get("ih", "")
                out.append(item)
            return self._send(200, {"rev": st.rev, "actions": out})

        m = re.fullmatch(r"/api/icon/([0-9a-f]{8})", path)
        if method == "GET" and m:
            data = st.read_custom_icon(m.group(1))
            if data is None:
                return self._error(404, "no custom icon")
            return self._send(200, raw=data, ctype="application/octet-stream")

        if method == "GET" and path == "/api/status":
            return self._send(200, system_status())

        if method == "POST" and path == "/api/execute":
            action_id =self._json_body().get("id")
            action = st.get(action_id) if isinstance(action_id, str) else None
            if action is None:
                return self._error(404, "unknown action")
            if st.exec_cooldown():
                return self._error(429, "slow down")
            try:
                message = execute(action, st.cfg)
            except (ValueError, PermissionError, FileNotFoundError, RuntimeError, OSError) as exc:
                log.warning("execute failed: %s", exc)
                return self._error(422, str(exc)[:80])
            return self._send(200, {"ok": True, "name": action["name"], "message": message or ""})

        if path.startswith("/api/cast/"):
            return self._cast_api(method, path)
        if path.startswith("/api/music/"):
            return self._music_api(method, path)
        if method == "GET" and path == "/api/input":          # the Desk Pod's keyboard screen asks for typed text
            with TYPING_LOCK:
                TYPING["polled"] = time.time()
                text, submit = TYPING["text"], TYPING["submit"]
                TYPING["text"] = None
            return self._send(200, {"text": text, "submit": submit} if text is not None else {})

        # ---- management endpoints: loopback + localhost Host header only
        if path.startswith("/api/admin/"):
            if not self._is_local():
                return self._error(403, "admin API is only available from this PC")
            if path == "/api/admin/pair":
                if method == "GET":
                    with PAIR_LOCK:
                        now = time.time()
                        waiting = sum(1 for v in PAIRING.values() if now - v["t"] <= 20)
                    return self._send(200, {"waiting": waiting})
                if method == "POST":
                    code = str(self._json_body().get("code", "")).strip().replace(" ", "")
                    if not re.fullmatch(r"[0-9]{6}", code):
                        raise ValueError("Enter the 6 digits shown on the Desk Pod")
                    with PAIR_LOCK:
                        now = time.time()
                        hit = next(((k, v) for k, v in PAIRING.items() if v["code"] == code and now - v["t"] <= 20), None)
                    if hit is None:
                        return self._error(404, "No Desk Pod is showing that code. Check the digits, and that it is on the same Wi-Fi.")
                    import socket
                    packet = f"DPP2:{hit[0]}:{code}:{st.cfg['api_token']}".encode()
                    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
                    try:
                        for _ in range(3):                 # UDP: send a few times
                            s.sendto(packet, (hit[1]["ip"], st.cfg["discovery_port"] + 2))
                            time.sleep(0.25)
                    finally:
                        s.close()
                    with PAIR_LOCK:
                        PAIRING.pop(hit[0], None)
                    log.info("paired Desk Pod %s at %s", hit[0], hit[1]["ip"])
                    return self._send(200, {"ok": True})
            if path == "/api/admin/input":
                if method == "GET":                            # is the Desk Pod showing its keyboard right now?
                    with TYPING_LOCK:
                        waiting = time.time() - TYPING["polled"] < 4
                    return self._send(200, {"waiting": waiting})
                if method == "POST":
                    body = self._json_body()
                    text = body.get("text")
                    if not isinstance(text, str) or not TYPING_RE.match(text):
                        raise ValueError("text must be up to 64 plain ASCII characters")
                    with TYPING_LOCK:
                        TYPING["text"], TYPING["submit"] = text, bool(body.get("submit"))
                    return self._send(200, {"ok": True})
            if method == "GET" and path == "/api/admin/actions":
                return self._send(200, {"actions": st.snapshot(), "max": st.cfg["max_actions"]})
            if method == "GET" and path == "/api/admin/options":
                return self._send(200, {
                    "apps": sorted(st.cfg["allowed_apps"]),
                    "shortcuts": [{"id": k, "label": v[0]} for k, v in SHORTCUTS.items()],
                    "icons": ICON_IDS,
                    "custom_apps": bool(st.cfg.get("allow_custom_apps", True)),
                    "custom_shortcuts": bool(st.cfg.get("allow_custom_shortcuts", True)),
                })
            if path in ("/api/admin/cast", "/api/admin/cast/preview"):
                return self._admin_cast(method, path)
            if method == "GET" and path == "/api/admin/apps/scan":
                if not st.cfg.get("allow_custom_apps", True):
                    return self._error(403, "custom applications are disabled in config.json")
                return self._send(200, {"apps": start_menu_apps()})
            m = re.fullmatch(r"/api/admin/actions/([0-9a-f]{8})/icon-image", path)
            if method == "POST" and m:
                action = st.set_custom_icon(m.group(1), self._raw_body(ICON_BYTES))
                if action is None:
                    return self._error(404, "unknown action")
                log.info("action %s custom icon uploaded (%s)", m.group(1), action["ih"])
                return self._send(200, action)
            m = re.fullmatch(r"/api/admin/actions/([0-9a-f]{8})/icon", path)
            if method == "POST" and m:
                icon = validate_icon(self._json_body().get("icon"))
                action = st.set_icon(m.group(1), icon)
                if action is None:
                    return self._error(404, "unknown action")
                log.info("action %s icon -> %s", m.group(1), icon)
                return self._send(200, action)
            if method == "POST" and path == "/api/admin/actions":
                clean = validate_action(self._json_body(), st.cfg)
                action = st.add(clean)
                log.info("added action %s '%s'", action["id"], action["name"])
                return self._send(201, action)
            m = re.fullmatch(r"/api/admin/actions/([0-9a-f]{8})", path)
            if method == "DELETE" and m:
                if not st.delete(m.group(1)):
                    return self._error(404, "unknown action")
                log.info("deleted action %s", m.group(1))
                return self._send(200, {"ok": True})

        return self._error(404, "not found")


_cpu_prev = None
_cpu_lock = threading.Lock()


def system_status():
    """CPU %, RAM % and battery for the Desk Pod status screen (read-only, no extra packages)."""
    if sys.platform != "win32":
        return {"cpu": 0, "ram": 0, "battery": None, "charging": False}
    from ctypes import wintypes

    class FILETIME(ctypes.Structure):
        _fields_ = [("lo", wintypes.DWORD), ("hi", wintypes.DWORD)]

    class MEMORYSTATUSEX(ctypes.Structure):
        _fields_ = [("dwLength", wintypes.DWORD), ("dwMemoryLoad", wintypes.DWORD),
                    ("ullTotalPhys", ctypes.c_ulonglong), ("ullAvailPhys", ctypes.c_ulonglong),
                    ("ullTotalPageFile", ctypes.c_ulonglong), ("ullAvailPageFile", ctypes.c_ulonglong),
                    ("ullTotalVirtual", ctypes.c_ulonglong), ("ullAvailVirtual", ctypes.c_ulonglong),
                    ("sullAvailExtendedVirtual", ctypes.c_ulonglong)]

    class POWER(ctypes.Structure):
        _fields_ = [("ACLineStatus", ctypes.c_ubyte), ("BatteryFlag", ctypes.c_ubyte),
                    ("BatteryLifePercent", ctypes.c_ubyte), ("SystemStatusFlag", ctypes.c_ubyte),
                    ("BatteryLifeTime", wintypes.DWORD), ("BatteryFullLifeTime", wintypes.DWORD)]

    def times():
        idle, kern, user = FILETIME(), FILETIME(), FILETIME()
        ctypes.windll.kernel32.GetSystemTimes(ctypes.byref(idle), ctypes.byref(kern), ctypes.byref(user))
        q = lambda f: (f.hi << 32) | f.lo
        return q(idle), q(kern) + q(user)  # kernel time already includes idle time

    global _cpu_prev
    with _cpu_lock:
        now = times()
        if _cpu_prev is None:
            time.sleep(0.2)
            prev, now = now, times()
        else:
            prev = _cpu_prev
        _cpu_prev = now
    d_idle, d_total = now[0] - prev[0], now[1] - prev[1]
    cpu = round(100 * (1 - d_idle / d_total)) if d_total > 0 else 0

    mem = MEMORYSTATUSEX()
    mem.dwLength = ctypes.sizeof(MEMORYSTATUSEX)
    ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(mem))

    pw = POWER()
    ctypes.windll.kernel32.GetSystemPowerStatus(ctypes.byref(pw))
    battery = None if pw.BatteryLifePercent == 255 or pw.BatteryFlag & 128 else int(pw.BatteryLifePercent)
    return {"cpu": max(0, min(100, cpu)), "ram": int(mem.dwMemoryLoad),
            "battery": battery, "charging": pw.ACLineStatus == 1}


def discovery_responder(cfg):
    """Answers the ESP32's UDP broadcast "DPD1:<nonce>" with "DPA1:<port>:<HMAC-SHA256(token, nonce)>".

    The HMAC proves this is the real agent (the ESP32 only sends its token to a host that
    answers correctly) and the nonce stops replays. Nothing secret is disclosed.
    """
    import socket
    import hashlib
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        sock.bind(("0.0.0.0", cfg["discovery_port"]))
    except OSError as exc:
        log.warning("discovery disabled (UDP %d): %s", cfg["discovery_port"], exc)
        return
    key = cfg["api_token"].encode()
    while True:
        try:
            data, addr = sock.recvfrom(128)
            ip = ipaddress.ip_address(addr[0])
            if not any(ip in n for n in cfg["_networks"]):
                continue
            msg = data.decode("ascii", "strict")
            pr = re.fullmatch(r"DPP1:([0-9A-F]{12}):([0-9]{6})", msg)
            if pr:                                         # an unpaired Desk Pod shows this code on its screen
                with PAIR_LOCK:
                    now = time.time()
                    for k in [k for k, v in PAIRING.items() if now - v["t"] > 20]:
                        del PAIRING[k]
                    if len(PAIRING) < 8:
                        PAIRING[pr.group(1)] = {"ip": addr[0], "code": pr.group(2), "t": now}
                continue
            if not re.fullmatch(r"DPD1:[0-9a-f]{8,32}", msg):
                continue
            mac = hmac.new(key, msg[5:].encode(), hashlib.sha256).hexdigest()
            sock.sendto(f"DPA1:{cfg['port']}:{mac}".encode(), addr)
        except (OSError, UnicodeDecodeError, ValueError):
            continue


def run_yt_dlp(argv):
    """`DeskPod.exe --yt-dlp <args>`: lets the installed (frozen) app run yt-dlp as a child process that writes to a pipe."""
    import io
    sys.stdout = io.TextIOWrapper(os.fdopen(1, "wb", closefd=False), write_through=True)
    sys.stderr = io.TextIOWrapper(os.fdopen(2, "wb", closefd=False), write_through=True)
    import yt_dlp
    raise SystemExit(yt_dlp.main(argv))


def kill_children_on_exit():
    """Put this process in a job object that kills its children (ffmpeg, yt-dlp) when it ends, however it ends."""
    try:
        from ctypes import wintypes
        k32 = ctypes.windll.kernel32
        k32.CreateJobObjectW.restype = wintypes.HANDLE
        job = k32.CreateJobObjectW(None, None)

        class LIMITS(ctypes.Structure):
            _fields_ = [("a", ctypes.c_int64), ("b", ctypes.c_int64), ("LimitFlags", wintypes.DWORD),
                        ("c", ctypes.c_size_t), ("d", ctypes.c_size_t), ("e", wintypes.DWORD), ("f", ctypes.c_size_t),
                        ("g", wintypes.DWORD), ("h", wintypes.DWORD)]

        class EXT(ctypes.Structure):
            _fields_ = [("Basic", LIMITS), ("io", ctypes.c_uint64 * 6), ("p1", ctypes.c_size_t), ("p2", ctypes.c_size_t),
                        ("p3", ctypes.c_size_t), ("p4", ctypes.c_size_t)]
        info = EXT()
        info.Basic.LimitFlags = 0x2000      # JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
        k32.SetInformationJobObject(job, 9, ctypes.byref(info), ctypes.sizeof(info))
        k32.AssignProcessToJobObject(job, k32.GetCurrentProcess())
        globals()["_JOB"] = job              # keep the handle open for the life of the process
    except Exception as exc:
        log.warning("could not create job object: %s", exc)


def ensure_firewall():
    """Standalone exe: let the Desk Pod (same subnet only) reach it. One Windows permission prompt, asked once per location."""
    marker = DATA / "firewall.ok"
    exe = sys.executable
    try:
        if marker.exists() and marker.read_text(encoding="utf-8") == exe:
            return
        cmd = ('netsh advfirewall firewall delete rule name="Desk Pod" & netsh advfirewall firewall delete rule name="DeskPod" '
               'program="%s" & netsh advfirewall firewall add rule name="Desk Pod" dir=in action=allow program="%s" '
               'enable=yes profile=any remoteip=LocalSubnet' % (exe, exe))
        rc = ctypes.windll.shell32.ShellExecuteW(None, "runas", "cmd.exe", '/c ' + cmd, None, 0)
        if rc > 32:                          # the user accepted the prompt
            marker.write_text(exe, encoding="utf-8")
        else:
            log.warning("firewall access was not granted; the Desk Pod may not be able to connect")
    except Exception as exc:
        log.warning("firewall setup failed: %s", exc)


def unpair_on_exit(cfg):
    """Closing the app unpairs the Desk Pod: tell it to forget this PC, then change the token so the old one is useless.
    Message: UDP "DPU1:<HMAC-SHA256(token, "unpair")>" to the Desk Pod's port discovery_port+3 (only the paired device can verify it)."""
    import socket
    import hashlib
    packet = ("DPU1:" + hmac.new(cfg["api_token"].encode(), b"unpair", hashlib.sha256).hexdigest()).encode()
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
    try:
        for _ in range(3):                                   # UDP: send a few times
            for target in [*DEVICES, "255.255.255.255"]:
                try:
                    s.sendto(packet, (target, cfg["discovery_port"] + 3))
                except OSError:
                    pass
            time.sleep(0.15)
    finally:
        s.close()
    try:
        raw = json.loads(CONFIG_PATH.read_text(encoding="utf-8"))
        raw["api_token"] = secrets.token_urlsafe(24)
        CONFIG_PATH.write_text(json.dumps(raw, indent=2), encoding="utf-8")
    except (OSError, ValueError) as exc:
        log.warning("could not change the token on exit: %s", exc)
    log.info("unpaired %d Desk Pod(s) on exit", len(DEVICES))


_INSTANCE_LOCK = None


def main():
    if len(sys.argv) > 1 and sys.argv[1] == "--yt-dlp":
        run_yt_dlp(sys.argv[2:])
    setup_logging()
    cfg = load_config()
    Handler.state = State(cfg)
    Handler.cast = castmod.Cast(cfg) if castmod else None
    Handler.music = musicmod.Music(cfg) if musicmod else None
    url = f"http://127.0.0.1:{cfg['port']}"
    try:
        # Windows lets two programs share a port by default, so a named mutex is the real "already running" check.
        import ctypes
        global _INSTANCE_LOCK
        _INSTANCE_LOCK = ctypes.windll.kernel32.CreateMutexW(None, False, r"Local\DeskPodAgent")
        if ctypes.windll.kernel32.GetLastError() == 183:      # ERROR_ALREADY_EXISTS
            raise OSError("already running")
        server = ThreadingHTTPServer((cfg["host"], cfg["port"]), Handler)
    except OSError:                       # already running (double-clicked twice): bring its window to the front
        log.info("Desk Pod is already running; focusing its window")
        hwnd = ctypes.windll.user32.FindWindowW(None, WINDOW_TITLE)
        if hwnd:
            ctypes.windll.user32.ShowWindow(hwnd, 9)          # SW_RESTORE
            ctypes.windll.user32.SetForegroundWindow(hwnd)
        elif not FROZEN:
            webbrowser.open(url)
        return
    server.daemon_threads = True
    if FROZEN:
        kill_children_on_exit()
        ensure_firewall()
    threading.Thread(target=discovery_responder, args=(cfg,), daemon=True).start()
    if cfg["_created"]:
        log.info("First run: generated config.json. API token: %s", cfg["api_token"])
    else:
        log.info("API token is stored in %s", CONFIG_PATH)
    log.info("Dashboard: %s  (listening on %s)", url, cfg["host"])

    try:
        import webview                    # native window (Edge WebView2): closing it quits the whole app
    except ImportError:
        webview = None
    if webview is None:                   # development without pywebview: browser tab, Ctrl+C to stop
        if FROZEN:
            raise SystemExit("pywebview is missing from this build")
        threading.Timer(1.0, webbrowser.open, args=(url,)).start()
        try:
            server.serve_forever()
        except KeyboardInterrupt:
            log.info("shutting down")
        finally:
            unpair_on_exit(cfg)
            server.server_close()
        return
    threading.Thread(target=server.serve_forever, daemon=True).start()
    webview.create_window(WINDOW_TITLE, url, width=1000, height=800, min_size=(780, 560), background_color="#10141a")
    webview.start()                       # blocks until the window is closed
    log.info("window closed; exiting")
    unpair_on_exit(cfg)
    server.shutdown()
    server.server_close()
    logging.shutdown()
    # The job object ends ffmpeg / yt-dlp with us; a plain exit lets the single-file launcher clean up its temp folder.
    os._exit(0)


if __name__ == "__main__":
    main()
