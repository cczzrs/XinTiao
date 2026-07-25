# XINTIAO 浏览器心跳同步系统

目标硬件：Seeed Studio XIAO ESP32S3，ESP-IDF 5.5.2，PlatformIO。

XIAO 自己提供单页 HTTPS 控制台和 WSS 会话，不需要运行 Mac HTTPS
服务器。手机浏览器只在页面位于前台时发送心跳；页面隐藏、锁屏、断网或
关闭后，XIAO 在 3.5 秒内撤销租约并通过 UART 通知 STM32。

```text
手机浏览器 ── HTTPS/WSS ── XIAO ESP32S3 ── UART ── STM32 ── 机械臂
```

心跳只证明浏览器在线，不等于电机使能，也不会产生动作指令。远程停止是
软件安全命令，不能替代机械急停。

## 1. 首次配置

工程内的 HTTPS 证书覆盖：

- `xintiao.local`
- SoftAP 固定地址 `192.168.4.1`

重新生成开发证书：

```bash
./tools/generate_device_cert.zsh
```

生成结果：

- `src/device_tls_credentials.h`：编入固件的服务器证书和私钥
- `tools/xintiao_device_ca.pem`：可安装到手机的公开 CA
- `tools/certs/`：被 `.gitignore` 忽略的证书源文件和 CA 私钥

当前方案是局域网开发证书。正式产品必须使用每设备独立密钥，并启用
Flash Encryption 和 Secure Boot。

打开配置：

```bash
/Users/cong/.platformio/penv/bin/pio run -t menuconfig
```

进入 `XINTIAO browser control`，必须修改：

- `XINTIAO SoftAP WPA2 password`：8～63 字符，不能保留 `CHANGE_ME_AP`
- `Six-digit browser pairing PIN`：六位数字，不能保留 `000000`

可选配置：

- `Optional station Wi-Fi SSID` 和密码：留空时只使用设备热点
- `mDNS hostname without .local`：默认 `xintiao`
- UART 端口、GPIO、波特率和 ACK 参数

默认时序：

| 参数 | 默认值 |
|---|---:|
| 浏览器心跳 | 1000 ms |
| 心跳/STM32租约 | 3500 ms |
| BOOT确认窗口 | 30000 ms |
| 会话最长时间 | 30分钟 |
| 错误PIN锁定 | 3次后60秒 |
| WSS JSON最大长度 | 512字节 |

若 SoftAP密码或配对码仍是默认占位值，固件会拒绝启动控制服务。

## 2. 编译与烧录

```bash
/Users/cong/.platformio/penv/bin/pio run
/Users/cong/.platformio/penv/bin/pio run -t upload
/Users/cong/.platformio/penv/bin/pio device monitor
```

固件启动后同时工作于 APSTA 模式：

- SoftAP：`XINTIAO-设备MAC后6位`
- SoftAP 地址：`https://192.168.4.1`
- 已配置的现有 Wi-Fi：`https://xintiao.local`

热点使用单独的 WPA2 密码，最多允许两个 Wi-Fi客户端；控制台只允许一个
活动 WSS浏览器，第二个浏览器收到 `DEVICE_BUSY`。

## 3. 手机浏览器使用

### 设备热点

1. 手机连接 `XINTIAO-xxxxxx` 热点。
2. 浏览器明确输入 `https://192.168.4.1`。
3. 首次访问安装 `tools/xintiao_device_ca.pem`，或在浏览器警告页确认继续。

### 同一 Wi-Fi

1. 手机和 XIAO连接同一路由器。
2. 访问 `https://xintiao.local`。
3. 若手机或路由器不支持 `.local`，可从串口日志读取 STA IP并直接访问
   `https://STA-IP`；浏览器会因该动态 IP不在证书SAN中显示证书警告。

### 建立会话

1. 输入六位配对码。
2. 30秒内短按并释放 XIAO 板载 BOOT键。
3. XIAO生成32随机字节的 Base64URL TOKEN并通过 UART发送给STM32。
4. 只有收到STM32 ACK后，网页才显示会话活动并开始每秒心跳。

BOOT键连接 GPIO0。固件启动后只接受 50～2000 ms短按；上电或复位时不要
按住 BOOT，否则 ESP32S3可能进入下载模式。

网页使用 `visibilitychange` 和 `pagehide` 主动关闭会话，但最终安全判定
始终由 XIAO 的单调时钟完成，不依赖浏览器成功发送关闭消息。

## 4. HTTPS/WSS接口

| 接口 | 用途 |
|---|---|
| `GET /` | 内嵌控制台 |
| `GET /api/status` | 网络、浏览器、会话、STM32只读状态 |
| `GET /ws` | 同源 WSS控制连接 |

`/api/status` 不返回配对码、TOKEN或证书私钥。WSS只接受页面同源 Origin。

客户端消息必须包含 `v=1`、严格递增的 `seq`，并且不超过512字节：

```json
{"v":1,"type":"PAIR_REQUEST","seq":1,"pin":"123456"}
{"v":1,"type":"HEARTBEAT","seq":2,"session_id":"0123456789abcdef"}
{"v":1,"type":"SESSION_CLOSE","seq":3,"session_id":"0123456789abcdef"}
{"v":1,"type":"REMOTE_STOP","seq":4,"session_id":"0123456789abcdef"}
```

服务端消息：

- `PAIR_PENDING`
- `SESSION_ACTIVE`
- `HEARTBEAT_ACK`
- `STATUS`
- `SESSION_EXPIRED`
- `ERROR`

未知类型、旧序号、错误会话ID、跨站 Origin和超长帧会被拒绝。配对码和
TOKEN不会写入日志，TOKEN只保存在RAM，会话结束或重启时清零。

## 5. XIAO 与 STM32 接线

| XIAO ESP32S3 | STM32 | 说明 |
|---|---|---|
| D6 / GPIO43 / TX | UART_RX | XIAO发送协议帧 |
| D7 / GPIO44 / RX | UART_TX | STM32回复ACK |
| GND | GND | 共地 |

默认 `115200, 8N1, 无流控, 3.3V TTL`。不要直接连接 RS-232 电平。

## 6. UART帧协议

所有多字节整数均为小端序。

| 偏移 | 长度 | 字段 |
|---:|---:|---|
| 0 | 2 | SOF：`0x58 0x54` (`XT`) |
| 2 | 1 | version：`0x01` |
| 3 | 1 | type |
| 4 | 4 | sequence |
| 8 | 2 | payload_len |
| 10 | N | payload |
| 10+N | 2 | CRC-16/CCITT-FALSE，小端序 |

CRC计算范围从 `version` 到 payload末尾；参数为
`poly=0x1021, init=0xFFFF, refin=false, refout=false, xorout=0x0000`。

消息类型：

| type | 名称 | payload |
|---:|---|---|
| `0x01` | TOKEN | 43字符 Base64URL TOKEN，不含 `\0` |
| `0x02` | LEASE_RENEW | `u64 session_id + u32 lease_ms` |
| `0x03` | SESSION_CLOSE | `u64 session_id` |
| `0x04` | LEASE_EXPIRED | `u64 session_id` |
| `0x05` | REMOTE_STOP | `u64 session_id` |
| `0x81` | ACK | 1字节状态，`0x00`成功 |

ACK必须复制收到帧的 `sequence` 并按同一规则计算CRC。TOKEN、会话终止和
远程停止默认最多重试3次；LEASE_RENEW只尝试一次，使远程停止最多只被一个
ACK超时周期阻挡。连续3个租约消息无ACK会撤销浏览器会话。

STM32必须：

1. 使用 DMA + UART空闲中断接收环形缓冲区。
2. 校验SOF、版本、长度、CRC和递增序号。
3. TOKEN原子替换，不允许相同序号重复触发业务。
4. 只有 TOKEN落地成功后才回复成功ACK。
5. 使用自身单调时钟维护 `lease_ms`，租约到期拒绝新动作并安全停止。
6. `SESSION_CLOSE`、`LEASE_EXPIRED` 和 `REMOTE_STOP` 均进入安全停止流程。
7. 心跳/TOKEN不得绕过急停、限位、故障或单独的动作授权状态。

## 7. 验证顺序

1. `git diff --check` 和 PlatformIO完整构建。
2. XIAO UART TX/RX回环验证帧、CRC、超时和重试。
3. 连接STM32但不接电机，验证TOKEN/ACK和3.5秒租约。
4. 验证错误PIN、3次锁定、BOOT超时、第二浏览器、锁屏、切换标签和断网。
5. 验证 `REMOTE_STOP` 优先于下一条租约续期。
6. 最后才连接电机进行低速、可急停测试。

构建成功只证明固件编译和静态协议成立，不代表机械臂硬件安全验收完成。

可随时执行无外部依赖的静态资源/协议检查：

```bash
python3 tools/verify_project.py
```
