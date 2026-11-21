'use strict';

const $ = (id) => document.getElementById(id);

/* 视图定义：tab 是底部导航对应的视图，back 是二级页的返回目标。 */
const VIEWS = {
  live: { title: '智能体终端控制台', tab: 'live' },
  session: { title: '智能体终端控制台', tab: 'session' },
  task: { title: '智能体终端控制台', tab: 'task' },
  settings: { title: '设置', back: 'live' },
  wifi: { title: '网络配置', back: 'settings' },
};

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
  $('tabbar').hidden = !view.tab;

  document.querySelectorAll('.pill-tab').forEach((el) => {
    el.classList.toggle('is-active', el.dataset.tab === view.tab);
  });
}

function go(name) {
  if (name === current) {
    return;
  }
  location.hash = name;
}

function back() {
  if (history.length > 1) {
    history.back();
  } else {
    location.hash = 'live';
  }
}

window.addEventListener('hashchange', () => {
  applyView(location.hash.replace('#', '') || 'live');
});

/* ------------------------------------------------------------ 数据刷新 */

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

  $('netSsid').textContent = d.sta ? d.ssid || '--' : '--';
  $('netIp').textContent = d.sta ? d.ip || '--' : '--';
  $('netRssi').textContent = d.rssi ? d.rssi + ' dBm' : '--';
  $('netAp').textContent = d.ap_ssid + ' / ' + d.ap_ip;
  $('tempValue').textContent = d.temp === null ? '--' : d.temp;

  $('heroState').textContent = d.sta ? '在线' : '离线';

  if (!relayBusy) {
    renderRelay(1, d.relay1);
    renderRelay(2, d.relay2);
  }

  $('sessionState').textContent = d.state || '--';
  $('sessionHint').textContent = SESSION_HINTS[d.state] || '--';

  $('settingsSsid').textContent = d.sta ? d.ssid || '--' : '--';
  $('wifiState').textContent = d.sta ? '已连接' : '未连接';
  $('wifiSsid').textContent = d.sta ? d.ssid || '--' : '--';
  $('wifiIp').textContent = d.sta ? d.ip || '--' : '--';
  $('wifiRssi').textContent = d.rssi ? d.rssi + ' dBm' : '--';
}

/* 板子掉线时明确说出来，不要让满屏 "--" 装成正常。 */
function renderOffline() {
  $('heroState').textContent = '无响应';
  $('netSsid').textContent = '--';
  $('netIp').textContent = '--';
  $('netRssi').textContent = '--';
  $('tempValue').textContent = '--';
  $('sessionState').textContent = '--';
  $('sessionHint').textContent = '设备无响应';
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

/* ------------------------------------------------------------ 事件绑定 */

document.querySelectorAll('.pill-tab').forEach((el) => {
  el.addEventListener('click', () => go(el.dataset.tab));
});

$('settingsBtn').addEventListener('click', () => go('settings'));
$('backBtn').addEventListener('click', back);
$('toWifiBtn').addEventListener('click', () => go('wifi'));

document.querySelectorAll('.seg').forEach((seg) => {
  seg.querySelectorAll('.seg-btn').forEach((btn) => {
    btn.addEventListener('click', () => {
      setRelay(Number(seg.dataset.relay), btn.dataset.on === '1');
    });
  });
});

$('wifiForm').addEventListener('submit', async (e) => {
  e.preventDefault();
  const body = new URLSearchParams(new FormData(e.target));
  const msg = $('wifiMsg');
  msg.className = 'tip';
  msg.textContent = '正在连接…';
  try {
    const r = await fetch('/wifi', {
      method: 'POST',
      headers: { 'Content-Type': 'application/x-www-form-urlencoded' },
      body: body,
    });
    if (r.ok) {
      msg.textContent = '已提交，正在连接…';
      msg.className = 'tip ok';
    } else {
      msg.textContent = '提交失败';
      msg.className = 'tip bad';
    }
  } catch (err) {
    msg.textContent = '提交失败，设备无响应';
    msg.className = 'tip bad';
  }
  setTimeout(refresh, 1500);
});

/* 初始视图：URL 优先，没有 hash 就落在实时页 */
if (!location.hash) {
  history.replaceState(null, '', '#live');
}
applyView(location.hash.replace('#', '') || 'live');
refresh();
setInterval(refresh, 2000);
