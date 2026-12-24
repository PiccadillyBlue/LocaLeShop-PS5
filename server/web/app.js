/* LocaLeShop-PS5 — Unified eShop Web UI (Standalone PS5 SMB/USB + Optional LAN Server) */

var state = {
  mode: "server", // "ps5-standalone" or "server"
  version: "",
  installedKnown: false,
  items: [],
  filtered: [],
  category: "ALL",
  search: "",
  sort: "title",
  selectedIndex: -1,
  activePkg: null,
  config: null,
  draftSmbShares: [],
  editingSmbIndex: -1,
  draftRemoteServers: [],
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

function setMode(mode) {
  state.mode = mode === "ps5-standalone" ? "ps5-standalone" : "server";
  if (state.mode === "ps5-standalone") {
    document.body.classList.add("standalone-mode");
    $("emptyStateText").innerHTML =
      "Add an <strong>SMB share</strong>, plug in a USB drive (<code>/mnt/usb0</code>), or scan your LAN for an optional LocaLeShop server in <strong>Settings</strong>.";
  } else {
    document.body.classList.remove("standalone-mode");
    $("emptyStateText").innerHTML =
      "Add your PlayStation <code>.pkg</code> folder in <strong>Settings</strong> and click <strong>Rescan</strong>.";
  }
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

function updateVersionBadge(ver) {
  if (!ver) return;
  state.version = ver;
  var badge = $("appVersionBadge");
  if (badge) {
    badge.textContent = ver.charAt(0) === "v" ? ver : "v" + ver;
  }
}

function loadCatalog() {
  return api("/api/catalog")
    .then(function (data) {
      if (data.mode) setMode(data.mode);
      if (data.version) updateVersionBadge(data.version);
      state.installedKnown = !!data.installed_known;
      state.items = data.items || [];
      if (state.mode === "ps5-standalone") {
        var lanIp =
          state.config && state.config.detected_lan_ip
            ? state.config.detected_lan_ip
            : "";
        var port =
          state.config && state.config.listen_port
            ? state.config.listen_port
            : 12810;
        $("serverUrlLabel").textContent = lanIp
          ? "Standalone PS5 • Manage from phone/PC: http://" + lanIp + ":" + port
          : "Standalone PS5 • " + (data.server_url || "http://127.0.0.1:12810");
      } else {
        $("serverUrlLabel").textContent = "Server: " + data.server_url;
      }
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
      state.config = data.config || {};
      if (state.config.mode) {
        setMode(state.config.mode);
      }
      if (state.config.version) {
        updateVersionBadge(state.config.version);
      }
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
      if (data.mode) setMode(data.mode);
      if (data.online) {
        pill.className = "status-pill online";
        var task = data.task_status || {};
        if (task.state === "installing") {
          label.textContent = "PS5: Queuing...";
        } else if (state.mode === "ps5-standalone") {
          label.textContent = "PS5 Standalone (SMB + Local)";
        } else {
          label.textContent = "PS5 Online (" + data.backend + ")";
        }
        if (
          task.state === "error" &&
          task.last_rc_hex &&
          task.last_rc_hex !== "0x00000000"
        ) {
          var key = task.last_rc_hex + ":" + (task.last_title || "");
          if (state.lastDaemonErrorShown !== key) {
            state.lastDaemonErrorShown = key;
            var hint =
              task.last_rc_hex === "0x80431068"
                ? " (HTTP timeout — check firewall or network reachability)"
                : task.last_rc_hex === "0x80B2116F"
                ? " (PKG rejected by PS5 — make sure kstuff is loaded and unpaused)"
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
    if (state.category === "NOT_INSTALLED") {
      if (item.installed === true) return false;
    } else if (state.category !== "ALL" && item.category !== state.category) {
      return false;
    }
    if (!q) return true;
    return (
      item.title.toLowerCase().indexOf(q) !== -1 ||
      (item.title_id || "").toLowerCase().indexOf(q) !== -1 ||
      (item.content_id || "").toLowerCase().indexOf(q) !== -1 ||
      (item.source_label || "").toLowerCase().indexOf(q) !== -1 ||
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
  var countNote = state.filtered.length + " of " + state.items.length + " packages";
  if (state.category === "NOT_INSTALLED" && !state.installedKnown && state.items.length > 0) {
    countNote += " (connect PS5 daemon to detect installed titles)";
  }
  $("catalogCount").textContent = countNote;

  if (state.filtered.length === 0) {
    grid.innerHTML = "";
    if (state.category === "NOT_INSTALLED" && state.items.length > 0) {
      $("emptyStateText").innerHTML =
        "All titles in your library are already installed on this PS5.";
    } else {
      setMode(state.mode);
    }
    empty.classList.remove("hidden");
    return;
  }
  empty.classList.add("hidden");

  grid.innerHTML = state.filtered
    .map(function (item, idx) {
      var art = item.has_icon
        ? '<img src="' +
          escapeHtml(item.icon_url) +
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
      var installedTag =
        item.installed === true
          ? '<div class="pkg-installed-tag"><span class="pill pill-installed">Installed</span></div>'
          : "";
      var sourceRow = item.source_label
        ? '<div class="pkg-source-row">' + escapeHtml(item.source_label) + "</div>"
        : "";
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
        installedTag +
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
        sourceRow +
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
  var badgeHtml = badges
    .map(function (b, i) {
      var cls = i === 0 && b === "PS5" ? "pill pill-ps5" : "pill";
      return '<span class="' + cls + '">' + escapeHtml(b) + "</span>";
    })
    .join("");
  if (item.installed === true) {
    badgeHtml += '<span class="pill pill-installed">Installed on PS5</span>';
  }
  if (item.source_label) {
    var scls =
      item.source_kind === "smb"
        ? "pill pill-smb"
        : item.source_kind === "server"
        ? "pill pill-server"
        : "pill pill-local";
    badgeHtml +=
      '<span class="' + scls + '">' + escapeHtml(item.source_label) + "</span>";
  }
  $("detailBadges").innerHTML = badgeHtml;

  var meta = [
    ["Title ID", item.title_id || "\u2014"],
    ["Version", item.version || "\u2014"],
    ["Min Firmware", item.system_version || "\u2014"],
    ["Size", item.size_human],
    ["Filename", item.filename],
  ];
  if (item.installed === true) {
    badgeHtml += '<span class="pill pill-installed">Installed on PS5</span>';
  }
  if (item.source_label) {
    meta.push(["Source", item.source_label]);
  }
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

// ---- Standalone SMB & Remote Server Settings UI ----
function clearSmbEditor() {
  state.editingSmbIndex = -1;
  $("newSmbHost").value = "";
  $("newSmbShare").value = "";
  $("newSmbPath").value = "";
  $("newSmbName").value = "";
  $("newSmbUser").value = "";
  $("newSmbPass").value = "";
  $("newSmbDomain").value = "";
  $("smbEditorTitle").textContent = "Add SMB Share";
  $("addSmbBtn").textContent = "Add SMB Share";
  $("cancelEditSmbBtn").classList.add("hidden");
  $("smbEditorBox").classList.remove("editing");
}

function loadSmbIntoEditor(sh, editIndex, isDuplicate) {
  state.editingSmbIndex = isDuplicate ? -1 : editIndex;
  $("newSmbHost").value = sh.host || "";
  $("newSmbShare").value = sh.share || "";
  $("newSmbPath").value = isDuplicate ? "" : sh.path || "";
  $("newSmbName").value = isDuplicate ? "" : sh.name || "";
  $("newSmbUser").value = sh.user || "";
  $("newSmbPass").value = sh.password || "";
  $("newSmbDomain").value = sh.domain || "";

  if (isDuplicate) {
    $("smbEditorTitle").textContent =
      "Duplicate Share from " + (sh.host || "Server") + " (enter subfolder & click Add)";
    $("addSmbBtn").textContent = "Add Duplicated Share";
    $("cancelEditSmbBtn").classList.remove("hidden");
    $("smbEditorBox").classList.add("editing");
    $("newSmbPath").focus();
  } else {
    $("smbEditorTitle").textContent =
      "Editing Share: " + (sh.name || sh.host + "/" + sh.share);
    $("addSmbBtn").textContent = "Update Share";
    $("cancelEditSmbBtn").classList.remove("hidden");
    $("smbEditorBox").classList.add("editing");
    $("newSmbHost").focus();
  }

  if ($("smbEditorBox").scrollIntoView) {
    $("smbEditorBox").scrollIntoView({ behavior: "smooth", block: "nearest" });
  }
  renderSmbShareList();
}

function renderSmbShareList() {
  var list = $("smbShareList");
  if (!state.draftSmbShares.length) {
    list.innerHTML =
      '<div class="muted" style="font-size:0.82rem;">No SMB shares added yet. Add your PC or NAS share below.</div>';
    return;
  }
  list.innerHTML = state.draftSmbShares
    .map(function (sh, idx) {
      var uri =
        "smb://" +
        sh.host +
        "/" +
        sh.share +
        (sh.path ? "/" + sh.path : "");
      var auth = sh.user ? "User: " + sh.user : "Guest / Anonymous";
      var statusBadge = "";
      if (sh.last_error) {
        statusBadge = '<span class="pill pill-err">Error</span>';
      } else if (sh.last_pkg_count > 0) {
        statusBadge =
          '<span class="pill pill-server">' + sh.last_pkg_count + " PKGs</span>";
      }
      var errLine = sh.last_error
        ? '<div class="source-item-err">' + escapeHtml(sh.last_error) + "</div>"
        : "";
      var rowCls =
        state.editingSmbIndex === idx ? "source-item editing" : "source-item";
      return (
        '<div class="' +
        rowCls +
        '">' +
        '<div class="source-item-info">' +
        '<div class="source-item-title">' +
        '<input type="checkbox" data-smb-toggle="' +
        idx +
        '" ' +
        (sh.enabled !== false ? "checked" : "") +
        " />" +
        "<span>" +
        escapeHtml(sh.name || sh.host + "/" + sh.share) +
        "</span>" +
        statusBadge +
        "</div>" +
        '<div class="source-item-sub mono">' +
        escapeHtml(uri) +
        " &bull; " +
        escapeHtml(auth) +
        "</div>" +
        errLine +
        "</div>" +
        '<div class="source-item-actions">' +
        '<button type="button" class="btn btn-secondary btn-sm" data-smb-test="' +
        idx +
        '">Test</button>' +
        '<button type="button" class="btn btn-secondary btn-sm" data-smb-edit="' +
        idx +
        '">Edit</button>' +
        '<button type="button" class="btn btn-secondary btn-sm" data-smb-dup="' +
        idx +
        '">Duplicate</button>' +
        '<button type="button" class="btn btn-danger btn-sm" data-smb-del="' +
        idx +
        '">Remove</button>' +
        "</div>" +
        "</div>"
      );
    })
    .join("");

  var toggles = list.querySelectorAll("[data-smb-toggle]");
  for (var i = 0; i < toggles.length; i++) {
    toggles[i].addEventListener("change", function (e) {
      var idx = Number(e.target.getAttribute("data-smb-toggle"));
      state.draftSmbShares[idx].enabled = !!e.target.checked;
    });
  }
  var tests = list.querySelectorAll("[data-smb-test]");
  for (var j = 0; j < tests.length; j++) {
    tests[j].addEventListener("click", function (e) {
      var idx = Number(e.target.getAttribute("data-smb-test"));
      testSmbShareObj(state.draftSmbShares[idx], e.target);
    });
  }
  var edits = list.querySelectorAll("[data-smb-edit]");
  for (var m = 0; m < edits.length; m++) {
    edits[m].addEventListener("click", function (e) {
      var idx = Number(e.target.getAttribute("data-smb-edit"));
      loadSmbIntoEditor(state.draftSmbShares[idx], idx, false);
    });
  }
  var dups = list.querySelectorAll("[data-smb-dup]");
  for (var d = 0; d < dups.length; d++) {
    dups[d].addEventListener("click", function (e) {
      var idx = Number(e.target.getAttribute("data-smb-dup"));
      loadSmbIntoEditor(state.draftSmbShares[idx], idx, true);
    });
  }
  var dels = list.querySelectorAll("[data-smb-del]");
  for (var k = 0; k < dels.length; k++) {
    dels[k].addEventListener("click", function (e) {
      var idx = Number(e.target.getAttribute("data-smb-del"));
      state.draftSmbShares.splice(idx, 1);
      if (state.editingSmbIndex === idx) {
        clearSmbEditor();
      } else if (state.editingSmbIndex > idx) {
        state.editingSmbIndex--;
      }
      renderSmbShareList();
    });
  }
}

function renderRemoteServerList() {
  var list = $("remoteServerList");
  if (!state.draftRemoteServers.length) {
    list.innerHTML =
      '<div class="muted" style="font-size:0.82rem;">No optional LAN servers configured. Click "Scan LAN Now" if you run LocaLeShop server.py on a PC/NAS.</div>';
    return;
  }
  list.innerHTML = state.draftRemoteServers
    .map(function (srv, idx) {
      var badge = srv.online
        ? '<span class="pill pill-server">Online' +
          (srv.pkg_count ? " (" + srv.pkg_count + " PKGs)" : "") +
          "</span>"
        : '<span class="pill">Saved</span>';
      return (
        '<div class="source-item">' +
        '<div class="source-item-info">' +
        '<div class="source-item-title">' +
        '<input type="checkbox" data-rem-toggle="' +
        idx +
        '" ' +
        (srv.enabled !== false ? "checked" : "") +
        " />" +
        "<span>" +
        escapeHtml(srv.name || srv.url) +
        "</span>" +
        badge +
        "</div>" +
        '<div class="source-item-sub mono">' +
        escapeHtml(srv.url) +
        "</div>" +
        "</div>" +
        '<div class="source-item-actions">' +
        '<a class="btn btn-secondary btn-sm" href="' +
        escapeHtml(srv.url) +
        '" target="_blank">Open</a>' +
        '<button type="button" class="btn btn-danger btn-sm" data-rem-del="' +
        idx +
        '">Remove</button>' +
        "</div>" +
        "</div>"
      );
    })
    .join("");

  var toggles = list.querySelectorAll("[data-rem-toggle]");
  for (var i = 0; i < toggles.length; i++) {
    toggles[i].addEventListener("change", function (e) {
      var idx = Number(e.target.getAttribute("data-rem-toggle"));
      state.draftRemoteServers[idx].enabled = !!e.target.checked;
    });
  }
  var dels = list.querySelectorAll("[data-rem-del]");
  for (var j = 0; j < dels.length; j++) {
    dels[j].addEventListener("click", function (e) {
      var idx = Number(e.target.getAttribute("data-rem-del"));
      state.draftRemoteServers.splice(idx, 1);
      renderRemoteServerList();
    });
  }
}

function readNewSmbForm() {
  var host = $("newSmbHost").value.trim().replace(/\\/g, "/");
  var share = $("newSmbShare").value.trim().replace(/\\/g, "/").replace(/^\/+|\/+$/g, "");
  var path = $("newSmbPath").value.trim().replace(/\\/g, "/").replace(/^\/+|\/+$/g, "");
  var name = $("newSmbName").value.trim();
  var user = $("newSmbUser").value.trim();
  var password = $("newSmbPass").value;
  var domain = $("newSmbDomain").value.trim();

  // Convenience: allow pasting "smb://192.168.1.10/Drive_W/ps5" or "//192.168.1.10/Drive_W/ps5" into Host box
  if (/^(smb2?:\/\/|\/\/)/i.test(host)) {
    var stripped = host.replace(/^(smb2?:\/\/|\/\/)/i, "");
    var parts = stripped.split("/");
    host = parts[0] || "";
    if (!share && parts[1]) share = parts[1];
    if (parts.length > 2) {
      var extra = parts.slice(2).join("/");
      path = path ? extra + "/" + path : extra;
    }
  }

  // Auto-split "Drive_W/ps5/PKGs" entered into Share Name into share="Drive_W", path="ps5/PKGs"
  if (share.indexOf("/") !== -1) {
    var sp = share.split("/");
    share = sp[0];
    var sub = sp.slice(1).join("/");
    path = path ? sub + "/" + path : sub;
  }

  var existing =
    state.editingSmbIndex >= 0 && state.draftSmbShares[state.editingSmbIndex]
      ? state.draftSmbShares[state.editingSmbIndex]
      : null;

  return {
    id: existing ? existing.id || "" : "",
    name: name || (host && share ? (path ? host + "/" + share + "/" + path : host + "/" + share) : ""),
    host: host,
    share: share,
    path: path,
    user: user,
    password: password,
    domain: domain,
    enabled: existing ? existing.enabled !== false : true,
    last_pkg_count: existing ? existing.last_pkg_count || 0 : 0,
    last_error: "",
  };
}

function testSmbShareObj(sh, btn) {
  if (!sh.host || !sh.share) {
    showToast("Enter both SMB Server IP and Share Name first", "err");
    return;
  }
  var orig = btn ? btn.textContent : "";
  if (btn) {
    btn.disabled = true;
    btn.textContent = "Testing...";
  }
  api("/api/smb/test", {
    method: "POST",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify(sh),
  })
    .then(function (res) {
      showToast(res.message || "SMB share connected!", "ok", 4500);
    })
    .catch(function (err) {
      showToast("SMB test failed: " + err.message, "err", 6500);
    })
    .then(function () {
      if (btn) {
        btn.disabled = false;
        btn.textContent = orig;
      }
    });
}

function openSettings() {
  var cfg = state.config || {};
  if (state.mode === "ps5-standalone") {
    $("settingsTitle").textContent = "PS5 Standalone Settings";
    $("serverSettingsSection").classList.add("hidden");
    $("standaloneSettingsSection").classList.remove("hidden");

    state.draftSmbShares = (cfg.smb_shares || []).map(function (s) {
      return {
        id: s.id || "",
        name: s.name || "",
        host: s.host || "",
        share: s.share || "",
        path: s.path || "",
        user: s.user || "",
        password: s.password || "",
        domain: s.domain || "",
        enabled: s.enabled !== false,
        last_pkg_count: s.last_pkg_count || 0,
        last_error: s.last_error || "",
      };
    });
    clearSmbEditor();
    state.draftRemoteServers = (cfg.remote_servers || []).map(function (r) {
      return {
        url: r.url || "",
        name: r.name || "",
        enabled: r.enabled !== false,
        auto_discovered: !!r.auto_discovered,
        pkg_count: r.pkg_count || 0,
        online: !!r.online,
      };
    });
    $("cfgAutoDiscover").checked = cfg.auto_discover_servers !== false;
    $("cfgLocalDirs").value = (cfg.local_dirs || []).join("\n");
    $("cfgStreamHostOverride").value = cfg.stream_host_override || "";
    renderSmbShareList();
    renderRemoteServerList();
  } else {
    $("settingsTitle").textContent = "Server Settings";
    $("standaloneSettingsSection").classList.add("hidden");
    $("serverSettingsSection").classList.remove("hidden");

    $("cfgPs5Ip").value = cfg.ps5_ip || "";
    $("cfgBackend").value = cfg.backend || "localeshop-daemon";
    $("cfgDaemonPort").value =
      cfg.daemon_port !== undefined ? cfg.daemon_port : 12810;
    $("cfgDpiPort").value = cfg.dpi_port !== undefined ? cfg.dpi_port : 12800;
    $("cfgElfPort").value = cfg.elfldr_port !== undefined ? cfg.elfldr_port : 9021;
    $("cfgHostIp").value = cfg.host_ip_override || "";
    $("cfgDirs").value = (cfg.directories || []).join("\n");
  }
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
        "Sent " +
          res.result.elf +
          " (" +
          res.result.bytes_sent +
          " B) to " +
          res.result.target,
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
    if (e.key === "Escape") {
      e.preventDefault();
      active.blur();
    } else if (
      (e.key === "Enter" || e.keyCode === 13) &&
      active.tagName === "INPUT"
    ) {
      /* On PS5 WebKit, pressing R2 ("Done") fires Enter — keep the typed value and dismiss OSK without reloading */
      e.preventDefault();
      e.stopPropagation();
      active.blur();
    }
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
      cycleCategoryTab(-1);
      lastPadAction = now + 120;
    } else if (isPressed(pad, 5)) {
      cycleCategoryTab(1);
      lastPadAction = now + 120;
    } else if (isPressed(pad, 3)) {
      $("rescanBtn").click();
      lastPadAction = now + 350;
    } else if (isPressed(pad, 0)) {
      if (!$("detailModal").classList.contains("hidden")) {
        triggerInstall();
      } else if (state.filtered.length) {
        var idx = Math.max(0, state.selectedIndex);
        openDetail(state.filtered[idx]);
      }
      lastPadAction = now + 220;
    } else if (isPressed(pad, 1)) {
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
  var btn = $("rescanBtn");
  btn.disabled = true;
  btn.textContent = "Scanning...";
  api("/api/rescan", { method: "POST" })
    .then(function (res) {
      return loadConfig().then(loadCatalog).then(function () {
        showToast("Rescanned library: " + res.count + " packages found", "ok");
      });
    })
    .catch(function (err) {
      showToast("Rescan failed: " + err.message, "err");
    })
    .then(function () {
      btn.disabled = false;
      btn.textContent = "Rescan";
    });
});

$("testSmbBtn").addEventListener("click", function () {
  testSmbShareObj(readNewSmbForm(), $("testSmbBtn"));
});

$("cancelEditSmbBtn").addEventListener("click", function () {
  clearSmbEditor();
  renderSmbShareList();
});

$("addSmbBtn").addEventListener("click", function () {
  var sh = readNewSmbForm();
  if (!sh.host || !sh.share) {
    showToast("Enter Server IP and Share Name first", "err");
    return;
  }
  if (state.editingSmbIndex >= 0 && state.editingSmbIndex < state.draftSmbShares.length) {
    state.draftSmbShares[state.editingSmbIndex] = sh;
    clearSmbEditor();
    renderSmbShareList();
    showToast("Updated SMB share — click 'Save & Rescan' to apply", "ok");
  } else {
    state.draftSmbShares.push(sh);
    clearSmbEditor();
    renderSmbShareList();
    showToast("Added SMB share — click 'Save & Rescan' to index it", "ok");
  }
});

$("discoverServersBtn").addEventListener("click", function () {
  var btn = $("discoverServersBtn");
  btn.disabled = true;
  btn.textContent = "Scanning LAN...";
  api("/api/servers/discover", { method: "POST" })
    .then(function (res) {
      var found = res.servers || [];
      for (var i = 0; i < found.length; i++) {
        var f = found[i];
        var exists = false;
        for (var j = 0; j < state.draftRemoteServers.length; j++) {
          if (state.draftRemoteServers[j].url === f.url) {
            state.draftRemoteServers[j].online = true;
            state.draftRemoteServers[j].pkg_count = f.pkg_count || 0;
            exists = true;
            break;
          }
        }
        if (!exists) {
          state.draftRemoteServers.push({
            url: f.url,
            name: f.name || f.url,
            enabled: true,
            auto_discovered: true,
            pkg_count: f.pkg_count || 0,
            online: true,
          });
        }
      }
      renderRemoteServerList();
      if (found.length > 0) {
        showToast(
          "Found " + found.length + " LocaLeShop server(s) on LAN!",
          "ok"
        );
      } else {
        showToast("No LocaLeShop servers replied on LAN (UDP 12811)", "info");
      }
    })
    .catch(function (err) {
      showToast("LAN discovery failed: " + err.message, "err");
    })
    .then(function () {
      btn.disabled = false;
      btn.textContent = "Scan LAN Now";
    });
});

$("addRemoteBtn").addEventListener("click", function () {
  var raw = $("newRemoteUrl").value.trim().replace(/\/+$/, "");
  if (!raw) return;
  if (!/^https?:\/\//i.test(raw)) raw = "http://" + raw;
  for (var i = 0; i < state.draftRemoteServers.length; i++) {
    if (state.draftRemoteServers[i].url === raw) {
      showToast("Server already in list", "info");
      return;
    }
  }
  state.draftRemoteServers.push({
    url: raw,
    name: raw.replace(/^https?:\/\//i, ""),
    enabled: true,
    auto_discovered: false,
    pkg_count: 0,
    online: false,
  });
  $("newRemoteUrl").value = "";
  renderRemoteServerList();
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

function saveSettings() {
  var payload;
  if (state.mode === "ps5-standalone") {
    // If the user typed or edited a share in the editor without clicking Add/Update, apply it!
    var pendingSmb = readNewSmbForm();
    if (pendingSmb.host && pendingSmb.share) {
      if (state.editingSmbIndex >= 0 && state.editingSmbIndex < state.draftSmbShares.length) {
        state.draftSmbShares[state.editingSmbIndex] = pendingSmb;
      } else {
        state.draftSmbShares.push(pendingSmb);
      }
      clearSmbEditor();
    }
    var localDirs = $("cfgLocalDirs")
      .value.split(/\r?\n/)
      .map(function (s) {
        return s.trim();
      })
      .filter(Boolean);
    payload = {
      auto_discover_servers: !!$("cfgAutoDiscover").checked,
      stream_host_override: $("cfgStreamHostOverride").value.trim(),
      local_dirs: localDirs,
      smb_shares: state.draftSmbShares,
      remote_servers: state.draftRemoteServers,
    };
  } else {
    var dirs = $("cfgDirs")
      .value.split(/\r?\n/)
      .map(function (s) {
        return s.trim();
      })
      .filter(Boolean);
    payload = {
      ps5_ip: $("cfgPs5Ip").value.trim(),
      backend: $("cfgBackend").value,
      daemon_port: Number($("cfgDaemonPort").value || 12810),
      dpi_port: Number($("cfgDpiPort").value || 12800),
      elfldr_port: Number($("cfgElfPort").value || 9021),
      host_ip_override: $("cfgHostIp").value.trim(),
      directories: dirs,
    };
  }

  api("/api/config", {
    method: "POST",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify(payload),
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
}

$("saveSettingsBtn").addEventListener("click", saveSettings);

// ---- Boot ----
detectInitialTvMode();
loadConfig()
  .then(loadCatalog)
  .then(refreshPs5Status);
setInterval(pollTransfers, 1000);
setInterval(refreshPs5Status, 10000);
requestAnimationFrame(pollGamepad);
