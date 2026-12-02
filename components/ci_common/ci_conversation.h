/* Firmware-owned UART/I2S constants. Keep in sync with ESP's local
 * src/wire/ci_conversation.rs and UART_I2S_PROTOCOL.md. */
#ifndef LENWELL_CI_CONVERSATION_H
#define LENWELL_CI_CONVERSATION_H
#define CI_CONVERSATION_COMMAND_UNSPECIFIED 0U
#define CI_CONVERSATION_COMMAND_SET_STATE 41U
#define CI_CONVERSATION_STATE_INACTIVE 0U
#define CI_CONVERSATION_STATE_ACTIVE 1U
#define CI_CONVERSATION_STATE_WAITING 2U
/* CI -> ESP: [command_id u16le, score u8]; 0x1C, never a retired type. */
#define CI_COMMAND_DETECTED_MESSAGE 28U
/* CI -> ESP: [reason u8, detail u32le, previous_uptime_s u32le]; 0x1B. Sent
 * after each CI boot once the peer is ready, repeated until ESP ACK(OK).
 * detail: stall reasons carry the stalled milliseconds, ASR error its code. */
#define CI_RUNTIME_STARTED_MESSAGE 27U
#define CI_RUNTIME_STARTED_PAYLOAD_LEN 9U
#define CI_RESTART_REASON_POWER_ON 0U
#define CI_RESTART_REASON_UNKNOWN 1U
#define CI_RESTART_REASON_SYSTEM_STALL 2U
#define CI_RESTART_REASON_PLAYER_STALL 3U
#define CI_RESTART_REASON_OTA 4U
#define CI_RESTART_REASON_ASR_ERROR 5U
#define CI_RESTART_REASON_WATCHDOG 6U
#define CI_RESTART_REASON_TRAP 7U
#define CI_RESTART_REASON_STACK_OVERFLOW 8U
/* CI -> ESP: fault capture; 0x1D, 57 bytes: [kind u8, then u32le pc, ra, sp,
 * mcause, mtval, mdcause, a0, a1, a2, s0, caller0..caller3]. sp is the
 * interrupted (or stalled) task's stack pointer; callers are the first four
 * return addresses above it, other than ra (0 when none). kind=1 CPU trap/NMI:
 * CI then resets at once and announces RUNTIME_STARTED reason TRAP. kind=2
 * IWDG pre-reset interrupt: pc and mcause only. kind=3 self-heal task stall,
 * sent before the reset from the stalled task's saved context; mtval carries
 * the stalled milliseconds and mcause the RUNTIME_STARTED reason (2 or 3).
 * kind=4 FreeRTOS stack overflow, sent from the context switch before the
 * reset (RUNTIME_STARTED reason 8): a0..s0 carry the task name (16 bytes,
 * NUL padded), sp the task's saved stack pointer, pc/ra from its frame.
 * Sent polled, three identical copies (same seq), no ACK. */
#define CI_FAULT_CAPTURED_MESSAGE 29U
#define CI_FAULT_CAPTURED_PAYLOAD_LEN 57U
#define CI_FAULT_KIND_TRAP 1U
#define CI_FAULT_KIND_WATCHDOG 2U
#define CI_FAULT_KIND_TASK_STALL 3U
#define CI_FAULT_KIND_STACK_OVERFLOW 4U
#define CI_AUDIO_FORMAT_UNSPECIFIED 0U
#define CI_AUDIO_SAMPLE_RATE_HZ 16000U
#define CI_AUDIO_DATA_BITS 16U
#define CI_AUDIO_SLOT_BITS 32U
#define CI_AUDIO_CHANNELS 2U
#define CI_AUDIO_BCLK_PER_FRAME 64U
#endif
