# main — 入口层

程序入口。职责：打印硬件真值 + 维持心跳。

## 版面

```
main/
├── CMakeLists.txt    组件注册（SRCS / INCLUDE_DIRS / REQUIRES）
├── README.md         本文件
└── hello_c5.c        全部逻辑
```

## 初始化顺序

1. `app_main` 打印 ESP-IDF 版本
2. `log_hardware_info()` 依次打印：
   - 芯片核数（`esp_chip_info`）
   - Flash 实际容量（`esp_flash_get_size`）
   - 剩余空闲堆（`esp_get_free_heap_size`）
3. 进入死循环，每 5 秒打一条心跳

## 对外接口

无。`app_main` 是唯一入口，全部逻辑是文件内的 `static` 函数。

## 依赖

| 组件 | 用途 |
|---|---|
| `spi_flash` | `esp_flash_get_size`（IDF v6.x 里 `esp_flash` 组件已并入 `spi_flash`） |
| `freertos` | `vTaskDelay` |
| `esp_system` | `esp_get_free_heap_size` / `esp_get_idf_version` |
| `esp_hw_support` | `esp_chip_info` |

## 踩过的坑

- **`printf` 收不到**：控制台是 USB Serial/JTAG，`printf` 需要 `esp_vfs_dev_usb_serial_jtag_use_driver()` 之类的驱动注册才走 USB。本工程统一用 `ESP_LOGI`，它默认就写到 USB 控制台通道
- **PSRAM 相关的 API 在 `CONFIG_SPIRAM=n` 时不链接**：`esp_psram_get_size` / `esp_psram_is_initialized` 会报 undefined reference，必须用 `#if CONFIG_SPIRAM` 包起来
- **本板无 PSRAM**：开着 `CONFIG_SPIRAM=y` 会在 `cpu_start` 阶段 abort（`Failed to init external RAM!`），进不到 `app_main`
