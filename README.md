# Audio DK

适用于 nRF5340 Audio DK（PCA10121），NCS v3.4.3 完整安装。沿用原工程 UAC2 implicit feedback，48 kHz、16 bit。电脑播放为双声道，Codec 的 OUT1L 合并两路，物理输出为单声道。录音取板载 PDM，单声道。不含蓝牙、LC3 和主机硬件音量控件。

## 在 Mac 构建

将 AudioDK 放在 ~/nrf/project 下，保留原工程。VS Code 中用 NCS v3.4.3 的 Open terminal 打开终端。
    
    cd ~/nrf/project/AudioDK
    west build -p always --sysbuild -b nrf5340_audio_dk/nrf5340/cpuapp -d build . 2>&1 | tee build.log

确认成功后只接目标开发板，烧录会替换板上固件。

    west flash -d build

VS Code 也可 Open an existing application，选本目录，目标同上。工程直接从本地 NCS 引用 nrf/applications/nrf_audio/src/drivers 中的 cs47l63_comm.c 和配置表，以及 Cirrus Logic 模块，无须手动复制，不修改 SDK。

## 首次测试

1. 串口选择开发板的 J-Link 虚拟串口，115200 8N1，无流控，打开后按 RESET。先看 CS47L63 ID=0x47a63 和 ASP1 + HP + PDM configured。SPI 失败时本版主动停止 USB 初始化，避免把无声设备当成成功。
2. 使用普通无源耳机接 Headphone Out。先取下耳机，使用低电平音源。默认 CONFIG_DK_VOLUME=72 对应约 -28 dB，硬件增益在 prj.conf 修改后重新构建。USB 端没有实现音量按键或静音控件。
3. 在 Mac 音频 MIDI 设置选 Audio DK UAC2，输入输出均设 48 kHz。QuickTime 新建音频录制，选择这块板，允许麦克风权限，关闭监听。先只讲话录音，再保持录音同时播放音乐，最后停播并停止录音。切回 Mac 内置扬声器回听录音。避免环路。第一轮建议用 macOS。
4. 对比以下日志。统计量按约一秒窗口重置，开头结尾和变长包会有偏差。

## 时钟与实现

保持板级 pinctrl。ACLK 12.288 MHz，目标 MCK P0.12 为 6.144 MHz，LRCK P0.16 为 48 kHz，BCLK P0.14 为 1.536 MHz，SDOUT P0.13，SDIN P0.15。仅在开流时测量。新版使用 GNU ld --wrap=nrfx_i2s_init 在初始化时传入官方参数，不编辑 SDK。开流后应看见 init 大于 0、MCKFREQ=0x66666000、RATIO=4。若 init=0，说明未经过包装函数，请保留构建日志并检查链接映射。MCKFREQ 与 RATIO 是寄存器原值，RATIO 为编码值。SPI 配置成功不等于 FLL 已锁定。每次 I2S 启动后 8 ms 在工作队列重新触发 FLL，此延时待实板验证。

src/dk_codec.c 控制 Codec，src/pcm.h 提供 PCM 处理入口，src/main.c 负责 USB、I2S、统计和跨包样本。保留原反馈模块。新增音频处理要避免在 USB 回调内阻塞。

## 回归测试

比对原串口的 MCKFREQ=0x1e1e1000、RATIO=0。将 RX 队列从 4 提至 10、TX 队列从 4 提至 8，接收池 18 块，发送池 14 块，USB IN 独立 8 块。增加容量不改变原 3 SOF 起播策略。USB IN 每包多一次单声道 PCM 复制。模拟测试在延迟 7 个包释放 USB 缓冲的条件下运行。

先不戴耳机，播放低电平音源。启动录音并同时播放至少 60 秒，再重复启停 5 次。检查日志中 total 是否一直为零、接收队列是否还溢出。RXfree 为当时剩余接收块数量，wait 为一秒内非阻塞读暂时无数据的次数，偶发非零不代表溢出。busy 为一秒内 USB IN 池申请失败数。total 累计应用检测到的错误和 busy，复位清零，不包含所有底层驱动错误。讲话和安静各 5 秒，比较 MIC_L、MIC_R 并用电脑内置扬声器回放。出现再次启动横幅且非手动复位时请保存复位前后日志。
