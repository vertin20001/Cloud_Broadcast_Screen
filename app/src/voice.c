/*
 * Cloud_Broadcast_Screen - 语音播报（TTS）
 *
 * 参数取自本板（LCT4IT00YP00W-01）官方 demo：i2c0 + ES8311 + PA GPIO11。
 * 语音资源用 8K 采样中文（16K 资源会把代码区挤爆），因此这里按 8K 配置。
 *
 * 注意：TTS 引擎初始化需要较大的栈，所以初始化放在本模块的任务里做，
 * 不要放在 user_main 所在的启动任务里。
 */

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "liot_audio2.h"
#include "liot_flash.h"
#include "liot_gpio2.h"
#include "liot_log.h"
#include "liot_os.h"
#include "liot_tts.h"
#include "mem_map.h"

#include "voice.h"

#define VOICE_TEXT_MAX      160     /* UTF-8，约 50 个汉字 */
#define VOICE_TASK_STACK    12288
#define VOICE_VOLUME        70
#define VOICE_PREROLL_MS    800     /* 开播前先放静音预热音频通路 */

static uint8_t s_silence[512];

static liot_sem_t    s_speak_sem;
static liot_mutex_t  s_text_lock;
static liot_task_t   s_task;
static char          s_pending[VOICE_TEXT_MAX];
static int           s_engine_ok;
static int           s_play_seq;
static char          s_status[28] = "init";
static unsigned int  s_res_head;

/* TTS 每合成出一段音频就回调到这里 */
static int voice_on_audio_out(void *context, int msg, int ds, int param2,
                              int dSize, const void *dBuffer)
{
    (void)context;
    (void)msg;
    (void)ds;
    (void)param2;

    Liot_AudioPlay((uint8_t *)dBuffer, dSize);
    return 0;
}

/* TTS 引擎从 flash 读语音资源 */
static bool voice_read_resource(void *pParameter, void *pBuffer,
                                uint32_t iPos, uint32_t nSize)
{
    liot_flash_read((uint8_t *)pBuffer,
                    (uint32_t)((uint8_t *)pParameter + iPos), nSize);
    return true;
}

/* 打印资源区头 8 字节：正常应为 "IsResV4"（49 73 52 65 73 56 34 00），
 * 全是 ff 说明资源没烧进去。 */
static void voice_dump_resource(void)
{
    uint8_t head[8] = {0};

    liot_flash_read(head, (uint32_t)PKGFLXTTS_RES_ADDR, sizeof(head));
    s_res_head = ((unsigned int)head[0] << 24) | ((unsigned int)head[1] << 16) |
                 ((unsigned int)head[2] << 8) | (unsigned int)head[3];

    liot_trace("[M3] tts res addr=0x%x size=%u head=%02x %02x %02x %02x %02x %02x %02x %02x\r\n",
               (unsigned int)PKGFLXTTS_RES_ADDR, (unsigned int)PKGFLXTTS_RES_SIZE,
               head[0], head[1], head[2], head[3],
               head[4], head[5], head[6], head[7]);
}

/* 直接开播会吞掉开头一两个字，先送一段 8K/16bit 静音把音频通路跑热 */
static void voice_preroll(void)
{
    uint32_t left = 8000U * 2U * VOICE_PREROLL_MS / 1000U;

    while (left > 0U) {
        uint32_t chunk = (left > sizeof(s_silence)) ? sizeof(s_silence) : left;

        Liot_AudioPlay(s_silence, (int)chunk);
        left -= chunk;
    }
}

static int voice_start_engine(void)
{
    Liot_AudHwConfig_t cfg = {
        .i2cNum    = 0,
        .i2sNum    = 0,
        .paGpioNum = 11,
        .codecType = L_AUD_ES8311,
        .channel   = L_AUD_MONO_RIGHT,
        .role      = L_AUD_ROLE_SLAVE,
        .mode      = L_AUD_MODE_I2S,
        .frameSize = L_AUD_FRAMESIZE_16_16,
        .samples   = L_AUD_08K_SAMPLES,
    };
    Liot_AudErr_e aud_ret;
    liot_tts_errcode_e tts_ret;

    /* 外设 3V3 由 GPIO25 控制，先打开再初始化编解码器 */
    Liot_AonPowerCtl(TRUE);
    Liot_SetVoltage(L_DOMAIN_ALL, L_VOLT_3_30V);
    Liot_GpioInit(L_GPIO_25, L_IO_OUTPUT, L_IO_HIGH, NULL);

    voice_dump_resource();

    aud_ret = Liot_AudioInit(&cfg);
    if (aud_ret != L_AUD_ERR_SUCCESS) {
        snprintf(s_status, sizeof(s_status), "audio:%d", (int)aud_ret);
        liot_trace("[M3] audio init failed, ret=%d\r\n", (int)aud_ret);
        return -1;
    }

    Liot_AudioSetVolume(VOICE_VOLUME);
    Liot_AudioSetCodecVolume(VOICE_VOLUME);

    liot_tts_set_resource((void *)PKGFLXTTS_RES_ADDR, voice_read_resource);

    tts_ret = liot_tts_engine_init(voice_on_audio_out);
    if (tts_ret != LIOT_TTS_SUCCESS) {
        snprintf(s_status, sizeof(s_status), "tts:%d,%08x",
                 (int)tts_ret & 0xFFFF, s_res_head);
        liot_trace("[M3] tts engine init failed, ret=%d reshead=%08x\r\n",
                   (int)tts_ret, s_res_head);
        return -2;
    }

    /* 源码里的中文是 UTF-8，必须告诉引擎按 UTF-8 解析 */
    liot_tts_set_config_param(LIOT_TTS_CONFIG_ENCODING, LIOT_TTS_UTF8);

    snprintf(s_status, sizeof(s_status), "ok");
    liot_trace("[M3] voice ready\r\n");
    return 0;
}

static void voice_task(void *argv)
{
    char text[VOICE_TEXT_MAX];
    liot_tts_errcode_e ret;

    (void)argv;

    s_engine_ok = (voice_start_engine() == 0);

    while (1) {
        if (liot_rtos_semaphore_wait(s_speak_sem, LIOT_WAIT_FOREVER) != LIOT_OSI_SUCCESS) {
            continue;
        }

        liot_rtos_mutex_lock(s_text_lock, LIOT_WAIT_FOREVER);
        strncpy(text, s_pending, sizeof(text) - 1);
        text[sizeof(text) - 1] = '\0';
        s_pending[0] = '\0';
        liot_rtos_mutex_unlock(s_text_lock);

        if (text[0] == '\0' || !s_engine_ok) {
            continue;
        }

        s_play_seq++;
        liot_trace("[M3] tts speak #%d: %s\r\n", s_play_seq, text);

        voice_preroll();
        ret = liot_tts_start(text, (unsigned int)strlen(text));
        if (ret != LIOT_TTS_SUCCESS) {
            liot_trace("[M3] tts start failed, ret=%d\r\n", (int)ret);
        }
    }
}

int voice_init(void)
{
    liot_rtos_semaphore_create(&s_speak_sem, 0);
    liot_rtos_mutex_create(&s_text_lock);

    if (liot_rtos_task_create(&s_task, VOICE_TASK_STACK, LIOT_APP_TASK_PRIORITY,
                              "voice_task", voice_task, NULL) != LIOT_OSI_SUCCESS) {
        strcpy(s_status, "task");
        return -1;
    }

    return 0;
}

int voice_is_ready(void)
{
    return s_engine_ok;
}

const char *voice_status_str(void)
{
    return s_status;
}

void voice_speak(const char *text)
{
    uint32_t cnt = 0;

    if (text == NULL) {
        return;
    }

    /* 新内容覆盖旧内容；如果任务还没取走，就不用再发一次唤醒 */
    liot_rtos_mutex_lock(s_text_lock, LIOT_WAIT_FOREVER);
    strncpy(s_pending, text, sizeof(s_pending) - 1);
    s_pending[sizeof(s_pending) - 1] = '\0';
    liot_rtos_mutex_unlock(s_text_lock);

    liot_rtos_semaphore_get_cnt(s_speak_sem, &cnt);
    if (cnt == 0) {
        liot_rtos_semaphore_release(s_speak_sem);
    }
}
