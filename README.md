# Audio DK

适用于 nRF5340 Audio DK（PCA10121），NCS v3.4.3 完整安装。UAC2 使用自适应播放（Adaptive OUT）和异步录音（Asynchronous IN），48 kHz、16 bit。电脑播放为双声道，Codec 的 OUT1L 合并两路，物理输出为单声道。录音取板载 PDM，单声道。USB 复合设备包含 UAC2 播放音量控件与 HID 耳机接口，不含蓝牙和 LC3。

## 在 Mac 构建

将 AudioDK 放在 ~/nrf/project 下，保留原工程。VS Code 中用 NCS v3.4.3 的 Open terminal 打开终端。
    
    cd ~/nrf/project/AudioDK
    west build -p always --sysbuild -b nrf5340_audio_dk/nrf5340/cpuapp -d build_adaptive . 2>&1 | tee build.log

确认成功后只接目标开发板，烧录会替换板上固件。

    west flash -d build_adaptive

VS Code 也可 Open an existing application，选本目录，目标同上。工程直接从本地 NCS 引用 nrf/applications/nrf_audio/src/drivers 中的 cs47l63_comm.c 和配置表，以及 Cirrus Logic 模块，无须手动复制，不修改 SDK。

## Windows 双向音频验证

使用本次构建的 `build_adaptive`。旧的 `build_hid` 可能仍是隐式反馈固件。烧录后拔插音频 USB 数据线，在设备管理器中检查 `VID_2FE3&PID_000F` 的音频和 HID 接口。在声音设置中分别确认播放和录音设备，选择 48 kHz。若有 USBView，可核对两个 AudioStreaming 接口的备用设置 1。

| 方向 | bmAttributes | wMaxPacketSize | 等时端点数 |
|---|---|---|---|
| 播放 OUT | 0x09 | 196 B | 1 |
| 录音 IN | 0x05 | 98 B | 1 |

先分别测试只播放、只录音，再一边播放一边录音并测试音量键、麦克风静音及反复启停。监测串口 `playback fifo`（每次输出后的剩余立体声帧，稳定时约 96）、`under` 和 `over`（每秒欠载、溢出次数，正常连续音频应为 0）。这两项计入累计 `total`。若未出现声音设备，记录 Windows 版本、设备管理器问题代码及 USBView 描述符。

## 首次测试

1. 串口选择开发板的 J-Link 虚拟串口，115200 8N1，无流控，打开后按 RESET。先看 CS47L63 ID=0x47a63 和 ASP1 + HP + PDM configured。SPI 失败时本版主动停止 USB 初始化，避免把无声设备当成成功。
2. 使用普通无源耳机接 Headphone Out。先取下耳机，使用低电平音源。默认 CONFIG_DK_VOLUME=72 对应约 -28 dB，默认增益在 prj.conf 设置。主机可通过 UAC2 修改耳机音量和输出静音。
3. 在 Mac 音频 MIDI 设置选 Audio DK UAC2，输入输出均设 48 kHz。QuickTime 新建音频录制，选择这块板，允许麦克风权限，关闭监听。先只讲话录音，再保持录音同时播放音乐，最后停播并停止录音。切回 Mac 内置扬声器回听录音。避免环路。第一轮建议用 macOS。
4. 对比以下日志。统计量按约一秒窗口重置，开头结尾和变长包会有偏差。

## USB 耳机按键

在 NCS v3.4.3 终端中，使用独立构建目录可保留原固件。先确认只连接目标开发板。

    west build --sysbuild -b nrf5340_audio_dk/nrf5340/cpuapp -d build_adaptive .
    nrfutil device list
    west flash -d build_adaptive

连接开发板 USB 音频口，将 Audio DK UAC2 选为系统默认输出。音量键操作系统当前输出，硬件增益由主机经 UAC2 回写。以下按键均指板载 GPIO，未接入 3.5 mm 线控。

| 按键 | 短按 | 长按 |
|---|---|---|
| 1 / 2 | 音量减 / 加 | 500 ms 后每 100 ms 重复 |
| 3 | 单击播放 / 暂停，双击下一曲，三击上一曲 | 1 秒切换扬声器静音 |
| 4 | 麦克风静音 / 解除 | 同一次按下只切换一次 |
| 5 | 来电单击接听、双击拒接，通话或保持中单击挂断 | 1 秒保持，再次长按恢复 |

连续点击的间隔从松开到下一次按下计算，默认 300 ms。播放暂停、下一曲和单击接听在窗口结束时触发，上一曲在第三次松开时触发。主机取消来电会取消待处理的单击。长按后松手不会触发短按。第二组 RGB 灯蓝色表示已连接，绿闪表示来电，绿常亮表示通话，黄快闪表示等待确认，黄慢闪表示保持。麦克风静音红灯优先。设备本地静音会清零 USB 上行数据，保持包长和采样节奏，不关闭 PDM。主机清除静音指示不能直接解除本地按键设置的隐私静音，需再按 Button 4。

### 主机协议与限制

一个 HID 接口，Interrupt IN 和 EP0 SET_REPORT。报告为 1 字节 ID 加 2 字节小端载荷。以下位编号从 0 开始。

| ID | 方向 | 载荷 |
|---|---|---|
| 01 | 设备发 | 位 0 到 5 分别为音量加、减、扬声器静音、播放暂停、下一曲、上一曲，随后发送释放 |
| 02 | 设备发 | 位 0 到 2 分别为 Hook Switch、Phone Mute、Hold，按状态组合 |
| 03 | 主机发 | 位 0 到 3 分别为 Mute、Off Hook、Ring、Hold |
| 04 | 设备发 | 厂商页 0xFF00，字节 1 为拒接命令 03，字节 2 为递增序号 |

通话键依赖主机报告 03。收到 03 04 00 后允许接听或拒接，主机接听后回 03 02 00，保持回 03 0A 00，恢复回 03 02 00，挂断或拒接后回 03 00 00。主机应同时保留正确的静音位。2 秒未确认时回到上次确认的通话状态。仅支持单路通话。没有状态同步时通话键保持空闲，音量和本地麦克风静音仍可用。拒接需要电脑端处理 ID 04，不会发送可能挂断活动通话的 Drop。实际电话软件需支持对应 HID 控件或由电脑端适配。

## 时钟与实现

保持板级 pinctrl。ACLK 12.288 MHz，目标 MCK P0.12 为 6.144 MHz，LRCK P0.16 为 48 kHz，BCLK P0.14 为 1.536 MHz，SDOUT P0.13，SDIN P0.15。仅在开流时测量。新版使用 GNU ld --wrap=nrfx_i2s_init 在初始化时传入官方参数，不编辑 SDK。开流后应看见 init 大于 0、MCKFREQ=0x66666000、RATIO=4。若 init=0，说明未经过包装函数，请保留构建日志并检查链接映射。MCKFREQ 与 RATIO 是寄存器原值，RATIO 为编码值。SPI 配置成功不等于 FLL 已锁定。每次 I2S 启动后 8 ms 在工作队列重新触发 FLL，此延时待实板验证。

src/dk_codec.c 控制 Codec，src/pcm.h 提供 PCM 处理入口，src/main.c 负责 USB、I2S、统计和跨包样本。本地 TIMER/DPPI 仍测量 I2S 与 USB SOF 的相位偏差，每毫秒安排一个 47、48 或 49 帧的 DMA 块，同步决定单声道 USB IN 的包长。麦克风关闭时继续清空 I2S RX。新增音频处理要避免在 USB 回调内阻塞。

播放数据先写入 `src/adaptive_playback.c` 的 512 帧环形缓冲，预填 144 帧后开始播放。根据滤波后的水位误差调整 Q16 读步长，两声道共用相位并线性插值，最大修正约 ±3906 ppm。该限制是控制器上限，非实测可容忍的时钟偏差。欠载时输出静音并重新预填。单独录音时，I2S TX 仍发送静音以维持时钟。nRF5340 的两个等时端点分别用于播放和录音，不使用 USB 反馈端点。

## 回归测试

本机模拟时钟偏差、延迟到达的 USB 包、跨环形缓冲区插值以及欠载和溢出恢复。先完成上方固件构建。

    cc -std=c11 -O2 -Isrc tools/check_adaptive.c src/adaptive_playback.c -o build_adaptive/check_adaptive
    ./build_adaptive/check_adaptive


比对原串口的 MCKFREQ=0x1e1e1000、RATIO=0。将 RX 队列从 4 提至 10、TX 队列从 4 提至 8，接收池 18 块，发送池 14 块，USB IN 独立 8 块。I2S 在预排两个 DMA 块后启动，播放 FIFO 独立预填。USB IN 每包多一次单声道 PCM 复制。模拟测试在延迟 7 个包释放 USB 缓冲的条件下运行。

先不戴耳机，播放低电平音源。启动录音并同时播放至少 60 秒，再重复启停 5 次。检查日志中 total 是否一直为零、接收队列是否还溢出。RXfree 为当时剩余接收块数量，wait 为一秒内非阻塞读暂时无数据的次数，偶发非零不代表溢出。busy 为一秒内 USB IN 池申请失败数。total 累计应用检测到的错误和 busy，复位清零，不包含所有底层驱动错误。讲话和安静各 5 秒，比较 MIC_L、MIC_R 并用电脑内置扬声器回放。出现再次启动横幅且非手动复位时请保存复位前后日志。
