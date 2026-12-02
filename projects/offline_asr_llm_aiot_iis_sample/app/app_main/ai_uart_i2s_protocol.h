#ifndef __AI_UART_I2S_PROTOCOL_H__
#define __AI_UART_I2S_PROTOCOL_H__

#include <stdint.h>
#include <stdbool.h>

#define AI_UART_COMMAND_PAYLOAD_MAX 8

typedef struct
{
    uint8_t type;
    uint8_t seq;
    uint16_t len;
    uint8_t payload[AI_UART_COMMAND_PAYLOAD_MAX];
} ai_uart_i2s_command_t;

void ai_uart_i2s_protocol_init(void);
void ai_uart_i2s_on_audio_ready(void);
int ai_uart_i2s_peer_ready(void);
void ai_uart_i2s_handle_command(const ai_uart_i2s_command_t *cmd);
/* Only the existing system-message owner executes link-loss side effects. */
void ai_uart_i2s_handle_timeout(void);
/* Internal system-message event; generation rejects a stale failed stream. */
void ai_uart_i2s_handle_downlink_fault(uint32_t generation);
bool ai_uart_i2s_conversation_active(void);
void ai_uart_i2s_on_wake(uint16_t wake_id);
void ai_uart_i2s_on_ding_done(void);
/* Non-wake command recognized while awake; ESP decides any local action. */
void ai_uart_i2s_on_command(uint16_t command_id, uint8_t score);
/* Records why this runtime is about to reset (CI_RESTART_REASON_*); the next
 * boot reports it to ESP in RUNTIME_STARTED. Safe from any task. */
void ci_reset_note_record(uint8_t reason, uint32_t detail);

#endif
