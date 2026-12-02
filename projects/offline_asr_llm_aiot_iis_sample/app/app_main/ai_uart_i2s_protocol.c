#include "ai_uart_i2s_protocol.h"

#include <stdbool.h>
#include <string.h>

#include "FreeRTOS.h"
#include "semphr.h"
#include "task.h"
#include "simple_audio_player.h"
#include "board.h"
#include "ci130x_audio_pre_rslt_out.h"
#include "ci130x_core_eclic.h"
#include "ci130x_uart.h"
#include "ci_assert.h"
#include "codec_manager.h"
#include "status_share.h"
#include "system_msg_deal.h"
#include "user_config.h"
#include "cias_audio_data_handle.h"
#include "ci130x_dpmu.h"
#include "ci130x_scu.h"
#include "ci_flash_data_info.h"

#define AI_UART_PROTOCOL_VERSION 0x04
#define AI_UART_SOF0 0xA5
#define AI_UART_SOF1 0x5A
#define AI_UART_MAX_PAYLOAD 48
#define AI_UART_RX_MAX_PAYLOAD 64
#define AI_UART_HEARTBEAT_MS 1000
#define AI_UART_TASK_STACK_WORDS 768
#define AI_UART_PEER_TIMEOUT_MS 3000
#define AI_UART_FIRMWARE_INFO_INTERVAL_MS 30000
#define AI_PLAY_STOP_WAIT_MS 250
#define AI_DOWNLINK_FINISH_TIMEOUT_MS 1500
#define AI_DOWNLINK_FINISH_POLL_MS 5
#define AI_AEC_START_WARN_MS 500
#define AI_DOWNLINK_PCM_BUFFER_COUNT 4
#define AI_DOWNLINK_DAC_WAIT_MS 100
/* Raise the gated HPOUT gain over this many written frames (16 ms each). The
 * DAC queue still holds up to AI_DOWNLINK_PCM_BUFFER_COUNT earlier silent
 * frames, so the ramp completes before the first real sample is audible. */
#define AI_OUTPUT_GATE_RAMP_FRAMES 3
/* Fallback only; the root-cause paths are bounded. */
#define AI_SELF_HEAL_SYS_STALL_MS 10000
#define AI_SELF_HEAL_PLAYER_STALL_MS 5000
/* RUNTIME_STARTED retry: an ESP without support ignores the type. */
#define AI_RUNTIME_STARTED_RETRY_MS 1000
#define AI_RUNTIME_STARTED_MAX_ATTEMPTS 10
#define AI_AEC_START_WARN_POLLS \
    ((AI_AEC_START_WARN_MS + AI_UART_TASK_POLL_MS - 1U) / AI_UART_TASK_POLL_MS)

#define AI_UART_MSG_ACK 0x03
#define AI_UART_MSG_PING 0x05
#define AI_UART_MSG_PONG 0x06
#define AI_UART_MSG_WAKE_DETECTED 0x10
#define AI_UART_MSG_DING_DONE 0x11
#define AI_UART_MSG_UPLINK_READY 0x12
#define AI_UART_MSG_STATE 0x16
#define AI_UART_MSG_FIRMWARE_INFO 0x18
#define AI_UART_MSG_RUNTIME_STARTED CI_RUNTIME_STARTED_MESSAGE
#define AI_UART_MSG_START_DOWNLINK 0x22
#define AI_UART_MSG_STOP_DOWNLINK 0x23
#define AI_UART_MSG_SET_VOLUME 0x24
#define AI_UART_MSG_ENTER_WAKEUP_WAIT 0x25
#define AI_UART_MSG_FINISH_DOWNLINK 0x26
#define AI_UART_MSG_ENTER_OTA_MODE 0x28

#define AI_UART_ACK_OK 0x00
#define AI_UART_ACK_UNSUPPORTED 0x02
#define AI_UART_ACK_FAILED 0x03

#include "ci_conversation.h"

#define AI_UART_STATE_WAKEUP_WAIT 0x01
#define AI_UART_STATE_LISTENING 0x02
#define AI_UART_STATE_DOWNLINK_PLAYING 0x04

static SemaphoreHandle_t send_mutex;
/* Announces this CI runtime to ESP so it resynchronizes volume and state
 * without waiting for a peer timeout. Cleared by ESP's ACK (system task). */
static volatile uint8_t runtime_started_pending;
static uint8_t runtime_started_payload[CI_RUNTIME_STARTED_PAYLOAD_LEN];

/* Survives a soft or watchdog reset (.no_init is not cleared at startup), not
 * power loss. magic+check reject garbage, so an unrecorded or wiped note
 * reports CI_RESTART_REASON_UNKNOWN. */
#define CI_RESET_NOTE_MAGIC 0x4C52534EU
typedef struct
{
    uint32_t magic;
    uint32_t reason;
    uint32_t detail;
    uint32_t uptime_s;
    uint32_t check;
} ci_reset_note_t;
static ci_reset_note_t ci_reset_note __attribute__((section(".no_init")));

static uint32_t ci_reset_note_check(const ci_reset_note_t *note)
{
    return (note->magic ^ 0x9E3779B9U) + note->reason * 0x85EBCA6BU +
        note->detail * 0xC2B2AE35U + note->uptime_s * 0x27D4EB2FU;
}

static void ci_reset_note_store(uint32_t reason, uint32_t detail, uint32_t uptime_s)
{
    ci_reset_note.magic = CI_RESET_NOTE_MAGIC;
    ci_reset_note.reason = reason;
    ci_reset_note.detail = detail;
    ci_reset_note.uptime_s = uptime_s;
    ci_reset_note.check = ci_reset_note_check(&ci_reset_note);
}

static void ci_reset_note_write(uint32_t reason, uint32_t detail, uint32_t uptime_s)
{
    taskENTER_CRITICAL();
    ci_reset_note_store(reason, detail, uptime_s);
    taskEXIT_CRITICAL();
}

void ci_reset_note_record(uint8_t reason, uint32_t detail)
{
    ci_reset_note_write(reason, detail,
        (uint32_t)(xTaskGetTickCount() / pdMS_TO_TICKS(1000)));
}

static void ci_reset_note_refresh_uptime(TickType_t now)
{
    uint32_t uptime_s = (uint32_t)(now / pdMS_TO_TICKS(1000));
    if(uptime_s != ci_reset_note.uptime_s)
    {
        ci_reset_note_write(ci_reset_note.reason, ci_reset_note.detail, uptime_s);
    }
}

/* Consumes the previous runtime's note and arms this one as UNKNOWN, so any
 * later unrecorded reset (watchdog, trap) still reports how long it ran. */
static void ci_reset_note_take(uint8_t *payload)
{
    uint32_t reason = CI_RESTART_REASON_POWER_ON;
    uint32_t detail = 0;
    uint32_t uptime_s = 0;
    /* noteValid=0 after an abnormal reset means the bootloader overwrote
     * .no_init, so no reason can survive; the [HANG] log line still does. */
    uint8_t note_valid = (CI_RESET_NOTE_MAGIC == ci_reset_note.magic &&
        ci_reset_note.check == ci_reset_note_check(&ci_reset_note)) ? 1U : 0U;
    if(RETURN_OK != scu_get_system_reset_state())
    {
        reason = CI_RESTART_REASON_UNKNOWN;
        if(note_valid)
        {
            reason = ci_reset_note.reason;
            detail = ci_reset_note.detail;
            uptime_s = ci_reset_note.uptime_s;
            if(CI_RESTART_REASON_POWER_ON == reason)
            {
                reason = CI_RESTART_REASON_UNKNOWN;
            }
        }
    }
    payload[0] = (uint8_t)reason;
    for(uint8_t i = 0; i < 4; i++)
    {
        payload[1 + i] = (uint8_t)(detail >> (8 * i));
        payload[5 + i] = (uint8_t)(uptime_s >> (8 * i));
    }
    mprintf("[AI_UART] runtime start reason=%u detail=0x%08lx previousUptimeS=%lu noteValid=%u\r\n",
        (unsigned int)reason, (unsigned long)detail, (unsigned long)uptime_s,
        (unsigned int)note_valid);
    ci_reset_note_write(CI_RESTART_REASON_UNKNOWN, 0, 0);
}
static SemaphoreHandle_t downlink_mutex;
typedef enum
{
    AI_LINK_LOST = 0,
    AI_LINK_READY,
    AI_LINK_STOPPING,
}ai_link_state_t;

static volatile ai_link_state_t link_state = AI_LINK_LOST;
/* At most one timeout event is queued; only the system task consumes it. */
static volatile uint8_t timeout_event_queued;
static volatile uint8_t current_state = AI_UART_STATE_WAKEUP_WAIT;
static volatile uint8_t conversation_state = CI_CONVERSATION_STATE_INACTIVE;
static volatile TickType_t conversation_state_tick;
static void set_conversation_state(uint8_t state)
{
    taskENTER_CRITICAL();
    conversation_state_tick = xTaskGetTickCount();
    conversation_state = state;
    taskEXIT_CRITICAL();
}
static volatile uint8_t downlink_enabled;
static volatile uint8_t downlink_codec_started;
static volatile uint8_t i2s_rx_ready;
static volatile uint8_t firmware_info_sent;
static volatile TickType_t last_peer_tick;
static volatile TickType_t last_firmware_info_tick;
static uint8_t tx_seq;
static uint32_t downlink_bytes;
static uint32_t downlink_nonzero_samples;
typedef struct
{
    uint32_t nonzero_hash;
    uint32_t peak;
    uint32_t stereo_mismatches;
}ai_downlink_pcm_trace_t;
static ai_downlink_pcm_trace_t downlink_pcm_trace;
typedef enum
{
    AI_DOWNLINK_FAULT_NONE = 0,
    AI_DOWNLINK_FAULT_RX,
    AI_DOWNLINK_FAULT_RX_OVERRUN,
    AI_DOWNLINK_FAULT_DAC_TIMEOUT,
    AI_DOWNLINK_FAULT_DAC_QUEUE,
    AI_DOWNLINK_FAULT_FINISH_PCM_TIMEOUT,
    AI_DOWNLINK_FAULT_FINISH_DRAIN_TIMEOUT,
}ai_downlink_fault_t;
static void freeze_downlink_fault(ai_downlink_fault_t fault, int32_t detail);
/* All lifecycle/fault fields are protected by downlink_mutex. The system
 * message owner alone starts/stops hardware; the worker may only freeze ingress. */
static uint32_t downlink_generation;
/* Downlink output gate, owned under downlink_mutex: CLOSED from START until
 * the first nonzero PCM frame, RAMPING for AI_OUTPUT_GATE_RAMP_FRAMES writes. */
typedef enum
{
    AI_OUTPUT_GATE_OPEN = 0,
    AI_OUTPUT_GATE_CLOSED,
    AI_OUTPUT_GATE_RAMPING,
} ai_output_gate_state_t;
static ai_output_gate_state_t downlink_gate_state = AI_OUTPUT_GATE_OPEN;
static TickType_t downlink_gate_closed_tick;
static uint32_t downlink_gate_silent_frames;
static uint32_t downlink_rx_overruns;
static ai_downlink_fault_t downlink_fault;
static int32_t downlink_fault_detail;
static uint8_t downlink_fault_event_queued;
typedef struct
{
    uint32_t generation;
    uint32_t size;
    uint32_t nonzero_samples;
    TickType_t waiting_since;
    ai_downlink_pcm_trace_t trace;
    int16_t pcm[AUDIO_CAP_POINT_NUM_PER_FRM];
}ai_downlink_pending_t;
/* Worker-only scratch, never a borrowed DMA/DAC pointer. Off the small task stack. */
static ai_downlink_pending_t downlink_pending;
static int16_t downlink_input_copy[2U * AUDIO_CAP_POINT_NUM_PER_FRM];
static volatile uint32_t dropped_commands;
static uint8_t downlink_play_buffer[
    AUDIO_CAP_POINT_NUM_PER_FRM * sizeof(int16_t) * AI_DOWNLINK_PCM_BUFFER_COUNT];

static uint8_t wait_audio_play_idle(uint32_t wait_ms)
{
    uint32_t waited_ms = 0;
    while((SAP_STATE_IDLE != sap_get_state()) && (waited_ms < wait_ms))
    {
        vTaskDelay(pdMS_TO_TICKS(5));
        waited_ms += 5;
    }
    return (SAP_STATE_IDLE == sap_get_state()) ? 1 : 0;
}

static uint8_t crc8(const uint8_t *data, uint16_t len)
{
    uint8_t crc = 0;
    for(uint16_t i = 0; i < len; i++)
    {
        crc ^= data[i];
        for(uint8_t bit = 0; bit < 8; bit++)
        {
            crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ 0x07) : (uint8_t)(crc << 1);
        }
    }
    return crc;
}

static void send_frame(uint8_t type, const uint8_t *payload, uint16_t len)
{
    uint8_t frame[AI_UART_MAX_PAYLOAD + 8];
    uint16_t pos = 0;
    if(len > AI_UART_MAX_PAYLOAD)
    {
        return;
    }
    if(send_mutex)
    {
        xSemaphoreTake(send_mutex, portMAX_DELAY);
    }
    frame[pos++] = AI_UART_SOF0;
    frame[pos++] = AI_UART_SOF1;
    frame[pos++] = AI_UART_PROTOCOL_VERSION;
    frame[pos++] = type;
    frame[pos++] = tx_seq++;
    frame[pos++] = (uint8_t)(len & 0xff);
    frame[pos++] = (uint8_t)(len >> 8);
    if(len)
    {
        memcpy(&frame[pos], payload, len);
        pos += len;
    }
    uint8_t frame_crc = crc8(&frame[2], (uint16_t)(pos - 2));
    frame[pos++] = frame_crc;
    for(uint16_t i = 0; i < pos; i++)
    {
        UartPollingSenddata((UART_TypeDef *)AI_UART_CONTROL_UART, frame[i]);
    }
    if(send_mutex)
    {
        xSemaphoreGive(send_mutex);
    }
}

static void send_firmware_info(void)
{
    const partition_table_t *table = get_partition_table();
    uint8_t payload[9] = {0};
    if(NULL == table)
    {
        mprintf("[OTA] firmware info unavailable: partition table missing\r\n");
        return;
    }
    payload[0] = table->FirmwareFormatVer;
    payload[1] = (uint8_t)(table->soft_ware_version >> 16);
    payload[2] = (uint8_t)(table->soft_ware_version >> 8);
    payload[3] = (uint8_t)table->soft_ware_version;
    payload[4] = (uint8_t)(table->hard_ware_version >> 16);
    payload[5] = (uint8_t)(table->hard_ware_version >> 8);
    payload[6] = (uint8_t)table->hard_ware_version;
    if(0xF0 == table->user_code2_status)
    {
        payload[7] = 2;
    }
    else if(0xF0 == table->user_code1_status)
    {
        payload[7] = 1;
    }
    payload[8] = 0;
    send_frame(AI_UART_MSG_FIRMWARE_INFO, payload, sizeof(payload));
    firmware_info_sent = 1;
    last_firmware_info_tick = xTaskGetTickCount();
}

static void send_ack(uint8_t seq, uint8_t status)
{
    uint8_t payload[2] = {seq, status};
    send_frame(AI_UART_MSG_ACK, payload, sizeof(payload));
}

static void send_state(uint8_t state)
{
    current_state = state;
    send_frame(AI_UART_MSG_STATE, &state, 1);
}

static void send_uplink_ready(void)
{
    static const uint8_t payload[5] = {0x80, 0x3e, 0x00, 0x10, 0x02};
    send_frame(AI_UART_MSG_UPLINK_READY, payload, sizeof(payload));
}

static void report_downlink_fault(uint32_t generation, ai_downlink_fault_t fault, int32_t detail)
{
    const char *reason = "unknown";
    switch(fault)
    {
    case AI_DOWNLINK_FAULT_RX: reason = "rx_copy"; break;
    case AI_DOWNLINK_FAULT_RX_OVERRUN: reason = "rx_overrun"; break;
    case AI_DOWNLINK_FAULT_DAC_TIMEOUT: reason = "dac_wait_timeout"; break;
    case AI_DOWNLINK_FAULT_DAC_QUEUE: reason = "dac_queue"; break;
    case AI_DOWNLINK_FAULT_FINISH_PCM_TIMEOUT: reason = "pcm_timeout"; break;
    case AI_DOWNLINK_FAULT_FINISH_DRAIN_TIMEOUT: reason = "codec_drain_timeout"; break;
    default: break;
    }
    mprintf("[DOWNLINK] fault stopped owner=system generation=%lu reason=%s detail=%ld pa=%s\r\n",
        (unsigned long)generation, reason, (long)detail,
        PLAYER_CONTROL_PA ? "off" : "keep-on");
}

static void stop_downlink(void)
{
    uint8_t was_active;
    uint8_t aec_tail_armed = 0;
    uint32_t stopped_bytes;
    uint32_t stopped_nonzero_samples;
    ai_downlink_pcm_trace_t stopped_trace;
    ai_output_gate_state_t gate_released_state = AI_OUTPUT_GATE_OPEN;
    uint32_t gate_released_ms = 0;
    uint32_t gate_released_silent_frames = 0;

    xSemaphoreTake(downlink_mutex, portMAX_DELAY);
    was_active = downlink_enabled || downlink_codec_started;
    downlink_enabled = 0;
    downlink_generation++;
    downlink_fault_event_queued = 0;
    /* Retain downlink_fault until a new START, including after a duplicate
     * STOP. A late FINISH must not turn an already failed stream into success. */
    if(downlink_codec_started)
    {
        cm_set_codec_mute(PLAY_CODEC_ID, CODEC_OUTPUT, 3, ENABLE);
#if PLAYER_CONTROL_PA
        /* Close the active owner's PA before HPOUT or the DAC clock changes.
         * A duplicate STOP must not mute a later local prompt. */
        audio_play_hw_pa_da_ctl(DISABLE, true);
#endif
        cm_stop_codec(PLAY_CODEC_ID, CODEC_OUTPUT);
        /* The PA is already off: restoring the configured analog gain is
         * silent, and local prompts never inherit a closed gate. */
        if(AI_OUTPUT_GATE_OPEN != downlink_gate_state)
        {
            gate_released_state = downlink_gate_state;
            gate_released_ms = (uint32_t)((xTaskGetTickCount() - downlink_gate_closed_tick) * portTICK_PERIOD_MS);
            gate_released_silent_frames = downlink_gate_silent_frames;
        }
        audio_play_output_gate_release();
        downlink_gate_state = AI_OUTPUT_GATE_OPEN;
        /* Let the AEC owner drain the acoustic/reference tail and restore ALC.
         * Writing IDLE directly bypasses that cleanup and can leak the speaker
         * tail into the next uplink while CI_SS_AEC_WORK_STATE stays stale. */
        if(CI_SS_PLAY_STATE_PLAYING == ciss_get(CI_SS_PLAY_STATE))
        {
            ciss_set(CI_SS_PLAY_STATE, CI_SS_PLAY_STATE_PLAYING_TO_IDLE);
            aec_tail_armed = 1;
        }
        downlink_codec_started = 0;
        /* DMA and PA are off: a local prompt may now claim the DAC. */
        audio_output_release(AUDIO_OUTPUT_OWNER_DOWNLINK);
    }
    stopped_bytes = downlink_bytes;
    stopped_nonzero_samples = downlink_nonzero_samples;
    stopped_trace = downlink_pcm_trace;
    xSemaphoreGive(downlink_mutex);

    if(AI_OUTPUT_GATE_OPEN != gate_released_state)
    {
        /* No real audio reached the DAC in this stream (released prearm,
         * interrupt before speech, or a stop during the ramp). */
        mprintf("[OUTPUT_GATE] released state=%s held_ms=%lu silent_frames=%lu\r\n",
            AI_OUTPUT_GATE_CLOSED == gate_released_state ? "closed" : "ramping",
            (unsigned long)gate_released_ms, (unsigned long)gate_released_silent_frames);
    }
    if(was_active)
    {
        cm_report_output_diagnostics(PLAY_CODEC_ID, "downlink");
        mprintf(
            "[DOWNLINK] stopped bytes=%u rx=drain pa=%s aec_tail=%u\r\n",
            (unsigned int)stopped_bytes,
            PLAYER_CONTROL_PA ? "off" : "keep-on",
            (unsigned int)aec_tail_armed);
        mprintf("[CI_PCM] stage=dac_queued nonzeroSamples=%lu nonzeroHash=%08lx peak=%lu stereoMismatches=%lu audibleVerified=false\r\n",
            (unsigned long)stopped_nonzero_samples,
            (unsigned long)stopped_trace.nonzero_hash,
            (unsigned long)stopped_trace.peak,
            (unsigned long)stopped_trace.stereo_mismatches);
    }
}

static uint8_t finish_downlink(uint32_t expected_nonzero_samples)
{
    TickType_t started_at = xTaskGetTickCount();
    TickType_t timeout_ticks = pdMS_TO_TICKS(AI_DOWNLINK_FINISH_TIMEOUT_MS);
    uint32_t received_nonzero_samples = 0;

    for(;;)
    {
        xSemaphoreTake(downlink_mutex, portMAX_DELAY);
        if(downlink_fault != AI_DOWNLINK_FAULT_NONE)
        {
            uint32_t generation = downlink_generation;
            ai_downlink_fault_t fault = downlink_fault;
            int32_t detail = downlink_fault_detail;
            xSemaphoreGive(downlink_mutex);
            stop_downlink();
            report_downlink_fault(generation, fault, detail);
            mprintf("[DOWNLINK] finish failed reason=stream_fault\r\n");
            return 0;
        }
        received_nonzero_samples = downlink_nonzero_samples;
        if(received_nonzero_samples >= expected_nonzero_samples)
        {
            /* Freeze ingress only after the final non-zero PCM sample has been
             * copied into PLAY_CODEC_ID. The complete codec frame containing
             * that sample is already queued, including any trailing silence. */
            downlink_enabled = 0;
            xSemaphoreGive(downlink_mutex);
            break;
        }
        xSemaphoreGive(downlink_mutex);

        if((xTaskGetTickCount() - started_at) >= timeout_ticks)
        {
            xSemaphoreTake(downlink_mutex, portMAX_DELAY);
            freeze_downlink_fault(AI_DOWNLINK_FAULT_FINISH_PCM_TIMEOUT,
                AI_DOWNLINK_FINISH_TIMEOUT_MS);
            uint32_t generation = downlink_generation;
            xSemaphoreGive(downlink_mutex);
            stop_downlink();
            report_downlink_fault(generation, downlink_fault, downlink_fault_detail);
            mprintf(
                "[DOWNLINK] finish failed reason=pcm_timeout expectedNonzero=%u receivedNonzero=%u\r\n",
                (unsigned int)expected_nonzero_samples,
                (unsigned int)received_nonzero_samples);
            return 0;
        }
        vTaskDelay(pdMS_TO_TICKS(AI_DOWNLINK_FINISH_POLL_MS));
    }

    while(cm_get_codec_busy_buffer_number(PLAY_CODEC_ID, CODEC_OUTPUT) > 0)
    {
        if((xTaskGetTickCount() - started_at) >= timeout_ticks)
        {
            int busy = cm_get_codec_busy_buffer_number(PLAY_CODEC_ID, CODEC_OUTPUT);
            xSemaphoreTake(downlink_mutex, portMAX_DELAY);
            freeze_downlink_fault(AI_DOWNLINK_FAULT_FINISH_DRAIN_TIMEOUT,
                AI_DOWNLINK_FINISH_TIMEOUT_MS);
            uint32_t generation = downlink_generation;
            xSemaphoreGive(downlink_mutex);
            stop_downlink();
            report_downlink_fault(generation, downlink_fault, downlink_fault_detail);
            mprintf(
                "[DOWNLINK] finish failed reason=codec_drain_timeout expectedNonzero=%u receivedNonzero=%u busy=%d\r\n",
                (unsigned int)expected_nonzero_samples,
                (unsigned int)received_nonzero_samples,
                busy);
            return 0;
        }
        vTaskDelay(pdMS_TO_TICKS(AI_DOWNLINK_FINISH_POLL_MS));
    }

    stop_downlink();
    mprintf(
        "[DOWNLINK] finish complete expectedNonzero=%u receivedNonzero=%u\r\n",
        (unsigned int)expected_nonzero_samples,
        (unsigned int)received_nonzero_samples);
    return 1;
}

/* Trace exactly the mono PCM passed to the DAC. The hash excludes zero-valued
 * samples so ESP/CI can compare content despite leading/trailing bus silence.
 * Caller holds downlink_mutex; no ISR, UART or extra playback owner is added. */
static uint32_t copy_downlink_pcm_with_trace(const int16_t *input, int16_t *output,
    uint32_t sample_count, ai_downlink_pcm_trace_t *trace)
{
    uint32_t nonzero_samples = 0;
    /* The trace keeps the received samples so it still matches the ESP hash;
     * the DAC gets them multiplied by the factor HPOUT removed (gain staging). */
    int64_t boost_q16 = (int64_t)audio_play_downlink_pcm_boost_q16();
    for(uint32_t i = 0; i < sample_count; i++)
    {
        int16_t left = input[2U * i];
        int16_t right = input[2U * i + 1U];
        int32_t sample = left;
        uint32_t magnitude = (uint32_t)(sample < 0 ? -sample : sample);
        int64_t product = (int64_t)left * boost_q16;
        int64_t staged = product >= 0 ? (product + 32768) >> 16 : -((-product + 32768) >> 16);
        output[i] = (int16_t)(staged > 32767 ? 32767 : (staged < -32768 ? -32768 : staged));
        if(magnitude > trace->peak)
        {
            trace->peak = magnitude;
        }
        if(left != right)
        {
            trace->stereo_mismatches++;
        }
        if(left != 0)
        {
            uint16_t bits = (uint16_t)left;
            trace->nonzero_hash = (trace->nonzero_hash ^ (bits & 0xffU)) * 0x01000193U;
            trace->nonzero_hash = (trace->nonzero_hash ^ (bits >> 8)) * 0x01000193U;
            nonzero_samples++;
        }
    }
    return nonzero_samples;
}

static void freeze_downlink_fault(ai_downlink_fault_t fault, int32_t detail)
{
    /* Caller holds downlink_mutex. No logging, hardware stop or UART here. */
    if(downlink_fault == AI_DOWNLINK_FAULT_NONE)
    {
        downlink_fault = fault;
        downlink_fault_detail = detail;
        downlink_enabled = 0;
    }
}

static void post_downlink_fault(void)
{
    sys_msg_t event;
    memset(&event, 0, sizeof(event));
    xSemaphoreTake(downlink_mutex, portMAX_DELAY);
    if(downlink_fault == AI_DOWNLINK_FAULT_NONE || !downlink_codec_started ||
       downlink_fault_event_queued)
    {
        xSemaphoreGive(downlink_mutex);
        return;
    }
    event.msg_type = SYS_MSG_TYPE_AI_DOWNLINK_FAULT;
    event.msg_data.ai_downlink_generation = downlink_generation;
    downlink_fault_event_queued = 1;
    xSemaphoreGive(downlink_mutex);
    if(pdPASS != send_msg_to_sys_task(&event, NULL))
    {
        /* Full system queue: retain the fault and retry next worker tick. */
        xSemaphoreTake(downlink_mutex, portMAX_DELAY);
        if(downlink_generation == event.msg_data.ai_downlink_generation)
        {
            downlink_fault_event_queued = 0;
        }
        xSemaphoreGive(downlink_mutex);
    }
}

void ai_uart_i2s_handle_downlink_fault(uint32_t generation)
{
    ai_downlink_fault_t fault;
    int32_t detail;
    xSemaphoreTake(downlink_mutex, portMAX_DELAY);
    if(generation != downlink_generation ||
       downlink_fault == AI_DOWNLINK_FAULT_NONE || !downlink_codec_started)
    {
        xSemaphoreGive(downlink_mutex);
        return;
    }
    fault = downlink_fault;
    detail = downlink_fault_detail;
    xSemaphoreGive(downlink_mutex);
    /* Only called by the system message owner. No START can interleave between
     * the generation check and stop; worker faults cannot change generation. */
    /* Log before the hardware stop: if the stop itself stalls, the cause
     * must already be on the console. */
    report_downlink_fault(generation, fault, detail);
    stop_downlink();
    send_state(AI_UART_STATE_LISTENING);
}

static uint8_t pump_downlink_once(void)
{
    uint8_t progressed = 0;
    uint32_t overruns = 0;
    uint8_t gate_log = 0;
    uint32_t gate_log_generation = 0;
    uint32_t gate_log_ms = 0;
    uint32_t gate_log_silent_frames = 0;
    int32_t gate_log_percent = 0;
    xSemaphoreTake(downlink_mutex, portMAX_DELAY);
    if(!i2s_rx_ready)
    {
        downlink_pending.size = 0;
        xSemaphoreGive(downlink_mutex);
        return 0;
    }
    if(!downlink_enabled)
    {
        /* The physical RX clock is always on: preserve the existing idle drain.
         * This local snapshot must not clear a frozen epoch's fault/baseline.
         * START checks discard success before enabling the next playback. */
        cm_discard_codec_input(PLAY_PRE_AUDIO_CODEC_ID, &overruns);
        downlink_pending.size = 0;
        xSemaphoreGive(downlink_mutex);
        return 0;
    }
    if(downlink_pending.generation != downlink_generation)
    {
        downlink_pending.size = 0;
    }
    if(cm_get_input_overruns(PLAY_PRE_AUDIO_CODEC_ID, &overruns))
    {
        freeze_downlink_fault(AI_DOWNLINK_FAULT_RX, -1);
    }
    else if(overruns != downlink_rx_overruns)
    {
        freeze_downlink_fault(AI_DOWNLINK_FAULT_RX_OVERRUN,
            (int32_t)(overruns - downlink_rx_overruns));
    }
    else
    {
        if(!downlink_pending.size)
        {
            uint32_t input_size = 0;
            int copied = cm_copy_codec_input(PLAY_PRE_AUDIO_CODEC_ID,
                downlink_input_copy, sizeof(downlink_input_copy), &input_size, &overruns);
            if(copied < 0 || (copied > 0 && input_size != sizeof(downlink_input_copy)))
            {
                freeze_downlink_fault(AI_DOWNLINK_FAULT_RX, copied);
            }
            else if(overruns != downlink_rx_overruns)
            {
                freeze_downlink_fault(AI_DOWNLINK_FAULT_RX_OVERRUN,
                    (int32_t)(overruns - downlink_rx_overruns));
            }
            else if(copied > 0)
            {
                downlink_pending.generation = downlink_generation;
                downlink_pending.trace = downlink_pcm_trace;
                downlink_pending.nonzero_samples = copy_downlink_pcm_with_trace(
                    downlink_input_copy, downlink_pending.pcm,
                    AUDIO_CAP_POINT_NUM_PER_FRM, &downlink_pending.trace);
                downlink_pending.size = sizeof(downlink_pending.pcm);
                downlink_pending.waiting_since = xTaskGetTickCount();
            }
        }
        if(downlink_pending.size && downlink_enabled)
        {
            /* Recheck after the bounded copy/hash, and on every DAC retry. A
             * real ring overrun is a failed stream, not silent frame dropping. */
            if(cm_get_input_overruns(PLAY_PRE_AUDIO_CODEC_ID, &overruns))
            {
                freeze_downlink_fault(AI_DOWNLINK_FAULT_RX, -1);
            }
            else if(overruns != downlink_rx_overruns)
            {
                freeze_downlink_fault(AI_DOWNLINK_FAULT_RX_OVERRUN,
                    (int32_t)(overruns - downlink_rx_overruns));
            }
            else
            {
                int written = cm_try_write_codec_pcm(PLAY_CODEC_ID,
                    downlink_pending.pcm, downlink_pending.size);
                if(written > 0)
                {
                    if(AI_OUTPUT_GATE_CLOSED == downlink_gate_state)
                    {
                        if(downlink_pending.nonzero_samples)
                        {
                            /* First real audio: queued silent frames still
                             * play ahead of it while HPOUT ramps up. */
                            downlink_gate_state = AI_OUTPUT_GATE_RAMPING;
                            gate_log = 1;
                            gate_log_generation = downlink_generation;
                            gate_log_ms = (uint32_t)((xTaskGetTickCount() - downlink_gate_closed_tick) * portTICK_PERIOD_MS);
                            gate_log_silent_frames = downlink_gate_silent_frames;
                        }
                        else
                        {
                            downlink_gate_silent_frames++;
                        }
                    }
                    if(AI_OUTPUT_GATE_RAMPING == downlink_gate_state)
                    {
                        int32_t target = audio_play_output_target_percent();
                        int32_t step = (target + AI_OUTPUT_GATE_RAMP_FRAMES - 1) / AI_OUTPUT_GATE_RAMP_FRAMES;
                        gate_log_percent = audio_play_output_gate_step(step > 0 ? step : 1);
                        if(gate_log_percent >= target)
                        {
                            downlink_gate_state = AI_OUTPUT_GATE_OPEN;
                            if(!gate_log)
                            {
                                gate_log = 2;
                                gate_log_generation = downlink_generation;
                            }
                        }
                    }
                    downlink_bytes += downlink_pending.size;
                    downlink_nonzero_samples += downlink_pending.nonzero_samples;
                    downlink_pcm_trace = downlink_pending.trace;
                    downlink_pending.size = 0;
                    progressed = 1;
                }
                else if(written < 0)
                {
                    freeze_downlink_fault(AI_DOWNLINK_FAULT_DAC_QUEUE, written);
                }
                else if((xTaskGetTickCount() - downlink_pending.waiting_since) >=
                        pdMS_TO_TICKS(AI_DOWNLINK_DAC_WAIT_MS))
                {
                    freeze_downlink_fault(AI_DOWNLINK_FAULT_DAC_TIMEOUT,
                        AI_DOWNLINK_DAC_WAIT_MS);
                }
            }
        }
    }
    xSemaphoreGive(downlink_mutex);
    if(1 == gate_log)
    {
        mprintf("[OUTPUT_GATE] opening generation=%lu held_ms=%lu silent_frames=%lu applied_pct=%ld\r\n",
            (unsigned long)gate_log_generation, (unsigned long)gate_log_ms,
            (unsigned long)gate_log_silent_frames, (long)gate_log_percent);
    }
    else if(2 == gate_log)
    {
        mprintf("[OUTPUT_GATE] open generation=%lu applied_pct=%ld\r\n",
            (unsigned long)gate_log_generation, (long)gate_log_percent);
    }
    return progressed;
}

static void downlink_task(void *arg)
{
    (void)arg;
    for(;;)
    {
        uint8_t progressed = pump_downlink_once();
        post_downlink_fault();
        if(!progressed)
        {
            /* No mutex or DAC loan survives this wait. Retry the same owned
             * frame; normal DAC backpressure does not consume another RX block. */
            vTaskDelay(1);
        }
    }
}

static uint8_t start_downlink(void)
{
    cm_pcm_buffer_info_t pcm_buffer_info = {0};
    cm_sound_info_t sound_info = {0};

    xSemaphoreTake(downlink_mutex, portMAX_DELAY);
    if(downlink_enabled)
    {
        xSemaphoreGive(downlink_mutex);
        return 1;
    }
    if(downlink_codec_started)
    {
        /* The failed old owner must finish cleanup before queues are rebuilt. */
        xSemaphoreGive(downlink_mutex);
        return 0;
    }
    if(!i2s_rx_ready)
    {
        xSemaphoreGive(downlink_mutex);
        mprintf("[DOWNLINK] start failed: i2s rx not ready\r\n");
        return 0;
    }
    if(SAP_STATE_IDLE != sap_get_state())
    {
        sap_stop();
        if(!wait_audio_play_idle(AI_PLAY_STOP_WAIT_MS))
        {
            xSemaphoreGive(downlink_mutex);
            mprintf("[DOWNLINK] start failed: player busy\r\n");
            return 0;
        }
    }
    if(!audio_output_claim(AUDIO_OUTPUT_OWNER_DOWNLINK))
    {
        /* A START queued to the local player can be dequeued after the idle
         * check above; the claim, not the player state, decides ownership. */
        sap_stop();
        if(!wait_audio_play_idle(AI_PLAY_STOP_WAIT_MS) ||
           !audio_output_claim(AUDIO_OUTPUT_OWNER_DOWNLINK))
        {
            xSemaphoreGive(downlink_mutex);
            mprintf("[DOWNLINK] start failed: output owner=%d\r\n",
                (int)audio_output_current_owner());
            return 0;
        }
    }

    /* Local prompts may leave PLAY_CODEC_ID configured for stereo. The ESP wire
     * format stays stereo-duplicate, but the physical DAC/AEC path is mono. */
    pcm_buffer_info.play_buffer_info.block_num = 1;
    pcm_buffer_info.play_buffer_info.buffer_num = AI_DOWNLINK_PCM_BUFFER_COUNT;
    pcm_buffer_info.play_buffer_info.block_size =
        AUDIO_CAP_POINT_NUM_PER_FRM * sizeof(int16_t);
    pcm_buffer_info.play_buffer_info.buffer_size =
        pcm_buffer_info.play_buffer_info.block_size;
    pcm_buffer_info.play_buffer_info.pcm_buffer = downlink_play_buffer;
    cm_config_pcm_buffer(PLAY_CODEC_ID, CODEC_OUTPUT, &pcm_buffer_info);

    sound_info.sample_rate = 16000;
    sound_info.channel_flag = 1;
    sound_info.sample_depth = IIS_DW_16BIT;
    cm_config_codec(PLAY_CODEC_ID, CODEC_OUTPUT, &sound_info);

    downlink_bytes = 0;
    downlink_nonzero_samples = 0;
    downlink_generation++;
    downlink_fault = AI_DOWNLINK_FAULT_NONE;
    downlink_fault_detail = 0;
    downlink_fault_event_queued = 0;
    memset(&downlink_pcm_trace, 0, sizeof(downlink_pcm_trace));
    downlink_pcm_trace.nonzero_hash = 0x811c9dc5U;
    downlink_codec_started = 1;
    /* Arm the V3 AEC before the DAC can emit the first queued sample. */
    ciss_set(CI_SS_PLAY_STATE, CI_SS_PLAY_STATE_PLAYING);
    /* Keep the DMA feed silent throughout PA startup. Apply the unchanged
     * runtime gain before opening HPOUT and accepting ESP audio. */
    cm_set_codec_mute(PLAY_CODEC_ID, CODEC_OUTPUT, 3, ENABLE);
    cm_start_codec(PLAY_CODEC_ID, CODEC_OUTPUT);
    /* ESP may open playback before reply audio exists. Hold HPOUT at its
     * -39 dB step so the PA held on digital silence adds no audible floor;
     * the existing HPOUT -> PA order and settling time are unchanged. */
    audio_play_output_gate_close();
    downlink_gate_state = AI_OUTPUT_GATE_CLOSED;
    downlink_gate_closed_tick = xTaskGetTickCount();
    downlink_gate_silent_frames = 0;
    audio_play_hw_pa_da_ctl(ENABLE, true);
    if(cm_discard_codec_input(PLAY_PRE_AUDIO_CODEC_ID, &downlink_rx_overruns))
    {
        freeze_downlink_fault(AI_DOWNLINK_FAULT_RX, -1);
        xSemaphoreGive(downlink_mutex);
        stop_downlink();
        mprintf("[DOWNLINK] start failed reason=rx_discard\r\n");
        return 0;
    }
    cm_set_codec_mute(PLAY_CODEC_ID, CODEC_OUTPUT, 3, DISABLE);
    downlink_enabled = 1;
    xSemaphoreGive(downlink_mutex);
    send_state(AI_UART_STATE_DOWNLINK_PLAYING);
    mprintf(
        "[DOWNLINK] started owner=ai_uart wire=16000/16/stereo-duplicate dac=16000/16/mono queue=owned_retry aec=armed pa=on\r\n");
    mprintf("[OUTPUT_GATE] closed generation=%lu hpout=floor target_pct=%ld ramp_frames=%u\r\n",
        (unsigned long)downlink_generation, (long)audio_play_output_target_percent(),
        (unsigned int)AI_OUTPUT_GATE_RAMP_FRAMES);
    return 1;
}

static void mark_peer_rx(void)
{
    uint8_t was_ready = (link_state == AI_LINK_READY);
    link_state = AI_LINK_READY;
    last_peer_tick = xTaskGetTickCount();
    if(!was_ready)
    {
        audio_pre_rslt_start();
        if(i2s_rx_ready)
        {
            send_firmware_info();
        }
        mprintf("[AI_UART] peer ready, continuous uplink enabled\r\n");
    }
}

static uint8_t persist_ota_mcu_status(uint8_t status)
{
    uint8_t persisted = 0;
    uint16_t persisted_len = 0;

    if(CINV_OPER_SUCCESS != write_ota_mcu_status(status))
    {
        mprintf("[OTA] boot flag write failed expected=%u\r\n", status);
        return 0;
    }
    if(CINV_OPER_SUCCESS != cinv_item_read(
        NVDATA_ID_OTA_MCU_STATUS,
        sizeof(persisted),
        &persisted,
        &persisted_len))
    {
        mprintf("[OTA] boot flag readback failed expected=%u\r\n", status);
        return 0;
    }
    if((sizeof(persisted) != persisted_len) || (persisted != status))
    {
        mprintf(
            "[OTA] boot flag mismatch expected=%u actual=%u len=%u\r\n",
            status, persisted, persisted_len);
        return 0;
    }
    mprintf("[OTA] boot flag persisted value=%u\r\n", persisted);
    return 1;
}

static void progress_peer_loss(void)
{
    if(link_state != AI_LINK_STOPPING)
    {
        return;
    }
    stop_downlink();
    int stopped = i2s_rx_ready ? audio_pre_rslt_stop() : 1;
    if(stopped <= 0)
    {
        if(stopped < 0)
        {
            mprintf("[AI_UART] peer cleanup failed reason=uplink_ownership\r\n");
        }
        return;
    }
    link_state = AI_LINK_LOST;
    mprintf("[AI_UART] peer cleanup complete state=lost heartbeat=running\r\n");
}

void ai_uart_i2s_handle_timeout(void)
{
    TickType_t now = xTaskGetTickCount();
    /* An already queued timeout may belong to an older UART silence window. */
    if((link_state == AI_LINK_READY) &&
       ((now - last_peer_tick) >= pdMS_TO_TICKS(AI_UART_PEER_TIMEOUT_MS)))
    {
        link_state = AI_LINK_STOPPING;
        firmware_info_sent = 0;
        current_state = AI_UART_STATE_WAKEUP_WAIT;
        set_conversation_state(CI_CONVERSATION_STATE_INACTIVE);
        mprintf("[AI_UART] peer timeout state=stopping silence_ms=%u owner=system\r\n",
            (unsigned int)((now - last_peer_tick) * portTICK_PERIOD_MS));
    }
    progress_peer_loss();
    timeout_event_queued = 0;
}

void ai_uart_i2s_handle_command(const ai_uart_i2s_command_t *cmd)
{
    /* Consume a frozen stream even if its event was queued behind this command.
     * The system owner also catches faults inside its synchronous FINISH loop. */
    ai_uart_i2s_handle_downlink_fault(downlink_generation);
    progress_peer_loss();
    if(link_state == AI_LINK_STOPPING)
    {
        /* Fresh UART frames cannot resume PCM while its old buffers are owned
         * by cleanup. Heartbeat responses continue; commands retry via ACK. */
        if(cmd->type == AI_UART_MSG_PING)
        {
            send_frame(AI_UART_MSG_PONG, cmd->payload, cmd->len);
        }
        else if(cmd->type != AI_UART_MSG_PONG && cmd->type != AI_UART_MSG_ACK)
        {
            send_ack(cmd->seq, AI_UART_ACK_FAILED);
        }
        return;
    }
    mark_peer_rx();
    switch(cmd->type)
    {
    case AI_UART_MSG_PING:
        send_frame(AI_UART_MSG_PONG, cmd->payload, cmd->len);
        break;
    case AI_UART_MSG_PONG:
        break;
    case AI_UART_MSG_ACK:
        /* ESP acknowledges only RUNTIME_STARTED; never ACK an ACK. */
        if(runtime_started_pending && cmd->len >= 2 && AI_UART_ACK_OK == cmd->payload[1])
        {
            runtime_started_pending = 0;
            mprintf("[AI_UART] runtime started acknowledged by esp\r\n");
        }
        break;
    case AI_UART_MSG_START_DOWNLINK:
        send_ack(cmd->seq, start_downlink() ? AI_UART_ACK_OK : AI_UART_ACK_FAILED);
        break;
    case AI_UART_MSG_STOP_DOWNLINK:
        stop_downlink();
        send_ack(cmd->seq, AI_UART_ACK_OK);
        send_state(AI_UART_STATE_LISTENING);
        break;
    case AI_UART_MSG_FINISH_DOWNLINK:
    {
        uint32_t expected_nonzero_samples;
        uint8_t finished;
        if(4U != cmd->len)
        {
            send_ack(cmd->seq, AI_UART_ACK_FAILED);
            mprintf("[DOWNLINK] finish rejected reason=invalid_length len=%u\r\n",
                (unsigned int)cmd->len);
            break;
        }
        expected_nonzero_samples =
            (uint32_t)cmd->payload[0] |
            ((uint32_t)cmd->payload[1] << 8) |
            ((uint32_t)cmd->payload[2] << 16) |
            ((uint32_t)cmd->payload[3] << 24);
        finished = finish_downlink(expected_nonzero_samples);
        send_ack(cmd->seq, finished ? AI_UART_ACK_OK : AI_UART_ACK_FAILED);
        send_state(AI_UART_STATE_LISTENING);
        break;
    }
    case AI_UART_MSG_SET_VOLUME:
    {
        uint16_t requested_percent;
        if(2U != cmd->len)
        {
            send_ack(cmd->seq, AI_UART_ACK_FAILED);
            mprintf("[AUDIO] runtime volume rejected reason=invalid_length len=%u\r\n",
                (unsigned int)cmd->len);
            break;
        }
        requested_percent = (uint16_t)cmd->payload[0] | ((uint16_t)cmd->payload[1] << 8);
        if((requested_percent < 1U) || (requested_percent > 100U))
        {
            send_ack(cmd->seq, AI_UART_ACK_FAILED);
            mprintf("[AUDIO] runtime volume rejected percent=%u range=1..100\r\n",
                (unsigned int)requested_percent);
            break;
        }
        vol_set_from_esp_percent(requested_percent);
        send_ack(cmd->seq, AI_UART_ACK_OK);
        mprintf("[AUDIO] runtime volume applied requestedPercent=%u otherPromptRatioPercent=%u otherPromptPcmGainPermille=%u wakeDingRatioPercent=%u wakeDingPcmGainPermille=%u persisted=false\r\n",
            (unsigned int)requested_percent,
            (unsigned int)SAP_DEFAULT_PROMPT_GAIN_RATIO_PERCENT,
            ((unsigned int)requested_percent * SAP_DEFAULT_PROMPT_GAIN_RATIO_PERCENT) / 25U,
            (unsigned int)WAKEUP_DING_GAIN_RATIO_PERCENT,
            ((unsigned int)requested_percent * WAKEUP_DING_GAIN_RATIO_PERCENT) / 25U);
        break;
    }
    case CI_CONVERSATION_COMMAND_SET_STATE:
        if((1U != cmd->len) || (cmd->payload[0] > CI_CONVERSATION_STATE_WAITING))
        {
            send_ack(cmd->seq, AI_UART_ACK_FAILED);
            break;
        }
        set_conversation_state(cmd->payload[0]);
        send_ack(cmd->seq, AI_UART_ACK_OK);
        break;
    case AI_UART_MSG_ENTER_WAKEUP_WAIT:
    {
        extern void change_asr_wakeup_word(void);
        set_conversation_state(CI_CONVERSATION_STATE_INACTIVE);
        stop_downlink();
        send_ack(cmd->seq, AI_UART_ACK_OK);
        set_state_exit_wakeup();
        send_state(AI_UART_STATE_WAKEUP_WAIT);
        /* Waiting for wake must also run the dedicated wake model (group 1),
         * as the SDK's own exit-wakeup path does. set_state_exit_wakeup()
         * only clears the wake state, which left the command model (group 0)
         * active after every ESP-ended conversation. This runs in the system
         * task, so the switch completes before any later ASR result is
         * handled; it is a no-op when group 1 is already active. */
        change_asr_wakeup_word();
        break;
    }
    case AI_UART_MSG_ENTER_OTA_MODE:
        stop_downlink();
        if(!persist_ota_mcu_status(5))
        {
            send_ack(cmd->seq, AI_UART_ACK_FAILED);
            mprintf("[OTA] enter rejected reason=boot-flag-not-persisted\r\n");
            break;
        }
        send_ack(cmd->seq, AI_UART_ACK_OK);
        UartPollingSenddone((UART_TypeDef *)AI_UART_CONTROL_UART);
        ci_reset_note_record(CI_RESTART_REASON_OTA, 0);
        mprintf("[OTA] enter accepted; software reset into FW_V4 updater\r\n");
        dpmu_software_reset_system_config();
        break;
    default:
        send_ack(cmd->seq, AI_UART_ACK_UNSUPPORTED);
        break;
    }
}

static void post_command_from_isr(uint8_t type, uint8_t seq, const uint8_t *payload, uint16_t len)
{
    sys_msg_t msg;
    BaseType_t higher_priority_task_woken = pdFALSE;
    if(len > AI_UART_COMMAND_PAYLOAD_MAX)
    {
        dropped_commands++;
        return;
    }
    memset(&msg, 0, sizeof(msg));
    msg.msg_type = SYS_MSG_TYPE_AI_UART;
    msg.msg_data.ai_uart_data.type = type;
    msg.msg_data.ai_uart_data.seq = seq;
    msg.msg_data.ai_uart_data.len = len;
    if(len)
    {
        memcpy(msg.msg_data.ai_uart_data.payload, payload, len);
    }
    if(pdPASS != send_msg_to_sys_task(&msg, &higher_priority_task_woken))
    {
        dropped_commands++;
    }
    portYIELD_FROM_ISR(higher_priority_task_woken);
}

static void handle_rx_frame(uint8_t type, uint8_t seq, const uint8_t *payload, uint16_t len)
{
    static const uint8_t heartbeat[3] = {0x06, 0x13, 0x01};
    if((type == AI_UART_MSG_PING || type == AI_UART_MSG_PONG) &&
       len == sizeof(heartbeat) && 0 == memcmp(payload, heartbeat, sizeof(heartbeat)))
    {
        post_command_from_isr(type, seq, payload, len);
        return;
    }
    post_command_from_isr(type, seq, payload, len);
}

static void rx_byte(uint8_t byte)
{
    enum { RX_SOF0, RX_SOF1, RX_VER, RX_TYPE, RX_SEQ, RX_LEN_L, RX_LEN_H, RX_PAYLOAD, RX_CRC };
    static uint8_t state = RX_SOF0;
    static uint8_t type;
    static uint8_t seq;
    static uint16_t len;
    static uint16_t pos;
    static uint8_t payload[AI_UART_RX_MAX_PAYLOAD];
    static uint8_t crc_data[AI_UART_RX_MAX_PAYLOAD + 5];
    switch(state)
    {
    case RX_SOF0: state = byte == AI_UART_SOF0 ? RX_SOF1 : RX_SOF0; break;
    case RX_SOF1: state = byte == AI_UART_SOF1 ? RX_VER : RX_SOF0; break;
    case RX_VER:
        if(byte != AI_UART_PROTOCOL_VERSION) { state = RX_SOF0; break; }
        crc_data[0] = byte; state = RX_TYPE; break;
    case RX_TYPE: type = byte; crc_data[1] = byte; state = RX_SEQ; break;
    case RX_SEQ: seq = byte; crc_data[2] = byte; state = RX_LEN_L; break;
    case RX_LEN_L: len = byte; crc_data[3] = byte; state = RX_LEN_H; break;
    case RX_LEN_H:
        len |= (uint16_t)byte << 8; crc_data[4] = byte; pos = 0;
        state = len > AI_UART_RX_MAX_PAYLOAD ? RX_SOF0 : (len ? RX_PAYLOAD : RX_CRC);
        break;
    case RX_PAYLOAD:
        payload[pos] = byte; crc_data[5 + pos] = byte;
        if(++pos >= len) { state = RX_CRC; }
        break;
    case RX_CRC:
        if(byte == crc8(crc_data, (uint16_t)(5 + len))) { handle_rx_frame(type, seq, payload, len); }
        state = RX_SOF0; break;
    default: state = RX_SOF0; break;
    }
}

static void uart_irq_handler(void)
{
    UART_TypeDef *uart = (UART_TypeDef *)AI_UART_CONTROL_UART;
    if(uart->UARTMIS & (1UL << UART_RXInt))
    {
        rx_byte(UART_RXDATA(uart));
        UART_IntClear(uart, UART_RXInt);
    }
    UART_IntClear(uart, UART_AllInt);
}

int ai_uart_i2s_peer_ready(void)
{
    return (link_state == AI_LINK_READY) ? 1 : 0;
}

void ai_uart_i2s_on_audio_ready(void)
{
    i2s_rx_ready = 1;
    if(link_state == AI_LINK_READY)
    {
        send_firmware_info();
    }
}

static void report_aec_runtime(void)
{
#if USE_AEC_MODULE
    static uint8_t last_work_state = 0xff;
    static uint16_t inactive_playing_polls;
    uint8_t work_state = ciss_get(CI_SS_AEC_WORK_STATE) ? 1U : 0U;
    status_t play_state = ciss_get(CI_SS_PLAY_STATE);

    if(work_state != last_work_state)
    {
        last_work_state = work_state;
        mprintf(
            "[AEC] work_state=%u play_state=%u downlink=%u\r\n",
            (unsigned int)work_state,
            (unsigned int)play_state,
            downlink_codec_started ? 1U : 0U);
    }

    if(downlink_codec_started &&
       CI_SS_PLAY_STATE_PLAYING == play_state &&
       !work_state)
    {
        if(inactive_playing_polls < AI_AEC_START_WARN_POLLS)
        {
            inactive_playing_polls++;
            if(inactive_playing_polls == AI_AEC_START_WARN_POLLS)
            {
                mprintf(
                    "[AEC] not_working while_playing duration_ms=%u check=ref_path_or_threshold\r\n",
                    (unsigned int)AI_AEC_START_WARN_MS);
            }
        }
    }
    else
    {
        inactive_playing_polls = 0;
    }
#endif
}

/* Stored task names, truncated to configMAX_TASK_NAME_LEN - 1 (15) chars;
 * xTaskGetHandle matches only the stored form. */
#define AI_SYSTEM_TASK_NAME "UserTaskManageP"
#define AI_PLAYER_TASK_NAME "simple-audio-pl"
static void fault_capture_task_stall(const char *task_name, uint8_t reason, uint32_t stalled_ms);

static void self_heal_reset(const char *reason, const char *task_name, uint8_t note_reason,
    uint32_t stalled_ms, uint32_t detail)
{
    /* The next runtime announces itself with RUNTIME_STARTED, so ESP
     * resynchronizes without depending on a silence window. */
    mprintf("[SELF_HEAL] reset reason=%s stalledMs=%lu detail=%lu sap=%d owner=%d\r\n",
        reason, (unsigned long)stalled_ms, (unsigned long)detail,
        (int)sap_get_state(), (int)audio_output_current_owner());
    fault_capture_task_stall(task_name, note_reason, stalled_ms);
    ci_reset_note_record(note_reason, stalled_ms);
    dpmu_software_reset_system_config();
}

static void runtime_started_poll(TickType_t now)
{
    static TickType_t last_sent;
    static uint8_t attempts;
    if(!runtime_started_pending || link_state != AI_LINK_READY)
    {
        return;
    }
    if(attempts && (now - last_sent) < pdMS_TO_TICKS(AI_RUNTIME_STARTED_RETRY_MS))
    {
        return;
    }
    if(attempts >= AI_RUNTIME_STARTED_MAX_ATTEMPTS)
    {
        runtime_started_pending = 0;
        mprintf("[AI_UART] runtime started unacknowledged attempts=%u\r\n", (unsigned int)attempts);
        return;
    }
    attempts++;
    last_sent = now;
    send_frame(AI_UART_MSG_RUNTIME_STARTED, runtime_started_payload, sizeof(runtime_started_payload));
}

/* Fallback supervisor on the heartbeat task (it shares no lock with the
 * system or player task). It should never fire: every wait on those tasks'
 * playback paths is bounded. A reset is the last resort for an unknown wedge
 * that would otherwise keep PING alive while conversations silently fail. */
static void self_heal_poll(TickType_t now)
{
    static uint8_t primed;
    static uint32_t sys_received;
    static TickType_t sys_progress_tick;
    static uint32_t sap_loops;
    static TickType_t sap_progress_tick;
    uint32_t received;
    uint32_t pending;
    uint32_t loops = sap_progress_count();

    sys_msg_progress(&received, &pending);
    if(!primed || received != sys_received || 0U == pending)
    {
        sys_received = received;
        sys_progress_tick = now;
    }
    if(!primed || loops != sap_loops || SAP_STATE_IDLE == sap_get_state())
    {
        sap_loops = loops;
        sap_progress_tick = now;
    }
    primed = 1;
    if((now - sys_progress_tick) >= pdMS_TO_TICKS(AI_SELF_HEAL_SYS_STALL_MS))
    {
        self_heal_reset("system_task_stalled", AI_SYSTEM_TASK_NAME, CI_RESTART_REASON_SYSTEM_STALL,
            (uint32_t)((now - sys_progress_tick) * portTICK_PERIOD_MS), pending);
    }
    if((now - sap_progress_tick) >= pdMS_TO_TICKS(AI_SELF_HEAL_PLAYER_STALL_MS))
    {
        self_heal_reset("local_player_stalled", AI_PLAYER_TASK_NAME, CI_RESTART_REASON_PLAYER_STALL,
            (uint32_t)((now - sap_progress_tick) * portTICK_PERIOD_MS), loops);
    }
}

/* IWDG pre-reset capture. The watchdog raises its interrupt at the first
 * timeout and resets the chip at the second unless the interrupt is cleared,
 * and clearing it is feeding, so this handler never clears it: the reset still
 * follows one timeout later. Level 7 is above the FreeRTOS critical-section
 * threshold (6), so it runs while a task spins inside a critical section or an
 * interrupt storm starves every task. A CPU trap runs with global interrupts
 * off and escapes it, so ci_trap_hook below reports traps itself; a silent
 * reset with neither capture means a stalled bus. It also sends
 * FAULT_CAPTURED kind=watchdog to ESP. No FreeRTOS API that masks interrupts
 * is used here. */
#if CONFIG_CI_LOG_UART
static void hang_put_str(const char *text)
{
    while(*text)
    {
        UartPollingSenddata((UART_TypeDef *)CONFIG_CI_LOG_UART, *text++);
    }
}

static void hang_put_hex(const char *label, uint32_t value)
{
    static const char digits[] = "0123456789abcdef";
    hang_put_str(label);
    hang_put_str("0x");
    for(int shift = 28; shift >= 0; shift -= 4)
    {
        UartPollingSenddata((UART_TypeDef *)CONFIG_CI_LOG_UART, digits[(value >> shift) & 0xfU]);
    }
}
#endif

/* FAULT_CAPTURED (0x1D) to ESP from exception context: no lock, no FreeRTOS
 * API, polled UART1. A task may have been mid send_frame, so the frame goes
 * out three times with one seq; ESP's parser resyncs on a later copy. */
#define AI_FAULT_FRAME_COPIES 3U
/* Payload words after kind; see CI_FAULT_CAPTURED_MESSAGE. */
enum
{
    FAULT_W_PC = 0, FAULT_W_RA, FAULT_W_SP, FAULT_W_MCAUSE, FAULT_W_MTVAL,
    FAULT_W_MDCAUSE, FAULT_W_A0, FAULT_W_A1, FAULT_W_A2, FAULT_W_S0,
    FAULT_W_CALLER0, FAULT_W_COUNT = FAULT_W_CALLER0 + 4
};
/* Register frame pushed by trap_entry and by the context switch
 * (eclic_msip_handler/vPortYield; a switched-out task's pxTopOfStack points
 * at one): 0x110 bytes, words ra=1, sp(frame)=2, interrupted sp-4=3 (trap
 * only), s0=8, a0..a2=10..12, mepc=33, mcause=35. */
#define AI_REG_FRAME_BYTES 0x110U
#define AI_REG_RA 1
#define AI_REG_PRE_SP 3
#define AI_REG_S0 8
#define AI_REG_A0 10
#define AI_REG_MEPC 33
#define AI_REG_MCAUSE 35
_Static_assert(CI_FAULT_CAPTURED_PAYLOAD_LEN == 1 + 4 * FAULT_W_COUNT, "fault payload layout");

static void fault_put_u32(uint8_t *dst, uint32_t value)
{
    for(uint8_t i = 0; i < 4; i++)
    {
        dst[i] = (uint8_t)(value >> (8 * i));
    }
}

static void fault_send_captured(uint8_t kind, const uint32_t words[FAULT_W_COUNT])
{
    uint8_t frame[7 + CI_FAULT_CAPTURED_PAYLOAD_LEN + 1];
    frame[0] = AI_UART_SOF0;
    frame[1] = AI_UART_SOF1;
    frame[2] = AI_UART_PROTOCOL_VERSION;
    frame[3] = CI_FAULT_CAPTURED_MESSAGE;
    frame[4] = tx_seq++;
    frame[5] = CI_FAULT_CAPTURED_PAYLOAD_LEN;
    frame[6] = 0;
    frame[7] = kind;
    for(uint8_t i = 0; i < FAULT_W_COUNT; i++)
    {
        fault_put_u32(&frame[8 + 4 * i], words[i]);
    }
    frame[sizeof(frame) - 1] = crc8(&frame[2], (uint16_t)(sizeof(frame) - 3));
    for(uint8_t copy = 0; copy < AI_FAULT_FRAME_COPIES; copy++)
    {
        for(uint16_t i = 0; i < sizeof(frame); i++)
        {
            UartPollingSenddata((UART_TypeDef *)AI_UART_CONTROL_UART, frame[i]);
        }
    }
    UartPollingSenddone((UART_TypeDef *)AI_UART_CONTROL_UART);
}

/* Code ranges as the SDK stack tracer (ci130x_handlers.c get_caller). */
extern char _data;
extern char heap_end;
static bool fault_is_code(uint32_t addr)
{
    return 0 == (addr & 1U) &&
        ((addr > 0x1f000000U && addr < 0x1f020000U) ||
         (addr > 0x1ff51000U && addr < (uint32_t)(uintptr_t)&_data));
}

/* A return address follows jal/jalr or c.jal/c.jalr. Halfword reads only:
 * a misaligned word load would trap again inside the trap hook. */
static bool fault_is_return_address(uint32_t ret)
{
    if(!fault_is_code(ret) || !fault_is_code(ret - 4U))
    {
        return false;
    }
    uint16_t low = *(volatile const uint16_t *)(uintptr_t)(ret - 4U);
    uint16_t compressed = *(volatile const uint16_t *)(uintptr_t)(ret - 2U);
    if(0x3U == (low & 0x3U) && (0x6fU == (low & 0x7fU) || 0x67U == (low & 0x7fU)))
    {
        return true;
    }
    return 0x2001U == (compressed & 0xe003U) ||
        (0x9002U == (compressed & 0xf07fU) && 0 != ((compressed >> 7) & 0x1fU));
}

/* Word-aligned and inside [_data, heap_end): task stacks, the main stack
 * and the heap. A corrupt pointer is reported, never dereferenced. */
static bool fault_is_ram(uint32_t addr, uint32_t bytes)
{
    uint32_t low = (uint32_t)(uintptr_t)&_data;
    uint32_t high = (uint32_t)(uintptr_t)&heap_end;
    return 0 == (addr & 3U) && addr >= low && addr < high && bytes <= high - addr;
}

/* First four return addresses at or above sp, other than ra. */
#define AI_FAULT_STACK_SCAN_BYTES 1024U
static void fault_scan_callers(uint32_t sp, uint32_t ra, uint32_t callers[4])
{
    uint8_t found = 0;
    for(uint8_t i = 0; i < 4; i++)
    {
        callers[i] = 0;
    }
    if(!fault_is_ram(sp, 4))
    {
        return;
    }
    uint32_t high = (uint32_t)(uintptr_t)&heap_end;
    uint32_t end = (high - sp > AI_FAULT_STACK_SCAN_BYTES) ? sp + AI_FAULT_STACK_SCAN_BYTES : high;
    for(uint32_t at = sp; at < end && found < 4; at += 4U)
    {
        uint32_t value = *(volatile const uint32_t *)(uintptr_t)at;
        if(value != ra && fault_is_return_address(value))
        {
            callers[found++] = value;
        }
    }
}

/* Fills pc, ra, a0..a2, s0 and the callers from a register frame whose
 * interrupted stack pointer is sp. */
static void fault_words_from_frame(const uint32_t *regs, uint32_t sp, uint32_t words[FAULT_W_COUNT])
{
    words[FAULT_W_PC] = regs[AI_REG_MEPC];
    words[FAULT_W_RA] = regs[AI_REG_RA];
    words[FAULT_W_SP] = sp;
    words[FAULT_W_A0] = regs[AI_REG_A0];
    words[FAULT_W_A1] = regs[AI_REG_A0 + 1];
    words[FAULT_W_A2] = regs[AI_REG_A0 + 2];
    words[FAULT_W_S0] = regs[AI_REG_S0];
    fault_scan_callers(sp, regs[AI_REG_RA], &words[FAULT_W_CALLER0]);
}

#if CONFIG_CI_LOG_UART
static void fault_log_words(const char *head, const char *task, const uint32_t words[FAULT_W_COUNT])
{
    static const char *const names[FAULT_W_COUNT] = {
        " pc=", " ra=", " sp=", " mcause=", " mtval=", " mdcause=", " a0=", " a1=",
        " a2=", " s0=", " caller0=", " caller1=", " caller2=", " caller3=",
    };
    hang_put_str(head);
    hang_put_str(" task=");
    hang_put_str(task ? task : "none");
    for(uint8_t i = 0; i < FAULT_W_COUNT; i++)
    {
        hang_put_hex(names[i], words[i]);
    }
    hang_put_str("\r\n");
    UartPollingSenddone((UART_TypeDef *)CONFIG_CI_LOG_UART);
}
#endif

/* Every CPU trap and NMI (system/ci130x_handlers.c). The SDK handler after it
 * prints nothing in release builds and spins with interrupts off until the
 * watchdog; instead report to ESP, log, record the note and reset at once.
 * trap_entry switches a task's trap onto the main stack, so the task's own
 * stack is the saved pre-trap sp (word 3, +4 for the t0 it pushed first).
 * A trap inside this hook skips straight to the reset. */
static volatile uint8_t fault_trap_entered;
void ci_trap_hook(const uint32_t *regs)
{
    if(!fault_trap_entered)
    {
        fault_trap_entered = 1;
        uint32_t words[FAULT_W_COUNT] = {0};
        fault_words_from_frame(regs, regs[AI_REG_PRE_SP] + 4U, words);
        words[FAULT_W_MCAUSE] = regs[AI_REG_MCAUSE];
        words[FAULT_W_MTVAL] = (uint32_t)read_csr(0x343);
        words[FAULT_W_MDCAUSE] = (uint32_t)read_csr(0x7c9);
        fault_send_captured(CI_FAULT_KIND_TRAP, words);
        ci_reset_note_store(CI_RESTART_REASON_TRAP, words[FAULT_W_PC],
            (uint32_t)(xTaskGetTickCount() / pdMS_TO_TICKS(1000)));
#if CONFIG_CI_LOG_UART
        fault_log_words("\r\n[FAULT] trap", pcTaskGetName(NULL), words);
#endif
    }
    dpmu_software_reset_system_config();
    for(;;)
    {
    }
}

/* Self-heal stall: where the stalled task is parked. Runs on the heartbeat
 * task, so that task is switched out and its pxTopOfStack (first TCB word)
 * points at its saved register frame. Polled UART1 without send_mutex: the
 * stalled task may be the one holding it. */
static void fault_capture_task_stall(const char *task_name, uint8_t reason, uint32_t stalled_ms)
{
    uint32_t words[FAULT_W_COUNT] = {0};
    TaskHandle_t task = xTaskGetHandle(task_name);
    uint32_t frame = task ? *(volatile const uint32_t *)task : 0U;
    words[FAULT_W_MCAUSE] = reason;
    words[FAULT_W_MTVAL] = stalled_ms;
    if(fault_is_ram(frame, AI_REG_FRAME_BYTES))
    {
        fault_words_from_frame((const uint32_t *)(uintptr_t)frame, frame + AI_REG_FRAME_BYTES, words);
    }
    else
    {
        words[FAULT_W_SP] = frame;
    }
    fault_send_captured(CI_FAULT_KIND_TASK_STALL, words);
#if CONFIG_CI_LOG_UART
    fault_log_words("\r\n[FAULT] stall", task_name, words);
#endif
}

/* configCHECK_FOR_STACK_OVERFLOW: called from vTaskSwitchContext (interrupt
 * or critical-section context) when the task being switched out touched its
 * stack limit. Its stack has already overrun the neighbouring heap block, so
 * report the task by name and reset before the corruption is used. */
void vApplicationStackOverflowHook(TaskHandle_t task, char *name)
{
    uint32_t words[FAULT_W_COUNT] = {0};
    uint32_t frame = task ? *(volatile const uint32_t *)task : 0U;
    char padded[16] = {0};
    for(uint8_t i = 0; i < sizeof(padded) && name && name[i]; i++)
    {
        padded[i] = name[i];
    }
    if(fault_is_ram(frame, AI_REG_FRAME_BYTES))
    {
        fault_words_from_frame((const uint32_t *)(uintptr_t)frame, frame + AI_REG_FRAME_BYTES, words);
    }
    words[FAULT_W_SP] = frame;
    memcpy(&words[FAULT_W_A0], padded, sizeof(padded));
    fault_send_captured(CI_FAULT_KIND_STACK_OVERFLOW, words);
    ci_reset_note_store(CI_RESTART_REASON_STACK_OVERFLOW, words[FAULT_W_A0],
        (uint32_t)(xTaskGetTickCount() / pdMS_TO_TICKS(1000)));
#if CONFIG_CI_LOG_UART
    fault_log_words("\r\n[FAULT] stack_overflow", padded, words);
#endif
    dpmu_software_reset_system_config();
    for(;;)
    {
    }
}

/* Least stack headroom per task, logged once a minute so a task near its
 * limit shows up before it overflows. */
#define AI_STACK_REPORT_MS 60000U
#define AI_STACK_REPORT_TASKS 24U
#define AI_STACK_REPORT_LOWEST 4U
static void stack_headroom_poll(TickType_t now)
{
    static TickType_t last;
    static TaskStatus_t tasks[AI_STACK_REPORT_TASKS];
    if(last && (now - last) < pdMS_TO_TICKS(AI_STACK_REPORT_MS))
    {
        return;
    }
    last = now ? now : 1;
    UBaseType_t count = uxTaskGetSystemState(tasks, AI_STACK_REPORT_TASKS, NULL);
    if(0 == count)
    {
        mprintf("[STACK] unavailable tasks>%u\r\n", (unsigned int)AI_STACK_REPORT_TASKS);
        return;
    }
    for(UBaseType_t i = 0; i < count; i++)
    {
        for(UBaseType_t j = i + 1; j < count; j++)
        {
            if(tasks[j].usStackHighWaterMark < tasks[i].usStackHighWaterMark)
            {
                TaskStatus_t swap = tasks[i];
                tasks[i] = tasks[j];
                tasks[j] = swap;
            }
        }
    }
    mprintf("[STACK] tasks=%u lowestFreeWords", (unsigned int)count);
    for(UBaseType_t i = 0; i < count && i < AI_STACK_REPORT_LOWEST; i++)
    {
        mprintf(" %s=%u", tasks[i].pcTaskName, (unsigned int)tasks[i].usStackHighWaterMark);
    }
    mprintf("\r\n");
}

static volatile uint8_t hang_captured;
static volatile TickType_t hang_capture_tick;

void IWDG_IRQHandler(void)
{
    /* The line stays asserted until fed or reset; mask it so it fires once. */
    eclic_irq_disable(IWDG_IRQn);
    if(hang_captured)
    {
        return;
    }
    uint32_t pc = (uint32_t)read_csr(mepc);
    uint32_t cause = (uint32_t)read_csr(mcause);
    TickType_t now = xTaskGetTickCount();
    hang_capture_tick = now;
    hang_captured = 1;
    ci_reset_note_store(CI_RESTART_REASON_WATCHDOG, pc,
        (uint32_t)(now / pdMS_TO_TICKS(1000)));
    uint32_t words[FAULT_W_COUNT] = {0};
    words[FAULT_W_PC] = pc;
    words[FAULT_W_MCAUSE] = cause;
    fault_send_captured(CI_FAULT_KIND_WATCHDOG, words);
#if CONFIG_CI_LOG_UART
    const char *task = pcTaskGetName(NULL);
    hang_put_str("\r\n[HANG] iwdg");
    hang_put_hex(" pc=", pc);
    hang_put_hex(" mcause=", cause);
    hang_put_hex(" tick=", (uint32_t)now);
    hang_put_str(" task=");
    hang_put_str(task ? task : "none");
    hang_put_hex(" sap=", (uint32_t)sap_get_state());
    hang_put_hex(" sapLoops=", sap_progress_count());
    hang_put_hex(" outOwner=", (uint32_t)audio_output_current_owner());
    hang_put_hex(" link=", (uint32_t)link_state);
    hang_put_hex(" state=", (uint32_t)current_state);
    hang_put_hex(" downlink=", (uint32_t)downlink_enabled);
    hang_put_str("\r\n");
#endif
}

/* A stall shorter than the second timeout lets the feeder recover: no reset
 * follows. Re-arm, and drop the watchdog note so a later unrelated reset is
 * not blamed on this PC. Runs on the heartbeat task, so only after recovery. */
#define AI_HANG_RECOVERED_MS 6000
static void hang_capture_poll(TickType_t now)
{
    if(hang_captured && (now - hang_capture_tick) >= pdMS_TO_TICKS(AI_HANG_RECOVERED_MS))
    {
        mprintf("[HANG] recovered without reset stalledSinceTick=%lu\r\n",
            (unsigned long)hang_capture_tick);
        ci_reset_note_write(CI_RESTART_REASON_UNKNOWN, 0,
            (uint32_t)(now / pdMS_TO_TICKS(1000)));
        hang_captured = 0;
        eclic_irq_enable(IWDG_IRQn);
    }
}

static void hang_capture_init(void)
{
    eclic_irq_set_priority(IWDG_IRQn, 7, 0);
    eclic_irq_enable(IWDG_IRQn);
}

static void heartbeat_task(void *arg)
{
    TickType_t last_ping = 0;
    static const uint8_t heartbeat[3] = {0x06, 0x13, 0x01};
    (void)arg;
    for(;;)
    {
        TickType_t now = xTaskGetTickCount();
        self_heal_poll(now);
        runtime_started_poll(now);
        hang_capture_poll(now);
        if(!hang_captured)
        {
            ci_reset_note_refresh_uptime(now);
        }
        if((now - last_ping) >= pdMS_TO_TICKS(AI_UART_HEARTBEAT_MS))
        {
            last_ping = now;
            send_frame(AI_UART_MSG_PING, heartbeat, sizeof(heartbeat));
        }
        if(!timeout_event_queued &&
           ((link_state == AI_LINK_STOPPING) ||
            ((link_state == AI_LINK_READY) &&
             ((now - last_peer_tick) >= pdMS_TO_TICKS(AI_UART_PEER_TIMEOUT_MS)))))
        {
            sys_msg_t event;
            memset(&event, 0, sizeof(event));
            event.msg_type = SYS_MSG_TYPE_AI_UART_TIMEOUT;
            /* Publish ownership before enqueue: the higher-priority system
             * owner can consume the event before send_msg_to_sys_task returns. */
            timeout_event_queued = 1;
            if(pdPASS != send_msg_to_sys_task(&event, NULL))
            {
                timeout_event_queued = 0;
            }
        }
        if((link_state == AI_LINK_READY) && i2s_rx_ready && firmware_info_sent &&
           (now - last_firmware_info_tick) >=
               pdMS_TO_TICKS(AI_UART_FIRMWARE_INFO_INTERVAL_MS))
        {
            send_firmware_info();
        }
        if(dropped_commands)
        {
            uint32_t dropped = dropped_commands;
            dropped_commands = 0;
            mprintf("[AI_UART] command queue overflow dropped=%u\r\n", (unsigned int)dropped);
        }
        audio_pre_rslt_request_start();
        report_aec_runtime();
        stack_headroom_poll(now);
#if USE_AUDIO_UPLOAD_BY_IIS
        audio_pre_rslt_report_diagnostics();
#endif
        vTaskDelay(pdMS_TO_TICKS(AI_UART_TASK_POLL_MS));
    }
}

void ai_uart_i2s_protocol_init(void)
{
#if LENWELL_AEC_REF_WF0153
    mprintf("[AUDIO_DIAG] version=6 aec=windowed_task_logs dma=scheduled_blocks ref_board=wf0153 ref_gain=front12db_aecpga4db_dig6db output=pa_guarded_hpout ref=peak_frame64 ref_rate=adc\r\n");
#else
    mprintf("[AUDIO_DIAG] version=6 aec=windowed_task_logs dma=scheduled_blocks ref_board=dev ref_gain=front0db_aecpga0db_dig1db output=pa_guarded_hpout ref=peak_frame64 ref_rate=adc\r\n");
#endif
    /* Raw SDK power-on/abnormal-reset classification, not a watchdog diagnosis. */
    mprintf("[DOWNLINK_GUARD] version=1 rx=owned_copy dac=nonblocking_retry fault_owner=system resetState=%d\r\n",
        (int)scu_get_system_reset_state());
    BaseType_t task_created;
    ci_reset_note_take(runtime_started_payload);
    runtime_started_pending = 1;
    hang_capture_init();
    send_mutex = xSemaphoreCreateMutex();
    downlink_mutex = xSemaphoreCreateMutex();
    CI_ASSERT(send_mutex && downlink_mutex, "ai uart resources\r\n");
    /* 768 words: besides the link it runs the playback diagnostics (report
     * copy, 257-byte hex line, 19-argument ROM vsnprintf). */
    task_created = xTaskCreate(heartbeat_task, "ai_uart", AI_UART_TASK_STACK_WORDS, NULL, 3, NULL);
    CI_ASSERT(pdPASS == task_created, "ai uart task\r\n");
    /* Keep local prompt decode/playback (priority 4) ahead of the continuous I2S drain.
     * During ESP downlink the local player is idle, so priority 3 still owns the raw feed. */
    task_created = xTaskCreate(
        downlink_task, "ai_downlink", 512, NULL, AI_DOWNLINK_TASK_PRIORITY, NULL);
    CI_ASSERT(pdPASS == task_created, "ai downlink task\r\n");
    __eclic_irq_set_vector(UART1_IRQn, (int32_t)uart_irq_handler);
    UARTInterruptConfig((UART_TypeDef *)AI_UART_CONTROL_UART, AI_UART_CONTROL_BAUDRATE);
    send_state(AI_UART_STATE_WAKEUP_WAIT);
}

bool ai_uart_i2s_conversation_active(void)
{
    bool active;
    taskENTER_CRITICAL();
    active = (link_state == AI_LINK_READY) && (conversation_state != CI_CONVERSATION_STATE_INACTIVE) &&
        ((xTaskGetTickCount() - conversation_state_tick) < pdMS_TO_TICKS(5000));
    taskEXIT_CRITICAL();
    return active;
}

void ai_uart_i2s_on_wake(uint16_t wake_id)
{
    uint8_t payload[2] = {(uint8_t)(wake_id & 0xff), (uint8_t)(wake_id >> 8)};
    stop_downlink();
    if(SAP_STATE_IDLE != sap_get_state())
    {
        sap_stop();
        if(!wait_audio_play_idle(AI_PLAY_STOP_WAIT_MS))
        {
            mprintf("[AI_UART] wake preempt wait timeout\r\n");
        }
    }
    send_frame(AI_UART_MSG_WAKE_DETECTED, payload, sizeof(payload));
    send_state(AI_UART_STATE_LISTENING);
    send_uplink_ready();
}

void ai_uart_i2s_on_ding_done(void)
{
    send_frame(AI_UART_MSG_DING_DONE, NULL, 0);
}

void ai_uart_i2s_on_command(uint16_t command_id, uint8_t score)
{
    /* Forward only; downlink and wake state stay with ESP's conversation owner. */
    uint8_t payload[3] = {(uint8_t)(command_id & 0xff), (uint8_t)(command_id >> 8), score};
    send_frame(CI_COMMAND_DETECTED_MESSAGE, payload, sizeof(payload));
}
