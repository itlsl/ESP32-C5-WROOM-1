'use strict';

const $ = (id) => document.getElementById(id);

/* ------------------------------------------------------------ 提示 */

function tip(text, kind) {
  const el = $('tip');
  el.textContent = text;
  el.className = 'note' + (kind ? ' ' + kind : '');
}

/* ------------------------------------------------------------ 扫描 */

async function scan() {
  $('scanBtn').disabled = true;
  $('scanState').textContent = '正在扫描…';
  tip('');

  let aps;
  try {
    aps = await NetScan.scan();
  } catch (e) {
    $('scanBtn').disabled = false;
    $('scanState').textContent = '扫描失败';
    return;
  }

  NetScan.renderAps($('apList'), aps, submit);
  $('scanBtn').disabled = false;
  $('scanState').textContent = aps.length ? '找到 ' + aps.length + ' 个网络' : '没扫到网络';
}

/* ------------------------------------------------------------ 提交与等待 */

async function submit(ssid, password) {
  const body = 'ssid=' + encodeURIComponent(ssid) + '&password=' + encodeURIComponent(password);

  try {
    const r = await fetch('/wifi', {
      method: 'POST',
      headers: { 'Content-Type': 'application/x-www-form-urlencoded' },
      body: body,
    });
    if (!r.ok) {
      tip('提交失败', 'bad');
      return;
    }
  } catch (e) {
    tip('提交失败，设备无响应', 'bad');
    return;
  }

  tip('已提交，正在连接…', 'ok');
  watchConnection();
}

async function watchConnection() {
  try {
    const r = await fetch('/api/status', { cache: 'no-store' });
    const d = await r.json();
    if (d.sta) {
      tip('已连接，正在进入控制台…', 'ok');
      setTimeout(() => { location.href = '/'; }, 900);
      return;
    }
  } catch (e) {
    /* 设备在切换网络，短暂连不上是正常的 */
  }
  setTimeout(watchConnection, 1500);
}

/* ------------------------------------------------------------ 当前连接 */

async function loadCurrent() {
  try {
    const r = await fetch('/api/status', { cache: 'no-store' });
    const d = await r.json();
    if (d.sta) {
      $('curBox').hidden = false;
      $('curSsid').textContent = d.ssid || '--';
    }
  } catch (e) {
    /* 没连上就没有当前连接 */
  }
}

$('scanBtn').addEventListener('click', scan);
loadCurrent();
