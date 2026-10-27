# Minecraft Ore Lamp · Mountain Light

ESP-IDF 矿石灯固件，内置中文 RGBW 控制网页。已在 ESP32-S3 上编译、烧录；当前硬件配置为 GPIO 13、8 颗 GRBW 顺序的 RGBW 灯珠。三通道 WS2812 灯带需要调整像素格式和驱动时序。

## 网页控制

连接设备网络后访问串口日志中的 IP。网页资源全部内置，无外部字体、脚本或云端依赖，支持手机和桌面浏览器。

- 钻石、红石、铁矿、金矿四种光色预设，以及自定义 RGB 和独立白光。
- 整体亮度 0–100%，开关灯保留当前颜色与亮度；重启恢复钻石色、100% 亮度。
- 打开网页只读取设备状态，不改变灯光；拖动滑块合并请求并按顺序发送。
- 连接状态、请求超时和重试提示；每 15 秒读取一次状态，多客户端可同步实际设置。

## Wi-Fi 模式

在 `components/makerhub.h` 中选择 `MAKERHUB_WIFI_MODE` 后重新编译：

| 模式 | 行为 |
| --- | --- |
| `MAKERHUB_WIFI_MODE_HOST`（默认） | STA 模式，优先使用 NVS 配置，否则使用 `STA_SSID` / `STA_PASS`；断线后周期重连，延迟联网后也会启动网页。 |
| `MAKERHUB_WIFI_MODE_SOFTAP` | 创建无密码热点 `MountainLight_xxxx`，后缀为 SoftAP MAC 最后两字节；连接后访问 `http://192.168.4.1/`，最多 4 个客户端。 |

SoftAP 不扫描周围网络，也不启动 NTP。串口可以保存路由器配置，切换到 STA 固件后生效。自定义字段在两种模式下均可使用。

`MAKERHUB_SOFTAP_IDLE_MS` 默认 60000：客户端连续 60 秒未打开网页或成功调节灯光会被断开；后台状态轮询不算操作。设为 0 可关闭该功能。

`MAKERHUB_WIFI_ENABLED`、`MAKERHUB_WIFI_SCAN_ENABLED`、`MAKERHUB_NTP_ENABLED` 等宏支持编译器覆盖。

## 构建与烧录

已使用 ESP-IDF 5.3.2 工具链验证，工程目标为 `esp32s3`：

```sh
. /path/to/esp-idf/export.sh
idf.py build
idf.py -p /dev/ttyACM0 flash monitor
```

按 `Ctrl-]` 退出监视器。烧录不擦除已有 NVS 网络和自定义配置。

## HTTP 接口

- `GET /api/state`：读取当前逻辑 RGBW、亮度和开关，不改变灯光。
- `GET /api/color?r=0&g=255&b=255&w=0&brightness=100&power=1`：应用设置，成功后返回实际状态 JSON。

`r/g/b/w` 必填，范围 0–255。`brightness`（0–100）和 `power`（0/1）可省略，保留原值。非整数、缺少必填参数或越界参数返回 HTTP 400，且不会改变灯光。驱动失败返回 HTTP 500。

```json
{"r":0,"g":255,"b":255,"w":0,"brightness":100,"power":true}
```

状态中的 RGBW 是未乘亮度的颜色，关灯不会清空这些值。

## MakerHub 串口协议

UART0，115200、8N1。PC → 设备：

```text
AA 55 | CMD | LENGTH（2 字节，小端）| JSON UTF-8 | CRC16（2 字节，小端）
```

CRC 为 Modbus CRC16，初始值 `0xFFFF`，多项式 `0xA001`，覆盖 `CMD + LENGTH + DATA`，负载上限 1024 字节。`CMD=0x01` 更新配置，`CMD=0x02` 查询状态。设备 → PC 为 JSON 加换行，与启动和运行日志共用串口，客户端应按 `msg_type` / `seq` 匹配响应。未完成帧超过 1 秒没有收到字节会重置解析。

```json
{"seq":1,"config":{"wifi":{"ssid":"MyWiFi","password":"12345678"},"custom_data":{"slot1":"hello","slot2":"","slot3":""}}}
```

- 可以只提交 `wifi` 或 `custom_data`，省略字段保留原值；空字符串会清空自定义字段。
- SSID 最多 32 字节；密码为空表示开放网络，或为 8–63 字节口令 / 64 位十六进制 PSK；每个自定义字段最多 128 字节。
- 无效输入返回错误 ACK，且不会保存。配置以单个版本化 NVS blob 保存，兼容读取原来的独立字符串键；新格式写入后，旧版本固件不会读取新配置。
- 只有 Wi-Fi 配置变化才触发重连；SoftAP 模式不立即应用路由器配置。ACK 表示保存/应用请求的结果，联网成功需查看后续状态。
- 状态包含内部 RAM、独立 PSRAM、网络模式/扫描结果、自定义字段、运行时间和 NTP 同步标志。CPU 统计未启用时返回 `usage_pct: null`、`available: false`。

```sh
python uart_test.py --port /dev/ttyACM0
python uart_test.py --port /dev/ttyACM0 --set-config \
  --wifi-ssid MyWiFi --wifi-pass 'your-password'
```

`makerhub_init()` 从 `app_main` 调用；事件回调应在初始化前注册。`wifi_wait_connected(0)` 只检查一次，负值无限等待。`wifi_get_ip()` 保证有效缓冲区以 NUL 结尾。

NTP 默认 UTC+8，支持 UTC−12 至 UTC+14，并拒绝 NaN/Infinity。`makerhub_ntp_get_time()` 和 `makerhub_ntp_get_local_time()` 的 `now` 都是 UTC Unix 时间戳；后者仅对输出的 `struct tm` 应用时区偏移。

## 回归检查

```sh
# 需 pyserial 和已烧录的开发板；临时修改 slot1，检查重启保存/清空，结束时恢复原值。
python tests/device_test.py --port /dev/ttyACM0

# 严格编译各功能开关分支（先完成 idf.py build）。
python tests/build_variants.py

# 连接设备网络后的真机 HTTP 测试，结束时恢复灯光。
python tests/http_test.py --url http://DEVICE_IP

# 浏览器测试使用模拟设备 API，验证网页逻辑和响应式布局。
python -m pip install playwright
python -m playwright install chromium
python tests/web_ui_test.py
```

浏览器测试支持 `CHROMIUM_PATH` 指定已有浏览器，截图输出到 `/tmp/ore-desktop.png` 与 `/tmp/ore-mobile.png`。真机 HTTP 验证需要运行环境能访问设备所在网络。
