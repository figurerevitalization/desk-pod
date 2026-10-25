(() => {
  const $ = (sel) => document.querySelector(sel);
  const store = {
    get: () => { try { return sessionStorage.getItem("deskpod_token") || ""; } catch { return ""; } },
    set: (v) => { try { sessionStorage.setItem("deskpod_token", v); } catch { /* ignore */ } },
    clear: () => { try { sessionStorage.removeItem("deskpod_token"); } catch { /* ignore */ } },
  };
  let token = store.get();
  let options = { apps: [], shortcuts: [], icons: ["auto"] };

  // ---- icons: the same artwork ids the Desk Pod draws (static, trusted markup)
  const S = 'viewBox="0 0 56 56" fill="none" stroke="currentColor" stroke-width="3" stroke-linecap="round" stroke-linejoin="round"';
  const ICONS = {
    web: '<circle cx="28" cy="28" r="22"/><ellipse cx="28" cy="28" rx="10" ry="22"/><path d="M6 28h44M10 17h36M10 39h36"/>',
    app: '<rect x="6" y="9" width="44" height="38" rx="6"/><path d="M6 21h44"/><rect x="14" y="28" width="28" height="8" rx="3" fill="currentColor" opacity=".6"/>',
    key: '<rect x="6" y="6" width="44" height="44" rx="10"/><path d="M32 12 18 30h9l-3 14 14-18h-9z" fill="currentColor"/>',
    youtube: '<rect x="3" y="11" width="50" height="34" rx="10" fill="#ff2020" stroke="none"/><path d="M22 19v18l16-9z" fill="#fff" stroke="none"/>',
    ai: '<path d="M26 4c2 12 6 16 20 20-14 4-18 8-20 20-2-12-6-16-20-20 14-4 18-8 20-20z" fill="currentColor" stroke="none"/><path d="M45 34c.7 4 2 5 6 6-4 1-5 2-6 6-.7-4-2-5-6-6 4-1 5-2 6-6z" fill="currentColor" stroke="none"/>',
    calc: '<rect x="11" y="4" width="34" height="48" rx="5"/><rect x="17" y="10" width="22" height="9" fill="currentColor" stroke="none"/><path d="M19 28h2M28 28h2M37 28h2M19 36h2M28 36h2M37 36h2M19 44h2M28 44h2M37 44h2" stroke-width="5"/>',
    note: '<rect x="11" y="8" width="34" height="44" rx="4"/><path d="M19 4v7M28 4v7M37 4v7M18 24h20M18 32h20M18 40h12"/>',
    task: '<path d="M10 46V32M22 46V24M34 46V16M46 46V8" stroke-width="6"/><path d="M5 50h46"/>',
    lock: '<path d="M19 26v-6a9 9 0 0 1 18 0v6"/><rect x="12" y="26" width="32" height="24" rx="5" fill="currentColor"/><circle cx="28" cy="38" r="3" fill="#10141a" stroke="none"/>',
    shot: '<path d="M8 18V8h10M38 8h10v10M48 38v10H38M18 48H8V38"/><circle cx="28" cy="28" r="5" fill="currentColor"/>',
    desk: '<rect x="5" y="8" width="46" height="31" rx="4"/><path d="M28 39v8M17 47h22"/>',
    vol: '<path d="M8 22h8l12-10v32L16 34H8z" fill="currentColor"/><path d="M36 20a12 12 0 0 1 0 16M42 14a20 20 0 0 1 0 28"/>',
    clock: '<circle cx="28" cy="28" r="22"/><path d="M28 14v14l9 5"/>',
    timer: '<circle cx="28" cy="32" r="18"/><path d="M28 32V20M22 8h12M42 13l4-4"/>',
    say: '<path d="M6 8h44a2 2 0 0 1 2 2v24a2 2 0 0 1-2 2H26L16 46V36H6a2 2 0 0 1-2-2V10a2 2 0 0 1 2-2z" fill="currentColor" stroke="none"/><path d="M17 20v4M23 16v12M29 13v18M35 16v12M41 20v4" stroke="#10141a"/>',
    gear: '<circle cx="28" cy="28" r="9"/><circle cx="28" cy="28" r="16"/><path d="M28 4v8M28 44v8M4 28h8M44 28h8M11 11l5 5M40 40l5 5M45 11l-5 5M16 40l-5 5"/>',
    search: '<circle cx="24" cy="24" r="14"/><path d="M34 34l16 16" stroke-width="5"/>',
    music: '<circle cx="16" cy="44" r="7" fill="currentColor"/><circle cx="40" cy="38" r="7" fill="currentColor"/><path d="M23 44V12l24-6v32"/>',
    folder: '<path d="M5 15a3 3 0 0 1 3-3h14l5 6h21a3 3 0 0 1 3 3v22a3 3 0 0 1-3 3H8a3 3 0 0 1-3-3z"/>',
    term: '<rect x="5" y="9" width="46" height="38" rx="5"/><path d="M14 20l9 8-9 8M28 38h14"/>',
    auto: '<text x="28" y="34" text-anchor="middle" font-size="17" font-weight="700" fill="currentColor" stroke="none">AUTO</text>',
  };
  const ICON_LABELS = { youtube: "YouTube", ai: "AI", calc: "Calculator", note: "Notepad", task: "Chart", lock: "Lock", shot: "Screenshot",
    desk: "Desktop", vol: "Volume", clock: "Clock", timer: "Timer", say: "Speak", gear: "Gear", search: "Search", music: "Music",
    folder: "Folder", term: "Terminal", web: "Web", app: "App", key: "Shortcut", auto: "Auto" };

  function svgIcon(id) {
    const span = document.createElement("span");
    span.style.display = "contents";
    span.innerHTML = `<svg ${S} aria-hidden="true">${ICONS[id] || ICONS.app}</svg>`;  // static markup above, no user data
    return span.firstChild;
  }

  // Mirrors the keyword rules in the firmware (itemIcon) so "Auto" shows what the Desk Pod will draw.
  function autoIcon(a) {
    const n = a.name.toLowerCase();
    const rules = [["youtube", "youtube"], ["gpt", "ai"], ["chat", "ai"], ["claude", "ai"], ["gemini", "ai"], ["copilot", "ai"],
      ["calc", "calc"], ["note", "note"], ["task", "task"], ["monitor", "task"], ["perf", "task"], ["lock", "lock"], ["shot", "shot"],
      ["snip", "shot"], ["capture", "shot"], ["desktop", "desk"], ["minim", "desk"], ["mute", "vol"], ["volume", "vol"], ["sound", "vol"],
      ["google", "search"], ["search", "search"], ["bing", "search"], ["music", "music"], ["spotify", "music"], ["song", "music"],
      ["explorer", "folder"], ["folder", "folder"], ["file", "folder"], ["term", "term"], ["cmd", "term"], ["power", "term"],
      ["shell", "term"], ["code", "term"]];
    for (const [k, id] of rules) if (n.includes(k)) return id;
    return a.type === "website" ? "web" : a.type === "app" ? "app" : "key";
  }
  const effectiveIcon = (a) => (a.icon && a.icon !== "auto" && a.icon !== "custom" ? a.icon : autoIcon(a));

  // ---- custom icons: any image -> 48x48 RGB565 + alpha (6912 bytes), decoded and resized here in the browser
  const N = 48;
  const iconCache = new Map();
  let pickerAction = null, pickerImage = null, pickerBytes = null;

  function bytesToImageData(bytes) {
    const img = new ImageData(N, N);
    for (let i = 0; i < N * N; i++) {
      const v = bytes[2 * i] | (bytes[2 * i + 1] << 8);
      const r = (v >> 11) & 31, g = (v >> 5) & 63, b = v & 31;
      img.data[4 * i] = (r << 3) | (r >> 2);
      img.data[4 * i + 1] = (g << 2) | (g >> 4);
      img.data[4 * i + 2] = (b << 3) | (b >> 2);
      img.data[4 * i + 3] = bytes[N * N * 2 + i];
    }
    return img;
  }

  async function loadCustomIcon(a, canvas) {
    const key = a.id + ":" + (a.ih || "");
    try {
      let bytes = iconCache.get(key);
      if (!bytes) {
        const res = await fetch("/api/icon/" + a.id, { headers: { Authorization: "Bearer " + token } });
        if (!res.ok) return;
        bytes = new Uint8Array(await res.arrayBuffer());
        iconCache.set(key, bytes);
      }
      canvas.getContext("2d").putImageData(bytesToImageData(bytes), 0, 0);
    } catch { /* leave the tile empty */ }
  }

  function readImage(file) {
    return new Promise((resolve, reject) => {
      if (!file.type.startsWith("image/")) return reject(new Error("That file is not an image."));
      if (file.size > 2 * 1024 * 1024) return reject(new Error("The image is larger than 2 MB."));
      const fr = new FileReader();
      fr.onerror = () => reject(new Error("Could not read the file."));
      fr.onload = () => {
        const img = new Image();
        img.onload = () => resolve(img);
        img.onerror = () => reject(new Error("Could not decode that image."));
        img.src = fr.result;   // data: URL
      };
      fr.readAsDataURL(file);
    });
  }

  function processImage(img, cover) {
    const sw = img.naturalWidth || 256, sh = img.naturalHeight || 256;
    let L = Math.min(512, Math.max(sw, sh));
    let c = document.createElement("canvas");
    c.width = c.height = L;
    let ctx = c.getContext("2d");
    ctx.imageSmoothingQuality = "high";
    const scale = cover ? Math.max(L / sw, L / sh) : Math.min(L / sw, L / sh);
    const dw = sw * scale, dh = sh * scale;
    ctx.drawImage(img, (L - dw) / 2, (L - dh) / 2, dw, dh);
    while (L > N * 2) {   // halve step by step so large images don't alias
      const half = Math.max(N, Math.floor(L / 2));
      const c2 = document.createElement("canvas");
      c2.width = c2.height = half;
      const x2 = c2.getContext("2d");
      x2.imageSmoothingQuality = "high";
      x2.drawImage(c, 0, 0, half, half);
      c = c2; L = half;
    }
    const out = document.createElement("canvas");
    out.width = out.height = N;
    const o = out.getContext("2d");
    o.imageSmoothingQuality = "high";
    o.drawImage(c, 0, 0, N, N);
    const px = o.getImageData(0, 0, N, N).data;
    const bytes = new Uint8Array(N * N * 3);
    for (let i = 0; i < N * N; i++) {
      const r = px[4 * i], g = px[4 * i + 1], b = px[4 * i + 2];
      const v = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3);
      bytes[2 * i] = v & 255;
      bytes[2 * i + 1] = v >> 8;
      bytes[N * N * 2 + i] = px[4 * i + 3];
    }
    return bytes;
  }

  function updatePreview() {
    if (!pickerImage) return;
    pickerBytes = processImage(pickerImage, $("#icon-cover").checked);
    $("#icon-preview").getContext("2d").putImageData(bytesToImageData(pickerBytes), 0, 0);
    $("#icon-preview-note").textContent = "This is how it will look (48 x 48 px on the Desk Pod).";
    $("#icon-upload").disabled = false;
  }

  function say(text, kind) {
    const el = $("#msg");
    el.textContent = text || "";
    el.className = kind || "";
  }

  async function api(method, path, body) {
    const headers = { Authorization: "Bearer " + token };
    if (body !== undefined) headers["Content-Type"] = "application/json";
    const res = await fetch(path, { method, headers, body: body === undefined ? undefined : JSON.stringify(body) });
    let data = {};
    try { data = await res.json(); } catch { /* non-JSON body */ }
    if (!res.ok) {
      const err = new Error(data.error || res.statusText);
      err.status = res.status;
      throw err;
    }
    return data;
  }

  function showApp(signedIn) {
    $("#login").hidden = signedIn;
    $("#app").hidden = !signedIn;
    $("#logout").hidden = !signedIn;
  }

  function labelFor(action) {
    if (action.type === "app" && action.path) return action.path + (action.args && action.args.length ? " " + action.args.join(" ") : "");
    if (action.type === "shortcut" && action.keys) return action.keys.split("+").map((k) => k.charAt(0).toUpperCase() + k.slice(1)).join("+");
    if (action.type === "shortcut") {
      const s = options.shortcuts.find((x) => x.id === action.target);
      return s ? s.label : action.target;
    }
    return action.target;
  }

  function render(actions, max) {
    const list = $("#list");
    list.replaceChildren();
    $("#count").textContent = `(${actions.length}/${max})`;
    $("#empty").hidden = actions.length > 0;
    for (const a of actions) {
      const li = document.createElement("li");

      const ico = document.createElement("button");
      ico.type = "button";
      ico.className = "ico t-" + a.type;
      ico.title = "Change icon";
      if (a.icon === "custom") {
        const cv = document.createElement("canvas");
        cv.width = cv.height = N;
        ico.append(cv);
        loadCustomIcon(a, cv);
      } else {
        ico.append(svgIcon(effectiveIcon(a)));
      }
      ico.addEventListener("click", () => openIconPicker(a));

      const tag = document.createElement("span");
      tag.className = "tag";
      tag.textContent = a.type;

      const info = document.createElement("div");
      info.className = "info";
      const title = document.createElement("div");
      title.className = "title";
      title.textContent = a.name;
      const target = document.createElement("div");
      target.className = "target";
      target.textContent = labelFor(a);
      info.append(title, target);

      const test = document.createElement("button");
      test.className = "secondary";
      test.textContent = "Test";
      test.addEventListener("click", async () => {
        test.disabled = true;
        try { await api("POST", "/api/execute", { id: a.id }); say(`Ran "${a.name}"`, "ok"); }
        catch (e) { say(e.message, "error"); }
        finally { test.disabled = false; }
      });

      const del = document.createElement("button");
      del.className = "danger";
      del.textContent = "Delete";
      del.addEventListener("click", async () => {
        if (!confirm(`Delete "${a.name}"?`)) return;
        try { await api("DELETE", "/api/admin/actions/" + a.id); say("Deleted", "ok"); await refresh(); }
        catch (e) { say(e.message, "error"); }
      });

      li.append(ico, tag, info, test, del);
      list.append(li);
    }
  }

  function openIconPicker(action) {
    const dlg = $("#icon-dialog");
    pickerAction = action; pickerImage = null; pickerBytes = null;
    $("#icon-file").value = "";
    $("#icon-upload").disabled = true;
    $("#icon-preview").getContext("2d").clearRect(0, 0, N, N);
    $("#icon-preview-note").textContent = "Choose an image to preview how it will look on the Desk Pod.";
    $("#icon-for").textContent = `for "${action.name}"`;
    const grid = $("#icon-grid");
    grid.replaceChildren();
    for (const id of options.icons) {
      const b = document.createElement("button");
      b.type = "button";
      b.className = (action.icon || "auto") === id ? "on" : "";   // "custom" matches none of the built-ins
      const label = document.createElement("span");
      label.textContent = ICON_LABELS[id] || id;
      b.append(svgIcon(id), label);
      b.addEventListener("click", async () => {
        try {
          await api("POST", `/api/admin/actions/${action.id}/icon`, { icon: id });
          dlg.close();
          say(`Icon updated - the Desk Pod picks it up within a few seconds.`, "ok");
          await refresh();
        } catch (e) { say(e.message, "error"); }
      });
      grid.append(b);
    }
    dlg.showModal();
  }

  async function refresh() {
    const data = await api("GET", "/api/admin/actions");
    render(data.actions, data.max);
  }

  function fillSelect(sel, items, valueOf, labelOf) {
    sel.replaceChildren();
    for (const item of items) {
      const o = document.createElement("option");
      o.value = valueOf(item);
      o.textContent = labelOf(item);
      sel.append(o);
    }
  }

  const CUSTOM = "__custom__";

  function syncFields() {
    const type = $("#type").value;
    document.querySelectorAll("[data-for]").forEach((el) => { el.hidden = el.dataset.for !== type; });
    $("#custom-app").hidden = !(type === "app" && $("#app-target").value === CUSTOM);
    $("#custom-keys").hidden = !(type === "shortcut" && $("#shortcut-target").value === CUSTOM);
  }

  // ---- custom applications: pick from the Start Menu or type a path
  let installedApps = null;

  function renderApps() {
    const q = $("#apps-filter").value.trim().toLowerCase();
    const list = $("#apps-list");
    list.replaceChildren();
    const shown = (installedApps || []).filter((a) => a.name.toLowerCase().includes(q)).slice(0, 200);
    $("#apps-count").textContent = `(${shown.length}${installedApps && shown.length < installedApps.length ? " of " + installedApps.length : ""})`;
    for (const a of shown) {
      const li = document.createElement("li");
      const b = document.createElement("button");
      b.type = "button";
      b.textContent = a.name;
      b.title = a.path;
      b.addEventListener("click", () => {
        $("#app-path").value = a.path;
        $("#app-args").value = "";
        if (!$("#name").value.trim()) $("#name").value = a.name.slice(0, 24).replace(/[^A-Za-z0-9 .,&'+\-!/()]/g, "");
        $("#apps-dialog").close();
      });
      li.append(b);
      list.append(li);
    }
  }

  async function openAppPicker() {
    $("#apps-filter").value = "";
    $("#apps-dialog").showModal();
    if (!installedApps) {
      $("#apps-count").textContent = "(loading...)";
      try { installedApps = (await api("GET", "/api/admin/apps/scan")).apps; }
      catch (e) { $("#apps-count").textContent = "(" + e.message + ")"; return; }
    }
    renderApps();
  }

  // ---- custom shortcuts: record a key chord
  const CODE_NAMES = {
    Enter: "enter", Escape: "esc", Tab: "tab", Space: "space", Backspace: "backspace", Delete: "delete", Insert: "insert",
    Home: "home", End: "end", PageUp: "pageup", PageDown: "pagedown", ArrowUp: "up", ArrowDown: "down", ArrowLeft: "left",
    ArrowRight: "right", PrintScreen: "printscreen", Comma: "comma", Period: "period", Slash: "slash", Semicolon: "semicolon",
    Quote: "quote", Minus: "minus", Equal: "equals", Backquote: "grave", BracketLeft: "lbracket", BracketRight: "rbracket",
    Backslash: "backslash", AudioVolumeUp: "volumeup", AudioVolumeDown: "volumedown", AudioVolumeMute: "mute",
    MediaPlayPause: "playpause", MediaTrackNext: "nexttrack", MediaTrackPrevious: "prevtrack",
  };
  let recording = false;

  function codeToName(code) {
    let m;
    if ((m = /^Key([A-Z])$/.exec(code))) return m[1].toLowerCase();
    if ((m = /^Digit(\d)$/.exec(code))) return m[1];
    if ((m = /^F(\d{1,2})$/.exec(code))) return "f" + m[1];
    return CODE_NAMES[code] || null;
  }

  function stopRecording() {
    recording = false;
    $("#keys-record").textContent = "Record";
    $("#keys-input").readOnly = false;
    document.removeEventListener("keydown", onRecordKey, true);
  }

  function onRecordKey(e) {
    e.preventDefault();
    e.stopPropagation();
    if (e.repeat) return;
    const mods = [];
    if (e.ctrlKey) mods.push("ctrl");
    if (e.shiftKey) mods.push("shift");
    if (e.altKey) mods.push("alt");
    if (e.metaKey) mods.push("win");
    const isMod = /^(Control|Shift|Alt|Meta|OS)(Left|Right)?$/.test(e.code) || ["Control", "Shift", "Alt", "Meta"].includes(e.key);
    if (isMod) { $("#keys-input").value = mods.join("+") + "+..."; return; }
    const name = codeToName(e.code);
    if (!name) { $("#keys-input").value = ""; say("That key is not supported - type it instead.", "error"); stopRecording(); return; }
    $("#keys-input").value = [...mods, name].join("+");
    say("");
    stopRecording();
  }

  function toggleRecording() {
    if (recording) { stopRecording(); return; }
    recording = true;
    $("#keys-record").textContent = "Cancel";
    $("#keys-input").readOnly = true;
    $("#keys-input").value = "";
    $("#keys-input").placeholder = "Press the keys now...";
    document.addEventListener("keydown", onRecordKey, true);
  }

  // ---- Cast to Desk Pod
  async function loadCast() {
    let c;
    try { c = await api("GET", "/api/admin/cast"); } catch { $("#cast-card").hidden = true; return; }
    $("#cast-card").hidden = false;
    const bits = [c.video ? "video ready" : "video needs Pillow (py -m pip install pillow)",
                  c.audio ? "equalizer ready" : "equalizer needs numpy (py -m pip install numpy)",
                  c.secondary ? "second display found" : "no second display yet"];
    if (!c.allowed) bits.push("casting is turned off in config.json");
    $("#cast-status").textContent = "(" + bits.join(", ") + ")";
    const s = c.settings;
    const sel = $("#cast-source");
    sel.value = s.source === "screen" ? "screen" : (s.source === "secondary" ? "secondary" : (s.source === "window:YouTube" ? "youtube" : "window"));
    const wins = $("#cast-window");
    wins.replaceChildren();
    const current = s.source.startsWith("window:") ? s.source.slice(7) : "";
    for (const t of new Set([...(current ? [current] : []), ...c.windows])) {
      const o = document.createElement("option");
      o.value = t; o.textContent = t.length > 70 ? t.slice(0, 67) + "..." : t;
      wins.append(o);
    }
    if (current) wins.value = current;
    $("#cast-window-label").hidden = sel.value !== "window";
    $("#cast-preset").value = ["smooth", "balanced", "sharp"].includes(s.preset) ? s.preset : "balanced";
    $("#cast-delay").value = s.video_delay_ms;
    $("#cast-delay-val").textContent = s.video_delay_ms;
  }

  // ---- pair a new Desk Pod: it shows a 6-digit code, the owner types it here
  async function pairStatus() {
    try {
      const r = await api("GET", "/api/admin/pair");
      $("#pair-status").textContent = r.waiting ? "(a Desk Pod is showing a code)" : "(no Desk Pod waiting)";
    } catch { $("#pair-status").textContent = ""; }
  }
  setInterval(() => { if (token && !document.hidden) pairStatus(); }, 2000);
  $("#pair-form").addEventListener("submit", async (e) => {
    e.preventDefault();
    try {
      await api("POST", "/api/admin/pair", { code: $("#pair-code").value });
      $("#pair-code").value = "";
      say("Paired! The Desk Pod will connect in a moment.", "ok");
    } catch (err) { say(err.message, "error"); }
  });

  // ---- type on the PC, appear in the Desk Pod's on-screen keyboard
  async function typeStatus() {
    try {
      const r = await api("GET", "/api/admin/input");
      $("#type-status").textContent = r.waiting ? "(Desk Pod is waiting for text)" : "(open a keyboard on the Desk Pod first)";
    } catch { $("#type-status").textContent = ""; }
  }
  setInterval(() => { if (token && !document.hidden) typeStatus(); }, 2000);
  $("#type-form").addEventListener("submit", async (e) => {
    e.preventDefault();
    const submit = e.submitter && e.submitter.dataset.submit === "1";
    try {
      await api("POST", "/api/admin/input", { text: $("#type-text").value, submit });
      say(submit ? "Sent and confirmed." : "Sent to the Desk Pod.", "ok");
      if (submit) $("#type-text").value = "";
    } catch (err) { say(err.message, "error"); }
  });

  $("#cast-source").addEventListener("change", () => { $("#cast-window-label").hidden = $("#cast-source").value !== "window"; });
  $("#cast-delay").addEventListener("input", () => { $("#cast-delay-val").textContent = $("#cast-delay").value; });
  $("#cast-form").addEventListener("submit", async (e) => {
    e.preventDefault();
    const v = $("#cast-source").value;
    const source = v === "window" ? "window:" + $("#cast-window").value.slice(0, 60) : (v === "youtube" ? "youtube" : (v === "secondary" ? "secondary" : "screen"));
    try {
      await api("POST", "/api/admin/cast", { source, preset: $("#cast-preset").value, video_delay_ms: Number($("#cast-delay").value) });
      say("Cast settings saved.", "ok");
      await loadCast();
    } catch (err) { say(err.message, "error"); }
  });
  $("#cast-preview-btn").addEventListener("click", async () => {
    try {
      const res = await fetch("/api/admin/cast/preview", { headers: { Authorization: "Bearer " + token } });
      if (!res.ok) throw new Error((await res.json().catch(() => ({}))).error || res.statusText);
      const img = $("#cast-preview");
      if (img.dataset.url) URL.revokeObjectURL(img.dataset.url);
      img.dataset.url = URL.createObjectURL(await res.blob());
      img.src = img.dataset.url;
      img.hidden = false;
    } catch (err) { say(err.message, "error"); }
  });
  $("#cast-bt-btn").addEventListener("click", async () => {
    try { await api("POST", "/api/cast/bluetooth", {}); say("Bluetooth settings opened on this PC: pair your speaker there.", "ok"); }
    catch (err) { say(err.message, "error"); }
  });

  async function start() {
    try {
      options = await api("GET", "/api/admin/options");
      fillSelect($("#app-target"), options.apps, (a) => a, (a) => a);
      fillSelect($("#shortcut-target"), options.shortcuts, (s) => s.id, (s) => s.label);
      if (options.custom_apps) {
        const o = document.createElement("option");
        o.value = CUSTOM; o.textContent = "Custom application...";
        $("#app-target").append(o);
      }
      if (options.custom_shortcuts) {
        const o = document.createElement("option");
        o.value = CUSTOM; o.textContent = "Custom shortcut...";
        $("#shortcut-target").append(o);
      }
      syncFields();
      fillSelect($("#icon-select"), options.icons, (i) => i, (i) => ICON_LABELS[i] || i);
      await refresh();
      showApp(true);
      loadCast();
      say("");
    } catch (e) {
      showApp(false);
      if (e.status === 401) { store.clear(); token = ""; say("Invalid token.", "error"); }
      else say(e.message, "error");
    }
  }

  $("#login-form").addEventListener("submit", (e) => {
    e.preventDefault();
    token = $("#token").value.trim();
    $("#token").value = "";
    store.set(token);
    start();
  });

  $("#logout").addEventListener("click", () => { store.clear(); token = ""; showApp(false); say(""); });
  $("#type").addEventListener("change", syncFields);
  $("#app-target").addEventListener("change", syncFields);
  $("#shortcut-target").addEventListener("change", syncFields);
  $("#browse-apps").addEventListener("click", openAppPicker);
  $("#apps-filter").addEventListener("input", renderApps);
  $("#apps-close").addEventListener("click", () => $("#apps-dialog").close());
  $("#keys-record").addEventListener("click", toggleRecording);
  $("#icon-close").addEventListener("click", () => $("#icon-dialog").close());
  $("#icon-file").addEventListener("change", async (e) => {
    const file = e.target.files[0];
    if (!file) return;
    try { pickerImage = await readImage(file); updatePreview(); }
    catch (err) { pickerImage = null; pickerBytes = null; $("#icon-upload").disabled = true; $("#icon-preview-note").textContent = err.message; }
  });
  $("#icon-cover").addEventListener("change", updatePreview);
  $("#icon-upload").addEventListener("click", async () => {
    if (!pickerAction || !pickerBytes) return;
    const btn = $("#icon-upload");
    btn.disabled = true;
    try {
      const res = await fetch(`/api/admin/actions/${pickerAction.id}/icon-image`, {
        method: "POST",
        headers: { Authorization: "Bearer " + token, "Content-Type": "application/octet-stream" },
        body: pickerBytes,
      });
      const data = await res.json().catch(() => ({}));
      if (!res.ok) throw new Error(data.error || res.statusText);
      $("#icon-dialog").close();
      say("Custom icon saved - the Desk Pod downloads it within a few seconds.", "ok");
      await refresh();
    } catch (err) {
      $("#icon-preview-note").textContent = err.message;
      btn.disabled = false;
    }
  });

  $("#add-form").addEventListener("submit", async (e) => {
    e.preventDefault();
    const type = $("#type").value;
    const payload = { name: $("#name").value.trim(), type, icon: $("#icon-select").value };
    if (type === "website") payload.target = $("#url").value.trim();
    else {
      const chosen = $("#" + type + "-target").value;
      if (chosen !== CUSTOM) payload.target = chosen;
      else if (type === "app") { payload.path = $("#app-path").value.trim(); payload.args = $("#app-args").value.trim(); }
      else payload.keys = $("#keys-input").value.trim();
    }
    try {
      await api("POST", "/api/admin/actions", payload);
      $("#add-form").reset();
      syncFields();
      say("Action added. The Desk Pod picks it up within a few seconds.", "ok");
      await refresh();
    } catch (err) { say(err.message, "error"); }
  });

  syncFields();
  // On this PC the dashboard signs itself in: customers never see or type the token.
  (async () => {
    if (!token) {
      try {
        const r = await fetch("/api/local-token");
        if (r.ok) { token = (await r.json()).token; store.set(token); }
      } catch { /* the manual token form stays available */ }
    }
    if (token) start();
  })();
})();
