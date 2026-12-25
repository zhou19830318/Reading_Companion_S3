# 语音 ASR 优化依据（2026-12-25）

## 代码审查结论

- OnePage S3 的 PDM 麦克风目前通过 I2S STD RX 把原始 PDM 位流读入，再由软件 CIC 解调；ESP32-S3 本身支持 I2S PDM RX 的 PDM-to-PCM 转换，当前实现没有使用该硬件路径。
- 当前软件 PDM 解调把 PDM 的正负位映射为 `+1/-1`，但又用 `CIC_HALF` 做额外的半增益偏置扣除；对于 `+1/-1` 对称输入，理论零均值应直接以 0 为中心。该偏置会造成不对称、增加 DC blocker 负担，并使有效语音动态范围不可预测。
- 录音端的 VAD 原先仅使用固定绝对 RMS 阈值，没有环境噪声基线；远场或低声量时容易被当作静音，近场才达到阈值。当前补丁加入了启动阶段的低电平噪声基线和自适应阈值，但尚未加入前导语音缓存。
- relay 的 ASR 协议固定为 16 kHz、mono、s16le；DashScope 侧参数正确，但命令识别主要依赖最终转写文本，未把 ASR 置信度/低信噪比作为“不执行、请求重说”的一等状态。

## 外部依据

1. ESP-IDF ESP32-S3 I2S 官方文档：
   https://docs.espressif.com/projects/esp-idf/en/stable/esp32s3/api-reference/peripherals/i2s.html
   - S3 支持 PDM RX；`I2S_PDM_DATA_FMT_PCM` 可使用 PDM-to-PCM converter。
   - PDM-to-PCM 的 `I2S_PDM_DSR_8S` 模式对应 PDM clock = PCM sample rate × 64；16 kHz 输出即约 1.024 MHz PDM clock。
   - 官方文档建议使用 `I2S_PDM_RX_SLOT_PCM_FMT_DEFAULT_CONFIG` 与 `I2S_PDM_RX_CLK_DEFAULT_CONFIG`。

2. ESP-SR AFE 官方文档入口：
   https://docs.espressif.com/projects/esp-sr/en/latest/audio_front_end/README.html
   - 音频前端用于多通道麦克风、播放参考、唤醒词、语音识别；工程上应在 ASR 前做 VAD、降噪和回声处理，而非只依赖绝对音量阈值。

## 采取的工程措施

- 修正软件 PDM 解调的中心化与增益，并降低逐音频块日志频率，避免把 UART 日志负载误诊为 ASR 问题。
- 录音 VAD 改为“启动阶段低电平噪声基线 + 自适应阈值”，同时保留固定时长上限。
- relay 命令路由扩大礼貌/祈使句候选门控，使 ASR 漏掉具体动作词时仍有机会进入结构化意图解析；模型输出仍必须经过现有工具白名单、参数校验和设备状态门禁。
- 未新增专门测试文件；使用仓库现有测试套件完成回归验证。

## 未验证项

当前环境没有连接 OnePage V3.1 实物，因此 PDM 数据线电平、麦克风型号/灵敏度、声学腔体、增益和目标距离尚未实测。修改后仍需在真实设备上用串口日志记录 RMS、峰值、PDM ones 比例、采样丢帧和 ASR 文本，按 10 cm/30 cm/1 m、安静/风扇/扬声器播放条件验收。
