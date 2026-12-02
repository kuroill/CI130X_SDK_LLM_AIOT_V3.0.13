#include "user_config.h"
#if SIMPLE_AUDIO_PLAYER_ENABLE
#include <string.h>
#include "user_config.h"
#include "simple_audio_player.h"
#include "FreeRTOS.h"
#include "queue.h"
#include "stream_buffer.h"
#include "romlib_runtime.h"
#include "codec_manager.h"
#include "ci130x_codec.h"
#include "ci_log_config.h"
#include "ci_log.h"
#include "board.h"
#include "flash_rw_process.h"
#include "player_data_fetcher.h"
#include "status_share.h"
#include "cias_aiot_protocol.h"
#include "cias_network_msg_protocol.h"
#include "ci_assert.h"
#if NET_AUDIO_PLAY_BY_G722
#define SAP_SOURCE_DATA_BUF_SIZE 160
#elif NET_AUDIO_PLAY_BY_PCM
#define SAP_SOURCE_DATA_BUF_SIZE (1024 * 2)
#elif NET_AUDIO_PLAY_BY_MP3
#define SAP_SOURCE_DATA_BUF_SIZE (1024) //比特率大于128kbps，建议使用2048
#else
#define SAP_SOURCE_DATA_BUF_SIZE (160)
#endif

#define SAP_MAX_PCM_FRAME_SIZE (2048)
#define SAP_MSG_QUEUE_LENGTH 10
#define SAP_PCM_BUF_COUNT 4
/* Keep the SDK local-player PA settling time for both playback paths. */
#define AUDIO_PLAY_PA_SETTLE_MS 100U
/* Allow the HPOUT/coupling network to settle behind the disabled PA. */
#define AUDIO_PLAY_HPOUT_SETTLE_MS 20U
/* Every local-player wait is bounded. A codec that stops returning buffers must
 * end this prompt, not hold the player task (and its callers) forever. */
#define SAP_PCM_BUFFER_WAIT_MS 500U
#define SAP_DRAIN_WAIT_MS 1000U
#define SAP_STOP_PRESTART_WAIT_MS 300U
#define SAP_MSG_SEND_WAIT_MS 200U
#define AUDIO_OUTPUT_ARBITER_WAIT_MS 500U
SemaphoreHandle_t fetch_sem =NULL;
extern CiasAiotFuncParamTypedef gCiasAiotFuncParam;
extern CiasAiotRunParamTypedef gCiasAiotRunParam;

#if  AUDIO_PLAYER_ENABLE
uint32_t total_bytes = 0;
int id3v2_size = 0;
uint32_t gap_index = 0;
#endif
typedef enum
{
    SAP_MSG_START_PLAY = 0, // Start playing. This message is always valid. If the sap is not in the SAP_STATE_IDLE state,the last play work will be stoped,and then begin a play work for this message.
    SAP_MSG_STOP_PLAY,      // Force stop play. This message is valid only when the sap is in the "SAP_STATE_START" or "SAP_STATE_PLAY" state.
} sap_msg_id_t;

typedef struct
{
    sap_msg_id_t msg_id;
    uint32_t data_addr;
    uint32_t data_size;
    uint32_t request_block_size;
    uint32_t fetcher_buffer_size;
    sap_src_type_t src_type;
    uint8_t gain_ratio_percent;
    SAP_PLAY_END_CALLBACK play_end_callback;
    SAP_PLAY_DATA_REQUEST_CALLBACK data_request_callback;
    char *fmt;
} sap_msg_t;

typedef struct
{
    QueueHandle_t msg_queue;
    sap_status_t state;
    uint8_t gain_ratio_percent;
    // uint32_t data_addr;
    SAP_PLAY_END_CALLBACK play_end_callback;
    void *decoder_handle;
    audio_decoder_interface_t *decoder_chain;
    audio_decoder_interface_t *cur_decoder;
    uint32_t sample_rate;
    uint32_t output_samples;
    uint32_t pcm_buffer_size;
    short *pcm_buffer;
    // uint32_t source_file_bytes_left;
    uint32_t source_buf_bytes_left;
    uint32_t source_buf_offset;
    uint32_t decode_frame_count;
    uint32_t diagnostic_pcm_samples;
    uint32_t diagnostic_pcm_peak;
    uint32_t diagnostic_pcm_clipped;
    bool flash_prompt_eof;
    bool output_owned;              /* This prompt holds AUDIO_OUTPUT_OWNER_LOCAL. */
    // uint32_t source_frame_size;
    uint32_t frame_pcm_size;
    // uint32_t total_pcm_size;
    uint8_t source_data_buf[SAP_SOURCE_DATA_BUF_SIZE];
    uint8_t channels;
    #if NET_AUDIO_PLAY_BY_MP3
    int32_t mp3_one_frame_size;
    #endif
} sap_info_t;

sap_info_t sap_info = {
    .msg_queue = NULL,
    .state = SAP_STATE_IDLE,
    .pcm_buffer = NULL,
    // .source_file_bytes_left = 0,
    .source_buf_bytes_left = 0,
    .decoder_chain = NULL,
};

sap_src_type_t src_type; // 数据源类型
static audio_play_state_t audio_play_state = AUDIO_PLAY_STATE_IDLE;
static void task_simple_audio_player(void *pvParameters);
static void sap_send_msg(sap_msg_t *msg, BaseType_t *xHigherPriorityTaskWoken);

static int32_t g_audio_play_gain = VOLUME_OUTPUT_MAX_PERCENT;

/* AI downlink output gate: while active, the analog DAC/HPOUT gain is capped

 * at g_output_gate_percent so a PA held open for silence adds no audible floor.
 * Only the downlink owner changes it; local prompts always see it released. */
static volatile uint8_t g_output_gate_active = 0U;
static volatile int32_t g_output_gate_percent = 0;
static volatile uint16_t g_audio_play_user_percent = 50U;
static volatile uint16_t g_audio_play_pcm_gain_percent = 50U;
/* Gain staging: the user volume used to be applied only to PCM while HPOUT
 * stayed at its +7.5 dB top step, so the DAC/HPOUT noise floor reached the PA
 * (x20) at full strength at every volume. Each whole 1.5 dB HPOUT step of the
 * attenuation now comes from the analog stage and the same factor is restored
 * digitally, so loudness is unchanged and the floor drops with the volume. */
#define HPOUT_TOP_CODE 31U
#define HPOUT_MAX_ATTENUATION_STEPS 30U /* code 0 also clears the DAC digital gain */
static const uint32_t hpout_step_gain_q16[HPOUT_MAX_ATTENUATION_STEPS + 1U] = {
    65536, 77890, 92572, 110022, 130762, 155410, 184706, 219523, 260904, 310084,
    368536, 438006, 520571, 618700, 735326, 873937, 1038676, 1234468, 1467168, 1743733,
    2072430, 2463088, 2927386, 3479204, 4135042, 4914507, 5840902, 6941925, 8250494, 9805730,
    11654132}; /* round(65536 * 10^(1.5 dB * n / 20)) */
static volatile uint32_t g_downlink_pcm_boost_q16 = 65536U;

/* Local playback and the system downlink owner hand off via SAP_STATE_IDLE.
 * Keep PA state with its hardware executor, not the inactive Wi-Fi protocol. */
typedef enum
{
    AUDIO_PA_STATE_UNKNOWN = 0,
    AUDIO_PA_STATE_OFF,
    AUDIO_PA_STATE_ON,
}audio_pa_state_t;
static audio_pa_state_t audio_pa_state = AUDIO_PA_STATE_UNKNOWN;

/* Dialogue PCM amplitude is level(user_percent) / 250; the request owns its
 * ratio. The level curve matches the ESP (config::speaker_volume_pcm_level):
 * up to 60% the level equals the percent, 60..100% rise to 78 so full-scale
 * PCM plus the +10 dB DAC digital gain stays below clipping. */
#define ESP_VOLUME_TO_LOCAL_PROMPT_DENOMINATOR 25000
#define ESP_VOLUME_LINEAR_LIMIT_PERCENT 60U
#define ESP_VOLUME_MAX_PCM_LEVEL 78U // 与 ESP SPEAKER_VOLUME_MAX_PCM_LEVEL 一致；11-24 曾降到 64，11-30 恢复 78

#if (PLAYBACK_DAC_DIGITAL_GAIN_DB < -117) || (PLAYBACK_DAC_DIGITAL_GAIN_DB > 10)
#error "PLAYBACK_DAC_DIGITAL_GAIN_DB must be in the CI1306 DAC range [-117, 10] dB"
#endif

/**
 * @brief Initialize the simple audio player module.
 *
 * @return int 1: successed; not 1: failed.
 */
static SemaphoreHandle_t audio_output_mutex;
static volatile uint32_t sap_loop_count;
static volatile audio_output_owner_t audio_output_owner = AUDIO_OUTPUT_OWNER_NONE;

int sap_init(void)
{
    /* Created before the scheduler and before ai_uart_i2s_protocol_init. */
    audio_output_mutex = xSemaphoreCreateMutex();
    CI_ASSERT(audio_output_mutex, "audio output arbiter\r\n");
    return (int)xTaskCreate(task_simple_audio_player, "simple-audio-player", 512, 0, 4, NULL);
}

bool audio_output_claim(audio_output_owner_t owner)
{
    bool claimed = false;
    if (pdTRUE != xSemaphoreTake(audio_output_mutex, pdMS_TO_TICKS(AUDIO_OUTPUT_ARBITER_WAIT_MS)))
    {
        mprintf("[AUDIO_OUT] claim timeout owner=%d current=%d\r\n", (int)owner, (int)audio_output_owner);
        return false;
    }
    if (AUDIO_OUTPUT_OWNER_NONE == audio_output_owner)
    {
        audio_output_owner = owner;
        claimed = true;
    }
    xSemaphoreGive(audio_output_mutex);
    return claimed;
}

void audio_output_release(audio_output_owner_t owner)
{
    /* Never skip a release on timeout: the owner field is the only state, and
     * only its holder writes NONE, so the write is safe without the mutex. */
    BaseType_t locked = xSemaphoreTake(audio_output_mutex, pdMS_TO_TICKS(AUDIO_OUTPUT_ARBITER_WAIT_MS));
    if (owner == audio_output_owner)
    {
        audio_output_owner = AUDIO_OUTPUT_OWNER_NONE;
    }
    if (pdTRUE == locked)
    {
        xSemaphoreGive(audio_output_mutex);
    }
}

uint32_t sap_progress_count(void)
{
    return sap_loop_count;
}

audio_output_owner_t audio_output_current_owner(void)
{
    return audio_output_owner;
}

void audio_play_idle_pa_off(bool is_control_pa)
{
    /* A rejected or stopped prompt completes while the ESP downlink may own the
     * PA. Holding the arbiter keeps a downlink claim from interleaving between
     * the owner check and the PA write. */
    if (pdTRUE != xSemaphoreTake(audio_output_mutex, pdMS_TO_TICKS(AUDIO_OUTPUT_ARBITER_WAIT_MS)))
    {
        mprintf("[AUDIO_OUT] idle pa_off skipped reason=arbiter_timeout\r\n");
        return;
    }
    if (AUDIO_OUTPUT_OWNER_DOWNLINK == audio_output_owner)
    {
        mprintf("[AUDIO_OUT] idle pa_off skipped owner=downlink\r\n");
    }
    else
    {
        audio_play_hw_pa_da_ctl(DISABLE, is_control_pa);
    }
    xSemaphoreGive(audio_output_mutex);
}

/**
 * @brief Start playing.
 *
 * @param data_addr uint32_t It's used to specifiy the address of the audio data.
 * @param play_end_callback A pointer to a function that will be called when play to end.
 * @return int 1: successed; not 1: failed.
t */
int sap_play(uint32_t data_addr, void *play_end_callback, uint8_t gain_ratio_percent)
{
    if((gain_ratio_percent < 1U) || (gain_ratio_percent > 100U))
    {
        return 0;
    }
    gCiasAiotRunParam.request_play_data_flag = false;
    #if NET_AUDIO_PLAY_BY_PCM || NET_AUDIO_PLAY_BY_G722 || NET_AUDIO_PLAY_BY_MP3
    gCiasAiotRunParam.cloud_play_state = CLOUD_PLAY_END;
    #endif
    sap_msg_t msg =
        {
            .msg_id = SAP_MSG_START_PLAY,
            .data_addr = data_addr,
            .data_size = 0,
            .fetcher_buffer_size = SAP_SOURCE_DATA_BUF_SIZE,
            .src_type = SAP_DATA_SRC_FLASH,
            .gain_ratio_percent = gain_ratio_percent,
            .play_end_callback = play_end_callback,
            .fmt = "MP3",
        };
    sap_send_msg(&msg, NULL);
    return 1;
}

int sap_play_stream(const char *audio_fmt, uint32_t fetcher_buffer_size, uint32_t request_block_size, void *play_end_callback, SAP_PLAY_DATA_REQUEST_CALLBACK data_request_callback)
{
    sap_msg_t msg =
        {
            .msg_id = SAP_MSG_START_PLAY,
            .data_addr = 0,
            .data_size = 0,
            .request_block_size = request_block_size,
            .fetcher_buffer_size = fetcher_buffer_size,
            .src_type = SAP_DATA_SRC_STREAM,
            .gain_ratio_percent = SAP_DEFAULT_PROMPT_GAIN_RATIO_PERCENT,
            .play_end_callback = play_end_callback,
            .fmt = audio_fmt,
            .data_request_callback = (SAP_PLAY_DATA_REQUEST_CALLBACK)data_request_callback,
        };
    sap_send_msg(&msg, NULL);
}

bool sap_flash_prompt_completed(void)
{
    return sap_info.flash_prompt_eof && sap_info.decode_frame_count >= 3 && sap_info.diagnostic_pcm_peak > 0;
}

sap_status_t sap_get_state(void)
{
    return sap_info.state;
}

// 停止接口
void sap_stop()
{
    if (sap_info.state == SAP_STATE_IDLE)
    {
        return;
    }
    #if NET_AUDIO_PLAY_BY_PCM || NET_AUDIO_PLAY_BY_G722 || NET_AUDIO_PLAY_BY_MP3
    gCiasAiotRunParam.cloud_play_state = CLOUD_PLAY_END;
    #endif
    sap_msg_t msg;
    msg.msg_id = SAP_MSG_STOP_PLAY;
    TickType_t wait_started = xTaskGetTickCount();
    while (sap_info.decode_frame_count < 8 && sap_info.state != SAP_STATE_IDLE &&
           (xTaskGetTickCount() - wait_started) < pdMS_TO_TICKS(SAP_STOP_PRESTART_WAIT_MS))
    {
        vTaskDelay(1);
    }
    sap_send_msg(&msg, NULL);
    vTaskDelay(2);

    // while(sap_info.state != SAP_STATE_IDLE)
    // {
    //     mprintf("zt test3\r\n");
    //     vTaskDelay(100);
    // }
}

/**
 * @brief 调节播放音量
 *
 * @param gain 音量(0--100)
 */
void audio_play_set_vol_gain(int32_t gain)
{
    if(gain < 0)
    {
        gain = 0;
    }
    else if(gain > VOLUME_OUTPUT_MAX_PERCENT)
    {
        gain = VOLUME_OUTPUT_MAX_PERCENT;
    }
    g_audio_play_gain = gain;
    audio_play_apply_output_gain();
}

void audio_play_apply_output_gain(void)
{
    int32_t analog = g_audio_play_gain;
    if(g_output_gate_active && g_output_gate_percent < analog)
    {
        analog = g_output_gate_percent;
    }
    /* Analog 0 selects the -39 dB HPOUT step. The driver also clears the
     * digital gain for 0, so the unchanged digital gain is restored below. */
    cm_set_codec_dac_gain(PLAY_CODEC_ID, 0, analog);
    if(g_audio_play_gain > 0)
    {
        inner_codec_dac_dig_gain_set(PLAYBACK_DAC_DIGITAL_GAIN_DB);
    }
}

void audio_play_output_gate_close(void)
{
    g_output_gate_percent = 0;
    g_output_gate_active = 1U;
    audio_play_apply_output_gain();
}

int32_t audio_play_output_gate_step(int32_t step_percent)
{
    int32_t next;
    if(!g_output_gate_active)
    {
        return g_audio_play_gain;
    }
    next = g_output_gate_percent + step_percent;
    if(next >= g_audio_play_gain)
    {
        g_output_gate_active = 0U;
        next = g_audio_play_gain;
    }
    g_output_gate_percent = next;
    audio_play_apply_output_gain();
    return next;
}

void audio_play_output_gate_release(void)
{
    if(g_output_gate_active)
    {
        g_output_gate_active = 0U;
        audio_play_apply_output_gain();
    }
}

int32_t audio_play_output_target_percent(void)
{
    return g_audio_play_gain;
}

void audio_play_set_pcm_gain_percent(uint16_t percent)
{
    if(percent < 1U)
    {
        percent = 1U;
    }
    else if(percent > 100U)
    {
        percent = 100U;
    }
    uint16_t level = percent;
    if(percent > ESP_VOLUME_LINEAR_LIMIT_PERCENT)
    {
        level = (uint16_t)(ESP_VOLUME_LINEAR_LIMIT_PERCENT +
            ((percent - ESP_VOLUME_LINEAR_LIMIT_PERCENT) *
             (ESP_VOLUME_MAX_PCM_LEVEL - ESP_VOLUME_LINEAR_LIMIT_PERCENT)) /
            (100U - ESP_VOLUME_LINEAR_LIMIT_PERCENT));
    }
    uint32_t steps = 0;
    while(steps < HPOUT_MAX_ATTENUATION_STEPS &&
          (uint32_t)level * hpout_step_gain_q16[steps + 1U] <= ((uint32_t)ESP_VOLUME_MAX_PCM_LEVEL << 16))
    {
        steps++;
    }
    g_audio_play_user_percent = percent;
    /* Local prompts scale PCM here; ESP downlink PCM arrives already scaled
     * by level and is multiplied by the same step gain in the DAC copy. */
    g_audio_play_pcm_gain_percent =
        (uint16_t)(((uint32_t)level * hpout_step_gain_q16[steps] + 32768U) >> 16);
    g_downlink_pcm_boost_q16 = hpout_step_gain_q16[steps];
    /* Percent whose driver mapping (percent * 31 / 100, truncated) is the code. */
    audio_play_set_vol_gain((int32_t)(((HPOUT_TOP_CODE - steps) * 100U + 30U) / HPOUT_TOP_CODE));
    mprintf("[AUDIO] volume staging userPercent=%u pcmLevel=%u hpoutCode=%lu downlinkBoostQ16=%lu localPcmLevel=%u\r\n",
        (unsigned int)percent, (unsigned int)level, (unsigned long)(HPOUT_TOP_CODE - steps),
        (unsigned long)g_downlink_pcm_boost_q16, (unsigned int)g_audio_play_pcm_gain_percent);
}

uint32_t audio_play_downlink_pcm_boost_q16(void)
{
    return g_downlink_pcm_boost_q16;
}

static void audio_play_apply_local_pcm_gain(void *pcm_buf, uint32_t buf_size)
{
    uint16_t gain_percent = g_audio_play_pcm_gain_percent;
    int16_t *pcm = (int16_t *)pcm_buf;
    uint32_t sample_count = buf_size / sizeof(int16_t);

    for(uint32_t i = 0; i < sample_count; i++)
    {
        int32_t scaled = ((int32_t)pcm[i] * (int32_t)gain_percent *
            (int32_t)sap_info.gain_ratio_percent) / ESP_VOLUME_TO_LOCAL_PROMPT_DENOMINATOR;
        if(scaled > 32767)
        {
            scaled = 32767;
        }
        else if(scaled < -32768)
        {
            scaled = -32768;
        }
        pcm[i] = (int16_t)scaled;
        uint32_t magnitude = (uint32_t)(scaled < 0 ? -scaled : scaled);
        if(magnitude > sap_info.diagnostic_pcm_peak)
        {
            sap_info.diagnostic_pcm_peak = magnitude;
        }
        if(scaled == -32768 || scaled == 32767)
        {
            sap_info.diagnostic_pcm_clipped++;
        }
        sap_info.diagnostic_pcm_samples++;
    }
}

/**
 * @brief pa、da控制，可选择是否控制功放
 *
 * @param cmd pa使能或失能
 *
 */
void audio_play_hw_pa_da_ctl(FunctionalState cmd, bool is_control_pa)
{
    TickType_t started = xTaskGetTickCount();
    /* HPOUT transitions belong behind a disabled PA. The board omits the
     * codec start/stop callbacks in this mode, so DMA cannot undo this order. */
    if (ENABLE == cmd)
    {
        if (is_control_pa)
        {
            if (audio_pa_state != AUDIO_PA_STATE_ON)
            {
                if (audio_pa_state != AUDIO_PA_STATE_OFF)
                {
                    power_amplifier_off();
                    audio_pa_state = AUDIO_PA_STATE_OFF;
                }
                audio_play_apply_output_gain();
                icodec_start(CODEC_OUTPUT);
                vTaskDelay(pdMS_TO_TICKS(AUDIO_PLAY_HPOUT_SETTLE_MS));
                power_amplifier_on();
                vTaskDelay(pdMS_TO_TICKS(AUDIO_PLAY_PA_SETTLE_MS));
                audio_pa_state = AUDIO_PA_STATE_ON;
            }
        }
        else
        {
            audio_play_apply_output_gain();
            icodec_start(CODEC_OUTPUT);
        }
    }
    else
    {
        if (is_control_pa && (audio_pa_state != AUDIO_PA_STATE_OFF))
        {
            power_amplifier_off();
            audio_pa_state = AUDIO_PA_STATE_OFF;
            vTaskDelay(pdMS_TO_TICKS(AUDIO_PLAY_HPOUT_SETTLE_MS));
        }
        icodec_stop(CODEC_OUTPUT);
    }
    mprintf("[AUDIO_OUT] phase=%s hpoutMuted=%u paControl=%u dacAnalogCode=%u dacDigitalCode=%u switchOrder=%s elapsedMs=%lu\r\n",
        (ENABLE == cmd) ? "active" : "idle",
        (unsigned int)((CODEC->reg2b & (1U << 2)) == 0),
        (unsigned int)is_control_pa,
        (unsigned int)(CODEC->reg2d & 0x1fU),
        (unsigned int)(CODEC->reg6 & 0xffU),
        is_control_pa ? ((ENABLE == cmd) ? "hpout_then_pa" : "pa_then_hpout") : "hpout_only",
        (unsigned long)((xTaskGetTickCount() - started) * portTICK_PERIOD_MS));
}

static void sap_send_msg(sap_msg_t *msg, BaseType_t *xHigherPriorityTaskWoken)
{
    if (0 != check_curr_trap())
    {
        xQueueSendFromISR(sap_info.msg_queue, msg, xHigherPriorityTaskWoken);
    }
    else
    {
        if (pdTRUE != xQueueSend(sap_info.msg_queue, msg, pdMS_TO_TICKS(SAP_MSG_SEND_WAIT_MS)))
        {
            mprintf("[LOCAL_PLAY] msg dropped id=%d reason=queue_full state=%d\r\n",
                (int)msg->msg_id, (int)sap_info.state);
        }
    }
}

/**
 * @brief Inner start playing function.
 *
 * @param msg A pointer to a sap_msg_t structure used to input data address and callback function.
 * @return int 0:successed, not 0:failed.
 */
/* The MP3 decoder (ROM MP3InitDecoder) allocates through newlib malloc, the
 * heap shared with ASR (the SRAM left after the FreeRTOS heap); the PCM ring
 * uses the FreeRTOS heap. The wrapped malloc keeps no mallinfo statistics, so
 * only the never-claimed newlib remainder is observable. Logged per local
 * playback so a silent prompt can be attributed to the heap that ran out. */
static void sap_log_heap(const char *stage, const char *fmt)
{
    extern int get_heap_bytes_remaining_size(void);
    mprintf("[LOCAL_PLAY] heap stage=%s fmt=%s asrHeapUnclaimed=%d sysHeapFree=%u sysHeapMinFree=%u\r\n",
        stage, fmt, get_heap_bytes_remaining_size(),
        (unsigned int)xPortGetFreeHeapSize(), (unsigned int)xPortGetMinimumEverFreeHeapSize());
}

static int sap_start_play_inner(sap_msg_t *msg)
{
    int ret = 0;
    sap_info.flash_prompt_eof = false;
    sap_info.play_end_callback = msg->play_end_callback;
    src_type = msg->src_type;
    sap_info.diagnostic_pcm_samples = 0;
    sap_info.diagnostic_pcm_peak = 0;
    sap_info.diagnostic_pcm_clipped = 0;
    // uint8_t *tmp_buf;
    do
    {
        /* Claim before any decoder, PA or PCM-queue change. A START queued
         * before the ESP downlink claimed the DAC is skipped, not mixed in. */
        sap_info.output_owned = audio_output_claim(AUDIO_OUTPUT_OWNER_LOCAL);
        if (!sap_info.output_owned)
        {
            mprintf("[LOCAL_PLAY] start rejected owner=%d\r\n", (int)audio_output_current_owner());
            ret = -7;
            break;
        }
        // 搜索解码器
        sap_info.cur_decoder = NULL;
        for (audio_decoder_interface_t *decoder = sap_info.decoder_chain; decoder; decoder = decoder->next)
        {
            if (0 == strcmp(decoder->name, msg->fmt))
            {
                sap_info.cur_decoder = decoder;
                break;
            }
        }
        if (NULL == sap_info.cur_decoder)
        {
            ci_logerr(CI_LOG_ERROR, "no decoder found\n");
            ret = -1;
            break;
        }
        // sap_info.data_addr = msg->data_addr;
        sap_info.gain_ratio_percent = msg->gain_ratio_percent;
        mprintf("[AUDIO] local playback volume userPercent=%u pcmLevel=%u gainRatioPercent=%u pcmGainPermille=%u\r\n",
            (unsigned int)g_audio_play_user_percent,
            (unsigned int)g_audio_play_pcm_gain_percent,
            (unsigned int)sap_info.gain_ratio_percent,
            ((unsigned int)g_audio_play_pcm_gain_percent * sap_info.gain_ratio_percent) / 25U);
        sap_log_heap("before_decoder_init", msg->fmt);
        sap_info.decoder_handle = sap_info.cur_decoder->init();
        if (NULL == sap_info.decoder_handle)
        {
            /* Previously unchecked: playback "started" with no decoder and
             * produced zero samples, so the prompt was silently missing. */
            sap_log_heap("decoder_init_failed", msg->fmt);
            ret = -6;
            break;
        }
        sap_log_heap("decoder_ready", msg->fmt);

        src_data_info_t src_data_info = {
            .src_type = msg->src_type,
            .data_addr = msg->data_addr,
            .data_size = msg->data_size,
            .data_offset = 0,
            .buffer_size = msg->fetcher_buffer_size,
            .request_block_size = msg->request_block_size,
            .data_request_callback = msg->data_request_callback,
        };
        if(pdf_init(&src_data_info))
        {
            ret = -1;
            break;
        }

        // malloc a buffer to recevie output data from decoder.
        // tmp_buf = pvPortMalloc(SAP_MAX_PCM_FRAME_SIZE);
        // if (!tmp_buf)
        // {
        //     ci_logerr(CI_LOG_ERROR, "not enough memory\n");
        //     ret = -1;
        //     break;
        // }
        int32_t read_size = pdf_fetch_data(sap_info.source_data_buf, SAP_SOURCE_DATA_BUF_SIZE, pdMS_TO_TICKS(1000));
        ci_logdebug(LOG_AUDIO_PLAY, "sap read %d bytes\n", read_size);
        if (read_size <= 0)
        {
            ci_logerr(CI_LOG_ERROR, "read data failed\n");
            ret = -2;
            break;
        }

        uint32_t pcm_data_size;
        audio_format_info_t format_info = {0};
        int bytes_left = read_size;
        #if NET_AUDIO_PLAY_BY_MP3
        int get_info_rst = 0;
        // int temp = bytes_left;
        while (1)
        {
            get_info_rst = sap_info.cur_decoder->get_info(sap_info.decoder_handle, sap_info.source_data_buf, &bytes_left, NULL, &format_info);
            if (get_info_rst == -1)
            {
                mprintf("ID3 gaping \r\n");
                read_size = pdf_fetch_data(sap_info.source_data_buf, SAP_SOURCE_DATA_BUF_SIZE, pdMS_TO_TICKS(200));
                bytes_left = read_size;
                continue;
            }
            else if (get_info_rst < -1)
            {
                ci_logerr(CI_LOG_ERROR, "get format info failed\n");
                ret = -3;
                break;
            }
            else
            {
                break;
            }
        }

        // bytes_left = temp;
        #else
        if (sap_info.cur_decoder->get_info(sap_info.decoder_handle, sap_info.source_data_buf, &bytes_left, NULL, &format_info) < 0)
        {
            ci_logerr(CI_LOG_ERROR, "get format info failed\n");
            ret = -3;
            break;
        }
        #endif
        #if  AUDIO_PLAYER_ENABLE
        total_bytes = 0;
        id3v2_size = 0;
        gap_index = 0;
        #endif
        audio_play_hw_pa_da_ctl(ENABLE, PLAYER_CONTROL_PA != 0);

        if (format_info.src_data_size > 0 && src_type == SAP_DATA_SRC_FLASH)
        {
            pdf_set_total_data_size(format_info.src_data_size);
        }
        // sap_info.total_pcm_size = format_info.pcm_data_size;
        sap_info.source_buf_bytes_left = bytes_left;
        sap_info.source_buf_offset = read_size - bytes_left;
        sap_info.output_samples = format_info.samples_per_frame;
        sap_info.decode_frame_count = 0;
        #if NET_AUDIO_PLAY_BY_MP3
        sap_info.mp3_one_frame_size = 0;
        #endif
        sap_info.frame_pcm_size = sap_info.output_samples * sizeof(short);
        if (sap_info.frame_pcm_size > SAP_MAX_PCM_FRAME_SIZE)
        {
            ci_logerr(LOG_AUDIO_PLAY, "pcm frame size %d too large!\n", sap_info.frame_pcm_size);
        }

        cm_pcm_buffer_info_t pcm_buffer_info;
        pcm_buffer_info.play_buffer_info.block_num = 2;
        pcm_buffer_info.play_buffer_info.buffer_num = SAP_PCM_BUF_COUNT;
        pcm_buffer_info.play_buffer_info.buffer_size = sap_info.frame_pcm_size;
        pcm_buffer_info.play_buffer_info.block_size = pcm_buffer_info.play_buffer_info.buffer_size / pcm_buffer_info.play_buffer_info.block_num;
        int pcm_buffer_total_size = pcm_buffer_info.play_buffer_info.buffer_size * pcm_buffer_info.play_buffer_info.buffer_num;
        if (sap_info.pcm_buffer_size < pcm_buffer_total_size)
        {
            if (sap_info.pcm_buffer != NULL)
            {
                vPortFree(sap_info.pcm_buffer);
                sap_info.pcm_buffer = NULL;
            }
        }

        if (sap_info.pcm_buffer == NULL)
        {
            sap_info.pcm_buffer = pvPortMalloc(pcm_buffer_total_size);
            // mprintf("pvPortMalloc %d\r\n",pcm_buffer_total_size);
            if (!sap_info.pcm_buffer)
            {
                mprintf("not enough memory pcm_buffer\n");
                ret = -5;
                break;
            }
            sap_info.pcm_buffer_size = pcm_buffer_total_size;
        }
        pcm_buffer_info.play_buffer_info.pcm_buffer = sap_info.pcm_buffer;
        cm_config_pcm_buffer(PLAY_CODEC_ID, CODEC_OUTPUT, &pcm_buffer_info);
        // uint32_t ret_buf;
        // cm_get_pcm_buffer(PLAY_CODEC_ID,&ret_buf,portMAX_DELAY);
        // memcpy((void*)ret_buf, tmp_buf, mp3FrameInfo.outputSamps*sizeof(short)*mp3FrameInfo.nChans);
        // cm_write_codec(PLAY_CODEC_ID, (void*)ret_buf,portMAX_DELAY);
        // static uint32_t pre_sample_rate = 0;
        // static uint32_t pre_nChans = 0;
        // if((sap_info.sample_rate != format_info.samprate) || (sap_info.channels != format_info.channels))
        {
            sap_info.sample_rate = format_info.samprate;
            sap_info.channels = format_info.channels;

            cm_sound_info_t sound_info;
            sound_info.sample_rate = format_info.samprate;
            sound_info.sample_depth = IIS_DW_16BIT;
            sound_info.channel_flag = (format_info.channels == 2) ? 3 : 1;
            cm_config_codec(PLAY_CODEC_ID, CODEC_OUTPUT, &sound_info);
        }
    } while (0);

    // if (tmp_buf)
    // {
    //     vPortFree(tmp_buf);
    // }
    if (0 == ret)
    {
        mprintf("Play start\r\n");
    }
    else
    {
        mprintf("[LOCAL_PLAY] start failed ret=%d\r\n", ret);
    }
    return ret;
}

static void wait_codec_play_finish()
{
    TickType_t wait_started = xTaskGetTickCount();
    while (cm_get_codec_empty_buffer_number(PLAY_CODEC_ID, CODEC_OUTPUT) < SAP_PCM_BUF_COUNT - 1)
    {
        if ((xTaskGetTickCount() - wait_started) >= pdMS_TO_TICKS(SAP_DRAIN_WAIT_MS))
        {
            /* cm_stop_codec reclaims the DMA-owned buffers. */
            mprintf("[LOCAL_PLAY] drain timeout empty=%d expected=%d\r\n",
                cm_get_codec_empty_buffer_number(PLAY_CODEC_ID, CODEC_OUTPUT), SAP_PCM_BUF_COUNT - 1);
            return;
        }
        vTaskDelay(1);
    }
}

/**
 * @brief Decode one frame.
 *
 * @return int  0: Decode failed;
 *              1: Decode successed,and the PCM buffer of codec manager is full, you can do some delay before the next call to this function to free up CPU for other tasks;
 *              2: Decode successed,and the PCM buffer of codec manager is not full, you'd better call this function again immediately.
 *              3: End of file, there's no source data any more, end of play.
 */
static int sap_decode_one_frame(void)
{
    int ret = 0;
    uint32_t pcm_buf;
    int bytes_left = sap_info.source_buf_bytes_left;
    int32_t read_size;
#if MP3_NO_CONSTANT_BITRATE
    extern int get_cur_frame_size( uint8_t *data, int *bytes_left);
#endif
    while (1)
    {
        //ci_logwarn(LOG_AUDIO_PLAY, "sap source_buf_bytes_left %d\n", sap_info.source_buf_bytes_left);
        read_size = SAP_SOURCE_DATA_BUF_SIZE - sap_info.source_buf_bytes_left;
        if (read_size > 0)
        {
            if(sap_info.source_buf_offset !=0)
            memmove(sap_info.source_data_buf, &sap_info.source_data_buf[sap_info.source_buf_offset], bytes_left);
            sap_info.source_buf_offset = 0;
            // read_size = pdf_fetch_data(&sap_info.source_data_buf[sap_info.source_buf_bytes_left], read_size, pdMS_TO_TICKS(200));
            read_size = pdf_fetch_data(&sap_info.source_data_buf[sap_info.source_buf_bytes_left], read_size, pdMS_TO_TICKS(32));     
            // if (wait_flag)
            // {
            //     /*等待云端数据*/
            //     vTaskDelay(50);
            //     wait_flag = false;
            // }
           // ci_logwarn(LOG_AUDIO_PLAY, "sap read %d\n", read_size);

#if MP3_NO_CONSTANT_BITRATE
            if(src_type == SAP_DATA_SRC_STREAM)//本地为恒定比特率不需要计算
            {
                sap_info.mp3_one_frame_size = get_cur_frame_size(&sap_info.source_data_buf[sap_info.source_buf_offset],&bytes_left);
                if(sap_info.mp3_one_frame_size == -1 && gCiasAiotRunParam.cloud_play_state == CLOUD_DATA_PLAYING)
                {
                    mprintf("erro mp3 frame size,no find sync\r\n");
                    continue;
                }
                mprintf("sap_info.mp3_one_frame_size = %d\r\n",sap_info.mp3_one_frame_size);
            }
#endif
            if (read_size > 0 )
            {
                #if NET_AUDIO_PLAY_BY_MP3
                /*云端MP3等待数据达到一帧后才解码*/
                if((src_type == SAP_DATA_SRC_FLASH) || (src_type == SAP_DATA_SRC_STREAM &&(read_size + sap_info.source_buf_bytes_left>= sap_info.mp3_one_frame_size)))
	            {
                    bytes_left += read_size;
                    sap_info.source_buf_bytes_left = bytes_left;
                    break;
	            }
                else
                {
                    bytes_left += read_size;
                    sap_info.source_buf_bytes_left = bytes_left;
                    continue;
                }
                #else
                bytes_left += read_size;
                sap_info.source_buf_bytes_left = bytes_left;
                break;
                #endif
            }
            else if (read_size == -1 && sap_info.source_buf_bytes_left == 0) // 缓存内无数据，并且请求数据任务删除
            {
                wait_codec_play_finish();
                ret = 3;
                return ret;
            }
            else if (sap_info.source_buf_bytes_left > 0)
            {
#if NET_AUDIO_PLAY_BY_PCM
                /*pcm格式缓存内数据小于PCM_FRAME_SIZE需等待后续数据，否则播放任务会结束*/
#if AUDIO_PLAYER_ENABLE
                if (src_type == SAP_DATA_SRC_STREAM)
#endif   
                {
                    if(sap_info.source_buf_bytes_left >= PCM_FRAME_SIZE || gCiasAiotRunParam.cloud_play_state != CLOUD_DATA_PLAYING)
                    break;
                }
#if AUDIO_PLAYER_ENABLE
                else
                {
                    /*PCM开启本地播报*/
                    break;
                }
#endif  
#elif  NET_AUDIO_PLAY_BY_G722
                if(gCiasAiotRunParam.cloud_play_state != CLOUD_DATA_PLAYING)
                {
                    break;
                }
#elif NET_AUDIO_PLAY_BY_MP3
                /*云端播报mp3格式时缓存内有数据，需等待云端后续的数据，否则解码寻找帧头会错*/
                if ((gCiasAiotRunParam.cloud_play_state != CLOUD_DATA_PLAYING) || (sap_info.source_buf_bytes_left >= sap_info.mp3_one_frame_size))
                {
                    // 云端播放超时结束,清除MP3缓存剩余数据
                    if (src_type == SAP_DATA_SRC_STREAM && gCiasAiotRunParam.cloud_play_state == CLOUD_PLAYING_DATA_WITING_TIMEOUT)
                    {
                        memset(sap_info.source_data_buf, 0, SAP_SOURCE_DATA_BUF_SIZE);
                    }
                    break;
                }
#else
                break;//无云端播报直接解码
#endif
                // wait_flag = true;
            }
            else
            {
                #if NET_AUDIO_PLAY_BY_PCM || NET_AUDIO_PLAY_BY_G722 || NET_AUDIO_PLAY_BY_MP3
                #if NET_AUDIO_PLAY_BY_MP3
                if((cm_get_codec_empty_buffer_number(PLAY_CODEC_ID, CODEC_OUTPUT) >= SAP_PCM_BUF_COUNT - 1) && gCiasAiotRunParam.play_cloud_end_flag)
                {
                    break;
                }
                #endif
                /*仅云端播放时,缓存没有数据,也没收到云端数据，需等待*/
                if (gCiasAiotRunParam.cloud_play_state != CLOUD_DATA_PLAYING)
                #endif
                {
                    break;
                }
                // wait_flag = true;
            }
        }
        else // 缓存满了，继续执行去解码
        {
            break;
        }
    }

    cm_get_pcm_buffer(PLAY_CODEC_ID, &pcm_buf, pdMS_TO_TICKS(SAP_PCM_BUFFER_WAIT_MS));
    if (0 == pcm_buf)
    {
        /* The DAC stopped returning buffers; end this prompt (no voice-ID ack). */
        mprintf("[LOCAL_PLAY] output stalled waitMs=%u frames=%lu\r\n",
            (unsigned int)SAP_PCM_BUFFER_WAIT_MS, (unsigned long)sap_info.decode_frame_count);
        return 0;
    }
    int32_t err = sap_info.cur_decoder->decode_one_frame(sap_info.decoder_handle, &sap_info.source_data_buf[sap_info.source_buf_offset], &bytes_left, (void *)pcm_buf, 0); // Decode a frame.
   // ci_logwarn(LOG_AUDIO_PLAY, "audio decorde err %d,bytes_left %d\n", err, bytes_left);
    #if NET_AUDIO_PLAY_BY_MP3
    #if !MP3_NO_CONSTANT_BITRATE
    //恒定比特率直接赋值解码的大小
    if(sap_info.mp3_one_frame_size ==0 && src_type == SAP_DATA_SRC_STREAM)
    {
        sap_info.mp3_one_frame_size = sap_info.source_buf_bytes_left - bytes_left;
        mprintf("CBR mp3_one_frame_size =%d\r\n",sap_info.mp3_one_frame_size);
    }
    #endif
    #endif
    if (0 == err)
    {
        if (bytes_left >= 0)
        {
            /* ESP scales streamed downlink PCM before I2S. Only local/simple-player
             * decoded PCM uses the CI prompt ratio. */
            audio_play_apply_local_pcm_gain((void *)pcm_buf, sap_info.frame_pcm_size);
            cm_write_codec(PLAY_CODEC_ID, (void *)pcm_buf, pdMS_TO_TICKS(SAP_PCM_BUFFER_WAIT_MS));
        }
        else
        {
            cm_release_pcm_buffer(PLAY_CODEC_ID, CODEC_OUTPUT, (void *)pcm_buf);
            bytes_left = 0;
        }
        int bytes_used = sap_info.source_buf_bytes_left - bytes_left;
        sap_info.source_buf_bytes_left = bytes_left;
        sap_info.source_buf_offset += bytes_used;
        sap_info.decode_frame_count += 1;
        if (sap_info.decode_frame_count == 3)
        {
            cm_start_codec(PLAY_CODEC_ID, CODEC_OUTPUT);
            cm_set_codec_mute(PLAY_CODEC_ID, CODEC_OUTPUT, 3, DISABLE);
        }
        ret = 1;
    }
    else
    {
        cm_release_pcm_buffer(PLAY_CODEC_ID, CODEC_OUTPUT, (void *)pcm_buf);
        wait_codec_play_finish();
        //ci_logwarn(LOG_AUDIO_PLAY, "audio decode err %d,bad frame!\n", err);
    }
    return ret;
}

static int sap_stop_play_inner(int32_t play_cb_state)
{
    int ret = 0;
    bool output_owned = sap_info.output_owned;

    /* A rejected start never touched the DAC, which the downlink may own. */
    if (output_owned)
    {
        cm_set_codec_mute(PLAY_CODEC_ID, CODEC_OUTPUT, 3, ENABLE);
        cm_stop_codec(PLAY_CODEC_ID, CODEC_OUTPUT);
        cm_report_output_diagnostics(PLAY_CODEC_ID, "local");
    }
    mprintf("[LOCAL_PCM] samples=%lu peak=%lu clippedSamples=%lu gainRatioPercent=%u dacAnalogCode=%u dacDigitalCode=%u endStatus=%ld flashCompleted=%u\r\n",
        (unsigned long)sap_info.diagnostic_pcm_samples,
        (unsigned long)sap_info.diagnostic_pcm_peak,
        (unsigned long)sap_info.diagnostic_pcm_clipped,
        (unsigned int)sap_info.gain_ratio_percent,
        (unsigned int)(CODEC->reg2d & 0x1fU),
        (unsigned int)(CODEC->reg6 & 0xffU), (long)play_cb_state,
        (unsigned int)sap_flash_prompt_completed());
    if (sap_info.cur_decoder && sap_info.decoder_handle)
    {
        sap_info.cur_decoder->deinit(sap_info.decoder_handle);
        sap_info.decoder_handle = NULL;
    }
    if (sap_info.pcm_buffer != NULL)
    {
        // mprintf("vPortFree\r\n");
        vPortFree(sap_info.pcm_buffer);
        sap_info.pcm_buffer = NULL;
    }
    pdf_deinit();
    #if NET_AUDIO_PLAY_BY_MP3
    sap_info.mp3_one_frame_size = 0;
    #endif
    if(src_type == SAP_DATA_SRC_FLASH)
    {
        cias_send_cmd(LOCAL_AUDIO_PLAY_STOP, DEF_FILL);
    }

    /* While the downlink owns output, PLAYING is its AEC state, not ours. */
    if(output_owned && CI_SS_PLAY_STATE_PLAYING == ciss_get(CI_SS_PLAY_STATE) && !check_combination_index_state())
    {
        ciss_set(CI_SS_PLAY_STATE, CI_SS_PLAY_STATE_PLAYING_TO_IDLE); // 设置播放结束
    }
    if (output_owned)
    {
        /* Release before the callback: the prompt queue may start the next
         * prompt or close the PA through the arbiter. */
        sap_info.output_owned = false;
        audio_output_release(AUDIO_OUTPUT_OWNER_LOCAL);
    }
    ci_loginfo(LOG_AUDIO_PLAY, "Play end play_cb_state =%d\r\n", play_cb_state);
    if (sap_info.play_end_callback)
    {
        sap_info.play_end_callback(play_cb_state);
    }
    return ret;
}

/**
 * @brief Task function of player
 *
 * @param pvParameters Task parameter.
 */
static void task_simple_audio_player(void *pvParameters)
{
    sap_info.state = SAP_STATE_IDLE; // 播放状态初始化
    audio_play_state = AUDIO_PLAY_STATE_IDLE;
    TickType_t wait_time = portMAX_DELAY;
    fetch_sem = xSemaphoreCreateMutex();
    if (NULL == fetch_sem)
    {
        mprintf("fetch_MuxSem creat fail\r\n");
        return;
    }
    sap_info.msg_queue = xQueueCreate(SAP_MSG_QUEUE_LENGTH, sizeof(sap_msg_t));
    while (1)
    {
        sap_msg_t msg;
        BaseType_t rst = xQueueReceive(sap_info.msg_queue, &msg, wait_time);
        sap_loop_count++;
        if (rst == pdTRUE) // If received a message from the message queue.
        {
            // Received a message.
            if (sap_info.state != SAP_STATE_IDLE)
            {
                // stop last play.
                sap_info.state = SAP_STATE_STOPPING;
                sap_stop_play_inner(-1);
                // mprintf("SAP_STATE_IDLE2\r\n");
                sap_info.state = SAP_STATE_IDLE;
                audio_play_state = AUDIO_PLAY_STATE_IDLE;
            }
            wait_time = 0;
            if (msg.msg_id == SAP_MSG_START_PLAY)
            {
                // start current play request.
                sap_info.state = SAP_STATE_STARTING;
                audio_play_state = AUDIO_PLAY_STATE_START;
                int rst = sap_start_play_inner(&msg);
                if (rst != 0)
                {
                    // ci_logerr(LOG_AUDIO_PLAY, "start play failed,err %d!\n", rst);
                    sap_info.state = SAP_STATE_STOPPING;
                    sap_stop_play_inner(-1);
                    sap_info.state = SAP_STATE_IDLE;
                    audio_play_state = AUDIO_PLAY_STATE_IDLE;
                    wait_time = portMAX_DELAY;
                }
                else
                {
                    ciss_set(CI_SS_PLAY_STATE, CI_SS_PLAY_STATE_PLAYING);
                    sap_info.state = SAP_STATE_PLAYING;
                    if (src_type == SAP_DATA_SRC_STREAM)
                    {
                        #if NET_AUDIO_PLAY_BY_PCM || NET_AUDIO_PLAY_BY_G722 || NET_AUDIO_PLAY_BY_MP3
                        gCiasAiotRunParam.cloud_play_state = CLOUD_DATA_PLAYING;
                        #endif
                    }
                    else if(src_type == SAP_DATA_SRC_FLASH)
                    {
                        cias_send_cmd(LOCAL_AUDIO_PLAY_START, DEF_FILL);
                    }
                    else
                    {
                        /*nothing*/
                    }
                    audio_play_state = AUDIO_PLAY_STATE_PLAYING;
                }
            }
        }
        else
        {
            // No message
            if (sap_info.state == SAP_STATE_PLAYING)
            {
                // decode one frame
                int rst = sap_decode_one_frame();
                if (rst == 3 || rst == 0)
                {
                    ci_logdebug(LOG_AUDIO_PLAY, "end err %d\n", rst);
                    sap_info.state = SAP_STATE_STOPPING;
                    /* Codec starts on frame three. Only a natural EOF after output can
                     * acknowledge a voice ID. Preserve queue progression for other
                     * prompts, including a silent segment in a combination. */
                    sap_info.flash_prompt_eof = src_type == SAP_DATA_SRC_FLASH && rst == 3;
                    sap_stop_play_inner(0);
                    // mprintf("SAP_STATE_IDLE3\r\n");
                    sap_info.state = SAP_STATE_IDLE;
                    audio_play_state = AUDIO_PLAY_STATE_IDLE;
                    wait_time = portMAX_DELAY;
                }
                else
                {
                    wait_time = rst ? 0 : 2;
                }
            }
            else if (sap_info.state == SAP_STATE_IDLE)
            {
                wait_time = portMAX_DELAY;
            }
            else
            {
                wait_time = 0;
            }
        }
    }
}

int sap_register_decoder(audio_decoder_interface_t *decoder)
{
    if (decoder == NULL)
    {
        return -1;
    }
    decoder->next = sap_info.decoder_chain;
    sap_info.decoder_chain = decoder;
    return 0;
}

/**
 * @brief 返回播放器task状态
 *
 * @return uint32_t 播放处理任务状态-兼容自学习中播报状态
 */
uint32_t get_audio_play_state(void)
{
    return audio_play_state;
}
#endif
