# ESP32-S3 家门开闭日志

磁铁随门移动，ESP32-S3 通过 MC-38 的通断判断门的状态。设备把一次完整的“开门 → 关门”记为一条，保存开门时间、关门时间和累计次数。最近 30 条保存在板上的 NVS 闪存中。手机可以通过 EMQX 读取最近一次发布的整份记录。

## 接线

准备带排针的 ESP32-S3 开发板、两线无源门磁、两根连接线和 USB-C 数据线。先断电，将门磁一根线接 **GPIO4**，另一根接 **GND**。两根线可互换。开发板使用内部上拉并由 USB 供电。默认使用磁铁靠近时导通的门磁，对应关门读到 LOW。如果实测相反，将草图中的 `CLOSED_LEVEL` 改为 `HIGH`。

## 配置和烧录

1. 在 Arduino IDE 的开发板管理器安装乐鑫的 **esp32 by Espressif Systems**（本项目编译目标 3.3.7）。在库管理器安装 Nick O’Leary 的 **PubSubClient 2.8**。
2. 在 [EMQX Cloud](https://www.emqx.com/zh/cloud) 部署概览复制连接域名，下载 CA 文件。在「访问控制 → 客户端认证」设置 MQTT 用户名和密码。设备账号需能向 `home/door/history` 发布保留消息，手机账号需能订阅该主题。部署须启用保留消息功能。
3. 在 `ESP32S3_DoorLog/` 内将 `secrets.example.h` 复制为 `secrets.h`。填写至少一组 2.4 GHz Wi-Fi、MQTT 域名、账号和密码。将含 BEGIN/END 两行的完整 CA 证书粘贴至 `MQTT_CA`。本地配置文件已由 Git 忽略。
4. 打开 `ESP32S3_DoorLog/ESP32S3_DoorLog.ino`，选择对应 S3 板型和 USB 串口，点右箭头上传。打开 115200 波特串口监视器。看到 `MQTT connected` 和 `Door history sent` 表示设备已连接并发出日志。

## 在另一部手机上验证

1. 在手机浏览器打开 [MQTTX Web](https://mqttx.app/web-client)。选择 WSS，填部署域名、端口 `8084`、路径 `/mqtt` 和 MQTT 客户端凭据。Client ID 使用自动生成值。使用原生 MQTT 客户端时也可选择 MQTT over TLS、端口 `8883`。
2. 订阅 **`home/door/history`**。手机可用蜂窝网络。先让磁铁靠近，再移开，稍候后重新靠近。串口应依次显示 `Door opened`、`Door closed` 和 `Door cycle recorded`。
3. 在手机查看累计次数是否加一，并核对两次动作的时间。该主题在一个周期完成时更新。手机断线再订阅时，EMQX 可返回最近一份保留记录。

## 记录规则

- 去抖时间为 80 ms。上电时先确定初始状态，只有本次运行期间观察到的完整开关周期才计数。
- 时间按北京时间 UTC+8 显示。断网时继续在本地记录，恢复连接后发送最新历史。上电后首次校时前的动作显示“未校时”。
- 当前固件给一块门磁板使用。多块板同时使用时，为每一块设置独立的 MQTT Client ID 和主题。完整历史归档、钉钉机器人和云函数可作为后续扩展。
