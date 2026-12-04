# Xia Realtime StopWatch

M5Stack StopWatch C152 使用板载麦克风、扬声器和圆屏，通过 2.4 GHz Wi-Fi 直连北京百炼工作空间和 `qwen-audio-3.1-realtime-flash`。首次配置后可脱离 Mac 运行。语音历史保留在内存，切换模式或重连时恢复最近六轮完整问答。

## 操作

- 开机并连上百炼后自动录音。可以在模型播报时开口打断。
- 双击 A 暂停自动收音。长按 A，看到「录音中」后说话，松开即提交。
- 再次双击 A 恢复实时模式。长按 B 三秒进入重新配网页。
- 显示「网络异常」时，点按 A 可立即重试 Wi-Fi 和百炼连接，保留当前模式。
- 问「我的资料叫什么、住在哪？」可触发本地 `get_user_info`，读取演示资料「小林、台北」。

## 构建、烧录与配网

依赖 PlatformIO 和 Python 的 `pyserial`。本机已有的 StopWatch 开发环境可直接使用。

```sh
../demo/stopwatch/.venv/bin/pio run
sh tests/run-host-tests.sh
../demo/stopwatch/.venv/bin/pio device list
```

第一次更换固件前，通过 esptool 读取地址 `0`、长度 `0x1000000` 的 Flash，保存在私有目录，验证为 16 MiB 并记录 SHA-256。烧录时关闭串口监视器，并按实际连接选择 USB 串口。

```sh
../demo/stopwatch/.venv/bin/pio run -t upload --upload-port /dev/cu.usbmodem11201
../demo/stopwatch/.venv/bin/python tools/stopwatch.py status
../demo/stopwatch/.venv/bin/python tools/stopwatch.py configure --reuse-wifi
```

配置命令从 `~/.config/xia-realtime/beijing.env` 读取 Workspace ID 和 Key，可用 `--credentials` 指定其他北京凭证文件。设备上已有有效 Wi-Fi 配置时可复用。需要输入新网络时运行 `tools/stopwatch.py configure`，密码会在终端无回显输入。USB 配置写入板载 NVS。音频和对话转写不写入 Flash。

```sh
../demo/stopwatch/.venv/bin/python tools/stopwatch.py audio-test
```

音频自检适用于未配置或暂停收音状态。它播放三秒测试信号，报告麦克风原始功率、回声消除后的功率和扬声器参考信号功率。此命令不提交云端请求。

播放端先缓冲音频，再送入扬声器。实时模式在设备端检测讲话，同时保留起始和结束的音频，减少静音上传造成的收发争用。USB 串口日志记录 Wi-Fi 信号、WebSocket 握手耗时和分片最长间隔。扬声器队列排空后会报告播放欠载、DMA 队列溢出和 I²S 超时次数。

[StopWatch 硬件](https://docs.m5stack.com/en/core/StopWatch) · [百炼实时语音](https://help.aliyun.com/zh/model-studio/audio-realtime-websocket-access)
