#!/usr/bin/env bash
# 工具判定层的主机端单元测试。
#
# tools.c 是模型与硬件之间唯一的闸门，判定逻辑必须能在主机上验：
# 尤其是「越界要拒绝而不是钳制」这类边界，硬件在环跑一次代价太大。
#
# 用法：components/agent/test/run_host_test.sh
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
    -I"$HERE/.." -I"$CJSON" \
    "$HERE/test_tools.c" "$HERE/../tools.c" "$CJSON/cJSON.c" \
    -lm -o "$OUT/test_tools"

"$OUT/test_tools"
