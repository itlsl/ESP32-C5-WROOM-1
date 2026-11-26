#!/usr/bin/env bash
# chat.js 的主机端逻辑测试：用最小 DOM 桩跑一遍「提问 → 轮询 → 气泡更新」。
# 不需要浏览器，也不需要设备在线。
set -e
here="$(cd "$(dirname "$0")" && pwd)"
node "$here/chat_dom_test.js" "$here/../www/chat.js"
