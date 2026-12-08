# Ryzobee 平台接入与 OTA

固件构建版本默认 `1.1.1`；ESP32-S3 / ESP-IDF 5.3.x。协议依据本地
`ryzobee-device-firmware-docs/docs/firmware/` 的 2026-11-03 版本。

## 接入行为

- `app_main` 完成本地灯带、敲击传感器及雷达驱动初始化后，启动独立云任务。
- 从独立 `identity` NVS 分区读取身份包；核对 eFuse MAC、设备型号、Client ID、主题前缀、证书链、CN/SAN、客户端用途及公私钥匹配。
- 恢复上次时间基准，等待 STA 联网和 NTP 实际同步，再检查证书有效期。SoftAP 本身不算公网就绪。
- MQTT 5 / `mqtt.ryzobee.com:8883` / mTLS，保留服务器证书链、主机名及有效期校验。客户端证书与 MQTT 服务端 CA 分别使用证书包中的对应文件。
- 仅订阅本凭据的 `/commands`、`/ota`，均为 QoS 1。两次 SUBACK 成功后发送完整状态，此后每 30 秒发送一次，保留 OTA 能力字段。
- MQTT 断线按 1–60 秒及随机抖动重连；重连后重新订阅、上报状态和保存的任务结果。Wi-Fi 的原有重试/SoftAP 回退策略不变。
- 下行最大 65,536 字节，按偏移重组后入队；解析拒绝重复字段、尾部垃圾、内嵌 NUL 和过深嵌套。Flash 写入和 OTA 不在 MQTT 回调执行。
- 普通命令支持 `get_info`、`restart`，其他 action 返回 `unsupported_action`。重启任务先持久化，启动后返回结果。最近 16 个任务保存在 `cloud_state`；未过期记录不被淘汰，满时返回 `task_journal_full`。
- 状态中的 `firmware_version` 来自实际应用描述；`boot_id` 每次重启更换，`seq/message_id` 在本次启动内递增。

MQTT PUBACK 表示 broker 接收，不能单独证明后台业务入库。后台在线状态、任务业务结果需在平台设备档案核对。

## 分区和身份烧录

`partitions.csv` 保留原 `nvs=0x9000/0x6000`、`phy_init=0xf000/0x1000` 和首应用 `0x10000`。
两个 OTA 应用槽各 3 MiB；`otadata`、`identity` 和 `cloud_state` 独立。
身份材料不嵌入 `minecraft_ore_lamp.bin`，OTA 只更新备用应用槽。

首次从旧单应用布局迁移，需要串口更新 bootloader、分区表和应用；先备份设备 Flash。
不要整片擦除。通常的后续 OTA 不更新 bootloader 或分区表。

```bash
source /home/hades/idf5d3/esp-idf/export.sh
idf.py build
idf.py -p /dev/ttyACM0 flash
python tools/provision_ryzobee.py --certificate certificate \
  --hardware-version 1.0.0 --ota-public-key certificate/release-public.pem \
  --flash --port /dev/ttyACM0
```

身份工具在主机上先校验证书与私钥，再生成 `build/private/ryzobee-identity.bin`。
烧录前读取真实硬件 MAC，并检查设备上已安装的分区表与构建结果一致。
生成目录权限为 0700，身份镜像为 0600；临时含私钥文件自动删除。
`certificate/` 和 `build/` 已被 Git 忽略。身份镜像、Flash 备份不能当作通用固件分发。

这里只采用独立普通 NVS 存储；未启用 Flash/NVS 加密或烧录安全 eFuse。
现有证书包用于首次离线导入。**本次未实现在线证书双槽续签、设备 CSR 生成及 HTTPS 过期恢复**；
`certificate_renewal` 不会被误当作普通命令执行，续签时需离线导入新的完整证书包。

## 正式 OTA 的前置条件

设备身份私钥、设备 CA 和 MQTT 服务器 CA 都不是 OTA 发布验签公钥。
当前设备硬件版本已由用户确认为 `1.0.0`，发布公钥位于
`certificate/release-public.pem`，已验证为 P-256。后台设备档案也须配置为相同的硬件版本：

```bash
python tools/provision_ryzobee.py --certificate certificate \
  --ota-public-key certificate/release-public.pem \
  --hardware-version 1.0.0 --flash --port /dev/ttyACM0
```

这里的公钥从受控离线烧录渠道安装，后续固件下行消息不能添加信任公钥。
`key_id` 是公钥 SPKI DER 的 SHA-256。当前安装的发布公钥 ID 为：

```text
c2993ab600ea2d3112b8ed86c09209b90325b148ac403224280002ea602aebf2
```

设备已通过独立身份分区更新安装该公钥及硬件版本，重启后上报
`hardware_version="1.0.0"`、上述 `key_ids`、`max_image_size=3145728`、
`supports_rollback=true` 和 `ready=true`。设备已烧录的应用为 `1.1.0`，
新生成的 `1.1.1` 发布产物用于后续 OTA 验证。
后续重新导入身份时请保留这两个参数；省略它们会生成未安装 OTA 公钥/硬件版本的身份包。

固件已实现：

1. 校验任务 UUID、目标设备、期限、`simulated=false`、协议、型号、硬件版本和备用分区空间。
2. 对 Base64 解码后的清单原始字节执行 ECDSA P-256/SHA-256/DER 验签；核对签名清单与命令的全部固件元数据。
3. 只允许 `https://oss.ryzobee.com/device/` 下载，使用 ESP-IDF CA bundle 验证 HTTPS，拒绝自动重定向。
4. 流式写入备用应用分区，计算整个下载文件 SHA-256，严格核对大小，并由 `esp_ota_end` 校验 ESP 应用/芯片兼容性；另核对应用内版本和工程名。
5. 持久化阶段和目标分区后切换启动分区。重启后的应用完成本地初始化及身份/任务存储检查后确认镜像，并上报实际版本及 `healthy=true`；异常重启由 bootloader 回滚，旧应用报告失败。
6. URL 到期或 HTTP 401/403 时发送 `/events` 的 `ota_url_refresh`，最多 3 次、每次至少间隔 65 秒。刷新消息的任务/签名/元数据必须一致，不能扩大原任务有效期。下载从头重试，业务进度不倒退。
7. 已完成任务重投递返回原结果；正在等待新 URL 的任务不允许并行升级或远程重启。下载断电后保留旧应用并报告中断，不承诺断点续传。

成功升级仍需正式签名应用镜像和平台管理员任务派发。当前尚未完成真实 HTTPS 固件下载、OTA 切换及掉电回滚的端到端验收。
启用的 rollback 不等于 eFuse 防降级。后续发布镜像必须保留身份/任务存储及启动健康确认逻辑。

修改发布版本可使用 `idf.py -D PROJECT_VER=1.1.1 build`。平台签名清单版本必须与镜像内版本逐字一致。

## 1.1.1 OTA 发布产物

已按 `04-ota-release-key.md` 使用 `tools/otatools/firmware-sign.py` 生成：

- 应用镜像：`build/ota/minecraft_ore_lamp-1.1.1.bin`
- 签名清单：`build/ota/minecraft_ore_lamp-1.1.1.ota.json`
- 文件摘要：`build/ota/SHA256SUMS`

目标型号 `ESP32-S3`、硬件版本 `1.0.0`、固件版本 `1.1.1`，原始应用大小 1,224,576 字节。
应用 SHA-256 为 `300198a2dc5f94f0d95c09c9f2076be228fc96ed7e13527f8d43d949c9079cc3`。
签名使用上述已登记发布密钥，并通过 `certificate/release-public.pem` 验证。
现有 `.ota.json` 不可用于后续重新编译得到的不同镜像，镜像变化后必须重新签名。

本机通过 WSL 调用原 Windows 用户的 Python，使用 `--password-dpapi-file` 在 Windows 内解锁；
没有导出明文口令或重新生成发布密钥。工具原缺失的 `windows_key_store.py` 和 `core/ota_signing.py`
依赖已从原 Windows 项目及同版本文档包补齐到 `tools/otatools/`。

在平台“固件资源”配套上传上述 `.bin` 与 `.ota.json`，核对型号、硬件版本和版本后发布并派发 OTA。
本次仅构建、签名和离线验证，未上传、发布或串口烧录 `1.1.1`；设备保留 `1.1.0` 作为升级起点。

## 自动验证

纯协议测试（含 AddressSanitizer / UndefinedBehaviorSanitizer）：

```bash
cc -Wall -Wextra -Werror -fsanitize=address,undefined -g \
  -Icomponents -I"$IDF_PATH/components/json/cJSON" \
  tests/ryzobee_protocol_test.c components/ryzobee_protocol.c \
  "$IDF_PATH/components/json/cJSON/cJSON.c" -lm -o build/ryzobee-protocol-test
build/ryzobee-protocol-test
```

可选真机测试固件使用独立的公开测试签名向量，不安装测试私钥或更改正式信任公钥。
协议任务测试使用 `cloud_state/ryzobee_test` 临时命名空间，结束后清理，不向平台发布模拟结果。

```bash
python tests/generate_ryzobee_fixture.py
idf.py -D EXTRA_COMPONENT_DIRS=tests/ryzobee_component build
idf.py -p /dev/ttyACM0 app-flash
python tests/ryzobee_serial_test.py --selftest --require-connected

# 完成测试后恢复不含自测代码的应用。
idf.py -D EXTRA_COMPONENT_DIRS= build
idf.py -p /dev/ttyACM0 app-flash
python tests/ryzobee_serial_test.py --require-connected
python tests/build_variants.py
```

只在确认当前启动槽为 `ota_0` 时使用这里的 `app-flash` 命令；设备已 OTA 到其他槽时，
应根据实际启动分区安排串口维护，不能把刷写默认槽当作 OTA 更新。

2026-11-03 实机验证记录见 `tests/VALIDATION.md`；日志位于 `build/validation/ryzobee-*`。
