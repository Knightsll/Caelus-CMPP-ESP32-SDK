# CMPP OTA 测试固件

这是 ESP32-C3、4 MiB Flash 的独立测试应用，项目名为 `cmpp_ota_test`，profile 为 `caelus.ota-test.v1`。应用复用 MCP-Light 的配网、设备身份、mDNS 和 Bearer 验证，仅注册 `firmware.update`。测试应用不驱动灯控 UART 或继电器。为复用这块测试板的原配对，使用原应用的 NVS 命名空间 `cmpp_uart_light`。

## Dashboard 接口

从已配对的 `cmpp://manifest` 查找 `firmware.update`，以现有 `cmpp.execute` 工具提交 `cmpp.command.v1` 信封。目标为原设备 UID，`command_type` 为 `firmware.update.start`，`safety_class` 为 `irreversible`，`requires_ack` 为 `true`。可使用 `dry_run` 检查参数及当前是否可接单。固件不提供单独的上传或免鉴权入口。

| 参数 | 约定 |
| --- | --- |
| `url` | 设备能直接访问的 HTTP 或 HTTPS 应用镜像 URL，最长 512 字节。服务端需返回 200 和准确的 Content-Length，固件不跟随跳转。HTTPS 使用 ESP-IDF 证书包。 |
| `sha256` | 原始应用 .bin 文件的 SHA-256，64 位十六进制。摘要由配对调用方提供。 |
| `size` | 同一文件的字节数，整数 1 至 2,031,616。 |

`status=completed`、`effect=committed` 表示设备已启动异步更新。轮询 `cmpp://state` 的 `capabilities["firmware.update"]`，每次读取 `current_version`、`phase`、`bytes_received`、`size` 和 `error`。异步进度独立于信封的 `state_version`。相同命令的重发可命中当前启动周期的幂等缓存。另一个更新正在运行时，新命令返回 `update_in_progress`。

| phase | 含义 |
| --- | --- |
| `idle` | 当前版本可用，字节计数为零。 |
| `downloading` | 正在下载并写入非活动槽。 |
| `verifying` | 核对文件摘要、项目名和 ESP-IDF 应用格式。 |
| `rebooting` | 已选定下次启动分区。重新建立 MCP 会话，然后读取实际版本。 |
| `failed` | 本次尝试失败，`error` 给出原因。可用新的命令 ID 和幂等键重试。 |
| `rolled_back` | ESP-IDF 记录了另一槽的试运行失败，`current_version` 是恢复后的版本。 |

OTA 文件必须是与当前项目名匹配的 ESP32-C3 应用 .bin。文件校验、镜像验证均成功后才调用 `esp_ota_set_boot_partition`。试启动后，NVS、网络、CMPP 与 mDNS 就绪才调用 `esp_ota_mark_app_valid_cancel_rollback`。试运行阶段复位，或 90 秒内未完成启动，将由启用回滚的 bootloader 恢复前一槽。原厂单槽版本的恢复使用 USB 全片备份。

## 构建与测试

在 ESP-IDF v6.0.2 环境中，从本目录执行：

```sh
idf.py -DPROJECT_VER=1.0.0 build
```

应用为 `build/cmpp_ota_test.bin`。如需生成可区分版本的第二个镜像，将 `PROJECT_VER` 改为 `1.0.1` 并再次构建。首次串口迁移包括 bootloader、分区表、ota_0 应用和初始 otadata。NVS 与 PHY 维持原偏移。检查 `build/flasher_args.json` 可获得每个镜像的偏移和文件名。

| 分区 | 偏移 | 大小 |
| --- | --- | --- |
| nvs | 0x9000 | 0x6000 |
| phy_init | 0xf000 | 0x1000 |
| ota_0 | 0x10000 | 0x1f0000 |
| ota_1 | 0x200000 | 0x1f0000 |
| otadata | 0x3f0000 | 0x2000 |

`test_device.py` 是会实际更新设备的真板测试。运行前将测试板的现有 Bearer 载入环境变量 `CMPP_TEST_BEARER`。脚本检查设备 UID 与 profile，随后在开发机的本地接口启动临时 HTTP 服务，仅向指定板地址提供所选镜像：

```sh
python test_device.py BOARD_IPV4 EXPECTED_UID images/cmpp_ota_test-1.0.1.bin \
  --rollback-image tests/rollback-probe/build/cmpp_ota_test.bin
```

在 tests/rollback-probe 目录执行 idf.py build 可构建专用回滚测试镜像。它仅在 PENDING_VERIFY 状态下主动复位，测试脚本等候原版本重新报告 rolled_back，随后升级正式测试镜像。此过程只需 Wi-Fi。测试结束后脚本关闭临时镜像服务。

## 实板验证记录

2026-11-30 在 MAC 为 `EC:D6:1B:B5:01:F4` 的 ESP32-C3 rev v0.4 上完成，Flash 为 4 MiB XMC。原应用为单槽 `cmpp_uart_light 1.3.0`。串口迁移保留了 NVS 和 PHY 分区，沿用原 UID 与 Bearer。改用 Xiaomi_8DD9 后，在路由器附近以 USB 供电，以下测试均通过设备 Wi-Fi 完成。

- 未携带 Bearer 的请求返回 HTTP 401。已配对请求可读取 manifest 和实际运行版本。
- 非法大小被拒绝。dry-run 未改变设备状态。响应长度和摘要出错时，设备分别报告 `size_mismatch` 和 `sha256_mismatch`。
- `rollback-probe` 在待确认阶段复位，原版本重新连网后报告 `1.0.0 / rolled_back / trial_boot_failed`。
- 使用相同幂等键重发得到缓存回执，并发的第二条独立更新命令被拒绝。完整镜像安装后，设备重新连网，报告 `1.0.1 / idle`、`error=null`。
- `images/` 中的 1.0.1 与 1.0.2 为相同源码、不同版本号的应用镜像，摘要记录在 `images/SHA256SUMS`。以上实测通过局域网 HTTP 提供镜像。
