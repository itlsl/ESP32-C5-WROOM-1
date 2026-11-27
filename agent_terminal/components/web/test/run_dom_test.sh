#!/usr/bin/env bash
# 前端逻辑的主机端测试：用最小 DOM 桩跑一遍 app.js（路由/返回目标）
# 与 chat.js（提问 → 轮询 → 气泡更新）。不需要浏览器，也不需要设备在线。
set -e
here="$(cd "$(dirname "$0")" && pwd)"
node "$here/app_dom_test.js" "$here/../www/app.js"
node "$here/chat_dom_test.js" "$here/../www/chat.js"
