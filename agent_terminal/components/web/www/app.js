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

const stack = ['live'];
let status = null;
/* 继电器请求未回时禁用按钮，避免连点导致状态错乱。 */
let relayBusy = false;

/* ------------------------------------------------------------ 视图切换 */

function show(name) {
  const view = VIEWS[name];
  document.querySelectorAll('.view').forEach((el) => {
    el.hidden = el.dataset.view !== name;
  });

  $('pageTitle').textContent = view.title;
  $('backBtn').hidden = !view.back;
  $('tabbar').hidden = !view.tab;

  document.querySelectorAll('.pill-tab').forEach((el) => {
    el.classList.toggle('is-active', el.dataset.tab === view.tab);
  });
}

function go(name) {
  if (stack[stack.length - 1] === name) {
    return;
  }
  stack.push(name);
  show(name);
}

function back() {
  if (stack.length > 1) {
    stack.pop();
  }
  show(stack[stack.length - 1]);
}

/* ------------------------------------------------------------ 数据刷新 */

function renderNet(prefix, d) {
  $(prefix + 'Ssid').textContent = d.sta ? d.ssid || '--' : '--';
  $(prefix + 'Rssi').textContent = d.rssi ? d.rssi + ' dBm' : '--';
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

  renderNet('net', d);
  $('netAp').textContent = d.ap_ssid + ' / ' + d.ap_ip;
  $('tempValue').textContent = d.temp === null ? '--' : d.temp;

  $('heroState').textContent = d.sta ? '在线' : '离线';
  $('heroIp').textContent = d.sta ? d.ip || '--' : '未连接 WiFi';

  if (!relayBusy) {
    renderRelay(1, d.relay1);
    renderRelay(2, d.relay2);
  }

  $('sessionBadge').textContent = d.state || '--';
  $('sessionHint').textContent = SESSION_HINTS[d.state] || '';

  $('settingsSsid').textContent = d.sta ? d.ssid || '--' : '--';
  $('wifiState').textContent = d.sta ? '已连接' : '未连接';
  $('wifiSsid').textContent = d.sta ? d.ssid || '--' : '--';
  $('wifiIp').textContent = d.sta ? d.ip || '--' : '--';
  $('wifiRssi').textContent = d.rssi ? d.rssi + ' dBm' : '--';
}

async function refresh() {
  try {
    const r = await fetch('/api/status', { cache: 'no-store' });
    render(await r.json());
  } catch (e) {
    /* 板子掉线时保持上一次数据，不清空界面 */
  }
}

/* ------------------------------------------------------------ 操作 */

async function setRelay(id, on) {
  if (relayBusy) {
    return;
  }
  relayBusy = true;
  document.querySelectorAll('.seg-btn').forEach((b) => { b.disabled = true; });
  try {
    await fetch('/api/relay', {
      method: 'POST',
      headers: { 'Content-Type': 'application/x-www-form-urlencoded' },
      body: 'id=' + id + '&on=' + (on ? 1 : 0),
    });
  } catch (e) {
    /* 失败时下一轮轮询会纠正显示 */
  }
  document.querySelectorAll('.seg-btn').forEach((b) => { b.disabled = false; });
  relayBusy = false;
  refresh();
}

/* ------------------------------------------------------------ 事件绑定 */

document.querySelectorAll('.pill-tab').forEach((el) => {
  el.addEventListener('click', () => {
    stack.length = 1;
    stack[0] = el.dataset.tab;
    show(el.dataset.tab);
  });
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

$('newTaskBtn').addEventListener('click', () => alert('任务功能待接入'));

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
    msg.textContent = await r.text();
    msg.className = 'tip ' + (r.ok ? 'ok' : 'bad');
  } catch (err) {
    msg.textContent = '提交失败';
    msg.className = 'tip bad';
  }
  setTimeout(refresh, 1500);
});

show('live');
refresh();
setInterval(refresh, 2000);
