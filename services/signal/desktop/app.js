"use strict";
let grantsView = null;
const $ = (id) => document.getElementById(id),
  token =
    location.hash.slice(1) || sessionStorage.getItem("rdpplus-token") || "";
sessionStorage.setItem("rdpplus-token", token);
history.replaceState(null, "", location.pathname);

let state = {},
  pc = null,
  dc = null,
  handle = null,
  epoch = 0n,
  sequence = 0n,
  inSequence = 0n,
  remoteW = 0,
  remoteH = 0,
  lastPong = 0,
  heartbeat = null,
  statsTimer = null,
  previousStats = null,
  networkRTT = null,
  generation = 0,
  nativeSize = false,
  capabilities = 0,
  shareBusy = false;
let signalDC = null,
  backupPC = null,
  backupInput = null,
  backupSignal = null,
  backupOfferSent = false,
  backupAttempts = 0,
  backupRetryTimer = null,
  iceInfo = null,
  mediaPeer = null,
  pendingMedia = null,
  pendingVideo = null,
  pendingAudio = null,
  restartMode = null,
  restartOfferSent = false,
  restartTimer = null,
  graceStart = 0,
  graceTimer = null,
  mediaLostAt = 0,
  lastHeard = 0,
  silenceReleased = false,
  statusTimer = null,
  trendBase = null,
  glitchAt = 0,
  lastPath = "",
  lastSize = "",
  sessionConfig = null,
  sessionCellular = false;

let currentPage = "connect";
let serviceError = "";
let statusFailures = 0;
let devicesLoadedAt = 0;
let devicesLoading = false;
let recentConnections = [];
let sessionStartedAt = 0;
let viewerPath = "";
let networkQualityLabel = "";
let sessionNoticeTimer = null;

async function api(action, data = {}) {
  const response = await fetch("/api", {
    method: "POST",
    headers: {
      Authorization: "Bearer " + token,
      "Content-Type": "application/json",
    },
    body: JSON.stringify({ action, ...data }),
  });
  const out = await response.json();
  if (!response.ok) throw Error(out.error || "操作失败");
  return out;
}
const isOpen = (channel) => channel?.readyState === "open";

const logQueue = [];
let logTimer = null;
const pad = (n, width = 2) => String(n).padStart(width, "0");
function log(text) {
  const t = new Date();
  logQueue.push(`${pad(t.getHours())}:${pad(t.getMinutes())}:${pad(t.getSeconds())}.${pad(t.getMilliseconds(), 3)} s${generation} ${text}`);
  if (logQueue.length > 400) logQueue.splice(0, logQueue.length - 400);
  if (!logTimer) logTimer = setTimeout(flushLog, 1000);
}
async function flushLog() {
  clearTimeout(logTimer);
  logTimer = null;
  while (logQueue.length) {
    try {
      await api("viewer-log", { lines: logQueue.splice(0, 100) });
    } catch {
      break;
    }
  }
}

const LOSS_PERCENT = 30,
  BAD_SECONDS = 3,
  STABLE_MS = 10 * 60000,
  WAITS_MS = [2 * 60000, 5 * 60000, 15 * 60000, 30 * 60000];
class MediaPath {
  mode = "udp";
  badSeconds = 0;
  since = null;
  retryAt = Infinity;
  backoff = 0;
  blockedUntil = 0;
  sample(now, lossPercent) {
    if (now < this.blockedUntil) return "none";
    if (this.mode === "tcp") return now >= this.retryAt ? "udp" : "none";
    this.badSeconds = (lossPercent ?? 0) >= LOSS_PERCENT ? this.badSeconds + 1 : 0;
    return this.badSeconds >= BAD_SECONDS ? "tcp" : "none";
  }
  switched(now, mode) {
    if (mode === "tcp" && this.mode === "udp") {
      this.backoff = this.since != null && now - this.since < STABLE_MS ? Math.min(this.backoff + 1, WAITS_MS.length - 1) : 0;
      this.retryAt = now + WAITS_MS[this.backoff];
    }
    if (mode === "udp") this.retryAt = Infinity;
    this.mode = mode;
    this.since = now;
    this.badSeconds = 0;
  }
  failed(now, attempted) {
    this.badSeconds = 0;
    if (attempted === "udp") this.retryAt = now + WAITS_MS[this.backoff];
    else this.blockedUntil = now + 10000;
  }
}
let mediaPath = new MediaPath(),
  candidatesLogged = false;

function notice(text, ms = 0) {
  const el = $("notice");
  clearTimeout(sessionNoticeTimer);
  el.textContent = text;
  el.hidden = !text;
  if (text && ms) sessionNoticeTimer = setTimeout(() => (el.hidden = true), ms);
}
function attempt(fn) {
  return async (...args) => {
    try {
      await fn(...args);
    } catch (e) {
      notice(userError(e), 5000);
    }
  };
}
function node(tag, text, cls) {
  const el = document.createElement(tag);
  if (text != null) el.textContent = text;
  if (cls) el.className = cls;
  return el;
}
function button(text, fn, cls = "small") {
  const b = node("button", text, cls);
  b.type = "button";
  b.onclick = attempt(fn);
  return b;
}
function field(label, type = "text", value = "") {
  const box = node("div");
  const id = "f" + Math.random().toString(36).slice(2);
  const l = node("label", label);
  l.htmlFor = id;
  const input = node(type === "textarea" ? "textarea" : "input");
  input.id = id;
  if (type !== "textarea") input.type = type;
  input.value = value;
  box.append(l, input);
  return { box, input };
}
function modal(title, content, submit, label = "确定") {
  grantsView = null;
  document.exitPointerLock();release();
  $("modalTitle").textContent = title;
  $("modalBody").replaceChildren(...content);
  $("modalError").textContent = "";
  $("modalSubmit").textContent = label;
  $("modalSubmit").hidden = !submit;
  let busy = false;
  $("dialog").oncancel = (e) => { if (busy) e.preventDefault(); };
  $("modalForm").onsubmit = async (e) => {
    e.preventDefault();
    if (busy) return; busy = true;
    const controls = Array.from($("modalForm").querySelectorAll("button,input,textarea,select"));
    const enabled = controls.map((v) => !v.disabled);
    controls.forEach((v) => (v.disabled = true));
    $("modalProgress").hidden = false;$("modalForm").setAttribute("aria-busy", "true");
    try {
      if (submit) await submit();
      $("dialog").close();
    } catch (err) {
      $("modalError").textContent = userError(err);
    } finally {
      busy = false;controls.forEach((v, i) => (v.disabled = !enabled[i]));
      $("modalProgress").hidden = true;$("modalForm").removeAttribute("aria-busy");
    }
  };
  if (!$("dialog").open) $("dialog").showModal();
}

function setError(id, text) {
  const el = $(id);
  if (!el) return;
  el.textContent = text || "";
  el.hidden = !text;
}
function flash(btn, text, ms = 1500) {
  if (!btn) return;
  const old = btn.textContent;
  btn.textContent = text;
  btn.classList.add("inlineOk");
  setTimeout(() => {
    btn.textContent = old;
    btn.classList.remove("inlineOk");
  }, ms);
}
async function withBusy(btn, busyText, action, errorId) {
  if (!btn || btn.dataset.busy) return false;
  btn.dataset.busy = "1";
  const old = btn.textContent;
  btn.disabled = true;
  btn.setAttribute("aria-busy", "true");
  btn.textContent = busyText;
  if (errorId) setError(errorId, "");
  try {
    await action();
    return true;
  } catch (e) {
    if (errorId) setError(errorId, userError(e));
    else notice(userError(e), 5000);
    return false;
  } finally {
    delete btn.dataset.busy;
    btn.disabled = false;
    btn.removeAttribute("aria-busy");
    btn.textContent = old;
  }
}
function formatAgo(ms) {
  if (!ms) return "";
  const seconds = Math.max(0, Math.floor((Date.now() - ms) / 1000));
  if (seconds < 10) return "刚刚更新";
  if (seconds < 60) return seconds + " 秒前";
  const minutes = Math.floor(seconds / 60);
  if (minutes < 60) return minutes + " 分钟前";
  const hours = Math.floor(minutes / 60);
  if (hours < 24) return hours + " 小时前";
  return Math.floor(hours / 24) + " 天前";
}
function formatDuration(total) {
  const seconds = Math.max(0, total | 0);
  const h = Math.floor(seconds / 3600),
    m = Math.floor((seconds % 3600) / 60),
    s = seconds % 60;
  return h ? `${h}:${pad(m)}:${pad(s)}` : `${m}:${pad(s)}`;
}
function sinceSeconds(value) {
  const match = /^(\d\d):(\d\d):(\d\d)$/.exec(String(value || ""));
  if (!match) return 0;
  const now = new Date();
  const then = new Date(now);
  then.setHours(+match[1], +match[2], +match[3], 0);
  if (then > now) then.setDate(then.getDate() - 1);
  return Math.max(0, Math.floor((now - then) / 1000));
}

/* ---------- Navigation ---------- */
const pageMap = { connect: "connectPage", share: "sharePage", devices: "devicesPage", settings: "settingsPage" };
function showPage(name, focus = false) {
  if (name === "connectTab") name = "connect";
  if (!pageMap[name]) name = "connect";
  currentPage = name;
  for (const [key, id] of Object.entries(pageMap)) {
    const page = $(id);
    if (page) page.hidden = key !== name;
  }
  document.querySelectorAll("nav .nav").forEach((el) => {
    const active = el.dataset.page === name;
    el.classList.toggle("active", active);
    if (active) el.setAttribute("aria-current", "page");
    else el.removeAttribute("aria-current");
  });
  if (focus) {
    if (name === "connect") $("device").focus();
    if (name === "settings") $("settingsGrants").focus();
  }
  if (name === "devices") refreshDevices(true);
}
window.showPage = showPage;
document.querySelectorAll("nav .nav").forEach((el) => (el.onclick = () => showPage(el.dataset.page)));

/* ---------- Global status ---------- */
function statusActionButton(text, fn, primary = false) {
  const b = node("button", text, primary ? "primary small" : "small");
  b.type = "button";
  b.onclick = attempt(fn);
  return b;
}
function renderGlobalStatus() {
  const bar = $("statusBar"), main = $("statusText"), sub = $("statusSub"), action = $("statusAction");
  bar.classList.toggle("error", !!serviceError || !state.configured);
  bar.classList.toggle("sharing", !!state.sharing);
  action.replaceChildren();
  if (serviceError) {
    main.textContent = "无法连接服务，正在重试…";
    sub.textContent = `${serviceError}${statusFailures > 1 ? " · 第 " + statusFailures + " 次" : ""}`;
    action.append(statusActionButton("立即重试", () => refresh(true), true), statusActionButton("查看设置", () => showPage("settings")));
    return;
  }
  if (!state.configured) {
    main.textContent = "本机尚未配置连接服务";
    sub.textContent = "请在设置中检查服务器配置后重试";
    action.append(statusActionButton("去设置", () => showPage("settings"), true));
    return;
  }
  if (state.phase === "connected") {
    const kind = state.controller?.kind || "远程设备";
    const since = state.controller?.since || "";
    main.textContent = `${kind}正在控制本机`;
    sub.textContent = `${since ? "开始于 " + since + " · " : ""}已 ${formatDuration(sinceSeconds(since))} · 已加密连接`;
    action.append(statusActionButton("立即断开", () => stopSharingNow(), true));
    return;
  }
  if (state.sharing) {
    const code = state.info?.code || "— — —";
    const expires = state.info?.expires ? Math.max(0, Math.ceil(state.info.expires - Date.now() / 1000)) : 0;
    main.textContent = "远程协助已开启，等待对方连接";
    sub.textContent = `设备码 ${$("myDevice").textContent} · 验证码 ${code}${expires ? "（" + formatDuration(expires) + " 后更换）" : ""}`;
    action.append(statusActionButton("复制链接", () => $("copyShare").click(), true), statusActionButton("查看", () => showPage("share")));
    return;
  }
  if (!state.username) {
    main.textContent = "本机未开启远程协助";
    sub.textContent = "输入设备码连接别人，或登录后开启远程协助";
    action.append(statusActionButton("去连接", () => showPage("connect", true), true), statusActionButton("登录", () => $("account").click()));
    return;
  }
  main.textContent = "本机未开启远程协助";
  sub.textContent = "输入设备码连接别人，或开启远程协助";
  action.append(statusActionButton("去连接", () => showPage("connect", true), true), statusActionButton("开启远程协助", () => showPage("share")));
}
function updateBadges() {
  const shareBadge = $("shareBadge"), devicesBadge = $("devicesBadge");
  shareBadge.hidden = !state.sharing && state.phase !== "connected";
  devicesBadge.hidden = true;
  if (state.phase === "connected") {
    shareBadge.hidden = false;
    shareBadge.style.background = "var(--success)";
  }
  const online = (state.devicesOnline || 0);
  if (state.username && online > 0) {
    devicesBadge.hidden = false;
    devicesBadge.textContent = String(online);
  }
}

/* ---------- Refresh ---------- */
async function refresh(includeDevices = false) {
  const previousCode = state.info?.code;
  try {
    state = await api("status");
    serviceError = "";
    statusFailures = 0;
  } catch (e) {
    serviceError = userError(e);
    statusFailures++;
  }
  updateSharingExperience(previousCode);
  if (state.exiting) {
    await stop("RDPPlus 正在退出", false, false);
    document.querySelectorAll("button,input,select").forEach((el) => (el.disabled = true));
    return;
  }
  $("username").textContent = state.username || "尚未登录";
  $("account").textContent = state.username ? "账号" : "登录 / 注册";
  $("myDevice").textContent = state.device ? state.device.replace(/(...)(...)(...)/, "$1 $2 $3") : "— — —";
  $("myCode").textContent = state.info?.code || "— — —";
  const hasCode = !!state.info?.code;
  $("toggleCode").hidden = !hasCode;
  if (!hasCode) {
    $("myCode").classList.remove("masked");
    $("toggleCode").textContent = "隐藏";
  }
  $("myDevice").textContent = state.info?.device?.replace(/(...)(...)(...)/, "$1 $2 $3") || $("myDevice").textContent;
  $("sharingState").textContent = state.sharing ? (state.phase === "connected" ? "已连接" : "等待连接") : "未开启";
  $("sharingState").classList.toggle("on", state.sharing);
  if (!shareBusy) $("share").textContent = state.sharing ? "停止远程协助" : "开启远程协助";
  $("lan").disabled = state.sharing;
  $("adminControl").disabled = state.sharing || shareBusy;
  if (state.sharing) $("adminControl").checked = !!state.adminSharing;
  $("adminHint").hidden = !$("adminControl").checked || state.sharing;
  $("qrButton").hidden = !state.info?.qr || !state.sharing;
  $("copyShare").hidden = !state.sharing || !state.info?.code;
  $("rotateCode").hidden = !state.sharing || !state.info?.code;
  $("shareHint").textContent = state.sharing ? (state.adminSharing ? "已允许操作管理员窗口" : "这台电脑可以被远程控制") : "在这台电脑上开始共享";
  $("expiry").textContent = state.info?.expires ? "· " + Math.max(0, Math.ceil(state.info.expires - Date.now() / 1000)) + " 秒" : "";
  $("settingsAccount").textContent = state.username || "未登录";
  $("settingsLogin").textContent = state.username ? "账号" : "登录 / 注册";
  $("versionText").textContent = state.version || "版本信息不可用";
  $("trayRow").hidden = !state.tray;
  $("settingsGrants").disabled = !state.device;
  $("settingsGrants").title = state.device ? "" : "本机尚未生成设备码";
  renderGlobalStatus();
  updateBadges();
  renderSaved();
  renderRecent();
  if (includeDevices || currentPage === "devices") await refreshDevices(false);
}

/* ---------- Devices ---------- */
function deviceRow(dev, local, options = {}) {
  const card = node("div", null, "device " + (local ? "local" : options.saved ? "saved" : dev.online ? "online" : "offline"));
  const details = node("div", null, "details");
  const subtitle = local ? "本机" : options.saved ? "常用设备 · 点击连接" : dev.online ? "在线" : "离线" + (dev.lastSeen ? " · 上次在线 " + formatAgo(dev.lastSeen * 1000) : "");
  details.append(node("strong", dev.name || "未命名设备"), node("small", DeviceExperience.format(dev.id) + " · " + subtitle));
  const stateDot = node("span", null, "state");
  if (local || options.saved) stateDot.hidden = true;
  const actions = node("div", null, "deviceActions");
  const feedback = node("p", "", "deviceFeedback");
  feedback.setAttribute("role", "status");
  if (local) {
    actions.append(node("span", "本机", "localTag"));
  } else {
    const connect = node("button", "连接", "small primary");
    connect.type = "button";
    connect.disabled = options.saved ? false : !dev.online;
    connect.title = options.saved || dev.online ? "" : "设备离线，无法连接";
    connect.onclick = () => withBusy(connect, "连接中…", async () => {
      feedback.textContent = options.saved || dev.online ? "正在连接…" : "设备离线，无法连接";
      try {
        await start(await api(options.saved ? "saved" : "owned", options.saved ? { grant: options.grant } : { device: dev.id }));
        feedback.textContent = "";
      } catch (e) {
        feedback.textContent = userError(e);
        if (DeviceExperience.expired(String(e.message || e))) expiredGrant(dev);
        throw e;
      }
    }, null);
    actions.append(connect);
    const manage = node("button", "授权", "small ghost");
    manage.type = "button";
    manage.onclick = () => manageGrants(dev.id, dev.name);
    actions.append(manage);
  }
  card.append(deviceIcon(), stateDot, details, actions, feedback);
  return card;
}
function renderSaved() {
  const list = $("savedList");
  list.replaceChildren();
  const saved = state.saved || [];
  if (!saved.length) {
    list.append(node("div", state.username ? "还没有常用设备。连接时勾选“记住这台设备”即可出现在这里。" : "登录后，常用设备会出现在这里。", "empty"));
    return;
  }
  for (const dev of saved) {
    const card = deviceRow(dev, false, { saved: true, grant: dev.grant });
    list.append(card);
  }
}
async function refreshDevices(showBusy = false) {
  const list = $("deviceList");
  if (!state.username) {
    list.replaceChildren(node("div", "登录后，在这里找到你的电脑", "empty"));
    return;
  }
  if (devicesLoading) return;
  devicesLoading = true;
  setError("devicesError", "");
  list.replaceChildren(node("div", "正在读取设备…", "empty"));
  const btn = $("refresh");
  const oldLabel = btn ? btn.textContent : "";
  if (btn) { btn.disabled = true; if (showBusy) btn.textContent = "刷新中…"; }
  $("devicesRetry").hidden = true;
  try {
    const out = await api("devices");
    list.replaceChildren();
    const devices = out.devices || [];
    state.devicesOnline = devices.filter((d) => d.online).length;
    updateBadges();
    if (!devices.length) {
      list.append(node("div", "在另一台电脑登录并开启远程协助", "empty"));
    } else {
      for (const dev of devices) list.append(deviceRow(dev, dev.id === state.device));
    }
    devicesLoadedAt = Date.now();
    updateDevicesUpdated();
  } catch (e) {
    list.replaceChildren(node("div", "暂时无法读取设备", "empty"));
    setError("devicesError", userError(e));
    $("devicesRetry").hidden = false;
  } finally {
    devicesLoading = false;
    if (btn) { btn.disabled = false; btn.textContent = oldLabel; }
  }
}
$("refresh").onclick = () => refreshDevices(true);
$("devicesRetry").onclick = () => refreshDevices(true);
function updateDevicesUpdated() {
  const el = $("devicesUpdated");
  if (el) el.textContent = devicesLoadedAt ? formatAgo(devicesLoadedAt) : "尚未更新";
}

/* ---------- Recent ---------- */
function renderRecent() {
  const block = $("recentBlock"), list = $("recentList");
  list.replaceChildren();
  block.hidden = !state.username;
  if (!state.username) return;
  if (!recentConnections.length) {
    list.append(node("div", "还没有最近连接。连接成功一次后，这里可一键填入设备码。", "recentEmpty"));
    return;
  }
  for (const item of recentConnections.slice(0, 3)) {
    const b = node("button", null, "recentItem");
    b.type = "button";
    b.append(node("strong", item.name || "未命名设备"), node("small", DeviceExperience.format(item.device)));
    b.onclick = () => {
      $("device").value = DeviceExperience.format(item.device);
      $("code").value = "";
      $("code").focus();
      setError("connectError", "");
    };
    list.append(b);
  }
}
async function recordRecent(device, name) {
  try {
    const out = await api("prefs", { recent: { device, name } });
    recentConnections = out.recent || recentConnections;
    renderRecent();
  } catch {}
}

/* ---------- Account ---------- */
$("account").onclick = () => {
  if (state.username) {
    modal(state.username, [button("退出登录", async () => { await api("logout"); $("dialog").close(); await refresh(true); })], null);
    return;
  }
  const user = field("账号"), pass = field("密码（至少 10 位）", "password");
  user.input.autocomplete = "username";
  pass.input.autocomplete = "current-password";
  let register = false;
  const switcher = button("没有账号？注册", () => {
    register = !register;
    switcher.textContent = register ? "已有账号？登录" : "没有账号？注册";
    $("modalSubmit").textContent = register ? "注册并登录" : "登录";
  });
  modal("欢迎回来", [user.box, pass.box, switcher], async () => {
    await api(register ? "register" : "login", { username: user.input.value.trim(), password: pass.input.value });
    await refresh(true);
  }, "登录");
};

/* ---------- Share ---------- */
$("share").onclick = async () => {
  if (shareBusy) return;
  if (!state.sharing && !$("lan").checked && !state.canShare) {
    explainSharingLogin();
    return;
  }
  shareBusy = true;
  const btn = $("share");
  const old = btn.textContent;
  btn.disabled = true;
  $("adminControl").disabled = true;
  btn.setAttribute("aria-busy", "true");
  setError("shareError", "");
  btn.textContent = state.sharing ? "正在停止…" : $("adminControl").checked ? "请在电脑确认 Windows 提示…" : "正在开启共享…";
  try {
    await api(state.sharing ? "stop" : "share", { lan: $("lan").checked, admin: $("adminControl").checked });
    notice(state.sharing ? "远程协助已停止" : "远程协助已开启", 2500);
  } catch (e) {
    setError("shareError", userError(e));
  } finally {
    shareBusy = false;
    btn.removeAttribute("aria-busy");
    btn.disabled = false;
    btn.textContent = old;
    await refresh(true);
  }
};
$("toggleCode").onclick = () => {
  const hidden = $("myCode").classList.toggle("masked");
  $("toggleCode").textContent = hidden ? "显示" : "隐藏";
};
$("copyShare").onclick = async () => {
  const btn = $("copyShare");
  if (btn.dataset.busy) return;
  btn.dataset.busy = "1"; btn.disabled = true;
  const old = btn.textContent;
  btn.textContent = "复制中…";
  setError("shareError", "");
  try {
    await navigator.clipboard.writeText("RDPPlus 设备码：" + $("myDevice").textContent + "　验证码：" + $("myCode").textContent + "（限一次使用）");
    btn.textContent = "已复制";
    notice("连接信息已复制", 1800);
    setTimeout(() => { btn.textContent = old; btn.disabled = false; delete btn.dataset.busy; }, 1500);
  } catch (e) {
    setError("shareError", userError(e));
    btn.textContent = old; btn.disabled = false; delete btn.dataset.busy;
  }
};
$("qrButton").onclick = () => withBusy($("qrButton"), "生成中…", async () => {
  const qr = await api("qr"), img = node("img");
  img.src = qr.image;
  img.alt = "扫描连接本机";
  modal("扫码连接", [img, node("p", "验证码仅可使用一次", "subtle")], null);
}, "shareError");
$("rotateCode").onclick = () => {
  if (!confirm("换一个验证码会停止当前共享连接，并重新开启远程协助。继续？")) return;
  withBusy($("rotateCode"), "更新中…", async () => {
    const lan = $("lan").checked, admin = $("adminControl").checked;
    await api("stop");
    await api("share", { lan, admin });
    await refresh(true);
    $("codeUpdated").hidden = false;
    notice("验证码已更新", 2500);
  }, "shareError");
};
async function stopSharingNow() {
  await withBusy($("statusAction").querySelector("button"), "断开中…", async () => {
    await api("stop");
    await refresh(true);
    notice("已断开，并停止远程协助", 3000);
  }, "shareError");
}
$("adminControl").onchange = () => { $("adminHint").hidden = !$("adminControl").checked || state.sharing; };
$("adminHelp").onclick = () => modal("管理员窗口", [node("p", "开启后可操作以管理员身份运行的应用。Windows 会在这台电脑弹出确认，需要本机用户同意；请只向信任的人共享。")], null);
$("grants").onclick = () => {
  showPage("settings");
  if (state.device) manageGrants(state.device, state.name);
  else setError("settingsError", "本机尚未生成设备码，无法管理授权");
};

/* ---------- Grants ---------- */
function grantDate(seconds) {
  if (!seconds) return "";
  if (seconds * 1000 <= Date.now()) return "已过期";
  return "有效期至 " + new Date(seconds * 1000).toLocaleDateString("zh-CN");
}
async function manageGrants(device, name, refreshOnly = false) {
  const body = [];
  try {
    const out = await api("grants", { device }), grants = out.grants || [];
    if (!grants.length) {
      body.push(node("strong", "还没有设备获得授权", "grantEmpty"), node("p", "其他手机或电脑连接" + (name ? "“" + name + "”" : "这台电脑") + "时，勾选“记住这台设备”，就会出现在这里，之后无需验证码即可连接。", "subtle"));
    } else {
      body.push(node("p", "以下设备可免验证码连接，撤销后立即失效。", "subtle"));
      body.push(button("全部撤销", async () => {
        if (!confirm("撤销全部授权？所有已授权设备将无法再免验证码连接，当前共享连接会停止。")) return;
        await api("revoke-all", { device });
        await manageGrants(device, name);
        await refresh(true);
      }, "small revoke"));
      for (const g of grants) {
        const row = node("div", null, "grantRow"), details = node("div", null, "details");
        details.append(node("strong", g.name || "未命名设备"), node("small", grantDescription(g)));
        row.append(details, button("撤销", async () => {
          if (!confirm("撤销这条授权？该设备将无法再免验证码连接，当前共享连接会停止。")) return;
          await api("revoke", { device, grant: g.id });
          notice("授权已撤销，相关共享连接将停止", 3000);
          await manageGrants(device, name);
          await refresh(true);
        }, "small revoke"));
        body.push(row);
      }
    }
  } catch (e) {
    body.push(node("strong", "暂时无法读取授权", "grantEmpty"), node("p", userError(e), "subtle"));
    if (!state.username) body.push(node("p", "请先登录，并在这台电脑开启一次“开启远程协助”。", "subtle"));
  }
  if (refreshOnly && (!grantsView || !$("dialog").open)) return;
  modal(name ? "“" + name + "”的授权" : "管理授权", body, null);
  grantsView = { device, name };
}
$("settingsGrants").onclick = () => {
  if (!state.device) {
    setError("settingsError", "本机尚未生成设备码，无法管理授权");
    return;
  }
  manageGrants(state.device, state.name);
};

/* ---------- Connect ---------- */
$("connectForm").onsubmit = async (e) => {
  e.preventDefault();
  const b = e.submitter || $("connectForm").querySelector("button[type=submit]");
  if (b.disabled) return;
  setError("connectError", "");
  if (DeviceExperience.clean($("device").value).length !== 9) {
    setError("connectError", "请输入 9 位设备码");
    $("device").focus();
    return;
  }
  if (!/^[0-9]{6}$/.test($("code").value)) {
    setError("connectError", "请输入电脑端显示的 6 位验证码");
    $("code").focus();
    return;
  }
  await withBusy(b, "正在连接…", async () => {
    const config = await api("resolve", {
      device: DeviceExperience.clean($("device").value),
      code: $("code").value,
      remember: $("remember").checked,
    });
    await start(config);
    await recordRecent(DeviceExperience.clean($("device").value), config.name || "远程电脑");
    $("code").value = "";
  }, "connectError");
};
$("device").addEventListener("input", () => {
  const value = $("device"), digits = DeviceExperience.clean(value.value.slice(0, value.selectionStart)).length;
  value.value = DeviceExperience.format(value.value);
  let cursor = 0, count = 0;
  while (cursor < value.value.length && count < digits) if (/[0-9]/.test(value.value[cursor++])) count++;
  value.setSelectionRange(cursor, cursor);
  setError("connectError", "");
});
$("code").addEventListener("input", () => setError("connectError", ""));

/* ---------- Settings ---------- */
$("settingsLogin").onclick = () => $("account").click();
$("settingsQuality").onchange = async () => {
  const el = $("settingsQuality");
  el.disabled = true; setError("settingsError", "");
  try {
    await api("prefs", { quality: el.value });
    $("quality").value = el.value;
    updateOptionSummary();
    notice("默认画质已保存", 1800);
  } catch (e) { setError("settingsError", userError(e)); }
  finally { el.disabled = false; }
};
$("settingsNetwork").onchange = async () => {
  const el = $("settingsNetwork");
  el.disabled = true; setError("settingsError", "");
  try {
    await api("prefs", { network: el.value });
    $("network").value = el.value;
    updateOptionSummary();
    notice("默认网络已保存", 1800);
  } catch (e) { setError("settingsError", userError(e)); }
  finally { el.disabled = false; }
};
$("copyDiag").onclick = () => withBusy($("copyDiag"), "收集中…", async () => {
  const out = await api("diagnostics");
  await navigator.clipboard.writeText(out.text || "");
  flash($("copyDiag"), "已复制");
  notice("诊断信息已复制", 2500);
}, "settingsError");
$("openLog").onclick = () => withBusy($("openLog"), "打开中…", async () => {
  await api("open-log");
  notice("已在文件管理器中打开日志目录", 2500);
}, "settingsError");

/* ---------- Quality summary ---------- */
function updateOptionSummary() {
  const quality = $("quality"), network = $("network");
  const q = quality?.selectedOptions?.[0]?.textContent || "画质";
  const n = network?.selectedOptions?.[0]?.textContent || "网络";
  $("optionSummary").textContent = q.replace("（推荐）", "") + " · " + n.replace("网络：", "");
}
async function loadQualityCatalog() {
  const response = await fetch("/quality-tiers.json");
  if (!response.ok) throw Error("画质设置加载失败，请重新打开窗口");
  const catalog = await response.json();
  for (const id of ["quality", "sessionQuality", "settingsQuality"]) {
    const el = $(id);
    if (!el) continue;
    el.replaceChildren(...catalog.tiers.map((tier) => { const option = node("option", tier.label); option.value = tier.value; return option; }));
    el.value = catalog.default;
  }
  updateOptionSummary();
  return catalog;
}

/* ---------- Viewer status ---------- */
function updateViewerState() {
  if (!$("viewerState")) return;
  if (!sessionStartedAt) return;
  const name = state.name || "远程电脑";
  const path = viewerPath || "连接中";
  const quality = networkQualityLabel ? " · 网络 " + networkQualityLabel : "";
  $("viewerState").textContent = `正在控制 ${name} · 已加密 · ${path} · 已持续 ${formatDuration((Date.now() - sessionStartedAt) / 1000)}${quality}`;
}
$("viewerDiag").onclick = () => withBusy($("viewerDiag"), "复制中…", async () => {
  await navigator.clipboard.writeText($("viewerState").textContent + "\n" + $("metrics").textContent);
  flash($("viewerDiag"), "已复制");
}, null);
function updateViewerCapabilities() {
  const textSupported = !!(capabilities & 1);
  $("sendText").disabled = !textSupported;
  $("sendText").title = textSupported ? "" : "被控电脑版本不支持文字输入";
  const clipboardSupported = !!(capabilities & 2);
  $("clipboard").disabled = !clipboardSupported;
  $("clipboard").title = clipboardSupported ? "" : "被控电脑版本不支持剪贴板同步";
}
setInterval(() => { if (!$("viewer").hidden) updateViewerState(); }, 1000);
setInterval(() => { if (currentPage === "devices" && state.username) refreshDevices(false); updateDevicesUpdated(); }, 5000);
setInterval(() => { if (state.sharing || state.phase === "connected") { renderGlobalStatus(); if ($("expiry")) $("expiry").textContent = state.info?.expires ? "· " + Math.max(0, Math.ceil(state.info.expires - Date.now() / 1000)) + " 秒" : ""; } }, 1000);

const scans = {
  Escape: 0x01,
  Digit1: 0x02,
  Digit2: 0x03,
  Digit3: 0x04,
  Digit4: 0x05,
  Digit5: 0x06,
  Digit6: 0x07,
  Digit7: 0x08,
  Digit8: 0x09,
  Digit9: 0x0a,
  Digit0: 0x0b,
  Minus: 0x0c,
  Equal: 0x0d,
  Backspace: 0x0e,
  Tab: 0x0f,
  KeyQ: 0x10,
  KeyW: 0x11,
  KeyE: 0x12,
  KeyR: 0x13,
  KeyT: 0x14,
  KeyY: 0x15,
  KeyU: 0x16,
  KeyI: 0x17,
  KeyO: 0x18,
  KeyP: 0x19,
  BracketLeft: 0x1a,
  BracketRight: 0x1b,
  Enter: 0x1c,
  ControlLeft: 0x1d,
  KeyA: 0x1e,
  KeyS: 0x1f,
  KeyD: 0x20,
  KeyF: 0x21,
  KeyG: 0x22,
  KeyH: 0x23,
  KeyJ: 0x24,
  KeyK: 0x25,
  KeyL: 0x26,
  Semicolon: 0x27,
  Quote: 0x28,
  Backquote: 0x29,
  ShiftLeft: 0x2a,
  Backslash: 0x2b,
  KeyZ: 0x2c,
  KeyX: 0x2d,
  KeyC: 0x2e,
  KeyV: 0x2f,
  KeyB: 0x30,
  KeyN: 0x31,
  KeyM: 0x32,
  Comma: 0x33,
  Period: 0x34,
  Slash: 0x35,
  ShiftRight: 0x36,
  NumpadMultiply: 0x37,
  AltLeft: 0x38,
  Space: 0x39,
  CapsLock: 0x3a,
  F1: 0x3b,
  F2: 0x3c,
  F3: 0x3d,
  F4: 0x3e,
  F5: 0x3f,
  F6: 0x40,
  F7: 0x41,
  F8: 0x42,
  F9: 0x43,
  F10: 0x44,
  NumLock: 0x45,
  ScrollLock: 0x46,
  Numpad7: 0x47,
  Numpad8: 0x48,
  Numpad9: 0x49,
  NumpadSubtract: 0x4a,
  Numpad4: 0x4b,
  Numpad5: 0x4c,
  Numpad6: 0x4d,
  NumpadAdd: 0x4e,
  Numpad1: 0x4f,
  Numpad2: 0x50,
  Numpad3: 0x51,
  Numpad0: 0x52,
  NumpadDecimal: 0x53,
  F11: 0x57,
  F12: 0x58,
  NumpadEnter: 0x11c,
  ControlRight: 0x11d,
  NumpadDivide: 0x135,
  PrintScreen: 0x137,
  AltRight: 0x138,
  Home: 0x147,
  ArrowUp: 0x148,
  PageUp: 0x149,
  ArrowLeft: 0x14b,
  ArrowRight: 0x14d,
  End: 0x14f,
  ArrowDown: 0x150,
  PageDown: 0x151,
  Insert: 0x152,
  Delete: 0x153,
  MetaLeft: 0x15b,
  MetaRight: 0x15c,
  ContextMenu: 0x15d,
};
// Every message goes on each open input channel with one number; the host keeps the first
// copy. A stalled channel is skipped while the other one flows.
function send(type, length = 0, fill = () => {}) {
  const ready = [dc, backupInput].filter(isOpen);
  if (!epoch || !ready.length) return false;
  const usable = ready.filter((c) => c.bufferedAmount <= 32768);
  if (!usable.length) {
    log("END_REASON INPUT_BACKLOG");
    stop("输入通道拥堵，请重新连接");
    return false;
  }
  const data = new ArrayBuffer(24 + length),
    v = new DataView(data);
  v.setUint32(0, 0x31504452, true);
  v.setUint8(4, 1);
  v.setUint8(5, type);
  v.setUint16(6, length, true);
  v.setBigUint64(8, epoch, true);
  v.setBigUint64(16, ++sequence, true);
  fill(new DataView(data, 24));
  let sent = false;
  for (const channel of usable) {
    try {
      channel.send(data);
      sent = true;
    } catch {}
  }
  if (!sent) {
    log("END_REASON INPUT_SEND_FAILED");
    stop("输入通道已关闭");
  }
  return sent;
}
function key(scan, down, repeat = false) {
  send(5, 4, (v) => {
    v.setUint16(0, scan, true);
    v.setUint8(2, +down);
    v.setUint8(3, +repeat);
  });
}
function release() {
  send(6);
}
let clipboardDC=null,clipboardTimer=null,clipboardLast=null,clipboardEnabled=true,clipboardBusy=false;
let clipboardTail=Promise.resolve();
function clipboardTask(action){const result=clipboardTail.then(action,action);clipboardTail=result.catch(()=>{});return result;}
function validClipboard(value){
  if(value.length>32768||value.includes("\0"))return false;
  for(let i=0;i<value.length;i++){const c=value.charCodeAt(i);if(c>=0xd800&&c<=0xdbff){const n=value.charCodeAt(++i);if(!(n>=0xdc00&&n<=0xdfff))return false;}else if(c>=0xdc00&&c<=0xdfff)return false;}return true;
}
async function pollClipboard(){
  if(clipboardBusy||!clipboardEnabled||clipboardDC?.readyState!=="open"||!document.hasFocus())return;
  const channel=clipboardDC,current=generation,sessionHandle=handle;clipboardBusy=true;
  try{
    await clipboardTask(async()=>{
    if(current!==generation||!clipboardEnabled)return;
    const {text}=await api("clipboard-get",{handle:sessionHandle});
    if(current!==generation||channel!==clipboardDC||!clipboardEnabled||!validClipboard(text)||text===clipboardLast||channel.bufferedAmount>65536)return;
    const data=new ArrayBuffer(text.length*2),view=new DataView(data);for(let i=0;i<text.length;i++)view.setUint16(i*2,text.charCodeAt(i),true);
    channel.send(data);clipboardLast=text;
    });
  }catch{}finally{clipboardBusy=false;}
}
function openClipboard(){
  if(clipboardDC||!pc)return;
  const channel=pc.createDataChannel("rdpplus-clipboard-v1",{ordered:true}),current=generation;clipboardDC=channel;channel.binaryType="arraybuffer";
  channel.onopen=async()=>{if(current!==generation)return;try{await api("clipboard-enable",{handle,enabled:clipboardEnabled});if(current!==generation)return;channel.send(clipboardEnabled?"on":"off");pollClipboard();clipboardTimer=setInterval(pollClipboard,350);}catch{}};
  channel.onmessage=async e=>{
    if(!clipboardEnabled||current!==generation||!(e.data instanceof ArrayBuffer)||e.data.byteLength>65536||e.data.byteLength%2)return;
    const view=new DataView(e.data);let text="";for(let i=0;i<view.byteLength;i+=2)text+=String.fromCharCode(view.getUint16(i,true));
    if(!validClipboard(text)||text===clipboardLast)return;
    clipboardBusy=true;
    const sessionHandle=handle;
    try{await clipboardTask(async()=>{if(current!==generation||!clipboardEnabled)return;await api("clipboard-set",{handle:sessionHandle,text});if(current===generation)clipboardLast=text;});}catch{}finally{clipboardBusy=false;}
  };
}
$("clipboard").onclick=attempt(async()=>{
  clipboardEnabled=!clipboardEnabled;$("clipboard").textContent=clipboardEnabled?"剪贴板：开":"剪贴板：关";
  await api("clipboard-enable",{handle,enabled:clipboardEnabled});
  if(clipboardDC?.readyState==="open")clipboardDC.send(clipboardEnabled?"on":"off");
  clipboardLast=null;if(clipboardEnabled)pollClipboard();
});
function receive(buffer, input = dc) {
  if (!pc) return;
  if (buffer === "session-takeover") {
    input.send("session-takeover-ack");
    log("SESSION_TAKEOVER");
    stop("已被其他设备接管");
    return;
  }
  if (!(buffer instanceof ArrayBuffer) || buffer.byteLength < 24) {
    log("END_REASON INPUT_INVALID");
    stop("输入消息无效");
    return;
  }
  const v = new DataView(buffer),
    type = v.getUint8(5),
    size = v.getUint16(6, true),
    ep = v.getBigUint64(8, true),
    seq = v.getBigUint64(16, true);
  const sizes = { 1: 8, 7: 20, 9: 8 };
  if (
    v.getUint32(0, true) !== 0x31504452 ||
    v.getUint8(4) !== 1 ||
    sizes[type] !== size ||
    buffer.byteLength !== 24 + size ||
    (epoch && ep !== epoch) ||
    (!epoch && type !== 1)
  ) {
    log("END_REASON INPUT_STATE_INVALID");
    stop("输入状态失效，请重新连接");
    return;
  }
  // The host sends each message on every open channel; the copy that arrives second is dropped.
  // Numbers may skip: a stalled channel is left out while the other one carries everything.
  if (seq <= inSequence) return;
  inSequence = seq;
  lastHeard = performance.now();
  const p = new DataView(buffer, 24);
  if (type === 1) {
    if (epoch || !ep) {
      stop("会话无效");
      return;
    }
    remoteW = p.getUint32(0, true);
    remoteH = p.getUint32(4, true);
    if (!remoteW || !remoteH || remoteW > 16384 || remoteH > 16384) {
      stop("桌面尺寸无效");
      return;
    }
    epoch = ep;
    log(`WELCOME ${remoteW}x${remoteH}`);
    $("screen").focus();
    // Like Android: a short stall only releases held input; the session survives until 20 s.
    heartbeat = setInterval(() => {
      const silent = performance.now() - lastHeard;
      if (silent > 20000) {
        log("END_REASON HEARTBEAT_TIMEOUT");
        stop("连接无响应");
        return;
      }
      if (silent > 4500 && !silenceReleased) {
        silenceReleased = true;
        log("HEARTBEAT_STALL release");
        release();
      } else if (silent <= 4500) silenceReleased = false;
      send(8, 8, (v) =>
        v.setBigUint64(0, BigInt(Math.round(performance.now())), true),
      );
    }, 1000);
  } else if (type === 9) {
    lastPong = lastHeard;
    const rtt = lastPong - Number(p.getBigUint64(0, true));
    if (rtt >= 0 && rtt < 4500) networkRTT = rtt;
  } else if (type === 7) {
    if (capabilities !== p.getUint16(18, true)) log(`CAPABILITIES ${p.getUint16(18, true)}`);
    capabilities = p.getUint16(18, true);
    if(capabilities & 2) openClipboard();
    if (capabilities & 8) enableBackup(pc, generation);
    updateViewerCapabilities();
    drawCursor(p.getInt32(8, true), p.getInt32(12, true), !!p.getUint8(17));
  }
}
// The host may encode a smaller picture on weak links, so layout and input use the session size.
function applyNative() {
  $("video").style.width = nativeSize ? remoteW + "px" : "";
  $("video").style.height = nativeSize ? remoteH + "px" : "";
}
function geometry() {
  const s = $("screen");
  if (nativeSize)
    return {
      left: -s.scrollLeft,
      top: -s.scrollTop,
      width: remoteW,
      height: remoteH,
    };
  const scale = Math.min(s.clientWidth / remoteW, s.clientHeight / remoteH);
  return {
    left: (s.clientWidth - remoteW * scale) / 2,
    top: (s.clientHeight - remoteH * scale) / 2,
    width: remoteW * scale,
    height: remoteH * scale,
  };
}
function position(event, clamp = false) {
  if (!epoch) return null;
  if(document.pointerLockElement === $("screen"))return {x:Math.round(cursorX),y:Math.round(cursorY)};
  const bounds = $("screen").getBoundingClientRect(),
    g = geometry();
  let x = ((event.clientX - bounds.left - g.left) * remoteW) / g.width,
    y = ((event.clientY - bounds.top - g.top) * remoteH) / g.height;
  if (!clamp && (x < 0 || y < 0 || x >= remoteW || y >= remoteH)) return null;
  return {
    x: Math.max(0, Math.min(remoteW - 1, Math.round(x))),
    y: Math.max(0, Math.min(remoteH - 1, Math.round(y))),
  };
}
let pointerActive = false;
let cursorX=0,cursorY=0;
function drawCursor(x, y, visible = true) {
  cursorX=x;cursorY=y;
  const g = geometry(),
    c = $("remoteCursor");
  c.hidden = !visible;
  c.style.left =
    g.left + (x * g.width) / remoteW + $("screen").scrollLeft + "px";
  c.style.top = g.top + (y * g.height) / remoteH + $("screen").scrollTop + "px";
}
$("screen").onpointermove = (e) => {
  if(document.pointerLockElement === $("screen")){
    cursorX=Math.max(0,Math.min(remoteW-1,cursorX+e.movementX));cursorY=Math.max(0,Math.min(remoteH-1,cursorY+e.movementY));
  }
  const p = position(e, pointerActive);
  if (p) {
    send(2, 8, (v) => {
      v.setInt32(0, p.x, true);
      v.setInt32(4, p.y, true);
    });
    drawCursor(p.x, p.y);
  }
};
function pointer(e, down) {
  const p = position(e, !down);
  if (!p) return;
  const buttons = [0, 2, 1, 3, 4];
  if (e.button < 0 || e.button > 4) return;
  e.preventDefault();
  $("screen").focus();
  send(3, 10, (v) => {
    v.setInt32(0, p.x, true);
    v.setInt32(4, p.y, true);
    v.setUint8(8, buttons[e.button]);
    v.setUint8(9, +down);
  });
  if (down) {
    pointerActive = true;
    $("screen").setPointerCapture(e.pointerId);
  } else if (!e.buttons) {
    pointerActive = false;
    if ($("screen").hasPointerCapture(e.pointerId))
      $("screen").releasePointerCapture(e.pointerId);
  }
}
$("screen").onpointerdown = (e) => pointer(e, true);
$("screen").onpointerup = (e) => pointer(e, false);
$("screen").onpointercancel = () => {
  pointerActive = false;
  release();
};
$("screen").oncontextmenu = (e) => e.preventDefault();
$("screen").addEventListener(
  "wheel",
  (e) => {
    const p = position(e);
    if (!p) return;
    e.preventDefault();
    const scale = e.deltaMode === 1 ? 40 : e.deltaMode === 2 ? 800 : 1;
    send(4, 16, (v) => {
      v.setInt32(0, p.x, true);
      v.setInt32(4, p.y, true);
      v.setInt32(
        8,
        Math.max(-1200, Math.min(1200, Math.round(e.deltaX * scale))),
        true,
      );
      v.setInt32(
        12,
        Math.max(-1200, Math.min(1200, -Math.round(e.deltaY * scale))),
        true,
      );
    });
  },
  { passive: false },
);
for (const type of ["keydown", "keyup"])
  $("screen").addEventListener(type, (e) => {
    if (e.ctrlKey && e.altKey && e.code === "Backspace") {
      e.preventDefault();
      release();
      document.exitPointerLock();
      $("disconnect").focus();
      return;
    }
    const scan = scans[e.code];
    if (scan && !e.isComposing) {
      e.preventDefault();
      key(scan, type === "keydown", e.repeat);
    }
  });
window.addEventListener("blur", release);
$("screen").addEventListener("blur", release);
document.addEventListener("visibilitychange", () => {
  if (document.hidden) release();
});
async function waitGathering(peer) {
  const started = performance.now();
  let changed = started;
  peer.addEventListener("icecandidate", () => (changed = performance.now()));
  while (peer === pc && peer.iceGatheringState !== "complete") {
    if (performance.now() - started > 8000) break;
    if (
      performance.now() - started > 1500 &&
      performance.now() - changed > 600 &&
      peer.localDescription?.sdp.includes(" typ relay")
    )
      break;
    await new Promise((r) => setTimeout(r, 100));
  }
}
// Auto treats the PC as cellular when the browser says so (best effort: Edge and Chrome expose
// connection.type only on some platforms); a phone hotspot looks like Wi-Fi, hence the manual choice.
function cellularNetwork() {
  const mode = $("network").value;
  if (mode === "cellular") return true;
  if (mode === "fixed") return false;
  const c = navigator.connection;
  return c?.type === "cellular" || !!c?.saveData;
}
function tcpUrls(urls) {
  return (urls || []).filter((u) => u.startsWith("turn:") && u.includes("transport=tcp"));
}
function turnServer(info) {
  return (info?.iceServers || []).find((s) => (s.urls || []).some((u) => u.startsWith("turn:")));
}
// UDP mode keeps the pairing's normal candidates; TCP mode uses only the TCP relay.
function peerConfig(info, tcp) {
  const turn = turnServer(info);
  if (tcp) return { iceServers: [{ urls: tcpUrls(turn.urls), username: turn.username, credential: turn.credential }], iceTransportPolicy: "relay" };
  return { iceServers: info.iceServers, iceTransportPolicy: info.relay ? "relay" : "all" };
}
// Relay allocations need an unexpired username, so later connections ask the bridge again.
async function freshIce() {
  const owner = handle;
  try {
    const info = await api("viewer-info", { handle: owner });
    if (owner === handle) iceInfo = info;
    return info;
  } catch {
    return null;
  }
}
function describeSdp(stage, sdp) {
  const lines = sdp.split(/\r?\n/).filter((l) => l.startsWith("a=candidate:"));
  const count = (type) => lines.filter((l) => l.includes(" typ " + type)).length;
  log(`${stage} candidates=${lines.length} relay=${count("relay")} srflx=${count("srflx")} host=${count("host")} ipv6=${lines.filter((l) => (l.split(/\s+/)[4] || "").includes(":")).length}`);
}
function addMedia(peer) {
  const videoTransceiver = peer.addTransceiver("video", { direction: "recvonly" });
  const codecs = RTCRtpReceiver.getCapabilities("video")?.codecs;
  if (codecs && videoTransceiver.setCodecPreferences)
    videoTransceiver.setCodecPreferences([...codecs.filter((c) => c.mimeType.toLowerCase() === "video/h264"), ...codecs.filter((c) => c.mimeType.toLowerCase() !== "video/h264")]);
  peer.addTransceiver("audio", { direction: "recvonly" });
}
function attachAudio(track) {
  $("audio").srcObject = track ? new MediaStream([track]) : null;
  if (track) $("audio").play().catch(() => { $("audioToggle").textContent = "点击播放声音"; });
}
function showStatus(text, ms = 0) {
  clearTimeout(statusTimer);
  statusTimer = null;
  $("connecting").textContent = text;
  $("connecting").hidden = false;
  if (ms) statusTimer = setTimeout(() => ($("connecting").hidden = true), ms);
}
function signalMessage(text) {
  if (typeof text !== "string" || text.length > 65536) return;
  const split = text.indexOf("\n"),
    kind = split < 0 ? text : text.slice(0, split),
    sdp = split < 0 ? "" : text.slice(split + 1);
  if (kind === "control-answer") backupPC?.setRemoteDescription({ type: "answer", sdp }).catch(() => log("BACKUP_SDP_ERROR"));
  else if (kind === "media-answer") pendingMedia?.setRemoteDescription({ type: "answer", sdp }).catch(() => restartFailed("answer"));
  else if (kind === "media-reject") restartFailed("rejected");
}
function sendSignal(text) {
  const channel = isOpen(backupSignal) ? backupSignal : isOpen(signalDC) ? signalDC : null;
  if (!channel) return false;
  try {
    channel.send(text);
    return true;
  } catch {
    return false;
  }
}
function inputClosed() {
  if (isOpen(dc) || isOpen(backupInput)) {
    log("INPUT_PATH_CLOSED");
    return;
  }
  log("END_REASON INPUT_CHANNEL_CLOSED");
  stop("输入通道已关闭");
}
// Host capability 8: it accepts a TCP-relayed backup connection.
function enableBackup(peer, current) {
  if (signalDC || peer !== pc || !tcpUrls(turnServer(iceInfo)?.urls).length) return;
  const channel = (signalDC = peer.createDataChannel("rdpplus-signal-v1", { ordered: true }));
  channel.onopen = () => {
    if (current === generation) startBackup(current);
  };
  channel.onmessage = (e) => {
    if (current === generation) signalMessage(e.data);
  };
}
async function startBackup(current) {
  if (current !== generation || backupPC || backupAttempts >= 5 || !pc) return;
  backupAttempts++;
  log(`BACKUP_CREATE attempt=${backupAttempts}`);
  const info = (await freshIce()) || iceInfo;
  if (current === generation && !backupPC) createBackup(info, current);
}
function createBackup(info, current) {
  if (!tcpUrls(turnServer(info)?.urls).length) return;
  backupOfferSent = false;
  let created;
  try {
    created = new RTCPeerConnection(peerConfig(info, true));
  } catch {
    log("BACKUP_CREATE_FAILED");
    return;
  }
  backupPC = created;
  const input = (backupInput = created.createDataChannel("rdpplus-input-tcp-v1", { ordered: true }));
  input.binaryType = "arraybuffer";
  input.onmessage = (e) => {
    if (current === generation && backupPC === created) receive(e.data, input);
  };
  input.onopen = () => {
    if (current === generation && backupPC === created) log("BACKUP_INPUT open");
  };
  input.onclose = () => {
    if (current !== generation || backupPC !== created) return;
    log("BACKUP_INPUT closed");
    inputClosed();
  };
  const channel = (backupSignal = created.createDataChannel("rdpplus-signal-v1", { ordered: true }));
  channel.onmessage = (e) => {
    if (current === generation && backupPC === created) signalMessage(e.data);
  };
  created.onicegatheringstatechange = () => {
    if (created.iceGatheringState === "complete") sendBackupOffer(created, current);
  };
  created.onconnectionstatechange = () => {
    if (current !== generation || backupPC !== created) return;
    log(`BACKUP ${created.connectionState}`);
    if (created.connectionState === "failed") {
      dropBackup();
      backupRetryTimer = setTimeout(() => startBackup(current), 10000);
    }
  };
  created.createOffer().then((offer) => created.setLocalDescription(offer)).catch(() => log("BACKUP_SDP_ERROR"));
  // Some networks never report complete; a TCP relay candidate is enough.
  setTimeout(() => sendBackupOffer(created, current), 8000);
}
function sendBackupOffer(created, current) {
  const sdp = created.localDescription?.sdp;
  if (current !== generation || backupPC !== created || backupOfferSent || !sdp || !sdp.includes(" typ relay")) return;
  if (sendSignal("control-offer\n" + sdp)) {
    backupOfferSent = true;
    log("BACKUP_OFFER");
  }
}
function dropBackup() {
  for (const channel of [backupInput, backupSignal])
    if (channel) {
      channel.onopen = channel.onmessage = channel.onclose = null;
      channel.close();
    }
  backupInput = backupSignal = null;
  const peer = backupPC;
  backupPC = null;
  if (peer) {
    peer.onicegatheringstatechange = peer.onconnectionstatechange = null;
    peer.close();
  }
}
function graceBegin() {
  if (graceStart) return false;
  graceStart = performance.now();
  return true;
}
function graceClear() {
  const pending = !!graceStart;
  graceStart = 0;
  clearTimeout(graceTimer);
  graceTimer = null;
  return pending;
}
// With the backup carrying input, media gets a minute to move to another path.
function graceTimeout() {
  const now = performance.now();
  if (graceStart && now - graceStart >= 3000 && (!isOpen(backupInput) || now - mediaLostAt >= 60000)) {
    log("END_REASON ICE_RECOVERY_TIMEOUT");
    stop("网络通道未恢复，请重新连接");
  }
}
function recovered() {
  if (!graceClear()) return;
  log("ICE_RECOVERED");
  showStatus("连接已恢复", 2000);
}
function firstPathState(state) {
  if (state === "connected" || state === "completed") {
    if (!mediaPeer) recovered();
  } else if (state === "disconnected" || state === "failed") {
    if (isOpen(backupInput)) {
      // Input still flows over the backup; media moves to the TCP relay.
      if (!mediaPeer) mediaLost(state);
      else log(`FIRST_PATH ${state}`);
    } else if (state === "failed") {
      graceClear();
      log("END_REASON ICE_FAILED");
      stop("网络通道失败，请重新连接");
    } else if (graceBegin()) {
      mediaLostAt = performance.now();
      log("ICE_RECOVERY_WAIT 3000ms");
      showStatus("网络波动，正在等待恢复…");
      graceTimer = setTimeout(graceTimeout, 3000);
    }
  }
}
// The connection carrying media lost its path while the backup still carries input.
function mediaLost(reason) {
  if (graceBegin()) {
    mediaLostAt = performance.now();
    log("ICE_RECOVERY_WAIT backup");
    graceTimer = setTimeout(graceTimeout, 60000);
  }
  showStatus("网络波动，正在恢复…");
  switchMedia("tcp", reason);
}
function choosePath(loss) {
  if (restartMode || !isOpen(backupInput)) return;
  const action = mediaPath.sample(performance.now(), loss);
  if (action === "tcp") {
    showStatus("网络受限，正在切换到 TCP 线路…");
    switchMedia("tcp", "loss");
  } else if (action === "udp") switchMedia("udp", "retry");
}
// Media moves to a fresh connection negotiated over the in-session signal channel. An ICE
// restart would not do: WebRTC keeps a higher-ranked old pair that still answers checks,
// even while it loses most packets.
async function switchMedia(mode, reason) {
  const current = generation;
  if (restartMode || (mode === "udp" && mediaPath.mode === "udp")) return;
  if (!isOpen(backupSignal) && !isOpen(signalDC)) return;
  restartMode = mode;
  restartOfferSent = false;
  log(`MEDIA_SWITCH ${mode} reason=${reason}`);
  restartTimer = setTimeout(() => restartFailed("timeout"), 15000);
  const info = (await freshIce()) || iceInfo;
  if (current !== generation || restartMode !== mode) return;
  createMediaPeer(mode, info, current);
}
function createMediaPeer(mode, info, current) {
  let created;
  try {
    created = new RTCPeerConnection(peerConfig(info, mode === "tcp"));
  } catch {
    restartFailed("create");
    return;
  }
  pendingMedia = created;
  pendingVideo = pendingAudio = null;
  created.onicegatheringstatechange = () => {
    if (created.iceGatheringState === "complete") sendMediaOffer(created, false, current);
  };
  created.oniceconnectionstatechange = () => {
    log(`MEDIA_ICE ${created.iceConnectionState}`);
    if (current === generation) mediaIceState(created, created.iceConnectionState);
  };
  created.ontrack = (e) => {
    if (current !== generation || created !== pendingMedia) return;
    if (e.track.kind === "video") pendingVideo = e.track;
    else pendingAudio = e.track;
  };
  addMedia(created);
  created.createOffer().then((offer) => created.setLocalDescription(offer)).catch(() => restartFailed("offer"));
  // Some networks never report complete; any candidate is enough to try.
  setTimeout(() => sendMediaOffer(created, true, current), 6000);
}
function sendMediaOffer(created, force, current) {
  if (current !== generation || !restartMode || created !== pendingMedia || restartOfferSent) return;
  const sdp = created.localDescription?.sdp;
  if (!sdp) return;
  if (!sdp.includes("a=candidate:")) {
    if (force) restartFailed("candidates");
    return;
  }
  if (sendSignal(`media-offer ${restartMode}\n${sdp}`)) restartOfferSent = true;
  else restartFailed("signal");
}
function mediaIceState(created, state) {
  const connected = state === "connected" || state === "completed",
    lost = state === "disconnected" || state === "failed";
  if (created === pendingMedia) {
    if (connected) activateMedia();
    else if (state === "failed") restartFailed("ice");
  } else if (created === mediaPeer) {
    if (connected) recovered();
    if (lost && isOpen(backupInput)) mediaLost(state);
  }
}
// The new connection is up: show its video and play its audio; the host stops the old one.
function activateMedia() {
  const mode = restartMode,
    peer = pendingMedia;
  if (!mode || !peer) return;
  clearTimeout(restartTimer);
  restartTimer = null;
  restartMode = pendingMedia = null;
  if (pendingVideo) {
    $("video").srcObject = new MediaStream([pendingVideo]);
    $("video").play().catch(() => {});
  }
  attachAudio(pendingAudio);
  pendingVideo = pendingAudio = null;
  const old = mediaPeer;
  mediaPeer = peer;
  old?.close();
  previousStats = trendBase = null;
  recovered();
  mediaPath.switched(performance.now(), mode);
  log(`MEDIA_SWITCHED ${mode}`);
  showStatus(mode === "tcp" ? "已切换到 TCP 线路" : "已切回 UDP 线路", 2000);
}
function restartFailed(reason) {
  const mode = restartMode;
  if (!mode) return;
  clearTimeout(restartTimer);
  restartTimer = null;
  restartMode = null;
  log(`MEDIA_SWITCH_FAILED ${mode} reason=${reason}`);
  mediaPath.failed(performance.now(), mode);
  pendingMedia?.close();
  pendingMedia = pendingVideo = pendingAudio = null;
  if (!graceStart) $("connecting").hidden = true;
  // Without media the backup keeps input alive; keep trying to bring media back.
  const state = (mediaPeer || pc)?.iceConnectionState,
    current = generation;
  if (state === "disconnected" || state === "failed") setTimeout(() => current === generation && switchMedia("tcp", "retry"), 5000);
}
async function start(config) {
  if (pc) await stop();
  const current = ++generation;
  handle = config.handle;
  iceInfo = config;
  epoch = 0n;
  sequence = 0n;
  inSequence = 0n;
  capabilities = 0;
  previousStats = trendBase = null;
  networkRTT = null;
  lastHeard = performance.now();
  silenceReleased = false;
  candidatesLogged = false;
  lastPath = lastSize = "";
  mediaPath = new MediaPath();
  nativeSize = false;
  applyNative();
  $("screen").classList.remove("native");
  $("fit").textContent = "原尺寸";
  $("home").hidden = true;
  $("viewer").hidden = false;
  $("toolbar").hidden = false;
  $("showTools").hidden = true;
  sessionStartedAt = Date.now();
  viewerPath = "";
  networkQualityLabel = "";
  $("viewerState").textContent = "正在建立加密连接…";
  $("sessionQuality").disabled = false;
  $("disconnect").disabled = false;
  $("disconnect").textContent = "断开";
  capabilities = 0;
  updateViewerCapabilities();
  showStatus("正在建立加密连接…");
  $("sessionQuality").value = $("quality").value;
  $("metrics").textContent = "等待画面";
  sessionCellular = cellularNetwork();
  const turn = turnServer(config);
  log(`SESSION_START client=browser quality=${$("quality").value} network=${$("network").value} cellular=${sessionCellular} relayOnly=${!!config.relay} turn=${!!turn} tcpRelay=${tcpUrls(turn?.urls).length}`);
  const peer = new RTCPeerConnection({
    iceServers: config.iceServers,
    iceTransportPolicy: config.relay ? "relay" : "all",
  });
  pc = peer;
  dc = peer.createDataChannel("rdpplus-input-v1", { ordered: true });
  dc.binaryType = "arraybuffer";
  dc.onmessage = (e) => {
    if (current === generation) receive(e.data);
  };
  dc.onopen = () => log("DATA_CHANNEL open");
  dc.onclose = () => {
    if (current !== generation) return;
    log("DATA_CHANNEL closed");
    inputClosed();
  };
  addMedia(peer);
  peer.ontrack = (e) => {
    if (current === generation) {
      if(e.track.kind==="audio"){attachAudio(e.track);return;}
      log("VIDEO_TRACK");
      $("video").srcObject = new MediaStream([e.track]);
      $("video")
        .play()
        .catch(() => {});
    }
  };
  peer.onicegatheringstatechange = () => log(`GATHERING ${peer.iceGatheringState}`);
  peer.onicecandidateerror = (e) => log(`CANDIDATE_ERROR ${(e.url || "").includes("transport=tcp") ? "TURN_TCP" : (e.url || "").includes("transport=udp") ? "TURN_UDP" : "OTHER"} ${e.errorCode}`);
  peer.oniceconnectionstatechange = () => {
    log(`ICE ${peer.iceConnectionState}`);
    if (current === generation) firstPathState(peer.iceConnectionState);
  };
  peer.onconnectionstatechange = () => {
    log(`PEER ${peer.connectionState}`);
    // A DTLS failure leaves ICE connected; treat it like a lost media path.
    if (current === generation && peer.connectionState === "failed" && peer.iceConnectionState !== "failed") {
      if (!isOpen(backupInput)) stop("网络连接已中断");
      else if (!mediaPeer) mediaLost("PEER_FAILED");
    }
  };
  try {
    await peer.setLocalDescription(await peer.createOffer());
    await waitGathering(peer);
    if (current !== generation) return;
    const quality = $("quality").value;
    const sdp = peer.localDescription.sdp.replace(
      "\r\nm=",
      "\r\na=x-rdpplus-quality:" + quality + "\r\na=x-rdpplus-client:browser" + (sessionCellular ? "\r\na=x-rdpplus-network:cellular" : "") + "\r\nm=",
    );
    describeSdp("LOCAL_OFFER", sdp);
    const offered = performance.now();
    await api("offer", { handle, sdp });
    log("OFFER_SENT");
    for (let i = 0; i < 200; i++) {
      if (current !== generation) return;
      const answer = await api("answer", { handle });
      if (answer.status === 200) {
        log(`ANSWER_RECEIVED waited=${Math.round(performance.now() - offered)}ms`);
        describeSdp("REMOTE_ANSWER", answer.body);
        await peer.setRemoteDescription({ type: "answer", sdp: answer.body });
        statsTimer = setInterval(() => measure(current), 1000);
        return;
      }
      await new Promise((r) => setTimeout(r, 200));
    }
    log("END_REASON HOST_NO_ANSWER");
    throw Error("电脑未响应");
  } catch (e) {
    if (current === generation) await stop(e.message);
    throw e;
  }
}
$("video").onplaying = () => {
  $("connecting").hidden = true;
};
const delta = (now, before, key) => {
  const a = now?.[key],
    b = before?.[key];
  return Number.isFinite(a) && Number.isFinite(b) && a >= b ? a - b : null;
};
// Interval means; cumulative processing includes buffer time, so never sum the two.
function averageMs(now, before, total, count) {
  const seconds = delta(now, before, total),
    samples = delta(now, before, count);
  return seconds != null && samples > 0 ? (seconds * 1000) / samples : null;
}
// Interval loss in percent: newly lost / (newly lost + newly received).
function lossPercent(now, before) {
  const lost = delta(now, before, "packetsLost"),
    received = delta(now, before, "packetsReceived");
  if (lost == null || received == null || lost + received <= 0) return null;
  return Math.min(100, (lost * 100) / (lost + received));
}
const fixed = (value, digits = 1) => (value == null || !Number.isFinite(value) ? "—" : value.toFixed(digits));
async function measure(current) {
  try {
    const peer = mediaPeer || pc;
    if (!peer) return;
    const report = await peer.getStats();
    if (current !== generation || peer !== (mediaPeer || pc)) return;
    let inbound, pair;
    report.forEach((s) => {
      if (s.type === "inbound-rtp" && s.kind === "video") inbound = s;
      if (s.type === "transport" && s.selectedCandidatePairId)
        pair = report.get(s.selectedCandidatePairId);
    });
    if (!pair)
      report.forEach((s) => {
        if (
          s.type === "candidate-pair" &&
          s.nominated &&
          s.state === "succeeded"
        )
          pair = s;
      });
    if (!inbound) return;
    const dt = previousStats
      ? (inbound.timestamp - previousStats.timestamp) / 1000
      : 0;
    const fps =
        dt > 0
          ? Math.max(
              0,
              (inbound.framesDecoded - previousStats.framesDecoded) / dt,
            )
          : null,
      mbps =
        dt > 0
          ? Math.max(
              0,
              ((inbound.bytesReceived - previousStats.bytesReceived) * 8) /
                dt /
                1e6,
            )
          : null;
    const bufferMs = averageMs(inbound, previousStats, "jitterBufferDelay", "jitterBufferEmittedCount"),
      decodeMs = averageMs(inbound, previousStats, "totalDecodeTime", "framesDecoded"),
      loss = dt > 0 ? lossPercent(inbound, previousStats) : null;
    const rtt = (pair?.currentRoundTripTime != null
        ? pair.currentRoundTripTime * 1000
        : null);
    let path = "";
    if (pair) {
      const local = report.get(pair.localCandidateId),
        remote = report.get(pair.remoteCandidateId);
      const relayed = [local?.candidateType, remote?.candidateType].includes("relay");
      path = relayed ? "中继" : "直连";
      const label = relayed ? path + (local?.relayProtocol ? "·" + local.relayProtocol.toUpperCase() : "") : path;
      if (label !== lastPath) {
        lastPath = label;
        log(`PATH ${label} local=${local?.candidateType || "—"} remote=${remote?.candidateType || "—"} carrier=${mediaPeer ? "media" : "first"}`);
      }
    }
    if (path) viewerPath = path;
    networkQualityLabel = rtt == null && loss == null ? "" : rtt != null && rtt < 80 && (loss ?? 0) < 1 ? "好" : rtt != null && rtt < 180 && (loss ?? 0) < 5 ? "一般" : "差";
    if (!candidatesLogged) {
      candidatesLogged = true;
      const counts = {};
      let ipv6 = 0;
      report.forEach((s) => {
        if (s.type !== "local-candidate") return;
        counts[s.candidateType || "other"] = (counts[s.candidateType || "other"] || 0) + 1;
        if ((s.address || s.ip || "").includes(":")) ipv6++;
      });
      log(`CANDIDATES host=${counts.host || 0} srflx=${counts.srflx || 0} relay=${counts.relay || 0} ipv6=${ipv6}`);
    }
    const size = `${inbound.frameWidth || 0}x${inbound.frameHeight || 0}`;
    // The host steps its picture size down on weak links; this shows when.
    if (inbound.frameWidth && size !== lastSize) {
      lastSize = size;
      log(`VIDEO_SIZE ${size}`);
    }
    // Record when a visible glitch is likely, so stutters can be matched to causes later.
    const freezes = delta(inbound, previousStats, "freezeCount") || 0,
      drops = delta(inbound, previousStats, "framesDropped") || 0,
      now = performance.now();
    if (((loss ?? 0) >= 1 || freezes > 0 || drops > 0) && now - glitchAt > 2000) {
      glitchAt = now;
      log(`MEDIA_GLITCH loss=${fixed(loss)}% freeze+${freezes} drop+${drops} nack+${delta(inbound, previousStats, "nackCount") || 0} pli+${delta(inbound, previousStats, "pliCount") || 0} fps=${fixed(fps, 0)} rtt=${fixed(rtt, 0)} mbps=${fixed(mbps)}`);
    }
    if (!trendBase) trendBase = inbound;
    else if (inbound.timestamp - trendBase.timestamp >= 10000) {
      const seconds = (inbound.timestamp - trendBase.timestamp) / 1000,
        d = (key) => delta(inbound, trendBase, key) || 0;
      log(
        `TREND fps=${fixed(d("framesDecoded") / seconds, 0)} mbps=${fixed((d("bytesReceived") * 8) / seconds / 1e6)} rtt=${fixed(rtt, 0)} loss=${fixed(lossPercent(inbound, trendBase))}% lost+${d("packetsLost")} freeze+${d("freezeCount")} drop+${d("framesDropped")} nack+${d("nackCount")} pli+${d("pliCount")}` +
          ` buffer=${fixed(averageMs(inbound, trendBase, "jitterBufferDelay", "jitterBufferEmittedCount"))}ms decode=${fixed(averageMs(inbound, trendBase, "totalDecodeTime", "framesDecoded"))}ms` +
          ` input_rtt=${fixed(networkRTT)}ms size=${size} path=${lastPath || "—"} decoder=${inbound.decoderImplementation || "—"} carrier=${mediaPeer ? "media" : "first"}`,
      );
      trendBase = inbound;
    }
    previousStats = inbound;
    if (dt > 0) choosePath(loss);
    $("metrics").textContent =
      `RTT ${rtt == null ? "—" : Math.round(rtt)} ms · ${fps == null ? "—" : Math.round(fps)} FPS · ${mbps == null ? "—" : mbps.toFixed(1)} Mbps · ${inbound.frameWidth || $("video").videoWidth}×${inbound.frameHeight || $("video").videoHeight} · ${path}\n输入往返 ${networkRTT==null?"—":networkRTT.toFixed(1)} ms · 缓冲 ${bufferMs==null?"—":bufferMs.toFixed(1)} ms · 解码 ${decodeMs==null?"—":decodeMs.toFixed(1)} ms · 丢包 ${fixed(loss)}%${networkQualityLabel ? " · 网络 " + networkQualityLabel : ""}`;
    updateViewerState();
  } catch {}
}
function teardownNetwork() {
  for (const timer of [backupRetryTimer, restartTimer, graceTimer, statusTimer]) clearTimeout(timer);
  backupRetryTimer = restartTimer = graceTimer = statusTimer = null;
  graceStart = 0;
  if (signalDC) {
    signalDC.onopen = signalDC.onmessage = null;
    signalDC.close();
  }
  signalDC = null;
  dropBackup();
  pendingMedia?.close();
  mediaPeer?.close();
  pendingMedia = mediaPeer = pendingVideo = pendingAudio = null;
  restartMode = null;
  restartOfferSent = false;
  backupAttempts = 0;
  backupOfferSent = false;
  iceInfo = null;
  trendBase = null;
}
async function stop(reason = "", keep = false, refreshState = true) {
  if (handle) log(`STOP reason=${reason || (keep ? "reconnect" : "user")}`);
  release();
  document.exitPointerLock();
  clearInterval(clipboardTimer);clipboardTimer=null;clipboardDC?.close();clipboardDC=null;clipboardLast=null;
  ++generation;
  clearInterval(heartbeat);
  clearInterval(statsTimer);
  heartbeat = statsTimer = null;
  epoch = 0n;
  const old = handle;
  handle = null;
  const peer = pc;
  pc = null;
  dc = null;
  teardownNetwork();
  peer?.close();
  $("video").srcObject = null;
  $("audio").srcObject = null;
  $("remoteCursor").hidden = true;
  sessionStartedAt = 0;
  viewerPath = "";
  networkQualityLabel = "";
  try {
    if (old) await api(keep ? "reconnect" : "disconnect", { handle: old });
  } catch {}
  if (!keep) {
    $("viewer").hidden = true;
    $("home").hidden = false;
    if (document.fullscreenElement) document.exitFullscreen().catch(() => {});
    notice(reason);
    if (refreshState) await refresh().catch(() => {});
  }
  flushLog();
  return old;
}
$("disconnect").onclick = () => withBusy($("disconnect"), "正在断开…", () => stop(), null);
$("audioToggle").onclick=async()=>{
  const audio=$("audio"), btn=$("audioToggle");
  try {
    if(audio.paused){audio.muted=false;await audio.play();}
    else audio.muted=!audio.muted;
    btn.textContent=audio.muted?"声音：关":"声音：开";
  } catch(e) {
    btn.textContent="点击播放声音";
    btn.title="浏览器阻止了自动播放，请点击一次";
  }
};
$("captureMouse").onclick=attempt(async()=>{
  if(document.pointerLockElement)document.exitPointerLock();
  else {$("screen").focus();await $("screen").requestPointerLock();}
});
document.addEventListener("pointerlockchange",()=>{release();$("captureMouse").textContent=document.pointerLockElement?"释放鼠标":"捕获鼠标";});
$("full").onclick = attempt(async () => {
  if (document.fullscreenElement) await document.exitFullscreen();
  else await $("viewer").requestFullscreen();
  $("screen").focus();
});
$("fit").onclick = () => {
  nativeSize = !nativeSize;
  applyNative();
  $("screen").classList.toggle("native", nativeSize);
  $("fit").textContent = nativeSize ? "适应窗口" : "原尺寸";
};
$("hideTools").onclick = () => {
  $("toolbar").hidden = true;
  $("showTools").hidden = false;
  $("screen").focus();
};
$("showTools").onclick = () => {
  $("toolbar").hidden = false;
  $("showTools").hidden = true;
};
$("sessionQuality").onchange = async () => {
  const select = $("sessionQuality"), quality = select.value;
  if (select.disabled) return;
  select.disabled = true;
  const previous = $("quality").value;
  $("quality").value = quality;
  api("prefs", { quality }).catch(() => {});
  try {
    $("connecting").hidden = false;
    $("connecting").textContent = "正在切换画质…";
    const old = await stop("", true);
    const config = await api("viewer-info", { handle: old });
    await new Promise((r) => setTimeout(r, 1200));
    await start(config);
  } catch (e) {
    $("quality").value = previous;
    select.value = previous;
    notice(userError(e), 4000);
  } finally {
    select.disabled = false;
  }
};
$("sendText").onclick = () => {
  release();
  if (!(capabilities & 1)) {
    notice("请更新被控电脑以支持文字输入");
    return;
  }
  const text = field("发送文字", "textarea");
  modal("文字输入", [text.box], () => {
    const value = text.input.value;
    for (let i = 0; i < value.length; ) {
      let end = Math.min(value.length, i + 2048);
      if (
        end < value.length &&
        value.charCodeAt(end - 1) >= 0xd800 &&
        value.charCodeAt(end - 1) <= 0xdbff
      )
        --end;
      const part = value.slice(i, end);
      if(!send(10, part.length * 2, (v) => {
        for (let j = 0; j < part.length; j++)
          v.setUint16(j * 2, part.charCodeAt(j), true);
      }))throw Error("文字未完整发送，请检查连接后重试");
      i = end;
    }
    notice(`已发送 ${Array.from(value).length} 个字`);
  });
};
$("shortcut").onclick = () => {
  release();
  const entries = [
    ["Win", [0x15b]],
    ["Win + E", [0x15b, 0x12]],
    ["Win + D", [0x15b, 0x20]],
    ["Alt + Tab", [0x38, 0x0f]],
    ["Ctrl + C", [0x1d, 0x2e]],
    ["Ctrl + V", [0x1d, 0x2f]],
    ["Ctrl + Alt + Del", [0x1d, 0x38, 0x153]],
  ];
  modal(
    "快捷键",
    entries
      .filter(([name]) => name !== "Ctrl + Alt + Del")
      .map(([name, keys]) =>
        button(name, () => {
          keys.forEach((k) => key(k, true));
          keys
            .slice()
            .reverse()
            .forEach((k) => key(k, false));
          $("dialog").close();
          $("screen").focus();
        }),
      ),
    null,
  );
};
window.addEventListener("pagehide", () => {
  release();
  for (const peer of [pc, backupPC, mediaPeer, pendingMedia]) peer?.close();
  if (logQueue.length)
    fetch("/api", {
      method: "POST",
      headers: { Authorization: "Bearer " + token, "Content-Type": "application/json" },
      body: JSON.stringify({ action: "viewer-log", lines: logQueue.splice(0, 100) }),
      keepalive: true,
    }).catch(() => {});
  fetch("/api", {
    method: "POST",
    headers: {
      Authorization: "Bearer " + token,
      "Content-Type": "application/json",
    },
    body: JSON.stringify({ action: "window-closed", handle }),
    keepalive: true,
  }).catch(() => {});
});
setInterval(() => refresh().catch(() => {}), 5000);
// Quality and network choices are kept by the bridge: the page origin changes with every launch.
$("quality").onchange = () => attempt(async () => {
  await api("prefs", { quality: $("quality").value });
  $("settingsQuality").value = $("quality").value;
  updateOptionSummary();
})();
$("network").onchange = () => attempt(async () => {
  await api("prefs", { network: $("network").value });
  $("settingsNetwork").value = $("network").value;
  updateOptionSummary();
})();
attempt(async () => {
  showPage("connect");
  const catalog = await loadQualityCatalog();
  const prefs = await api("prefs");
  $("quality").value = prefs.quality || catalog.default;
  $("sessionQuality").value = $("quality").value;
  $("network").value = prefs.network || "auto";
  $("settingsQuality").value = $("quality").value;
  $("settingsNetwork").value = $("network").value;
  recentConnections = prefs.recent || [];
  renderRecent();
  updateOptionSummary();
})();
attempt(() => refresh(true))();
