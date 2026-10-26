"""Desk Pod music: the PC serves MP3 audio streams, the Desk Pod's own speaker plays them.

Sources
  - radio    : internet radio stations (plain HTTP MP3), relayed so the Desk Pod only talks to this agent
  - file     : MP3 files in the music folder (config.json -> music.dir); other formats need ffmpeg
  - youtube  : search with yt-dlp, play by transcoding to MP3 with ffmpeg (both must be installed; see README)

Streams are plain `audio/mpeg` over HTTP. The agent never accepts a path or URL from the Desk Pod: it sends an index
into the station list / scanned file list, or an 11-character YouTube video id.
"""
import os
import re
import shutil
import subprocess
import sys
import threading
import time
import http.client
import socket
import urllib.request
from pathlib import Path
from urllib.parse import urljoin, urlsplit

DEFAULT_STATIONS = [
    {"name": "SomaFM Groove Salad", "url": "http://ice1.somafm.com/groovesalad-128-mp3"},
    {"name": "SomaFM Lush", "url": "http://ice1.somafm.com/lush-128-mp3"},
    {"name": "SomaFM Deep Space One", "url": "http://ice1.somafm.com/deepspaceone-128-mp3"},
    {"name": "SomaFM Space Station", "url": "http://ice1.somafm.com/spacestation-128-mp3"},
    {"name": "SomaFM DEF CON Radio", "url": "http://ice1.somafm.com/defcon-128-mp3"},
    {"name": "Radio Paradise", "url": "http://stream.radioparadise.com/mp3-128"},
]
YT_ID = re.compile(r"^[A-Za-z0-9_-]{11}$")
MAX_TRACKS = 2000
NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)


def open_stream(url, headers, timeout=10, hops=3):
    """GET a radio stream. Plain http goes over IPv4 directly: urllib tries a dead IPv6 route first and stalls 10-15 s."""
    parts = urlsplit(url)
    if parts.scheme != "http" or not parts.hostname:
        return urllib.request.urlopen(urllib.request.Request(url, headers=headers), timeout=timeout)
    port = parts.port or 80
    ip = socket.getaddrinfo(parts.hostname, port, socket.AF_INET, socket.SOCK_STREAM)[0][4][0]
    conn = http.client.HTTPConnection(ip, port, timeout=timeout)
    conn.request("GET", (parts.path or "/") + ("?" + parts.query if parts.query else ""),
                 headers={"Host": parts.netloc, **headers})
    resp = conn.getresponse()
    if resp.status in (301, 302, 303, 307, 308) and hops > 0 and resp.getheader("Location"):
        target = urljoin(url, resp.getheader("Location"))
        conn.close()
        return open_stream(target, headers, timeout, hops - 1)
    if resp.status != 200:
        conn.close()
        raise RuntimeError("Station answered HTTP %d" % resp.status)
    return resp


def ffmpeg_path():
    root = getattr(sys, "_MEIPASS", None) or os.path.dirname(os.path.abspath(__file__))
    local = os.path.join(root, "tools", "ffmpeg.exe")   # bundled copy first
    return local if os.path.isfile(local) else shutil.which("ffmpeg")


def yt_dlp_available():
    try:
        import yt_dlp  # noqa: F401
        return True
    except ImportError:
        return False


def ascii_title(text, limit=90):
    """The Desk Pod's font is ASCII only: drop emoji / unsupported characters."""
    return re.sub(r"\s+", " ", re.sub(r"[^ -~]", "", text)).strip()[:limit]


def strip_id3(f):
    """Skip a leading ID3v2 tag (album art can be hundreds of KB the decoder would otherwise have to wade through)."""
    head = f.read(10)
    if len(head) == 10 and head[:3] == b"ID3":
        size = (head[6] & 0x7F) << 21 | (head[7] & 0x7F) << 14 | (head[8] & 0x7F) << 7 | (head[9] & 0x7F)
        f.seek(10 + size)
    else:
        f.seek(0)


class Music:
    def __init__(self, cfg):
        m = cfg.get("music", {}) if isinstance(cfg.get("music"), dict) else {}
        self.lock = threading.Lock()
        self.dir = os.path.expandvars(m.get("dir", r"%USERPROFILE%\Music"))
        self.stations = [dict(s) for s in m.get("stations", DEFAULT_STATIONS)
                         if isinstance(s, dict) and isinstance(s.get("name"), str) and isinstance(s.get("url"), str)]
        self.tracks = []              # [(title, path)]
        self.scanned_at = 0.0
        self.now_title = ""
        self.epoch = 0
        # YouTube sometimes demands a sign-in ("confirm you're not a bot"). Optional, in config.json -> music:
        #   "cookies_file": "C:\path\cookies.txt"   (Netscape format export), or  "cookies_browser": "edge" | "firefox" | ...
        self.cookie_args = []
        if m.get("cookies_file") and os.path.isfile(os.path.expandvars(str(m["cookies_file"]))):
            self.cookie_args = ["--cookies", os.path.expandvars(str(m["cookies_file"]))]
        elif re.fullmatch(r"[a-z]{3,10}", str(m.get("cookies_browser", ""))):
            self.cookie_args = ["--cookies-from-browser", str(m["cookies_browser"])]

    # ---- library
    def scan(self, force=False):
        with self.lock:
            if not force and self.tracks and time.time() - self.scanned_at < 300:
                return
        found = []
        ff = ffmpeg_path() is not None
        exts = (".mp3",) + ((".m4a", ".flac", ".wav", ".ogg", ".aac", ".opus") if ff else ())
        try:
            for dirpath, _dirs, files in os.walk(self.dir):
                for name in sorted(files):
                    if name.lower().endswith(exts):
                        found.append((Path(name).stem, os.path.join(dirpath, name)))
                        if len(found) >= MAX_TRACKS:
                            raise StopIteration
        except StopIteration:
            pass
        except OSError:
            pass
        found.sort(key=lambda t: t[0].lower())
        with self.lock:
            self.tracks, self.scanned_at = found, time.time()

    def track_page(self, offset, limit):
        self.scan()
        with self.lock:
            total = len(self.tracks)
            items = [{"id": str(i), "title": ascii_title(t) or "Track %d" % (i + 1)} for i, (t, _p) in enumerate(self.tracks)][offset:offset + limit]
        return {"total": total, "items": items}

    def station_items(self):
        return {"items": [{"id": str(i), "title": ascii_title(s["name"])} for i, s in enumerate(self.stations)]}

    def info(self):
        self.scan()
        return {"youtube": yt_dlp_available(), "ffmpeg": ffmpeg_path() is not None, "tracks": len(self.tracks),
                "stations": len(self.stations), "dir": self.dir, "now": self.now_title}

    # ---- youtube search (no ffmpeg needed for this part)
    @staticmethod
    def search_youtube(query):
        try:
            import yt_dlp
        except ImportError:
            raise RuntimeError("YouTube needs yt-dlp: py -m pip install yt-dlp")
        opts = {"quiet": True, "no_warnings": True, "extract_flat": True, "skip_download": True, "socket_timeout": 8,
                "source_address": "0.0.0.0"}      # IPv4 only: a dead IPv6 route makes searches take a minute
        with yt_dlp.YoutubeDL(opts) as ydl:
            data = ydl.extract_info("ytsearch8:" + query, download=False)
        items = []
        for e in (data or {}).get("entries", []) or []:
            vid = e.get("id") or ""
            if YT_ID.match(vid):
                items.append({"id": vid, "title": ascii_title(e.get("title") or "") or vid})
        return {"items": items}

    # ---- streams: each writes MP3 bytes with `write` until the client goes away or a newer stream replaces it
    def new_epoch(self):
        with self.lock:
            self.epoch += 1
            return self.epoch

    def current(self, epoch):
        return self.epoch == epoch

    def stream_radio(self, index, write, epoch):
        if not (0 <= index < len(self.stations)):
            raise ValueError("unknown station")
        st = self.stations[index]
        self.now_title = st["name"]
        r = open_stream(st["url"], {"Icy-MetaData": "1", "User-Agent": "DeskPod/1.0"})
        try:
            metaint = int(r.headers.get("icy-metaint") or 0)
            while self.current(epoch):
                if metaint:                                   # strip the in-band song titles and remember them
                    data = _read_exact(r, metaint)
                    if not data:
                        return
                    write(data)
                    n = r.read(1)
                    if not n:
                        return
                    if n[0]:
                        meta = _read_exact(r, n[0] * 16)
                        m = re.search(rb"StreamTitle='(.*?)';", meta or b"")
                        if m:
                            self.now_title = ascii_title(m.group(1).decode("utf-8", "replace"), 120) or st["name"]
                else:
                    data = r.read(4096)
                    if not data:
                        return
                    write(data)
        finally:
            r.close()

    def stream_file(self, index, write, epoch):
        self.scan()
        with self.lock:
            if not (0 <= index < len(self.tracks)):
                raise ValueError("unknown track")
            title, path = self.tracks[index]
        self.now_title = title
        if path.lower().endswith(".mp3"):
            with open(path, "rb") as f:
                strip_id3(f)
                while self.current(epoch):
                    data = f.read(8192)
                    if not data:
                        return
                    write(data)
        else:
            self._pump(["-i", path], write, epoch)

    def stream_youtube(self, video_id, write, epoch, title=""):
        if not YT_ID.match(video_id):
            raise ValueError("bad video id")
        if not yt_dlp_available():
            raise RuntimeError("YouTube needs yt-dlp: py -m pip install yt-dlp")
        if not ffmpeg_path():
            raise RuntimeError("YouTube needs ffmpeg: winget install Gyan.FFmpeg")
        self.now_title = title or video_id
        sent = [0]

        def counted(data):
            sent[0] += len(data)
            write(data)

        err = self._run_ytdlp("https://www.youtube.com/watch?v=" + video_id, counted, epoch)
        if sent[0] or not self.current(epoch):
            return
        if "Sign in" in err or "not a bot" in err:
            # YouTube is refusing this PC (bot check). Way out: find the same song on SoundCloud, which has no such check.
            query = re.sub(r"\s+", " ", re.sub(r"[|\[\](){}\"]", " ", title or "")).strip()[:70]
            if query:
                self.now_title = "(SoundCloud) " + (title or query)
                err = self._run_ytdlp("scsearch1:" + query, counted, epoch)
                if sent[0] or not self.current(epoch):
                    return
            raise RuntimeError("YouTube is blocking this PC and the song was not found elsewhere; try radio or MP3s")
        if "cookie" in err.lower() and "ERROR" in err:
            raise RuntimeError("Cannot read the browser login: close the browser completely or use music.cookies_file")

    def _run_ytdlp(self, target, write, epoch):
        """Download `target` with yt-dlp, convert it through ffmpeg and write MP3 bytes. Returns yt-dlp's error text."""
        runner = [sys.executable, "--yt-dlp"] if getattr(sys, "frozen", False) else [sys.executable, "-m", "yt_dlp"]
        ytdlp = subprocess.Popen([*runner, "-q", "--no-warnings", "--no-playlist", "--force-ipv4",
                                  "--ffmpeg-location", os.path.dirname(ffmpeg_path()), *self.cookie_args,
                                  "-f", "bestaudio[protocol^=http][protocol!*=m3u8]/bestaudio/best", "-o", "-", target],
                                 stdout=subprocess.PIPE, stderr=subprocess.PIPE, creationflags=NO_WINDOW)
        try:
            self._pump(["-i", "pipe:0"], write, epoch, stdin=ytdlp.stdout)
        finally:
            ytdlp.stdout.close()
            ytdlp.kill()
            try:
                err = ytdlp.stderr.read(2000).decode("utf-8", "replace")
            except (OSError, ValueError):
                err = ""
            ytdlp.stderr.close()
        return err

    def _pump(self, input_args, write, epoch, stdin=None):
        ff = ffmpeg_path()
        if not ff:
            raise RuntimeError("This format needs ffmpeg: winget install Gyan.FFmpeg")
        # The Desk Pod has one small speaker, so send mono at 80 kbit/s (about 10 KB/s instead of 16): far less to lose on a weak
        # Wi-Fi link. dynaudnorm + a gentle compressor raise the average loudness and alimiter keeps peaks below full scale, so it is loud but never clips.
        p = subprocess.Popen([ff, "-loglevel", "error", *input_args, "-vn", "-af",
                              ("dynaudnorm=f=150:g=7:p=0.85:m=12,acompressor=threshold=0.125:ratio=3:attack=5:release=120:makeup=3,"
                              "alimiter=limit=0.78:level=disabled:attack=3:release=60"),
                              "-f", "mp3", "-b:a", "80k", "-ar", "32000", "-ac", "1", "-write_xing", "0", "pipe:1"],
                             stdin=stdin, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, creationflags=NO_WINDOW)
        try:
            while self.current(epoch):
                data = p.stdout.read1(2048)
                if not data:
                    return
                write(data)
        finally:
            p.kill()


def _read_exact(r, n):
    buf = b""
    while len(buf) < n:
        chunk = r.read(n - len(buf))
        if not chunk:
            return b""
        buf += chunk
    return buf
