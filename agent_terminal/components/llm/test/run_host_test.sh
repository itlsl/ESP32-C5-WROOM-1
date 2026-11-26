#!/usr/bin/env bash
# llm_sse 的主机端单元测试。
#
# SSE 解析是整个智能体链路里最容易出错的一环（行切分、字段路径、
# 末尾整块不能重复追加），而设备上没有 MiniMax 余额时没法真跑一遍正向流。
# 这里在主机上用同一份代码验证。
#
# 用法：components/llm/test/run_host_test.sh
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
PROJECT="$(cd "$HERE/../../.." && pwd)"
CJSON="$PROJECT/managed_components/espressif__cjson/cJSON"

if [ ! -f "$CJSON/cJSON.c" ]; then
    echo "找不到 cJSON 源码：$CJSON" >&2
    echo "先跑一次 idf.py build，把托管组件拉下来。" >&2
    exit 1
fi

OUT="$(mktemp -d)"
trap 'rm -rf "$OUT"' EXIT

gcc -std=c11 -Wall -Wextra -O1 \
    -DCJSON_CIRCULAR_LIMIT=10000 -DCJSON_NESTING_LIMIT=1000 \
    -I"$HERE/../include" -I"$CJSON" \
    "$HERE/test_sse.c" "$HERE/../llm_sse.c" "$CJSON/cJSON.c" \
    -lm -o "$OUT/test_sse"

"$OUT/test_sse"
