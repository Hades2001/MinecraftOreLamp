# Minecraft Ore Lamp · Mountain Light

ESP-IDF 矿石灯固件，内置英文 RGBW 控制网页。使用组件管理器接入 `yoke_rgbw` 和 `yoke_rad60`，目标为 ESP32-S3、IDF 5.3。

| 模块 | 接口 | 信号 | 配置 |
| --- | --- | --- | --- |
| Yoke-RGBW | RS-port3 | DATA GPIO13 | 8 颗 GRBW 灯珠 |
| Yoke-RAD60 | RS-port1 | MCU TX GPIO15、RX GPIO16 | UART1，115200、8N1（本机模块实测） |
| LIS2DW12TR | 板载系统 I²C | SDA GPIO41、SCL GPIO40 | 0x18/0x19 自动识别，WHO_AM_I=0x44 |
| PC 串口 | `/dev/ttyACM0` | MakerHub UART0 | 115200、8N1 |

RGBW 输出由 `yoke_rgbw` 负责；亮度缩放与关灯保留颜色的行为不变。雷达独立采样，不自动改变灯光。

本机 RAD60 的状态/版本查询仅在 115200 波特率下返回有效校验帧。应用通过 `yoke_rad60_init_with_baud` 按 `ORE_RADAR_BAUD_RATE`（默认 115200）初始化，不改写雷达内部配置。更换为出厂 921600 波特率模块时需调整该宏并重新编译。

本地 `vendor/yoke_rad60` 按工程内 AT6010 HCI V1.0 PDF 扩展原组件：每 200 ms 查询 `0x30` 完整感应信息，解析毫米距离、有符号角度、置信度和帧索引；同时支持主动上报类型 0/3/5，兼容旧版 0x0A。只收到开关状态回复不再被当作有效检测数据。补丁来源与解析测试见 [本地驱动说明](vendor/yoke_rad60/README.md)。

## 轻叩切换矿石

轻叩灯体时，按 **钻石 → 红石 → 铁矿 → 金矿 → 钻石** 循环。与网页预设使用相同 RGBW 值，自定义颜色下首次轻叩回到钻石。每次切换将亮度恢复为 **100%**，保留开关状态：关闭时只更新预选颜色及亮度，不点亮；重启仍恢复钻石色、100% 亮度。网页自动同步物理操作后的颜色。

板载 LIS2DW12TR 使用 RootMaker 系统 I²C 共享总线，启动时仅探测 0x18/0x19 并校验芯片身份，匹配后配置单击识别；本机已实测地址 0x19、WHO_AM_I=0x44。按 [ST AN5038 §5.6](https://www.st.com/resource/en/application_note/an5038-lis2dw12-alwayson-3axis-accelerometer-stmicroelectronics.pdf) 设置 400 Hz、±2 g、默认三轴 187.5 mg 阈值、60 ms 冲击窗口和 10 ms 安静窗口。默认阈值比此前确认合适的 250 mg 再降低一档，便于稍轻的敲击。开启锁存并每 20 ms 读取 TAP_SRC，不依赖 MCU 中断引脚；默认 180 ms 软件防抖和启动后 500 ms 稳定时间。

检测在独立任务运行，无网络也能切换；与 HTTP 更新共用灯光互斥锁。加速度计未连接或通信失败时保留网页与灯光功能，周期重试初始化。当前参数需结合实际外壳敲击测试校准，不把倾斜/持续移动直接视为轻叩。

网页提供 **1–10 档灵敏度滑条**，向右更灵敏，默认 **8 档（187.5 mg）**；7 档对应此前的 250 mg，1 档为 625 mg，10 档为 62.5 mg。拖动后自动提交，连续拖动合并待保存值；保存失败自动重试，无需点击保存。设置写入 NVS，重启读取上次选择；无有效保存值时采用默认 8 档。即使传感器暂未就绪，也能保存设置，恢复通信后应用。

网页还提供 **Tap debounce** 滑条：50–1000 ms，步长 10 ms，默认 **180 ms**（原为 350 ms）。较短时间允许更快连续敲击，较长时间过滤重复振动。调整立即作用于最近一次有效敲击后的间隔，不触发传感器重配置；启动/灵敏度重配置后的 500 ms 稳定期独立保留。

两项设置以单个 NVS 值 `ore_lamp/tap_cfg_v1` 一起保存，避免中断写入导致参数配对不一致；升级时兼容旧 `tap_sens`，保留原灵敏度并采用默认 180 ms。重复相同设置不重复写入。

灵敏度保存成功后由传感器任务重新配置并逐项读回，网页确认实际应用后显示“Applied and saved”；更改灵敏度时保留 500 ms 稳定期，避免配置切换产生伪敲击。灵敏度与防抖时间持久化，灯光开关、亮度、颜色仍按原有规则重启恢复。

`GET /api/tap` 返回芯片就绪、地址、身份、读取/事件/接受计数、错误计数、XYZ 加速度（mg），以及 `debounce_ms`（当前防抖时间）、`sensitivity`（保存值/默认值）、`applied_sensitivity`（已读回的芯片设置）、`threshold_mg`（所选阈值），可用于实机排查。`POST /api/tap/config` 接收 `{"sensitivity":8}`、`{"debounce_ms":180}` 或两项同时提交，省略项保留。灵敏度只接受 1–10 的整数，防抖只接受 50–1000 且为 10 的倍数的整数；非法参数返回 400，保存失败返回 500，成功返回当前诊断状态。`accepted` 是通过去抖的单击数；RGBW 写入失败时不会更新逻辑颜色，串口会记录错误。

```sh
cc -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined -I main tests/ore_tap_test.c -o /tmp/ore-tap-test
ASAN_OPTIONS=detect_leaks=0 /tmp/ore-tap-test
# 实机网页及 NVS 验证；需 IDF Python + Playwright/Chromium，会复位两次
python tests/tap_settings_test.py --url http://DEVICE_IP --port /dev/ttyACM0
```

## 网页控制

连接设备网络后访问串口日志中的 IP。网页资源全部内置，无外部字体、脚本或云端依赖，支持手机和桌面浏览器。

- 钻石、红石、铁矿、金矿四种光色预设，每次选择均点亮并恢复 **100% 亮度**。保留原色相，RGBW 分别为 `(0,255,255,0)`、`(255,0,0,0)`、`(0,0,0,255)`、`(255,136,0,0)`；金矿绿色 136 用于保持暖金色，不是整体亮度限制。自定义 RGB 和独立白光仍可调节。
- 整体亮度 0–100%，开关灯保留当前颜色与亮度；重启恢复钻石色、100% 亮度。
- 打开网页只读取设备状态，不改变灯光；拖动滑块合并请求并按顺序发送。
- 连接状态、请求超时和重试提示；每 750 毫秒读取一次状态，多客户端可同步实际设置。

## Wi-Fi 模式

在 `components/makerhub.h` 中选择 `MAKERHUB_WIFI_MODE` 后重新编译：

| 模式 | 行为 |
| --- | --- |
| `MAKERHUB_WIFI_MODE_HOST`（默认） | STA 模式，优先使用 NVS 配置，否则使用 `STA_SSID` / `STA_PASS`；默认尝试 3 次，连续失败后自动回退 SoftAP；两种网络就绪后均会启动网页。 |
| `MAKERHUB_WIFI_MODE_SOFTAP` | 创建无密码热点 `MountainLight_xxxx`，后缀为 SoftAP MAC 最后两字节；连接后访问 `http://192.168.4.1/`，最多 4 个客户端。 |

SoftAP 不扫描周围网络，也不启动 NTP。HOST 固件回退到热点后，通过串口提交 Wi-Fi 配置即可重新连接路由器，无需重新烧录；显式 SoftAP 固件保存配置，切换到 HOST 固件后使用。自定义字段在两种模式下均可使用。

MakerHub 从 `SkeletonLamp` 分支同步，保留主分支的热点名称和 60 秒空闲断开默认值。`makerhub_wifi_set_auto_softap(bool)` 控制失败回退（默认开启），`makerhub_wifi_set_max_failures(unsigned)` 设置失败次数（1–255，默认 3，包含首次尝试），可在初始化前调用。成功获取 IP 后计数清零；关闭自动回退时，达到上限后停止重试，重新提交 Wi-Fi 配置可再尝试。策略只保存在 RAM。`makerhub_wifi_get_state()` 与 `makerhub_wifi_is_softap()` 返回实际运行状态。

Zoner 通信按 [串口物理层约定](doucment/串口物理层约定.md) 执行：下行二进制帧带 CRC16，上行完整 JSON 行。CPU 不进行统计，固定返回 `usage_pct=0, available=false`，修复旧 `null` 值被 Zoner 拒绝的问题。

`MAKERHUB_SOFTAP_IDLE_MS` 默认 60000：客户端连续 60 秒未打开网页或成功调节灯光会被断开；后台状态轮询不算操作。设为 0 可关闭该功能。

`MAKERHUB_WIFI_ENABLED`、`MAKERHUB_WIFI_SCAN_ENABLED`、`MAKERHUB_NTP_ENABLED` 等宏支持编译器覆盖。

## 构建与烧录

已使用 ESP-IDF 5.3.2 工具链验证，工程目标为 `esp32s3`：

```sh
getidf5d3
idf.py build
idf.py -p /dev/ttyACM0 flash monitor
```

按 `Ctrl-]` 退出监视器。烧录不擦除已有 NVS 网络和自定义配置。

非交互 shell 不加载别名时，可执行 `. /home/hades/esp_idf5d3/esp-idf/export.sh`。
`main/idf_component.yml` 从 [组件仓库](https://github.com/Ryzobee/ryzobee-idf-components) 固定提交 `89edbf36d2dccdae27748e4b3bae341f27b9b8c5` 获取 RGBW 驱动；雷达使用基于同一提交的 `vendor/yoke_rad60` 本地协议扩展，通过组件管理器 `override_path` 加载。公共依赖锁定为注册表 `ryzobeezero/rootmaker_utils 1.0.0`。提交 `dependencies.lock` 及 `vendor/`，不提交自动下载的 `managed_components/`。首次构建需能访问 GitHub 和乐鑫组件注册表。

## HTTP 接口

- `GET /api/state`：读取当前逻辑 RGBW、亮度和开关，不改变灯光。
- `GET /api/color?r=0&g=255&b=255&w=0&brightness=100&power=1`：应用设置，成功后返回实际状态 JSON。
- `GET /api/radar`：读取雷达通信、检测有效性、目标、距离（mm 和 cm）、角度（度）、置信度与帧计数。`0x30` 查询返回一个综合目标，分区上报最多三个目标。不改变灯光，也不计入 SoftAP 用户活动。

`r/g/b/w` 必填，范围 0–255。`brightness`（0–100）和 `power`（0/1）可省略，保留原值。非整数、缺少必填参数或越界参数返回 HTTP 400，且不会改变灯光。驱动失败返回 HTTP 500。

```json
{"r":0,"g":255,"b":255,"w":0,"brightness":100,"power":true}
```

状态中的 RGBW 是未乘亮度的颜色，关灯不会清空这些值。

雷达主要字段示例（还包含接收/检测/不支持/非法负载计数）：

```json
{"uptime_ms":12000,"baud_rate":115200,"comm_ok":true,"detection_valid":true,"detected":true,"source":48,"age_ms":80,"frame_index":37785,"range_confidence":16,"angle_confidence":16,"target_count":1,"targets":[{"id":0,"range_mm":1584,"range_cm":158.4,"angle_deg":-34,"velocity_cm_s":null}]}
```

连续 2 秒没有有效通信时 `comm_ok=false`；检测数据超过 1500 ms 未更新、通信断开或雷达明确关闭时 `detection_valid=false`，目标列表清空，不能当作有效的“无人”测量。初始化或快照读取失败返回 HTTP 503。快照为组件缓存，`detection_frames` 与传感器 `frame_index` 可用于验证更新。

`source=48` 为 `0x30` 查询结果，0/3/5 为文档上报，10 为旧格式。PDF 将速度列为保留字段，因此 HCI 结果的 `velocity_cm_s=null`，不伪造为有效零速度。HCI 的 `id` 为结果序号，不是跟踪 ID。距离置信度小于 12 或角度置信度小于 8 时，对应值可能不准确；未做外部仪器标定。串口每 2 秒记录快照，真机测试检查检测帧与帧索引持续更新。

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

# 重启并采集启动/雷达日志；要求观察到目标（雷达前需有可检测物体）。
python tests/hardware_smoke.py --port /dev/ttyACM0 --require-target
python tests/radar_test.py --url http://DEVICE_IP --seconds 30 --require-target

# 浏览器测试使用模拟设备 API，验证网页逻辑和响应式布局。
python -m pip install playwright
python -m playwright install chromium
python tests/web_ui_test.py
```

浏览器测试支持 `CHROMIUM_PATH` 指定已有浏览器，截图输出到 `/tmp/ore-desktop.png` 与 `/tmp/ore-mobile.png`。真机 HTTP 验证需要运行环境能访问设备所在网络。
串口测试须依次执行，运行前退出 `idf.py monitor`。HTTP 测试涵盖四种预设、独立 R/G/B/W、亮度 0/1/50/100%、开关与非法参数，结束时恢复原灯光；驱动返回成功不能替代对实际发光的观察。

无雷达通信时，可构建独立诊断版本。该版本先发送 RGBW 测试色、检查像素边界，再在 GPIO15/16、921600 波特率下发送 5 次只读雷达状态查询并统计 5 秒原始接收字节；之后断开 MCU TX 输出，在两个信号脚上依次按 921600/115200/256000/230400/460800/9600 波特率各监听 1 秒，记录接收量和结束时的逻辑电平。随后按上述速率使用原 TX15/RX16 方向查询状态与版本，检查是否存在非默认速率的静默模块。之后还会以 115200 发送 20 次 `0x30` 查询并记录原始回复。最后释放资源，进入正常应用。不会发送模块配置命令或修改 NVS。正常构建不包含此组件。

```sh
idf.py -B build/diagnostics -D EXTRA_COMPONENT_DIRS="$PWD/tests/diagnostic_component" build
idf.py -B build/diagnostics -p /dev/ttyACM0 flash monitor
# 测完退出 monitor，恢复正常版本，避免每次上电执行测试色：
idf.py -p /dev/ttyACM0 flash
```

## Ryzobee 平台接入

固件已增加 MQTT mTLS 接入、状态心跳、命令回执与签名 OTA 处理。
首次烧录、独立证书分区、OTA 公钥配置及测试方法见
[接入说明](doucment/ryzobee-integration.md)。未安装正式 OTA 发布公钥时设备会拒绝升级。
