/* FlowScale - KernelSU WebUI */
(function () {
  'use strict';

  var MODULE = '/data/adb/modules/cfss_universal';
  var API = MODULE + '/tools/webui_api.sh';
  var state = null;
  var actionBusy = false;
  var activeTab = 'games';
  var openPkg = null;

  var DOWN_OPTS = [
    { v: '0.50', t: '0.50× 省电' },
    { v: '0.60', t: '0.60×' },
    { v: '0.70', t: '0.70×' },
    { v: '0.75', t: '0.75×' },
    { v: '0.80', t: '0.80× 推荐' },
    { v: '0.85', t: '0.85×' },
    { v: '0.90', t: '0.90× 清晰' },
    { v: 'disable', t: '关闭降采样' }
  ];
  var FPS_OPTS = [
    { v: '30', t: '30 FPS' },
    { v: '45', t: '45 FPS' },
    { v: '60', t: '60 FPS' },
    { v: '90', t: '90 FPS' },
    { v: '120', t: '120 FPS' },
    { v: 'disable', t: '不限帧率' }
  ];
  var MODE_OPTS = [
    { v: 'performance', t: '性能' },
    { v: 'balanced', t: '均衡' },
    { v: 'quality', t: '画质' }
  ];
  var MODE_DEFAULT_DOWN = { performance: '0.70', balanced: '0.80', quality: '0.90' };
  var MODE_DEFAULT_FPS = { performance: '45', balanced: '60', quality: '60' };
  var RT_OPTS = [
    { v: 'off', t: '关闭' },
    { v: 'screen_space', t: '屏幕空间近似' }
  ];
  var FG_FPS_OPTS = [
    { v: '60', t: '60' },
    { v: '90', t: '90' },
    { v: '120', t: '120' }
  ];
  var SR_TIER_OPTS = [
    { v: '960p', t: '960p' },
    { v: '1080p', t: '1080p' },
    { v: '2k', t: '2K' }
  ];

  /* ---------- KernelSU exec bridge ---------- */
  function normalizeResult(r) {
    if (!r) return { errno: -1, stdout: '', stderr: 'empty result' };
    if (typeof r === 'string') return { errno: 0, stdout: r, stderr: '' };
    var code = (r.errno !== undefined) ? r.errno : (r.code !== undefined ? r.code : 0);
    return { errno: Number(code) || 0, stdout: r.stdout || '', stderr: r.stderr || '' };
  }

  function ksuExec(cmd) {
    return new Promise(function (resolve) {
      if (!window.ksu || typeof window.ksu.exec !== 'function') {
        resolve({ errno: -1, stdout: '', stderr: '当前环境不支持 KernelSU WebUI API' });
        return;
      }
      var finished = false;
      var cbName = '__cfss_cb_' + Date.now() + '_' + Math.floor(Math.random() * 1000000);
      function finish(r) {
        if (finished) return;
        finished = true;
        try { delete window[cbName]; } catch (_) { window[cbName] = undefined; }
        resolve(r);
      }
      window[cbName] = function (a, b, c) {
        if (a && typeof a === 'object') {
          finish(normalizeResult(a));
        } else {
          finish({ errno: Number(a) || 0, stdout: b || '', stderr: c || '' });
        }
      };
      try {
        var ret = window.ksu.exec(cmd, JSON.stringify({}), cbName);
        if (ret && typeof ret.then === 'function') {
          ret.then(function (r) { finish(normalizeResult(r)); })
             .catch(function (e) { finish({ errno: -1, stdout: '', stderr: String(e) }); });
        }
      } catch (e) {
        finish({ errno: -1, stdout: '', stderr: String(e) });
      }
    });
  }

  function shq(s) {
    return "'" + String(s).replace(/'/g, "'\\''") + "'";
  }

  function api(args) {
    return ksuExec('sh ' + shq(API) + ' ' + args + ' 2>&1').then(function (r) {
      var out = (r.stdout || '').trim();
      var err = (r.stderr || '').trim();
      var ok = r.errno === 0 && out.indexOf('ERR=') !== 0 && !/\nERR=/.test(out);
      return { ok: ok, out: out, err: err, errno: r.errno };
    });
  }

  /* ---------- helpers ---------- */
  function esc(s) {
    return String(s === undefined || s === null ? '' : s).replace(/[&<>"']/g, function (c) {
      return { '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' }[c];
    });
  }

  function toast(msg) {
    var t = document.getElementById('toast');
    t.textContent = msg;
    t.classList.add('show');
    clearTimeout(t._timer);
    t._timer = setTimeout(function () { t.classList.remove('show'); }, 2200);
  }

  function showSheet(title, body) {
    document.getElementById('sheetTitle').textContent = title;
    document.getElementById('sheetBody').textContent = body || '';
    document.getElementById('sheet').classList.add('show');
  }

  function closeSheet() {
    document.getElementById('sheet').classList.remove('show');
  }

  function syncAddTypeFields() {
    var sel = document.getElementById('addType');
    var row = document.getElementById('addGameFields');
    if (!sel || !row) return;
    if (sel.value === 'video') row.classList.add('hidden');
    else row.classList.remove('hidden');
  }

  function openAddSheet(preferType) {
    var sel = document.getElementById('addType');
    if (sel && (preferType === 'game' || preferType === 'video')) sel.value = preferType;
    syncAddTypeFields();
    document.getElementById('addSheet').classList.add('show');
  }

  function closeAddSheet() {
    document.getElementById('addSheet').classList.remove('show');
  }

  function setLoading(show) {
    var el = document.getElementById('loading');
    if (show) el.classList.remove('hide');
    else el.classList.add('hide');
  }

  function parseState(text) {
    var st = { plugins: [], backends: [], daemons: [], thermalHistory: [] };
    var cur = null;
    var inHistory = false;
    var lines = String(text || '').split(/\r?\n/);
    for (var i = 0; i < lines.length; i++) {
      var line = lines[i];
      if (line === 'HISTORY_BEGIN') { inHistory = true; continue; }
      if (line === 'HISTORY_END') { inHistory = false; continue; }
      if (inHistory) {
        var parts = line.trim().split(/\s+/);
        if (parts.length >= 7) st.thermalHistory.push(parts);
        continue;
      }
      if (line === 'PLUGIN_BEGIN') { cur = {}; continue; }
      if (line === 'PLUGIN_END') { if (cur) st.plugins.push(cur); cur = null; continue; }
      if (line === 'BACKEND_BEGIN') { cur = {}; continue; }
      if (line === 'BACKEND_END') { if (cur) st.backends.push(cur); cur = null; continue; }
      if (line === 'DAEMON_BEGIN') { cur = {}; continue; }
      if (line === 'DAEMON_END') { if (cur) st.daemons.push(cur); cur = null; continue; }
      var idx = line.indexOf('=');
      if (idx < 0) continue;
      var k = line.slice(0, idx);
      var v = line.slice(idx + 1);
      if (cur) cur[k] = v; else st[k] = v;
    }
    return st;
  }

  function findPlugin(pkg) {
    var list = (state && state.plugins) || [];
    for (var i = 0; i < list.length; i++) {
      if (list[i].PACKAGE === pkg) return list[i];
    }
    return null;
  }

  function cleanGameMode(raw) {
    var m = /current mode:\s*([^,]+)/.exec(raw || '');
    if (m) return m[1].trim();
    return (raw || '未知').replace(/\s+/g, ' ').slice(0, 40);
  }

  function avatarChar(name) {
    var s = String(name || '?').trim();
    if (!s) return '?';
    var first = s.charAt(0);
    return /[A-Za-z]/.test(first) ? first.toUpperCase() : first;
  }

  /* ---------- render helpers ---------- */
  function switchHtml(action, attrs, checked, disabled) {
    return '<label class="switch"><input type="checkbox" data-action="' + action + '" ' + attrs +
      (checked ? ' checked' : '') + (disabled ? ' disabled' : '') +
      '><span class="slider"></span></label>';
  }

  function segHtml(action, attrs, options, current) {
    return '<div class="segmented">' + options.map(function (o) {
      return '<button type="button" data-action="' + action + '" ' + attrs +
        ' data-val="' + esc(o.v) + '" class="' + (String(o.v) === String(current) ? 'active' : '') + '">' +
        esc(o.t) + '</button>';
    }).join('') + '</div>';
  }

  function selectHtml(action, attrs, options, current) {
    var opts = options.slice();
    var cur = String(current === undefined ? '' : current);
    var exists = opts.some(function (o) { return String(o.v) === cur; });
    if (cur && !exists) opts.push({ v: cur, t: cur });
    return '<div class="select-wrap"><select class="miu-select" data-action="' + action + '" ' + attrs + '>' +
      opts.map(function (o) {
        return '<option value="' + esc(o.v) + '"' + (String(o.v) === cur ? ' selected' : '') + '>' + esc(o.t) + '</option>';
      }).join('') + '</select></div>';
  }

  function stepperHtml(action, attrs, value, min, max, unit) {
    var v = Number(value) || min;
    return '<div class="stepper">' +
      '<button type="button" data-action="' + action + '" ' + attrs + ' data-delta="-1" data-min="' + min + '" data-max="' + max + '"' + (v <= min ? ' disabled' : '') + '>−</button>' +
      '<span class="val">' + esc(v + (unit || '')) + '</span>' +
      '<button type="button" data-action="' + action + '" ' + attrs + ' data-delta="1" data-min="' + min + '" data-max="' + max + '"' + (v >= max ? ' disabled' : '') + '>＋</button>' +
      '</div>';
  }

  /* ---------- hero ---------- */
  function renderHero(st) {
    document.getElementById('heroSub').textContent = 'v' + (st.CFSS_VERSION || '?') + ' · ' +
      (st.DEVICE || '未知设备') + ' · ' + (st.SOC || st.ROOT || '');
    var chips = [];
    if (st.DISABLED === '1') {
      chips.push('<span class="chip chip-danger"><span class="dot"></span>已关闭</span>');
    } else if (st.SERVICE_RUNNING === '1') {
      chips.push('<span class="chip chip-ok"><span class="dot"></span>运行中</span>');
    } else {
      chips.push('<span class="chip chip-warn"><span class="dot"></span>服务未运行</span>');
    }
    if (activeTab === 'games' && !openPkg) {
      var fg = st.FOREGROUND || '';
      var p = fg ? findPlugin(fg) : null;
      if (p) {
        chips.push('<span class="chip chip-soft">前台 ' + esc(p.DISPLAY_NAME || fg) + '</span>');
      }
    }
    document.getElementById('heroChips').innerHTML = chips.join('');
  }

  /* ---------- apps tab ---------- */
  function pluginTags(p) {
    var tags = [];
    if (p.PLUGIN_TYPE === 'video') tags.push('<span class="mini-tag video">视频</span>');
    if (p.FEATURE_BASELINE === '1') {
      var ds = p.BASELINE_DOWNSCALE === 'disable' ? '关' : p.BASELINE_DOWNSCALE + '×';
      tags.push('<span class="mini-tag on">基线 ' + esc(ds) + '</span>');
    }
    if (p.FEATURE_SUPERRES === '1') {
      tags.push('<span class="mini-tag on">超分 ' + esc(p.SUPER_RES_TIER || '') + '</span>');
    }
    if (p.FEATURE_FRAMEGEN === '1') {
      var fgTxt = (p.FRAME_GEN_TARGET_FPS || '60') + 'fps';
      if (Number(p.FRAME_GEN_MULTIPLIER) > 1) fgTxt += ' ' + p.FRAME_GEN_MULTIPLIER + '×';
      tags.push('<span class="mini-tag on">插帧 ' + esc(fgTxt) + '</span>');
    }
    if (p.RAY_TRACING_MODE && p.RAY_TRACING_MODE !== 'off') {
      tags.push('<span class="mini-tag on">光追</span>');
    }
    if (!tags.length) tags.push('<span class="mini-tag">全部关闭</span>');
    return tags;
  }

  function pluginRowHtml(p) {
    var pkg = p.PACKAGE || '';
    var name = p.DISPLAY_NAME || pkg;
    var enabled = p.PLUGIN_ENABLED === '1';
    return '<div class="game-row" data-action="open-game" data-pkg="' + esc(pkg) + '">' +
      '<div class="game-avatar' + (enabled ? '' : ' off') + '">' + esc(avatarChar(name)) + '</div>' +
      '<div class="game-main"><div class="game-name">' + esc(name) + (enabled ? '' : ' <span class="mini-tag off">已停用</span>') + '</div>' +
      '<div class="game-pkg">' + esc(pkg) + '</div>' +
      '<div class="tag-row">' + pluginTags(p).join('') + '</div></div>' +
      '<span class="chevron"><svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.2" stroke-linecap="round" stroke-linejoin="round"><path d="M9 6l6 6-6 6"/></svg></span>' +
      '</div>';
  }

  function renderAppSection(title, list, type, emptyText) {
    var html = '';
    html += '<div class="section-head"><span class="section-title-inline">' + esc(title) + '</span>' +
      '<button type="button" class="btn primary small" data-action="open-add" data-type="' + esc(type) + '">+ 添加</button></div>';
    html += '<div class="card">';
    if (!list.length) {
      html += '<div class="empty">' + esc(emptyText) + '</div>';
    } else {
      list.forEach(function (p) { html += pluginRowHtml(p); });
    }
    html += '</div>';
    return html;
  }

  function renderGamesList(st) {
    var list = st.plugins || [];
    var games = [];
    var videos = [];
    list.forEach(function (p) {
      if (p.PLUGIN_TYPE === 'video') videos.push(p);
      else games.push(p);
    });
    var html = '';
    html += renderAppSection('游戏', games, 'game', '还没有游戏插件，点击“添加”选择需要生效的游戏');
    html += renderAppSection('视频应用', videos, 'video', '还没有视频应用插件，点击“添加”选择短视频/视频平台');
    html += '<div class="footnote">点击应用进入单独设置：功能开关、降采样/超分档位、插帧帧率等。超分/插帧需可用后端，当前仅写入配置。视频应用会忽略游戏降采样基线。</div>';
    return html;
  }

  function renderDetailActions(pkg, p) {
    var html = '';
    html += '<div class="detail-actions">' +
      '<button type="button" class="btn primary" data-action="plugin-apply" data-pkg="' + esc(pkg) + '">立即应用</button>' +
      '<button type="button" class="btn secondary" data-action="plugin-revert" data-pkg="' + esc(pkg) + '">还原</button>' +
      '</div>';
    html += '<div class="detail-actions" style="margin-top:0">' +
      '<button type="button" class="btn secondary" data-action="plugin-collect" data-pkg="' + esc(pkg) + '">截图采集</button>' +
      (p.SOURCE === 'override' ? '<button type="button" class="btn danger" data-action="plugin-delete" data-pkg="' + esc(pkg) + '">删除插件</button>' : '') +
      '</div>';
    return html;
  }

  function renderVideoDetail(p) {
    var pkg = p.PACKAGE || '';
    var html = '';
    html += '<div class="detail-head">' +
      '<button type="button" class="back-btn" data-action="back-games" aria-label="返回">' +
      '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.2" stroke-linecap="round" stroke-linejoin="round"><path d="M15 6l-6 6 6 6"/></svg></button>' +
      '<div class="detail-title"><div class="detail-name">' + esc(p.DISPLAY_NAME || pkg) + '</div>' +
      '<div class="detail-pkg">' + esc(pkg) + ' · 视频应用</div></div>' +
      switchHtml('plugin-toggle', 'data-pkg="' + esc(pkg) + '"', p.PLUGIN_ENABLED === '1', false) +
      '</div>';

    var scopeTxt = p.VIDEO_FULLSCREEN_ONLY === '1' ? '仅全屏/横屏播放时生效' : '信息流与全屏均尝试生效';
    html += '<div class="card compact-card">' +
      '<div class="row">' +
      '<div class="row-main"><div class="row-title small-title">视频增强范围</div>' +
      '<div class="row-sub">' + esc(scopeTxt) + '</div></div>' +
      '<span class="badge ' + (p.PLUGIN_ENABLED === '1' ? 'ok' : '') + '">' + (p.PLUGIN_ENABLED === '1' ? '已启用' : '已停用') + '</span></div>' +
      '</div>';

    html += '<div class="section-title">功能开关</div>';
    html += '<div class="card">';
    html += '<div class="row"><div class="row-main"><div class="row-title">超分 Super Resolution</div><div class="row-sub">视频放大到目标档位，低清源收益明显</div></div>' +
      switchHtml('plugin-feature', 'data-pkg="' + esc(pkg) + '" data-key="FEATURE_SUPERRES"', p.FEATURE_SUPERRES === '1', false) + '</div>';
    html += '<div class="row"><div class="row-main"><div class="row-title">插帧 Frame Generation</div><div class="row-sub">固定节奏视频补帧到 60/90/120</div></div>' +
      switchHtml('plugin-feature', 'data-pkg="' + esc(pkg) + '" data-key="FEATURE_FRAMEGEN"', p.FEATURE_FRAMEGEN === '1', false) + '</div>';
    html += '</div>';

    if (p.FEATURE_SUPERRES === '1') {
      html += '<div class="section-title">超分档位</div>';
      html += '<div class="card"><div class="card-pad">' +
        segHtml('plugin-seg', 'data-pkg="' + esc(pkg) + '" data-key="SUPER_RES_TIER"', SR_TIER_OPTS, p.SUPER_RES_TIER) +
        '</div></div>';
    }

    if (p.FEATURE_FRAMEGEN === '1') {
      html += '<div class="section-title">插帧设置</div>';
      html += '<div class="card">';
      html += '<div class="row"><div class="row-main"><div class="row-title">目标帧率</div><div class="row-sub">60 / 90 / 120 档位</div></div></div>';
      html += '<div class="card-pad" style="padding-top:0">' +
        segHtml('plugin-seg', 'data-pkg="' + esc(pkg) + '" data-key="FRAME_GEN_TARGET_FPS"', FG_FPS_OPTS, p.FRAME_GEN_TARGET_FPS) + '</div>';
      html += '<div class="row"><div class="row-main"><div class="row-title">插帧倍率</div><div class="row-sub">1× 表示关闭，2–4× 生成更多中间帧</div></div>' +
        stepperHtml('plugin-step', 'data-pkg="' + esc(pkg) + '" data-key="FRAME_GEN_MULTIPLIER"', p.FRAME_GEN_MULTIPLIER, 1, 4, '×') + '</div>';
      html += '</div>';
    }

    html += '<div class="section-title">视频场景</div>';
    html += '<div class="card">';
    html += '<div class="row"><div class="row-main"><div class="row-title">仅全屏生效</div><div class="row-sub">开启后忽略信息流/竖屏滑动，只处理全屏播放</div></div>' +
      switchHtml('plugin-feature', 'data-pkg="' + esc(pkg) + '" data-key="VIDEO_FULLSCREEN_ONLY"', p.VIDEO_FULLSCREEN_ONLY === '1', false) + '</div>';
    html += '<div class="row"><div class="row-main"><div class="row-title">保留 UI 层</div><div class="row-sub">保留文字/按钮/弹幕，由后端按 hud_masks 保护</div></div>' +
      switchHtml('plugin-feature', 'data-pkg="' + esc(pkg) + '" data-key="VIDEO_KEEP_UI"', p.VIDEO_KEEP_UI === '1', false) + '</div>';
    var inWl = p.VIDEOBOX_WHITELISTED === '1';
    html += '<div class="row"><div class="row-main"><div class="row-title">系统视频增强白名单</div>' +
      '<div class="row-sub">HyperOS 视频超帧/超分（VPP FRC/AIS/DVE）仅对白名单应用生效；加入后系统原生视频增强即可对该应用工作</div></div>' +
      '<span class="badge ' + (inWl ? 'ok' : 'warn') + '">' + (inWl ? '已加入' : '未加入') + '</span>' +
      (inWl ? '' : '<button type="button" class="btn primary small" data-action="videobox-apply" data-pkg="' + esc(pkg) + '">加入</button>') + '</div>';
    html += '<div class="row"><div class="row-main"><div class="row-title">目标档位</div><div class="row-sub">后端读取的画质/性能偏好</div></div></div>';
    html += '<div class="card-pad" style="padding-top:0">' +
      segHtml('plugin-seg-mode', 'data-pkg="' + esc(pkg) + '" data-key="TARGET_MODE"', MODE_OPTS, p.TARGET_MODE) + '</div>';
    if (p.NOTES) {
      html += '<div class="plugin-note">' + esc(p.NOTES) + '</div>';
    }
    html += '</div>';

    html += renderDetailActions(pkg, p);
    return html;
  }

  function renderGameDetail(p) {
    var pkg = p.PACKAGE || '';
    if (p.PLUGIN_TYPE === 'video') return renderVideoDetail(p);
    var html = '';
    html += '<div class="detail-head">' +
      '<button type="button" class="back-btn" data-action="back-games" aria-label="返回">' +
      '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.2" stroke-linecap="round" stroke-linejoin="round"><path d="M15 6l-6 6 6 6"/></svg></button>' +
      '<div class="detail-title"><div class="detail-name">' + esc(p.DISPLAY_NAME || pkg) + '</div>' +
      '<div class="detail-pkg">' + esc(pkg) + ' · ' + esc(p.ENGINE || '未知引擎') + '</div></div>' +
      switchHtml('plugin-toggle', 'data-pkg="' + esc(pkg) + '"', p.PLUGIN_ENABLED === '1', false) +
      '</div>';

    // 概览状态
    html += '<div class="card compact-card">' +
      '<div class="row">' +
      '<div class="row-main"><div class="row-title small-title">系统游戏模式</div>' +
      '<div class="row-sub">当前 ' + esc(cleanGameMode(p.GAME_MODE)) + '</div></div>' +
      '<span class="badge ' + (p.BASELINE_ACTIVE === '1' ? 'ok' : '') + '">' + (p.BASELINE_ACTIVE === '1' ? '已应用' : '未应用') + '</span></div>' +
      '</div>';

    // 功能开关
    html += '<div class="section-title">功能开关</div>';
    html += '<div class="card">';
    html += '<div class="row"><div class="row-main"><div class="row-title">系统降采样基线</div><div class="row-sub">GameManager 降分辨率 + 限帧，安全省电</div></div>' +
      switchHtml('plugin-feature', 'data-pkg="' + esc(pkg) + '" data-key="FEATURE_BASELINE"', p.FEATURE_BASELINE === '1', false) + '</div>';
    html += '<div class="row"><div class="row-main"><div class="row-title">超分 Super Resolution</div><div class="row-sub">NPU/GPU 后端放大到目标档位</div></div>' +
      switchHtml('plugin-feature', 'data-pkg="' + esc(pkg) + '" data-key="FEATURE_SUPERRES"', p.FEATURE_SUPERRES === '1', false) + '</div>';
    html += '<div class="row"><div class="row-main"><div class="row-title">插帧 Frame Generation</div><div class="row-sub">NPU/GPU 光流生成中间帧</div></div>' +
      switchHtml('plugin-feature', 'data-pkg="' + esc(pkg) + '" data-key="FEATURE_FRAMEGEN"', p.FEATURE_FRAMEGEN === '1', false) + '</div>';
    html += '</div>';

    // 降采样
    if (p.FEATURE_BASELINE === '1') {
      html += '<div class="section-title">降采样基线</div>';
      html += '<div class="card">';
      html += '<div class="row"><div class="row-main"><div class="row-title">降采样倍率</div><div class="row-sub">越低越省电，越高越清晰</div></div>' +
        selectHtml('plugin-select', 'data-pkg="' + esc(pkg) + '" data-key="BASELINE_DOWNSCALE"', DOWN_OPTS, p.BASELINE_DOWNSCALE) + '</div>';
      html += '<div class="row"><div class="row-main"><div class="row-title">帧率上限</div><div class="row-sub">限制游戏渲染帧率</div></div>' +
        selectHtml('plugin-select', 'data-pkg="' + esc(pkg) + '" data-key="BASELINE_FPS"', FPS_OPTS, p.BASELINE_FPS) + '</div>';
      var lv = Number(p.ADAPTIVE_LEVEL || 0);
      var lvTxt = lv === 0 ? '当前：正常档（使用上方设置）' : (lv === 1 ? '当前：温控档 1（降采样 -0.05）' : '当前：温控档 2（降采样 -0.10，帧率≤45）');
      html += '<div class="row"><div class="row-main"><div class="row-title">温控自适应</div><div class="row-sub">过热时自动降分辨率/帧率，降温后逐级恢复；' + esc(lvTxt) + '</div></div>' +
        switchHtml('plugin-feature', 'data-pkg="' + esc(pkg) + '" data-key="ADAPTIVE_ENABLED"', p.ADAPTIVE_ENABLED === '1', false) + '</div>';
      html += '</div>';
    }

    // 超分
    if (p.FEATURE_SUPERRES === '1') {
      html += '<div class="section-title">超分档位</div>';
      html += '<div class="card"><div class="card-pad">' +
        segHtml('plugin-seg', 'data-pkg="' + esc(pkg) + '" data-key="SUPER_RES_TIER"', SR_TIER_OPTS, p.SUPER_RES_TIER) +
        '</div></div>';
    }

    // 插帧
    if (p.FEATURE_FRAMEGEN === '1') {
      html += '<div class="section-title">插帧设置</div>';
      html += '<div class="card">';
      html += '<div class="row"><div class="row-main"><div class="row-title">目标帧率</div><div class="row-sub">60 / 90 / 120 档位</div></div></div>';
      html += '<div class="card-pad" style="padding-top:0">' +
        segHtml('plugin-seg', 'data-pkg="' + esc(pkg) + '" data-key="FRAME_GEN_TARGET_FPS"', FG_FPS_OPTS, p.FRAME_GEN_TARGET_FPS) + '</div>';
      html += '<div class="row"><div class="row-main"><div class="row-title">插帧倍率</div><div class="row-sub">1× 表示关闭，2–4× 生成更多中间帧</div></div>' +
        stepperHtml('plugin-step', 'data-pkg="' + esc(pkg) + '" data-key="FRAME_GEN_MULTIPLIER"', p.FRAME_GEN_MULTIPLIER, 1, 4, '×') + '</div>';
      html += '</div>';
    }

    // 画质偏好 / 其它
    html += '<div class="section-title">更多</div>';
    html += '<div class="card">';
    html += '<div class="row"><div class="row-main"><div class="row-title">目标档位</div><div class="row-sub">后端读取的画质/性能偏好</div></div></div>';
    html += '<div class="card-pad" style="padding-top:0">' +
      segHtml('plugin-seg-mode', 'data-pkg="' + esc(pkg) + '" data-key="TARGET_MODE"', MODE_OPTS, p.TARGET_MODE) + '</div>';
    html += '<div class="row"><div class="row-main"><div class="row-title">应用档位预设</div>' +
      '<div class="row-sub">按目标档位写入降采样/帧率：性能 0.70×/45 · 均衡 0.80×/60 · 画质 0.90×/60</div></div>' +
      '<button type="button" class="btn secondary small" data-action="apply-preset" data-pkg="' + esc(pkg) + '">应用预设</button></div>';
    html += '<div class="row"><div class="row-main"><div class="row-title">光线追踪</div><div class="row-sub">仅屏幕空间近似，不能对标桌面 RTX</div></div>' +
      selectHtml('plugin-select', 'data-pkg="' + esc(pkg) + '" data-key="RAY_TRACING_MODE"', RT_OPTS, p.RAY_TRACING_MODE) + '</div>';
    html += '<div class="row"><div class="row-main"><div class="row-title">反作弊注入</div><div class="row-sub">声明 hook/注入游戏的后端会被拦截</div></div>' +
      '<span class="badge ' + (p.ANTICHEAT_INJECTION === '0' ? 'ok' : 'danger') + '">' + (p.ANTICHEAT_INJECTION === '0' ? '已禁止' : '已允许') + '</span></div>';
    if (p.NOTES) {
      html += '<div class="plugin-note">' + esc(p.NOTES) + '</div>';
    }
    html += '</div>';

    /* HUD 遮罩（P4）：异步加载 data/plugins 中的 masks，编辑写回 hud_masks.json */
    if (p.PLUGIN_TYPE !== 'video') {
      html += '<div class="section-title">HUD 遮罩</div>';
      html += '<div class="card" id="hudMasksCard">';
      html += '<div class="row"><div class="row-main"><div class="row-title">保护区（AA/SR 不处理）</div>' +
        '<div class="row-sub">归一化坐标 0–1；写回插件目录 hud_masks.json</div></div>' +
        '<button type="button" class="btn secondary small" data-action="masks-load" data-pkg="' + esc(pkg) + '">加载遮罩</button></div>';
      var mk = window.__masks && window.__masks.pkg === pkg ? window.__masks : null;
      if (mk) {
        if (mk.loading) {
          html += '<div class="row"><div class="row-main"><div class="row-sub">加载中…</div></div></div>';
        } else if (mk.error) {
          html += '<div class="row"><div class="row-main"><div class="row-sub">读取失败：' + esc(mk.error) + '</div></div></div>';
        } else {
          (mk.rows || []).forEach(function (r, i) {
            html += '<div class="row"><div class="row-main">' +
              '<div class="row-title">' + esc(r.name) + '</div>' +
              '<div class="row-sub">x1 ' + esc(r.x1) + ' · y1 ' + esc(r.y1) + ' · x2 ' + esc(r.x2) + ' · y2 ' + esc(r.y2) +
              (r.static === 'true' ? ' · 常驻' : ' · 动态') + (r.enabled === 'true' ? '' : ' · 已停用') + '</div></div>' +
              '<button type="button" class="btn secondary small" data-action="mask-del" data-pkg="' + esc(pkg) + '" data-name="' + esc(r.name) + '">删除</button></div>';
          });
          if (!(mk.rows || []).length) {
            html += '<div class="row"><div class="row-main"><div class="row-sub">暂无区域；可用下方添加或 tools/cfss_probe.sh 生成</div></div></div>';
          }
          html += '<div class="row"><div class="row-main"><div class="row-title">新增区域</div>' +
            '<div class="row-sub">例如 0.02 / 0.02 / 0.18 / 0.28</div></div></div>' +
            '<div class="card-pad" style="padding-top:0">' +
            '<input type="text" id="maskNewName" placeholder="名称（可空）" style="width:100%;margin-bottom:6px">' +
            '<input type="text" id="maskNewCoords" placeholder="x1,y1,x2,y2" style="width:100%;margin-bottom:6px">' +
            '<button type="button" class="btn primary small" data-action="mask-add" data-pkg="' + esc(pkg) + '">添加</button>' +
            '</div>';
        }
      }
      html += '</div>';
    }

    html += renderDetailActions(pkg, p);
    return html;
  }

  function renderGamesTab(st) {
    if (openPkg) {
      var p = findPlugin(openPkg);
      if (p) return renderGameDetail(p);
      openPkg = null;
    }
    return renderGamesList(st);
  }

  /* ---------- settings tab ---------- */
  function renderSettingsTab(st) {
    var powered = st.DISABLED !== '1';
    var html = '';

    html += '<div class="section-title">模块控制</div>';
    html += '<div class="card">';
    html += '<div class="row"><div class="row-main"><div class="row-title">模块总开关</div><div class="row-sub">关闭后停止后台服务并还原所有已应用模式</div></div>' +
      switchHtml('module-power', '', powered, false) + '</div>';
    html += '<div class="row"><div class="row-main"><div class="row-title">后台服务</div><div class="row-sub">自动检测前台游戏/视频应用并应用/还原</div></div>' +
      '<span class="badge ' + (st.SERVICE_RUNNING === '1' ? 'ok' : 'warn') + '">' + (st.SERVICE_RUNNING === '1' ? '运行中' : '未运行') + '</span>' +
      '<button type="button" class="btn secondary small" data-action="restart-service">重启服务</button></div>';
    html += '<div class="row"><div class="row-main"><div class="row-title">当前前台</div><div class="row-sub">' + esc(st.FOREGROUND || '未识别') + '</div></div></div>';
    html += '</div>';

    var isTemp = st.ROOT_MODE === 'temp';
    html += '<div class="card">';
    html += '<div class="row"><div class="row-main"><div class="row-title">系统重启</div>' +
      '<div class="row-sub">' + (isTemp
        ? '检测到临时 Root：将使用 KernelSU 软重启（ksud soft-reboot），保留 root 与内核模块'
        : '检测到永久 Root：将执行普通系统重启，root 会保留') + '</div></div>' +
      '<span class="badge ' + (isTemp ? 'warn' : '') + '">' + (isTemp ? '软重启' : '普通重启') + '</span>' +
      '<button type="button" class="btn danger small" data-action="reboot-system">重启系统</button></div>';
    html += '</div>';

    html += '<div class="section-title">全局设置</div>';
    html += '<div class="card">';
    html += '<div class="row"><div class="row-main"><div class="row-title">系统降采样基线</div><div class="row-sub">允许游戏使用 GameManager 降采样</div></div>' +
      switchHtml('global-toggle', 'data-key="ENABLE_BASELINE"', st.ENABLE_BASELINE === '1', false) + '</div>';
    html += '<div class="row"><div class="row-main"><div class="row-title">后端插件</div><div class="row-sub">允许运行 backends/ 中的 NPU/GPU 后端</div></div>' +
      switchHtml('global-toggle', 'data-key="ENABLE_BACKENDS"', st.ENABLE_BACKENDS === '1', false) + '</div>';
    html += '<div class="row"><div class="row-main"><div class="row-title">允许注入游戏的后端</div><div class="row-sub">高风险，仅单机游戏可考虑；原神请保持关闭</div></div>' +
      switchHtml('global-toggle', 'data-key="ALLOW_INJECTION"', st.ALLOW_INJECTION === '1', false) + '</div>';
    html += '<div class="row"><div class="row-main"><div class="row-title">覆盖已有游戏模式</div><div class="row-sub">强制覆盖你手动设置的 custom 模式</div></div>' +
      switchHtml('global-toggle', 'data-key="OVERRIDE_EXISTING_GAME_MODE"', st.OVERRIDE_EXISTING_GAME_MODE === '1', false) + '</div>';
    html += '<div class="row"><div class="row-main"><div class="row-title">系统视频增强白名单</div><div class="row-sub">启用视频插件时自动把应用加入 HyperOS VPP 白名单（可随时还原）</div></div>' +
      switchHtml('global-toggle', 'data-key="VIDEOBOX_PATCH"', st.VIDEOBOX_PATCH === '1', false) + '</div>';
    html += '<div class="row"><div class="row-main"><div class="row-title">高刷增强（120Hz）</div><div class="row-sub">插件前台时临时切到 120Hz，退出/关闭时还原原设置</div></div>' +
      switchHtml('global-toggle', 'data-key="FORCE_HIGH_REFRESH"', st.FORCE_HIGH_REFRESH === '1', false) + '</div>';
    html += '<div class="row"><div class="row-main"><div class="row-title">一键低功耗</div><div class="row-sub">把所有游戏插件切到性能预设（0.70×/45），可一键恢复原配置</div></div>' +
      '<button type="button" class="btn secondary small" data-action="low-power-on">开启</button>' +
      '<button type="button" class="btn secondary small" data-action="low-power-off" style="margin-left:6px">恢复</button></div>';
    html += '<div class="row"><div class="row-main"><div class="row-title">前台轮询间隔</div><div class="row-sub">1–30 秒</div></div>' +
      stepperHtml('global-step', 'data-key="POLL_INTERVAL"', st.POLL_INTERVAL, 1, 30, 's') + '</div>';
    html += '</div>';

    html += '<div class="section-title">后处理抗锯齿 SMAA（r17+）</div>';
    html += '<div class="card">';
    html += '<div class="row"><div class="row-main"><div class="row-title">AA 模式</div>' +
      '<div class="row-sub">纯后处理（不依赖深度/MV）；对 SR/TSR 之后的最终输出做抗锯齿，HUD 遮罩区不处理</div></div>' +
      '<span class="badge ' + (st.AA_MODE === 'off' ? '' : 'ok') + '">' + (st.AA_MODE === 'off' ? '关闭' : '已开启') + '</span></div>';
    html += '<div class="card-pad" style="padding-top:0">' +
      segHtml('global-seg', 'data-key="AA_MODE"', [{ v: 'off', t: '关闭' }, { v: 'smaa', t: 'SMAA' }], st.AA_MODE) + '</div>';
    html += '<div class="row"><div class="row-main"><div class="row-title">AA 质量</div><div class="row-sub">low：单 pass 3×3 方向混合；high：2 pass 边沿图 + 沿边沿切向混合</div></div></div>';
    html += '<div class="card-pad" style="padding-top:0">' +
      segHtml('global-seg', 'data-key="AA_QUALITY"', [{ v: 'low', t: 'low' }, { v: 'high', t: 'high' }], st.AA_QUALITY) + '</div>';
    html += '<div class="row"><div class="row-main"><div class="row-title">边沿阈值 AA_EDGE</div><div class="row-sub">越小越敏感（默认 0.10）</div></div></div>';
    html += '<div class="card-pad" style="padding-top:0">' +
      segHtml('global-seg', 'data-key="AA_EDGE"', [{ v: '0.05', t: '0.05' }, { v: '0.10', t: '0.10' }, { v: '0.15', t: '0.15' }, { v: '0.25', t: '0.25' }], (Number(st.AA_EDGE || 0.10).toFixed(2))) + '</div>';
    html += '</div>';

    html += '<div class="footnote">配置仅写入模块目录，不修改 /system、/vendor、/boot；临时 root 重启后服务会随 root 重新拉起。</div>';
    return html;
  }

  /* ---------- status tab ---------- */
  function renderStatusTab(st) {
    var html = '';
    var tStatus = Number(st.THERMAL_STATUS || 0);
    var tLabel = ['正常', '轻微', '中等', '严重', '临界', '紧急'][tStatus] || ('状态 ' + tStatus);
    var tClass = tStatus >= 3 ? 'danger' : (tStatus >= 1 ? 'warn' : 'ok');
    html += '<div class="section-title">系统监控</div>';
    html += '<div class="card">';
    html += '<div class="row"><div class="row-main"><div class="row-title">温度</div>' +
      '<div class="row-sub">皮肤 ' + esc(st.SKIN_TEMP || '?') + '°C · CPU ' + esc(st.CPU_TEMP || '?') + '°C · GPU ' + esc(st.GPU_TEMP || '?') + '°C · NPU ' + esc(st.NPU_TEMP || '?') + '°C · 电池 ' + esc(st.BATTERY_TEMP || '?') + '°C</div></div>' +
      '<span class="badge ' + tClass + '">' + esc(tLabel) + '</span></div>';
    html += '<div class="row"><div class="row-main"><div class="row-title">屏幕刷新率</div><div class="row-sub">当前 ' + esc(st.REFRESH_RATE || '?') + ' Hz' + (st.FORCE_HIGH_REFRESH === '1' ? ' · 高刷增强已开启' : '') + '</div></div></div>';
    var hist = st.thermalHistory || [];
    if (hist.length >= 2) {
      // 简单趋势：最近 10 个点的皮肤温度
      var recent = hist.slice(-10);
      var vals = recent.map(function (h) { return Number(h[1]); });
      var minV = Math.min.apply(null, vals), maxV = Math.max.apply(null, vals);
      var bars = vals.map(function (v) {
        var pct = maxV > minV ? Math.round((v - minV) / (maxV - minV) * 100) : 50;
        return '<span class="spark" style="height:' + (10 + pct * 0.5) + 'px"></span>';
      }).join('');
      html += '<div class="row"><div class="row-main"><div class="row-title">皮肤温度趋势</div>' +
        '<div class="row-sub">最近 ' + vals.length + ' 次采样：' + esc(minV.toFixed(1)) + ' ~ ' + esc(maxV.toFixed(1)) + ' °C</div></div>' +
        '<div class="spark-wrap">' + bars + '</div></div>';
    }
    html += '<div class="row"><div class="row-main"><div class="row-title">功耗 / GPU</div>' +
      '<div class="row-sub">电池 ' + esc(st.BATTERY_POWER_MW || '?') + ' mW（' + esc(st.BATTERY_CURRENT_MA || '?') + ' mA' + (st.BATTERY_CHARGING === '1' ? '，充电中' : '') + '） · GPU ' + esc(st.GPU_FREQ_MHZ || '?') + ' MHz · 占用 ' + esc(st.GPU_BUSY || '?') + '%</div></div></div>';
    html += '</div>';

    html += '<div class="section-title">后端</div>';
    html += '<div class="card">';
    if (!st.backends || !st.backends.length) {
      html += '<div class="empty">未发现后端</div>';
    } else {
      st.backends.forEach(function (b) {
        var avail = b.AVAILABLE === '1';
        var hookFlag = b.REQUIRES_GAME_HOOK === '1' || b.ANTICHEAT_INJECTION === '1';
        var sub = (b.NAME || '') + ' · ' + (b.CAPS || '无能力声明');
        if (hookFlag) sub += ' · 需注入游戏';
        if (b.PERF_PROFILE) sub += ' · HTP 档 ' + b.PERF_PROFILE;
        html += '<div class="row"><div class="row-main"><div class="row-title">' + esc(b.ID) + '</div><div class="row-sub">' + esc(sub) + '</div></div>' +
          '<span class="badge ' + (avail ? 'ok' : '') + '">' + (avail ? '可用' : '不可用') + '</span></div>';
      });
    }
    html += '<div class="btn-row"><button type="button" class="btn secondary" data-action="probe-npu">只读探测本机 NPU 能力</button></div>';
    html += '</div>';

    html += '<div class="section-title">NPU 引擎</div>';
    html += '<div class="card">';
    if (st.daemons && st.daemons.length) {
      st.daemons.forEach(function (d) {
        var alive = d.ALIVE === '1';
        html += '<div class="row"><div class="row-main"><div class="row-title">' + esc(d.PACKAGE) + '</div>' +
          '<div class="row-sub">qnn_runner pid ' + esc(d.PID || '?') + '</div></div>' +
          '<span class="badge ' + (alive ? 'ok' : 'warn') + '">' + (alive ? '运行中' : '已停止') + '</span></div>';
      });
    } else {
      html += '<div class="empty">当前没有运行中的 NPU 守护进程（打开已启用插帧/超分的应用后会自动启动）</div>';
    }
    html += '<div class="btn-row"><button type="button" class="btn secondary" data-action="bench-npu">离线跑分：Flow + warp + SR</button></div>';
    html += '</div>';

    html += '<div class="section-title">运行日志</div>';
    html += '<div class="card log-card">';
    html += '<div class="log-head"><span>最近 120 行</span><button type="button" class="btn secondary small" data-action="refresh-logs">刷新</button></div>';
    html += '<pre class="log-box" id="logBox">加载中…</pre>';
    html += '</div>';
    return html;
  }

  /* ---------- render root ---------- */
  function renderContent() {
    var st = state;
    if (!st) return;
    var html = '';
    if (activeTab === 'games') html = renderGamesTab(st);
    else if (activeTab === 'settings') html = renderSettingsTab(st);
    else html = renderStatusTab(st);
    document.getElementById('content').innerHTML = html;

    // bottom nav active state
    var navs = document.querySelectorAll('#bottomNav .nav-item');
    for (var i = 0; i < navs.length; i++) {
      var t = navs[i].getAttribute('data-tab');
      if (t === activeTab) navs[i].classList.add('active');
      else navs[i].classList.remove('active');
    }
    document.body.setAttribute('data-tab', activeTab);

    if (activeTab === 'status') refreshLogs();
  }

  /* ---------- data loading ---------- */
  function reload() {
    return api('state').then(function (r) {
      if (!r.ok || r.out.indexOf('CFSS_VERSION=') < 0) {
        showSheet('读取状态失败', r.out || r.err || '未知错误');
        return;
      }
      state = parseState(r.out);
      renderHero(state);
      renderContent();
    });
  }

  function refreshLogs() {
    return api('logs 120').then(function (r) {
      var box = document.getElementById('logBox');
      if (box) box.textContent = r.out || r.err || '(暂无日志)';
    });
  }

  /* ---------- actions ---------- */
  function busyRun(fn) {
    if (actionBusy) return;
    actionBusy = true;
    Promise.resolve().then(fn).catch(function (e) {
      showSheet('操作失败', String(e && e.message ? e.message : e));
    }).then(function () {
      actionBusy = false;
    });
  }

  function post(args, okMsg) {
    return api(args).then(function (r) {
      if (!r.ok) {
        showSheet('操作失败', r.out || r.err || '未知错误');
        return r;
      }
      if (okMsg) toast(okMsg);
      return reload().then(function () { return r; });
    });
  }

  function setGlobal(key, val) {
    return post('set-global ' + key + ' ' + shq(val), '已保存');
  }

  function setPlugin(pkg, key, val) {
    return post('set-plugin ' + shq(pkg) + ' ' + key + ' ' + shq(val), '已保存');
  }

  function scanPackages() {
    return api('list-packages').then(function (r) {
      var select = document.getElementById('addPkgList');
      var field = document.getElementById('pkgPickField');
      if (!r.ok) {
        showSheet('扫描失败', r.out || r.err || '未知错误');
        return;
      }
      var pkgs = [];
      (r.out || '').split(/\r?\n/).forEach(function (line) {
        if (line.indexOf('PKG=') === 0) pkgs.push(line.slice(4).trim());
      });
      if (!pkgs.length) {
        showSheet('未发现应用', '未扫描到第三方应用，请手动输入包名');
        return;
      }
      select.innerHTML = '<option value="">请选择应用包名（' + pkgs.length + ' 个）</option>' +
        pkgs.map(function (p) { return '<option value="' + esc(p) + '">' + esc(p) + '</option>'; }).join('');
      field.classList.remove('hidden');
      toast('已扫描到 ' + pkgs.length + ' 个应用');
    });
  }

  function handleClick(e) {
    var el = e.target.closest ? e.target.closest('[data-action]') : null;
    if (!el) return;

    // 开关/下拉等表单元素由 change 处理，避免点击行内元素重复触发
    if (el.tagName === 'INPUT' || el.tagName === 'SELECT' || el.tagName === 'LABEL') return;

    var action = el.getAttribute('data-action');
    var pkg = el.getAttribute('data-pkg') || '';

    if (action === 'switch-tab') {
      var tab = el.getAttribute('data-tab');
      if (tab && tab !== activeTab) {
        activeTab = tab;
        if (tab !== 'games') openPkg = null;
        renderHero(state);
        renderContent();
        window.scrollTo(0, 0);
      }
      return;
    }

    if (action === 'open-game') {
      openPkg = el.getAttribute('data-pkg');
      renderHero(state);
      renderContent();
      window.scrollTo(0, 0);
      return;
    }

    if (action === 'back-games') {
      openPkg = null;
      renderHero(state);
      renderContent();
      window.scrollTo(0, 0);
      return;
    }

    if (action === 'restart-service') {
      busyRun(function () { return post('restart-service', '服务已重启'); });
    } else if (action === 'reboot-system') {
      var isTemp = state && state.ROOT_MODE === 'temp';
      var msg = isTemp
        ? '确定重启系统？当前为临时 Root，将执行 KernelSU 软重启（保留 root）。'
        : '确定重启系统？当前为永久 Root，将执行普通重启。';
      if (!window.confirm(msg)) return;
      busyRun(function () {
        return api('reboot-system').then(function (r) {
          if (!r.ok) { showSheet('重启失败', r.out || r.err || '未知错误'); return; }
          showSheet('系统重启', isTemp ? 'KernelSU 软重启已排队（约 2 秒后执行）' : '系统重启已排队（约 2 秒后执行）');
        });
      });
    } else if (action === 'global-step') {
      var key = el.getAttribute('data-key');
      var delta = Number(el.getAttribute('data-delta'));
      var min = Number(el.getAttribute('data-min'));
      var max = Number(el.getAttribute('data-max'));
      var cur = Number(state && state[key]) || min;
      var next = Math.min(max, Math.max(min, cur + delta));
      if (next !== cur) busyRun(function () { return setGlobal(key, String(next)); });
    } else if (action === 'global-seg') {
      var gk = el.getAttribute('data-key');
      var gv = el.getAttribute('data-val');
      if (gk && gv !== null) busyRun(function () { return setGlobal(gk, gv); });
    } else if (action === 'plugin-seg') {
      var k = el.getAttribute('data-key');
      var v = el.getAttribute('data-val');
      busyRun(function () { return setPlugin(pkg, k, v); });
    } else if (action === 'plugin-step') {
      var pk = el.getAttribute('data-key');
      var d = Number(el.getAttribute('data-delta'));
      var lo = Number(el.getAttribute('data-min'));
      var hi = Number(el.getAttribute('data-max'));
      var plugin = findPlugin(pkg) || {};
      var cv = Number(plugin[pk]) || lo;
      var nv = Math.min(hi, Math.max(lo, cv + d));
      if (nv !== cv) busyRun(function () { return setPlugin(pkg, pk, String(nv)); });
    } else if (action === 'plugin-seg-mode') {
      // 目标档位：同步写入对应降采样/帧率（游戏插件）
      var k = el.getAttribute('data-key');
      var v = el.getAttribute('data-val');
      busyRun(function () {
        var plugin = findPlugin(pkg) || {};
        var chain = api('set-plugin ' + shq(pkg) + ' ' + k + ' ' + shq(v));
        if (plugin.PLUGIN_TYPE !== 'video' && MODE_DEFAULT_DOWN[v] && MODE_DEFAULT_FPS[v]) {
          chain = chain.then(function () {
            return api('set-plugin ' + shq(pkg) + ' BASELINE_DOWNSCALE ' + shq(MODE_DEFAULT_DOWN[v]));
          }).then(function () {
            return api('set-plugin ' + shq(pkg) + ' BASELINE_FPS ' + shq(MODE_DEFAULT_FPS[v]));
          });
        }
        return chain.then(function () {
          toast('已切换 ' + ({ performance: '性能', balanced: '均衡', quality: '画质' }[v] || v) + ' 档位');
          return reload();
        });
      });
    } else if (action === 'plugin-apply') {
      busyRun(function () { return post('apply ' + shq(pkg), '已应用 ' + pkg); });
    } else if (action === 'plugin-revert') {
      busyRun(function () { return post('revert ' + shq(pkg), '已还原 ' + pkg); });
    } else if (action === 'plugin-delete') {
      if (!window.confirm('确定删除插件 ' + pkg + '？将同时还原该游戏已应用的模式。')) return;
      busyRun(function () {
        return api('delete-plugin ' + shq(pkg)).then(function (r) {
          if (!r.ok) { showSheet('删除失败', r.out || r.err || '未知错误'); return; }
          toast('已删除 ' + pkg);
          openPkg = null;
          return reload();
        });
      });
    } else if (action === 'plugin-collect') {
      busyRun(function () {
        return api('collect ' + shq(pkg)).then(function (r) {
          showSheet('截图采集', r.out || r.err || '无输出');
        });
      });
    } else if (action === 'masks-load') {
      var mp = el.getAttribute('data-pkg') || pkg;
      window.__masks = { pkg: mp, loading: true };
      renderHero(state); renderContent();
      api('masks-get ' + shq(mp)).then(function (r) {
        var rows = [];
        var lines = (r.out || '').split(/\r?\n/);
        for (var mi = 0; mi < lines.length; mi++) {
          var ln = lines[mi];
          if (ln.indexOf('MASK=') === 0) {
            var f = ln.slice(5).split('|');
            if (f.length >= 7) rows.push({ name: f[0], x1: f[1], y1: f[2], x2: f[3], y2: f[4], static: f[5], enabled: f[6] });
          }
        }
        window.__masks = { pkg: mp, rows: rows, error: r.ok ? '' : (r.out || r.err || 'ERR') };
        renderHero(state); renderContent();
      });
    } else if (action === 'mask-add') {
      var mp2 = el.getAttribute('data-pkg') || pkg;
      var nm = (document.getElementById('maskNewName') && document.getElementById('maskNewName').value || '').trim().replace(/[^A-Za-z0-9._-]/g, '') || ('mask_' + Date.now());
      var co = (document.getElementById('maskNewCoords') && document.getElementById('maskNewCoords').value || '').replace(/\s+/g, '');
      var cc = co.split(',');
      if (cc.length !== 4) { showSheet('坐标格式', '请输入 x1,y1,x2,y2，例如 0.02,0.02,0.18,0.28'); return; }
      busyRun(function () {
        return api('masks-set ' + shq(mp2) + ' ' + shq(cc[0]) + ' ' + shq(cc[1]) + ' ' + shq(cc[2]) + ' ' + shq(cc[3]) + ' ' + shq(nm) + ' true true').then(function (r) {
          if (!r.ok) { showSheet('添加失败', r.out || r.err || '未知错误'); return; }
          toast('已添加遮罩 ' + nm);
          window.__masks = null;
          openPkg = mp2;
          reload();
        });
      });
    } else if (action === 'mask-del') {
      var mp3 = el.getAttribute('data-pkg') || pkg;
      var nm3 = el.getAttribute('data-name') || '';
      if (!nm3) return;
      busyRun(function () {
        return api('masks-del ' + shq(mp3) + ' ' + shq(nm3)).then(function (r) {
          if (!r.ok) { showSheet('删除失败', r.out || r.err || '未知错误'); return; }
          toast('已删除遮罩 ' + nm3);
          window.__masks = null;
          openPkg = mp3;
          reload();
        });
      });
    } else if (action === 'low-power-on' || action === 'low-power-off') {
      busyRun(function () {
        var on = action === 'low-power-on';
        return api('low-power ' + (on ? 'on' : 'off')).then(function (r) {
          if (!r.ok) { showSheet('操作失败', r.out || r.err || '未知错误'); return; }
          toast(on ? '已切到低功耗配置' : '已恢复原配置');
          reload();
        });
      });
    } else if (action === 'apply-preset') {
      busyRun(function () {
        var plugin = findPlugin(pkg) || {};
        var mode = plugin.TARGET_MODE || 'balanced';
        return api('preset ' + shq(pkg) + ' ' + shq(mode)).then(function (r) {
          if (!r.ok) { showSheet('应用预设失败', r.out || r.err || '未知错误'); return; }
          toast('已应用 ' + mode + ' 预设');
          reload();
        });
      });
    } else if (action === 'open-add') {
      openAddSheet(el.getAttribute('data-type') || 'game');
    } else if (action === 'close-add') {
      closeAddSheet();
    } else if (action === 'scan-packages') {
      busyRun(scanPackages);
    } else if (action === 'create-game') {
      busyRun(function () {
        var p = (document.getElementById('addPkg').value || '').trim();
        var n = (document.getElementById('addName').value || '').trim();
        var dd = document.getElementById('addDown').value;
        var ff = document.getElementById('addFps').value;
        var tt = document.getElementById('addType').value;
        if (!/^[A-Za-z0-9._]+$/.test(p) || p.charAt(0) === '.') {
          showSheet('包名不合法', '请输入类似 com.example.game 的有效包名');
          return;
        }
        return api('new-plugin ' + shq(p) + ' ' + shq(n || p) + ' ' + shq(dd) + ' ' + shq(ff) + ' ' + shq(tt)).then(function (r) {
          if (!r.ok) {
            showSheet('生成失败', r.out || r.err || '未知错误');
          } else {
            closeAddSheet();
            document.getElementById('addPkg').value = '';
            document.getElementById('addName').value = '';
            document.getElementById('pkgPickField').classList.add('hidden');
            toast('已添加 ' + (n || p));
            openPkg = p;
            reload();
          }
        });
      });
    } else if (action === 'videobox-apply') {
      busyRun(function () {
        return api('videobox-apply ' + shq(pkg)).then(function (r) {
          if (!r.ok) { showSheet('加入失败', r.out || r.err || '未知错误'); return; }
          toast('已加入系统视频增强白名单');
          reload();
        });
      });
    } else if (action === 'probe-npu') {
      busyRun(function () {
        return api('probe-npu').then(function (r) {
          showSheet('NPU 只读探测结果', r.out || r.err || '无输出');
        });
      });
    } else if (action === 'bench-npu') {
      busyRun(function () {
        toast('正在运行 NPU 离线跑分…');
        return api('bench').then(function (r) {
          if (!r.ok) { showSheet('跑分失败', r.out || r.err || '未知错误'); return; }
          var body = (r.out || '').replace(/^BENCH_BEGIN\n?/, '').replace(/\n?BENCH_END$/, '');
          showSheet('NPU 离线跑分结果', body || '无输出');
          reload();
        });
      });
    } else if (action === 'refresh-logs') {
      busyRun(function () { return refreshLogs().then(function () { toast('日志已刷新'); }); });
    }
  }

  function handleChange(e) {
    var el = e.target;
    if (!el || !el.getAttribute) return;
    var action = el.getAttribute('data-action');
    if (!action) return;

    if (action === 'module-power') {
      var on = el.checked ? '1' : '0';
      busyRun(function () { return post('toggle-module ' + on, on === '1' ? '模块已启用' : '模块已关闭'); });
    } else if (action === 'global-toggle') {
      var key = el.getAttribute('data-key');
      busyRun(function () { return setGlobal(key, el.checked ? '1' : '0'); });
    } else if (action === 'plugin-toggle') {
      var pkg = el.getAttribute('data-pkg');
      busyRun(function () { return setPlugin(pkg, 'PLUGIN_ENABLED', el.checked ? '1' : '0'); });
    } else if (action === 'plugin-feature') {
      var pkgF = el.getAttribute('data-pkg');
      var keyF = el.getAttribute('data-key');
      busyRun(function () { return setPlugin(pkgF, keyF, el.checked ? '1' : '0'); });
    } else if (action === 'plugin-select') {
      var pkg2 = el.getAttribute('data-pkg');
      var key2 = el.getAttribute('data-key');
      busyRun(function () { return setPlugin(pkg2, key2, el.value); });
    }
  }

  /* ---------- init ---------- */
  document.addEventListener('click', handleClick);
  document.addEventListener('change', handleChange);

  document.getElementById('refreshBtn').addEventListener('click', function () {
    busyRun(function () { return reload().then(function () { toast('已刷新'); }); });
  });
  document.getElementById('sheetClose').addEventListener('click', closeSheet);
  document.getElementById('sheet').addEventListener('click', function (e) {
    if (e.target === this) closeSheet();
  });
  document.getElementById('addSheet').addEventListener('click', function (e) {
    if (e.target === this) closeAddSheet();
  });
  document.getElementById('addPkgList').addEventListener('change', function () {
    if (this.value) {
      document.getElementById('addPkg').value = this.value;
    }
  });
  document.getElementById('addType').addEventListener('change', syncAddTypeFields);

  function init() {
    if (!window.ksu || typeof window.ksu.exec !== 'function') {
      document.getElementById('noKsu').classList.remove('hidden');
    }
    reload().then(function () {
      setLoading(false);
    }).catch(function (e) {
      setLoading(false);
      showSheet('初始化失败', String(e && e.message ? e.message : e));
    });
  }

  if (document.readyState === 'loading') {
    document.addEventListener('DOMContentLoaded', init);
  } else {
    init();
  }
})();
