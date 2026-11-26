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
        bubble.textContent = d.text;
        scrollToEnd();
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
  }

  /* ------------------------------------------------------------ 输入框 */

  /** 输入框随内容长高，最多长到 chat.css 里 .chat-input 的 max-height。 */
  function autoGrow(el) {
    el.style.height = 'auto';
    el.style.height = Math.min(el.scrollHeight, 132) + 'px';
  }

  /* ------------------------------------------------------------ 模型 Key */

  async function refreshKeyState() {
    const bar = $('chatKeyState');
    const row = $('llmKeyState');
    try {
      const r = await fetch('/api/llm/key', { cache: 'no-store' });
      const d = await r.json();
      if (bar) {
        /* 这一格在顶部的洋红身份卡里，行标题已经是「模型」 */
        bar.textContent = d.configured ? '已就绪' : '未配置 API Key';
        bar.classList.toggle('is-bad', !d.configured);
      }
      if (row) {
        row.textContent = d.configured ? '已配置（末尾 ' + (d.suffix || '----') + '）' : '未配置';
      }
      /* 端点与模型回填，方便看当前用的是哪套 */
      const ep = $('llmEndpointInput');
      const md = $('llmModelInput');
      if (ep && document.activeElement !== ep) {
        ep.value = d.endpoint || '';
      }
      if (md && document.activeElement !== md) {
        md.value = d.model || '';
      }
    } catch (e) {
      if (bar) {
        bar.textContent = '设备无响应';
        bar.classList.add('is-bad');
      }
    }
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
      input.value = '';
      msg.textContent = '已保存，去「会话」页就能聊了';
      msg.className = 'tip ok';
      refreshKeyState();
    } catch (e) {
      msg.textContent = '保存失败，设备可能已掉线';
      msg.className = 'tip bad';
    }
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

    /* 切到会话页时刷新一次 Key 状态 */
    window.addEventListener('hashchange', () => {
      if (location.hash === '#session') {
        refreshKeyState();
      }
    });

    refreshKeyState();
  }

  init();
})();
