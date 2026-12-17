# 安全说明

源码：[github.com/camthink-ai/EK410](https://github.com/camthink-ai/EK410)

对应固件 1.3.15。在把设备部署到实验室之外、或进行首次量产烧录之前请先阅读。

## 已有的保护

- **HTTP 接口鉴权与关闭局域网 HTTP（v1.3.15+）。** 设备出厂不预置通用默认密码；首次管理员账号密码初始化（`setAuth`）仅允许在物理 SoftAP 接口（`192.168.4.1`）完成，并以加盐 SHA-256 哈希存入 `epcfg` NVS，未设密前 STA 局域网业务请求一律返回 `403`。设密后，除 `/`、`authStatus` 与 SoftAP 下的 `ctprov` 外，其余接口均需 HTTP Basic Auth，连续失败 5 次触发 10 秒 `429` 冷却。纯 MQTT 托管场景可通过 Web 界面或 MQTT `set_security` 将 `lanHttpEnabled` 设为 `false`，仅在物理开启 SoftAP 时开放 HTTP。
- **HTTPS OTA** 使用内置 CA 列表校验服务器证书，只接受 `https://`，拒绝降级到 `http://` 的重定向，并在初始 URL 及每一跳重定向校验 `url_guard_allow`（封锁回环 / RFC1918 / CGNAT / 链路本地 / 组播 / 保留地址）。
- **HTTPS 拉图**（`displayUrl`、`wakeUrl`、`proxyImage`）同样校验服务器证书。允许 `http://` 图片地址，其内容没有完整性保护，但解码有尺寸与边界检查。自 v1.3.13 起通过 `url_guard_allow_lan` 放行 RFC1918 / CGNAT / IPv6 ULA 内网地址以支持局域网部署，但仍严格封锁回环、链路本地（`169.254/16`、`fe80::/10`）、未指定（`::`）、组播、NAT64 与保留段，DNS 解析失败按失败处理。
- **MQTTS** 默认校验证书（`tlsVerify`：内置 CA 或自定义 CA PEM）。「不校验」会关闭验证，网页上已标注为不安全。
- **BLE CT-Prov** 的 GATT 特征值使用无持久绑定的临时 LE Secure Connections 加密连接（不跨会话保存 LTK），加密后才能读写。
- **密码经 API 只写不读**：`getWifiParam` 与 `getMqttParam` 只返回 `hasPassword`，不返回密码。
- **输入限制**：HTTP 请求体 ≤ 16 KB，CT-Prov 请求体 ≤ 4 KB，JSON 嵌套 ≤ 8 层，图片尺寸与分配大小有上限。

## 当前设计未保护的部分

- **本地 HTTP 为明文传输**（受限于 ESP32-C61 内部 RAM，未开启本地 HTTPS 服务端）：Basic Auth 可防止未授权访问，但局域网链路仍为明文。在不可信或共享办公网络中建议关闭 `lanHttpEnabled`，业务完全走 MQTTS。
- **SoftAP 密码固定为 `12345678`**，所有设备相同。
- **固件镜像没有签名**（未启用 Secure Boot），**Flash / NVS 未加密**：有物理接触即可读出保存的凭据；OTA 的信任完全依赖 TLS 服务器认证，以及不可信者接触不到上传接口这一前提。
- **BLE 配对为 Just-Works**（无中间人保护）：BLE 窗口打开时，附近任何手机都能配网。
- **MQTT 下行指令直接执行。** 能向设备下行主题发布消息的一方即可控制设备（`reboot`、`sleep_now`、`set_power`、`display_url` 等）。

## 量产前需要决定的事项

1. **每台设备独立的 SoftAP 密码**（由设备 id 派生，显示在配网画面上），取代 `12345678`。
2. **Secure Boot V2 签名固件、Flash 加密、NVS 加密。** 这些会烧写 eFuse、需要密钥管理和产线烧录环节，且无法远程追加到已出货设备上——必须在首次量产烧录之前定下来。
3. 第 2 项就位后**锁定 UART 下载模式**（eFuse）。
4. 在共享或不可信 Wi‑Fi 环境中部署时，通过 SoftAP 完成初始设密后关闭 `lanHttpEnabled`，仅保留 MQTTS 通道管控设备。
