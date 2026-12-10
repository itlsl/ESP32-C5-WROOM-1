'use strict';
/**
 * 用最小 DOM 桩跑一遍 components/web/www/chat.js，
 * 验证「提问 → 轮询 → 气泡逐段更新」这条前端链路。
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
    this._html = '';
    this.children = [];
    this.style = {};
    this.value = '';
    this.type = 'text';
    this.disabled = false;
    this.scrollTop = 0;
    this.scrollHeight = 0;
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
  set textContent(v) { this._text = String(v); this._html = ''; }
  /* innerHTML 一变，textContent 也要跟着变（跟真实浏览器一致）——
     简单剥掉标签就够了，测试只关心文字内容 */
  get innerHTML() { return this._html; }
  set innerHTML(v) {
    this._html = String(v);
    this._text = this._html.replace(/<[^>]*>/g, '');
  }
  appendChild(c) { this.children.push(c); return c; }
  remove() { this.removed = true; }
  setAttribute(k, v) { this[k] = v; }
  addEventListener(ev, fn) { (this.listeners[ev] = this.listeners[ev] || []).push(fn); }
  click() { (this.listeners['click'] || []).forEach((f) => f()); }
  submit() { (this.listeners['submit'] || []).forEach((f) => f({ preventDefault() {} })); }
}

const ids = {};
['chatLog', 'chatEmpty', 'chatSend', 'chatInput', 'chatForm', 'chatModel',
 'llmKeyState', 'llmEndpointInput', 'llmModelInput', 'llmKeyInput', 'llmKeyMsg',
 'llmKeyToggle', 'llmKeySave', 'llmKeyClear', 'settingsModel', 'llmTestBtn',
 'llmProviderSelect', 'llmProviderHint'].forEach((id) => {
  ids[id] = new El('div');
});
ids.chatLog = new El('div');
ids.chatInput.type = 'text';
ids.llmProviderSelect = new El('select');

const document = {
  getElementById: (id) => ids[id] || null,
  createElement: (tag) => new El(tag),
  activeElement: null,
};

/* ---------------- fetch 桩 ---------------- */
let pollCount = 0;
const seen = [];
/* /api/chat/poll 返回的文本。测试里改它来模拟「会话之外冒出来的新内容」 */
let pollText = null;
/* /api/chat/poll 返回的任务通知（设备端单独一个缓冲，取走即清空） */
let pollNotify = null;

function fetchStub(url, opts) {
  seen.push({ url, opts });
  if (url === '/api/llm/key' && (!opts || opts.method === undefined)) {
    return Promise.resolve({
      ok: true,
      json: () => Promise.resolve({
        configured: true, suffix: '8tRo',
        endpoint: 'https://api.minimax.cn/v1/text/chatcompletion_v2',
        model: 'MiniMax-M3.1-Flash',
      }),
    });
  }
  if (url === '/api/chat') {
    return Promise.resolve({ ok: true, json: () => Promise.resolve({ ok: true }) });
  }
  if (url === '/api/llm/test' && opts && opts.method === 'POST') {
    return Promise.resolve({ ok: true, json: () => Promise.resolve({ ok: true, started: true }) });
  }
  if (url === '/api/llm/test') {
    return Promise.resolve({
      ok: true,
      json: () => Promise.resolve({ done: true, ok: true, reply: '正常' }),
    });
  }
  if (url === '/api/chat/poll') {
    pollCount++;
    /* 模型爱用 Markdown —— 回复里带 ** 和列表，页面要渲染成 HTML */
    const text = pollText !== null
      ? pollText
      : (pollCount < 3 ? '现在设备温度是 2'
                       : '现在设备温度是 **21.6℃**，继电器都关着。');
    return Promise.resolve({
      ok: true,
      json: () => Promise.resolve({
        text,
        notify: pollNotify,
        done: pollCount >= 3,
        error: false,
        active: pollCount < 3,
      }),
    });
  }
  return Promise.resolve({ ok: true, json: () => Promise.resolve({}) });
}

/* ---------------- 跑 chat.js ---------------- */
const src = fs.readFileSync(process.argv[2], 'utf8');
const location = { hash: '#session' };
/* 空闲轮询的回调，测试里手动触发 */
let idleTick = null;

const sandbox = {
  document,
  window: { addEventListener() {} },
  location,
  /* 空闲轮询的定时器：测试里收下来，手动触发 */
  setInterval: (fn) => { idleTick = fn; return 0; },
  clearInterval: () => {},
  fetch: fetchStub,
  setTimeout,
  clearTimeout,
  console,
};
sandbox.globalThis = sandbox;
vm.createContext(sandbox);
vm.runInContext(src, sandbox, { filename: 'chat.js' });

(async () => {
  await new Promise((r) => setTimeout(r, 10));

  console.log('Key 状态条：');
  CHECK(ids.llmEndpointInput.value.indexOf('api.minimax.cn') > 0,
        '端点已回填，实际「' + ids.llmEndpointInput.value + '」');
  CHECK(ids.llmModelInput.value === 'MiniMax-M3.1-Flash',
        '模型名已回填，实际「' + ids.llmModelInput.value + '」');
  CHECK(ids.settingsModel.textContent === '已配置（8tRo）',
        '设置页摘要不对，实际「' + ids.settingsModel.textContent + '」');

  console.log('模型名：');
  CHECK(ids.chatModel.textContent === 'MiniMax-M3.1-Flash',
        '会话页要显示当前模型名，实际「' + ids.chatModel.textContent + '」');

  console.log('模型厂家下拉：');
  CHECK(ids.llmProviderSelect.value === 'minimax',
        '设备里存的是 MiniMax 端点，下拉应选中 minimax，实际「' + ids.llmProviderSelect.value + '」');

  /* 选一家 → 端点和模型名自动填 */
  ids.llmProviderSelect.value = 'glm';
  ids.llmProviderSelect.listeners['change'][0]();
  CHECK(ids.llmEndpointInput.value === 'https://open.bigmodel.cn/api/paas/v4/chat/completions',
        '选 GLM 应填上 GLM 的端点，实际「' + ids.llmEndpointInput.value + '」');
  CHECK(ids.llmModelInput.value === 'glm-5.3',
        '选 GLM 应填上 GLM 的模型名，实际「' + ids.llmModelInput.value + '」');

  ids.llmProviderSelect.value = 'qwen';
  ids.llmProviderSelect.listeners['change'][0]();
  CHECK(ids.llmEndpointInput.value === 'https://dashscope.aliyuncs.com/compatible-mode/v1/chat/completions',
        '选千问应填上千问的端点，实际「' + ids.llmEndpointInput.value + '」');
  CHECK(ids.llmModelInput.value === 'qwen3.8-flash',
        '选千问应填上千问的模型名，实际「' + ids.llmModelInput.value + '」');

  /* 手改端点 → 下拉跟着变；改成认不出的地址 → 落到「自定义」 */
  ids.llmEndpointInput.value = 'https://api.deepseek.com/chat/completions';
  ids.llmEndpointInput.listeners['input'][0]();
  CHECK(ids.llmProviderSelect.value === 'deepseek',
        '端点改成 DeepSeek 后下拉应切到 deepseek，实际「' + ids.llmProviderSelect.value + '」');

  ids.llmEndpointInput.value = 'https://my-own-server.example.com/v1/chat/completions';
  ids.llmEndpointInput.listeners['input'][0]();
  CHECK(ids.llmProviderSelect.value === 'custom',
        '认不出的端点应落到「自定义」，实际「' + ids.llmProviderSelect.value + '」');

  /* 选「自定义」不该抹掉已经填好的内容 */
  ids.llmProviderSelect.value = 'custom';
  ids.llmProviderSelect.listeners['change'][0]();
  CHECK(ids.llmEndpointInput.value === 'https://my-own-server.example.com/v1/chat/completions',
        '选「自定义」不该动接口地址，实际「' + ids.llmEndpointInput.value + '」');

  /* 提示行：豆包要提醒填接入点 ID，自定义要提醒只有六家钉了锚 */
  ids.llmProviderSelect.value = 'doubao';
  ids.llmProviderSelect.listeners['change'][0]();
  CHECK(ids.llmProviderHint.textContent.indexOf('ep-') >= 0,
        '选豆包应提示填接入点 ID，实际「' + ids.llmProviderHint.textContent + '」');
  CHECK(ids.llmModelInput.value === 'doubao-seed-2-1-pro-260915',
        '选豆包应填上豆包的模型名，实际「' + ids.llmModelInput.value + '」');

  ids.llmProviderSelect.value = 'custom';
  ids.llmProviderSelect.listeners['change'][0]();
  CHECK(ids.llmProviderHint.textContent.indexOf('信任锚') >= 0,
        '选「自定义」应提示信任锚的限制，实际「' + ids.llmProviderHint.textContent + '」');

  console.log('提问：');
  ids.chatInput.value = '现在设备温度多少度';
  await ids.chatForm.listeners['submit'][0]({ preventDefault() {} });
  await new Promise((r) => setTimeout(r, 900));

  const bubbles = ids.chatLog.children;
  CHECK(bubbles.length === 2, '应该有两个气泡（用户 + AI），实际 ' + bubbles.length);
  CHECK(bubbles[0].textContent === '现在设备温度多少度', '用户气泡内容不对');
  CHECK(bubbles[0].className.includes('user'), '用户气泡样式类不对：' + bubbles[0].className);
  CHECK(bubbles[1].className.includes('ai'), 'AI 气泡样式类不对：' + bubbles[1].className);
  CHECK(bubbles[1].textContent === '现在设备温度是 21.6℃，继电器都关着。',
        'AI 气泡最终内容不对，实际「' + bubbles[1].textContent + '」');
  CHECK(bubbles[1].innerHTML.indexOf('<strong>21.6℃</strong>') >= 0,
        '模型回复里的 **粗体** 要渲染成 <strong>，实际「' + bubbles[1].innerHTML + '」');
  CHECK(bubbles[1].innerHTML.indexOf('**') < 0,
        '渲染后不该再露出 ** 符号，实际「' + bubbles[1].innerHTML + '」');
  CHECK(!bubbles[1].classList.contains('is-error'), '正常回复不该标红');
  CHECK(ids.chatSend.disabled === false, '结束后发送按钮应恢复可用');
  CHECK(pollCount >= 3, '轮询了 ' + pollCount + ' 次');
  const postCall = seen.find((s) => s.url === '/api/chat');
  CHECK(!!postCall && postCall.opts.method === 'POST', '确实用 POST 提交了问题');
  CHECK(postCall.opts.body === 'text=' + encodeURIComponent('现在设备温度多少度'),
        '提交内容编码不对：' + postCall.opts.body);

  console.log('模型配置页的测试按钮：');
  ids.llmTestBtn.click();
  /* 页面要轮询一次结果，等它跑完 */
  await new Promise((r) => setTimeout(r, 700));
  CHECK(ids.llmKeyMsg.textContent.indexOf('测试通过') === 0,
        '点了测试按钮应显示测试结论，实际「' + ids.llmKeyMsg.textContent + '」');
  CHECK(ids.llmKeyMsg.className === 'tip ok', '测试通过应标成 ok 样式');
  const testCall = seen.find((s) => s.url === '/api/llm/test' && s.opts && s.opts.method === 'POST');
  CHECK(!!testCall, '确实用 POST 发起测试');
  CHECK(ids.llmTestBtn.textContent === '测试', '测试完按钮文字应复原，实际「' + ids.llmTestBtn.textContent + '」');

  /* 任务执行完的通知：会话之外冒出来的，设备端单独给 notify 字段，要冒成一个新气泡 */
  console.log('任务通知：');
  pollText = '现在设备温度是 **21.6℃**，继电器都关着。';
  pollNotify = '- 任务「每天22点关灯」：继电器 2 已打开';
  await idleTick();
  await new Promise((r) => setTimeout(r, 10));
  CHECK(ids.chatLog.children.length === 3,
        '任务通知应该冒成第三个气泡，实际 ' + ids.chatLog.children.length);
  CHECK(ids.chatLog.children[2].innerHTML.indexOf('任务') >= 0,
        '新气泡里应该是任务通知，实际「' + ids.chatLog.children[2].innerHTML + '」');

  /* 通知取走即清空：设备端不再给 notify，就不该再冒气泡 */
  pollNotify = null;
  await idleTick();
  await new Promise((r) => setTimeout(r, 10));
  CHECK(ids.chatLog.children.length === 3,
        '没有新通知就不该再冒气泡，实际 ' + ids.chatLog.children.length);

  console.log(failures === 0 ? '\n全部通过' : '\n失败 ' + failures + ' 项');
  process.exit(failures === 0 ? 0 : 1);
})();
