#!/bin/bash
# ESP32-C5 USB 透传守护：芯片复位导致 USB 重新枚举后，自动把设备重新 attach 进 WSL。
# 用法：setsid nohup bash hardware/usb_watchdog.sh >/tmp/usb-watchdog.log 2>&1 &
# 退出：pkill -f usb_watchdog.sh

ESP_VID_PID="303a:1001"   # ESP32-C5 原生 USB Serial/JTAG
LOG=/tmp/usb-watchdog.log

# 节点检查必须用通配符：芯片复位导致 USB 重新枚举时，WSL 侧的 cdc_acm 会分配
# 新的设备号（/dev/ttyACM0 → /dev/ttyACM1），写死 ttyACM0 会误判成"设备在线"。
has_node() { ls /dev/ttyACM* >/dev/null 2>&1; }

fail_count=0
while true; do
    if has_node; then
        fail_count=0
        sleep 1
        continue
    fi

    # 节点消失后稍等一下再重连：esptool 烧录复位时也在等 USB 重新枚举，
    # 两边同时 attach 会把连接搞断。等 1 秒足够让主机侧完成重新枚举。
    sleep 1

    # BUSID 每次动态查（插拔/换口会变）
    BUSID=$(usbipd list 2>/dev/null | awk -v ids="$ESP_VID_PID" '
        /^Connected:/{f=1;next} /^Persisted:/{f=0}
        f && $2==ids {print $1; exit}')
    if [ -z "$BUSID" ]; then
        echo "$(date +%T) 设备不在 Windows 上，等待" >>"$LOG"
        sleep 3
        continue
    fi

    out=$(usbipd attach --busid "$BUSID" --wsl 2>&1)
    if has_node; then
        echo "$(date +%T) 已重新 attach (busid=$BUSID) 节点=$(ls /dev/ttyACM* 2>/dev/null | tr '\n' ' ')" >>"$LOG"
        fail_count=0
    else
        fail_count=$((fail_count + 1))
        echo "$(date +%T) attach 失败(第${fail_count}次) busid=$BUSID: ${out}" >>"$LOG"
        # 连续失败说明可能挂在了一个失效的 client 上，detach 后重来
        if [ "$fail_count" -ge 3 ]; then
            usbipd detach --busid "$BUSID" >>"$LOG" 2>&1
            fail_count=0
        fi
    fi
    sleep 2
done
