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

# 主机上没有 ESP-IDF 的 esp_err.h —— 造一个等价的替身
mkdir -p "$OUT/inc"
cat > "$OUT/inc/esp_err.h" <<'EOF'
#pragma once
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_NO_MEM 0x101
#define ESP_ERR_INVALID_ARG 0x102
#define ESP_ERR_INVALID_STATE 0x103
#define ESP_ERR_NOT_FOUND 0x105
EOF

# tools.c 会调任务模块的 task_check()（建任务的判定在那儿），
# 所以把 task.c 一起编进来；存储层用替身，不碰 flash。
TASK="$PROJECT/components/task"

gcc -std=c11 -Wall -Wextra -O1 \
    -DCJSON_CIRCULAR_LIMIT=10000 -DCJSON_NESTING_LIMIT=1000 \
    -I"$OUT/inc" -I"$HERE/.." -I"$TASK" -I"$TASK/include" -I"$CJSON" \
    "$HERE/test_tools.c" "$HERE/../tools.c" "$TASK/task.c" "$TASK/test/stub_store.c" \
    "$CJSON/cJSON.c" \
    -lm -o "$OUT/test_tools"

"$OUT/test_tools"
