#!/usr/bin/env python3
"""Host regression for PLAY output ownership, PCM queue reconfiguration and the
fallback self-heal supervisor, compiled from the real CI C functions.

Does not build a CI image or prove DMA/IRQ timing on hardware.
"""

from pathlib import Path
import re

from test_iis_peer_recovery import function, run_fixture


ROOT = Path(__file__).resolve().parents[1]
APP = ROOT / "projects/offline_asr_llm_aiot_iis_sample/app/app_main"
PLAYER = (ROOT / "components/simple_audio_player/simple_audio_player.c").read_text()
PROMPT = (ROOT / "components/cmd_info/prompt_player.c").read_text()
CODEC = (ROOT / "components/codec_manager/codec_manager.c").read_text()
UART = (APP / "ai_uart_i2s_protocol.c").read_text()
SYSTEM = (APP / "system_msg_deal.c").read_text()


def define(source, name):
    match = re.search(r"(?m)^#define\s+" + name + r"\s+([0-9]+)U?\b", source)
    assert match, name
    return int(match[1])


def check_source_contracts():
    # Local player: claim before touching the DAC, owner-only stop, bounded waits.
    start = function(PLAYER, "sap_start_play_inner")
    assert start.index("audio_output_claim(AUDIO_OUTPUT_OWNER_LOCAL)") < start.index("cur_decoder->init()")
    assert start.index("audio_output_claim(AUDIO_OUTPUT_OWNER_LOCAL)") < start.index("audio_play_hw_pa_da_ctl(ENABLE")
    assert start.index("audio_output_claim(AUDIO_OUTPUT_OWNER_LOCAL)") < start.index("cm_config_pcm_buffer(")
    stop = function(PLAYER, "sap_stop_play_inner")
    guarded = stop[stop.index("if (output_owned)"):]
    assert guarded.index("cm_stop_codec(") < guarded.index("}")
    assert stop.index("audio_output_release(AUDIO_OUTPUT_OWNER_LOCAL)") < stop.index("play_end_callback(play_cb_state)")
    assert "output_owned && CI_SS_PLAY_STATE_PLAYING" in stop
    for name in ("sap_decode_one_frame", "wait_codec_play_finish", "sap_send_msg", "sap_stop"):
        assert "portMAX_DELAY" not in function(PLAYER, name), name
    assert "SAP_STOP_PRESTART_WAIT_MS" in function(PLAYER, "sap_stop")
    assert "if (0 == pcm_buf)" in function(PLAYER, "sap_decode_one_frame")
    assert "audio_play_idle_pa_off(PLAYER_CONTROL_PA != 0)" in function(PROMPT, "clean_play_queue")

    # ESP downlink: claim before rebuilding PLAY queues, release after DMA/PA stop.
    start = function(UART, "start_downlink")
    assert start.index("audio_output_claim(AUDIO_OUTPUT_OWNER_DOWNLINK)") < start.index("cm_config_pcm_buffer(")
    stop = function(UART, "stop_downlink")
    assert stop.index("cm_stop_codec(") < stop.index("audio_output_release(AUDIO_OUTPUT_OWNER_DOWNLINK)")
    assert stop.index("audio_play_hw_pa_da_ctl(DISABLE") < stop.index("audio_output_release(")

    # Restart announcement replaces any UART silence window.
    assert "uart_quiet" not in UART
    init = function(UART, "ai_uart_i2s_protocol_init")
    assert init.index("ci_reset_note_take(runtime_started_payload)") < init.index("runtime_started_pending = 1")
    assert "ci_reset_note_refresh_uptime(now)" in function(UART, "heartbeat_task")
    assert "ci_reset_note_record(CI_RESTART_REASON_OTA, 0)" in function(UART, "ai_uart_i2s_handle_command")
    assert "runtime_started_poll(now)" in function(UART, "heartbeat_task")
    assert "hang_capture_poll(now)" in function(UART, "heartbeat_task")
    assert init.index("ci_reset_note_take(") < init.index("hang_capture_init()")
    irq = function(UART, "IWDG_IRQHandler")
    # Clearing the IWDG interrupt is feeding: the capture must never do it.
    assert "iwdg_feed" not in irq and "wdogintclr" not in irq and "iwdg_irqhander" not in irq
    for masking in ("taskENTER_CRITICAL", "uxQueueMessagesWaiting", "mprintf", "xSemaphore"):
        assert masking not in irq, masking
    assert "eclic_irq_set_priority(IWDG_IRQn, 7, 0)" in function(UART, "hang_capture_init")
    # The reset note must sit past the startup bss clear (it ended at the
    # unaligned region pointer and lost its magic on every boot).
    for lds in ("ci130x_asr_alg_mcu.lds", "ci130x_asr_alg_mcu_temp.lds"):
        text = (ROOT / "projects/offline_asr_llm_aiot_iis_sample/lds" / lds).read_text()
        assert ".no_init (NOLOAD) : ALIGN(8)" in text, lds
        assert "ASSERT(ADDR(.no_init) >= __bss_end" in text, lds
    config = (ROOT / "system/FreeRTOSConfig.h").read_text()
    assert re.search(r"#define configCHECK_FOR_STACK_OVERFLOW\s+2\b", config)
    assert "void vApplicationStackOverflowHook(TaskHandle_t task, char *name)" in UART
    assert re.search(r"#define AI_UART_TASK_STACK_WORDS 768\b", UART)
    handlers = (ROOT / "system/ci130x_handlers.c").read_text()
    trap = handlers[handlers.index("uintptr_t handle_trap("):]
    assert trap.index("ci_trap_hook((const uint32_t *)sp);") < trap.index("handle_nmi();")
    hook = function(UART, "ci_trap_hook")
    for banned in ("taskENTER_CRITICAL", "mprintf", "xSemaphore", "send_frame("):
        assert banned not in hook, banned
    handler = function(UART, "ai_uart_i2s_handle_command")
    assert "case AI_UART_MSG_ACK:" in handler and "cmd->type != AI_UART_MSG_ACK" in handler
    assert "self_heal_poll(now)" in function(UART, "heartbeat_task")
    assert "sys_msg_received_count++" in SYSTEM


ARBITER = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define pdTRUE 1
#define pdFALSE 0
#define pdMS_TO_TICKS(x) (x)
typedef int BaseType_t;
typedef int SemaphoreHandle_t;
typedef enum { DISABLE, ENABLE } FunctionalState;
typedef enum { AUDIO_OUTPUT_OWNER_NONE = 0, AUDIO_OUTPUT_OWNER_LOCAL,
               AUDIO_OUTPUT_OWNER_DOWNLINK } audio_output_owner_t;
static void mprintf(const char *f, ...) { (void)f; }
static int lock_held, lock_fail, pa_offs, last_control;
static BaseType_t xSemaphoreTake(SemaphoreHandle_t m, unsigned t) {
    if (lock_fail) return pdFALSE;
    assert(!lock_held); lock_held = 1; return pdTRUE;
}
static void xSemaphoreGive(SemaphoreHandle_t m) { assert(lock_held); lock_held = 0; }
static void audio_play_hw_pa_da_ctl(FunctionalState cmd, bool control) {
    assert(cmd == DISABLE && lock_held); ++pa_offs; last_control = control;
}
'''


def arbiter_fixture():
    source = ARBITER
    source += "#define AUDIO_OUTPUT_ARBITER_WAIT_MS %dU\n" % define(PLAYER, "AUDIO_OUTPUT_ARBITER_WAIT_MS")
    decls = re.search(r"static SemaphoreHandle_t audio_output_mutex;.*?\n(?=\n)", PLAYER, re.S)
    assert decls
    source += decls.group() + "\n"
    for name in ("audio_output_claim", "audio_output_release",
                 "audio_output_current_owner", "audio_play_idle_pa_off"):
        source += function(PLAYER, name)
    source += r'''
int main(void) {
    assert(audio_output_claim(AUDIO_OUTPUT_OWNER_LOCAL));
    assert(!audio_output_claim(AUDIO_OUTPUT_OWNER_DOWNLINK));
    assert(!audio_output_claim(AUDIO_OUTPUT_OWNER_LOCAL)); /* not reentrant */
    audio_output_release(AUDIO_OUTPUT_OWNER_DOWNLINK);     /* stale release */
    assert(audio_output_current_owner() == AUDIO_OUTPUT_OWNER_LOCAL);
    audio_play_idle_pa_off(true);
    assert(pa_offs == 1 && last_control);
    audio_output_release(AUDIO_OUTPUT_OWNER_LOCAL);
    assert(audio_output_current_owner() == AUDIO_OUTPUT_OWNER_NONE);

    assert(audio_output_claim(AUDIO_OUTPUT_OWNER_DOWNLINK));
    assert(!audio_output_claim(AUDIO_OUTPUT_OWNER_LOCAL)); /* queued prompt rejected */
    audio_play_idle_pa_off(true);                          /* rejected prompt cleanup */
    assert(pa_offs == 1);
    /* A lock timeout fails the claim and skips the PA write, but never loses
     * the owner's release. */
    lock_fail = 1;
    assert(!audio_output_claim(AUDIO_OUTPUT_OWNER_LOCAL));
    audio_play_idle_pa_off(true);
    assert(pa_offs == 1);
    audio_output_release(AUDIO_OUTPUT_OWNER_DOWNLINK);
    assert(audio_output_current_owner() == AUDIO_OUTPUT_OWNER_NONE);
    lock_fail = 0;
    audio_play_idle_pa_off(false);
    assert(pa_offs == 2 && !last_control && !lock_held);
    puts("output arbiter: exclusive claim, owner-only release, queued prompt rejection, downlink PA protection, lock timeout passed");
}
'''
    run_fixture("output_arbiter", source)


CONFIG = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define pdTRUE 1
#define portMAX_DELAY 0xffffffffU
#define MAX_CODEC_NUM 2
#define ZERO_BUFFER_SIZE 64
#define CI_ASSERT(x, m) assert(x)
#define ci_logerr(...) assert(!"queue fill failed")
#define CI_LOG_ERROR 0
typedef int BaseType_t;
typedef enum { CODEC_INPUT, CODEC_OUTPUT } io_direction_t;
typedef struct { unsigned capacity, count, deleted; uintptr_t items[8]; } Queue;
typedef Queue *QueueHandle_t;
typedef int SemaphoreHandle_t;
static int sem_held, critical, creates, deletes;
static void xSemaphoreTake(SemaphoreHandle_t s, unsigned t) { assert(!sem_held); sem_held = 1; }
static void xSemaphoreGive(SemaphoreHandle_t s) { assert(sem_held); sem_held = 0; }
static void portENTER_CRITICAL(void) { assert(sem_held && !critical); critical = 1; }
static void portEXIT_CRITICAL(void) { assert(critical); critical = 0; }
static QueueHandle_t xQueueCreate(unsigned n, unsigned size) {
    assert(sem_held && n <= 8);
    Queue *q = calloc(1, sizeof(*q)); q->capacity = n; ++creates; return q;
}
static void vQueueDelete(QueueHandle_t q) { assert(sem_held && !q->deleted); q->deleted = 1; ++deletes; }
static void xQueueReset(QueueHandle_t q) { assert(sem_held && !q->deleted); q->count = 0; }
static BaseType_t xQueueSend(QueueHandle_t q, void *item, unsigned t) {
    assert(!q->deleted && t == 0);
    if (q->count >= q->capacity) return 0;
    memcpy(&q->items[q->count++], item, sizeof(uintptr_t)); return pdTRUE;
}
static void vSemaphoreDelete(int s) {}
static int xSemaphoreCreateCounting(unsigned a, unsigned b) { return 1; }
typedef struct { void *pcm_buffer; unsigned buffer_size, block_size, block_num; } cm_record_buffer_info_t;
typedef struct { unsigned block_num, buffer_num, block_size, buffer_size; void *pcm_buffer; } cm_play_buffer_info_t;
typedef struct { cm_record_buffer_info_t record_buffer_info; cm_play_buffer_info_t play_buffer_info; } cm_pcm_buffer_info_t;
typedef struct { uintptr_t write_addr, read_addr; unsigned overrun_blocks; int recorded_count_sem; } record_buffer_queue_t;
'''


def config_fixture():
    queue_type = re.search(r"typedef struct\s*\{[^}]*\}\s*play_buffer_queue_t;", CODEC)
    assert queue_type and "queue_capacity" in queue_type.group()
    source = CONFIG + queue_type.group().replace("uint32_t", "uintptr_t").replace("int32_t", "intptr_t") + "\n"
    source += r'''
typedef struct {
    cm_record_buffer_info_t record_buffer_info;
    record_buffer_queue_t record_buffer_queue;
    cm_play_buffer_info_t play_buffer_info;
    play_buffer_queue_t play_buffer_queue;
} codec_info_t;
static struct { codec_info_t codec_info[MAX_CODEC_NUM]; char zero_buffer[ZERO_BUFFER_SIZE];
                char reg_flag[MAX_CODEC_NUM]; SemaphoreHandle_t semaphore; } cm;
'''
    source += function(CODEC, "cm_config_pcm_buffer").replace("(uint32_t)", "(uintptr_t)")
    source += r'''
static uint8_t local_pcm[4 * 96], downlink_pcm[4 * 64], big_pcm[6 * 32];
static void config(void *pcm, unsigned num, unsigned size) {
    cm_pcm_buffer_info_t info = {0};
    info.play_buffer_info = (cm_play_buffer_info_t){ .block_num = 1, .buffer_num = num,
        .block_size = size, .buffer_size = size, .pcm_buffer = pcm };
    assert(cm_config_pcm_buffer(0, CODEC_OUTPUT, &info) == 0);
    assert(!sem_held && !critical);
}
int main(void) {
    cm.reg_flag[0] = 1;
    play_buffer_queue_t *q = &cm.codec_info[0].play_buffer_queue;
    config(local_pcm, 4, 96);
    QueueHandle_t idle = q->idle_queue, busy = q->busy_queue;
    assert(creates == 2 && q->queue_capacity == 4 && idle->count == 4 && busy->count == 0);
    for (int cycle = 0; cycle < 1000; ++cycle) {
        /* Previous owner left a buffer in flight and some queued. */
        q->last_data_begin_addr = (uintptr_t)&local_pcm[96];
        busy->count = 2; idle->count = 1;
        config(cycle & 1 ? local_pcm : downlink_pcm, 4, cycle & 1 ? 96 : 64);
        /* Handles the DMA ISR reads stay valid; no stale buffer survives. */
        assert(q->idle_queue == idle && q->busy_queue == busy && creates == 2 && deletes == 0);
        assert(idle->count == 4 && busy->count == 0 && q->last_data_begin_addr == 0);
        uint8_t *base = cycle & 1 ? local_pcm : downlink_pcm;
        unsigned size = cycle & 1 ? 96 : 64;
        for (unsigned i = 0; i < 4; ++i) assert(idle->items[i] == (uintptr_t)(base + size * i));
        assert(q->data_begin_addr == (uintptr_t)&cm.zero_buffer[0]);
        assert(q->data_end_addr == (uintptr_t)&cm.zero_buffer[ZERO_BUFFER_SIZE]);
    }
    config(big_pcm, 6, 32); /* Growth is the only path that recreates. */
    assert(deletes == 2 && creates == 4 && q->queue_capacity == 6 && q->idle_queue->count == 6);
    config(local_pcm, 4, 96);
    assert(creates == 4 && q->idle_queue->count == 4);
    puts("pcm queue config: locked in-place reset, live handles kept, stale DMA buffer cleared, 1000 owner switches, growth passed");
}
'''
    run_fixture("pcm_queue_config", source)


SUPERVISOR = r'''
#include <assert.h>
#include <setjmp.h>
#include <string.h>
#include <stdint.h>
#include <stdio.h>
#define pdMS_TO_TICKS(x) (x)
#define portTICK_PERIOD_MS 1
typedef unsigned TickType_t;
enum { SAP_STATE_STARTING, SAP_STATE_PLAYING, SAP_STATE_STOPPING, SAP_STATE_IDLE };
static void mprintf(const char *f, ...) { (void)f; }
static uint32_t received, pending, loops;
static int sap_state = SAP_STATE_IDLE, resets, owner;
static TickType_t delayed;
static jmp_buf reset_jump;
static void sys_msg_progress(uint32_t *r, uint32_t *p) { *r = received; *p = pending; }
static uint32_t sap_progress_count(void) { return loops; }
static int sap_get_state(void) { return sap_state; }
static int audio_output_current_owner(void) { return owner; }
static void vTaskDelay(TickType_t t) { delayed += t; }
static int noted_reason; static uint32_t noted_detail;
static void ci_reset_note_record(uint8_t r, uint32_t d) { noted_reason = r; noted_detail = d; }
static const char *stall_task; static int stall_reason; static uint32_t stall_ms;
static void fault_capture_task_stall(const char *t, uint8_t r, uint32_t ms) { stall_task = t; stall_reason = r; stall_ms = ms; }
static void dpmu_software_reset_system_config(void) { assert(noted_reason && stall_task); ++resets; longjmp(reset_jump, 1); }
'''


def supervisor_fixture():
    source = (ROOT / "components/ci_common/ci_conversation.h").read_text() + SUPERVISOR
    for name in ("AI_SELF_HEAL_SYS_STALL_MS", "AI_SELF_HEAL_PLAYER_STALL_MS"):
        source += "#define %s %dU\n" % (name, define(UART, name))
    for name in ("AI_SYSTEM_TASK_NAME", "AI_PLAYER_TASK_NAME"):
        source += re.search(r"^#define %s .*$" % name, UART, re.M)[0] + "\n"
    source += function(UART, "self_heal_reset") + function(UART, "self_heal_poll")
    source += r'''
static TickType_t now = 0xfffff000U; /* Includes tick wrap. */
static int run(unsigned ms) {
    if (setjmp(reset_jump)) return 1;
    for (unsigned t = 0; t < ms; t += 50) { self_heal_poll(now); now += 50; }
    return 0;
}
int main(void) {
    /* Idle device: no backlog, player idle. Never resets. */
    assert(!run(60000) && !resets);
    /* Busy but progressing system task, long prompt that keeps decoding. */
    sap_state = SAP_STATE_PLAYING;
    for (int i = 0; i < 1200; ++i) {
        pending = 3; ++received; ++loops;
        assert(!run(50));
    }
    /* A long but finite handler (finish drain, model switch) stays below. */
    sap_state = SAP_STATE_IDLE;
    pending = 2;
    assert(!run(AI_SELF_HEAL_SYS_STALL_MS - 100) && !resets);
    ++received;
    /* Wedged system task: backlog with a frozen dequeue count. */
    assert(run(AI_SELF_HEAL_SYS_STALL_MS + 100) && resets == 1);
    assert(delayed == 0); /* resets at once; the new runtime announces itself */
    assert(noted_reason == CI_RESTART_REASON_SYSTEM_STALL && noted_detail >= AI_SELF_HEAL_SYS_STALL_MS);
    /* Stored names are cut to configMAX_TASK_NAME_LEN - 1 = 15 chars. */
    assert(!strcmp(stall_task, "UserTaskManageP") && stall_reason == CI_RESTART_REASON_SYSTEM_STALL);
    assert(stall_ms == noted_detail);
    /* Wedged local player: non-IDLE and no loop progress. */
    pending = 0; sap_state = SAP_STATE_STOPPING;
    assert(!run(AI_SELF_HEAL_PLAYER_STALL_MS - 100));
    assert(run(200) && resets == 2 && delayed == 0);
    assert(noted_reason == CI_RESTART_REASON_PLAYER_STALL && noted_detail >= AI_SELF_HEAL_PLAYER_STALL_MS);
    assert(!strcmp(stall_task, "simple-audio-pl") && stall_reason == CI_RESTART_REASON_PLAYER_STALL);
    puts("self-heal supervisor: idle/busy/long-handler no-fire, system stall and player stall resets, tick wrap passed");
}
'''
    run_fixture("self_heal", source)


RUNTIME = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#define pdMS_TO_TICKS(x) (x)
typedef unsigned TickType_t;
typedef enum { AI_LINK_LOST, AI_LINK_READY, AI_LINK_STOPPING } ai_link_state_t;
static void mprintf(const char *f, ...) { (void)f; }
static ai_link_state_t link_state = AI_LINK_LOST;
static volatile uint8_t runtime_started_pending;
static uint8_t runtime_started_payload[CI_RUNTIME_STARTED_PAYLOAD_LEN];
static int sent, last_type, last_payload;
static void send_frame(uint8_t type, const uint8_t *payload, uint16_t len) {
    assert(len == CI_RUNTIME_STARTED_PAYLOAD_LEN); ++sent; last_type = type; last_payload = payload[0];
}
"""


def runtime_started_fixture():
    source = (ROOT / "components/ci_common/ci_conversation.h").read_text() + RUNTIME
    source += "#define AI_UART_MSG_RUNTIME_STARTED CI_RUNTIME_STARTED_MESSAGE\n"
    for name in ("AI_RUNTIME_STARTED_RETRY_MS", "AI_RUNTIME_STARTED_MAX_ATTEMPTS"):
        source += "#define %s %dU\n" % (name, define(UART, name))
    source += function(UART, "runtime_started_poll")
    source += r"""
static TickType_t now = 0xfffffc00U; /* includes tick wrap */
static void poll(unsigned ms) { for (unsigned t = 0; t < ms; t += 50) { runtime_started_poll(now); now += 50; } }
int main(void) {
    assert(CI_RUNTIME_STARTED_MESSAGE == 0x1B);
    runtime_started_pending = 1;
    runtime_started_payload[0] = CI_RESTART_REASON_PLAYER_STALL;
    poll(5000); assert(sent == 0);                 /* no peer yet: nothing sent, no attempt used */
    link_state = AI_LINK_READY;
    poll(50); assert(sent == 1 && last_type == 0x1B && last_payload == CI_RESTART_REASON_PLAYER_STALL);
    poll(900); assert(sent == 1);                  /* 1 s retry spacing */
    poll(1000); assert(sent == 2);                 /* resent at +1000 ms */
    runtime_started_pending = 0;                   /* ESP ACK(OK) */
    poll(5000); assert(sent == 2);
    /* An ESP without support never ACKs: bounded, then the announcement stops. */
    runtime_started_pending = 1;
    poll(20000); assert(sent == AI_RUNTIME_STARTED_MAX_ATTEMPTS && !runtime_started_pending);
    puts("runtime started: waits for peer, 1 s retry, ACK stop, bounded attempts for unsupported ESP, tick wrap passed");
}
"""
    run_fixture("runtime_started", source)


NOTE = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define pdMS_TO_TICKS(x) (x)
#define RETURN_OK 0
typedef unsigned TickType_t;
static void mprintf(const char *f, ...) { (void)f; }
static int critical, reset_state;
static TickType_t ticks;
static void taskENTER_CRITICAL(void) { assert(!critical); critical = 1; }
static void taskEXIT_CRITICAL(void) { assert(critical); critical = 0; }
static TickType_t xTaskGetTickCount(void) { return ticks; }
static int scu_get_system_reset_state(void) { return reset_state; }
"""


def reset_note_fixture():
    source = (ROOT / "components/ci_common/ci_conversation.h").read_text() + NOTE
    start = UART.index("#define CI_RESET_NOTE_MAGIC")
    end = UART.index("static uint32_t ci_reset_note_check(")
    source += UART[start:end].replace('__attribute__((section(".no_init")))', "")
    for name in ("ci_reset_note_check", "ci_reset_note_store", "ci_reset_note_write", "ci_reset_note_record",
                 "ci_reset_note_refresh_uptime", "ci_reset_note_take"):
        source += function(UART, name)
    source += r"""
static uint8_t p[CI_RUNTIME_STARTED_PAYLOAD_LEN];
static uint32_t le32(const uint8_t *b) { return b[0] | b[1] << 8 | b[2] << 16 | (uint32_t)b[3] << 24; }
static void reboot(int abnormal) { reset_state = abnormal ? -1 : RETURN_OK; ticks = 0; ci_reset_note_take(p); }
int main(void) {
    memset(&ci_reset_note, 0xA5, sizeof(ci_reset_note));       /* power-on garbage */
    reboot(1); assert(p[0] == CI_RESTART_REASON_UNKNOWN && le32(p + 1) == 0 && le32(p + 5) == 0);
    reboot(0); assert(p[0] == CI_RESTART_REASON_POWER_ON);      /* power-on ignores RAM */
    /* Watchdog/trap: no record, but the uptime refreshed each second survives. */
    for (ticks = 0; ticks <= 125000; ticks += 50) ci_reset_note_refresh_uptime(ticks);
    reboot(1); assert(p[0] == CI_RESTART_REASON_UNKNOWN && le32(p + 5) == 125);
    /* Recorded reasons carry detail and uptime of the failed runtime. */
    ticks = 7300; ci_reset_note_record(CI_RESTART_REASON_SYSTEM_STALL, 10050);
    reboot(1); assert(p[0] == CI_RESTART_REASON_SYSTEM_STALL && le32(p + 1) == 10050 && le32(p + 5) == 7);
    ticks = 3000; ci_reset_note_record(CI_RESTART_REASON_OTA, 0);
    reboot(1); assert(p[0] == CI_RESTART_REASON_OTA);
    /* Taken once: the next abnormal reset without a record is UNKNOWN again. */
    reboot(1); assert(p[0] == CI_RESTART_REASON_UNKNOWN && le32(p + 1) == 0);
    /* A torn or corrupted note is rejected. */
    ci_reset_note_record(CI_RESTART_REASON_PLAYER_STALL, 5000);
    ci_reset_note.detail ^= 1;
    reboot(1); assert(p[0] == CI_RESTART_REASON_UNKNOWN && le32(p + 1) == 0);
    assert(!critical);
    puts("reset note: power-on garbage, watchdog uptime, recorded stall/OTA reasons, single take, corruption rejected passed");
}
"""
    run_fixture("reset_note", source)


HANG = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <setjmp.h>
#include <stdbool.h>
#include <string.h>
#define pdMS_TO_TICKS(x) (x)
#define CONFIG_CI_LOG_UART 1
#define AI_UART_CONTROL_UART 2
#define AI_UART_SOF0 0xA5
#define AI_UART_SOF1 0x5A
#define AI_UART_PROTOCOL_VERSION 0x04
#define IWDG_IRQn 45
#define read_csr(reg) (sizeof(#reg) == 5 ? 0x1ff5abcdU : 0x8c000019U)
typedef unsigned TickType_t;
typedef struct { int unused; } UART_TypeDef;
static char out[2048]; static int outlen, irq_enabled = 1, critical;
static uint8_t wire[1024]; static int wirelen, resets;
static jmp_buf reset_jump;
static TickType_t ticks;
static uint8_t tx_seq = 7;
static void UartPollingSenddata(UART_TypeDef *u, char c) {
    if((uintptr_t)u == AI_UART_CONTROL_UART) wire[wirelen++] = (uint8_t)c; else out[outlen++] = c;
}
static void UartPollingSenddone(UART_TypeDef *u) { (void)u; }
static void dpmu_software_reset_system_config(void) { resets++; longjmp(reset_jump, 1); }
/* Host addresses are never in the CI code ranges, so the caller scan finds
 * nothing; it must still stay inside [_data, heap_end). */
char _data, heap_end;
static void eclic_irq_disable(int irq) { assert(irq == IWDG_IRQn); irq_enabled = 0; }
static void eclic_irq_enable(int irq) { assert(irq == IWDG_IRQn); irq_enabled = 1; }
static void mprintf(const char *f, ...) { (void)f; }
static TickType_t xTaskGetTickCount(void) { return ticks; }
static const char *pcTaskGetName(void *t) { (void)t; return "sys_task"; }
typedef void *TaskHandle_t;
static void *task_handle; static const char *queried_name;
static TaskHandle_t xTaskGetHandle(const char *n) { queried_name = n; return task_handle; }
typedef unsigned UBaseType_t;
typedef struct { const char *pcTaskName; uint16_t usStackHighWaterMark; } TaskStatus_t;
static TaskStatus_t fake_tasks[3] = {{"ai_uart", 90}, {"UserTaskManageP", 40}, {"IDLE", 200}};
static UBaseType_t uxTaskGetSystemState(TaskStatus_t *t, UBaseType_t n, void *r) {
    (void)r; assert(n >= 3); memcpy(t, fake_tasks, sizeof(fake_tasks)); return 3; }
static void taskENTER_CRITICAL(void) { critical = 1; }
static void taskEXIT_CRITICAL(void) { critical = 0; }
static int sap_get_state(void) { return 1; }
static uint32_t sap_progress_count(void) { return 77; }
static int audio_output_current_owner(void) { return 2; }
static volatile int link_state = 1, current_state = 4, downlink_enabled = 1;
"""


def hang_fixture():
    source = (ROOT / "components/ci_common/ci_conversation.h").read_text() + HANG
    start = UART.index("#define CI_RESET_NOTE_MAGIC")
    end = UART.index("static uint32_t ci_reset_note_check(")
    source += UART[start:end].replace('__attribute__((section(".no_init")))', "")
    for name in ("ci_reset_note_check", "ci_reset_note_store", "ci_reset_note_write", "crc8"):
        source += function(UART, name)
    block = UART[UART.index("#if CONFIG_CI_LOG_UART\nstatic void hang_put_str"):UART.index("static void hang_capture_init(void)")]
    source += block
    source += r"""
int main(void) {
    ticks = 93500;
    IWDG_IRQHandler();
    assert(!irq_enabled && hang_captured);
    assert(ci_reset_note.magic == CI_RESET_NOTE_MAGIC && ci_reset_note.reason == CI_RESTART_REASON_WATCHDOG);
    assert(ci_reset_note.detail == 0x1ff5abcdU && ci_reset_note.uptime_s == 93);
    assert(ci_reset_note.check == ci_reset_note_check(&ci_reset_note));
    out[outlen] = 0;
    assert(strstr(out, "[HANG] iwdg pc=0x1ff5abcd mcause=0x8c000019") && strstr(out, "task=sys_task"));
    assert(strstr(out, "sapLoops=0x0000004d") && strstr(out, "downlink=0x00000001"));
    /* FAULT_CAPTURED kind=watchdog: three identical frames, one seq. */
    enum { FRAME = 7 + CI_FAULT_CAPTURED_PAYLOAD_LEN + 1 };
    assert(wirelen == 3 * FRAME);
    assert(!memcmp(wire, wire + FRAME, FRAME) && !memcmp(wire, wire + 2 * FRAME, FRAME));
    assert(wire[0] == 0xA5 && wire[1] == 0x5A && wire[2] == 0x04 && wire[3] == CI_FAULT_CAPTURED_MESSAGE);
    assert(wire[4] == 7 && wire[5] == CI_FAULT_CAPTURED_PAYLOAD_LEN && wire[6] == 0);
    assert(wire[7] == CI_FAULT_KIND_WATCHDOG && wire[8] == 0xcd && wire[11] == 0x1f);
    assert(wire[FRAME - 1] == crc8(&wire[2], FRAME - 3));
    int len = outlen; IWDG_IRQHandler(); assert(outlen == len && wirelen == 3 * FRAME); /* fires once */
    /* Real hang: the reset arrives before the heartbeat can run again. A
     * transient stall lets the feeder recover: re-arm and drop the note. */
    ticks += 5999; hang_capture_poll(ticks); assert(hang_captured && !irq_enabled);
    ticks += 1; hang_capture_poll(ticks);
    assert(!hang_captured && irq_enabled && ci_reset_note.reason == CI_RESTART_REASON_UNKNOWN && !critical);
    /* CPU trap: frame [ra=1, pre-trap sp-4=3, s0=8, a0..a2=10..12, mepc=33,
     * mcause=35]; report, log, note TRAP, reset. Payload word i is at
     * wire[8 + 4 * i]. A corrupt sp is not dereferenced (no callers). */
    uint32_t regs[68] = {0};
    regs[1] = 0x1ff60010U; regs[2] = 0x1ff6a8b8U; regs[3] = 0xdeacfffcU;
    regs[8] = 0x1ff7a000U; regs[10] = 0x11U; regs[11] = 0x0001fff8U; regs[12] = 0x10U;
    regs[33] = 0x1ff61234U; regs[35] = 0x00000005U;
    wirelen = 0; outlen = 0; ticks = 120000;
    if(!setjmp(reset_jump)) { ci_trap_hook(regs); assert(0); }
    #define W(i) ((uint32_t)wire[8 + 4 * (i)] | (uint32_t)wire[9 + 4 * (i)] << 8 | \
                  (uint32_t)wire[10 + 4 * (i)] << 16 | (uint32_t)wire[11 + 4 * (i)] << 24)
    assert(resets == 1 && wirelen == 3 * FRAME && wire[4] == 8 && wire[7] == CI_FAULT_KIND_TRAP);
    assert(W(0) == 0x1ff61234U && W(1) == 0x1ff60010U && W(2) == 0xdead0000U && W(3) == 5U);
    assert(W(6) == 0x11U && W(7) == 0x0001fff8U && W(8) == 0x10U && W(9) == 0x1ff7a000U);
    for(int i = 10; i < 14; i++) assert(W(i) == 0);                  /* no callers */
    assert(ci_reset_note.reason == CI_RESTART_REASON_TRAP && ci_reset_note.detail == 0x1ff61234U);
    assert(ci_reset_note.uptime_s == 120 && ci_reset_note.check == ci_reset_note_check(&ci_reset_note));
    out[outlen] = 0;
    assert(strstr(out, "[FAULT] trap task=sys_task pc=0x1ff61234 ra=0x1ff60010 sp=0xdead0000 mcause=0x00000005"));
    assert(strstr(out, "a1=0x0001fff8 a2=0x00000010 s0=0x1ff7a000 caller0=0x00000000"));
    wirelen = 0;
    if(!setjmp(reset_jump)) { ci_trap_hook(regs); assert(0); }
    assert(resets == 2 && wirelen == 0);
    /* Self-heal stall: an unreadable saved frame is reported as sp only. */
    static uint32_t tcb[1] = {0xdead0001U};
    task_handle = tcb; wirelen = 0; outlen = 0;
    fault_capture_task_stall("UserTaskManageP", CI_RESTART_REASON_SYSTEM_STALL, 8100);
    assert(!strcmp(queried_name, "UserTaskManageP") && wirelen == 3 * FRAME);
    assert(wire[7] == CI_FAULT_KIND_TASK_STALL && W(0) == 0 && W(2) == 0xdead0001U);
    assert(W(3) == CI_RESTART_REASON_SYSTEM_STALL && W(4) == 8100);
    out[outlen] = 0;
    assert(strstr(out, "[FAULT] stall task=UserTaskManageP pc=0x00000000"));
    task_handle = NULL; wirelen = 0;
    fault_capture_task_stall("simple-audio-pl", CI_RESTART_REASON_PLAYER_STALL, 5000);
    assert(wirelen == 3 * FRAME && W(2) == 0 && W(3) == CI_RESTART_REASON_PLAYER_STALL);
    /* Stack overflow: name in a0..s0, note reason 8, reset. */
    static uint32_t tcb2[1] = {0xdead0002U};
    wirelen = 0; outlen = 0; ticks = 200000;
    if(!setjmp(reset_jump)) { vApplicationStackOverflowHook(tcb2, "ai_uart"); assert(0); }
    assert(resets == 3 && wirelen == 3 * FRAME && wire[7] == CI_FAULT_KIND_STACK_OVERFLOW);
    assert(W(2) == 0xdead0002U && !memcmp(&wire[8 + 4 * 6], "ai_uart\0\0\0\0\0\0\0\0\0", 16));
    assert(ci_reset_note.reason == CI_RESTART_REASON_STACK_OVERFLOW && ci_reset_note.uptime_s == 200);
    out[outlen] = 0;
    assert(strstr(out, "[FAULT] stack_overflow task=ai_uart"));
    puts("hang capture: pc/mcause/task logged once, watchdog note stored, transient stall re-armed, trap and stall reported passed");
}
"""
    run_fixture("hang_capture", source)


def main():
    check_source_contracts()
    arbiter_fixture()
    config_fixture()
    supervisor_fixture()
    runtime_started_fixture()
    reset_note_fixture()
    hang_fixture()


if __name__ == "__main__":
    main()
