# Audio DK

适用于 nRF5340 Audio DK（PCA10121），NCS v3.4.3 完整安装。UAC2 使用自适应播放（Adaptive OUT）和异步录音（Asynchronous IN），48 kHz、16 bit。电脑播放为双声道，Codec 的 OUT1L 合并两路，物理输出为单声道。录音取板载 PDM，单声道。USB 复合设备包含 UAC2 播放音量控件与 HID 耳机接口，不含蓝牙和 LC3。

麦克风仅在电脑开启 USB 录音流且未静音时启用。停止录音、静音、USB 挂起或断开时，固件关闭 PDM 输入和麦克风供电。通话结束后，如果软件仍占用录音流，麦克风会保持开启。

## 在 Mac 构建

将 AudioDK 放在 ~/nrf/project 下，保留原工程。VS Code 中用 NCS v3.4.3 的 Open terminal 打开终端。

    cd ~/nrf/project/AudioDK
    west build -p always --sysbuild -b nrf5340_audio_dk/nrf5340/cpuapp -d build_teams . 2>&1 | tee build.log

确认成功后只接目标开发板，烧录会替换板上固件。

    west flash -d build_teams

VS Code 也可 Open an existing application，选本目录，目标同上。工程直接从本地 NCS 引用 nrf/applications/nrf_audio/src/drivers 中的 cs47l63_comm.c 和配置表，以及 Cirrus Logic 模块，无须手动复制，不修改 SDK。

## 通话软件兼容性

| 软件 | 已测试通过 | 待验证 |
|---|---|---|
| 3CX 网页版（WebHID） | 接听、挂断、静音、保持 | 修复后的双击拒接、恢复通话 |
| Microsoft Teams | 静音 | 接听、挂断、拒接、保持和恢复通话 |
| 3CX Windows 桌面版 | — | 尚未验证 |

## USB 耳机按键

连接开发板的 USB 音频口，将扬声器和麦克风均设为 `Audio DK UAC2`。使用 3CX 网页版时，还需在耳机集成设置中通过 WebHID 连接设备。

以下按键均为开发板上的实体按键。

| 按键 | 短按 | 长按 |
|---|---|---|
| 1 / 2 | 音量减 / 加 | 500 ms 后每 100 ms 重复 |
| 3 | 单击播放 / 暂停，双击下一曲，三击上一曲 | 1 秒切换扬声器静音 |
| 4 | 录音流开启时切换麦克风静音 | 同一次按下只切换一次 |
| 5 | 来电单击接听、双击拒接，通话或保持中单击挂断 | 1 秒保持，再次长按恢复 |

连续点击的默认间隔为 300 ms，从松开到下一次按下计算。未开启 USB 录音流时，按键 4 无效。录音流关闭时自动清除本地静音，下次录音仍遵循电脑下发的静音状态。

第二组 RGB 灯用蓝色表示已连接，绿闪表示来电，绿常亮表示通话，黄快闪表示等待确认，黄慢闪表示保持。麦克风静音时优先显示红色。

## 代码结构

- `src/main.c` 负责 USB 和 I2S 音频传输。
- `src/dk_codec.c` 控制音频编解码器，`src/pcm.h` 提供 PCM 处理入口。
- `src/adaptive_playback.c` 负责播放缓冲和采样时钟偏差补偿。
- `src/headset_controls.c` 处理按键和通话状态，`src/headset_hid.c` 和 `src/headset_hid_desc.h` 定义 HID 通信和报告格式。
