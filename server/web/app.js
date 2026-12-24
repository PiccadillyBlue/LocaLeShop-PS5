/* LocaLeShop-PS5 — eShop Web UI + DualSense / PS5 WebKit Compatible Navigation */

var state = {
  items: [],
  filtered: [],
  category: "ALL",
  search: "",
  sort: "title",
  selectedIndex: -1,
  activePkg: null,
  config: null,
  tvMode: false,
  lastDaemonErrorShown: "",
};

function $(id) {
  return document.getElementById(id);
}

function showToast(message, type, durationMs) {
  type = type || "info";
  durationMs = durationMs || 4200;
  var container = $("toastContainer");
  var el = document.createElement("div");
  el.className = "toast " + type;
  el.textContent = message;
  container.appendChild(el);
  setTimeout(function () {
    if (el.parentNode) el.parentNode.removeChild(el);
  }, durationMs);
}

function api(path, options) {
  return fetch(path, options || {}).then(function (res) {
    return res
      .json()
      .catch(function () {
        return { ok: false, error: res.statusText };
      })
      .then(function (data) {
        if (!res.ok || data.ok === false) {
          throw new Error(data.error || "HTTP " + res.status);
        }
        return data;
      });
  });
}

function escapeHtml(str) {
  return String(str || "")
    .replace(/&/g, "&amp;")
    .replace(/</g, "&lt;")
    .replace(/>/g, "&gt;")
    .replace(/"/g, "&quot;");
}

function detectInitialTvMode() {
  var isPs5 = /PlayStation\s*5/i.test(navigator.userAgent || "");
  var hasTvParam = /[?&]tv=1(&|$)/.test(window.location.search || "");
  setTvMode(isPs5 || hasTvParam);
}

function setTvMode(enabled) {
  state.tvMode = !!enabled;
  if (state.tvMode) {
    document.body.classList.add("tv-mode");
    $("tvModeBtn").textContent = "Desktop Mode";
  } else {
    document.body.classList.remove("tv-mode");
    $("tvModeBtn").textContent = "TV Mode";
  }
}

function loadCatalog() {
  return api("/api/catalog")
    .then(function (data) {
      state.items = data.items || [];
      $("serverUrlLabel").textContent = "Server: " + data.server_url;
      applyFilters();
      if (state.tvMode && state.filtered.length > 0 && state.selectedIndex < 0) {
        focusCard(0);
      }
    })
    .catch(function (err) {
      showToast("Failed to load catalog: " + err.message, "err");
    });
}

function loadConfig() {
  return api("/api/config")
    .then(function (data) {
      state.config = data.config;
    })
    .catch(function (err) {
      console.error(err);
    });
}

function refreshPs5Status() {
  var pill = $("ps5StatusPill");
  var label = $("ps5StatusText");
  return api("/api/ps5/status")
    .then(function (data) {
      if (data.online) {
        pill.className = "status-pill online";
        var task = data.task_status || {};
        if (task.state === "installing") {
          label.textContent = "PS5: Queuing...";
        } else {
          label.textContent = "PS5 Online (" + data.backend + ")";
        }
        if (task.state === "error" && task.last_rc_hex && task.last_rc_hex !== "0x00000000") {
          var key = task.last_rc_hex + ":" + (task.last_title || "");
          if (state.lastDaemonErrorShown !== key) {
            state.lastDaemonErrorShown = key;
            var hint =
              task.last_rc_hex === "0x80431068"
                ? " (HTTP timeout — check firewall on port 8095)"
                : "";
            showToast(
              "PS5 reported install error " + task.last_rc_hex + hint,
              "err",
              7000
            );
          }
        }
      } else if (!data.configured) {
        pill.className = "status-pill offline";
        label.textContent = "PS5: Not Configured";
      } else {
        var ipStr = state.config && state.config.ps5_ip ? state.config.ps5_ip : "";
        pill.className = "status-pill offline";
        label.textContent = "PS5 Offline" + (ipStr ? " (" + ipStr + ")" : "");
      }
    })
    .catch(function () {
      pill.className = "status-pill offline";
      label.textContent = "PS5: Status Error";
    });
}

function pollTransfers() {
  return api("/api/transfers")
    .then(function (data) {
      var nowSec = Date.now() / 1000;
      var list = (data.transfers || []).filter(function (t) {
        return !t.done || nowSec - t.updated_at < 8;
      });
      var bar = $("transfersBar");
      var container = $("transfersList");
      if (list.length === 0) {
        bar.classList.add("hidden");
        return;
      }
      bar.classList.remove("hidden");
      container.innerHTML = list
        .map(function (t) {
          var speedStr = t.done ? "Complete" : t.speed_mbps + " MB/s";
          return (
            '<div class="transfer-item">' +
            '<div class="transfer-meta">' +
            "<span><strong>" +
            escapeHtml(t.title) +
            '</strong> <span class="muted">(' +
            escapeHtml(t.client_ip) +
            ")</span></span>" +
            '<span class="mono">' +
            speedStr +
            " &bull; " +
            t.progress_pct +
            "% (" +
            escapeHtml(t.bytes_sent_human) +
            ")</span>" +
            "</div>" +
            '<div class="progress-track">' +
            '<div class="progress-fill" style="width:' +
            t.progress_pct +
            '%"></div>' +
            "</div>" +
            "</div>"
          );
        })
        .join("");
    })
    .catch(function () {
      // ignore transient poll errors
    });
}

function applyFilters() {
  var q = state.search.trim().toLowerCase();
  var list = state.items.filter(function (item) {
    if (state.category !== "ALL" && item.category !== state.category) {
      return false;
    }
    if (!q) return true;
    return (
      item.title.toLowerCase().indexOf(q) !== -1 ||
      (item.title_id || "").toLowerCase().indexOf(q) !== -1 ||
      (item.content_id || "").toLowerCase().indexOf(q) !== -1 ||
      item.filename.toLowerCase().indexOf(q) !== -1
    );
  });

  if (state.sort === "title") {
    list.sort(function (a, b) {
      return a.title.localeCompare(b.title);
    });
  } else if (state.sort === "size_desc") {
    list.sort(function (a, b) {
      return b.size_bytes - a.size_bytes;
    });
  } else if (state.sort === "size_asc") {
    list.sort(function (a, b) {
      return a.size_bytes - b.size_bytes;
    });
  } else if (state.sort === "newest") {
    list.sort(function (a, b) {
      return b.mtime - a.mtime;
    });
  }

  state.filtered = list;
  renderGrid();
}

function renderGrid() {
  var grid = $("pkgGrid");
  var empty = $("emptyState");
  $("catalogCount").textContent =
    state.filtered.length + " of " + state.items.length + " packages";

  if (state.filtered.length === 0) {
    grid.innerHTML = "";
    empty.classList.remove("hidden");
    return;
  }
  empty.classList.add("hidden");

  grid.innerHTML = state.filtered
    .map(function (item, idx) {
      var art = item.has_icon
        ? '<img src="' +
          item.icon_url +
          '" alt="' +
          escapeHtml(item.title) +
          '" loading="lazy" />'
        : '<div class="pkg-art-fallback">' +
          '<div class="tid">' +
          escapeHtml(item.title_id || "PKG") +
          "</div>" +
          '<div class="muted">' +
          escapeHtml(item.category) +
          "</div>" +
          "</div>";
      var platClass = item.platform === "PS5" ? "pill pill-ps5" : "pill";
      return (
        '<article class="pkg-card" role="listitem" tabindex="0" data-index="' +
        idx +
        '">' +
        '<div class="pkg-art">' +
        art +
        '<div class="pkg-badges">' +
        '<span class="' +
        platClass +
        '">' +
        escapeHtml(item.platform) +
        "</span>" +
        '<span class="pill">' +
        escapeHtml(item.category) +
        "</span>" +
        "</div>" +
        "</div>" +
        '<div class="pkg-info">' +
        '<div class="pkg-title">' +
        escapeHtml(item.title) +
        "</div>" +
        '<div class="pkg-sub">' +
        '<span class="mono">' +
        escapeHtml(item.title_id || "\u2014") +
        "</span>" +
        "<span>" +
        escapeHtml(item.size_human) +
        "</span>" +
        "</div>" +
        "</div>" +
        "</article>"
      );
    })
    .join("");

  var cards = grid.querySelectorAll(".pkg-card");
  for (var i = 0; i < cards.length; i++) {
    (function (card) {
      card.addEventListener("click", function () {
        var idx = Number(card.getAttribute("data-index"));
        state.selectedIndex = idx;
        openDetail(state.filtered[idx]);
      });
    })(cards[i]);
  }
}

function openDetail(item) {
  if (!item) return;
  state.activePkg = item;

  var banner = $("detailBanner");
  banner.style.backgroundImage = item.has_banner
    ? 'url("' + item.banner_url + '")'
    : "none";

  var icon = $("detailIcon");
  if (item.has_icon) {
    icon.src = item.icon_url;
    icon.classList.remove("hidden");
  } else {
    icon.removeAttribute("src");
    icon.classList.add("hidden");
  }

  $("detailTitle").textContent = item.title;
  $("detailSubtitle").textContent = item.content_id || item.filename;

  var badges = [item.platform, item.category, item.region].filter(Boolean);
  $("detailBadges").innerHTML = badges
    .map(function (b, i) {
      var cls = i === 0 && b === "PS5" ? "pill pill-ps5" : "pill";
      return '<span class="' + cls + '">' + escapeHtml(b) + "</span>";
    })
    .join("");

  var meta = [
    ["Title ID", item.title_id || "\u2014"],
    ["Version", item.version || "\u2014"],
    ["Min Firmware", item.system_version || "\u2014"],
    ["Size", item.size_human],
    ["Filename", item.filename],
  ];
  $("detailMetaGrid").innerHTML = meta
    .map(function (pair) {
      return (
        '<div class="meta-box">' +
        '<div class="k">' +
        escapeHtml(pair[0]) +
        "</div>" +
        '<div class="v">' +
        escapeHtml(pair[1]) +
        "</div>" +
        "</div>"
      );
    })
    .join("");

  $("detailStreamUrl").value = item.stream_url || "";
  $("directDownloadBtn").href = item.download_path;
  $("detailModal").classList.remove("hidden");
  $("installBtn").focus();
}

function closeModal(id) {
  $(id).classList.add("hidden");
  if (id === "detailModal") {
    state.activePkg = null;
    if (state.selectedIndex >= 0) {
      focusCard(state.selectedIndex);
    }
  }
}

function openSettings() {
  var cfg = state.config || {};
  $("cfgPs5Ip").value = cfg.ps5_ip || "";
  $("cfgBackend").value = cfg.backend || "localeshop-daemon";
  $("cfgDaemonPort").value =
    cfg.daemon_port !== undefined ? cfg.daemon_port : 12810;
  $("cfgDpiPort").value = cfg.dpi_port !== undefined ? cfg.dpi_port : 12800;
  $("cfgElfPort").value = cfg.elfldr_port !== undefined ? cfg.elfldr_port : 9021;
  $("cfgHostIp").value = cfg.host_ip_override || "";
  $("cfgDirs").value = (cfg.directories || []).join("\n");
  $("settingsModal").classList.remove("hidden");
}

function triggerInstall() {
  if (!state.activePkg) return;
  var pkg = state.activePkg;
  var btn = $("installBtn");
  btn.disabled = true;
  btn.textContent = "Queueing on PS5...";
  api("/api/ps5/install", {
    method: "POST",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify({ pkg_id: pkg.id }),
  })
    .then(function () {
      showToast(
        "Queued in PS5 Downloads: " + pkg.title + " (safe to multitask!)",
        "ok",
        5500
      );
      pollTransfers();
      setTimeout(refreshPs5Status, 1200);
    })
    .catch(function (err) {
      showToast("PS5 install failed: " + err.message, "err", 6500);
    })
    .then(function () {
      btn.disabled = false;
      btn.textContent = "Queue Background Install on PS5";
    });
}

function pushPayload() {
  var btn = $("pushPayloadBtn");
  btn.disabled = true;
  api("/api/ps5/push-payload", {
    method: "POST",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify({}),
  })
    .then(function (res) {
      showToast(
        "Sent " + res.result.elf + " (" + res.result.bytes_sent + " B) to " + res.result.target,
        "ok"
      );
      setTimeout(refreshPs5Status, 1500);
    })
    .catch(function (err) {
      showToast(err.message, "err", 6000);
    })
    .then(function () {
      btn.disabled = false;
    });
}

function openOnPs5() {
  var btn = $("openOnPs5Btn");
  btn.disabled = true;
  api("/api/ps5/open-ui", {
    method: "POST",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify({}),
  })
    .then(function (res) {
      showToast("Opening LocaLeShop on PS5 TV (" + res.ui_url + ")", "ok", 5000);
    })
    .catch(function (err) {
      showToast("Failed to open on PS5: " + err.message, "err", 6000);
    })
    .then(function () {
      btn.disabled = false;
    });
}

// ---- Keyboard & DualSense Gamepad Navigation ----
function focusCard(index) {
  var cards = document.querySelectorAll(".pkg-card");
  if (!cards.length) return;
  var clamped = Math.max(0, Math.min(index, cards.length - 1));
  state.selectedIndex = clamped;
  for (var i = 0; i < cards.length; i++) {
    cards[i].classList.toggle("focused", i === clamped);
  }
  cards[clamped].focus();
  if (cards[clamped].scrollIntoView) {
    cards[clamped].scrollIntoView({ behavior: "smooth", block: "nearest" });
  }
}

function getGridColumns() {
  var grid = $("pkgGrid");
  if (!grid || !grid.firstElementChild) return 1;
  var cardW = grid.firstElementChild.getBoundingClientRect().width;
  return Math.max(
    1,
    Math.floor(grid.getBoundingClientRect().width / (cardW + 16))
  );
}

function handleNavDirection(dx, dy) {
  if (
    !$("detailModal").classList.contains("hidden") ||
    !$("settingsModal").classList.contains("hidden")
  ) {
    return;
  }
  var cols = getGridColumns();
  var base = state.selectedIndex < 0 ? 0 : state.selectedIndex;
  focusCard(base + dx + dy * cols);
}

function cycleCategoryTab(delta) {
  var tabs = document.querySelectorAll("#categoryTabs .tab");
  if (!tabs.length) return;
  var cur = 0;
  for (var i = 0; i < tabs.length; i++) {
    if (tabs[i].classList.contains("active")) {
      cur = i;
      break;
    }
  }
  var next = (cur + delta + tabs.length) % tabs.length;
  tabs[next].click();
  if (state.filtered.length > 0) {
    focusCard(0);
  }
}

document.addEventListener("keydown", function (e) {
  var active = document.activeElement;
  if (
    active &&
    (active.tagName === "INPUT" ||
      active.tagName === "TEXTAREA" ||
      active.tagName === "SELECT")
  ) {
    if (e.key === "Escape") active.blur();
    return;
  }
  if (e.key === "Escape" || e.key === "Backspace") {
    closeModal("detailModal");
    closeModal("settingsModal");
  } else if (e.key === "ArrowRight") {
    e.preventDefault();
    handleNavDirection(1, 0);
  } else if (e.key === "ArrowLeft") {
    e.preventDefault();
    handleNavDirection(-1, 0);
  } else if (e.key === "ArrowDown") {
    e.preventDefault();
    handleNavDirection(0, 1);
  } else if (e.key === "ArrowUp") {
    e.preventDefault();
    handleNavDirection(0, -1);
  } else if (e.key === "Enter") {
    if (!$("detailModal").classList.contains("hidden")) {
      if (document.activeElement !== $("installBtn")) {
        triggerInstall();
      }
    } else if (state.selectedIndex >= 0 && state.filtered[state.selectedIndex]) {
      openDetail(state.filtered[state.selectedIndex]);
    }
  }
});

// DualSense / Standard Gamepad polling loop
var lastPadAction = 0;
function isPressed(pad, idx) {
  return pad.buttons && pad.buttons[idx] && pad.buttons[idx].pressed;
}

function pollGamepad() {
  var pads = navigator.getGamepads ? navigator.getGamepads() : [];
  var pad = pads && pads[0];
  var now = performance.now();
  if (pad && now - lastPadAction > 180) {
    var axX = pad.axes && pad.axes[0] ? pad.axes[0] : 0;
    var axY = pad.axes && pad.axes[1] ? pad.axes[1] : 0;
    if (isPressed(pad, 15) || axX > 0.65) {
      handleNavDirection(1, 0);
      lastPadAction = now;
    } else if (isPressed(pad, 14) || axX < -0.65) {
      handleNavDirection(-1, 0);
      lastPadAction = now;
    } else if (isPressed(pad, 13) || axY > 0.65) {
      handleNavDirection(0, 1);
      lastPadAction = now;
    } else if (isPressed(pad, 12) || axY < -0.65) {
      handleNavDirection(0, -1);
      lastPadAction = now;
    } else if (isPressed(pad, 4)) {
      // L1: previous category tab
      cycleCategoryTab(-1);
      lastPadAction = now + 120;
    } else if (isPressed(pad, 5)) {
      // R1: next category tab
      cycleCategoryTab(1);
      lastPadAction = now + 120;
    } else if (isPressed(pad, 3)) {
      // Triangle: rescan library
      $("rescanBtn").click();
      lastPadAction = now + 350;
    } else if (isPressed(pad, 0)) {
      // Cross (X)
      if (!$("detailModal").classList.contains("hidden")) {
        triggerInstall();
      } else if (state.filtered.length) {
        var idx = Math.max(0, state.selectedIndex);
        openDetail(state.filtered[idx]);
      }
      lastPadAction = now + 220;
    } else if (isPressed(pad, 1)) {
      // Circle (O)
      closeModal("detailModal");
      closeModal("settingsModal");
      lastPadAction = now + 180;
    }
  }
  requestAnimationFrame(pollGamepad);
}

// ---- Wire up events ----
$("categoryTabs").addEventListener("click", function (e) {
  var btn = e.target.closest ? e.target.closest(".tab") : e.target;
  if (!btn || !btn.classList.contains("tab")) return;
  var allTabs = document.querySelectorAll(".tab");
  for (var i = 0; i < allTabs.length; i++) {
    allTabs[i].classList.remove("active");
  }
  btn.classList.add("active");
  state.category = btn.getAttribute("data-cat");
  state.selectedIndex = -1;
  applyFilters();
});

$("searchInput").addEventListener("input", function (e) {
  state.search = e.target.value;
  applyFilters();
});

$("sortSelect").addEventListener("change", function (e) {
  state.sort = e.target.value;
  applyFilters();
});

$("rescanBtn").addEventListener("click", function () {
  api("/api/rescan", { method: "POST" })
    .then(function (res) {
      return loadCatalog().then(function () {
        showToast("Rescanned library: " + res.count + " packages found", "ok");
      });
    })
    .catch(function (err) {
      showToast("Rescan failed: " + err.message, "err");
    });
});

$("ps5StatusPill").addEventListener("click", refreshPs5Status);
$("openOnPs5Btn").addEventListener("click", openOnPs5);
$("pushPayloadBtn").addEventListener("click", pushPayload);
$("tvModeBtn").addEventListener("click", function () {
  setTvMode(!state.tvMode);
});
$("settingsBtn").addEventListener("click", openSettings);
$("emptySettingsBtn").addEventListener("click", openSettings);
$("installBtn").addEventListener("click", triggerInstall);

$("copyUrlBtn").addEventListener("click", function () {
  var val = $("detailStreamUrl").value;
  if (!val) return;
  if (navigator.clipboard && navigator.clipboard.writeText) {
    navigator.clipboard.writeText(val).then(
      function () {
        showToast("Stream URL copied to clipboard", "ok");
      },
      function () {
        $("detailStreamUrl").select();
        document.execCommand("copy");
        showToast("Stream URL copied", "ok");
      }
    );
  } else {
    $("detailStreamUrl").select();
    document.execCommand("copy");
    showToast("Stream URL copied", "ok");
  }
});

var closeNodes = document.querySelectorAll("[data-close]");
for (var c = 0; c < closeNodes.length; c++) {
  (function (el) {
    el.addEventListener("click", function () {
      closeModal(el.getAttribute("data-close"));
    });
  })(closeNodes[c]);
}

$("settingsForm").addEventListener("submit", function (e) {
  e.preventDefault();
  var dirs = $("cfgDirs")
    .value.split(/\r?\n/)
    .map(function (s) {
      return s.trim();
    })
    .filter(Boolean);
  api("/api/config", {
    method: "POST",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify({
      ps5_ip: $("cfgPs5Ip").value.trim(),
      backend: $("cfgBackend").value,
      daemon_port: Number($("cfgDaemonPort").value || 12810),
      dpi_port: Number($("cfgDpiPort").value || 12800),
      elfldr_port: Number($("cfgElfPort").value || 9021),
      host_ip_override: $("cfgHostIp").value.trim(),
      directories: dirs,
    }),
  })
    .then(function (res) {
      state.config = res.config;
      closeModal("settingsModal");
      return loadCatalog().then(refreshPs5Status);
    })
    .then(function () {
      showToast("Settings saved & library rescanned", "ok");
    })
    .catch(function (err) {
      showToast("Failed to save settings: " + err.message, "err");
    });
});

// ---- Boot ----
detectInitialTvMode();
loadConfig()
  .then(loadCatalog)
  .then(refreshPs5Status);
setInterval(pollTransfers, 1000);
setInterval(refreshPs5Status, 10000);
requestAnimationFrame(pollGamepad);
