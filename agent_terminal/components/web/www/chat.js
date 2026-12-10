'use strict';

/**
 * 智能体聊天。
 *
 * 设备端的模型请求跑在自己的任务里，网页这边只能问进度：
 *   POST /api/chat       提交问题，立刻返回
 *   GET  /api/chat/poll  取当前回答的增量文本
 *
 * 所以这里的「流式」是 250ms 一次的轮询。这样换来的是：模型思考期间
 * 设备上的其它接口（温度曲线、继电器控制）照常响应。
 */
(function () {
  const $ = (id) => document.getElementById(id);

  /* 轮询间隔：再密也没意义，模型吐字本来就慢。 */
  const POLL_MS = 250;

  let polling = false;
  let sending = false;

  /* ------------------------------------------------------------ Markdown */

  /**
   * 把模型回复里的 Markdown 渲染成 HTML。
   *
   * 模型爱用 Markdown（**粗体**、# 标题、- 列表），原样显示就是满屏的
   * `**` 和 `#`：气泡又宽又长、看着像没渲染完，加粗的意图也丢了。
   *
   * 安全：模型输出是**不可信输入**，先转义再拼标签，
   * 绝不让它把 <script> 之类的东西带进页面。
   */
  function escapeHtml(s) {
    return s.replace(/&/g, '&amp;')
            .replace(/</g, '&lt;')
            .replace(/>/g, '&gt;')
            .replace(/"/g, '&quot;');
  }

  /** 行内的 `代码`、**粗体**、*斜体*（入参必须已经转义过）。 */
  function inlineMd(s) {
    return s.replace(/`([^`]+)`/g, '<code>$1</code>')
            .replace(/\*\*([^*]+)\*\*/g, '<strong>$1</strong>')
            .replace(/(^|[^*])\*([^*\n]+)\*/g, '$1<em>$2</em>');
  }

  /**
   * Markdown → HTML。支持：**粗体**、*斜体*、`代码`、# 标题、- / 1. 列表、段落。
   *
   * 段落之间只留一小段间距（不是空行），气泡才不会撑得又高又空。
   */
  function renderMarkdown(text) {
    if (!text) {
      return '';
    }
    const lines = escapeHtml(String(text)).split('\n');
    const out = [];
    let para = [];
    let list = null;

    const flushPara = () => {
      if (para.length) {
        out.push('<p>' + para.map(inlineMd).join('<br>') + '</p>');
        para = [];
      }
    };
    const flushList = () => {
      if (list) {
        out.push('</' + list + '>');
        list = null;
      }
    };
    const openList = (tag) => {
      if (list !== tag) {
        flushList();
        out.push('<' + tag + '>');
        list = tag;
      }
    };

    for (const line of lines) {
      let m;
      if ((m = /^(#{1,6})\s+(.*)$/.exec(line))) {
        flushPara();
        flushList();
        /* # → h3、## → h4 …… 气泡里不需要那么大的标题 */
        const lv = Math.min(6, m[1].length + 2);
        out.push('<h' + lv + '>' + inlineMd(m[2]) + '</h' + lv + '>');
      } else if ((m = /^\s*[-*]\s+(.*)$/.exec(line))) {
        flushPara();
        openList('ul');
        out.push('<li>' + inlineMd(m[1]) + '</li>');
      } else if ((m = /^\s*\d+[.)]\s+(.*)$/.exec(line))) {
        flushPara();
        openList('ol');
        out.push('<li>' + inlineMd(m[1]) + '</li>');
      } else if (line.trim() === '') {
        flushPara();
        flushList();
      } else {
        flushList();
        para.push(line);
      }
    }
    flushPara();
    flushList();
    return out.join('');
  }

  /* 会话之外冒出来的任务通知（任务到点执行了、冲突了……）。
     设备端单独一个缓冲，poll 时取走，取走即清空 —— 浏览器不用自己
     拿全文去 slice 猜哪段是新的（缓冲被回退/清空时会切出缺头的半句）。 */

  /** 有任务通知就冒一个独立的气泡。 */
  function showNotify(text) {
    if (!text) {
      return;
    }
    const el = addBubble('ai');
    el.innerHTML = renderMarkdown(text);
    scrollToEnd();
  }

  /* ------------------------------------------------------------ 气泡 */

  function log() {
    return $('chatLog');
  }

  function scrollToEnd() {
    const el = log();
    el.scrollTop = el.scrollHeight;
  }

  function addBubble(role) {
    const empty = $('chatEmpty');
    if (empty) {
      empty.remove();
    }
    const el = document.createElement('div');
    el.className = 'bubble ' + role;
    log().appendChild(el);
    scrollToEnd();
    return el;
  }

  /** 还没收到第一个字时，先摆个三点打字指示器。 */
  function typingBubble() {
    const el = addBubble('ai');
    el.innerHTML = '<span class="dots"><i></i><i></i><i></i></span>';
    return el;
  }

  function setSending(on) {
    sending = on;
    const btn = $('chatSend');
    if (btn) {
      btn.disabled = on;
      btn.textContent = on ? '回答中' : '发送';
    }
  }

  /* ------------------------------------------------------------ 提问 */

  async function send() {
    const input = $('chatInput');
    const text = input.value.trim();
    if (!text || sending) {
      return;
    }

    setSending(true);
    input.value = '';
    autoGrow(input);
    addBubble('user').textContent = text;

    const ai = typingBubble();

    try {
      const r = await fetch('/api/chat', {
        method: 'POST',
        headers: { 'Content-Type': 'application/x-www-form-urlencoded' },
        body: 'text=' + encodeURIComponent(text),
      });
      if (!r.ok) {
        const d = await r.json().catch(() => ({}));
        ai.textContent = d.error || '提问失败';
        ai.classList.add('is-error');
        setSending(false);
        return;
      }
    } catch (e) {
      ai.textContent = '设备无响应';
      ai.classList.add('is-error');
      setSending(false);
      return;
    }

    pollLoop(ai);
  }

  /* ------------------------------------------------------------ 轮询 */

  async function pollOnce(bubble) {
    try {
      const r = await fetch('/api/chat/poll', { cache: 'no-store' });
      if (!r.ok) {
        throw new Error('status ' + r.status);
      }
      const d = await r.json();
      if (d.text) {
        /* 模型回复按 Markdown 渲染 —— 原样显示会是一屏的 ** 和 # */
        bubble.innerHTML = renderMarkdown(d.text);
        scrollToEnd();
      }
      if (d.notify) {
        showNotify(d.notify);
      }
      if (d.error) {
        bubble.classList.add('is-error');
        if (!bubble.textContent) {
          bubble.textContent = '模型调用失败';
        }
      }
      return d;
    } catch (e) {
      return { done: true, error: true };
    }
  }

  async function pollLoop(bubble) {
    polling = true;
    while (polling) {
      const d = await pollOnce(bubble);
      if (d.done || d.error) {
        break;
      }
      await new Promise((resolve) => setTimeout(resolve, POLL_MS));
    }
    polling = false;
    setSending(false);
    /* 问完了：向设备要一次真实状态，灯跟着这次问答的结果走 */
    refreshKeyState();
  }

  /**
   * 空闲轮询：会话之外冒出来的任务通知。
   *
   * 只在「不是在等模型回答」的时候跑 —— 那会儿 pollLoop 已经把回复画完了。
   * 通知由设备端单独给（`notify` 字段），取走即清空，不做全文比对。
   */
  async function idlePoll() {
    if (polling) {
      return;
    }
    try {
      const r = await fetch('/api/chat/poll', { cache: 'no-store' });
      if (!r.ok) {
        return;
      }
      const d = await r.json();
      if (d.notify) {
        showNotify(d.notify);
      }
    } catch (e) {
      /* 板子掉线：静默，实时页那边会显示「无响应」 */
    }
  }

  /* ------------------------------------------------------------ 输入框 */

  /** 输入框随内容长高，最多长到 chat.css 里 .chat-input 的 max-height。 */
  function autoGrow(el) {
    el.style.height = 'auto';
    el.style.height = Math.min(el.scrollHeight, 132) + 'px';
  }

  /* ------------------------------------------------------------ 模型厂家 */

  /**
   * 厂家清单：选中一家就把「接口地址」和「模型名」填好。
   *
   * 端点都是各家的 **OpenAI 兼容** 地址 —— 设备端只说这一种协议
   * （POST .../chat/completions，body 里带 model/messages/stream）。
   * 模型名是**建议值**，用户可以改：豆包那边填的是接入点 ID（ep-xxx）
   * 或者账号已开通的模型 ID，几乎每次都得改。
   *
   * 2026-12 实测：deepseek-chat、glm-4-flash、qwen-turbo、MiniMax-M2.x
   * 这些老名字都已下线/退役，别再当默认值。
   */
  const PROVIDERS = [
    { id: 'minimax', endpoint: 'https://api.minimax.cn/v1/chat/completions', model: 'MiniMax-M3.1-Flash',
      hint: '国内站。国内站与国际站的 Key 不通用，换国际站要把接口地址改成 api.minimax.io。' },
    { id: 'deepseek', endpoint: 'https://api.deepseek.com/chat/completions', model: 'deepseek-flash', hint: '' },
    { id: 'glm', endpoint: 'https://open.bigmodel.cn/api/paas/v4/chat/completions', model: 'glm-5.3', hint: '' },
    { id: 'kimi', endpoint: 'https://api.moonshot.cn/v1/chat/completions', model: 'kimi-k3', hint: '' },
    { id: 'doubao', endpoint: 'https://ark.cn-beijing.volces.com/api/v3/chat/completions', model: 'doubao-seed-2-1-pro-260915',
      hint: '豆包填的是接入点 ID（ep-…）或账号已开通的模型 ID，默认值多半要改成你自己那个。' },
    { id: 'qwen', endpoint: 'https://dashscope.aliyuncs.com/compatible-mode/v1/chat/completions', model: 'qwen3.8-flash',
      hint: 'Key 与地域绑定，换地域要换接口地址，否则报 401。' },
    { id: 'custom', endpoint: '', model: '', hint: '接口地址和模型名自己填。固件只钉了上面六家的信任锚，别的厂商握手会验不过证书。' },
  ];

  /** 认厂家靠域名：路径改了（加/去 /v1）也算同一家。 */
  const PROVIDER_HOST = {
    minimax: 'minimax',
    deepseek: 'deepseek',
    glm: 'bigmodel',
    kimi: 'moonshot',
    doubao: 'volces',
    qwen: 'aliyuncs',
  };

  /** 按 id 取厂家；取不到就当「自定义」。 */
  function providerById(id) {
    return PROVIDERS.find((x) => x.id === id) ||
           PROVIDERS.find((x) => x.id === 'custom');
  }

  /**
   * 按接口地址反查是哪一家；认不出来就是「自定义」。
   * 先按整条地址精确匹配，再退到域名匹配。
   */
  function providerByEndpoint(url) {
    const u = (url || '').toLowerCase();
    if (!u) {
      return 'custom';
    }
    for (const p of PROVIDERS) {
      if (p.endpoint && u === p.endpoint.toLowerCase()) {
        return p.id;
      }
    }
    for (const p of PROVIDERS) {
      const host = PROVIDER_HOST[p.id];
      if (host && u.indexOf(host) >= 0) {
        return p.id;
      }
    }
    return 'custom';
  }

  /**
   * 把「当前是哪一家」同步到下拉、提示行、输入框的占位文字上。
   * **不动端点和模型名的值** —— 回填和「用户正在改」都不能被它覆盖。
   */
  function syncProvider(id) {
    const p = providerById(id);
    const sel = $('llmProviderSelect');
    const hint = $('llmProviderHint');
    const ep = $('llmEndpointInput');
    const md = $('llmModelInput');
    if (sel) {
      sel.value = p.id;
    }
    if (hint) {
      hint.textContent = p.hint || '';
    }
    if (ep) {
      ep.placeholder = p.id === 'custom' ? '自己填接口地址' : '留空用默认';
    }
    if (md) {
      md.placeholder = p.id === 'custom' ? '自己填模型名' : '留空用默认';
    }
  }

  /** 选中厂家 → 把端点和模型名填进两个框（两个框都还能再手改）。 */
  function applyProvider(id) {
    const p = providerById(id);
    const ep = $('llmEndpointInput');
    const md = $('llmModelInput');
    if (!ep || !md) {
      return;
    }
    syncProvider(p.id);
    if (p.id === 'custom') {
      /* 自定义：两个框留给用户手填，不动已有的内容 */
      return;
    }
    ep.value = p.endpoint;
    md.value = p.model;
  }

  /* ------------------------------------------------------------ 模型 Key */

  async function refreshKeyState() {
    const row = $('llmKeyState');
    try {
      const r = await fetch('/api/llm/key', { cache: 'no-store' });
      const d = await r.json();
      /* 顶部洋红卡：显示当前用的模型名（状态灯由 app.js 从 /api/status 管） */
      const model = $('chatModel');
      if (model) {
        model.textContent = d.model || '未配置';
      }
      if (row) {
        row.textContent = d.configured ? '已配置（末尾 ' + (d.suffix || '----') + '）' : '未配置';
      }
      /* 设置页「模型配置」那一行右侧的摘要 */
      const sum = $('settingsModel');
      if (sum) {
        sum.textContent = d.configured ? '已配置（' + (d.suffix || '----') + '）' : '未配置';
      }
      /* 端点与模型回填，方便看当前用的是哪套 */
      const ep = $('llmEndpointInput');
      const md = $('llmModelInput');
      const sel = $('llmProviderSelect');
      if (ep && document.activeElement !== ep) {
        ep.value = d.endpoint || '';
        /* 设备里存的端点属于哪一家，下拉就选中哪一家 */
        if (sel) {
          syncProvider(providerByEndpoint(d.endpoint));
        }
      }
      if (md && document.activeElement !== md) {
        md.value = d.model || '';
      }
    } catch (e) {
      /* 设备没响应：状态灯由 app.js 的 renderOffline() 管 */
    }
  }

  /** 轮询设备上的测试结果，直到出结果。 */
  async function awaitTest() {
    const msg = $('llmKeyMsg');
    msg.textContent = '测试中…';
    msg.className = 'tip';
    for (let i = 0; i < 60; i++) {
      await new Promise((r) => setTimeout(r, 300));
      let d;
      try {
        const r = await fetch('/api/llm/test', { cache: 'no-store' });
        d = await r.json();
      } catch (e) {
        msg.textContent = '测试失败，设备可能已掉线';
        msg.className = 'tip bad';
        return;
      }
      if (!d.done) {
        continue;
      }
      if (d.ok) {
        msg.textContent = '测试通过：' + (d.reply || '模型已响应');
        msg.className = 'tip ok';
      } else {
        msg.textContent = '测试失败：' + (d.error || '未知原因');
        msg.className = 'tip bad';
      }
      /* 测试的结论也要反映到状态灯上 */
      refreshKeyState();
      return;
    }
    msg.textContent = '测试超时，模型没在 18 秒内回应';
    msg.className = 'tip bad';
  }

  async function saveKey() {
    const input = $('llmKeyInput');
    const msg = $('llmKeyMsg');
    const key = input.value.trim();
    if (!key) {
      msg.textContent = '先粘贴一个 API Key';
      msg.className = 'tip bad';
      return;
    }
    const endpoint = ($('llmEndpointInput') || {}).value || '';
    const model = ($('llmModelInput') || {}).value || '';
    try {
      const r = await fetch('/api/llm/key', {
        method: 'POST',
        headers: { 'Content-Type': 'application/x-www-form-urlencoded' },
        body: 'key=' + encodeURIComponent(key) +
              '&endpoint=' + encodeURIComponent(endpoint) +
              '&model=' + encodeURIComponent(model),
      });
      if (!r.ok) {
        throw new Error('status ' + r.status);
      }
      const d = await r.json().catch(() => ({}));
      input.value = '';
      msg.textContent = '已保存';
      msg.className = 'tip ok';
      refreshKeyState();
      /* 设备会顺手测一次，等它的结论 */
      if (d.test_started) {
        awaitTest();
      }
    } catch (e) {
      msg.textContent = '保存失败，设备可能已掉线';
      msg.className = 'tip bad';
    }
  }

  /** 用表单里当前的配置试一下，不保存。 */
  async function testKey() {
    const btn = $('llmTestBtn');
    const msg = $('llmKeyMsg');
    const key = ($('llmKeyInput') || {}).value.trim();
    const endpoint = ($('llmEndpointInput') || {}).value || '';
    const model = ($('llmModelInput') || {}).value || '';
    btn.disabled = true;
    btn.textContent = '测试中';
    try {
      const r = await fetch('/api/llm/test', {
        method: 'POST',
        headers: { 'Content-Type': 'application/x-www-form-urlencoded' },
        body: 'key=' + encodeURIComponent(key) +
              '&endpoint=' + encodeURIComponent(endpoint) +
              '&model=' + encodeURIComponent(model),
      });
      const d = await r.json().catch(() => ({}));
      if (!d.ok) {
        msg.textContent = '测试失败：' + (d.error || '未知原因');
        msg.className = 'tip bad';
        btn.disabled = false;
        btn.textContent = '测试';
        return;
      }
      await awaitTest();
    } catch (e) {
      msg.textContent = '测试失败，设备可能已掉线';
      msg.className = 'tip bad';
    }
    btn.disabled = false;
    btn.textContent = '测试';
  }

  async function clearKey() {
    const msg = $('llmKeyMsg');
    try {
      const r = await fetch('/api/llm/key/clear', { method: 'POST' });
      if (!r.ok) {
        throw new Error('status ' + r.status);
      }
      $('llmKeyInput').value = '';
      msg.textContent = '已清除';
      msg.className = 'tip ok';
      refreshKeyState();
    } catch (e) {
      msg.textContent = '清除失败，设备可能已掉线';
      msg.className = 'tip bad';
    }
  }

  /* ------------------------------------------------------------ 绑定 */

  function init() {
    const form = $('chatForm');
    const input = $('chatInput');

    if (form) {
      form.addEventListener('submit', (e) => {
        e.preventDefault();
        send();
      });
    }
    if (input) {
      input.addEventListener('input', () => autoGrow(input));
      /* 回车发送，换行用 Shift+回车 */
      input.addEventListener('keydown', (e) => {
        if (e.key === 'Enter' && !e.shiftKey) {
          e.preventDefault();
          send();
        }
      });
    }

    const sel = $('llmProviderSelect');
    if (sel) {
      /* 选一家 → 自动填端点和模型名 */
      sel.addEventListener('change', () => applyProvider(sel.value));
    }
    const epInput = $('llmEndpointInput');
    if (epInput) {
      /* 手改了接口地址 → 下拉跟着变（认得出是哪家就选中哪家，认不出就自定义） */
      epInput.addEventListener('input', () => {
        syncProvider(providerByEndpoint(epInput.value));
      });
    }

    const toggle = $('llmKeyToggle');
    if (toggle) {
      toggle.addEventListener('click', () => {
        const field = $('llmKeyInput');
        const hidden = field.type === 'password';
        field.type = hidden ? 'text' : 'password';
        toggle.textContent = hidden ? '隐藏' : '显示';
      });
    }
    const save = $('llmKeySave');
    if (save) {
      save.addEventListener('click', saveKey);
    }
    const clear = $('llmKeyClear');
    if (clear) {
      clear.addEventListener('click', clearKey);
    }
    const test = $('llmTestBtn');
    if (test) {
      test.addEventListener('click', testKey);
    }

    /* 切到会话页 / 模型配置页时刷新一次 Key 状态 */
    window.addEventListener('hashchange', () => {
      if (location.hash === '#session' || location.hash === '#llm') {
        refreshKeyState();
      }
      if (location.hash === '#session') {
        /* 进会话页先看一眼设备那边有没有待显示的内容（任务执行完的通知） */
        idlePoll();
      }
    });

    /* 空闲时每 3 秒看一眼：任务执行完的通知是这么冒出来的 */
    setInterval(idlePoll, 3000);

    /* 每次打开/刷新页面，让设备查一次任务冲突 —— 有就往会话里塞一条提醒。
       只在这里调一次：放进轮询里会没完没了地刷屏。 */
    fetch('/api/chat/conflicts', { cache: 'no-store' })
      .then(() => idlePoll())
      .catch(() => { /* 板子没连上就算了 */ });

    refreshKeyState();
  }

  init();
})();
