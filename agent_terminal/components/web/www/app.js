'use strict';

const $ = (id) => document.getElementById(id);

/* 会话失效（接口回 401）就跳登录页 —— 设备重启或改了密码之后会话就没了。
   在这里包一层 fetch，后面所有请求（包括 chat.js 里的）都自动带上这个判断，
   不用每处都写 if (r.status === 401)。 */
const rawFetch = window.fetch.bind(window);
window.fetch = async (...args) => {
  const res = await rawFetch(...args);
  if (res.status === 401) {
    location.href = '/login';
  }
  return res;
};

/* 进设置之前所在的顶层页（live / session / task），设置页的返回箭头用它。 */
let settingsFrom = 'live';

/* 视图定义：tab 是底部导航对应的视图，back 是二级页的返回目标。
   back 可以写成函数 —— 设置页的返回目标是动态的（进设置前在哪儿，返回就回哪儿）。 */
const VIEWS = {
  live: { title: '智能体终端控制台', tab: 'live' },
  session: { title: '智能体终端控制台', tab: 'session' },
  task: { title: '智能体终端控制台', tab: 'task' },
  settings: { title: '设置', back: () => settingsFrom },
  wifi: { title: '网络配置', back: 'settings' },
  llm: { title: '模型配置', back: 'settings' },
  password: { title: '管理密码', back: 'settings' },
  ota: { title: '固件升级', back: 'settings' },
  factory: { title: '恢复出厂设置', back: 'settings' },
};

/* 温度曲线的采样窗口：页面每 2 秒刷新一次，60 个点就是最近两分钟 */
const TEMP_HISTORY_MAX = 60;
const tempHistory = [];

const SESSION_HINTS = {
  待机: '设备空闲，等待唤醒',
  聆听: '正在采集语音',
  思考: '等待智能体回复',
  执行: '正在执行工具',
  播报: '正在播报回复',
  错误: '会话出错',
};

let status = null;
let current = 'live';
/* 继电器请求未回时禁用按钮，避免连点导致状态错乱。 */
let relayBusy = false;

/* ------------------------------------------------------------ 视图切换 */

/* 路由放在 URL hash 里：手机返回键、刷新、深链都走同一条路。 */
function applyView(name) {
  const view = VIEWS[name];
  if (!view) {
    return;
  }
  current = name;

  document.querySelectorAll('.view').forEach((el) => {
    el.hidden = el.dataset.view !== name;
  });

  $('pageTitle').textContent = view.title;
  $('backBtn').classList.toggle('is-off', !view.back);
  /* 二级页已经有返回箭头，右上角的设置入口就收起来，不再重复出现 */
  $('settingsBtn').classList.toggle('is-off', !!view.back);
  /* 模型配置页：右上角换成「测试」按钮，它顶替设置按钮的位置 */
  const onLlm = name === 'llm';
  $('settingsBtn').classList.toggle('is-gone', onLlm);
  $('llmTestBtn').classList.toggle('is-off', !onLlm);
  $('tabbar').hidden = !view.tab;

  document.querySelectorAll('.pill-tab').forEach((el) => {
    el.classList.toggle('is-active', el.dataset.tab === view.tab);
  });

  if (name !== 'wifi') {
    NetScan.closeForm();
  }
  if (name === 'task') {
    refreshTasks();
  }
  if (name === 'settings') {
    refreshAuthState();
    refreshOtaInfo();
  }
  if (name === 'ota') {
    refreshOtaInfo();
  }
  if (name === 'factory') {
    checkRecovery();
  }
}

/**
 * 切换视图。只替换当前这一条历史记录，不往栈里堆。
 * 返回靠 VIEWS 里的 back 目标直接跳转，不吃 history 栈 ——
 * 栈式返回会在「设置 → 网络配置 → 设置」之间来回打转（栈是
 * [#live, #settings, #wifi]，在设置页按返回会退回 #wifi）。
 */
function go(name) {
  if (name === current) {
    return;
  }
  history.replaceState(null, '', '#' + name);
  applyView(name);
}

/** 取视图的返回目标：back 可以是写死的视图名，也可以是函数（动态目标）。 */
function backTarget(view) {
  if (!view || !view.back) {
    return null;
  }
  return typeof view.back === 'function' ? view.back() : view.back;
}

/** 返回上一层：二级页回到它的 back 目标，顶层回实时页。 */
function back() {
  go(backTarget(VIEWS[current]) || 'live');
}

window.addEventListener('hashchange', () => {
  applyView(location.hash.replace('#', '') || 'live');
});

/* ------------------------------------------------------------ 数据刷新 */

/**
 * 模型状态灯：绿=模型可用，红=有问题。
 *
 * 颜色**以设备为准** —— /api/status 每 2 秒带一次设备记着的健康状态
 * （见 components/llm 的 llm_health_get），前端不自己猜。
 * reason 是出问题时的原因，挂在 title 上，鼠标悬停能看到。
 */
function setLed(ok, reason) {
  const led = $('modelLed');
  if (!led) {
    return;
  }
  led.classList.toggle('is-ok', !!ok);
  led.classList.toggle('is-bad', !ok);
  led.title = reason || '';
}

function renderRelay(id, on) {
  const seg = document.querySelector(`.seg[data-relay="${id}"]`);
  if (!seg) {
    return;
  }
  seg.querySelectorAll('.seg-btn').forEach((btn) => {
    btn.classList.toggle('is-active', (btn.dataset.on === '1') === !!on);
  });
}

function render(d) {
  status = d;

  /* 在线卡里的网络信息只留一行：WiFi 名 + 信号强度，如「SELSL -37dBm」 */
  $('netWifi').textContent = d.sta
    ? (d.ssid || '--') + (d.rssi ? ' ' + d.rssi + 'dBm' : '')
    : '--';
  $('tempValue').textContent = d.temp === null ? '--' : d.temp.toFixed(1);
  /* 曲线图：每 2 秒收一个点，保留最近两分钟 */
  if (d.temp !== null) {
    tempHistory.push(d.temp);
    if (tempHistory.length > TEMP_HISTORY_MAX) {
      tempHistory.shift();
    }
  }
  drawTempChart();

  $('heroState').textContent = d.sta ? '在线' : '离线';

  if (!relayBusy) {
    renderRelay(1, d.relay1);
    renderRelay(2, d.relay2);
  }

  /* 会话页不再显示「状态」行，sessionHint 节点也已经不在了 */
  const sessionHint = $('sessionHint');
  if (sessionHint) {
    sessionHint.textContent = SESSION_HINTS[d.state] || '--';
  }

  /* 模型状态灯：设备说能用就是绿的 */
  setLed(d.llm_ok, d.llm_ok ? '' : (d.llm_reason || '模型不可用'));

  /* 任务页橙框右上角：设备自己的时间（跟任务到期时间同一个时钟）。
     板子还没对过时 time 是空串 —— 显示 --:--:--，不显示假时间。 */
  const clock = $('taskClock');
  if (clock) {
    clock.textContent = d.time || '--:--:--';
  }

  $('settingsSsid').textContent = d.sta ? d.ssid || '--' : '--';

  /* 背光亮度：上限由固件给（板上 R15 限流电阻决定的电流上限） */
  const slider = $('blSlider');
  const blMax = typeof d.bl_max === 'number' ? d.bl_max : 100;
  if (slider.max !== String(blMax)) {
    slider.max = blMax;
  }
  /* 用户正拖着滑块时不覆盖他的操作 */
  if (document.activeElement !== slider) {
    const bl = typeof d.bl === 'number' ? d.bl : 0;
    slider.value = bl;
    $('blValue').textContent = bl + '%';
  }
}

/* 板子掉线时明确说出来，不要让满屏 "--" 装成正常。 */
function renderOffline() {
  $('heroState').textContent = '无响应';
  $('netWifi').textContent = '--';
  $('tempValue').textContent = '--';
  const sessionHint = $('sessionHint');
  if (sessionHint) {
    sessionHint.textContent = '设备无响应';
  }
  setLed(false, '设备无响应');
}

/**
 * 画温度曲线。
 *
 * 纵轴按这批点的最小/最大值自适应并留 1℃ 余量；两点挨得太近（温度几乎不变）
 * 时把量程撑到 2℃，否则线会贴在一条边上看着像坏了。
 */
function drawTempChart() {
  const svg = $('tempChart');
  const pts = tempHistory;

  if (pts.length < 2) {
    svg.innerHTML = '<line class="tc-base" x1="0" y1="44" x2="300" y2="44"></line>';
    $('tempMin').textContent = '--';
    $('tempMax').textContent = '--';
    return;
  }

  const W = 300;
  const H = 72;
  const PAD = 4;
  /* 真实数据的最低/最高 —— 用来标注 */
  const dataLo = Math.min.apply(null, pts);
  const dataHi = Math.max.apply(null, pts);
  /* 画图用的量程：温度几乎不变时撑到 2℃，否则线会贴着一条边看着像坏了 */
  let lo = dataLo;
  let hi = dataHi;
  if (hi - lo < 2) {
    const mid = (hi + lo) / 2;
    lo = mid - 1;
    hi = mid + 1;
  }

  const x = (i) => PAD + (i * (W - 2 * PAD)) / (pts.length - 1);
  const y = (v) => H - PAD - ((v - lo) / (hi - lo)) * (H - 2 * PAD);

  const line = pts.map((v, i) => x(i).toFixed(1) + ',' + y(v).toFixed(1)).join(' ');
  const area = 'M' + x(0).toFixed(1) + ',' + (H - PAD) + ' L' + line.split(' ').join(' L') +
               ' L' + x(pts.length - 1).toFixed(1) + ',' + (H - PAD) + ' Z';

  svg.innerHTML =
    '<path class="tc-area" d="' + area + '"></path>' +
    '<polyline class="tc-line" points="' + line + '"></polyline>';

  $('tempMin').textContent = '低 ' + dataLo.toFixed(1) + '℃';
  $('tempMax').textContent = '高 ' + dataHi.toFixed(1) + '℃';
}

async function refresh() {
  try {
    const r = await fetch('/api/status', { cache: 'no-store' });
    if (!r.ok) {
      throw new Error('status ' + r.status);
    }
    render(await r.json());
  } catch (e) {
    renderOffline();
  }
}

/* ------------------------------------------------------------ 操作 */

async function setRelay(id, on) {
  if (relayBusy) {
    return;
  }
  relayBusy = true;
  document.querySelectorAll('.seg-btn').forEach((b) => { b.disabled = true; });
  let ok = true;
  try {
    const r = await fetch('/api/relay', {
      method: 'POST',
      headers: { 'Content-Type': 'application/x-www-form-urlencoded' },
      body: 'id=' + id + '&on=' + (on ? 1 : 0),
    });
    ok = r.ok;
  } catch (e) {
    ok = false;
  }
  document.querySelectorAll('.seg-btn').forEach((b) => { b.disabled = false; });
  relayBusy = false;

  if (!ok) {
    $('wifiMsg').textContent = '控制失败，设备可能已掉线';
    $('wifiMsg').className = 'tip bad';
  }
  refresh();
}

/* ------------------------------------------------------------ 网络配置 */

/** 提交一套凭据去连网。 */
async function connect(ssid, password) {
  const msg = $('wifiMsg');
  msg.className = 'tip';
  msg.textContent = '正在连接…';

  try {
    const r = await fetch('/wifi', {
      method: 'POST',
      headers: { 'Content-Type': 'application/x-www-form-urlencoded' },
      body: 'ssid=' + encodeURIComponent(ssid) + '&password=' + encodeURIComponent(password),
    });
    if (!r.ok) {
      msg.textContent = '提交失败';
      msg.className = 'tip bad';
      return;
    }
  } catch (e) {
    msg.textContent = '提交失败，设备无响应';
    msg.className = 'tip bad';
    return;
  }

  msg.textContent = '已提交，正在连接…';
  msg.className = 'tip ok';
  watchSwitch();
}

/**
 * 换网之后设备的局域网 IP 可能变了，手机还在旧地址上。
 * 轮询到新地址就跳过去；连不上就提示走热点。
 */
async function watchSwitch(tries) {
  try {
    const r = await fetch('/api/status', { cache: 'no-store' });
    const d = await r.json();
    if (d.sta) {
      $('wifiMsg').textContent = '已连接，地址 ' + d.ip;
      $('wifiMsg').className = 'tip ok';
      setTimeout(() => { location.href = 'http://' + d.ip + '/'; }, 900);
      return;
    }
  } catch (e) {
    /* 切换途中连不上是正常的 */
  }

  if (tries <= 0) {
    $('wifiMsg').textContent = '设备已离开当前网络，地址可能已变。连上热点 agent_terminal 打开 10.10.10.10 查看。';
    $('wifiMsg').className = 'tip bad';
    return;
  }
  setTimeout(() => watchSwitch(tries - 1), 1500);
}

/** 取设备上已保存的密码，用来回填到密码框。 */
async function fetchSavedPassword() {
  const r = await fetch('/api/creds', { cache: 'no-store' });
  const d = await r.json();
  return d.password || '';
}

/** 断开当前 WiFi 并清除凭据。 */
async function disconnect() {
  const msg = $('wifiMsg');
  msg.className = 'tip';
  msg.textContent = '正在断开…';
  NetScan.closeForm();

  try {
    const r = await fetch('/wifi/disconnect', { method: 'POST' });
    if (!r.ok) {
      throw new Error('status ' + r.status);
    }
    msg.textContent = '已断开。设备不再自动重连；连上热点 agent_terminal 打开 10.10.10.10 可重新配网。';
  } catch (e) {
    msg.textContent = '断开失败，设备可能已掉线';
    msg.className = 'tip bad';
  }
  refresh();
}

/** 扫附近热点。扫描要占住射频，所以只有用户点了才扫。 */
async function scan() {
  const btn = $('scanBtn');
  btn.disabled = true;
  $('scanState').textContent = '正在扫描…';

  let aps;
  try {
    aps = await NetScan.scan();
  } catch (e) {
    btn.disabled = false;
    $('scanState').textContent = '扫描失败';
    return;
  }

  /* 已经在连的那个热点标成「已连接」，展开的是「取消 / 断开连接」 */
  NetScan.renderAps($('apList'), aps, connect, {
    connectedSsid: status && status.sta ? status.ssid : '',
    onDisconnect: disconnect,
    getPassword: fetchSavedPassword,
  });
  btn.disabled = false;
  $('scanState').textContent = aps.length ? '找到 ' + aps.length + ' 个网络' : '没扫到网络';
}

/* ------------------------------------------------------------ 事件绑定 */

document.querySelectorAll('.pill-tab').forEach((el) => {
  el.addEventListener('click', () => go(el.dataset.tab));
});

$('settingsBtn').addEventListener('click', () => {
  /* 记住是从哪个顶层页进来的，返回箭头要退回那一页 */
  if (VIEWS[current] && VIEWS[current].tab) {
    settingsFrom = current;
  }
  go('settings');
});
$('backBtn').addEventListener('click', back);
$('toWifiBtn').addEventListener('click', () => go('wifi'));
$('toLlmBtn').addEventListener('click', () => go('llm'));
$('toPasswordBtn').addEventListener('click', () => go('password'));
$('logoutBtn').addEventListener('click', () => { location.href = '/logout'; });

/* 密码框的显示 / 隐藏 */
[['pw1', 'pw1Toggle'], ['pw2', 'pw2Toggle']].forEach(([inputId, btnId]) => {
  $(btnId).addEventListener('click', () => {
    const input = $(inputId);
    const show = input.type === 'password';
    input.type = show ? 'text' : 'password';
    $(btnId).textContent = show ? '隐藏' : '显示';
  });
});

$('pwSave').addEventListener('click', savePassword);

document.querySelectorAll('.seg').forEach((seg) => {
  seg.querySelectorAll('.seg-btn').forEach((btn) => {
    btn.addEventListener('click', () => {
      setRelay(Number(seg.dataset.relay), btn.dataset.on === '1');
    });
  });
});

$('scanBtn').addEventListener('click', scan);

/* 背光亮度：拖动时只改数字，松手才发请求（否则一次拖动要发几十个） */
$('blSlider').addEventListener('input', (e) => {
  $('blValue').textContent = e.target.value + '%';
});

$('blSlider').addEventListener('change', async (e) => {
  try {
    const r = await fetch('/api/backlight', {
      method: 'POST',
      headers: { 'Content-Type': 'application/x-www-form-urlencoded' },
      body: 'duty=' + e.target.value,
    });
    if (!r.ok) {
      throw new Error('status ' + r.status);
    }
  } catch (err) {
    $('blValue').textContent = '失败';
  }
});

/* 初始视图：URL 优先，没有 hash 就落在实时页 */
if (!location.hash) {
  history.replaceState(null, '', '#live');
}
applyView(location.hash.replace('#', '') || 'live');
refresh();
setInterval(refresh, 2000);

/* ------------------------------------------------------------ 任务 */

/* 任务标题、来源都是模型写出来的，属于不可信输入 —— 拼进 HTML 前必须转义。 */
function esc(s) {
  return String(s == null ? '' : s).replace(/[&<>"']/g, (c) => ({
    '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;',
  }[c]));
}

/**
 * 任务栏：一个用户需求 = 一张卡片。
 *
 * 卡片上只放「什么时候做」和「做什么」：类型徽章标着「定时 / 条件 / 流程」，
 * 需求里的每个分支（规则）作为卡片里的一行，写成「具体时刻 + 动作」。
 * 不显示用户原话 —— 「一分钟后关闭继电器」这种相对说法看了会犯迷糊。
 *
 * 黄色框（hero-net）在有冲突时改成冲突提示：「⚠️ 1×2、3×4」——
 * 数字是任务栏序号，一眼看出哪两条任务在抢同一个硬件。
 */
/**
 * 一片叶子的文字： （继电器 1、ON、2026-12-10 15:32:00~15:32:01、无条件）
 *
 * 定时叶子有确切的时间区间；条件叶子是「条件成立期间」——
 * 它没有起止时刻，条件满足就一直生效。
 *
 * 结束时刻跟开始同一天时不重复写日期 —— 一行放得下，括号也不会被拆开。
 */
function leafText(l) {
  const val = l.res === '背光' ? (l.value + '%') : (l.value ? 'ON' : 'OFF');
  let when;
  if (l.timed) {
    const t0 = l.t0 || '';
    let t1 = l.t1 || '';
    if (t0 && t1 && t0.slice(0, 10) === t1.slice(0, 10)) {
      t1 = t1.slice(11); /* 同一天：只留时分秒 */
    }
    when = t0 + '~' + t1;
  } else {
    when = '条件成立期间~条件成立期间';
  }
  const cond = l.cond || '无条件';
  return '（' + l.res + '、' + val + '、' + when + '、' + cond + '）';
}

function renderTasks(d) {
  const hero = $('taskHeroTitle');
  const list = $('taskList');
  const note = $('taskHeroNote');
  if (!hero || !list) {
    return;
  }
  /* 冲突的序号集合：用来给打架的卡片加个标记 */
  const clash = new Set();
  (d.conflicts || []).forEach((p) => {
    clash.add(p.a);
    clash.add(p.b);
  });
  const pairs = (d.conflicts || [])
    .map((p) => p.a + '×' + p.b)
    .join('、');

  if (!d.tasks.length) {
    hero.textContent = '暂无任务';
    list.innerHTML = '';
    if (note) {
      note.textContent = '在会话里跟智能体说，它会替你记下';
    }
    return;
  }
  hero.textContent = d.tasks.length + ' 条任务';
  if (note) {
    note.textContent = pairs
      ? '⚠️ 冲突：' + pairs
      : '在会话里跟智能体说，它会替你记下';
    note.classList.toggle('hero-warn', !!pairs);
  }
  list.innerHTML = d.tasks.map((t) => {
    const paused = t.state === '已暂停';
    /* 徽章：类型（定时/条件/流程）+ 生命周期（一次性/循环） */
    const kinds = (t.types || []).slice();
    kinds.push(t.once ? '一次性' : '循环');
    const badges = kinds.map((ty) =>
      '<span class="task-badge task-badge-' + esc(ty) + '">' + esc(ty) + '</span>').join('');
    const rules = (t.rules || []).map((r) => {
      /* 定时/流程有具体时刻；条件任务没有时刻，就显示触发条件 */
      const when = r.due ? r.due : (r.when_text || '');
      /* 循环任务在时刻前面标一下规律（每天一次 / 每30分钟一次） */
      const loop = (r.due && r.period_min > 0)
        ? '<span class="task-loop">' + esc(r.when_text || '') + '</span>'
        : '';
      /* 叶子：这条规则拆到最小时的执行单元。点开才看，默认收起。 */
      const leaves = (r.leaves || []).map((l) =>
        '<li class="task-leaf">' + esc(leafText(l)) + '</li>').join('');
      const leafBox = leaves
        ? '<ul class="task-leaves">' + leaves + '</ul>'
        : '<div class="task-leaves task-leaves-none">（这条不控制任何硬件）</div>';
      return '<li class="task-rule">' + loop
        + '<span class="task-when">' + esc(when) + '</span>'
        + '<span class="task-act">' + esc(r.act_text || r.desc) + '</span>'
        + leafBox + '</li>';
    }).join('');
    return '<div class="task-item' + (clash.has(t.seq) ? ' task-clash' : '') + '" data-toggle="1">'
      + '<div class="task-main">'
      + '<div class="task-title">' + badges
      + '<span class="task-seq">' + (t.seq || 0) + '</span>'
      + '<span class="task-hint">点击查看叶子任务</span></div>'
      + '<ul class="task-rules">' + rules + '</ul>'
      + '</div>'
      + '<div class="task-ops">'
      + '<button class="task-btn" data-op="pause" data-id="' + t.id + '" data-paused="'
      + (paused ? '1' : '0') + '">' + (paused ? '恢复' : '暂停') + '</button>'
      + '<button class="task-btn task-btn-danger" data-op="del" data-id="' + t.id + '">删除</button>'
      + '</div>'
      + '</div>';
  }).join('');
}

async function refreshTasks() {
  try {
    const r = await fetch('/api/tasks', { cache: 'no-store' });
    if (!r.ok) {
      return;
    }
    renderTasks(await r.json());
  } catch (e) {
    /* 板子掉线时页面已经显示「无响应」，这里静默即可 */
  }
}

$('taskList').addEventListener('click', async (e) => {
  const btn = e.target.closest('.task-btn');
  if (!btn) {
    /* 没点在按钮上 → 点卡片主体，展开/收起叶子任务 */
    const item = e.target.closest('.task-item[data-toggle]');
    if (item) {
      item.classList.toggle('task-open');
      const hint = item.querySelector('.task-hint');
      if (hint) {
        hint.textContent = item.classList.contains('task-open')
          ? '收起叶子任务' : '点击查看叶子任务';
      }
    }
    return;
  }
  const id = btn.dataset.id;
  btn.disabled = true;
  try {
    if (btn.dataset.op === 'del') {
      await fetch('/api/task/delete', {
        method: 'POST',
        headers: { 'Content-Type': 'application/x-www-form-urlencoded' },
        body: 'id=' + id,
      });
    } else {
      await fetch('/api/task/pause', {
        method: 'POST',
        headers: { 'Content-Type': 'application/x-www-form-urlencoded' },
        body: 'id=' + id + '&paused=' + (btn.dataset.paused === '1' ? '0' : '1'),
      });
    }
  } catch (err) {
    /* 下面的刷新会显示出实际状态 */
  }
  btn.disabled = false;
  refreshTasks();
});

/* ---------------------------------------------- 长按 BOOT 的恢复通道 */

/**
 * 问一下设备有没有检测到长按 BOOT。
 *
 * 不管当前在哪个视图都查 —— 「在任何界面都能恢复出厂」是硬要求。
 * 查到了就把顶部的全局提示栏亮出来，同时更新设置页和恢复出厂页的状态。
 */
async function checkRecovery() {
  try {
    const r = await fetch('/api/factory-reset', { cache: 'no-store' });
    const d = await r.json();
    const pending = !!d.pending;

    $('recoverBar').hidden = !pending;
    $('settingsFactory').textContent = pending ? '已就绪' : '随时可用';
  } catch (e) {
    /* 设备可能正在重启，问不到就等下一轮 */
  }
}

/**
 * 在全局提示栏和恢复出厂页各显示一条消息。
 *
 * 两个地方都写：用户可能在任意视图上点的按钮，结果得看得见。
 */
function showRecoverMsg(text, ok) {
  const bar = $('recoverMsg');
  bar.textContent = text;
  bar.className = ok ? 'recover-bar-msg ok' : 'recover-bar-msg bad';

  const msg = $('factoryMsg');
  msg.textContent = text;
  msg.className = ok ? 'tip ok' : 'tip bad';
}

/**
 * 执行一次恢复操作。
 *
 * @param {string}  action       cancel / password / factory
 * @param {boolean} needPending  true = 必须先在设备上长按 BOOT（未登录的登录页用）
 *                              false = 已登录，登录本身就是身份证明
 */
async function doRecover(action, needPending) {
  if (action === 'factory' &&
      !confirm('完整恢复出厂会清掉 WiFi 凭据、任务栏、模型 Key 和背光亮度，设备随后重启。确定继续？')) {
    return;
  }

  try {
    const r = await fetch(needPending ? '/api/factory-reset' : '/api/factory-reset/apply', {
      method: 'POST',
      headers: { 'Content-Type': 'application/x-www-form-urlencoded' },
      body: 'action=' + encodeURIComponent(action),
    });
    const d = await r.json();
    if (!d.ok) {
      showRecoverMsg(d.msg || '操作失败', false);
      return;
    }
    if (action === 'factory') {
      showRecoverMsg('恢复出厂中。请松开设备上的 BOOT 键，设备会自动重启。', true);
    } else if (action === 'password') {
      showRecoverMsg('密码已恢复为 123456。', true);
      $('recoverBar').hidden = true;
      /* 口令一改，全部会话作废，这个页面马上会收到 401 被踢到登录页 */
      setTimeout(() => { location.href = '/login'; }, 1200);
    } else {
      $('recoverBar').hidden = true;
    }
  } catch (e) {
    showRecoverMsg('请求失败，请重试', false);
  }
}

$('toFactoryBtn').addEventListener('click', () => go('factory'));
/* 顶部提示栏是「物理长按」触发的，仍然要求 pending */
$('recoverPwdBtn').addEventListener('click', () => doRecover('password', true));
$('recoverFactoryBtn').addEventListener('click', () => doRecover('factory', true));
$('recoverCancelBtn').addEventListener('click', () => doRecover('cancel', true));
/* 设置页里已登录，不用再碰设备 */
$('factoryPwdBtn').addEventListener('click', () => doRecover('password', false));
$('factoryAllBtn').addEventListener('click', () => doRecover('factory', false));

setInterval(checkRecovery, 2000);

/* ------------------------------------------------------------ 登录与密码 */

/**
 * 设置页「管理密码」那一行：显示还在用初始密码，还是已经改过。
 *
 * 初始密码是公开的（123456 谁都猜得到），所以这一行要让人一眼看出该改了。
 */
async function refreshAuthState() {
  try {
    const r = await fetch('/api/auth', { cache: 'no-store' });
    const d = await r.json();
    $('settingsPwd').textContent = d.default_password ? '初始密码' : '已修改';
  } catch (e) {
    $('settingsPwd').textContent = '--';
  }
}

/**
 * 保存新密码。
 *
 * 后端改完会作废全部会话，所以成功后要跳回登录页重新用新口令登录。
 */
async function savePassword() {
  const msg = $('pwMsg');
  const btn = $('pwSave');
  const p1 = $('pw1').value;
  const p2 = $('pw2').value;

  msg.className = 'tip';
  msg.textContent = '';
  if (p1.length < 4) {
    msg.textContent = '新密码至少 4 位';
    msg.className = 'tip bad';
    return;
  }
  if (p1 !== p2) {
    msg.textContent = '两次输入的新密码不一致';
    msg.className = 'tip bad';
    return;
  }

  btn.disabled = true;
  try {
    const r = await fetch('/api/password', {
      method: 'POST',
      headers: { 'Content-Type': 'application/x-www-form-urlencoded' },
      body: 'new1=' + encodeURIComponent(p1),
    });
    const d = await r.json();
    if (!d.ok) {
      btn.disabled = false;
      msg.textContent = d.msg || '修改失败';
      msg.className = 'tip bad';
      return;
    }
    msg.textContent = '已修改，请用新密码重新登录';
    msg.className = 'tip ok';
    $('pw1').value = '';
    $('pw2').value = '';
    setTimeout(() => { location.href = '/login'; }, 1200);
  } catch (e) {
    btn.disabled = false;
    msg.textContent = '请求失败，请重试';
    msg.className = 'tip bad';
  }
}

/* ------------------------------------------------------------ 固件升级 */

/**
 * 拉取固件信息：当前版本、编译时间、运行分区、写入分区。
 *
 * 设置页的「固件升级」那一行也用这个值 —— 显示版本号，
 * 一眼能看出设备上跑的是哪一版。
 */
async function refreshOtaInfo() {
  try {
    const r = await fetch('/api/ota', { cache: 'no-store' });
    const d = await r.json();
    $('otaVersion').textContent = d.version || '--';
    $('otaBuilt').textContent = d.built || '--';
    $('otaRunning').textContent = d.running || '--';
    $('otaNext').textContent = d.next ? `${d.next}（${(d.next_size / 1024 / 1024).toFixed(2)}MB）` : '--';
    $('settingsOta').textContent = d.version || '--';
  } catch (e) {
    $('otaVersion').textContent = '--';
    $('settingsOta').textContent = '--';
  }
}

/**
 * 上传固件。
 *
 * 用 XHR 而不是 fetch —— fetch 拿不到上传进度，
 * 1.2MB 的固件在慢速 WiFi 上要传好几秒，没进度条用户会以为卡死了。
 *
 * @param {File} file 固件文件
 * @returns {Promise} 升级成功 resolve，失败 reject（错误信息在 err.message）
 */
function uploadFirmware(file) {
  return new Promise((resolve, reject) => {
    const xhr = new XMLHttpRequest();
    xhr.open('POST', '/api/ota');
    xhr.setRequestHeader('Content-Type', 'application/octet-stream');

    xhr.upload.onprogress = (e) => {
      if (e.lengthComputable) {
        $('otaBar').value = (e.loaded * 100) / e.total;
      }
    };
    xhr.onload = () => {
      let d = {};
      try {
        d = JSON.parse(xhr.responseText);
      } catch (err) {
        /* 回的不是 JSON（比如 500 错误页），按状态码报错 */
      }
      if (xhr.status === 200 && d.ok) {
        resolve(d);
      } else {
        reject(new Error(d.msg || `升级失败（HTTP ${xhr.status}）`));
      }
    };
    xhr.onerror = () => reject(new Error('上传中断，请重试'));
    xhr.onabort = () => reject(new Error('上传已取消'));

    xhr.send(file);
  });
}

/**
 * 走一遍升级：选文件 → 上传 → 等设备重启。
 */
async function doOta() {
  const msg = $('otaMsg');
  const btn = $('otaUploadBtn');
  const file = $('otaFile').files[0];

  msg.className = 'tip';
  if (!file) {
    msg.textContent = '先选一个固件文件';
    msg.className = 'tip bad';
    return;
  }
  if (!confirm(`确定用「${file.name}」升级设备？升级中别断电。`)) {
    return;
  }

  btn.disabled = true;
  $('otaBar').hidden = false;
  $('otaBar').value = 0;
  msg.textContent = '正在上传…';
  msg.className = 'tip';

  try {
    await uploadFirmware(file);
    $('otaBar').value = 100;
    msg.textContent = '升级成功，设备即将重启…';
    msg.className = 'tip ok';
  } catch (e) {
    btn.disabled = false;
    msg.textContent = e.message || '升级失败，请重试';
    msg.className = 'tip bad';
  }
}

$('toOtaBtn').addEventListener('click', () => go('ota'));
$('otaRefreshBtn').addEventListener('click', refreshOtaInfo);
$('otaUploadBtn').addEventListener('click', doOta);
