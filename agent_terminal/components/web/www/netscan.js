'use strict';

/* 附近 WiFi 扫描与连接控件：控制台（设置 → 配置网络）和配网页共用一套。
   暴露 window.NetScan。 */

(function () {
  const LOCK_SVG =
    '<svg class="ap-lock" aria-hidden="true" viewBox="0 0 24 24">' +
    '<rect x="5" y="11" width="14" height="9" rx="2"/>' +
    '<path d="M8 11V8a4 4 0 0 1 8 0v3"/></svg>';

  const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

  /**
   * 扫一遍附近热点。
   *
   * 扫描要占住射频，SoftAP 这几秒发不出信标，手机会当场掉线，
   * 所以只有用户点了按钮才扫，绝不在进页面时自动扫。
   *
   * @returns {Promise<Array<{ssid:string,rssi:number,locked:boolean}>>}
   */
  async function scan() {
    try {
      await fetch('/api/scan?start=1', { cache: 'no-store' });
    } catch (e) {
      /* 发起失败也继续轮询，接口自己会回报状态 */
    }

    for (;;) {
      let d;
      try {
        const r = await fetch('/api/scan', { cache: 'no-store' });
        d = await r.json();
      } catch (e) {
        throw new Error('设备无响应');
      }
      if (!d.scanning) {
        return d.aps || [];
      }
      await sleep(800);
    }
  }

  /**
   * 把热点列表画进容器。
   *
   * @param container 列表容器
   * @param aps       热点数组
   * @param onSubmit  选中某个热点、填完密码后回调 (ssid, password)
   * @param opts      可选：
   *                  connectedSsid —— 正在连的网络，标「已连接」
   *                  onDisconnect  —— 点「断开连接」时回调 (ssid)
   *                  getPassword   —— async () => string，取已保存的密码来回填
   */
  function renderAps(container, aps, onSubmit, opts) {
    container.innerHTML = '';
    const connected = opts && opts.connectedSsid;

    if (!aps.length) {
      container.innerHTML = '<div class="ap-row ap-empty"><span class="ap-name">没扫到网络</span></div>';
      return;
    }

    aps.forEach((ap) => {
      const row = document.createElement('div');
      row.className = 'ap-row';

      const name = document.createElement('span');
      name.className = 'ap-name';
      name.textContent = ap.ssid;
      row.appendChild(name);

      const rssi = document.createElement('span');
      rssi.className = 'ap-rssi';
      rssi.textContent = ap.rssi + ' dBm';
      row.appendChild(rssi);

      if (ap.locked) {
        row.insertAdjacentHTML('beforeend', LOCK_SVG);
      }

      const isCurrent = connected && ap.ssid === connected;
      if (isCurrent) {
        row.classList.add('is-current');
        const tag = document.createElement('span');
        tag.className = 'ap-tag';
        tag.textContent = '已连接';
        row.appendChild(tag);
      }

      row.addEventListener('click', () => openForm(row, ap, onSubmit, opts, isCurrent));
      container.appendChild(row);
    });
  }

  /**
   * 展开某个热点的内联表单。
   *
   * 未连接的热点：密码框空着，按钮是「取消 / 连接」。
   * 已连接的热点：密码框回填之前保存的密码，按钮是「取消 / 断开连接」。
   */
  async function openForm(row, ap, onSubmit, opts, isCurrent) {
    const existing = row.nextElementSibling;
    if (existing && existing.classList.contains('ap-form')) {
      closeForm();
      return;
    }
    closeForm();

    row.classList.add('sel');

    const form = document.createElement('form');
    form.className = 'ap-form';
    form.innerHTML =
      '<div class="pw-wrap">' +
      '<input type="password" placeholder="WiFi 密码" autocomplete="off">' +
      '<button class="pw-toggle" type="button">显示</button>' +
      '</div>' +
      '<div class="ap-form-row">' +
      '<button class="btn btn-secondary" type="button">取消</button>' +
      '<button class="btn btn-primary" type="submit">' +
      (isCurrent ? '断开连接' : '连接') +
      '</button>' +
      '</div>';

    const input = form.querySelector('input');
    const submit = form.querySelector('.btn-primary');
    const toggle = form.querySelector('.pw-toggle');

    input.addEventListener('input', (e) => {
      if (!isCurrent) {
        submit.disabled = e.target.value.length === 0;
      }
    });

    /* 显示/隐藏密码：输入框类型在 password 与 text 之间切，按钮是纯文字 */
    toggle.addEventListener('click', () => {
      const show = input.type === 'password';
      input.type = show ? 'text' : 'password';
      toggle.textContent = show ? '隐藏' : '显示';
      toggle.setAttribute('aria-label', show ? '隐藏密码' : '显示密码');
      toggle.setAttribute('aria-pressed', show ? 'true' : 'false');
      input.focus();
    });

    form.querySelector('.btn-secondary').addEventListener('click', closeForm);
    form.addEventListener('submit', (e) => {
      e.preventDefault();
      submit.disabled = true;
      if (isCurrent) {
        if (opts && opts.onDisconnect) {
          opts.onDisconnect(ap.ssid);
        }
      } else {
        onSubmit(ap.ssid, input.value);
      }
    });

    row.after(form);

    if (isCurrent && opts && opts.getPassword) {
      /* 回填之前保存的密码：用户点「显示」就能直接看见 */
      try {
        const saved = await opts.getPassword();
        if (saved && form.isConnected) {
          input.value = saved;
        }
      } catch (e) {
        /* 取不到就留空 */
      }
    } else {
      input.focus();
    }
  }

  function closeForm() {
    const form = document.querySelector('.ap-form');
    if (form) {
      form.remove();
    }
    document.querySelectorAll('.ap-row.sel').forEach((r) => r.classList.remove('sel'));
  }

  window.NetScan = { scan: scan, renderAps: renderAps, closeForm: closeForm };
})();
