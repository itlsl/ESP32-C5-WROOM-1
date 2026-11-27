'use strict';
/**
 * 用最小 DOM 桩跑一遍 components/web/www/app.js，
 * 验证「从哪儿进设置，就退回哪儿」这条路由规则。
 *
 * 背景：设置页的返回目标以前写死是 live —— 从会话页或任务页点右上角
 * 进设置，按返回一律被扔回实时页。现在返回目标是动态的。
 */
const fs = require('fs');
const vm = require('vm');

let failures = 0;
function CHECK(cond, msg) {
  if (!cond) { console.log('  ✗ ' + msg); failures++; }
  else { console.log('  ✓ ' + msg); }
}

/* ---------------- 最小 DOM ---------------- */
class El {
  constructor(tag) {
    this.tagName = tag;
    this.className = '';
    this._text = '';
    this.innerHTML = '';
    this.children = [];
    this.style = {};
    this.value = '';
    this.type = 'text';
    this.disabled = false;
    this.hidden = false;
    this.dataset = {};
    this.listeners = {};
    this._classes = new Set();
    const self = this;
    this.classList = {
      add: (...c) => c.forEach((x) => self._classes.add(x)),
      remove: (...c) => c.forEach((x) => self._classes.delete(x)),
      toggle: (c, on) => { on ? self._classes.add(c) : self._classes.delete(c); },
      contains: (c) => self._classes.has(c),
    };
  }
  get textContent() { return this._text; }
  set textContent(v) { this._text = String(v); }
  appendChild(c) { this.children.push(c); return c; }
  remove() { this.removed = true; }
  addEventListener(ev, fn) { (this.listeners[ev] = this.listeners[ev] || []).push(fn); }
  click() { (this.listeners['click'] || []).forEach((f) => f()); }
  submit() { (this.listeners['submit'] || []).forEach((f) => f({ preventDefault() {} })); }
}

/* id → 元素 */
const ids = {};
const VIEWS = ['live', 'session', 'task', 'settings', 'wifi', 'llm'];
const TABS = ['live', 'session', 'task'];

const viewEls = {};
VIEWS.forEach((v) => {
  const el = new El('section');
  el.dataset.view = v;
  viewEls[v] = el;
});

const tabEls = {};
TABS.forEach((t) => {
  const el = new El('button');
  el.dataset.tab = t;
  tabEls[t] = el;
});

/* 两个继电器分段控件 */
const segEls = {};
[1, 2].forEach((n) => {
  const seg = new El('div');
  seg.dataset.relay = String(n);
  seg.segBtns = [0, 1].map((on) => {
    const b = new El('button');
    b.dataset.on = String(on);
    seg.children.push(b);
    return b;
  });
  seg.querySelectorAll = (sel) => (sel === '.seg-btn' ? seg.segBtns : []);
  segEls[n] = seg;
});

/* 会话页的「状态」行已经删了，sessionState / sessionHint 这两个节点
   在真实 DOM 里也不存在 —— 桩里也不给，才能验出 app.js 那些空指针的坑 */
['pageTitle', 'backBtn', 'settingsBtn', 'llmTestBtn', 'tabbar', 'netWifi', 'tempValue',
 'heroState', 'settingsSsid', 'blSlider', 'blValue', 'modelLed',
 'tempChart', 'tempMin', 'tempMax', 'wifiMsg', 'scanBtn', 'scanState', 'apList',
 'toWifiBtn', 'toLlmBtn'].forEach((id) => {
  ids[id] = new El('div');
});
ids.blSlider.max = '30';

const document = {
  getElementById: (id) => ids[id] || null,
  querySelectorAll: (sel) => {
    if (sel === '.view') { return VIEWS.map((v) => viewEls[v]); }
    if (sel === '.pill-tab') { return TABS.map((t) => tabEls[t]); }
    if (sel === '.seg') { return [segEls[1], segEls[2]]; }
    if (sel === '.seg-btn') { return [].concat(segEls[1].segBtns, segEls[2].segBtns); }
    return [];
  },
  querySelector: (sel) => {
    const m = /^\.seg\[data-relay="(\d+)"\]$/.exec(sel);
    if (m) { return segEls[Number(m[1])]; }
    return null;
  },
  createElement: (tag) => new El(tag),
  activeElement: null,
};

/* ---------------- history / location ---------------- */
const location = { hash: '#live' };
const history = {
  replaceState(_a, _b, url) { location.hash = url; },
};

/* ---------------- fetch 桩 ---------------- */
/* 设备报的健康状态：测试里可以把它翻成「模型有问题」 */
let llmOk = true;
function fetchStub(url) {
  if (url === '/api/status') {
    return Promise.resolve({
      ok: true,
      json: () => Promise.resolve({
        sta: true, ssid: 'SELSL', rssi: -37, ip: '192.168.1.9',
        temp: 22.8, state: '待机', relay1: false, relay2: false, bl: 50, bl_max: 30,
        llm_ok: llmOk, llm_reason: llmOk ? '' : '余额不足 (1008)',
      }),
    });
  }
  return Promise.resolve({ ok: true, json: () => Promise.resolve({}) });
}

/* ---------------- 跑 app.js ---------------- */
const src = fs.readFileSync(process.argv[2], 'utf8');
/* 页面 2 秒刷一次状态的回调，测试里手动触发 */
let refreshTick = null;
const sandbox = {
  document,
  window: { addEventListener() {} },
  location,
  history,
  fetch: fetchStub,
  /* 把定时刷新回调收下来，测试里可以手动触发一次 */
  setInterval: (fn) => { refreshTick = fn; return 0; },
  clearInterval: () => {},
  setTimeout,
  clearTimeout,
  console,
  NetScan: { closeForm() {} },
};
sandbox.globalThis = sandbox;
vm.createContext(sandbox);
vm.runInContext(src, sandbox, { filename: 'app.js' });

/** 当前显示的是哪个视图（未被 hidden 的那个）。 */
function currentView() {
  const shown = VIEWS.filter((v) => !viewEls[v].hidden);
  return shown.length === 1 ? shown[0] : shown.join('+');
}

/* ---------------- 断言 ---------------- */
console.log('返回目标：从哪儿进设置，就退回哪儿');

/* 场景 1：从会话页进设置 → 返回应回会话页 */
tabEls.session.click();
CHECK(currentView() === 'session', '切到会话页，当前是 ' + currentView());
ids.settingsBtn.click();
CHECK(currentView() === 'settings', '点右上角进设置，当前是 ' + currentView());
ids.backBtn.click();
CHECK(currentView() === 'session', '从会话页进设置后返回，应回会话页，实际是 ' + currentView());
CHECK(location.hash === '#session', 'URL hash 也应跟着回到 #session，实际 ' + location.hash);

/* 场景 2：从任务页进设置 → 返回应回任务页 */
tabEls.task.click();
ids.settingsBtn.click();
CHECK(currentView() === 'settings', '从任务页进设置，当前是 ' + currentView());
ids.backBtn.click();
CHECK(currentView() === 'task', '从任务页进设置后返回，应回任务页，实际是 ' + currentView());

/* 场景 3：从实时页进设置 → 返回应回实时页 */
tabEls.live.click();
ids.settingsBtn.click();
ids.backBtn.click();
CHECK(currentView() === 'live', '从实时页进设置后返回，应回实时页，实际是 ' + currentView());

/* 场景 4：会话 → 设置 → 网络配置 → 返回 → 设置 → 返回 → 会话 */
tabEls.session.click();
ids.settingsBtn.click();
ids.toWifiBtn.click();
CHECK(currentView() === 'wifi', '进网络配置页，当前是 ' + currentView());
ids.backBtn.click();
CHECK(currentView() === 'settings', '网络配置返回应回设置页，实际是 ' + currentView());
ids.backBtn.click();
CHECK(currentView() === 'session', '设置页继续返回，应回最初的会话页，实际是 ' + currentView());

/* 场景 5：返回箭头的显隐 —— 顶层页不显示，二级页显示 */
tabEls.session.click();
CHECK(ids.backBtn.classList.contains('is-off'), '顶层页不该有返回箭头');
CHECK(!ids.settingsBtn.classList.contains('is-off'), '顶层页该有设置入口');
ids.settingsBtn.click();
CHECK(!ids.backBtn.classList.contains('is-off'), '设置页该有返回箭头');
CHECK(ids.settingsBtn.classList.contains('is-off'), '设置页不该再显示设置入口');
ids.backBtn.click();

/* 场景 6：底部 Tab 切换后，进设置再返回，认的是最新的那一页 */
tabEls.task.click();
ids.settingsBtn.click();
ids.backBtn.click();
CHECK(currentView() === 'task', '切过 Tab 再进设置，返回应回任务页，实际是 ' + currentView());

/* 场景 7：模型状态灯 —— 颜色跟着设备报的健康状态走 */
(async () => {
  await new Promise((r) => setTimeout(r, 10));
  console.log('模型状态灯：');
  /* render() 里不能有裸的 DOM 引用 —— 会话页的「状态」行删了之后，
     sessionState / sessionHint 在 DOM 里就没有了，引用它们会让整个
     render() 抛异常，温度曲线和继电器就全都不刷新了 */
  CHECK(ids.tempValue.textContent === '22.8',
        '状态渲染不能因为某个节点不存在就整体挂掉（温度实际「' + ids.tempValue.textContent + '」');
  CHECK(ids.modelLed.classList.contains('is-ok'), '设备说模型可用时灯应是绿的');
  CHECK(!ids.modelLed.classList.contains('is-bad'), '模型可用时不该是红的');

  /* 设备报「模型有问题」时，灯要转红并带上原因 */
  llmOk = false;
  await refreshTick();
  await new Promise((r) => setTimeout(r, 10));
  CHECK(ids.modelLed.classList.contains('is-bad'), '设备报有问题时灯应转红');
  CHECK(!ids.modelLed.classList.contains('is-ok'), '转红之后不该还留着绿的样式');
  CHECK(ids.modelLed.title === '余额不足 (1008)',
        '红灯要带上原因，实际「' + ids.modelLed.title + '」');

  console.log(failures === 0 ? '\n全部通过' : '\n失败 ' + failures + ' 项');
  process.exit(failures === 0 ? 0 : 1);
})();
