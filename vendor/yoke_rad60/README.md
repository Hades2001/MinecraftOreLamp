# 本地 Yoke-RAD60 / AT6010 HCI 适配

基于 `https://github.com/Ryzobee/ryzobee-idf-components` 的
`89edbf36d2dccdae27748e4b3bae341f27b9b8c5` 提交中 `components/yoke_rad60`，保留 MIT LICENSE。
由 `main/idf_component.yml` 的 `override_path` 引入；不要修改或复制回 `managed_components`。

本机模块 SDK 0.5.0、硬件 1.1、115200 baud。原组件仅解码 `TYPE=0x0A`；
本地版本依据工程 `doucment/AT6010_SOC_HCI Protocol_V1.0.pdf` 扩展：

- `0x59` 回复：16 位小端累加和；`0x5A` 上报：8 位累加和。
- 3.2.6 节：每 200 ms 只读查询 `0x30`，解码完整 20 字节感应结果。
- 3.4.1 / 3.4.4 / 3.4.6 节：解码上报类型 0 / 3 / 5；保留原有 0x0A。
- 保留毫米精度与有符号角度；原有 `range_val` 仍为截断的厘米兼容字段。
- 完整结果保留感应标志、距离/角度置信度和帧索引；置信度低于 12 / 8 时对应测量可能不准确。
- HCI V1.0 中速度是保留字段，不作为有效速度输出。分区格式最多三个目标。
- `is_comm_ok` 反映最近 2 秒有效通信；`detection_valid` 只在检测结果不超过
  1500 ms、通信正常且雷达未明确关闭时为真。开关状态 ACK 不刷新检测时间。
- `yoke_rad60_init_with_baud` 在创建接收任务之前设置波特率，避免启动时速率切换。
- 未支持的测高/占位/心率等类型计入 `unsupported_frames`，不误译为普通目标。
- 不发送参数修改、波特率切换、复位或持久化命令。

`src/at6010_hci.c` 是不依赖 ESP-IDF 的解析核心。运行主机测试：

```sh
cc -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined -g \
  -I vendor/yoke_rad60/include -I vendor/yoke_rad60/src \
  tests/at6010_hci_test.c vendor/yoke_rad60/src/at6010_hci.c -o /tmp/ore-hci-test
ASAN_OPTIONS=detect_leaks=0 /tmp/ore-hci-test
```

测试包含真实捕获的 25 字节回复、校验失败、噪声/粘包/逐字节分片、短包、负角度、
毫米单位、无人结果、三个分区、旧格式以及畸形输入。关闭 LeakSanitizer 仅为兼容
ptrace 沙箱；AddressSanitizer 与 UndefinedBehaviorSanitizer 仍启用。
