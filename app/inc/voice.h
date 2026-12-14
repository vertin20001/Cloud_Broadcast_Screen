/*
 * Cloud_Broadcast_Screen - 语音播报（TTS）
 *
 * 硬件：ES8311 编解码器（I2C0） + 板载 SPK 喇叭，功放使能脚 GPIO11。
 * 资源：语音资源随固件烧在 flash 的 TTS 区，16K 采样中文音色。
 */

#ifndef __VOICE_H__
#define __VOICE_H__

/* 初始化音频 + TTS 引擎并启动播报任务，成功返回 0 */
int voice_init(void);
int voice_is_ready(void);

/* 当前状态文字：ok / init / audio:错误码 / tts:错误码，用于周期日志 */
const char *voice_status_str(void);

/* 异步播报一句话（UTF-8）。只保留最新一条，来不及播的旧内容直接丢弃。 */
void voice_speak(const char *text);

#endif /* __VOICE_H__ */
