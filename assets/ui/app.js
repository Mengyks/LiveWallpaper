/* ============================================================================
   MSLiveWallpaper UI 原型逻辑（运行在 WebView2 中）
   与宿主的 JSON 消息协议见 src/ui_app/ui_app.h 顶部说明。
   ============================================================================ */
(() => {
  'use strict';

  const hasHost = !!(window.chrome && window.chrome.webview);
  const hostSend = (message) => {
    if (hasHost) {
      window.chrome.webview.postMessage(message);
    }
  };

  const CHECK_SVG =
    '<svg viewBox="0 0 16 16" aria-hidden="true"><path d="M2.5 8.5 6 12l7.5-8" fill="none" stroke="currentColor" stroke-width="2.2" stroke-linecap="square"/></svg>';
  const PAUSE_SVG =
    '<svg viewBox="0 0 12 12" aria-hidden="true"><rect x="2" y="1.5" width="3" height="9" fill="currentColor"/><rect x="7" y="1.5" width="3" height="9" fill="currentColor"/></svg>';
  const PLAY_SVG =
    '<svg viewBox="0 0 12 12" aria-hidden="true"><path d="M2.5 1.5 10.5 6l-8 4.5z" fill="currentColor"/></svg>';
  // 收藏星标：蓝色带点彩色的四角星（渐变定义在 index.html 的 #favStarGradient）
  const FAV_STAR_SVG =
    '<svg viewBox="0 0 24 24" aria-hidden="true"><path d="M12 1.6c.95 5.85 4.6 9.5 10.4 10.4-5.8.9-9.45 4.55-10.4 10.4-.95-5.85-4.6-9.5-10.4-10.4C7.4 11.1 11.05 7.45 12 1.6Z" fill="url(#favStarGradient)"/></svg>';
  const DELETE_SVG =
    '<svg viewBox="0 0 16 16" aria-hidden="true"><path d="M3.4 3.4l9.2 9.2M12.6 3.4l-9.2 9.2" fill="none" stroke="currentColor" stroke-width="2.1" stroke-linecap="square"/></svg>';
  const IMAGE_ICON_SVG =
    '<svg viewBox="0 0 24 24" aria-hidden="true"><rect x="3" y="4" width="18" height="16" rx="2.5" fill="none" stroke="currentColor" stroke-width="1.5"/><circle cx="8.5" cy="9.5" r="1.5" fill="currentColor"/><path d="m4 17 4.5-4.5 3.5 3.5 3-2.5L20 17.5" fill="none" stroke="currentColor" stroke-width="1.5" stroke-linejoin="round"/></svg>';
  const SPEAKER_SVG =
    '<svg viewBox="0 0 24 24" aria-hidden="true"><path d="M4 9v6h4l5 4V5L8 9H4Z" fill="currentColor"/><path d="M16 8.5a5 5 0 0 1 0 7M18.5 6a8.5 8.5 0 0 1 0 12" fill="none" stroke="currentColor" stroke-width="1.8" stroke-linecap="round"/></svg>';
  const SPEAKER_MUTED_SVG =
    '<svg viewBox="0 0 24 24" aria-hidden="true"><path d="M4 9v6h4l5 4V5L8 9H4Z" fill="currentColor"/><path d="m16.5 9.5 5 5m0-5-5 5" fill="none" stroke="currentColor" stroke-width="1.8" stroke-linecap="round"/></svg>';

  const FILTERS = [
    { key: 'all', label: '全部' },
    { key: 'image', label: '图片' },
    { key: 'video', label: '视频' },
    { key: 'web', label: 'Web' },
    { key: 'interactive', label: '交互型' },
    { key: 'audio', label: '音频响应' },
  ];

  const PERM_LABELS = {
    pointer: '指针',
    keyboard: '键盘',
    microphone: '麦克风',
    network: '网络',
    'system-audio': '系统音频',
  };

  const state = {
    app: { name: 'MSLiveWallpaper', version: '0.1.0' },
    theme: 'dark',
    current: { appliedId: null, paused: false, volume: 80, muted: false },
    wallpapers: [],
  };

  const ui = {
    selectedId: null,
    search: '',
    sort: 'added',
    sortDir: 'desc',
    page: 1,
    pageSize: 9,
    filters: new Set(['all']),
  };

  const $ = (id) => document.getElementById(id);
  const els = {
    filterList: $('filterList'),
    searchInput: $('searchInput'),
    searchClear: $('searchClear'),
    sortSelect: $('sortSelect'),
    sortDir: $('sortDir'),
    libraryPanel: $('libraryPanel'),
    gridScroll: $('gridScroll'),
    grid: $('grid'),
    dropOverlay: $('dropOverlay'),
    emptyState: $('emptyState'),
    pageInfo: $('pageInfo'),
    pager: $('pager'),
    previewMedia: $('previewMedia'),
    previewMeta: $('previewMeta'),
    previewSettings: $('previewSettings'),
    settingsControls: $('settingsControls'),
    previewActions: $('previewActions'),
    btnApply: $('btnApply'),
    btnCancel: $('btnCancel'),
    currentThumb: $('currentThumb'),
    currentTitle: $('currentTitle'),
    currentStatus: $('currentStatus'),
    btnPause: $('btnPause'),
    pauseGlyph: $('pauseGlyph'),
    volumeSlider: $('volumeSlider'),
    volumeValue: $('volumeValue'),
    btnMute: $('btnMute'),
    muteGlyph: $('muteGlyph'),
    btnSettings: $('btnSettings'),
    btnImport: $('btnImport'),
    settingsModal: $('settingsModal'),
    settingsClose: $('settingsClose'),
    themeSeg: $('themeSeg'),
    fpsSeg: $('fpsSeg'),
    libraryDesc: $('libraryDesc'),
    btnChangeLibrary: $('btnChangeLibrary'),
    btnImportFolder: $('btnImportFolder'),
    btnOpenLibrary: $('btnOpenLibrary'),
    btnRescan: $('btnRescan'),
    btnQuit: $('btnQuit'),
    aboutText: $('aboutText'),
    chkAutostart: $('chkAutostart'),
    autostartState: $('autostartState'),
    contextMenu: $('contextMenu'),
    toastHost: $('toastHost'),
  };

  // 实时预览插槽（右侧“预览壁纸”与底部“当前壁纸”）：
  // 各自独立维护 iframe、暂停状态与属性值同步；真实壁纸的暂停状态不会传进这里。
  const previewSlots = {
    selected: {
      root: els.previewMedia, iframe: null, id: null, item: null,
      overlay: null, toggleBtn: null, pausedTag: null, paused: false, ready: false, valuesKey: '',
    },
    current: {
      root: els.currentThumb, iframe: null, id: null, item: null,
      overlay: null, toggleBtn: null, pausedTag: null, paused: false, ready: false, valuesKey: '',
    },
  };
  let previewsSuspended = false;

  // ---------------------------- 小工具 ----------------------------

  function el(tag, className, text) {
    const node = document.createElement(tag);
    if (className) node.className = className;
    if (text !== undefined && text !== null) node.textContent = text;
    return node;
  }

  function decimalsForStep(step) {
    if (!step || step <= 0) return 2;
    const s = String(step);
    const idx = s.indexOf('.');
    return idx < 0 ? 0 : Math.min(4, s.length - idx - 1);
  }

  function fmtNum(value, step) {
    const n = Number(value);
    if (!Number.isFinite(n)) return String(value);
    return n.toFixed(decimalsForStep(step));
  }

  function findItem(id) {
    return state.wallpapers.find((w) => w.id === id) || null;
  }

  function findSelected() {
    return ui.selectedId ? findItem(ui.selectedId) : null;
  }

  // ---------------------------- 过滤 / 排序 / 分页 ----------------------------

  function matchesFilters(item) {
    if (ui.filters.has('all')) return true;
    return (item.categories || []).some((c) => ui.filters.has(c));
  }

  function visibleItems() {
    const q = ui.search.trim().toLowerCase();
    const list = state.wallpapers.filter((item) => {
      if (!matchesFilters(item)) return false;
      if (!q) return true;
      const haystack = [item.title || '', item.id || '', item.typeLabel || '']
        .join(' ')
        .toLowerCase();
      return haystack.includes(q);
    });
    const dir = ui.sortDir === 'asc' ? 1 : -1;
    list.sort((a, b) => {
      // 收藏的壁纸始终置顶显示（组内仍按当前排序方式排列）
      const favA = a.favorite ? 1 : 0;
      const favB = b.favorite ? 1 : 0;
      if (favA !== favB) return favB - favA;
      let r = 0;
      if (ui.sort === 'name') {
        r = (a.title || '').localeCompare(b.title || '', 'zh-CN');
      } else if (ui.sort === 'type') {
        r =
          (a.typeLabel || '').localeCompare(b.typeLabel || '', 'zh-CN') ||
          (a.title || '').localeCompare(b.title || '', 'zh-CN');
      } else {
        r = (a.addedAt || 0) - (b.addedAt || 0);
      }
      if (r === 0) r = (a.title || '').localeCompare(b.title || '', 'zh-CN');
      return r * dir;
    });
    return list;
  }

  function toggleFilter(key) {
    if (key === 'all') {
      ui.filters = new Set(['all']);
    } else {
      ui.filters.delete('all');
      if (ui.filters.has(key)) ui.filters.delete(key);
      else ui.filters.add(key);
      if (ui.filters.size === 0) ui.filters.add('all');
    }
    ui.page = 1;
    renderFilters();
    renderLibrary(true);
  }

  // ---------------------------- 渲染：过滤栏 ----------------------------

  function renderFilters() {
    els.filterList.replaceChildren();
    for (const def of FILTERS) {
      const count =
        def.key === 'all'
          ? state.wallpapers.length
          : state.wallpapers.filter((i) => (i.categories || []).includes(def.key)).length;
      const active = ui.filters.has(def.key);
      const btn = el('button', 'filter-item' + (active ? ' is-active' : ''));
      btn.type = 'button';
      btn.dataset.filter = def.key;
      btn.setAttribute('aria-pressed', active ? 'true' : 'false');

      btn.appendChild(el('span', 'filter-tag', def.label));
      btn.appendChild(el('span', 'filter-count', String(count)));
      btn.addEventListener('click', () => toggleFilter(def.key));
      els.filterList.appendChild(btn);
    }
  }

  // ---------------------------- 渲染：壁纸网格 / 分页 ----------------------------

  function makePlaceholder(text, mark) {
    const ph = el('div', 'thumb-placeholder');
    ph.appendChild(el('span', 'ph-mark', mark || '◌'));
    ph.appendChild(el('span', '', text));
    return ph;
  }

  function renderLibrary(resetScroll) {
    const all = visibleItems();
    const totalPages = Math.max(1, Math.ceil(all.length / ui.pageSize));
    if (ui.page > totalPages) ui.page = totalPages;
    if (ui.page < 1) ui.page = 1;
    const start = (ui.page - 1) * ui.pageSize;
    const pageItems = all.slice(start, start + ui.pageSize);

    const prevScroll = els.gridScroll.scrollTop;
    els.grid.replaceChildren();

    for (const item of pageItems) {
      const favorite = !!item.favorite;
      const card = el(
        'div',
        'card' + (ui.selectedId === item.id ? ' is-selected' : '') + (favorite ? ' is-favorite' : '')
      );
      card.tabIndex = 0;
      card.dataset.id = item.id;
      card.setAttribute('role', 'button');
      card.setAttribute('aria-pressed', ui.selectedId === item.id ? 'true' : 'false');

      const thumb = el('div', 'card-thumb');
      if (item.thumbStatus === 'ready' && item.thumbUrl) {
        const ph = makePlaceholder('加载中…', '◌');
        thumb.appendChild(ph);
        const img = document.createElement('img');
        img.alt = item.title;
        img.draggable = false;
        img.src = item.thumbUrl;
        img.addEventListener('load', () => ph.remove());
        img.addEventListener('error', () => {
          img.remove();
          ph.replaceChildren();
          ph.appendChild(el('span', 'ph-mark', '!'));
          ph.appendChild(el('span', '', '预览不可用'));
        });
        thumb.appendChild(img);
      } else if (item.thumbStatus === 'error') {
        thumb.appendChild(makePlaceholder('预览不可用', '!'));
      } else {
        thumb.appendChild(makePlaceholder('生成预览中…', '◌'));
      }

      const badges = el('div', 'badges');
      if (state.current.appliedId === item.id) {
        const applied = el('span', 'badge-applied');
        applied.title = '当前应用的壁纸';
        badges.appendChild(applied);
      }
      if (ui.selectedId === item.id) {
        const selected = el('span', 'badge-selected');
        selected.title = '已选中';
        selected.innerHTML = CHECK_SVG;
        badges.appendChild(selected);
      }
      if (badges.childElementCount > 0) thumb.appendChild(badges);
      card.appendChild(thumb);

      // 左上角：收藏四角星（收藏后常显并置顶；未收藏悬停/聚焦显示）
      const favBtn = el('button', 'card-fav' + (favorite ? ' is-favorite' : ''));
      favBtn.type = 'button';
      favBtn.title = favorite ? '取消收藏' : '收藏壁纸（置顶显示）';
      favBtn.setAttribute('aria-label', favBtn.title);
      favBtn.setAttribute('aria-pressed', favorite ? 'true' : 'false');
      favBtn.innerHTML = FAV_STAR_SVG;
      favBtn.addEventListener('click', (e) => {
        e.preventDefault();
        e.stopPropagation();
        hostSend({ type: 'toggleFavorite', id: item.id });
      });
      card.appendChild(favBtn);

      // 右上角：红色删除叉（悬停/聚焦显示；点击后由宿主弹窗确认并物理删除）
      const delBtn = el('button', 'card-delete');
      delBtn.type = 'button';
      delBtn.title = '删除壁纸';
      delBtn.setAttribute('aria-label', '删除壁纸');
      delBtn.innerHTML = DELETE_SVG;
      delBtn.addEventListener('click', (e) => {
        e.preventDefault();
        e.stopPropagation();
        hostSend({ type: 'deleteWallpaper', id: item.id });
      });
      card.appendChild(delBtn);

      // 悬停/聚焦时在预览图底部弹出的半透明黑色名称条（不占用布局空间）
      card.appendChild(el('div', 'card-caption', item.title));

      const choose = () => selectWallpaper(item.id);
      card.addEventListener('click', choose);
      card.addEventListener('keydown', (e) => {
        if (e.target !== card) return;  // 卡片内按钮自身处理按键，不触发选中
        if (e.key === 'Enter' || e.key === ' ') {
          e.preventDefault();
          choose();
        }
      });
      els.grid.appendChild(card);
    }

    els.emptyState.hidden = pageItems.length > 0;

    // 分页：页码按钮 + 省略号
    els.pageInfo.textContent = `第 ${ui.page} / ${totalPages} 页 · 共 ${all.length} 项`;
    els.pager.replaceChildren();
    const addPageButton = (label, targetPage, opts = {}) => {
      const b = el('button', 'page-btn' + (opts.current ? ' is-current' : ''), label);
      b.type = 'button';
      if (opts.disabled) b.disabled = true;
      if (opts.title) b.title = opts.title;
      if (opts.current) b.setAttribute('aria-current', 'page');
      b.addEventListener('click', () => {
        if (opts.disabled || opts.current || typeof targetPage !== 'number') return;
        ui.page = targetPage;
        renderLibrary(true);
      });
      els.pager.appendChild(b);
    };
    addPageButton('‹', ui.page - 1, { disabled: ui.page <= 1, title: '上一页' });
    for (const n of pageNumbers(ui.page, totalPages)) {
      if (n === '…') {
        els.pager.appendChild(el('span', 'page-ellipsis', '…'));
      } else {
        addPageButton(String(n), n, { current: n === ui.page });
      }
    }
    addPageButton('›', ui.page + 1, { disabled: ui.page >= totalPages, title: '下一页' });

    if (resetScroll) {
      els.gridScroll.scrollTop = 0;
    } else if (prevScroll > 0) {
      els.gridScroll.scrollTop = prevScroll;
    }
  }

  function pageNumbers(current, total) {
    if (total <= 7) {
      return Array.from({ length: total }, (_, i) => i + 1);
    }
    const wanted = new Set([1, total, current, current - 1, current + 1]);
    const sorted = [...wanted].filter((n) => n >= 1 && n <= total).sort((a, b) => a - b);
    const out = [];
    for (let i = 0; i < sorted.length; i++) {
      if (i > 0 && sorted[i] - sorted[i - 1] > 1) out.push('…');
      out.push(sorted[i]);
    }
    return out;
  }

  function selectWallpaper(id) {
    if (ui.selectedId === id) return;
    ui.selectedId = id;
    renderLibrary(false);
    renderPreview();
  }

  // ---------------------------- 实时预览（iframe 动图） ----------------------------

  function makePickPlaceholder() {
    const ph = el('div', 'media-placeholder');
    const icon = el('span', 'media-placeholder-icon');
    icon.innerHTML = IMAGE_ICON_SVG;
    ph.appendChild(icon);
    ph.appendChild(el('span', '', '选择壁纸以预览'));
    return ph;
  }

  function makeStaticThumb(item) {
    if (item.thumbStatus === 'ready' && item.thumbUrl) {
      const img = document.createElement('img');
      img.alt = item.title;
      img.draggable = false;
      img.src = item.thumbUrl;
      return img;
    }
    return makePlaceholder(item.thumbStatus === 'error' ? '预览不可用' : '生成预览中…',
                           item.thumbStatus === 'error' ? '!' : '◌');
  }

  function slotValuesKey(item) {
    try {
      return JSON.stringify(item && item.values ? item.values : {});
    } catch (e) {
      return '';
    }
  }

  function currentFpsLimit() {
    const f = state.app && state.app.fpsLimit;
    return typeof f === 'number' && Number.isFinite(f) && f >= 0 ? f : 30;
  }

  function sendSlotMessage(slot, payload) {
    if (!slot || !slot.iframe || !slot.iframe.contentWindow) return;
    try {
      slot.iframe.contentWindow.postMessage({ __lwpPreview: 'down', message: payload }, '*');
    } catch (e) {}
  }

  function sendSlotControl(slot, control) {
    if (!slot || !slot.iframe || !slot.iframe.contentWindow) return;
    try {
      slot.iframe.contentWindow.postMessage({ __lwpPreview: 'down', control }, '*');
    } catch (e) {}
  }

  function sendSlotFps(slot) {
    if (!slot || !slot.iframe || !slot.iframe.contentWindow) return;
    try {
      slot.iframe.contentWindow.postMessage(
        { __lwpPreview: 'down', fpsLimit: currentFpsLimit() },
        '*'
      );
    } catch (e) {}
  }

  function sendAllSlotFps() {
    for (const slot of Object.values(previewSlots)) sendSlotFps(slot);
  }

  function sendSlotValues(slot) {
    if (!slot || !slot.iframe || !slot.item) return;
    const values = slot.item.values && typeof slot.item.values === 'object' ? slot.item.values : {};
    slot.valuesKey = slotValuesKey(slot.item);
    sendSlotMessage(slot, { version: 2, type: 'properties', values });
  }

  function syncPreviewValues(item) {
    if (!item) return;
    for (const slot of Object.values(previewSlots)) {
      if (slot.id === item.id && slot.iframe && slot.item) {
        slot.item = item;
        sendSlotValues(slot);
      }
    }
  }

  function updateSlotOverlay(slot) {
    if (!slot || !slot.overlay || !slot.toggleBtn) return;
    slot.root.classList.toggle('is-paused', !!slot.paused && !!slot.iframe);
    slot.toggleBtn.innerHTML = slot.paused ? PLAY_SVG : PAUSE_SVG;
    slot.toggleBtn.title = slot.paused ? '播放预览' : '暂停预览';
    slot.toggleBtn.setAttribute('aria-label', slot.toggleBtn.title);
  }

  function togglePreviewPause(slot) {
    if (!slot || !slot.iframe) return;
    slot.paused = !slot.paused;
    updateSlotOverlay(slot);
    sendSlotControl(slot, slot.paused ? 'pause' : 'resume');
  }

  function renderLiveSlot(slot, item, kind) {
    const root = slot.root;
    const desiredId = item ? item.id : null;
    if (slot.id !== desiredId) {
      slot.id = desiredId;
      slot.item = item || null;
      slot.iframe = null;
      slot.img = null;
      slot.overlay = null;
      slot.toggleBtn = null;
      slot.pausedTag = null;
      slot.paused = false;
      slot.ready = false;
      slot.valuesKey = '';
      root.replaceChildren();
      root.classList.remove('is-paused');

      if (!item) {
        if (kind === 'current') {
          const ph = el('div', 'media-placeholder small');
          ph.appendChild(el('span', '', '未应用壁纸'));
          root.appendChild(ph);
        } else {
          root.appendChild(makePickPlaceholder());
        }
        return;
      }
      if (!item.previewUrl) {
        root.appendChild(makeStaticThumb(item));
        return;
      }

      // 静态图片 / GIF 动图：直接用 <img> 显示（GIF 原生播放动画，无需 iframe 与暂停覆盖层）
      if (item.previewKind === 'image') {
        const img = document.createElement('img');
        img.className = 'live-frame';
        img.alt = item.title || item.id;
        img.draggable = false;
        img.src = item.previewUrl;
        slot.img = img;
        root.append(img);
        return;
      }

      const iframe = document.createElement('iframe');
      iframe.className = 'live-frame';
      iframe.setAttribute('sandbox', 'allow-scripts allow-same-origin');
      iframe.setAttribute('title', item.title || item.id);
      iframe.tabIndex = -1;
      iframe.addEventListener('load', () => {
        if (slot.iframe !== iframe) return;
        slot.ready = true;
        sendSlotFps(slot);
        sendSlotValues(slot);
        sendSlotControl(slot, previewsSuspended || slot.paused ? 'pause' : 'resume');
      });
      slot.iframe = iframe;

      const tag = el('span', 'live-paused-tag', '已暂停');
      const overlay = el('div', 'live-overlay');
      const btn = el('button', 'live-toggle');
      btn.type = 'button';
      btn.innerHTML = PAUSE_SVG;
      btn.title = '暂停预览';
      btn.addEventListener('click', (e) => {
        e.preventDefault();
        e.stopPropagation();
        togglePreviewPause(slot);
      });
      overlay.appendChild(btn);
      slot.overlay = overlay;
      slot.toggleBtn = btn;
      slot.pausedTag = tag;
      root.append(iframe, tag, overlay);
      iframe.src = item.previewUrl;
      updateSlotOverlay(slot);
      return;
    }

    // 同一壁纸：不重载 iframe，只刷新引用与属性值
    slot.item = item || null;
    if (!item) return;
    if (item.previewKind === 'image') {
      if (!slot.img || slot.img.getAttribute('src') !== item.previewUrl) {
        root.replaceChildren();
        slot.img = null;
        if (item.previewUrl) {
          const img = document.createElement('img');
          img.className = 'live-frame';
          img.alt = item.title || item.id;
          img.draggable = false;
          img.src = item.previewUrl;
          slot.img = img;
          root.append(img);
        } else {
          root.appendChild(makeStaticThumb(item));
        }
      }
      return;
    }
    if (!slot.iframe) {
      root.replaceChildren(makeStaticThumb(item));
      return;
    }
    const key = slotValuesKey(item);
    if (key !== slot.valuesKey) {
      slot.valuesKey = key;
      sendSlotValues(slot);
    }
  }

  function onPreviewMessage(event) {
    const d = event.data;
    if (!d || typeof d !== 'object' || d.__lwpPreview !== 'up') return;
    let slot = null;
    for (const candidate of Object.values(previewSlots)) {
      if (candidate.iframe && candidate.iframe.contentWindow === event.source) {
        slot = candidate;
        break;
      }
    }
    if (!slot) return;
    const msg = d.data;
    if (msg && typeof msg === 'object' && msg.type === 'ready') {
      slot.ready = true;
      sendSlotFps(slot);
      sendSlotValues(slot);
      sendSlotControl(slot, previewsSuspended || slot.paused ? 'pause' : 'resume');
    }
  }

  // ---------------------------- 渲染：右侧预览 / 设置 ----------------------------

  function clearSelection() {
    ui.selectedId = null;
    renderLibrary(false);
    renderPreview();
  }

  function renderPreview() {
    const item = findSelected();
    renderLiveSlot(previewSlots.selected, item, 'selected');
    els.previewMeta.replaceChildren();

    if (!item) {
      els.previewMeta.hidden = true;
      els.previewSettings.hidden = true;
      els.settingsControls.replaceChildren();
      updatePreviewActions();
      return;
    }

    els.previewMeta.hidden = false;
    els.previewMeta.appendChild(el('div', 'preview-title', item.title));
    els.previewMeta.appendChild(el('div', 'preview-id', `${item.id} · ${item.entry}`));
    const chips = el('div', 'chips');
    chips.appendChild(el('span', 'chip chip-type', item.typeLabel || item.type || '未知'));
    const perms = item.permissions || [];
    if (perms.length === 0) {
      chips.appendChild(el('span', 'chip', '无特殊权限'));
    } else {
      for (const p of perms) {
        chips.appendChild(el('span', 'chip chip-perm', PERM_LABELS[p] || p));
      }
    }
    chips.appendChild(
      el('span', 'chip', item.userLibrary ? '用户壁纸库' : '内置壁纸库')
    );
    els.previewMeta.appendChild(chips);

    els.previewSettings.hidden = false;
    renderSettingsControls(item);
    updatePreviewActions();
  }

  function updatePreviewActions() {
    const item = findSelected();
    if (!item) {
      els.previewActions.hidden = true;
      els.btnApply.disabled = true;
      els.btnApply.textContent = '应用';
      els.btnCancel.disabled = true;
      return;
    }
    els.previewActions.hidden = false;
    const isApplied = state.current.appliedId === item.id;
    els.btnApply.disabled = isApplied;
    els.btnApply.textContent = isApplied ? '已应用' : '应用';
    els.btnCancel.disabled = false;
  }

  function focusRenameInput() {
    const input = document.querySelector('.rename-input');
    if (!input) return;
    input.focus();
    input.select();
  }

  function renderSettingsControls(item) {
    const host = els.settingsControls;
    host.replaceChildren();

    // 壁纸名称（重命名）：对内置与用户壁纸都有效，保存为 UI 侧标题覆盖
    const renameRow = el('div', 'prop-row rename-row');
    const renameHead = el('div', 'prop-head');
    renameHead.appendChild(el('span', 'prop-label', '壁纸名称'));
    renameRow.appendChild(renameHead);
    const renameForm = el('div', 'rename-form');
    const renameInput = el('input', 'prop-input rename-input');
    renameInput.type = 'text';
    renameInput.maxLength = 64;
    renameInput.placeholder = '输入新的壁纸名称';
    renameInput.value = item.title || '';
    const renameBtn = el('button', 'btn rename-btn', '重命名');
    renameBtn.type = 'button';
    const submitRename = () => {
      const nextTitle = renameInput.value.trim();
      if (!nextTitle) {
        renameInput.focus();
        return;
      }
      if (nextTitle === item.title) {
        renameInput.blur();
        return;
      }
      hostSend({ type: 'renameWallpaper', id: item.id, title: nextTitle });
    };
    renameBtn.addEventListener('click', submitRename);
    renameInput.addEventListener('keydown', (e) => {
      if (e.key === 'Enter') {
        e.preventDefault();
        submitRename();
      } else if (e.key === 'Escape') {
        renameInput.value = item.title || '';
        renameInput.blur();
      }
    });
    renameForm.append(renameInput, renameBtn);
    renameRow.appendChild(renameForm);
    host.appendChild(renameRow);

    const defs = item.properties || [];
    if (defs.length === 0) {
      host.appendChild(el('div', 'settings-empty', '该壁纸没有可调节的属性'));
      return;
    }
    if (!item.values || typeof item.values !== 'object') item.values = {};
    const values = item.values;

    for (const def of defs) {
      const value = values[def.key] !== undefined ? values[def.key] : def.default;
      const row = el('div', 'prop-row');
      const head = el('div', 'prop-head');
      const labelWrap = el('span', 'prop-label', def.label || def.key);
      labelWrap.appendChild(el('span', 'prop-key', def.key));
      head.appendChild(labelWrap);
      row.appendChild(head);

      const sendValue = (v) => {
        values[def.key] = v;
        hostSend({ type: 'setProperty', wallpaperId: item.id, key: def.key, value: v });
        syncPreviewValues(item);
      };

      if (def.type === 'slider') {
        const valueSpan = el('span', 'prop-value', fmtNum(value, def.step));
        head.appendChild(valueSpan);
        const input = document.createElement('input');
        input.type = 'range';
        input.min = String(def.min);
        input.max = String(def.max);
        input.step = def.step > 0 ? String(def.step) : 'any';
        input.value = String(value);
        input.addEventListener('input', () => {
          const v = parseFloat(input.value);
          if (!Number.isFinite(v)) return;
          valueSpan.textContent = fmtNum(v, def.step);
          sendValue(v);
        });
        row.appendChild(input);
      } else if (def.type === 'color') {
        const hex = typeof value === 'string' ? value : '#ffb347';
        const hexSpan = el('span', 'prop-value', hex.toLowerCase());
        head.appendChild(hexSpan);
        const wrap = el('div', 'color-control');
        const input = document.createElement('input');
        input.type = 'color';
        input.value = /^#[0-9a-fA-F]{6}$/.test(hex) ? hex.toLowerCase() : '#ffb347';
        input.addEventListener('input', () => {
          const v = input.value.toLowerCase();
          hexSpan.textContent = v;
          sendValue(v);
        });
        wrap.appendChild(input);
        wrap.appendChild(el('span', 'prop-key', '点击色块选择颜色'));
        row.appendChild(wrap);
      } else if (def.type === 'dropdown') {
        const select = el('select', 'prop-select');
        const options = def.options || [];
        for (const opt of options) {
          const o = document.createElement('option');
          o.value = opt.value;
          o.textContent = opt.label;
          select.appendChild(o);
        }
        if (value !== undefined && value !== null) select.value = String(value);
        select.addEventListener('change', () => sendValue(select.value));
        row.appendChild(select);
      } else if (def.type === 'checkbox') {
        const label = el('label', 'check-control');
        const input = document.createElement('input');
        input.type = 'checkbox';
        input.checked = !!value;
        const box = el('span', 'check-box');
        box.innerHTML = CHECK_SVG;
        input.addEventListener('change', () => sendValue(input.checked));
        label.appendChild(input);
        label.appendChild(box);
        label.appendChild(el('span', '', def.label || def.key));
        row.appendChild(label);
      } else if (def.type === 'file') {
        const wrap = el('div', 'file-control');
        const input = el('input', 'prop-input');
        input.type = 'text';
        input.readOnly = true;
        input.value = typeof value === 'string' ? value : '';
        input.title = input.value;
        const browse = el('button', 'btn', '浏览…');
        browse.type = 'button';
        browse.addEventListener('click', () => {
          hostSend({ type: 'pickFile', wallpaperId: item.id, key: def.key });
        });
        wrap.appendChild(input);
        wrap.appendChild(browse);
        row.appendChild(wrap);
      } else {
        // text 及未知类型按单行文本处理
        const input = el('input', 'prop-input');
        input.type = 'text';
        input.value = typeof value === 'string' ? value : String(value ?? '');
        input.addEventListener('change', () => sendValue(input.value));
        row.appendChild(input);
      }
      host.appendChild(row);
    }
  }

  // ---------------------------- 渲染：底部当前壁纸 + 快速控制 ----------------------------

  function renderCurrentBar() {
    const cur = state.current || {};
    const item = findItem(cur.appliedId);
    renderLiveSlot(previewSlots.current, item, 'current');

    els.currentTitle.textContent = item ? item.title : '—';
    const volume = cur.volume ?? 80;
    const userPaused = !!cur.paused;
    const playbackPaused = cur.playbackPaused !== undefined ? !!cur.playbackPaused : userPaused;
    const reasons = Array.isArray(cur.reasons) ? cur.reasons : [];
    let status = '未应用壁纸';
    let statusClass = 'current-status';
    if (item) {
      if (playbackPaused) {
        status = userPaused || reasons.includes('user') ? '已暂停' : '已暂停（系统）';
        statusClass += ' is-paused';
      } else {
        status = cur.muted ? '已静音' : '播放中';
      }
      status += ` · 音量 ${volume}%`;
    }
    els.currentStatus.textContent = status;
    els.currentStatus.className = statusClass;

    if (userPaused) {
      els.btnPause.classList.add('is-active');
      els.pauseGlyph.innerHTML = PLAY_SVG;
      els.btnPause.title = '继续壁纸';
      els.btnPause.setAttribute('aria-label', '继续壁纸');
    } else {
      els.btnPause.classList.remove('is-active');
      els.pauseGlyph.innerHTML = PAUSE_SVG;
      els.btnPause.title = '暂停壁纸';
      els.btnPause.setAttribute('aria-label', '暂停壁纸');
    }

    if (Number(els.volumeSlider.value) !== Number(volume)) {
      els.volumeSlider.value = String(volume);
    }
    els.volumeValue.textContent = `${volume}%`;

    if (cur.muted) {
      els.btnMute.classList.add('is-active');
      els.muteGlyph.innerHTML = SPEAKER_MUTED_SVG;
      els.btnMute.title = '取消静音';
      els.btnMute.setAttribute('aria-label', '取消静音');
    } else {
      els.btnMute.classList.remove('is-active');
      els.muteGlyph.innerHTML = SPEAKER_SVG;
      els.btnMute.title = '静音';
      els.btnMute.setAttribute('aria-label', '静音');
    }
  }

  // ---------------------------- 应用内右键菜单 ----------------------------

  function hideContextMenu() {
    els.contextMenu.hidden = true;
    els.contextMenu.replaceChildren();
  }

  function openContextMenu(x, y, items) {
    const menu = els.contextMenu;
    menu.replaceChildren();
    for (const item of items) {
      if (item.separator) {
        menu.appendChild(el('div', 'context-menu-sep'));
        continue;
      }
      const btn = el('button', 'context-menu-item', item.label);
      btn.type = 'button';
      if (item.disabled) btn.disabled = true;
      btn.addEventListener('click', (e) => {
        e.preventDefault();
        e.stopPropagation();
        hideContextMenu();
        if (!item.disabled && item.action) item.action();
      });
      menu.appendChild(btn);
    }
    menu.hidden = false;
    const rect = menu.getBoundingClientRect();
    const maxX = Math.max(4, window.innerWidth - rect.width - 4);
    const maxY = Math.max(4, window.innerHeight - rect.height - 4);
    menu.style.left = `${Math.max(4, Math.min(x, maxX))}px`;
    menu.style.top = `${Math.max(4, Math.min(y, maxY))}px`;
  }

  function onAppContextMenu(e) {
    hideContextMenu();
    const target = e.target;
    // 输入框/下拉框保持浏览器默认行为（宿主已禁用原生菜单，这里不拦截）
    if (target && target.closest && target.closest('input, textarea, select')) {
      return;
    }
    e.preventDefault();
    const card = target && target.closest ? target.closest('.card') : null;
    if (card && card.dataset.id) {
      const item = findItem(card.dataset.id);
      if (item) {
        const isApplied = state.current.appliedId === item.id;
        const isSelected = ui.selectedId === item.id;
        const items = [
          {
            label: isApplied ? '已应用' : '应用壁纸',
            disabled: isApplied,
            action: () => {
              selectWallpaper(item.id);
              hostSend({ type: 'applyWallpaper', id: item.id });
            },
          },
          {
            label: '重命名壁纸',
            action: () => {
              selectWallpaper(item.id);
              setTimeout(focusRenameInput, 0);
            },
          },
          {
            label: '取消选择',
            disabled: !isSelected,
            action: () => clearSelection(),
          },
          { separator: true },
          { label: '刷新壁纸库', action: () => hostSend({ type: 'rescan' }) },
        ];
        openContextMenu(e.clientX, e.clientY, items);
        return;
      }
    }
    openContextMenu(e.clientX, e.clientY, [
      { label: '刷新壁纸库', action: () => hostSend({ type: 'rescan' }) },
      { label: '打开设置', action: () => openSettings() },
      { separator: true },
      { label: '隐藏到托盘', action: () => hostSend({ type: 'hideToTray' }) },
      { label: '退出程序', action: () => hostSend({ type: 'quit' }) },
    ]);
  }

  // ---------------------------- 主题 / 设置弹窗 / Toast ----------------------------

  function applyTheme(theme) {
    const next = theme === 'light' ? 'light' : 'dark';
    state.theme = next;
    document.documentElement.dataset.theme = next;
    for (const btn of els.themeSeg.querySelectorAll('button')) {
      btn.classList.toggle('is-active', btn.dataset.theme === next);
    }
  }

  function openSettings() {
    els.settingsModal.hidden = false;
  }

  function closeSettings() {
    els.settingsModal.hidden = true;
  }

  function showToast(message, level) {
    if (!message) return;
    const toast = el('div', 'toast' + (level === 'error' ? ' is-error' : ''), message);
    els.toastHost.appendChild(toast);
    while (els.toastHost.childElementCount > 4) {
      els.toastHost.firstElementChild.remove();
    }
    setTimeout(() => {
      toast.classList.add('is-leaving');
      setTimeout(() => toast.remove(), 220);
    }, 3200);
  }

  // ---------------------------- 宿主消息 ----------------------------

  function applyState(next) {
    if (!next || typeof next !== 'object') return;
    if (next.app && typeof next.app === 'object') state.app = next.app;
    state.theme = next.theme === 'light' ? 'light' : 'dark';
    state.current = Object.assign(
      { appliedId: null, paused: false, playbackPaused: false, reasons: [], volume: 80, muted: false },
      next.current || {}
    );
    state.wallpapers = Array.isArray(next.wallpapers) ? next.wallpapers : [];
    if (ui.selectedId && !findItem(ui.selectedId)) ui.selectedId = null;

    const app = state.app || {};
    els.libraryDesc.textContent =
      `壁纸包存储位置（导入）：${app.userWallpapers || '—'}\n内置示例库：${app.builtinWallpapers || '—'}`;
    els.aboutText.textContent = `${app.name || 'MSLiveWallpaper'} ${app.version || ''} · 实时预览 + 桌面壁纸引擎`;
    els.chkAutostart.checked = !!app.autostart;
    els.autostartState.textContent = app.autostart ? '已开启' : '已关闭';
    const fpsLimit = currentFpsLimit();
    for (const btn of els.fpsSeg.querySelectorAll('button[data-fps]')) {
      btn.classList.toggle('is-active', Number(btn.dataset.fps) === fpsLimit);
    }

    applyTheme(state.theme);
    renderFilters();
    renderLibrary(false);
    renderPreview();
    renderCurrentBar();
    sendAllSlotFps();
  }

  function applyCurrent(next) {
    if (!next || typeof next !== 'object') return;
    const previousApplied = state.current.appliedId;
    state.current = Object.assign({}, state.current, next);
    const appliedChanged = previousApplied !== state.current.appliedId;
    if (appliedChanged) {
      renderLibrary(false);
      renderPreview();
    } else {
      updatePreviewActions();
    }
    renderCurrentBar();
  }

  function applyThumbnail(id, status, url) {
    const item = findItem(id);
    if (!item) return;
    item.thumbStatus = status || 'error';
    item.thumbUrl = status === 'ready' && url ? url : null;
    renderLibrary(false);
    if (ui.selectedId === id) renderPreview();
    renderCurrentBar();
  }

  function applyValues(wallpaperId, values) {
    const item = findItem(wallpaperId);
    if (!item) return;
    item.values = values && typeof values === 'object' ? values : {};
    if (ui.selectedId === wallpaperId) {
      renderSettingsControls(item);
    }
    syncPreviewValues(item);
  }

  function handleHostMessage(msg) {
    if (!msg || typeof msg !== 'object') return;
    switch (msg.type) {
      case 'state':
        applyState(msg.state);
        break;
      case 'current':
        applyCurrent(msg.current);
        break;
      case 'theme':
        applyTheme(msg.theme);
        break;
      case 'thumbnail':
        applyThumbnail(msg.id, msg.status, msg.url);
        break;
      case 'values':
        applyValues(msg.wallpaperId, msg.values);
        break;
      case 'toast':
        showToast(msg.message, msg.level);
        break;
      case 'openSettings':
        openSettings();
        break;
      case 'hostVisibility': {
        previewsSuspended = !msg.visible;
        for (const slot of Object.values(previewSlots)) {
          if (slot.iframe) {
            sendSlotControl(slot, previewsSuspended || slot.paused ? 'pause' : 'resume');
          }
        }
        break;
      }
      default:
        break;
    }
  }

  // ---------------------------- 拖放导入（文件拖到壁纸区） ----------------------------

  let dropDepth = 0;

  function dragHasFiles(e) {
    const dt = e && e.dataTransfer;
    if (!dt || !dt.types) return false;
    try {
      return Array.from(dt.types).includes('Files');
    } catch (err) {
      return false;
    }
  }

  function setDropVisual(active) {
    if (els.libraryPanel) els.libraryPanel.classList.toggle('is-drop-target', active);
    if (els.dropOverlay) els.dropOverlay.hidden = !active;
  }

  function handleDroppedFiles(files) {
    const list = files ? Array.from(files) : [];
    if (list.length === 0) {
      showToast('未检测到可导入的文件', 'error');
      return;
    }
    if (
      !hasHost ||
      !window.chrome.webview ||
      typeof window.chrome.webview.postMessageWithAdditionalObjects !== 'function'
    ) {
      showToast('当前 WebView2 环境不支持拖放导入，请点击「导入」选择文件', 'error');
      return;
    }
    try {
      // FileList 作为 additionalObjects 传入；宿主通过 ICoreWebView2File 读取真实本地路径后导入
      window.chrome.webview.postMessageWithAdditionalObjects({ type: 'importDroppedFiles' }, files);
    } catch (err) {
      showToast('拖放导入失败：' + (err && err.message ? err.message : String(err)), 'error');
    }
  }

  function bindDropImport() {
    const panel = els.libraryPanel;
    if (!panel) return;
    panel.addEventListener('dragenter', (e) => {
      if (!dragHasFiles(e)) return;
      e.preventDefault();
      dropDepth += 1;
      setDropVisual(true);
    });
    panel.addEventListener('dragover', (e) => {
      if (!dragHasFiles(e)) return;
      e.preventDefault();
      if (e.dataTransfer) e.dataTransfer.dropEffect = 'copy';
    });
    panel.addEventListener('dragleave', (e) => {
      if (!dragHasFiles(e)) return;
      dropDepth = Math.max(0, dropDepth - 1);
      if (dropDepth === 0) setDropVisual(false);
    });
    panel.addEventListener('drop', (e) => {
      if (!dragHasFiles(e)) return;
      e.preventDefault();
      e.stopPropagation();
      dropDepth = 0;
      setDropVisual(false);
      handleDroppedFiles(e.dataTransfer ? e.dataTransfer.files : null);
    });
    // 拖到壁纸区外时也阻止 WebView2 默认打开/导航到被拖入的文件
    window.addEventListener('dragover', (e) => {
      if (dragHasFiles(e)) e.preventDefault();
    });
    window.addEventListener('drop', (e) => {
      if (!dragHasFiles(e)) return;
      e.preventDefault();
      dropDepth = 0;
      setDropVisual(false);
    });
  }

  // ---------------------------- 事件绑定 ----------------------------

  function bindEvents() {
    els.btnSettings.addEventListener('click', openSettings);

    els.btnImport.addEventListener('click', () => {
      hostSend({ type: 'importWallpaper' });
    });

    els.settingsClose.addEventListener('click', closeSettings);
    els.settingsModal.addEventListener('mousedown', (e) => {
      if (e.target === els.settingsModal) closeSettings();
    });

    els.themeSeg.addEventListener('click', (e) => {
      const btn = e.target.closest('button[data-theme]');
      if (!btn) return;
      const theme = btn.dataset.theme;
      applyTheme(theme);
      hostSend({ type: 'setTheme', theme });
    });

    els.fpsSeg.addEventListener('click', (e) => {
      const btn = e.target.closest('button[data-fps]');
      if (!btn) return;
      const fps = Number(btn.dataset.fps);
      if (!Number.isFinite(fps) || fps < 0) return;
      if (!state.app || typeof state.app !== 'object') state.app = {};
      state.app.fpsLimit = fps;
      for (const b of els.fpsSeg.querySelectorAll('button[data-fps]')) {
        b.classList.toggle('is-active', Number(b.dataset.fps) === fps);
      }
      sendAllSlotFps();
      hostSend({ type: 'setFpsLimit', fps });
    });

    els.chkAutostart.addEventListener('change', () => {
      hostSend({ type: 'setAutostart', enabled: !!els.chkAutostart.checked });
    });

    els.btnChangeLibrary.addEventListener('click', () => {
      hostSend({ type: 'changeLibraryDir' });
    });
    els.btnImportFolder.addEventListener('click', () => {
      hostSend({ type: 'importWallpaperFolder' });
    });
    els.btnOpenLibrary.addEventListener('click', () => {
      hostSend({ type: 'openLibraryFolder' });
    });
    els.btnRescan.addEventListener('click', () => {
      hostSend({ type: 'rescan' });
    });
    els.btnQuit.addEventListener('click', () => {
      hostSend({ type: 'quit' });
    });

    els.searchInput.addEventListener('input', () => {
      ui.search = els.searchInput.value;
      els.searchClear.hidden = ui.search.length === 0;
      ui.page = 1;
      renderLibrary(true);
    });
    els.searchClear.addEventListener('click', () => {
      els.searchInput.value = '';
      ui.search = '';
      els.searchClear.hidden = true;
      ui.page = 1;
      renderLibrary(true);
      els.searchInput.focus();
    });

    els.sortSelect.addEventListener('change', () => {
      ui.sort = els.sortSelect.value;
      ui.page = 1;
      renderLibrary(true);
    });
    els.sortDir.addEventListener('click', () => {
      ui.sortDir = ui.sortDir === 'asc' ? 'desc' : 'asc';
      els.sortDir.textContent = ui.sortDir === 'asc' ? '↑' : '↓';
      els.sortDir.title = ui.sortDir === 'asc' ? '当前升序，点击切换降序' : '当前降序，点击切换升序';
      renderLibrary(true);
    });

    els.btnApply.addEventListener('click', () => {
      if (!ui.selectedId) return;
      hostSend({ type: 'applyWallpaper', id: ui.selectedId });
    });
    els.btnCancel.addEventListener('click', clearSelection);

    els.btnPause.addEventListener('click', () => {
      hostSend({ type: 'setPaused', paused: !state.current.paused });
    });
    els.btnMute.addEventListener('click', () => {
      hostSend({ type: 'setMuted', muted: !state.current.muted });
    });
    els.volumeSlider.addEventListener('input', () => {
      const v = Math.max(0, Math.min(100, Math.round(Number(els.volumeSlider.value))));
      state.current.volume = v;
      renderCurrentBar();
      hostSend({ type: 'setVolume', volume: v });
    });

    window.addEventListener('keydown', (e) => {
      if (e.key === 'Escape') {
        hideContextMenu();
        if (!els.settingsModal.hidden) closeSettings();
      }
    });
    window.addEventListener('message', onPreviewMessage);
    window.addEventListener('contextmenu', onAppContextMenu);
    window.addEventListener('mousedown', (e) => {
      if (!els.contextMenu.hidden && !els.contextMenu.contains(e.target)) {
        hideContextMenu();
      }
    });
    window.addEventListener('blur', hideContextMenu);
    window.addEventListener('resize', hideContextMenu);
    els.gridScroll.addEventListener('scroll', hideContextMenu);
    bindDropImport();
  }

  // ---------------------------- 初始化 ----------------------------

  function init() {
    applyTheme(state.theme);
    bindEvents();
    renderFilters();
    renderLibrary(true);
    renderPreview();
    renderCurrentBar();

    if (hasHost) {
      window.chrome.webview.addEventListener('message', (event) => {
        handleHostMessage(event.data);
      });
      hostSend({ type: 'ready' });
    } else {
      showToast('未检测到 MSLiveWallpaper 宿主环境，请通过 MSLiveWallpaper.exe 打开', 'error');
    }
  }

  init();
})();
