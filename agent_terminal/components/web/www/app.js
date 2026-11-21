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
/* 继电器开关请求未回时暂停状态回填，避免把用户刚拨动的开关弹回去。 */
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

  document.querySelectorAll('.tab').forEach((el) => {
    el.classList.toggle('active', el.dataset.tab === view.tab);
  });

  if (name === 'wifi') {
    $('wifiSsid').textContent = status ? status.ssid || '--' : '--';
  }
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
  const state = $('netState');
  const connected = d.sta;
  state.textContent = connected ? '已连接' : '未连接';
  state.className = 'row-v ' + (connected ? 'ok' : 'off');
  $(prefix + 'Ssid').textContent = connected ? d.ssid || '--' : '--';
  $(prefix + 'Ip').textContent = connected ? d.ip || '--' : '--';
  $(prefix + 'Rssi').textContent = d.rssi ? d.rssi + ' dBm' : '--';
}

function render(d) {
  status = d;

  renderNet('net', d);
  $('netAp').textContent = d.ap_ssid + ' / ' + d.ap_ip;
  $('tempValue').textContent = d.temp === null ? '--' : d.temp;

  if (!relayBusy) {
    $('relay1').checked = !!d.relay1;
    $('relay2').checked = !!d.relay2;
  }

  const badge = $('sessionBadge');
  badge.textContent = d.state || '--';
  badge.className = 'badge' + (d.state === '错误' ? ' err' : (d.state === '待机' ? '' : ' busy'));
  $('sessionHint').textContent = SESSION_HINTS[d.state] || '';

  $('settingsSsid').textContent = d.sta ? d.ssid || '--' : '--';
  $('wifiState').textContent = d.sta ? '已连接' : '未连接';
  $('wifiState').className = 'row-v ' + (d.sta ? 'ok' : 'off');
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
  relayBusy = true;
  try {
    await fetch('/api/relay', {
      method: 'POST',
      headers: { 'Content-Type': 'application/x-www-form-urlencoded' },
      body: 'id=' + id + '&on=' + (on ? 1 : 0),
    });
  } catch (e) {
    /* 失败时下一轮轮询会纠正显示 */
  }
  relayBusy = false;
  refresh();
}

/* ------------------------------------------------------------ 事件绑定 */

document.querySelectorAll('.tab').forEach((el) => {
  el.addEventListener('click', () => {
    stack.length = 1;
    stack[0] = el.dataset.tab;
    show(el.dataset.tab);
  });
});

$('settingsBtn').addEventListener('click', () => go('settings'));
$('backBtn').addEventListener('click', back);
$('toWifiBtn').addEventListener('click', () => go('wifi'));

$('relay1').addEventListener('change', (e) => setRelay(1, e.target.checked));
$('relay2').addEventListener('change', (e) => setRelay(2, e.target.checked));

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
