# Audio DK

适用于 nRF5340 Audio DK（PCA10121），NCS v3.4.3 完整安装。UAC2 使用自适应播放（Adaptive OUT）和异步录音（Asynchronous IN），48 kHz、16 bit。电脑播放为双声道，Codec 的 OUT1L 合并两路，物理输出为单声道。录音取板载 PDM，单声道。USB 复合设备包含 UAC2 播放音量控件与 HID 耳机接口，不含蓝牙和 LC3。

麦克风仅在电脑开启 USB 录音流且未静音时启用。停止录音、静音、USB 挂起或断开时，固件关闭 PDM 输入和麦克风供电。通话结束后，如果软件仍占用录音流，麦克风会保持开启。

## 在 Mac 构建

将 AudioDK 放在 ~/nrf/project 下，保留原工程。VS Code 中用 NCS v3.4.3 的 Open terminal 打开终端。

    cd ~/nrf/project/AudioDK
    west build --sysbuild -b nrf5340_audio_dk/nrf5340/cpuapp -d build . 2>&1 | tee build.log

确认成功后只接目标开发板，烧录会替换板上固件。

    west flash -d build

VS Code 也可 Open an existing application，选本目录，目标同上。工程直接从本地 NCS 引用 nrf/applications/nrf_audio/src/drivers 中的 cs47l63_comm.c 和配置表，以及 Cirrus Logic 模块，无须手动复制，不修改 SDK。

## 电源管理

首次上电或手动复位时自动启动。开机后长按 Button3 满 3 秒关机，松开后再次长按 3 秒开机。短按唤醒不会进入正常工作状态。Button4 仍用于麦克风静音。

- 默认关机断开 USB 枚举，关闭音频和指示灯。USB 接入时保留板载 nPM1100 的充电功能，拔线且有电池供电时进入 System OFF。此时插入 USB 仅进入充电待机。
- 设置 `CONFIG_DK_OFF_KEEP_USB=y` 可在关机且接着 USB 时保留枚举。此时停止本地音频，丢弃播放数据并向录音流发送静音包。拔线后仍进入 System OFF。
- 运行时可调用 `headset_power_set_keep_usb(bool keep)` 设置下一次关机策略，调用 `headset_power_keep_usb()` 查询。重启后恢复编译配置。

### 系统状态转换

开机后，系统根据 USB 挂起状态和音频流选择工作状态。待机、音频工作和 USB 挂起时均可长按 Button3 关机。

```mermaid
flowchart TD
    Boot["首次上电或手动复位"] --> On
    subgraph On["开机"]
        Idle["待机 · PWR_STANDBY"] -->|开启播放或录音| Active["音频工作 · PWR_ACTIVE"]
        Active -->|全部音频流关闭| Idle
        Idle -->|USB 挂起或断开| Suspend["USB 挂起 · PWR_SUSPEND"]
        Active -->|USB 挂起或断开| Suspend
        Suspend -->|USB 恢复且无音频流| Idle
        Suspend -->|USB 恢复且有音频流| Active
    end

    On -->|Button3 长按 3 秒| Shutdown["关机处理 · PWR_SHUTDOWN"]
    Shutdown -->|默认断开枚举或未接 USB| Charge["关闭 USB 和音频 · PWR_CHARGE"]
    Shutdown -->|已接 USB 且设置保留枚举| Retained["保留枚举关机 · PWR_USB_OFF"]
    Retained -->|Button3 长按 3 秒| On
    Retained -->|拔出 USB| Charge
    Charge -->|USB 供电| Wait["充电待机 · 不枚举"]
    Charge -->|无 USB 供电且按键已松开| Off["深度关机 · System OFF"]
    Wait -->|拔出 USB 且按键已松开| Off
    Off -->|插入 USB| Wait
    Wait -->|Button3 长按 3 秒| On
    Off -->|Button3 长按 3 秒| On
```

进入 System OFF 需要电池继续供电。短按 Button3 唤醒后，若未按满 3 秒且未接 USB，系统会重新进入 System OFF。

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
| 3 | 单击播放 / 暂停，双击下一曲，三击上一曲 | 按住 1 秒至不足 3 秒，松手切换扬声器静音。按满 3 秒开关机 |
| 4 | 录音流开启时切换麦克风静音 | 同一次按下只切换一次 |
| 5 | 来电单击接听、双击拒接，通话或保持中单击挂断 | 1 秒保持，再次长按恢复 |

连续点击的默认间隔为 300 ms，从松开到下一次按下计算。未开启 USB 录音流时，按键 4 无效。录音流关闭时自动清除本地静音，下次录音仍遵循电脑下发的静音状态。

第二组 RGB 灯用蓝色表示已连接，绿闪表示来电，绿常亮表示通话，黄快闪表示等待确认，黄慢闪表示保持。麦克风静音时优先显示红色。

## 代码结构

- `src/power_manager.c` 通过 Zephyr SMF 管理待机、工作、USB 挂起、关机和唤醒。
- `src/main.c` 负责 USB 和 I2S 音频传输。
- `src/dk_codec.c` 控制音频编解码器，`src/pcm.h` 提供 PCM 处理入口。
- `src/adaptive_playback.c` 负责播放缓冲和采样时钟偏差补偿。
- `src/headset_controls.c` 处理按键和通话状态，`src/headset_hid.c` 和 `src/headset_hid_desc.h` 定义 HID 通信和报告格式。
