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
  click() { (this.listeners['click'] || []).forEach((f) => f({ target: this })); }
  /* 事件委托要用 closest —— 桩只认 .task-btn 这一种简单选择器 */
  closest(sel) {
    const cls = (this.className || '').split(' ');
    if (sel === '.task-btn' && cls.includes('task-btn')) { return this; }
    return null;
  }
  submit() { (this.listeners['submit'] || []).forEach((f) => f({ preventDefault() {} })); }
}

/* id → 元素 */
const ids = {};
const VIEWS = ['live', 'session', 'task', 'settings', 'wifi', 'llm', 'password', 'factory', 'ota'];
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
 'toWifiBtn', 'toLlmBtn', 'toPasswordBtn', 'logoutBtn', 'settingsPwd',
 'pw1', 'pw2', 'pw1Toggle', 'pw2Toggle', 'pwSave', 'pwMsg',
 'taskList', 'taskHeroTitle',
 /* 恢复出厂（长按 BOOT 那条通道 + 设置页的二级页） */
 'toFactoryBtn', 'settingsFactory', 'recoverBar', 'recoverMsg',
 'recoverPwdBtn', 'recoverFactoryBtn', 'recoverCancelBtn',
 'factoryPwdBtn', 'factoryAllBtn', 'factoryMsg',
 /* 固件升级 */
 'toOtaBtn', 'settingsOta', 'otaVersion', 'otaBuilt', 'otaRunning', 'otaNext',
 'otaFile', 'otaBar', 'otaMsg', 'otaUploadBtn', 'otaRefreshBtn'].forEach((id) => {
  ids[id] = new El('div');
});
ids.blSlider.max = '30';
/* 选固件的文件框：没有 .files 的话一碰上传按钮就空指针 */
ids.otaFile.files = [];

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
/* 任务标题：测试里换成带标签的字符串，验它有没有被转义 */
let taskTitle = '每天22点关灯';
/* 最近一次写请求，测试用来验「点删除真的发了请求」 */
let lastPost = null;
/* 置 true 时所有请求都回 401 —— 用来验「会话失效自动跳登录页」 */
let force401 = false;
function fetchStub(url, opts) {
  if (force401) {
    return Promise.resolve({ ok: false, status: 401, json: () => Promise.resolve({}) });
  }
  if (opts && opts.method === 'POST') {
    lastPost = url + ' ' + (opts.body || '');
    return Promise.resolve({ ok: true, json: () => Promise.resolve({ ok: true }) });
  }
  if (url === '/api/tasks') {
    return Promise.resolve({
      ok: true,
      json: () => Promise.resolve({
        count: 2,
        rule_count: 3,
        time_valid: true,
        /* 一个用户需求 = 一张卡片，需求里的每个分支是卡片里的一行 */
        tasks: [
          { id: 1, seq: 1, title: taskTitle, state: '待执行', types: ['定时'], once: false,
            source: '每天晚上十点把灯关掉',
            rules: [
              { id: 1, type: '定时', state: '待执行', act: '开关继电器', act_kind: 'relay',
                ch: 2, on: true, duty: 0, temp: 0, above: false, hold_min: 0,
                period_min: 1440, steps: 0, due: '11-27 22:00',
                desc: '每天一次 → 继电器2通电' },
            ] },
          { id: 2, seq: 2, title: '太热就开风扇', state: '已暂停', types: ['条件'], once: true,
            source: '温度超过30度就开风扇',
            rules: [
              { id: 2, type: '条件', state: '已暂停', act: '开关继电器', act_kind: 'relay',
                ch: 1, on: true, duty: 0, temp: 30, above: true, hold_min: 2,
                period_min: 0, steps: 0, due: '',
                desc: '温度高于30.0℃持续2分钟时 → 继电器1通电' },
              { id: 3, type: '条件', state: '待执行', act: '开关继电器', act_kind: 'relay',
                ch: 0, on: false, duty: 0, temp: 25, above: false, hold_min: 0,
                period_min: 0, steps: 0, due: '',
                /* 模型写的条件文案：测试要验它被转义了 */
                when_text: '<img src=x onerror=alert(1)>',
                desc: '温度低于25.0℃时 → 继电器全部断开' },
            ] },
        ],
      }),
    });
  }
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
/* 页面上的定时器（状态刷新 2 秒、恢复出厂探测 2 秒）。
   全部收下来 —— 桩里原来只留**最后一个**注册的，
   而 app.js 里后注册的是 checkRecovery，于是「刷新状态」那个回调被覆盖，
   「模型灯变红」之类的断言其实一次都没真正跑到。 */
const timers = [];
const sandbox = {
  document,
  location,
  history,
  fetch: fetchStub,
  /* app.js 里有 window.addEventListener('hashchange', …) */
  addEventListener() {},
  /* 把定时刷新回调收下来，测试里可以手动触发一次 */
  setInterval: (fn) => { timers.push(fn); return 0; },
  clearInterval: () => {},
  setTimeout,
  clearTimeout,
  console,
  NetScan: { closeForm() {} },
};
sandbox.globalThis = sandbox;
/* window 就是全局对象本身 —— 浏览器里两者是同一个。
   app.js 用 window.fetch 包了一层（401 跳登录页），桩里必须也一样，
   否则包了也没人走。 */
sandbox.window = sandbox;
vm.createContext(sandbox);
vm.runInContext(src, sandbox, { filename: 'app.js' });

/** 手动触发页面上的所有定时器（2 秒周期的那几个）。 */
async function tickAll() {
  for (const fn of timers) {
    await fn();
  }
}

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

/* 场景 4b：会话 → 设置 → 固件升级 → 返回 → 设置 → 返回 → 会话 */
tabEls.session.click();
ids.settingsBtn.click();
ids.toOtaBtn.click();
CHECK(currentView() === 'ota', '进固件升级页，当前是 ' + currentView());
ids.backBtn.click();
CHECK(currentView() === 'settings', '固件升级返回应回设置页，实际是 ' + currentView());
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
  await tickAll();
  await new Promise((r) => setTimeout(r, 10));
  CHECK(ids.modelLed.classList.contains('is-bad'), '设备报有问题时灯应转红');
  CHECK(!ids.modelLed.classList.contains('is-ok'), '转红之后不该还留着绿的样式');
  CHECK(ids.modelLed.title === '余额不足 (1008)',
        '红灯要带上原因，实际「' + ids.modelLed.title + '」');

  console.log('任务页：');
  tabEls.task.click();
  await new Promise((r) => setTimeout(r, 10));
  CHECK(ids.taskHeroTitle.textContent === '2 条任务',
        '任务数应显示在身份卡标题上，实际「' + ids.taskHeroTitle.textContent + '」');
  /* 卡片上**不显示任务标题**（设计如此，见 web README 的「页面结构」：
     标题是需求的一句话，「一分钟后关灯」这种相对说法放在卡片上
     会让人误判到底什么时候执行），卡片只显示徽章 + 任务栏序号 */
  CHECK(!ids.taskList.innerHTML.includes('每天22点关灯'),
        '卡片上不该显示任务标题');

  /* 一个需求一张卡片，需求里的分支是卡片里的行 */
  const cards = (ids.taskList.innerHTML.match(/class="task-item"/g) || []).length;
  CHECK(cards === 2, '两个需求应该是两张卡片，实际 ' + cards + ' 张');
  const rules = (ids.taskList.innerHTML.match(/class="task-rule"/g) || []).length;
  CHECK(rules === 3, '三条规则应该是三行，实际 ' + rules + ' 行');

  /* 类型徽章要标出来 */
  CHECK(ids.taskList.innerHTML.includes('task-badge-定时'), '定时类型要有徽章');
  CHECK(ids.taskList.innerHTML.includes('task-badge-条件'), '条件类型要有徽章');

  /* 任务栏序号要显示出来 */
  CHECK(ids.taskList.innerHTML.includes('task-seq'), '卡片上要有序号');
  CHECK(ids.taskList.innerHTML.includes('>1</span>'), '第一张卡片序号是 1');

  /* 生命周期徽章：一次性 / 循环 */
  CHECK(ids.taskList.innerHTML.includes('task-badge-循环'), '循环任务要有「循环」徽章');
  CHECK(ids.taskList.innerHTML.includes('task-badge-一次性'), '一次性任务要有「一次性」徽章');

  /* 规则行说清「什么时候 → 做什么」 */
  CHECK(ids.taskList.innerHTML.includes('每天一次 → 继电器2通电'),
        '定时规则要说清多久一次，实际「' + ids.taskList.innerHTML + '」');
  CHECK(ids.taskList.innerHTML.includes('温度高于30.0℃持续2分钟时'),
        '条件规则要说清阈值和方向');
  CHECK(ids.taskList.innerHTML.includes('继电器全部断开'),
        '全部通道要写出来');

  /* 规则文案是模型写的 → 不可信输入，必须转义后再拼进 HTML */
  await sandbox.refreshTasks();
  await new Promise((r) => setTimeout(r, 10));
  CHECK(!ids.taskList.innerHTML.includes('<img'),
        '模型写的文案里的标签必须被转义，实际「' + ids.taskList.innerHTML + '」');
  CHECK(ids.taskList.innerHTML.includes('&lt;img'), '标签应转义成实体');

  /* 点删除 → 真的发 /api/task/delete */
  const delBtn = new El('button');
  delBtn.className = 'task-btn task-btn-danger';
  delBtn.dataset.op = 'del';
  delBtn.dataset.id = '1';
  await ids.taskList.listeners['click'][0]({ target: delBtn });
  await new Promise((r) => setTimeout(r, 10));
  CHECK(lastPost && lastPost.indexOf('/api/task/delete') === 0,
        '点删除要调 /api/task/delete，实际「' + lastPost + '」');

  console.log('登录门禁：');
  /* 会话失效（接口回 401）要自动跳登录页 —— 设备重启或改了密码之后就是这样 */
  location.href = '';
  force401 = true;
  await tickAll();
  await new Promise((r) => setTimeout(r, 10));
  CHECK(location.href === '/login', '接口回 401 应跳登录页，实际「' + location.href + '」');
  force401 = false;
  location.href = '';

  console.log('管理密码页：');
  ids.settingsBtn.click();
  CHECK(currentView() === 'settings', '进设置页，当前是 ' + currentView());
  ids.toPasswordBtn.click();
  CHECK(currentView() === 'password', '进管理密码页，当前是 ' + currentView());
  ids.backBtn.click();
  CHECK(currentView() === 'settings', '管理密码返回应回设置页，实际是 ' + currentView());

  console.log(failures === 0 ? '\n全部通过' : '\n失败 ' + failures + ' 项');
  process.exit(failures === 0 ? 0 : 1);
})();
