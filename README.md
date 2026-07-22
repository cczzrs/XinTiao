# XINTIAO 心跳包同步系统

本项目运行于 Seeed Studio XIAO ESP32S3，完成以下闭环：

1. 以 Wi-Fi Station 模式接入网络，断线后指数退避重连。
2. 通过 SNTP 校准系统时间，再使用 HTTPS GET 请求心跳接口，并用 ESP-IDF CA 证书包校验服务器证书。
3. 从 JSON 心跳包中解析并校验 `token`，日志中不输出 token 内容。
4. 通过 UART1 将 token 发送给 STM32；默认等待 ACK，超时自动重发。
5. HTTPS 或 UART 失败时按错误重试周期再次同步；完整成功后按心跳周期运行。

## 1. 配置和编译

工程使用 PlatformIO + ESP-IDF。首次烧录前执行：

```bash
~/.platformio/penv/bin/pio run -t menuconfig
```

进入 `XINTIAO heartbeat synchronization`，至少修改：

- `Wi-Fi SSID`
- `Wi-Fi password`
- `HTTPS heartbeat URL`
- `Device ID`（如果服务端需要）
- `Optional API key`（如果服务端需要）

默认通过 `pool.ntp.org` 校时；如果部署网络禁止公共 NTP，请把 `SNTP server` 改为局域网时间服务器。设备只有在获得可信时间后才发起 HTTPS 请求。

然后编译、烧录并查看日志：

```bash
~/.platformio/penv/bin/pio run
~/.platformio/penv/bin/pio run -t upload
~/.platformio/penv/bin/pio device monitor
```

固件会拒绝非 `https://` 地址。生产环境不应关闭服务器证书校验。

## 2. HTTPS 接口约定

请求：

```http
GET /api/heartbeat HTTP/1.1
Accept: application/json
X-Device-ID: xintiao-01
X-API-Key: <可选配置>
```

服务端必须直接返回 HTTP 2xx（固件不自动跟随重定向），并使用以下任意一种 JSON 结构：

```json
{"token":"eyJhbGciOi..."}
```

或：

```json
{"code":0,"data":{"token":"eyJhbGciOi..."}}
```

token 必须是非空的可打印 ASCII 字符串，默认最长 256 字节。JSON 默认最长 4096 字节，两者均可在 `menuconfig` 调整。

## 3. XIAO 与 STM32 接线

| XIAO ESP32S3 | STM32 | 说明 |
|---|---|---|
| D6 / GPIO43 / TX | UART_RX | token 数据 |
| D7 / GPIO44 / RX | UART_TX | ACK 数据 |
| GND | GND | 必须共地 |

两端均配置为 `115200, 8N1, 无流控, 3.3V TTL`。不要把 RS-232 电平直接接入。

## 4. UART 帧协议

所有多字节整数均为小端序。

| 偏移 | 长度 | 字段 | 说明 |
|---:|---:|---|---|
| 0 | 2 | SOF | 固定 `0x58 0x54`，即 `XT` |
| 2 | 1 | version | 固定 `0x01` |
| 3 | 1 | type | `0x01`=TOKEN，`0x81`=ACK |
| 4 | 4 | sequence | 同一 token 重试时序号不变 |
| 8 | 2 | payload_len | 负载字节数 |
| 10 | N | payload | TOKEN 帧为 token 原始字节，不含 `\0` |
| 10+N | 2 | crc16 | CRC-16/CCITT-FALSE，小端序 |

CRC 参数：`poly=0x1021, init=0xFFFF, refin=false, refout=false, xorout=0x0000`。计算范围从 `version`（偏移 2）到 payload 末尾，不包含 SOF 和 CRC 本身。

STM32 正确接收并保存 TOKEN 后，必须回复 ACK：

- `type = 0x81`
- `sequence = 收到的 TOKEN sequence`
- `payload_len = 1`
- `payload[0] = 0x00` 表示成功
- 按同样规则生成 CRC16

ESP32 默认等待 ACK 500 ms，最多发送 3 次。若现阶段 STM32 只有 RX 没有 TX，可在 `menuconfig` 关闭 `Require a valid ACK from STM32`，此时 UART 发送完成即视为成功。

## 5. STM32 接收端处理建议

STM32 端建议使用 UART DMA + 空闲中断接收环形缓冲区，并按以下顺序处理：

1. 搜索 `0x58 0x54` 帧头。
2. 等满 10 字节固定头后读取 `payload_len`，拒绝超过本地 token 缓冲区的长度。
3. 等待完整的 `10 + payload_len + 2` 字节。
4. 校验版本、类型、CRC16；token 需要作为 C 字符串使用时自行补 `\0`。
5. 先持久化或原子替换有效 token，再回复成功 ACK。
6. 缓存最近成功的 `sequence`；收到相同序号的重试帧时不要重复执行机械臂动作，但仍应回复 ACK。

## 6. 主要源码

- `src/main.c`：同步任务和总状态流程
- `src/wifi_manager.c`：Wi-Fi 连接与退避重连
- `src/heartbeat_client.c`：HTTPS 请求、证书校验与 JSON token 解析
- `src/time_sync.c`：HTTPS 前的 SNTP 系统校时
- `src/uart_token.c`：UART 帧、CRC、ACK 和重试
- `src/Kconfig.projbuild`：项目全部可调参数
